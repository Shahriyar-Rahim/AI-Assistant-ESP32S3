#pragma once

#include <cstddef>

namespace DeviceMiner {

void wifi_connected();
void wifi_disconnected();
bool handle_voice_command(const char* command, char* response, size_t response_capacity);

}
