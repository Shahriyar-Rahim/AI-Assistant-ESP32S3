#pragma once

#include <cstdint>

#include "esp_err.h"

namespace DeviceMiner {

struct Status {
    bool configured = false;
    bool running = false;
    bool connected = false;
    bool authorized = false;
    uint64_t total_hashes = 0;
    uint32_t shares_submitted = 0;
    uint32_t shares_accepted = 0;
    uint32_t shares_rejected = 0;
    float hashrate_khs = 0.0f;
    char message[64]{};
};

esp_err_t initialize();
esp_err_t start_dashboard();
esp_err_t configure(const char* host, uint16_t port, const char* address, const char* worker);
esp_err_t start();
esp_err_t stop();
Status status();
void handle_control(const char* action);

}
