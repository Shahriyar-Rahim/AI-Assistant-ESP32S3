#include "device_upload.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

#include "device_storage.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "psa/crypto.h"

namespace {

constexpr char TAG[] = "device_upload";
constexpr uart_port_t UPLOAD_UART = UART_NUM_0;
constexpr int UPLOAD_BAUD = 115200;
constexpr size_t COMMAND_CAPACITY = 300;
constexpr size_t TRANSFER_CHUNK_SIZE = 1024;
constexpr size_t DOWNLOAD_CHUNK_SIZE = DeviceStorage::SD_READ_CHUNK_MAX;
constexpr int64_t READ_TIMEOUT_US = 5'000'000;

void send_line(const char* line) {
    const size_t length = std::strlen(line);
    if (uart_write_bytes(UPLOAD_UART, line, length) != static_cast<int>(length)) {
        ESP_LOGE(TAG, "Cannot send serial upload response");
    }
}

void send_error(const char* reason) {
    char line[64]{};
    std::snprintf(line, sizeof(line), "ERR %s\n", reason);
    send_line(line);
}

bool read_command(char* line, size_t capacity) {
    size_t length = 0;
    bool overflow = false;
    int64_t last_ready_message = 0;
    while (true) {
        const int64_t now = esp_timer_get_time();
        if (now - last_ready_message >= 1'000'000) {
            send_line("UPLOAD_READY\n");
            last_ready_message = now;
        }
        uint8_t value = 0;
        if (uart_read_bytes(UPLOAD_UART, &value, 1, pdMS_TO_TICKS(100)) != 1) continue;
        if (value == '\r') continue;
        if (value == '\n') {
            if (overflow) {
                length = 0;
                overflow = false;
                continue;
            }
            line[length] = '\0';
            if (std::strncmp(line, "SDUP ", 5) == 0 ||
                std::strncmp(line, "SDLS ", 5) == 0 ||
                std::strncmp(line, "SDREAD ", 7) == 0) {
                return true;
            }
            length = 0;
            continue;
        }
        if (length + 1 >= capacity) {
            overflow = true;
            continue;
        }
        if (!overflow) line[length++] = static_cast<char>(value);
    }
}

bool parse_sha256(const char* text, std::array<uint8_t, 32>& digest) {
    if (text == nullptr || std::strlen(text) != digest.size() * 2) return false;
    const auto hex_value = [](char digit) {
        if (digit >= '0' && digit <= '9') return digit - '0';
        if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
        if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
        return -1;
    };
    for (size_t index = 0; index < digest.size(); ++index) {
        const int high = hex_value(text[index * 2]);
        const int low = hex_value(text[index * 2 + 1]);
        if (high < 0 || low < 0) return false;
        digest[index] = static_cast<uint8_t>((high << 4) | low);
    }
    return true;
}

bool read_exact(uint8_t* output, size_t length) {
    size_t received = 0;
    const int64_t deadline = esp_timer_get_time() + READ_TIMEOUT_US;
    while (received < length) {
        const int count = uart_read_bytes(
            UPLOAD_UART, output + received, length - received, pdMS_TO_TICKS(250));
        if (count > 0) {
            received += static_cast<size_t>(count);
        } else if (esp_timer_get_time() >= deadline) {
            return false;
        }
    }
    return true;
}

void process_upload(char* line) {
    char relative_path[221]{};
    char expected_hash_text[65]{};
    char extra = '\0';
    unsigned long long parsed_size = 0;
    if (std::sscanf(line, "SDUP %220s %llu %64s %c",
                    relative_path, &parsed_size, expected_hash_text, &extra) != 3 ||
        parsed_size > DeviceStorage::MAX_FILE_UPLOAD_SIZE) {
        send_error("FORMAT");
        return;
    }

    std::array<uint8_t, 32> expected_hash{};
    if (!parse_sha256(expected_hash_text, expected_hash)) {
        send_error("HASH_FORMAT");
        return;
    }

    DeviceStorage::FileUpload* upload = nullptr;
    esp_err_t result = DeviceStorage::begin_file_upload(
        relative_path, static_cast<size_t>(parsed_size), &upload);
    if (result != ESP_OK) {
        send_error(result == ESP_ERR_INVALID_STATE ? "NO_CARD" : "FILE");
        return;
    }

    psa_hash_operation_t hash_operation = PSA_HASH_OPERATION_INIT;
    psa_status_t hash_result = psa_hash_setup(&hash_operation, PSA_ALG_SHA_256);
    if (hash_result != PSA_SUCCESS) {
        DeviceStorage::abort_file_upload(upload);
        send_error("HASH_INIT");
        return;
    }

    send_line("READY\n");
    std::array<uint8_t, TRANSFER_CHUNK_SIZE> buffer{};
    size_t remaining = static_cast<size_t>(parsed_size);
    while (remaining > 0) {
        const size_t chunk_size = std::min(buffer.size(), remaining);
        if (!read_exact(buffer.data(), chunk_size)) {
            psa_hash_abort(&hash_operation);
            DeviceStorage::abort_file_upload(upload);
            send_error("TIMEOUT");
            return;
        }
        hash_result = psa_hash_update(&hash_operation, buffer.data(), chunk_size);
        result = hash_result == PSA_SUCCESS
            ? DeviceStorage::write_file_upload(upload, buffer.data(), chunk_size)
            : ESP_FAIL;
        if (result != ESP_OK) {
            psa_hash_abort(&hash_operation);
            DeviceStorage::abort_file_upload(upload);
            send_error("WRITE");
            return;
        }
        remaining -= chunk_size;
        send_line("ACK\n");
    }

    std::array<uint8_t, 32> actual_hash{};
    size_t actual_hash_length = 0;
    hash_result = psa_hash_finish(
        &hash_operation, actual_hash.data(), actual_hash.size(), &actual_hash_length);
    if (hash_result != PSA_SUCCESS || actual_hash_length != actual_hash.size() ||
        actual_hash != expected_hash) {
        psa_hash_abort(&hash_operation);
        DeviceStorage::abort_file_upload(upload);
        send_error("HASH_MISMATCH");
        return;
    }

    result = DeviceStorage::finish_file_upload(upload);
    if (result != ESP_OK) {
        send_error("COMMIT");
        return;
    }
    send_line("DONE\n");
    uart_wait_tx_done(UPLOAD_UART, pdMS_TO_TICKS(1000));
}

void process_list(char* line) {
    char relative_path[221]{};
    char extra = '\0';
    if (std::sscanf(line, "SDLS %220s %c", relative_path, &extra) != 1) {
        send_error("FORMAT");
        return;
    }

    static DeviceStorage::SdDirectoryEntry entries[DeviceStorage::SD_DIRECTORY_ENTRY_CAPACITY];
    size_t count = 0;
    const esp_err_t result = DeviceStorage::list_sd_directory(
        relative_path, entries, DeviceStorage::SD_DIRECTORY_ENTRY_CAPACITY, &count);
    if (result != ESP_OK) {
        send_error(result == ESP_ERR_INVALID_STATE ? "NO_CARD"
            : result == ESP_ERR_NOT_FOUND ? "NO_DIR"
            : result == ESP_ERR_INVALID_SIZE ? "TOO_MANY_ENTRIES"
            : "LIST");
        return;
    }

    char response[256]{};
    for (size_t index = 0; index < count; ++index) {
        const auto& entry = entries[index];
        const int length = entry.is_directory
            ? std::snprintf(response, sizeof(response), "DIR %s\n", entry.name)
            : std::snprintf(response, sizeof(response), "FILE %s %llu\n",
                            entry.name, static_cast<unsigned long long>(entry.size));
        if (length <= 0 || static_cast<size_t>(length) >= sizeof(response)) {
            send_error("ENTRY");
            return;
        }
        send_line(response);
    }
    send_line("LIST_END\n");
}

uint32_t crc32(const uint8_t* data, size_t length) {
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t index = 0; index < length; ++index) {
        crc ^= data[index];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
        }
    }
    return ~crc;
}

