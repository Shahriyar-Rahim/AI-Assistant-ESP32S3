#include "device_storage.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <new>
#include <sys/stat.h>

#include "audio_i2s.h"
#include "device_display.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "esp_spiffs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hardware_config.h"
#include "sdmmc_cmd.h"
#include "usb/msc_host.h"
#include "usb/msc_host_vfs.h"

namespace DeviceStorage
{

    struct FileUpload
    {
        std::FILE *file = nullptr;
        char target_path[256]{};
        char temporary_path[264]{};
        size_t expected_size = 0;
        size_t written_size = 0;
    };

} // namespace DeviceStorage

namespace
{

    constexpr char TAG[] = "device_storage";
    constexpr char MOUNT_POINT[] = "/sd";
    constexpr char USB_MOUNT_POINT[] = "/usb";
    constexpr char LOCAL_MOUNT_POINT[] = "/local";
    constexpr char LOCAL_PARTITION_LABEL[] = "littlefs";
    constexpr char BACKEND_SNAPSHOT_PATH[] = "/local/backend_snapshot.json";
    constexpr char BACKEND_SNAPSHOT_TEMP_PATH[] = "/local/backend_snapshot.tmp";
    constexpr size_t MAX_BACKEND_SNAPSHOT_SIZE = 256 * 1024;
    constexpr size_t SD_DMA_BUFFER_SIZE = 8 * 1024;
    constexpr TickType_t CARD_POLL_PERIOD = pdMS_TO_TICKS(30000);
    constexpr size_t WAV_BLOCK_SAMPLES = 320;

    SemaphoreHandle_t storage_mutex = nullptr;
    sdmmc_card_t *card = nullptr;
    void *sd_dma_buffer = nullptr;
    msc_host_device_handle_t usb_device = nullptr;
    msc_host_device_handle_t pending_usb_disconnect = nullptr;
    msc_host_vfs_handle_t usb_vfs = nullptr;
    std::atomic_bool card_available{false};
    std::atomic_bool usb_storage_available{false};
    std::atomic_bool usb_msc_driver_installed{false};
    std::atomic_bool local_storage_available{false};
    bool spi_bus_ready = false;
    int last_notified_state = -1;
    int last_notified_media_state = -1;

    esp_err_t unmount_card_locked();

    esp_err_t initialize_local_storage()
    {
        esp_vfs_spiffs_conf_t config{};
        config.base_path = LOCAL_MOUNT_POINT;
        config.partition_label = LOCAL_PARTITION_LABEL;
        config.max_files = 8;
        config.format_if_mount_failed = true;
        const esp_err_t result = esp_vfs_spiffs_register(&config);
        if (result != ESP_OK)
        {
            ESP_LOGE(TAG, "Cannot mount onboard flash storage: %s", esp_err_to_name(result));
            return result;
        }
        size_t total_bytes = 0;
        size_t used_bytes = 0;
        const esp_err_t info_result = esp_spiffs_info(LOCAL_PARTITION_LABEL, &total_bytes, &used_bytes);
        if (info_result != ESP_OK)
        {
            ESP_LOGE(TAG, "Cannot query onboard flash storage: %s", esp_err_to_name(info_result));
            esp_vfs_spiffs_unregister(LOCAL_PARTITION_LABEL);
            return info_result;
        }
        local_storage_available.store(true);
        ESP_LOGI(TAG, "Onboard flash memory ready at %s (%u/%u bytes used)",
                 LOCAL_MOUNT_POINT, static_cast<unsigned>(used_bytes), static_cast<unsigned>(total_bytes));
        return ESP_OK;
    }

    bool safe_relative_path(const char *path)
    {
        if (path == nullptr || path[0] == '\0' || path[0] == '/' || std::strstr(path, "..") != nullptr)
        {
            return false;
        }
        for (const char *cursor = path; *cursor != '\0'; ++cursor)
        {
            const unsigned char value = static_cast<unsigned char>(*cursor);
            if (!(std::isalnum(value) || *cursor == '/' || *cursor == '_' || *cursor == '-' || *cursor == '.'))
            {
                return false;
            }
        }
        return true;
    }

    bool safe_browser_path(const char *path, bool allow_root)
    {
        if (path == nullptr || (!allow_root && path[0] == '\0') ||
            path[0] == '/' || std::strstr(path, "..") != nullptr)
        {
            return false;
        }
        if (path[0] == '\0')
            return allow_root;
        const char *segment = path;
        for (const char *cursor = path;; ++cursor)
        {
            const unsigned char value = static_cast<unsigned char>(*cursor);
            if (*cursor != '\0' && *cursor != '/' &&
                !(std::isalnum(value) || *cursor == '_' || *cursor == '-' ||
                  *cursor == '.' || *cursor == ' '))
            {
                return false;
            }
            if (*cursor == '/' || *cursor == '\0')
            {
                const size_t length = static_cast<size_t>(cursor - segment);
                if (length == 0 || (length == 1 && segment[0] == '.'))
                    return false;
                if (*cursor == '\0')
                    break;
                segment = cursor + 1;
            }
        }
        return true;
    }

    bool safe_upload_path(const char *path)
    {
        if (!safe_relative_path(path))
            return false;
        if (std::strncmp(path, "models/", 7) != 0 &&
            std::strncmp(path, "audio/", 6) != 0 &&
            std::strncmp(path, "kb/", 3) != 0 &&
            std::strcmp(path, "kb_index.csv") != 0)
        {
            return false;
        }
        const char *segment = path;
        for (const char *cursor = path;; ++cursor)
        {
            if (*cursor == '/' || *cursor == '\0')
            {
                const size_t length = static_cast<size_t>(cursor - segment);
                if (length == 0 || (length == 1 && segment[0] == '.'))
                    return false;
                if (*cursor == '\0')
                    break;
                segment = cursor + 1;
            }
        }
        return true;
    }

    esp_err_t ensure_parent_directories(const char *path)
    {
        char directory[256]{};
        const int written = std::snprintf(directory, sizeof(directory), "%s", path);
        if (written < 0 || static_cast<size_t>(written) >= sizeof(directory))
            return ESP_ERR_INVALID_SIZE;
        for (char *cursor = std::strchr(directory + 4, '/'); cursor != nullptr;
             cursor = std::strchr(cursor + 1, '/'))
        {
            *cursor = '\0';
            if (mkdir(directory, 0775) != 0 && errno != EEXIST)
                return ESP_FAIL;
            *cursor = '/';
        }
        return ESP_OK;
    }

    esp_err_t initialize_spi_bus()
    {
        if (spi_bus_ready)
            return ESP_OK;
        spi_bus_config_t bus_config{};
        bus_config.mosi_io_num = HardwareConfig::Storage::MOSI;
        bus_config.miso_io_num = HardwareConfig::Storage::MISO;
        bus_config.sclk_io_num = HardwareConfig::Storage::SCK;
        bus_config.quadwp_io_num = -1;
        bus_config.quadhd_io_num = -1;
        bus_config.max_transfer_sz = 40 * 1024;
        const esp_err_t result = spi_bus_initialize(
            HardwareConfig::Storage::SPI_HOST, &bus_config, SPI_DMA_CH_AUTO);
        if (result == ESP_OK || result == ESP_ERR_INVALID_STATE)
        {
            spi_bus_ready = true;
            return ESP_OK;
        }
        return result;
    }



