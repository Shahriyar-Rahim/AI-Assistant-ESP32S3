#include "audio_i2s.h"
#include "device_camera.h"
#include "device_display.h"
#include "device_network.h"
#include "device_storage.h"
#include "device_upload.h"
#include "device_voice.h"
#include "esp_err.h"
#include "esp_log.h"
#include "hardware_config.h"

extern "C" void app_main()
{
    esp_err_t result = AudioI2S::initialize();
    if (result != ESP_OK)
    {
        ESP_LOGE("assistant", "Audio initialization failed: %s", esp_err_to_name(result));
        return;
    }
    result = AudioI2S::set_capture_enabled(false);
    if (result != ESP_OK)
    {
        ESP_LOGE("assistant", "Cannot pause microphone for startup sound: %s", esp_err_to_name(result));
    }
    if constexpr (HardwareConfig::Features::ENABLE_TFT || HardwareConfig::Features::ENABLE_OLED)
    {
        result = DeviceDisplay::initialize();
        if (result != ESP_OK)
        {
            ESP_LOGE("assistant", "Display initialization failed: %s", esp_err_to_name(result));
        }
    }
    result = DeviceStorage::initialize();
    if (result != ESP_OK)
    {
        ESP_LOGE("assistant", "Onboard storage initialization failed: %s", esp_err_to_name(result));
    }
#ifndef DEVICE_USB_CAMERA_DISABLED
    result = DeviceCamera::start_usb_host();
    if (result != ESP_OK)
    {
        ESP_LOGE("assistant", "USB host initialization failed: %s", esp_err_to_name(result));
    }
    else
    {
        // Start USB MSC host immediately after USB host is ready instead of waiting up to 30s on backend
        result = DeviceCamera::start_usb_msc();
        if (result != ESP_OK)
        {
            ESP_LOGE("assistant", "USB mass-storage host startup failed: %s", esp_err_to_name(result));
        }
    }
#endif
    // Load the local recognizer before Wi-Fi consumes internal DMA memory.
    result = DeviceVoice::start();
    if (result != ESP_OK && result != ESP_ERR_NOT_FOUND)
    {
        ESP_LOGE("assistant", "Offline voice initialization failed: %s", esp_err_to_name(result));
    }
    result = DeviceNetwork::start();
    if (result != ESP_OK)
    {
        ESP_LOGE("assistant", "Network initialization failed: %s", esp_err_to_name(result));
    }
    else
    {
        result = AudioI2S::set_capture_enabled(false);
        if (result != ESP_OK)
        {
            ESP_LOGE("assistant", "Cannot pause microphone during Wi-Fi startup: %s", esp_err_to_name(result));
            return;
        }
        const esp_err_t connection_result = DeviceNetwork::wait_until_connected(10000);
        if (connection_result == ESP_OK)
        {
            ESP_LOGI("assistant", "Wi-Fi connected before local assistant services start");
        }
        else if (connection_result == ESP_ERR_TIMEOUT)
        {
            ESP_LOGW("assistant", "Wi-Fi connection timed out; continuing in offline mode");
        }
        else if (connection_result != ESP_ERR_INVALID_STATE)
        {
            ESP_LOGW("assistant", "Wi-Fi is not ready yet: %s", esp_err_to_name(connection_result));
        }
    }
    result = AudioI2S::set_capture_enabled(false);
    if (result != ESP_OK)
    {
        ESP_LOGE("assistant", "Cannot pause microphone for startup sound: %s", esp_err_to_name(result));
    }
    else
    {
        result = AudioI2S::play_startup_sound();
        if (result != ESP_OK)
        {
            ESP_LOGE("assistant", "Startup speaker check failed: %s", esp_err_to_name(result));
        }
    }
    if (DeviceStorage::available())
    {
        result = DeviceNetwork::request_memory_sync();
        if (result != ESP_OK && result != ESP_ERR_INVALID_STATE)
        {
            ESP_LOGW("assistant", "Backend memory sync request failed: %s", esp_err_to_name(result));
        }
    }
    result = DeviceUpload::start();
    if (result != ESP_OK)
    {
        ESP_LOGE("assistant", "Serial SD uploader failed to start: %s", esp_err_to_name(result));
    }
    result = AudioI2S::set_capture_enabled(true);
    if (result != ESP_OK)
    {
        ESP_LOGE("assistant", "Cannot enable microphone after assistant startup: %s", esp_err_to_name(result));
        return;
    }
#ifndef DEVICE_USB_CAMERA_DISABLED
    result = DeviceCamera::start();
    if (result != ESP_OK)
    {
        ESP_LOGE("assistant", "USB camera host failed to start: %s", esp_err_to_name(result));
    }
#endif
    ESP_LOGI("assistant", "Audio hardware and device networking initialized");
}