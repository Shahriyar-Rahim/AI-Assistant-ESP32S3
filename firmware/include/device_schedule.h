#pragma once

#include <cstddef>
#include <cstdint>

#include "cJSON.h"
#include "esp_err.h"

namespace DeviceSchedule {

// Returns true when the WebSocket accepted the report; unreported items are retried every 10 seconds.
using ReportFired = bool (*)(const char* id, const char* title, const char* kind);

esp_err_t start(ReportFired report);
// Replaces the stored schedule with the backend's `items` array; the device fires them from its own clock.
void sync(const cJSON* items);
esp_err_t add_after(const char* title, const char* kind, uint32_t delay_seconds, bool* persisted);
esp_err_t add_alarm_utc(int hour, int minute);
esp_err_t list(char (*items)[64], size_t maximum, size_t* count, size_t* total_count);

}