    esp_err_t mount_card_locked()
    {
        if (card_available.load())
            return ESP_OK;
        if (card != nullptr)
            return ESP_ERR_INVALID_STATE;
        if (sd_dma_buffer == nullptr)
        {
            sd_dma_buffer = heap_caps_malloc(
                SD_DMA_BUFFER_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
            if (sd_dma_buffer == nullptr)
            {
                ESP_LOGE(TAG, "Cannot reserve an internal DMA buffer for microSD reads");
                return ESP_ERR_NO_MEM;
            }
        }

        sdmmc_host_t host = SDSPI_HOST_DEFAULT();
        host.slot = HardwareConfig::Storage::SPI_HOST;
        host.max_freq_khz = HardwareConfig::Storage::SPI_FREQUENCY_HZ / 1000;
        host.unaligned_multi_block_rw_max_chunk_size =
            SD_DMA_BUFFER_SIZE / 512;
        host.dma_aligned_buffer = sd_dma_buffer;

        sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
        slot.host_id = HardwareConfig::Storage::SPI_HOST;
        slot.gpio_cs = HardwareConfig::Storage::CS;
        slot.gpio_cd = GPIO_NUM_NC;
        slot.gpio_wp = GPIO_NUM_NC;

        esp_vfs_fat_mount_config_t mount_config{};
        mount_config.format_if_mount_failed = false;
        mount_config.max_files = 8;
        mount_config.allocation_unit_size = 16 * 1024;

        const esp_err_t result = esp_vfs_fat_sdspi_mount(
            MOUNT_POINT, &host, &slot, &mount_config, &card);
        if (result != ESP_OK)
        {
            heap_caps_free(sd_dma_buffer);
            sd_dma_buffer = nullptr;
            return result;
        }
        card_available.store(true);
        sdmmc_card_print_info(stdout, card);
        ESP_LOGI(TAG, "microSD mounted at %s", MOUNT_POINT);
        return ESP_OK;
    }

    esp_err_t unmount_card_locked()
    {
        if (card == nullptr)
            return ESP_OK;
        const esp_err_t result = esp_vfs_fat_sdcard_unmount(MOUNT_POINT, card);
        if (result == ESP_OK)
        {
            card = nullptr;
            card_available.store(false);
            heap_caps_free(sd_dma_buffer);
            sd_dma_buffer = nullptr;
        }
        return result;
    }

    struct StorageLock
    {
        bool locked;

        explicit StorageLock(TickType_t timeout)
            : locked(storage_mutex != nullptr && xSemaphoreTake(storage_mutex, timeout) == pdTRUE) {}

        ~StorageLock()
        {
            if (locked)
                xSemaphoreGive(storage_mutex);
        }

        void unlock()
        {
            if (locked)
            {
                xSemaphoreGive(storage_mutex);
                locked = false;
            }
        }
    };

    void notify_card_state(bool models_ready, esp_err_t reason);

    bool model_assets_ready(const char *root)
    {
        char path[96]{};
        struct stat info{};
        const auto regular_file_exists = [&](const char *relative_path)
        {
            const int length = std::snprintf(path, sizeof(path), "%s/%s", root, relative_path);
            return length >= 0 && static_cast<size_t>(length) < sizeof(path) &&
                   stat(path, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0;
        };
        return regular_file_exists("wn10_en_heybuddy/_MODEL_INFO_") &&
               regular_file_exists("wn10_en_heybuddy/wn10_data") &&
               regular_file_exists("mn7_en/_MODEL_INFO_") &&
               regular_file_exists("mn7_en/mn7_data") &&
               regular_file_exists("fst/commands_en.txt");
    }

    void on_usb_msc_event(const msc_host_event_t *event, void *)
    {
        if (event == nullptr)
            return;
        StorageLock lock(portMAX_DELAY);
        if (!lock.locked)
        {
            ESP_LOGE(TAG, "Cannot lock storage while handling USB mass-storage event");
            return;
        }

        if (event->event == msc_host_event_t::MSC_DEVICE_CONNECTED)
        {
            if (usb_device != nullptr)
            {
                ESP_LOGW(TAG, "Ignoring additional USB mass-storage device; only one drive is supported");
                return;
            }
            msc_host_device_handle_t device = nullptr;
            esp_err_t result = msc_host_install_device(event->device.address, &device);
            if (result != ESP_OK)
            {
                ESP_LOGE(TAG, "Cannot initialize USB mass-storage device: %s", esp_err_to_name(result));
                return;
            }
            msc_host_device_info_t info{};
            result = msc_host_get_device_info(device, &info);
            if (result != ESP_OK)
            {
                ESP_LOGE(TAG, "Cannot read USB mass-storage device info: %s", esp_err_to_name(result));
            }
            else
            {
                ESP_LOGI(TAG, "USB flash detected: VID=%04x PID=%04x sectors=%lu size=%lu",
                         static_cast<unsigned>(info.idVendor), static_cast<unsigned>(info.idProduct),
                         static_cast<unsigned long>(info.sector_count),
                         static_cast<unsigned long>(info.sector_size));
            }

            esp_vfs_fat_mount_config_t mount_config{};
            mount_config.format_if_mount_failed = false;
            mount_config.max_files = 8;
            mount_config.allocation_unit_size = 16 * 1024;
            msc_host_vfs_handle_t vfs = nullptr;
            const esp_err_t mount_result = msc_host_vfs_register(
                device, USB_MOUNT_POINT, &mount_config, &vfs);
            if (mount_result != ESP_OK)
            {
                ESP_LOGE(TAG, "Cannot mount USB flash at %s (use FAT32): %s",
                         USB_MOUNT_POINT, esp_err_to_name(mount_result));
                const esp_err_t uninstall_result = msc_host_uninstall_device(device);
                if (uninstall_result != ESP_OK)
                {
                    ESP_LOGE(TAG, "Cannot release unmounted USB drive: %s",
                             esp_err_to_name(uninstall_result));
                }
                return;
            }
            usb_device = device;
            usb_vfs = vfs;
            usb_storage_available.store(true);
            ESP_LOGI(TAG, "USB flash mounted for assistant assets at %s", USB_MOUNT_POINT);
            lock.unlock();
            notify_card_state(DeviceStorage::speech_models_ready(), ESP_OK);
            return;
        }

        if (event->event == msc_host_event_t::MSC_DEVICE_DISCONNECTED &&
            event->device.handle == usb_device)
        {
            usb_storage_available.store(false);
            pending_usb_disconnect = event->device.handle;
            ESP_LOGW(TAG, "USB flash removal detected; deferring filesystem cleanup until event handling returns");
            lock.unlock();
        }
    }

    void cleanup_disconnected_usb()
    {
        StorageLock lock(portMAX_DELAY);
        if (!lock.locked || pending_usb_disconnect == nullptr)
            return;
        if (pending_usb_disconnect != usb_device)
        {
            ESP_LOGE(TAG, "USB disconnect handle no longer matches the mounted device");
            pending_usb_disconnect = nullptr;
            return;
        }

        if (usb_vfs != nullptr)
        {
            const esp_err_t result = msc_host_vfs_unregister(usb_vfs);
            if (result != ESP_OK)
                ESP_LOGE(TAG, "Cannot unmount disconnected USB flash: %s", esp_err_to_name(result));
            usb_vfs = nullptr;
        }
        const esp_err_t result = msc_host_uninstall_device(usb_device);
        if (result != ESP_OK)
            ESP_LOGE(TAG, "Cannot release disconnected USB drive: %s", esp_err_to_name(result));
        usb_device = nullptr;
        pending_usb_disconnect = nullptr;
        ESP_LOGW(TAG, "USB flash disconnected");
        lock.unlock();
        notify_card_state(DeviceStorage::speech_models_ready(), ESP_ERR_NOT_FOUND);
    }

    void notify_card_state(bool models_ready, esp_err_t reason)
    {
        const int state = models_ready ? 1 : 0;
        const int media_state = (usb_storage_available.load() ? 1 : 0) |
                                (card_available.load() ? 2 : 0);
        if (state == last_notified_state && media_state == last_notified_media_state)
            return;
        const bool models_changed = state != last_notified_state;
        last_notified_state = state;
        last_notified_media_state = media_state;
        const char *title = usb_storage_available.load() ? "USB DRIVE CONNECTED" :
                            card_available.load() ? "MICROSD CONNECTED" : "LOCAL STORAGE";
        const char *detail = models_ready ? "MODEL FILES FOUND" :
                             (reason == ESP_OK ? "DRIVE READY; NO MODEL SET FOUND" :
                              esp_err_to_name(reason));
        const char *items[] = {
            usb_storage_available.load() ? "USB drive mounted at /usb" : "USB drive not connected",
            card_available.load() ? "microSD mounted at /sd" : "microSD not detected",
            models_ready ? "Offline model files found" : "No offline speech models found",
        };
        const esp_err_t display_result = DeviceDisplay::set_dashboard(
            "storage", title, detail, items, 3, 0, 0, 0, 0, 0,
            (usb_storage_available.load() || card_available.load()) ? "💾" : "⚠️", 3000);
        if (display_result != ESP_OK)
        {
            ESP_LOGW(TAG, "Could not show card status: %s", esp_err_to_name(display_result));
        }
        if (models_changed)
        {
            const esp_err_t sound_result = AudioI2S::queue_sound_effect(
                models_ready ? "notification" : "error");
            if (sound_result != ESP_OK)
            {
                ESP_LOGW(TAG, "Could not play card status tone: %s", esp_err_to_name(sound_result));
            }
        }
    }

    void card_monitor_task(void *)
    {
        TickType_t last_mount_log = 0;
        while (true)
        {
            bool inserted = false;
            esp_err_t card_result = ESP_ERR_TIMEOUT;
            if (xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(250)) == pdTRUE)
            {
                if (card != nullptr)
                {
                    card_result = sdmmc_get_status(card);
                    inserted = card_result == ESP_OK;
                    card_available.store(inserted);
                    if (!inserted)
                    {
                        const esp_err_t unmount_result = unmount_card_locked();
                        if (unmount_result != ESP_OK)
                        {
                            ESP_LOGW(TAG, "Cannot release unavailable microSD handle: %s",
                                     esp_err_to_name(unmount_result));
                        }
                        const TickType_t now = xTaskGetTickCount();
                        if (last_mount_log == 0 || now - last_mount_log >= pdMS_TO_TICKS(30000))
                        {
                            ESP_LOGW(TAG, "microSD status probe failed; files are temporarily unavailable: %s",
                                     esp_err_to_name(card_result));
                            last_mount_log = now;
                        }
                    }
                }
                else
                {
                    const esp_err_t mount_result = mount_card_locked();
                    card_result = mount_result;
                    inserted = mount_result == ESP_OK;
                    if (!inserted)
                    {
                        const TickType_t now = xTaskGetTickCount();
                        if (last_mount_log == 0 || now - last_mount_log >= pdMS_TO_TICKS(30000))
                        {
                            ESP_LOGI(TAG, "microSD not available yet: %s", esp_err_to_name(mount_result));
                            last_mount_log = now;
                        }
                    }
                }
                xSemaphoreGive(storage_mutex);
            }
            const bool assets_ok = DeviceStorage::speech_models_ready();
            const esp_err_t status_reason = assets_ok ? ESP_OK : card_result;
            notify_card_state(assets_ok, status_reason);
            vTaskDelay(CARD_POLL_PERIOD);
        }
    }

    size_t split_words(const char *text, char words[][32], size_t maximum)
    {
        if (text == nullptr)
            return 0;
        size_t count = 0;
        size_t length = 0;
        for (const char *cursor = text;; ++cursor)
        {
            const unsigned char value = static_cast<unsigned char>(*cursor);
            if (std::isalnum(value))
            {
                if (count < maximum && length < 31)
                {
                    words[count][length++] = static_cast<char>(std::tolower(value));
                }
            }
            else if (length != 0 || *cursor == '\0')
            {
                if (length != 0)
                {
                    words[count][length] = '\0';
                    ++count;
                    length = 0;
                    if (count == maximum)
                        return count;
                }
                if (*cursor == '\0')
                    break;
            }
        }
        return count;
    }

    bool contains_word(const char *text, const char *word)
    {
        if (text == nullptr || word == nullptr || word[0] == '\0')
            return false;
        const size_t word_length = std::strlen(word);
        for (const char *match = text; (match = std::strstr(match, word)) != nullptr; ++match)
        {
            const bool left = match == text || !std::isalnum(static_cast<unsigned char>(match[-1]));
            const bool right = !std::isalnum(static_cast<unsigned char>(match[word_length]));
            if (left && right)
                return true;
        }
        return false;
    }

    int overlap_score(const char *text, char words[][32], size_t count)
    {
        int score = 0;
        for (size_t index = 0; index < count; ++index)
        {
            if (contains_word(text, words[index]))
                ++score;
        }
        return score;
    }

    uint16_t read_le16(const uint8_t *bytes)
    {
        return static_cast<uint16_t>(bytes[0]) |
               static_cast<uint16_t>(static_cast<uint16_t>(bytes[1]) << 8);
    }

    uint32_t read_le32(const uint8_t *bytes)
    {
        return static_cast<uint32_t>(bytes[0]) |
               (static_cast<uint32_t>(bytes[1]) << 8) |
               (static_cast<uint32_t>(bytes[2]) << 16) |
               (static_cast<uint32_t>(bytes[3]) << 24);
    }

    esp_err_t append_file_locked(const char *relative_path, const char *text)
    {
        if (!safe_relative_path(relative_path) || text == nullptr)
            return ESP_ERR_INVALID_ARG;
        char path[128]{};
        const int written = std::snprintf(path, sizeof(path), "/local/%s", relative_path);
        if (written < 0 || static_cast<size_t>(written) >= sizeof(path))
            return ESP_ERR_INVALID_SIZE;
        FILE *file = std::fopen(path, "a");
        if (file == nullptr)
            return ESP_FAIL;
        const bool success = std::fprintf(file, "%s\n", text) >= 0;
        const int close_result = std::fclose(file);
        return success && close_result == 0 ? ESP_OK : ESP_FAIL;
    }

    esp_err_t list_file_locked(const char *relative_path, char (*items)[64],
                               size_t maximum, size_t *count, size_t *total_count)
    {
        if (!safe_relative_path(relative_path) || items == nullptr || maximum == 0 ||
            count == nullptr || total_count == nullptr)
        {
            return ESP_ERR_INVALID_ARG;
        }
        *count = 0;
        *total_count = 0;
        if (!local_storage_available.load())
            return ESP_ERR_INVALID_STATE;

        char path[128]{};
        const int written = std::snprintf(path, sizeof(path), "/local/%s", relative_path);
        if (written < 0 || static_cast<size_t>(written) >= sizeof(path))
            return ESP_ERR_INVALID_SIZE;
        FILE *file = std::fopen(path, "r");
        if (file == nullptr)
            return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;

        char line[128]{};
        while (std::fgets(line, sizeof(line), file) != nullptr)
        {
            line[std::strcspn(line, "\r\n")] = '\0';
            if (line[0] == '\0')
                continue;
            if (*count < maximum)
            {
                std::snprintf(items[*count], 64, "%.63s", line);
                ++*count;
            }
            ++*total_count;
        }
        const bool read_failed = std::ferror(file) != 0;
        std::fclose(file);
        if (read_failed)
            return ESP_FAIL;
        return *total_count == 0 ? ESP_ERR_NOT_FOUND : ESP_OK;
    }

    FILE *open_asset_file_locked(const char *relative_path, const char *mode)
    {
        if (!safe_relative_path(relative_path) ||
            (std::strcmp(mode, "r") != 0 && std::strcmp(mode, "rb") != 0))
        {
            return nullptr;
        }
        char path[160]{};
        constexpr const char *roots[] = {LOCAL_MOUNT_POINT, MOUNT_POINT, USB_MOUNT_POINT};
        int last_error = ENOENT;
        for (const char *root : roots)
        {
            if ((std::strcmp(root, LOCAL_MOUNT_POINT) == 0 && !local_storage_available.load()) ||
                (std::strcmp(root, MOUNT_POINT) == 0 && !card_available.load()) ||
                (std::strcmp(root, USB_MOUNT_POINT) == 0 && !usb_storage_available.load()))
            {
                continue;
            }
            const int written = std::snprintf(path, sizeof(path), "%s/%s", root, relative_path);
            if (written < 0 || static_cast<size_t>(written) >= sizeof(path))
                continue;
            FILE *file = std::fopen(path, mode);
            if (file != nullptr)
                return file;
            if (errno != ENOENT)
                last_error = errno;
        }
        errno = last_error;
        return nullptr;
    }

} // namespace

namespace DeviceStorage
{

