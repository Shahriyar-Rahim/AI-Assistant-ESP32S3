#pragma once

#include "esp_err.h"

namespace DeviceVoice {

esp_err_t start();
bool offline_ready();
bool should_forward_audio();
void start_online_session();
void refresh_online_session();
void end_online_session();

}
