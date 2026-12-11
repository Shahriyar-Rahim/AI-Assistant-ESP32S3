#include "device_schedule.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "audio_i2s.h"
#include "device_display.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

namespace
{

    constexpr char TAG[] = "device_schedule";
    constexpr char NVS_NAMESPACE[] = "assistant";
    constexpr char NVS_KEY[] = "schedule";
    constexpr size_t MAX_ITEMS = 32;
    constexpr int64_t VALID_TIME_FLOOR = 1'700'000'000;
    constexpr int64_t MAX_LATE_SECONDS = 300;
    constexpr int ALERT_REPEATS = 3;

    struct Item
    {
        char id[20];
        char title[40];
        char kind[12];
        int64_t at;
        uint8_t fired;
        uint8_t reported;
    };

    struct Store
    {
        uint32_t count;
        Item items[MAX_ITEMS];
    };

    struct RuntimeItem
    {
        Item item{};
        int64_t due_us = 0;
        bool used = false;
    };

    Store store{};
    RuntimeItem runtime_items[8]{};
    SemaphoreHandle_t store_lock = nullptr;
    DeviceSchedule::ReportFired report_fired = nullptr;
    uint32_t next_local_id = 1;

    void make_local_id(char* output, size_t capacity)
    {
        const uint32_t token = static_cast<uint32_t>(esp_timer_get_time()) ^ next_local_id++;
        std::snprintf(output, capacity, "local-%08lx", static_cast<unsigned long>(token));
    }

    void compact_store_locked()
    {
        uint32_t retained = 0;
        for (uint32_t index = 0; index < store.count; ++index)
        {
            const Item& item = store.items[index];
            if (item.fired && item.reported)
                continue;
            if (retained != index)
                store.items[retained] = item;
            ++retained;
        }
        store.count = retained;
    }

    esp_err_t persist_locked()
    {
        nvs_handle_t handle;
        esp_err_t result = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
        if (result != ESP_OK)
            return result;
        const size_t size = sizeof(uint32_t) + store.count * sizeof(Item);
        result = nvs_set_blob(handle, NVS_KEY, &store, size);
        if (result == ESP_OK)
            result = nvs_commit(handle);
        nvs_close(handle);
        return result;
    }

    void load()
    {
        nvs_handle_t handle;
        if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK)
            return;
        static Store loaded;
        size_t size = sizeof(loaded);
        if (nvs_get_blob(handle, NVS_KEY, &loaded, &size) == ESP_OK && size >= sizeof(uint32_t) &&
            loaded.count <= MAX_ITEMS && size == sizeof(uint32_t) + loaded.count * sizeof(Item))
        {
            store = loaded;
        }
        nvs_close(handle);
    }

    // Passed by value to avoid dangling references during long vTaskDelays
    void show_alert(Item item)
    {
        const char *heading = std::strcmp(item.kind, "alarm") == 0 ? "ALARM" :
                              std::strcmp(item.kind, "timer") == 0 ? "TIMER" : "REMINDER";
        const char *items[] = {item.title};
        DeviceDisplay::set_dashboard("notifications", heading, item.title, items, 1, 0, 0, 0, 1, 0, nullptr);
        for (int repeat = 0; repeat < ALERT_REPEATS; ++repeat)
        {
            AudioI2S::queue_sound_effect("notification");
            vTaskDelay(pdMS_TO_TICKS(1800));
        }
    }

    void schedule_task(void *)
    {
        int64_t last_report_attempt = 0;
        for (;;)
        {
            vTaskDelay(pdMS_TO_TICKS(1000));
            const int64_t now = static_cast<int64_t>(time(nullptr));

            Item due{};
            bool has_due = false;
            if (xSemaphoreTake(store_lock, pdMS_TO_TICKS(100)) == pdTRUE)
            {
                bool changed = false;
                for (uint32_t index = 0; index < store.count; ++index)
                {
                    Item &item = store.items[index];
                    if (now < VALID_TIME_FLOOR || item.fired || item.at > now)
                        continue;
                    item.fired = 1;
                    if (std::strncmp(item.id, "local-", 6) == 0)
                        item.reported = 1;
                    changed = true;
                    if (now - item.at > MAX_LATE_SECONDS)
                    {
                        item.reported = 1; // Missed while powered off; suppress alert
                        continue;
                    }
                    due = item;
                    has_due = true;
                    break;
                }
                if (changed)
                {
                    const esp_err_t persist_result = persist_locked();
                    if (persist_result != ESP_OK)
                        ESP_LOGE(TAG, "Cannot persist fired schedule items: %s",
                                 esp_err_to_name(persist_result));
                }
                if (!has_due)
                {
                    const int64_t monotonic_now = esp_timer_get_time();
                    for (RuntimeItem& item : runtime_items)
                    {
                        if (!item.used || item.due_us > monotonic_now)
                            continue;
                        due = item.item;
                        item.used = false;
                        has_due = true;
                        break;
                    }
                }
                xSemaphoreGive(store_lock);
            }

            if (has_due)
            {
                ESP_LOGI(TAG, "Firing local %s: %s", due.kind, due.title);
                show_alert(due);
                DeviceDisplay::set_state("idle");
            }

            if (now >= VALID_TIME_FLOOR && report_fired != nullptr &&
                now - last_report_attempt >= 10)
            {
                last_report_attempt = now;
                Item pending{};
                bool has_pending = false;

                if (xSemaphoreTake(store_lock, pdMS_TO_TICKS(100)) == pdTRUE)
                {
                    for (uint32_t index = 0; index < store.count; ++index)
                    {
                        if (store.items[index].fired && !store.items[index].reported)
                        {
                            pending = store.items[index];
                            has_pending = true;
                            break;
                        }
                    }
                    xSemaphoreGive(store_lock);
                }

                if (has_pending && report_fired(pending.id, pending.title, pending.kind))
                {
                    if (xSemaphoreTake(store_lock, pdMS_TO_TICKS(100)) == pdTRUE)
                    {
                        for (uint32_t index = 0; index < store.count; ++index)
                        {
                            if (std::strcmp(store.items[index].id, pending.id) == 0)
                            {
                                store.items[index].reported = 1;
                            }
                        }
                        persist_locked();
                        xSemaphoreGive(store_lock);
                    }
                }
            }
        }
    }

} // namespace