    esp_err_t initialize()
    {
        if (storage_mutex == nullptr)
            storage_mutex = xSemaphoreCreateMutex();
        if (storage_mutex == nullptr)
            return ESP_ERR_NO_MEM;
        const esp_err_t local_result = initialize_local_storage();
        if (local_result != ESP_OK)
            return local_result;
        const esp_err_t bus_result = initialize_spi_bus();
        if (bus_result != ESP_OK)
        {
            ESP_LOGW(TAG, "External SD models are unavailable because SPI could not be initialized: %s",
                     esp_err_to_name(bus_result));
            notify_card_state(false, bus_result);
            return ESP_OK;
        }
        ESP_LOGI(TAG, "Probing microSD: SPI%d SCK=%d MOSI=%d MISO=%d CS=%d at %u Hz",
                 static_cast<int>(HardwareConfig::Storage::SPI_HOST),
                 static_cast<int>(HardwareConfig::Storage::SCK),
                 static_cast<int>(HardwareConfig::Storage::MOSI),
                 static_cast<int>(HardwareConfig::Storage::MISO),
                 static_cast<int>(HardwareConfig::Storage::CS),
                 static_cast<unsigned>(HardwareConfig::Storage::SPI_FREQUENCY_HZ));
        if (xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(500)) != pdTRUE)
            return ESP_ERR_TIMEOUT;
        const esp_err_t mount_result = mount_card_locked();
        xSemaphoreGive(storage_mutex);
        if (mount_result != ESP_OK)
        {
            ESP_LOGI(TAG, "microSD is not mounted at boot: %s", esp_err_to_name(mount_result));
        }
        if (xTaskCreateWithCaps(card_monitor_task, "sd_card_monitor", 4096, nullptr,
                                configMAX_PRIORITIES - 5, nullptr,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
        {
            return ESP_ERR_NO_MEM;
        }
        if (mount_result == ESP_OK)
            notify_card_state(speech_models_ready(), ESP_OK);
        return ESP_OK;
    }

    bool available()
    {
        return local_storage_available.load();
    }

    bool sd_card_available()
    {
        return card_available.load();
    }

    bool usb_msc_available()
    {
        return usb_storage_available.load();
    }

    bool speech_models_ready()
    {
        char path[48]{};
        return speech_models_root(path, sizeof(path)) == ESP_OK;
    }

    esp_err_t list_sd_directory(
        const char *relative_path,
        SdDirectoryEntry *entries,
        size_t capacity,
        size_t *count)
    {
        if (entries == nullptr || capacity == 0 || count == nullptr ||
            !safe_browser_path(relative_path, true))
        {
            return ESP_ERR_INVALID_ARG;
        }
        *count = 0;
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        if (!card_available.load())
        {
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_INVALID_STATE;
        }

        char directory_path[256]{};
        const int written = std::snprintf(
            directory_path, sizeof(directory_path), "%s%s%s", MOUNT_POINT,
            relative_path[0] == '\0' ? "" : "/", relative_path);
        if (written < 0 || static_cast<size_t>(written) >= sizeof(directory_path))
        {
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_INVALID_SIZE;
        }
        DIR *directory = opendir(directory_path);
        if (directory == nullptr)
        {
            xSemaphoreGive(storage_mutex);
            return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
        }

        esp_err_t result = ESP_OK;
        while (dirent *entry = readdir(directory))
        {
            if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0)
                continue;
            const size_t name_length = std::strlen(entry->d_name);
            if (name_length == 0 || name_length >= SD_DIRECTORY_ENTRY_NAME_LENGTH)
                continue;

            char child_relative[256]{};
            const int child_length = relative_path[0] == '\0'
                                         ? std::snprintf(child_relative, sizeof(child_relative), "%s", entry->d_name)
                                         : std::snprintf(
                                               child_relative, sizeof(child_relative), "%s/%s",
                                               relative_path, entry->d_name);
            if (child_length < 0 || static_cast<size_t>(child_length) >= sizeof(child_relative) ||
                !safe_browser_path(child_relative, false))
            {
                continue;
            }

            char child_path[320]{};
            const int path_length = std::snprintf(child_path, sizeof(child_path), "/sd/%s", child_relative);
            struct stat info{};
            if (path_length < 0 || static_cast<size_t>(path_length) >= sizeof(child_path) ||
                stat(child_path, &info) != 0)
            {
                result = ESP_FAIL;
                break;
            }
            if (!S_ISDIR(info.st_mode) && !S_ISREG(info.st_mode))
                continue;
            if (*count == capacity)
            {
                result = ESP_ERR_INVALID_SIZE;
                break;
            }
            SdDirectoryEntry &item = entries[*count];
            std::memcpy(item.name, entry->d_name, name_length + 1);
            item.size = S_ISREG(info.st_mode) ? static_cast<size_t>(info.st_size) : 0;
            item.is_directory = S_ISDIR(info.st_mode);
            ++*count;
        }
        closedir(directory);
        xSemaphoreGive(storage_mutex);
        return result;
    }