void process_read(char* line) {
    char relative_path[221]{};
    char extra = '\0';
    unsigned long long parsed_offset = 0;
    unsigned int parsed_length = 0;
    if (std::sscanf(line, "SDREAD %220s %llu %u %c",
                    relative_path, &parsed_offset, &parsed_length, &extra) != 3 ||
        parsed_offset > DeviceStorage::MAX_FILE_UPLOAD_SIZE ||
        parsed_length == 0 || parsed_length > DOWNLOAD_CHUNK_SIZE) {
        send_error("FORMAT");
        return;
    }

    std::array<uint8_t, DOWNLOAD_CHUNK_SIZE> data{};
    size_t bytes_read = 0;
    const esp_err_t result = DeviceStorage::read_sd_file_chunk(
        relative_path, static_cast<size_t>(parsed_offset), data.data(), parsed_length, &bytes_read);
    if (result != ESP_OK) {
        send_error(result == ESP_ERR_INVALID_STATE ? "NO_CARD"
            : result == ESP_ERR_INVALID_ARG ? "PATH"
            : "READ");
        return;
    }
    if (bytes_read != parsed_length) {
        send_error("SHORT_READ");
        return;
    }

    char response[2 * DOWNLOAD_CHUNK_SIZE + 96]{};
    const int prefix_length = std::snprintf(
        response, sizeof(response), "DATA %llu %u %08lx ",
        parsed_offset, parsed_length,
        static_cast<unsigned long>(crc32(data.data(), bytes_read)));
    if (prefix_length <= 0 || static_cast<size_t>(prefix_length) >= sizeof(response)) {
        send_error("ENCODE");
        return;
    }
    static constexpr char HEX[] = "0123456789abcdef";
    size_t position = static_cast<size_t>(prefix_length);
    for (size_t index = 0; index < bytes_read; ++index) {
        response[position++] = HEX[data[index] >> 4];
        response[position++] = HEX[data[index] & 0x0F];
    }
    response[position++] = '\n';
    response[position] = '\0';
    send_line(response);
}

