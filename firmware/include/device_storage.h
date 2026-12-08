#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

namespace DeviceStorage {

constexpr size_t KNOWLEDGE_TERM_LENGTH = 48;
constexpr size_t MAX_FILE_UPLOAD_SIZE = 32 * 1024 * 1024;

struct FileUpload;

esp_err_t initialize();
bool available();
bool speech_models_ready();
esp_err_t save_backend_snapshot(const char* json, size_t length);
esp_err_t begin_file_upload(const char* relative_path, size_t expected_size, FileUpload** upload);
esp_err_t write_file_upload(FileUpload* upload, const uint8_t* data, size_t length);
esp_err_t finish_file_upload(FileUpload* upload);
void abort_file_upload(FileUpload* upload);
esp_err_t append_event(const char* event, const char* value);
esp_err_t append_note(const char* text);
esp_err_t append_todo(const char* text);
esp_err_t append_schedule(const char* text);
esp_err_t knowledge_terms(char (*terms)[KNOWLEDGE_TERM_LENGTH], size_t maximum, size_t* count);
esp_err_t search_knowledge(const char* query, char* answer, size_t answer_capacity);
esp_err_t play_wav(const char* filename);

}