    esp_err_t get_sd_file_size(const char *relative_path, size_t *size)
    {
        if (size == nullptr || !safe_browser_path(relative_path, false))
            return ESP_ERR_INVALID_ARG;
        *size = 0;
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        if (!card_available.load())
        {
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_INVALID_STATE;
        }

        char path[256]{};
        const int written = std::snprintf(path, sizeof(path), "/sd/%s", relative_path);
        struct stat info{};
        const esp_err_t result =
            written >= 0 && static_cast<size_t>(written) < sizeof(path) && stat(path, &info) == 0 &&
                    S_ISREG(info.st_mode)
                ? ESP_OK
                : ESP_ERR_NOT_FOUND;
        if (result == ESP_OK)
            *size = static_cast<size_t>(info.st_size);
        xSemaphoreGive(storage_mutex);
        return result;
    }

    esp_err_t read_sd_file_chunk(
        const char *relative_path,
        size_t offset,
        uint8_t *output,
        size_t capacity,
        size_t *bytes_read)
    {
        if (!safe_browser_path(relative_path, false) || output == nullptr || bytes_read == nullptr ||
            capacity == 0 || capacity > SD_READ_CHUNK_MAX)
        {
            return ESP_ERR_INVALID_ARG;
        }
        *bytes_read = 0;
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        if (!card_available.load())
        {
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_INVALID_STATE;
        }

        char path[256]{};
        const int written = std::snprintf(path, sizeof(path), "/sd/%s", relative_path);
        FILE *file = written >= 0 && static_cast<size_t>(written) < sizeof(path)
                         ? std::fopen(path, "rb")
                         : nullptr;
        if (file == nullptr)
        {
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_NOT_FOUND;
        }
        const bool seek_failed = offset > static_cast<size_t>(LONG_MAX) ||
                                 std::fseek(file, static_cast<long>(offset), SEEK_SET) != 0;
        const size_t count = seek_failed ? 0 : std::fread(output, 1, capacity, file);
        const bool read_failed = std::ferror(file) != 0;
        std::fclose(file);
        xSemaphoreGive(storage_mutex);
        if (seek_failed || read_failed)
            return ESP_FAIL;
        *bytes_read = count;
        return ESP_OK;
    }

