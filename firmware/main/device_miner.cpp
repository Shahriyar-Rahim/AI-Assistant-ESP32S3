#include "device_miner.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <unistd.h>

#include "cJSON.h"
#include "device_display.h"
#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "fcntl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "psa/crypto.h"
#include "sys/select.h"

namespace {

constexpr char TAG[] = "device_miner";
constexpr size_t MAX_POOL_HOST = 96;
constexpr size_t MAX_ADDRESS = 64;
constexpr size_t MAX_WORKER = 32;
constexpr size_t MAX_POOL_LINE = 2048;
constexpr size_t MAX_CHAIN_BYTES = 768;
constexpr size_t MAX_MERKLE_BRANCHES = 16;
constexpr uint32_t HASH_BATCH_SIZE = 256;

struct MinerConfig {
    char host[MAX_POOL_HOST + 1]{};
    uint16_t port = 0;
    char address[MAX_ADDRESS + 1]{};
    char worker[MAX_WORKER + 1]{};
};

struct MiningJob {
    bool valid = false;
    uint32_t revision = 0;
    char id[64]{};
    uint8_t previous_hash[32]{};
    uint8_t coinbase_prefix[256]{};
    size_t coinbase_prefix_len = 0;
    uint8_t coinbase_suffix[256]{};
    size_t coinbase_suffix_len = 0;
    uint8_t branches[MAX_MERKLE_BRANCHES][32]{};
    size_t branch_count = 0;
    uint32_t version = 0;
    uint32_t bits = 0;
    uint32_t time = 0;
};

SemaphoreHandle_t state_lock = nullptr;
MinerConfig config;
DeviceMiner::Status miner_status;
std::atomic_bool requested_running{false};
std::atomic_bool initialized{false};
std::atomic<uint32_t> next_job_revision{1};
std::array<char, 7> dashboard_pin{};
TickType_t failed_auth_window_start = 0;
uint8_t failed_auth_attempts = 0;
httpd_handle_t dashboard = nullptr;

bool valid_config_text(const char* value, size_t max_length, bool host) {
    if (value == nullptr || value[0] == '\0' || std::strlen(value) > max_length) return false;
    for (const unsigned char* cursor = reinterpret_cast<const unsigned char*>(value); *cursor; ++cursor) {
        const unsigned char c = *cursor;
        const bool valid = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9') || c == '.' || c == '-' ||
                           (!host && (c == '_' || c == '1'));
        if (!valid) return false;
    }
    return true;
}

bool parse_hex(const char* text, uint8_t* output, size_t expected, size_t capacity) {
    if (text == nullptr || output == nullptr || expected > capacity || std::strlen(text) != expected * 2) return false;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < expected; ++i) {
        const int hi = nibble(text[i * 2]);
        const int lo = nibble(text[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        output[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

bool parse_hex_u32(const char* text, uint32_t* value) {
    uint8_t bytes[4]{};
    if (!parse_hex(text, bytes, sizeof(bytes), sizeof(bytes))) return false;
    *value = (static_cast<uint32_t>(bytes[0]) << 24) |
             (static_cast<uint32_t>(bytes[1]) << 16) |
             (static_cast<uint32_t>(bytes[2]) << 8) | bytes[3];
    return true;
}

bool sha256(const uint8_t* input, size_t length, uint8_t output[32]) {
    size_t output_length = 0;
    return psa_hash_compute(PSA_ALG_SHA_256, input, length, output, 32, &output_length) == PSA_SUCCESS &&
           output_length == 32;
}

bool double_sha256(const uint8_t* input, size_t length, uint8_t output[32]) {
    uint8_t first[32];
    return sha256(input, length, first) && sha256(first, sizeof(first), output);
}

void difficulty_target(double difficulty, uint8_t target[32]) {
    std::memset(target, 0, 32);
    if (!std::isfinite(difficulty) || difficulty <= 0.0) return;
    const long double scaled_value =
        (65535.0L / static_cast<long double>(difficulty)) * 4294967296.0L;
    if (scaled_value >= static_cast<long double>(UINT64_MAX)) {
        std::memset(target, 0xff, 32);
        return;
    }
    const uint64_t scaled = static_cast<uint64_t>(scaled_value);
    for (size_t i = 0; i < sizeof(scaled); ++i) {
        target[9 - i] = static_cast<uint8_t>(scaled >> (i * 8));
    }
}

void compact_target(uint32_t bits, uint8_t target[32]) {
    std::memset(target, 0, 32);
    const uint8_t exponent = static_cast<uint8_t>(bits >> 24);
    const uint32_t mantissa = bits & 0x007fffffU;
    if (exponent <= 3) {
        const uint32_t value = mantissa >> (8U * (3U - exponent));
        target[29] = static_cast<uint8_t>(value >> 16);
        target[30] = static_cast<uint8_t>(value >> 8);
        target[31] = static_cast<uint8_t>(value);
        return;
    }
    const int offset = 32 - static_cast<int>(exponent);
    if (offset >= 0 && offset + 2 < 32) {
        target[offset] = static_cast<uint8_t>(mantissa >> 16);
        target[offset + 1] = static_cast<uint8_t>(mantissa >> 8);
        target[offset + 2] = static_cast<uint8_t>(mantissa);
    }
}

bool hash_meets_target(const uint8_t hash[32], const uint8_t target[32]) {
    for (size_t i = 0; i < 32; ++i) {
        if (hash[i] < target[i]) return true;
        if (hash[i] > target[i]) return false;
    }
    return true;
}

bool load_config(MinerConfig* result) {
    nvs_handle_t handle;
    const esp_err_t open_result = nvs_open("btcminer", NVS_READONLY, &handle);
    if (open_result == ESP_ERR_NVS_NOT_FOUND) return false;
    if (open_result != ESP_OK) {
        ESP_LOGE(TAG, "Cannot open saved miner settings: %s", esp_err_to_name(open_result));
        return false;
    }
    size_t host_len = sizeof(result->host);
    size_t address_len = sizeof(result->address);
    size_t worker_len = sizeof(result->worker);
    esp_err_t read_result = nvs_get_str(handle, "host", result->host, &host_len);
    if (read_result == ESP_OK) read_result = nvs_get_u16(handle, "port", &result->port);
    if (read_result == ESP_OK) read_result = nvs_get_str(handle, "address", result->address, &address_len);
    if (read_result == ESP_OK) read_result = nvs_get_str(handle, "worker", result->worker, &worker_len);
    nvs_close(handle);
    if (read_result != ESP_OK) {
        if (read_result != ESP_ERR_NVS_NOT_FOUND)
            ESP_LOGW(TAG, "Saved miner settings are incomplete: %s", esp_err_to_name(read_result));
        return false;
    }
    const bool valid = valid_config_text(result->host, MAX_POOL_HOST, true) &&
                       result->port != 0 && valid_config_text(result->address, MAX_ADDRESS, false) &&
                       valid_config_text(result->worker, MAX_WORKER, false);
    if (!valid) ESP_LOGW(TAG, "Saved miner settings are invalid and must be replaced");
    return valid;
}

esp_err_t persist_config(const MinerConfig& value) {
    nvs_handle_t handle;
    ESP_RETURN_ON_ERROR(nvs_open("btcminer", NVS_READWRITE, &handle), TAG, "Cannot open miner settings");
    esp_err_t result = nvs_set_str(handle, "host", value.host);
    if (result == ESP_OK) result = nvs_set_u16(handle, "port", value.port);
    if (result == ESP_OK) result = nvs_set_str(handle, "address", value.address);
    if (result == ESP_OK) result = nvs_set_str(handle, "worker", value.worker);
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    return result;
}

bool send_line(int socket_fd, const char* line) {
    auto send_all = [socket_fd](const char* data, size_t length) {
        size_t sent = 0;
        while (sent < length) {
            const int count = send(socket_fd, data + sent, length - sent, 0);
            if (count > 0) {
                sent += static_cast<size_t>(count);
                continue;
            }
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                fd_set writable;
                FD_ZERO(&writable);
                FD_SET(socket_fd, &writable);
                timeval timeout{2, 0};
                if (select(socket_fd + 1, nullptr, &writable, nullptr, &timeout) > 0) continue;
            }
            return false;
        }
        return true;
    };
    return send_all(line, std::strlen(line)) && send_all("\n", 1);
}

int connect_pool(const MinerConfig& current) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char port_text[8];
    std::snprintf(port_text, sizeof(port_text), "%u", current.port);
    addrinfo* addresses = nullptr;
    if (getaddrinfo(current.host, port_text, &hints, &addresses) != 0) return -1;
    int socket_fd = -1;
    for (addrinfo* address = addresses; address != nullptr; address = address->ai_next) {
        socket_fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (socket_fd < 0) continue;
        timeval timeout{2, 0};
        setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        if (connect(socket_fd, address->ai_addr, address->ai_addrlen) == 0) break;
        close(socket_fd);
        socket_fd = -1;
    }
    freeaddrinfo(addresses);
    return socket_fd;
}

bool decode_job(const cJSON* params, MiningJob* job) {
    if (!cJSON_IsArray(params) || cJSON_GetArraySize(params) < 9) return false;
    const cJSON* job_id = cJSON_GetArrayItem(params, 0);
    const cJSON* previous = cJSON_GetArrayItem(params, 1);
    const cJSON* prefix = cJSON_GetArrayItem(params, 2);
    const cJSON* suffix = cJSON_GetArrayItem(params, 3);
    const cJSON* branches = cJSON_GetArrayItem(params, 4);
    const cJSON* version = cJSON_GetArrayItem(params, 5);
    const cJSON* bits = cJSON_GetArrayItem(params, 6);
    const cJSON* timestamp = cJSON_GetArrayItem(params, 7);
    if (!cJSON_IsString(job_id) || std::strlen(job_id->valuestring) >= sizeof(job->id) ||
        !cJSON_IsString(previous) || !cJSON_IsString(prefix) || !cJSON_IsString(suffix) ||
        !cJSON_IsArray(branches) || cJSON_GetArraySize(branches) > MAX_MERKLE_BRANCHES ||
        !cJSON_IsString(version) || !cJSON_IsString(bits) || !cJSON_IsString(timestamp)) return false;
    if (!parse_hex(previous->valuestring, job->previous_hash, 32, 32)) return false;
    for (size_t i = 0; i < 8; ++i) {
        std::swap(job->previous_hash[i * 4], job->previous_hash[i * 4 + 3]);
        std::swap(job->previous_hash[i * 4 + 1], job->previous_hash[i * 4 + 2]);
    }
    const size_t prefix_size = std::strlen(prefix->valuestring) / 2;
    const size_t suffix_size = std::strlen(suffix->valuestring) / 2;
    if (prefix_size > sizeof(job->coinbase_prefix) || suffix_size > sizeof(job->coinbase_suffix) ||
        std::strlen(prefix->valuestring) % 2 != 0 || std::strlen(suffix->valuestring) % 2 != 0 ||
        !parse_hex(prefix->valuestring, job->coinbase_prefix, prefix_size, sizeof(job->coinbase_prefix)) ||
        !parse_hex(suffix->valuestring, job->coinbase_suffix, suffix_size, sizeof(job->coinbase_suffix))) return false;
    job->coinbase_prefix_len = prefix_size;
    job->coinbase_suffix_len = suffix_size;
    job->branch_count = static_cast<size_t>(cJSON_GetArraySize(branches));
    for (size_t i = 0; i < job->branch_count; ++i) {
        const cJSON* branch = cJSON_GetArrayItem(branches, static_cast<int>(i));
        if (!cJSON_IsString(branch) || !parse_hex(branch->valuestring, job->branches[i], 32, 32)) return false;
    }
    if (!parse_hex_u32(version->valuestring, &job->version) ||
        !parse_hex_u32(bits->valuestring, &job->bits) ||
        !parse_hex_u32(timestamp->valuestring, &job->time)) return false;
    std::strncpy(job->id, job_id->valuestring, sizeof(job->id) - 1);
    job->valid = true;
    job->revision = next_job_revision.fetch_add(1);
    return true;
}

void set_message(const char* message) {
    if (state_lock == nullptr || xSemaphoreTake(state_lock, pdMS_TO_TICKS(50)) != pdTRUE) return;
    std::snprintf(miner_status.message, sizeof(miner_status.message), "%s", message);
    xSemaphoreGive(state_lock);
}

void render_display() {
    const DeviceMiner::Status current = DeviceMiner::status();
    char rate[32];
    char shares[32];
    char state[32];
    std::snprintf(rate, sizeof(rate), "Rate: %.1f kH/s", current.hashrate_khs);
    std::snprintf(shares, sizeof(shares), "Shares: %lu/%lu",
                  static_cast<unsigned long>(current.shares_accepted),
                  static_cast<unsigned long>(current.shares_submitted));
    const char* pool_state = current.authorized ? "authorized" :
                             current.connected ? "connected" : "offline";
    std::snprintf(state, sizeof(state), "Pool: %s", pool_state);
    char pin_line[24];
    std::snprintf(pin_line, sizeof(pin_line), "Web PIN: %s", dashboard_pin.data());
    const char* rows[] = {state, rate, shares, pin_line};
    const esp_err_t result = DeviceDisplay::set_dashboard(
        "miner", "BITCOIN MINER", current.message,
        rows, 4, 0, 0, 0, 0, 0, nullptr, 10000);
    if (result != ESP_OK && result != ESP_ERR_INVALID_STATE)
        ESP_LOGW(TAG, "Cannot update miner display: %s", esp_err_to_name(result));
}

void set_connected(bool connected, bool authorized) {
    if (xSemaphoreTake(state_lock, pdMS_TO_TICKS(50)) != pdTRUE) return;
    miner_status.connected = connected;
    miner_status.authorized = authorized;
    xSemaphoreGive(state_lock);
}

void update_hashes(uint64_t hashes, uint32_t elapsed_ms) {
    if (xSemaphoreTake(state_lock, pdMS_TO_TICKS(50)) != pdTRUE) return;
    miner_status.total_hashes += hashes;
    miner_status.hashrate_khs = elapsed_ms == 0 ? 0.0f :
        static_cast<float>(hashes) / static_cast<float>(elapsed_ms);
    xSemaphoreGive(state_lock);
}

void increment_submitted_share() {
    if (xSemaphoreTake(state_lock, pdMS_TO_TICKS(50)) != pdTRUE) return;
    ++miner_status.shares_submitted;
    xSemaphoreGive(state_lock);
}

void record_share_result(bool accepted) {
    if (xSemaphoreTake(state_lock, pdMS_TO_TICKS(50)) != pdTRUE) return;
    if (accepted) ++miner_status.shares_accepted;
    else ++miner_status.shares_rejected;
    xSemaphoreGive(state_lock);
}

bool process_pool_line(const char* line, int socket_fd, const MinerConfig& current,
                       MiningJob* job, double* difficulty, char* extra_nonce1,
                       size_t* extra_nonce2_size, bool* authorized) {
    cJSON* message = cJSON_ParseWithLength(line, std::strlen(line));
    if (message == nullptr) {
        set_message("Invalid pool response");
        return true;
    }
    bool healthy = true;
    const cJSON* method = cJSON_GetObjectItemCaseSensitive(message, "method");
    const cJSON* params = cJSON_GetObjectItemCaseSensitive(message, "params");
    if (cJSON_IsString(method) && std::strcmp(method->valuestring, "mining.set_difficulty") == 0 &&
        cJSON_IsArray(params)) {
        const cJSON* value = cJSON_GetArrayItem(params, 0);
        if (cJSON_IsNumber(value) && value->valuedouble > 0) *difficulty = value->valuedouble;
    } else if (cJSON_IsString(method) && std::strcmp(method->valuestring, "mining.notify") == 0) {
        MiningJob next{};
        if (decode_job(params, &next)) {
            *job = next;
        } else {
            job->valid = false;
            set_message("Pool sent an invalid job");
        }
    } else {
        const cJSON* id = cJSON_GetObjectItemCaseSensitive(message, "id");
        const cJSON* result = cJSON_GetObjectItemCaseSensitive(message, "result");
        if (cJSON_IsNumber(id) && static_cast<uint32_t>(id->valuedouble) == 1 &&
            cJSON_IsArray(result) && cJSON_GetArraySize(result) >= 3) {
            const cJSON* extranonce = cJSON_GetArrayItem(result, 1);
            const cJSON* extranonce_size = cJSON_GetArrayItem(result, 2);
            if (cJSON_IsString(extranonce) && std::strlen(extranonce->valuestring) <= 32 &&
                cJSON_IsNumber(extranonce_size) && extranonce_size->valueint >= 1 &&
                extranonce_size->valueint <= 4) {
                std::strncpy(extra_nonce1, extranonce->valuestring, 32);
                *extra_nonce2_size = static_cast<size_t>(extranonce_size->valueint);
                char username[100];
                std::snprintf(username, sizeof(username), "%s.%s", current.address, current.worker);
                cJSON* auth = cJSON_CreateObject();
                cJSON_AddNumberToObject(auth, "id", 2);
                cJSON_AddStringToObject(auth, "method", "mining.authorize");
                cJSON* auth_params = cJSON_AddArrayToObject(auth, "params");
                cJSON_AddItemToArray(auth_params, cJSON_CreateString(username));
                cJSON_AddItemToArray(auth_params, cJSON_CreateString("x"));
                char* serialized = cJSON_PrintUnformatted(auth);
                if (serialized != nullptr) {
                    healthy = send_line(socket_fd, serialized);
                    cJSON_free(serialized);
                } else {
                    healthy = false;
                }
                cJSON_Delete(auth);
                set_message(healthy ? "Pool subscribed" : "Pool socket send failed");
            }
        } else if (cJSON_IsNumber(id) && static_cast<uint32_t>(id->valuedouble) == 2) {
            *authorized = cJSON_IsTrue(result);
            set_message(*authorized ? "Pool authorized" : "Pool authorization rejected");
        } else if (cJSON_IsNumber(id) && id->valueint >= 10) {
            record_share_result(cJSON_IsTrue(result));
            set_message(cJSON_IsTrue(result) ? "Share accepted" : "Share rejected");
        }
    }
    cJSON_Delete(message);
    return healthy;
}

void mining_task(void*) {
    while (true) {
        if (!requested_running.load()) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        MinerConfig current{};
        if (xSemaphoreTake(state_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
            current = config;
            xSemaphoreGive(state_lock);
        }
        if (current.host[0] == '\0') {
            set_message("Configure pool and address");
            requested_running.store(false);
            continue;
        }
        const int socket_fd = connect_pool(current);
        if (socket_fd < 0) {
            set_connected(false, false);
            if (!requested_running.load()) continue;
            set_message("Pool connection failed");
            render_display();
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        if (!requested_running.load()) {
            close(socket_fd);
            set_connected(false, false);
            continue;
        }
        const int flags = fcntl(socket_fd, F_GETFL, 0);
        if (flags < 0 || fcntl(socket_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            close(socket_fd);
            set_connected(false, false);
            set_message("Cannot configure pool socket");
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        set_connected(true, false);
        set_message("Subscribing to pool");
        if (!send_line(socket_fd, "{\"id\":1,\"method\":\"mining.subscribe\",\"params\":[\"ESP32S3-Assistant/1\"]}")) {
            close(socket_fd);
            set_connected(false, false);
            set_message("Pool socket send failed");
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        std::string receive_buffer;
        MiningJob job{};
        char extra_nonce1[33]{};
        size_t extra_nonce2_size = 4;
        uint32_t extra_nonce2 = esp_random();
        uint32_t next_share_id = 10;
        double difficulty = 1.0;
        bool authorized = false;
        uint32_t nonce = 0;
        uint64_t sample_hashes = 0;
        uint32_t sample_started = xTaskGetTickCount();
        uint32_t last_display = sample_started;
        uint8_t header[80]{};
        uint8_t pool_target[32]{};
        uint8_t block_target[32]{};
        uint32_t active_revision = 0;
        double active_difficulty = 0.0;
        bool connection_failed = false;

        while (requested_running.load() && !connection_failed) {
            char incoming[256];
            const int received = recv(socket_fd, incoming, sizeof(incoming), 0);
            if (received > 0) {
                for (int i = 0; i < received; ++i) {
                    if (incoming[i] == '\n') {
                        while (!receive_buffer.empty() && receive_buffer.back() == '\r') receive_buffer.pop_back();
                        if (!receive_buffer.empty() &&
                            !process_pool_line(receive_buffer.c_str(), socket_fd, current, &job, &difficulty,
                                               extra_nonce1, &extra_nonce2_size, &authorized)) {
                            connection_failed = true;
                            break;
                        }
                        receive_buffer.clear();
                    } else if (receive_buffer.size() < MAX_POOL_LINE) {
                        receive_buffer.push_back(incoming[i]);
                    } else {
                        receive_buffer.clear();
                        set_message("Pool sent oversized message");
                    }
                }
            } else if (received == 0) {
                break;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                connection_failed = true;
                set_message("Pool connection lost");
                break;
            }
            set_connected(true, authorized);
            if (authorized && job.valid) {
                if (active_revision != job.revision) {
                    ++extra_nonce2;
                    uint8_t merkle[32];
                    uint8_t coinbase[MAX_CHAIN_BYTES];
                    size_t offset = 0;
                    uint8_t extra1[16]{};
                    const size_t extra1_size = std::strlen(extra_nonce1) / 2;
                    if (extra1_size > sizeof(extra1) ||
                        !parse_hex(extra_nonce1, extra1, extra1_size, sizeof(extra1))) {
                        set_message("Invalid pool extranonce");
                        break;
                    }
                    std::memcpy(coinbase + offset, job.coinbase_prefix, job.coinbase_prefix_len);
                    offset += job.coinbase_prefix_len;
                    std::memcpy(coinbase + offset, extra1, extra1_size);
                    offset += extra1_size;
                    for (size_t i = 0; i < extra_nonce2_size; ++i)
                        coinbase[offset++] = static_cast<uint8_t>(extra_nonce2 >> (i * 8));
                    std::memcpy(coinbase + offset, job.coinbase_suffix, job.coinbase_suffix_len);
                    offset += job.coinbase_suffix_len;
                    if (!double_sha256(coinbase, offset, merkle)) {
                        set_message("SHA-256 operation failed");
                        connection_failed = true;
                        break;
                    }
                    uint8_t joined[64];
                    for (size_t i = 0; i < job.branch_count; ++i) {
                        std::memcpy(joined, merkle, 32);
                        std::memcpy(joined + 32, job.branches[i], 32);
                        if (!double_sha256(joined, sizeof(joined), merkle)) {
                            set_message("SHA-256 operation failed");
                            connection_failed = true;
                            break;
                        }
                    }
                    if (connection_failed) break;
                    std::memcpy(header, &job.version, 4);
                    std::memcpy(header + 4, job.previous_hash, 32);
                    std::memcpy(header + 36, merkle, 32);
                    std::memcpy(header + 68, &job.time, 4);
                    std::memcpy(header + 72, &job.bits, 4);
                    compact_target(job.bits, block_target);
                    active_revision = job.revision;
                    nonce = esp_random();
                }
                if (active_difficulty != difficulty) {
                    difficulty_target(difficulty, pool_target);
                    active_difficulty = difficulty;
                }
                for (uint32_t batch = 0; batch < HASH_BATCH_SIZE && requested_running.load(); ++batch) {
                    uint8_t hash[32];
                    std::memcpy(header + 76, &nonce, 4);
                    uint8_t first_hash[32];
                    if (!sha256(header, sizeof(header), first_hash) ||
                        !sha256(first_hash, sizeof(first_hash), hash)) {
                        set_message("SHA-256 operation failed");
                        connection_failed = true;
                        break;
                    }
                    ++sample_hashes;
                    uint8_t hash_be[32];
                    for (size_t byte = 0; byte < sizeof(hash); ++byte)
                        hash_be[byte] = hash[sizeof(hash) - 1 - byte];
                    if (hash_meets_target(hash_be, pool_target) || hash_meets_target(hash_be, block_target)) {
                        char extranonce2_hex[9]{};
                        char ntime_hex[9]{};
                        char nonce_hex[9]{};
                        for (size_t i = 0; i < extra_nonce2_size; ++i)
                            std::snprintf(extranonce2_hex + i * 2, sizeof(extranonce2_hex) - i * 2,
                                          "%02x", static_cast<uint8_t>(extra_nonce2 >> (i * 8)));
                        std::snprintf(ntime_hex, sizeof(ntime_hex), "%08lx",
                                      static_cast<unsigned long>(job.time));
                        std::snprintf(nonce_hex, sizeof(nonce_hex), "%08lx",
                                      static_cast<unsigned long>(nonce));
                        char username[100];
                        std::snprintf(username, sizeof(username), "%s.%s", current.address, current.worker);
                        cJSON* submit = cJSON_CreateObject();
                        cJSON_AddNumberToObject(submit, "id", next_share_id++);
                        cJSON_AddStringToObject(submit, "method", "mining.submit");
                        cJSON* params = cJSON_AddArrayToObject(submit, "params");
                        cJSON_AddItemToArray(params, cJSON_CreateString(username));
                        cJSON_AddItemToArray(params, cJSON_CreateString(job.id));
                        cJSON_AddItemToArray(params, cJSON_CreateString(extranonce2_hex));
                        cJSON_AddItemToArray(params, cJSON_CreateString(ntime_hex));
                        cJSON_AddItemToArray(params, cJSON_CreateString(nonce_hex));
                        char* serialized = cJSON_PrintUnformatted(submit);
                        if (serialized != nullptr) {
                            if (!send_line(socket_fd, serialized)) connection_failed = true;
                            cJSON_free(serialized);
                        } else {
                            connection_failed = true;
                        }
                        cJSON_Delete(submit);
                        if (connection_failed) {
                            set_message("Pool socket send failed");
                            break;
                        }
                        increment_submitted_share();
                    }
                    if (connection_failed) break;
                    ++nonce;
                    if (nonce == 0) {
                        ++extra_nonce2;
                        active_revision = 0;
                        break;
                    }
                }
            } else {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            const uint32_t now = xTaskGetTickCount();
            if (now - sample_started >= pdMS_TO_TICKS(2000)) {
                const uint32_t elapsed = (now - sample_started) * portTICK_PERIOD_MS;
                update_hashes(sample_hashes, elapsed);
                sample_hashes = 0;
                sample_started = now;
            }
            if (now - last_display >= pdMS_TO_TICKS(3000)) {
                render_display();
                last_display = now;
            }
        }
        close(socket_fd);
        set_connected(false, false);
        if (requested_running.load()) vTaskDelay(pdMS_TO_TICKS(3000));
    }
}

bool authorized_request(httpd_req_t* request) {
    if (dashboard_pin[0] == '\0') return false;
    const TickType_t now = xTaskGetTickCount();
    if (now - failed_auth_window_start >= pdMS_TO_TICKS(60000)) {
        failed_auth_window_start = now;
        failed_auth_attempts = 0;
    }
    if (failed_auth_attempts >= 10) return false;
    char header[160]{};
    const bool header_present =
        httpd_req_get_hdr_value_str(request, "Authorization", header, sizeof(header)) == ESP_OK;
    char expected[32]{};
    std::snprintf(expected, sizeof(expected), "Bearer %s", dashboard_pin.data());
    const bool matches = header_present && std::strlen(header) == std::strlen(expected) &&
                         std::memcmp(header, expected, std::strlen(expected)) == 0;
    if (matches) return true;
    ++failed_auth_attempts;
    return false;
}

esp_err_t status_handler(httpd_req_t* request) {
    if (!authorized_request(request)) {
        httpd_resp_set_status(request, "401 Unauthorized");
        return httpd_resp_sendstr(request, "Dashboard PIN required");
    }
    const auto current = DeviceMiner::status();
    cJSON* json = cJSON_CreateObject();
    cJSON_AddBoolToObject(json, "configured", current.configured);
    cJSON_AddBoolToObject(json, "running", current.running);
    cJSON_AddBoolToObject(json, "connected", current.connected);
    cJSON_AddBoolToObject(json, "authorized", current.authorized);
    cJSON_AddNumberToObject(json, "totalHashes", static_cast<double>(current.total_hashes));
    cJSON_AddNumberToObject(json, "hashrateKHs", current.hashrate_khs);
    cJSON_AddNumberToObject(json, "sharesSubmitted", current.shares_submitted);
    cJSON_AddNumberToObject(json, "sharesAccepted", current.shares_accepted);
    cJSON_AddNumberToObject(json, "sharesRejected", current.shares_rejected);
    cJSON_AddStringToObject(json, "message", current.message);
    char* body = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (body == nullptr) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Could not encode status");
    httpd_resp_set_type(request, "application/json");
    const esp_err_t result = httpd_resp_sendstr(request, body);
    cJSON_free(body);
    return result;
}

esp_err_t config_handler(httpd_req_t* request) {
    if (!authorized_request(request)) {
        httpd_resp_set_status(request, "401 Unauthorized");
        return httpd_resp_sendstr(request, "Dashboard PIN required");
    }
    if (request->content_len <= 0 || request->content_len > 512)
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid configuration size");
    std::array<char, 513> body{};
    size_t received = 0;
    while (received < static_cast<size_t>(request->content_len)) {
        const int count = httpd_req_recv(request, body.data() + received,
                                         request->content_len - received);
        if (count <= 0) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Incomplete configuration");
        received += static_cast<size_t>(count);
    }
    cJSON* json = cJSON_ParseWithLength(body.data(), received);
    const cJSON* host = json == nullptr ? nullptr : cJSON_GetObjectItemCaseSensitive(json, "host");
    const cJSON* port = json == nullptr ? nullptr : cJSON_GetObjectItemCaseSensitive(json, "port");
    const cJSON* address = json == nullptr ? nullptr : cJSON_GetObjectItemCaseSensitive(json, "address");
    const cJSON* worker = json == nullptr ? nullptr : cJSON_GetObjectItemCaseSensitive(json, "worker");
    esp_err_t result = ESP_ERR_INVALID_ARG;
    if (cJSON_IsString(host) && cJSON_IsNumber(port) && cJSON_IsString(address) && cJSON_IsString(worker) &&
        port->valueint > 0 && port->valueint <= UINT16_MAX) {
        result = DeviceMiner::configure(host->valuestring, static_cast<uint16_t>(port->valueint),
                                       address->valuestring, worker->valuestring);
    }
    cJSON_Delete(json);
    if (result == ESP_ERR_INVALID_STATE) {
        httpd_resp_set_status(request, "409 Conflict");
        return httpd_resp_sendstr(request, "Stop mining before changing pool configuration");
    }
    if (result != ESP_OK)
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid pool configuration");
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, "{\"saved\":true}");
}

esp_err_t control_handler(httpd_req_t* request) {
    if (!authorized_request(request)) {
        httpd_resp_set_status(request, "401 Unauthorized");
        return httpd_resp_sendstr(request, "Device token required");
    }
    if (request->content_len <= 0 || request->content_len > 128)
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid control size");
    std::array<char, 129> body{};
    size_t received = 0;
    while (received < static_cast<size_t>(request->content_len)) {
        const int count = httpd_req_recv(request, body.data() + received,
                                         request->content_len - received);
        if (count <= 0) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Incomplete control");
        received += static_cast<size_t>(count);
    }
    cJSON* json = cJSON_ParseWithLength(body.data(), received);
    const cJSON* action = json == nullptr ? nullptr : cJSON_GetObjectItemCaseSensitive(json, "action");
    if (!cJSON_IsString(action)) {
        cJSON_Delete(json);
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid action");
    }
    const esp_err_t result = std::strcmp(action->valuestring, "start") == 0 ? DeviceMiner::start() :
                             std::strcmp(action->valuestring, "stop") == 0 ? DeviceMiner::stop() : ESP_ERR_INVALID_ARG;
    cJSON_Delete(json);
    if (result != ESP_OK) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Miner is not configured");
    return httpd_resp_sendstr(request, "{\"ok\":true}");
}

esp_err_t page_handler(httpd_req_t* request) {
    static constexpr char page[] =
        "<!doctype html><meta name=viewport content='width=device-width'><title>Buddy miner</title>"
        "<style>body{font:16px system-ui;max-width:680px;margin:2rem auto;padding:0 1rem;background:#101827;color:#eef}"
        "input,button{box-sizing:border-box;padding:.65rem;margin:.25rem}input{width:100%}button{background:#46d3b1;border:0}"
        "pre{white-space:pre-wrap}section{border:1px solid #536078;padding:1rem;margin:1rem 0;border-radius:.7rem}</style>"
        "<h1>Bitcoin Miner</h1><p>ESP32-S3 mining is experimental and not economically competitive. "
        "Use a trusted pool. This Stratum v1 connection and dashboard use plaintext HTTP; use only a trusted network.</p>"
        "<label>6-digit PIN shown on device display<input id=pin type=password inputmode=numeric maxlength=6 autocomplete=off></label>"
        "<section><h2>Status</h2><pre id=status>Enter the dashboard PIN to load status.</pre>"
        "<button id=start>Start</button><button id=stop>Stop</button></section>"
        "<section><h2>Pool setup</h2><form id=config><label>Pool host<input name=host required maxlength=96></label>"
        "<label>Port<input name=port type=number min=1 max=65535 required></label>"
        "<label>Bitcoin payout address<input name=address required maxlength=64></label>"
        "<label>Worker<input name=worker value=esp32 required maxlength=32></label>"
        "<button>Save configuration</button></form></section><pre id=message></pre>"
        "<script>const t=document.querySelector('#pin'),s=document.querySelector('#status'),m=document.querySelector('#message');"
        "const call=async(path,body)=>{const r=await fetch(path,{method:body?'POST':'GET',headers:{Authorization:'Bearer '+t.value,"
        "'Content-Type':'application/json'},body:body?JSON.stringify(body):undefined});if(!r.ok)throw Error(await r.text());return r.json()};"
        "const refresh=async()=>{try{s.textContent=JSON.stringify(await call('/miner/api/status'),null,2)}catch(e){s.textContent=String(e)}};"
        "document.querySelector('#config').onsubmit=async e=>{e.preventDefault();try{const d=Object.fromEntries(new FormData(e.target));"
        "d.port=Number(d.port);await call('/miner/api/config',d);m.textContent='Saved';refresh()}catch(x){m.textContent=String(x)}};"
        "for(const a of ['start','stop'])document.querySelector('#'+a).onclick=async()=>{try{await call('/miner/api/control',{action:a});refresh()}"
        "catch(e){m.textContent=String(e)}};t.onchange=refresh;setInterval(()=>{if(t.value)refresh()},3000);</script>";
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    return httpd_resp_send(request, page, HTTPD_RESP_USE_STRLEN);
}

} // namespace

namespace DeviceMiner {

Status status() {
    Status result{};
    if (state_lock == nullptr || xSemaphoreTake(state_lock, pdMS_TO_TICKS(100)) != pdTRUE) return result;
    result = miner_status;
    result.running = requested_running.load();
    xSemaphoreGive(state_lock);
    return result;
}

esp_err_t initialize() {
    if (initialized.load()) return ESP_OK;
    const psa_status_t crypto_result = psa_crypto_init();
    if (crypto_result != PSA_SUCCESS) {
        ESP_LOGE(TAG, "Cannot initialize SHA-256 support: %d", static_cast<int>(crypto_result));
        return ESP_FAIL;
    }
    state_lock = xSemaphoreCreateMutex();
    if (state_lock == nullptr) return ESP_ERR_NO_MEM;
    std::snprintf(dashboard_pin.data(), dashboard_pin.size(), "%06lu",
                  static_cast<unsigned long>(esp_random() % 1000000U));
    MinerConfig loaded{};
    const bool configured = load_config(&loaded);
    if (configured) config = loaded;
    miner_status.configured = configured;
    std::snprintf(miner_status.message, sizeof(miner_status.message), "%s",
                  configured ? "Ready; start by voice or dashboard" : "Pool configuration required");
    if (xTaskCreate(mining_task, "bitcoin_miner", 8192, nullptr, 2, nullptr) != pdPASS) {
        vSemaphoreDelete(state_lock);
        state_lock = nullptr;
        return ESP_ERR_NO_MEM;
    }
    initialized.store(true);
    render_display();
    return ESP_OK;
}

esp_err_t start_dashboard() {
    if (!initialized.load()) return ESP_ERR_INVALID_STATE;
    if (dashboard != nullptr) return ESP_OK;
    httpd_config_t server_config = HTTPD_DEFAULT_CONFIG();
    server_config.server_port = 8080;
    server_config.ctrl_port = 32769;
    server_config.max_uri_handlers = 4;
    server_config.stack_size = 6144;
    esp_err_t result = httpd_start(&dashboard, &server_config);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "Cannot start miner dashboard: %s", esp_err_to_name(result));
        return result;
    }
    const httpd_uri_t routes[] = {
        {.uri = "/miner", .method = HTTP_GET, .handler = page_handler, .user_ctx = nullptr},
        {.uri = "/miner/api/status", .method = HTTP_GET, .handler = status_handler, .user_ctx = nullptr},
        {.uri = "/miner/api/config", .method = HTTP_POST, .handler = config_handler, .user_ctx = nullptr},
        {.uri = "/miner/api/control", .method = HTTP_POST, .handler = control_handler, .user_ctx = nullptr},
    };
    for (const auto& route : routes) {
        result = httpd_register_uri_handler(dashboard, &route);
        if (result != ESP_OK) {
            httpd_stop(dashboard);
            dashboard = nullptr;
            ESP_LOGE(TAG, "Cannot register miner dashboard route: %s", esp_err_to_name(result));
            return result;
        }
    }
    return ESP_OK;
}

esp_err_t configure(const char* host, uint16_t port, const char* address, const char* worker) {
    if (state_lock == nullptr || !valid_config_text(host, MAX_POOL_HOST, true) || port == 0 ||
        !valid_config_text(address, MAX_ADDRESS, false) || !valid_config_text(worker, MAX_WORKER, false))
        return ESP_ERR_INVALID_ARG;
    if (requested_running.load()) return ESP_ERR_INVALID_STATE;
    MinerConfig updated{};
    std::snprintf(updated.host, sizeof(updated.host), "%s", host);
    updated.port = port;
    std::snprintf(updated.address, sizeof(updated.address), "%s", address);
    std::snprintf(updated.worker, sizeof(updated.worker), "%s", worker);
    if (xSemaphoreTake(state_lock, pdMS_TO_TICKS(100)) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (requested_running.load()) {
        xSemaphoreGive(state_lock);
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t persist_result = persist_config(updated);
    if (persist_result != ESP_OK) {
        xSemaphoreGive(state_lock);
        return persist_result;
    }
    config = updated;
    miner_status.configured = true;
    std::snprintf(miner_status.message, sizeof(miner_status.message), "Pool configuration saved");
    xSemaphoreGive(state_lock);
    return ESP_OK;
}

esp_err_t start() {
    if (state_lock == nullptr || xSemaphoreTake(state_lock, pdMS_TO_TICKS(100)) != pdTRUE)
        return ESP_ERR_INVALID_STATE;
    const bool configured = miner_status.configured;
    xSemaphoreGive(state_lock);
    if (!configured) return ESP_ERR_INVALID_STATE;
    requested_running.store(true);
    set_message("Connecting to pool");
    render_display();
    return ESP_OK;
}

esp_err_t stop() {
    if (state_lock == nullptr) return ESP_ERR_INVALID_STATE;
    requested_running.store(false);
    set_connected(false, false);
    set_message("Mining stopped");
    if (xSemaphoreTake(state_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        miner_status.hashrate_khs = 0.0f;
        xSemaphoreGive(state_lock);
    }
    render_display();
    return ESP_OK;
}

void handle_control(const char* action) {
    if (action == nullptr) return;
    if (std::strcmp(action, "start") == 0) {
        const esp_err_t result = start();
        if (result != ESP_OK) set_message("Configure pool on /miner first");
    } else if (std::strcmp(action, "stop") == 0) {
        stop();
    } else if (std::strcmp(action, "status") == 0) {
        render_display();
    }
}

} // namespace DeviceMiner