namespace DeviceSchedule
{

    esp_err_t start(ReportFired report)
    {
        report_fired = report;
        if (store_lock != nullptr)
            return ESP_ERR_INVALID_STATE;
        store_lock = xSemaphoreCreateMutex();
        if (store_lock == nullptr)
            return ESP_ERR_NO_MEM;
        load();
        ESP_LOGI(TAG, "Loaded %u stored schedule items", static_cast<unsigned>(store.count));
        if (xTaskCreateWithCaps(schedule_task, "device_schedule", 3072, nullptr,
                                tskIDLE_PRIORITY + 3, nullptr,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
        {
            return ESP_ERR_NO_MEM;
        }
        return ESP_OK;
    }

    void sync(const cJSON *items)
    {
        if (!cJSON_IsArray(items) || store_lock == nullptr)
            return;
        static Store next;
        std::memset(&next, 0, sizeof(next));

        if (xSemaphoreTake(store_lock, pdMS_TO_TICKS(200)) != pdTRUE)
        {
            ESP_LOGW(TAG, "Sync skipped: lock busy");
            return;
        }

        const cJSON *entry = nullptr;
        cJSON_ArrayForEach(entry, items)
        {
            if (next.count >= MAX_ITEMS)
                break;
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(entry, "id");
            const cJSON *title = cJSON_GetObjectItemCaseSensitive(entry, "title");
            const cJSON *kind = cJSON_GetObjectItemCaseSensitive(entry, "kind");
            const cJSON *at = cJSON_GetObjectItemCaseSensitive(entry, "at");
            if (!cJSON_IsString(id) || !cJSON_IsString(title) || !cJSON_IsNumber(at))
                continue;

            Item &item = next.items[next.count];
            std::strncpy(item.id, id->valuestring, sizeof(item.id) - 1);
            std::strncpy(item.title, title->valuestring, sizeof(item.title) - 1);
            std::strncpy(item.kind, cJSON_IsString(kind) ? kind->valuestring : "reminder", sizeof(item.kind) - 1);
            item.at = static_cast<int64_t>(at->valuedouble);

            for (uint32_t old = 0; old < store.count; ++old)
            {
                if (std::strcmp(store.items[old].id, item.id) == 0)
                {
                    item.fired = store.items[old].fired;
                    item.reported = store.items[old].reported;
                }
            }
            ++next.count;
        }

        // Retain fired items that backend hasn't acknowledged yet
        for (uint32_t old = 0; old < store.count && next.count < MAX_ITEMS; ++old)
        {
            bool present = false;
            for (uint32_t index = 0; index < next.count; ++index)
            {
                if (std::strcmp(next.items[index].id, store.items[old].id) == 0)
                    present = true;
            }
            const int64_t now = static_cast<int64_t>(time(nullptr));
            const bool due_pending = !store.items[old].fired && now >= VALID_TIME_FLOOR &&
                                     store.items[old].at <= now &&
                                     now - store.items[old].at <= MAX_LATE_SECONDS;
            const bool local_pending = !store.items[old].fired &&
                                       std::strncmp(store.items[old].id, "local-", 6) == 0;
            if (!present && ((store.items[old].fired && !store.items[old].reported) ||
                             due_pending || local_pending))
            {
                next.items[next.count++] = store.items[old];
            }
        }

        store = next;
        const esp_err_t persist_result = persist_locked();
        xSemaphoreGive(store_lock);
        if (persist_result != ESP_OK)
            ESP_LOGE(TAG, "Cannot persist synced schedule: %s", esp_err_to_name(persist_result));
        ESP_LOGI(TAG, "Schedule synced: %u items", static_cast<unsigned>(next.count));
    }

    esp_err_t add_after(const char* title, const char* kind, uint32_t delay_seconds,
                        bool* persisted)
    {
        if (title == nullptr || title[0] == '\0' || kind == nullptr || kind[0] == '\0' ||
            persisted == nullptr || delay_seconds == 0 || delay_seconds > 7 * 24 * 60 * 60) {
            return ESP_ERR_INVALID_ARG;
        }
        *persisted = false;
        if (store_lock == nullptr || xSemaphoreTake(store_lock, pdMS_TO_TICKS(200)) != pdTRUE)
            return ESP_ERR_TIMEOUT;

        Item item{};
        make_local_id(item.id, sizeof(item.id));
        std::snprintf(item.title, sizeof(item.title), "%s", title);
        std::snprintf(item.kind, sizeof(item.kind), "%s", kind);
        const int64_t now = static_cast<int64_t>(time(nullptr));
        esp_err_t result = ESP_OK;
        if (now >= VALID_TIME_FLOOR)
        {
            compact_store_locked();
            if (store.count >= MAX_ITEMS)
            {
                xSemaphoreGive(store_lock);
                return ESP_ERR_NO_MEM;
            }
            item.at = now + delay_seconds;
            store.items[store.count++] = item;
            result = persist_locked();
            if (result == ESP_OK)
            {
                *persisted = true;
            }
            else
            {
                --store.count;
                ESP_LOGE(TAG, "Cannot persist local %s: %s", kind, esp_err_to_name(result));
            }
        }
        else if (now < VALID_TIME_FLOOR)
        {
            RuntimeItem* available = nullptr;
            for (RuntimeItem& candidate : runtime_items)
            {
                if (!candidate.used)
                {
                    available = &candidate;
                    break;
                }
            }
            if (available == nullptr)
            {
                result = ESP_ERR_NO_MEM;
            }
            else
            {
                available->item = item;
                available->due_us = esp_timer_get_time() +
                    static_cast<int64_t>(delay_seconds) * 1'000'000;
                available->used = true;
            }
        }
        else
        {
            result = ESP_ERR_NO_MEM;
        }
        xSemaphoreGive(store_lock);
        return result;
    }

    esp_err_t add_alarm_utc(int hour, int minute)
    {
        if (hour < 0 || hour > 23 || minute < 0 || minute > 59)
            return ESP_ERR_INVALID_ARG;
        const int64_t now = static_cast<int64_t>(time(nullptr));
        if (now < VALID_TIME_FLOOR)
            return ESP_ERR_INVALID_STATE;

        const int64_t day_start = now - now % 86400;
        int64_t at = day_start + hour * 3600 + minute * 60;
        if (at <= now)
            at += 86400;

        if (store_lock == nullptr || xSemaphoreTake(store_lock, pdMS_TO_TICKS(200)) != pdTRUE)
            return ESP_ERR_TIMEOUT;
        compact_store_locked();
        if (store.count >= MAX_ITEMS)
        {
            xSemaphoreGive(store_lock);
            return ESP_ERR_NO_MEM;
        }
        Item item{};
        make_local_id(item.id, sizeof(item.id));
        std::snprintf(item.title, sizeof(item.title), "Alarm");
        std::snprintf(item.kind, sizeof(item.kind), "alarm");
        item.at = at;
        store.items[store.count++] = item;
        const esp_err_t result = persist_locked();
        if (result != ESP_OK)
        {
            --store.count;
            ESP_LOGE(TAG, "Cannot persist local alarm: %s", esp_err_to_name(result));
        }
        xSemaphoreGive(store_lock);
        return result;
    }

    esp_err_t list(char (*items)[64], size_t maximum, size_t* count,
                   size_t* total_count)
    {
        if (items == nullptr || maximum == 0 || count == nullptr || total_count == nullptr)
            return ESP_ERR_INVALID_ARG;
        *count = 0;
        *total_count = 0;
        if (store_lock == nullptr || xSemaphoreTake(store_lock, pdMS_TO_TICKS(200)) != pdTRUE)
            return ESP_ERR_TIMEOUT;

        for (uint32_t index = 0; index < store.count; ++index)
        {
            const Item& item = store.items[index];
            if (item.fired)
                continue;
            if (*count < maximum)
            {
                char time_text[20]{};
                if (item.at >= VALID_TIME_FLOOR)
                {
                    const time_t at = static_cast<time_t>(item.at);
                    struct tm timeinfo{};
                    if (gmtime_r(&at, &timeinfo) != nullptr)
                        std::strftime(time_text, sizeof(time_text), " %H:%M UTC", &timeinfo);
                }
                std::snprintf(items[*count], 64, "%.10s: %.32s%.16s",
                              item.kind, item.title, time_text);
                ++*count;
            }
            ++*total_count;
        }
        for (const RuntimeItem& item : runtime_items)
        {
            if (!item.used)
                continue;
            if (*count < maximum)
            {
                const int64_t remaining = std::max<int64_t>(
                    0, (item.due_us - esp_timer_get_time() + 999'999) / 1'000'000);
                std::snprintf(items[*count], 64, "%.10s: %.25s (%lus)",
                              item.item.kind, item.item.title,
                              static_cast<unsigned long>(remaining));
                ++*count;
            }
            ++*total_count;
        }
        xSemaphoreGive(store_lock);
        return *total_count == 0 ? ESP_ERR_NOT_FOUND : ESP_OK;
    }

} // namespace DeviceSchedule