    esp_err_t get_local_usage_log_size(size_t *size)
    {
        if (size == nullptr)
            return ESP_ERR_INVALID_ARG;
        *size = 0;
        StorageLock lock(pdMS_TO_TICKS(1000));
        if (!lock.locked)
            return ESP_ERR_TIMEOUT;
        if (!local_storage_available.load())
            return ESP_ERR_INVALID_STATE;

        struct stat info{};
        if (stat("/local/usage.csv", &info) != 0 || !S_ISREG(info.st_mode))
            return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
        *size = static_cast<size_t>(info.st_size);
        return ESP_OK;
    }

    esp_err_t read_local_usage_log_chunk(
        size_t offset,
        uint8_t *output,
        size_t capacity,
        size_t *bytes_read)
    {
        if (output == nullptr || bytes_read == nullptr ||
            capacity == 0 || capacity > SD_READ_CHUNK_MAX)
        {
            return ESP_ERR_INVALID_ARG;
        }
        *bytes_read = 0;
        StorageLock lock(pdMS_TO_TICKS(1000));
        if (!lock.locked)
            return ESP_ERR_TIMEOUT;
        if (!local_storage_available.load())
            return ESP_ERR_INVALID_STATE;

        FILE *file = std::fopen("/local/usage.csv", "rb");
        if (file == nullptr)
            return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
        const bool seek_failed = offset > static_cast<size_t>(LONG_MAX) ||
                                 std::fseek(file, static_cast<long>(offset), SEEK_SET) != 0;
        const size_t count = seek_failed ? 0 : std::fread(output, 1, capacity, file);
        const bool read_failed = std::ferror(file) != 0;
        std::fclose(file);
        if (seek_failed || read_failed)
            return ESP_FAIL;
        *bytes_read = count;
        return ESP_OK;
    }

    esp_err_t list_usb_directory(
        const char *relative_path,
        SdDirectoryEntry *entries,
        size_t capacity,
        size_t *count)
    {
        if (!safe_browser_path(relative_path, true) || entries == nullptr ||
            capacity == 0 || count == nullptr)
        {
            return ESP_ERR_INVALID_ARG;
        }
        *count = 0;
        StorageLock lock(pdMS_TO_TICKS(1000));
        if (!lock.locked)
            return ESP_ERR_TIMEOUT;
        if (!usb_storage_available.load())
            return ESP_ERR_INVALID_STATE;

        char directory_path[256]{};
        const int written = std::snprintf(
            directory_path, sizeof(directory_path), "%s%s%s",
            USB_MOUNT_POINT, relative_path[0] == '\0' ? "" : "/", relative_path);
        if (written < 0 || static_cast<size_t>(written) >= sizeof(directory_path))
            return ESP_ERR_INVALID_SIZE;
        DIR *directory = opendir(directory_path);
        if (directory == nullptr)
            return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;

        esp_err_t result = ESP_OK;
        while (dirent *entry = readdir(directory))
        {
            if (std::strcmp(entry->d_name, ".") == 0 ||
                std::strcmp(entry->d_name, "..") == 0 ||
                !safe_browser_path(entry->d_name, false))
            {
                continue;
            }
            const size_t name_length = std::strlen(entry->d_name);
            if (name_length >= SD_DIRECTORY_ENTRY_NAME_LENGTH)
                continue;

            char child_path[320]{};
            const int child_length = std::snprintf(
                child_path, sizeof(child_path), "%s/%s", directory_path, entry->d_name);
            struct stat info{};
            if (child_length < 0 || static_cast<size_t>(child_length) >= sizeof(child_path) ||
                stat(child_path, &info) != 0)
            {
                result = ESP_FAIL;
                break;
            }
            if (!S_ISDIR(info.st_mode) && !S_ISREG(info.st_mode))
                continue;
            if (*count == capacity)
            {
                result = ESP_ERR_INVALID_SIZE;
                break;
            }
            SdDirectoryEntry &item = entries[*count];
            std::memcpy(item.name, entry->d_name, name_length + 1);
            item.size = S_ISREG(info.st_mode) ? static_cast<size_t>(info.st_size) : 0;
            item.is_directory = S_ISDIR(info.st_mode);
            ++*count;
        }
        closedir(directory);
        return result;
    }

