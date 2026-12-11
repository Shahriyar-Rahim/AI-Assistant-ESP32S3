#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

namespace DeviceStorage {

constexpr size_t KNOWLEDGE_TERM_LENGTH = 48;
constexpr size_t MAX_FILE_UPLOAD_SIZE = 32 * 1024 * 1024;
constexpr size_t SD_DIRECTORY_ENTRY_NAME_LENGTH = 128;
constexpr size_t SD_DIRECTORY_ENTRY_CAPACITY = 32;
constexpr size_t SD_READ_CHUNK_MAX = 384;

struct FileUpload;
struct SdDirectoryEntry {
    char name[SD_DIRECTORY_ENTRY_NAME_LENGTH];
    size_t size;
    bool is_directory;
};

esp_err_t initialize();
bool available();
bool sd_card_available();
bool usb_msc_available();
bool speech_models_ready();
esp_err_t speech_models_root(char* path, size_t capacity);
esp_err_t list_sd_directory(
    const char* relative_path,
    SdDirectoryEntry* entries,
    size_t capacity,
    size_t* count);
esp_err_t get_sd_file_size(const char* relative_path, size_t* size);
esp_err_t read_sd_file_chunk(
    const char* relative_path,
    size_t offset,
    uint8_t* output,
    size_t capacity,
    size_t* bytes_read);
esp_err_t get_local_usage_log_size(size_t* size);
esp_err_t read_local_usage_log_chunk(
    size_t offset,
    uint8_t* output,
    size_t capacity,
    size_t* bytes_read);
esp_err_t list_usb_directory(
    const char* relative_path,
    SdDirectoryEntry* entries,
    size_t capacity,
    size_t* count);
esp_err_t get_usb_file_size(const char* relative_path, size_t* size);
esp_err_t read_usb_file_chunk(
    const char* relative_path,
    size_t offset,
    uint8_t* output,
    size_t capacity,
    size_t* bytes_read);
esp_err_t start_usb_msc();
esp_err_t poll_usb_msc_events(uint32_t timeout_ms);
esp_err_t save_backend_snapshot(const char* json, size_t length);
esp_err_t begin_file_upload(const char* relative_path, size_t expected_size, FileUpload** upload);
esp_err_t write_file_upload(FileUpload* upload, const uint8_t* data, size_t length);
esp_err_t finish_file_upload(FileUpload* upload);
void abort_file_upload(FileUpload* upload);
esp_err_t append_event(const char* event, const char* value);
esp_err_t append_note(const char* text);
esp_err_t append_todo(const char* text);
esp_err_t list_todos(char (*items)[64], size_t maximum, size_t* count, size_t* total_count);
esp_err_t list_notes(char (*items)[64], size_t maximum, size_t* count, size_t* total_count);
esp_err_t append_schedule(const char* text);
esp_err_t knowledge_terms(char (*terms)[KNOWLEDGE_TERM_LENGTH], size_t maximum, size_t* count);
esp_err_t search_knowledge(const char* query, char* answer, size_t answer_capacity);
esp_err_t play_wav(const char* filename);

}