void process_command(char* line) {
    if (std::strncmp(line, "SDUP ", 5) == 0) {
        process_upload(line);
    } else if (std::strncmp(line, "SDLS ", 5) == 0) {
        process_list(line);
    } else if (std::strncmp(line, "SDREAD ", 7) == 0) {
        process_read(line);
    }
}

void upload_task(void*) {
    esp_err_t result = uart_driver_install(UPLOAD_UART, 2048, 2048, 0, nullptr, 0);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "Cannot install serial upload UART driver: %s", esp_err_to_name(result));
        vTaskDeleteWithCaps(nullptr);
        return;
    }
    uart_config_t config{};
    config.baud_rate = UPLOAD_BAUD;
    config.data_bits = UART_DATA_8_BITS;
    config.parity = UART_PARITY_DISABLE;
    config.stop_bits = UART_STOP_BITS_1;
    config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    config.source_clk = UART_SCLK_DEFAULT;
    result = uart_param_config(UPLOAD_UART, &config);
    if (result == ESP_OK) result = uart_flush_input(UPLOAD_UART);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "Cannot configure serial upload UART: %s", esp_err_to_name(result));
        vTaskDeleteWithCaps(nullptr);
        return;
    }
    uart_vfs_dev_use_driver(UPLOAD_UART);
    const psa_status_t crypto_result = psa_crypto_init();
    if (crypto_result != PSA_SUCCESS) {
        ESP_LOGE(TAG, "Cannot initialize SHA-256 support: %d", static_cast<int>(crypto_result));
        vTaskDeleteWithCaps(nullptr);
        return;
    }
    ESP_LOGI(TAG, "UPLOAD_READY at %d baud", UPLOAD_BAUD);
    send_line("UPLOAD_READY\n");

    char line[COMMAND_CAPACITY]{};
    while (true) {
        if (read_command(line, sizeof(line))) process_command(line);
    }
}

} // namespace

namespace DeviceUpload {

esp_err_t start() {
    if (xTaskCreateWithCaps(upload_task, "sd_serial_upload", 4096, nullptr, 4, nullptr,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

} // namespace DeviceUpload
