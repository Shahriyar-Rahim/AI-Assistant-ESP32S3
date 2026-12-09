#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

namespace DeviceNetwork {

esp_err_t start();
esp_err_t wait_until_connected(uint32_t timeout_ms);
esp_err_t pause_audio_streaming();
esp_err_t resume_audio_streaming();
esp_err_t request_memory_sync();
esp_err_t post_miner_event(const char* json, size_t length);

// Builds the frame-upload URL and Authorization header; false until Wi-Fi and the backend are ready.
bool camera_endpoint(char* url, size_t url_capacity, char* authorization, size_t authorization_capacity);
bool get_station_ip(char* address, size_t address_capacity);

}