    esp_err_t get_usb_file_size(const char *relative_path, size_t *size)
    {
        if (size == nullptr || !safe_browser_path(relative_path, false))
            return ESP_ERR_INVALID_ARG;
        *size = 0;
        StorageLock lock(pdMS_TO_TICKS(1000));
        if (!lock.locked)
            return ESP_ERR_TIMEOUT;
        if (!usb_storage_available.load())
            return ESP_ERR_INVALID_STATE;

        char path[256]{};
        const int written = std::snprintf(
            path, sizeof(path), "%s/%s", USB_MOUNT_POINT, relative_path);
        struct stat info{};
        if (written < 0 || static_cast<size_t>(written) >= sizeof(path))
            return ESP_ERR_INVALID_SIZE;
        if (stat(path, &info) != 0 || !S_ISREG(info.st_mode))
            return ESP_ERR_NOT_FOUND;
        *size = static_cast<size_t>(info.st_size);
        return ESP_OK;
    }

    esp_err_t read_usb_file_chunk(
        const char *relative_path,
        size_t offset,
        uint8_t *output,
        size_t capacity,
        size_t *bytes_read)
    {
        if (!safe_browser_path(relative_path, false) || output == nullptr ||
            bytes_read == nullptr || capacity == 0 || capacity > SD_READ_CHUNK_MAX)
        {
            return ESP_ERR_INVALID_ARG;
        }
        *bytes_read = 0;
        StorageLock lock(pdMS_TO_TICKS(1000));
        if (!lock.locked)
            return ESP_ERR_TIMEOUT;
        if (!usb_storage_available.load())
            return ESP_ERR_INVALID_STATE;

        char path[256]{};
        const int written = std::snprintf(
            path, sizeof(path), "%s/%s", USB_MOUNT_POINT, relative_path);
        if (written < 0 || static_cast<size_t>(written) >= sizeof(path))
            return ESP_ERR_INVALID_SIZE;
        FILE *file = std::fopen(path, "rb");
        if (file == nullptr)
            return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
        const bool seek_failed = offset > static_cast<size_t>(LONG_MAX) ||
                                 std::fseek(file, static_cast<long>(offset), SEEK_SET) != 0;
        const size_t count = seek_failed ? 0 : std::fread(output, 1, capacity, file);
        const bool read_failed = std::ferror(file) != 0;
        std::fclose(file);
        if (seek_failed || read_failed)
            return ESP_FAIL;
        *bytes_read = count;
        return ESP_OK;
    }

    esp_err_t speech_models_root(char *path, size_t capacity)
    {
        if (path == nullptr || capacity == 0)
            return ESP_ERR_INVALID_ARG;
        path[0] = '\0';
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(250)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }

        const char *root = nullptr;
        if (card_available.load() && model_assets_ready("/sd/models"))
        {
            root = "/sd/models";
        }
        else if (usb_storage_available.load() && model_assets_ready("/usb/models"))
        {
            root = "/usb/models";
        }
        if (root == nullptr)
        {
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_NOT_FOUND;
        }
        const int written = std::snprintf(path, capacity, "%s", root);
        xSemaphoreGive(storage_mutex);
        if (written < 0 || static_cast<size_t>(written) >= capacity)
        {
            path[0] = '\0';
            return ESP_ERR_INVALID_SIZE;
        }
        return ESP_OK;
    }

    esp_err_t start_usb_msc()
    {
        if (storage_mutex == nullptr)
            return ESP_ERR_INVALID_STATE;
        if (usb_msc_driver_installed.load())
            return ESP_OK;

        msc_host_driver_config_t config{};
        config.create_backround_task = false;
        config.callback = on_usb_msc_event;
        config.callback_arg = nullptr;
        const esp_err_t result = msc_host_install(&config);
        if (result == ESP_OK || result == ESP_ERR_INVALID_STATE)
        {
            usb_msc_driver_installed.store(true);
            ESP_LOGI(TAG, "USB mass-storage host ready (result=%s)", esp_err_to_name(result));
            return ESP_OK;
        }
        ESP_LOGE(TAG, "msc_host_install failed: %s", esp_err_to_name(result));
        return result;
    }

    esp_err_t poll_usb_msc_events(uint32_t timeout_ms)
    {
        if (!usb_msc_driver_installed.load())
            return ESP_OK;
        const esp_err_t result = msc_host_handle_events(pdMS_TO_TICKS(timeout_ms));
        cleanup_disconnected_usb();
        return result == ESP_ERR_TIMEOUT ? ESP_OK : result;
    }

    esp_err_t save_backend_snapshot(const char *json, size_t length)
    {
        if (json == nullptr || length == 0 || length > MAX_BACKEND_SNAPSHOT_SIZE)
        {
            return ESP_ERR_INVALID_SIZE;
        }
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        if (!local_storage_available.load())
        {
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_INVALID_STATE;
        }
        FILE *file = std::fopen(BACKEND_SNAPSHOT_TEMP_PATH, "wb");
        if (file == nullptr)
        {
            xSemaphoreGive(storage_mutex);
            return ESP_FAIL;
        }
        const size_t written = std::fwrite(json, 1, length, file);
        const bool flush_failed = std::fflush(file) != 0;
        const bool close_failed = std::fclose(file) != 0;
        esp_err_t result = written == length && !flush_failed && !close_failed ? ESP_OK : ESP_FAIL;
        if (result == ESP_OK && std::rename(BACKEND_SNAPSHOT_TEMP_PATH, BACKEND_SNAPSHOT_PATH) != 0)
        {
            result = ESP_FAIL;
        }
        if (result != ESP_OK)
            std::remove(BACKEND_SNAPSHOT_TEMP_PATH);
        xSemaphoreGive(storage_mutex);
        return result;
    }

    esp_err_t begin_file_upload(const char *relative_path, size_t expected_size, FileUpload **upload)
    {
        if (upload == nullptr || !safe_upload_path(relative_path) || expected_size > MAX_FILE_UPLOAD_SIZE)
        {
            return ESP_ERR_INVALID_ARG;
        }
        *upload = nullptr;
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        if (!card_available.load())
        {
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_INVALID_STATE;
        }

        auto *session = new (std::nothrow) FileUpload{};
        if (session == nullptr)
        {
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_NO_MEM;
        }
        int target_length = std::snprintf(session->target_path, sizeof(session->target_path),
                                          "/sd/%s", relative_path);
        int temporary_length = std::snprintf(session->temporary_path, sizeof(session->temporary_path),
                                             "%s.upload", session->target_path);
        if (target_length < 0 || static_cast<size_t>(target_length) >= sizeof(session->target_path) ||
            temporary_length < 0 || static_cast<size_t>(temporary_length) >= sizeof(session->temporary_path))
        {
            delete session;
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_INVALID_SIZE;
        }
        esp_err_t result = ensure_parent_directories(session->target_path);
        if (result == ESP_OK)
        {
            session->file = std::fopen(session->temporary_path, "wb");
            if (session->file == nullptr)
                result = ESP_FAIL;
        }
        if (result == ESP_OK)
        {
            session->expected_size = expected_size;
            *upload = session;
        }
        else
        {
            std::remove(session->temporary_path);
            delete session;
        }
        xSemaphoreGive(storage_mutex);
        return result;
    }

    esp_err_t write_file_upload(FileUpload *upload, const uint8_t *data, size_t length)
    {
        if (upload == nullptr || (data == nullptr && length != 0) ||
            upload->written_size > upload->expected_size ||
            length > upload->expected_size - upload->written_size)
        {
            return ESP_ERR_INVALID_ARG;
        }
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        if (!card_available.load() || upload->file == nullptr)
        {
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_INVALID_STATE;
        }
        const size_t written = std::fwrite(data, 1, length, upload->file);
        upload->written_size += written;
        xSemaphoreGive(storage_mutex);
        return written == length ? ESP_OK : ESP_FAIL;
    }

    esp_err_t finish_file_upload(FileUpload *upload)
    {
        if (upload == nullptr)
            return ESP_ERR_INVALID_ARG;
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, portMAX_DELAY) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        esp_err_t result = ESP_OK;
        if (!card_available.load())
            result = ESP_ERR_INVALID_STATE;
        if (result == ESP_OK && upload->written_size != upload->expected_size)
            result = ESP_ERR_INVALID_SIZE;
        if (upload->file != nullptr)
        {
            if (std::fclose(upload->file) != 0 && result == ESP_OK)
                result = ESP_FAIL;
            upload->file = nullptr;
        }
        if (result == ESP_OK)
        {
            if (std::remove(upload->target_path) != 0 && errno != ENOENT)
            {
                result = ESP_FAIL;
            }
            else if (std::rename(upload->temporary_path, upload->target_path) != 0)
            {
                result = ESP_FAIL;
            }
        }
        if (result != ESP_OK)
            std::remove(upload->temporary_path);
        xSemaphoreGive(storage_mutex);
        delete upload;
        return result;
    }

    void abort_file_upload(FileUpload *upload)
    {
        if (upload == nullptr)
            return;
        if (storage_mutex != nullptr && xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            if (upload->file != nullptr)
                std::fclose(upload->file);
            std::remove(upload->temporary_path);
            xSemaphoreGive(storage_mutex);
        }
        else if (upload->file != nullptr)
        {
            std::fclose(upload->file);
        }
        delete upload;
    }

    esp_err_t append_event(const char *event, const char *value)
    {
        if (event == nullptr || event[0] == '\0' || value == nullptr)
            return ESP_ERR_INVALID_ARG;
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(500)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        if (!local_storage_available.load())
        {
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_INVALID_STATE;
        }
        char safe_value[128]{};
        std::snprintf(safe_value, sizeof(safe_value), "%s", value);
        for (char *cursor = safe_value; *cursor != '\0'; ++cursor)
        {
            if (*cursor == ',' || *cursor == '\r' || *cursor == '\n')
                *cursor = ' ';
        }
        char line[192]{};
        std::snprintf(line, sizeof(line), "%lld,%s,%s",
                      static_cast<long long>(esp_timer_get_time() / 1000), event, safe_value);
        const esp_err_t result = append_file_locked("usage.csv", line);
        xSemaphoreGive(storage_mutex);
        return result;
    }

    esp_err_t append_note(const char *text)
    {
        if (text == nullptr)
            return ESP_ERR_INVALID_ARG;
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(500)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        const esp_err_t result = local_storage_available.load() ? append_file_locked("notes.txt", text) : ESP_ERR_INVALID_STATE;
        xSemaphoreGive(storage_mutex);
        return result;
    }

    esp_err_t append_todo(const char *text)
    {
        if (text == nullptr)
            return ESP_ERR_INVALID_ARG;
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(500)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        const esp_err_t result = local_storage_available.load() ? append_file_locked("todos.txt", text) : ESP_ERR_INVALID_STATE;
        xSemaphoreGive(storage_mutex);
        return result;
    }

    esp_err_t list_todos(char (*items)[64], size_t maximum, size_t *count, size_t *total_count)
    {
        if (items == nullptr || maximum == 0 || count == nullptr || total_count == nullptr)
        {
            return ESP_ERR_INVALID_ARG;
        }
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(500)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        const esp_err_t result = list_file_locked("todos.txt", items, maximum, count, total_count);
        xSemaphoreGive(storage_mutex);
        return result;
    }

    esp_err_t list_notes(char (*items)[64], size_t maximum, size_t *count, size_t *total_count)
    {
        if (items == nullptr || maximum == 0 || count == nullptr || total_count == nullptr)
        {
            return ESP_ERR_INVALID_ARG;
        }
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(500)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        const esp_err_t result = list_file_locked("notes.txt", items, maximum, count, total_count);
        xSemaphoreGive(storage_mutex);
        return result;
    }

    esp_err_t append_schedule(const char *text)
    {
        if (text == nullptr)
            return ESP_ERR_INVALID_ARG;
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(500)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        const esp_err_t result = local_storage_available.load() ? append_file_locked("schedule.txt", text) : ESP_ERR_INVALID_STATE;
        xSemaphoreGive(storage_mutex);
        return result;
    }

    esp_err_t knowledge_terms(char (*terms)[KNOWLEDGE_TERM_LENGTH], size_t maximum, size_t *count)
    {
        if (terms == nullptr || count == nullptr || maximum == 0)
            return ESP_ERR_INVALID_ARG;
        *count = 0;
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        FILE *index_file = open_asset_file_locked("kb_index.csv", "r");
        if (index_file == nullptr)
        {
            xSemaphoreGive(storage_mutex);
            return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
        }
        char line[256]{};
        while (*count < maximum && std::fgets(line, sizeof(line), index_file) != nullptr)
        {
            char *comma = std::strchr(line, ',');
            if (comma == nullptr)
                continue;
            *comma = '\0';
            char *keyword = std::strtok(line, ";");
            while (*count < maximum && keyword != nullptr)
            {
                char normalized[KNOWLEDGE_TERM_LENGTH]{};
                size_t out = 0;
                for (const unsigned char *cursor = reinterpret_cast<const unsigned char *>(keyword);
                     *cursor != '\0' && out + 1 < sizeof(normalized); ++cursor)
                {
                    normalized[out++] = std::isalnum(*cursor)
                                            ? static_cast<char>(std::tolower(*cursor))
                                            : ' ';
                }
                while (out > 0 && normalized[out - 1] == ' ')
                    normalized[--out] = '\0';
                if (out > 0 && std::strchr(normalized, ' ') == nullptr)
                {
                    bool duplicate = false;
                    for (size_t existing = 0; existing < *count; ++existing)
                    {
                        if (std::strcmp(terms[existing], normalized) == 0)
                            duplicate = true;
                    }
                    if (!duplicate)
                        std::snprintf(terms[(*count)++], KNOWLEDGE_TERM_LENGTH, "%s", normalized);
                }
                keyword = std::strtok(nullptr, ";");
            }
        }
        const bool read_failed = std::ferror(index_file) != 0;
        std::fclose(index_file);
        xSemaphoreGive(storage_mutex);
        return read_failed ? ESP_FAIL : ESP_OK;
    }

    esp_err_t search_knowledge(const char *query, char *answer, size_t answer_capacity)
    {
        if (query == nullptr || answer == nullptr || answer_capacity == 0)
            return ESP_ERR_INVALID_ARG;
        answer[0] = '\0';
        char query_words[12][32]{};
        const size_t query_count = split_words(query, query_words, 12);
        if (query_count == 0)
            return ESP_ERR_INVALID_ARG;
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(1500)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        FILE *index_file = open_asset_file_locked("kb_index.csv", "r");
        if (index_file == nullptr)
        {
            xSemaphoreGive(storage_mutex);
            return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
        }
        char best_path[96]{};
        char best_title[64]{};
        int best_score = 0;
        char line[256]{};
        while (std::fgets(line, sizeof(line), index_file) != nullptr)
        {
            char *first = std::strchr(line, ',');
            if (first == nullptr)
                continue;
            *first++ = '\0';
            char *second = std::strchr(first, ',');
            if (second == nullptr)
                continue;
            *second++ = '\0';
            second[std::strcspn(second, "\r\n")] = '\0';
            int score = 0;
            char *keyword = std::strtok(line, ";");
            while (keyword != nullptr)
            {
                score = std::max(score, overlap_score(keyword, query_words, query_count));
                keyword = std::strtok(nullptr, ";");
            }
            if (score > best_score && safe_relative_path(first) &&
                std::strncmp(first, "kb/", 3) == 0)
            {
                best_score = score;
                std::snprintf(best_path, sizeof(best_path), "%s", first);
                std::snprintf(best_title, sizeof(best_title), "%s", second);
            }
        }
        const bool index_read_failed = std::ferror(index_file) != 0;
        std::fclose(index_file);
        if (index_read_failed)
        {
            xSemaphoreGive(storage_mutex);
            return ESP_FAIL;
        }
        if (best_score == 0 || best_path[0] == '\0')
        {
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_NOT_FOUND;
        }

        FILE *document = open_asset_file_locked(best_path, "r");
        if (document == nullptr)
        {
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_NOT_FOUND;
        }
        int answer_score = 0;
        char best_line[256]{};
        while (std::fgets(line, sizeof(line), document) != nullptr)
        {
            line[std::strcspn(line, "\r\n")] = '\0';
            const int score = overlap_score(line, query_words, query_count);
            if (score > answer_score)
            {
                answer_score = score;
                std::snprintf(best_line, sizeof(best_line), "%s", line);
            }
        }
        const bool document_read_failed = std::ferror(document) != 0;
        std::fclose(document);
        xSemaphoreGive(storage_mutex);
        if (document_read_failed)
            return ESP_FAIL;
        if (answer_score == 0 || best_line[0] == '\0')
            return ESP_ERR_NOT_FOUND;
        const int written = std::snprintf(answer, answer_capacity, "%s: %s", best_title, best_line);
        return written >= 0 && static_cast<size_t>(written) < answer_capacity ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }

    esp_err_t play_wav(const char *filename)
    {
        if (filename == nullptr || filename[0] == '\0' || std::strchr(filename, '/') != nullptr ||
            std::strstr(filename, "..") != nullptr)
        {
            return ESP_ERR_INVALID_ARG;
        }
        if (storage_mutex == nullptr || xSemaphoreTake(storage_mutex, pdMS_TO_TICKS(500)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        char relative_path[96]{};
        const int path_length = std::snprintf(relative_path, sizeof(relative_path), "audio/%s", filename);
        if (path_length < 0 || static_cast<size_t>(path_length) >= sizeof(relative_path))
        {
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_INVALID_SIZE;
        }
        FILE *file = open_asset_file_locked(relative_path, "rb");
        if (file == nullptr)
        {
            const esp_err_t result = errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
            xSemaphoreGive(storage_mutex);
            return result;
        }

        uint8_t riff[12]{};
        if (std::fread(riff, 1, sizeof(riff), file) != sizeof(riff) ||
            std::memcmp(riff, "RIFF", 4) != 0 || std::memcmp(riff + 8, "WAVE", 4) != 0)
        {
            std::fclose(file);
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_INVALID_RESPONSE;
        }
        bool format_valid = false;
        uint32_t data_size = 0;
        while (!std::feof(file))
        {
            uint8_t chunk_header[8]{};
            if (std::fread(chunk_header, 1, sizeof(chunk_header), file) != sizeof(chunk_header))
                break;
            const uint32_t chunk_size = read_le32(chunk_header + 4);
            if (std::memcmp(chunk_header, "fmt ", 4) == 0)
            {
                uint8_t format[16]{};
                if (chunk_size < sizeof(format) ||
                    std::fread(format, 1, sizeof(format), file) != sizeof(format))
                {
                    break;
                }
                format_valid = read_le16(format) == 1 && read_le16(format + 2) == 1 &&
                               read_le32(format + 4) == HardwareConfig::Audio::SAMPLE_RATE &&
                               read_le16(format + 12) == 2 && read_le16(format + 14) == 16;
                if (chunk_size > sizeof(format) &&
                    std::fseek(file, static_cast<long>(chunk_size - sizeof(format)), SEEK_CUR) != 0)
                {
                    break;
                }
            }
            else if (std::memcmp(chunk_header, "data", 4) == 0)
            {
                data_size = chunk_size;
                break;
            }
            else if (std::fseek(file, static_cast<long>(chunk_size), SEEK_CUR) != 0)
            {
                break;
            }
            if ((chunk_size & 1U) != 0 && std::fseek(file, 1, SEEK_CUR) != 0)
                break;
        }
        if (!format_valid || data_size == 0 || (data_size & 1U) != 0)
        {
            std::fclose(file);
            xSemaphoreGive(storage_mutex);
            return ESP_ERR_INVALID_RESPONSE;
        }

        std::array<int16_t, WAV_BLOCK_SAMPLES> samples{};
        uint32_t remaining = data_size;
        esp_err_t result = ESP_OK;
        while (remaining > 0)
        {
            const size_t bytes = std::min<size_t>(remaining, samples.size() * sizeof(samples[0]));
            const size_t bytes_read = std::fread(samples.data(), 1, bytes, file);
            if (bytes_read != bytes)
            {
                result = ESP_FAIL;
                break;
            }
            size_t queued = 0;
            const size_t sample_count = bytes_read / sizeof(samples[0]);
            while (AudioI2S::write_playback(samples.data(), sample_count, &queued) == ESP_ERR_TIMEOUT)
            {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            if (queued != sample_count)
            {
                result = ESP_FAIL;
                break;
            }
            remaining -= static_cast<uint32_t>(bytes_read);
        }
        if (std::ferror(file) != 0)
            result = ESP_FAIL;
        std::fclose(file);
        xSemaphoreGive(storage_mutex);
        return result;
    }

} // namespace DeviceStorage