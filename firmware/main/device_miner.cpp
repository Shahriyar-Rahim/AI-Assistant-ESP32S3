#include "device_miner.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

#include "cJSON.h"
#include "audio_i2s.h"
#include "device_display.h"
#include "device_network.h"
#include "miner_sha256.h"
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "psa/crypto.h"
#include "sys/time.h"
#include "unistd.h"

namespace
{

    constexpr char TAG[] = "device_miner";
    constexpr char NVS_NAMESPACE[] = "miner";
    constexpr uint16_t HTTP_PORT = 8080;
    constexpr size_t MAX_REQUEST_BYTES = 768;
    constexpr size_t STRATUM_LINE_BYTES = 4096;
    constexpr size_t MAX_MERKLE_BRANCHES = 16;
    constexpr size_t MAX_PENDING_EVENTS = 16;
    constexpr size_t MAX_PENDING_SHARES = 8;
    constexpr uint64_t TARGET_SCALE = 1'000'000;

    struct PoolConfig
    {
        char host[96]{};
        char username[128]{};
        char password[48]{"x"};
        uint16_t port = 0;
    };

    struct Work
    {
        char job_id[64]{};
        char previous_hash[65]{};
        char coinbase_first[1200]{};
        char coinbase_last[1200]{};
        char version[9]{};
        char nbits[9]{};
        char ntime[9]{};
        char branches[MAX_MERKLE_BRANCHES][65]{};
        size_t branch_count = 0;
        bool clean_jobs = false;
        bool valid = false;
    };

    struct MinerSnapshot
    {
        PoolConfig config{};
        char status[40]{"Waiting for Wi-Fi"};
        char pin[7]{};
        bool configured = false;
        bool running = false;
        uint64_t hashes = 0;
        uint64_t submitted = 0;
        uint64_t accepted = 0;
        uint64_t rejected = 0;
        uint64_t block_candidates = 0;
        uint32_t pending_events = 0;
        double hashes_per_second = 0;
        double best_share_difficulty = 0;
    };

    struct PendingShare
    {
        uint32_t request_id = 0;
        char event_id[33]{};
        bool in_use = false;
    };

    struct StratumSession
    {
        int socket_fd = -1;
        bool subscribed = false;
        bool authorized = false;
        bool authorization_failed = false;
        bool job_changed = false;
        bool difficulty_valid = false;
        size_t extra_nonce2_size = 0;
        std::array<uint8_t, 16> extra_nonce1{};
        size_t extra_nonce1_size = 0;
        std::array<uint8_t, 8> extra_nonce2{};
        double difficulty = 1.0;
        std::array<uint8_t, 32> share_target{};
        Work work{};
        Work staged_work{};
        std::array<PendingShare, MAX_PENDING_SHARES> pending_shares{};
        std::array<char, STRATUM_LINE_BYTES> line{};
        std::array<uint8_t, 1024> coinbase{};
        std::array<uint8_t, 1200> coinbase_first{};
        std::array<uint8_t, 1200> coinbase_last{};
        std::array<uint8_t, 32> merkle{};
        std::array<uint8_t, 32> branch{};
        std::array<uint8_t, 64> merkle_pair{};
        size_t line_size = 0;
        uint32_t next_request_id = 3;
    };

    struct MinerEvent
    {
        char event_id[33]{};
        char outcome[10]{"pending"};
        char job_id[64]{};
        char nonce[9]{};
        char share_hash[65]{};
        double share_difficulty = 0;
        double pool_difficulty = 1;
        bool block_candidate = false;
        bool valid = false;
    };

    struct HashWork
    {
        uint32_t generation = 0;
        uint32_t next_nonce = 0;
        uint8_t header[80]{};
        MinerSha256::Midstate midstate{};
        std::array<uint8_t, 32> share_target{};
        std::array<uint8_t, 32> network_target{};
        char job_id[64]{};
        char extra_nonce2[17]{};
        char ntime[9]{};
        double difficulty = 1;
        bool valid = false;
    };

    struct HashCandidate
    {
        uint32_t generation = 0;
        uint32_t nonce = 0;
        double share_difficulty = 0;
        bool block_candidate = false;
        bool nonce_exhausted = false;
        char event_id[33]{};
        char job_id[64]{};
        char share_hash[65]{};
        char extra_nonce2[17]{};
        char ntime[9]{};
    };

    SemaphoreHandle_t state_mutex = nullptr;
    SemaphoreHandle_t lifecycle_mutex = nullptr;
    SemaphoreHandle_t event_queue_mutex = nullptr;
    SemaphoreHandle_t hash_work_mutex = nullptr;
    TaskHandle_t miner_task_handle = nullptr;
    TaskHandle_t hash_task_handle = nullptr;
    TaskHandle_t event_sync_task_handle = nullptr;
    QueueHandle_t hash_candidates = nullptr;
    std::atomic_bool miner_task_stopped{true};
    std::atomic_bool hash_worker_quiesced{true};
    std::atomic_bool mining_cleanup_pending{false};
    std::atomic_bool mining_services_paused{false};
    std::atomic_bool server_task_pending{false};
    std::atomic_bool dashboard_started{false};
    std::atomic_bool station_connected{false};
    std::atomic_bool mining_enabled{false};
    std::atomic<int> active_socket{-1};
    std::atomic_bool crypto_initialized{false};
    std::atomic_bool hash_candidate_overflow{false};
    std::atomic<uint32_t> published_hash_generation{0};
    std::array<MinerEvent, MAX_PENDING_EVENTS> pending_events{};
    HashWork shared_hash_work{};
    PoolConfig pool_config{};
    MinerSnapshot miner_state{};
    uint8_t failed_pin_attempts = 0;
    int64_t pin_blocked_until_us = 0;

    constexpr char DASHBOARD_PAGE[] = R"HTML(<!doctype html>
<html lang="en"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP32-S3 Lottery Miner</title>
<style>
body{font:16px system-ui;max-width:720px;margin:2rem auto;padding:0 1rem;background:#101827;color:#eef}
section{border:1px solid #536078;padding:1rem;margin:1rem 0;border-radius:.7rem}
input{box-sizing:border-box;width:100%;padding:.7rem;margin:.35rem 0 1rem}
button{padding:.75rem 1rem;margin:.25rem;background:#46d3b1;border:0;border-radius:.3rem}
pre{white-space:pre-wrap;overflow-wrap:anywhere}label{display:block}
</style>
<h1>ESP32-S3 Lottery Miner</h1>
<p>Best-effort CPU mining only. This chip is not competitive Bitcoin mining hardware; shares and payouts are not guaranteed. No private keys are requested or stored.</p>
<section><label>PIN shown on the device display<input id="pin" inputmode="numeric" maxlength="6" autocomplete="off"></label>
<button id="connect">Connect</button><pre id="status">Enter the device PIN.</pre></section>
<section><h2>Pool settings</h2>
<p>Use a trusted pool and network. Stratum v1 traffic is not encrypted.</p>
<label>Pool hostname<input id="host" maxlength="95" placeholder="pool.example"></label>
<label>Pool port<input id="port" type="number" min="1" max="65535"></label>
<label>Username / payout address and worker<input id="username" maxlength="127"></label>
<label>Pool password<input id="password" maxlength="47" placeholder="Leave blank to keep the saved password"></label>
<button id="save">Save settings</button><button id="start">Start mining</button><button id="stop">Stop mining</button>
<pre id="result"></pre></section>
<script>
const byId=id=>document.getElementById(id), pin=()=>byId('pin').value.trim();
const headers=extra=>Object.assign({'X-Miner-Pin':pin()},extra||{});
const showStatus=async(populate=false)=>{if(!pin())return;try{
 const r=await fetch('/api/status',{headers:headers()});const d=await r.json();
 if(!r.ok)throw Error(d.error||r.statusText);
 byId('status').textContent=[
  `State: ${d.state} (${d.running?'running':'stopped'})`,
  `Pool: ${d.host||'not configured'}:${d.port||'n/a'}`,
  `Hashrate: ${Number(d.hashrate_khs||0).toFixed(2)} kH/s`,
  `Shares: ${d.accepted} accepted / ${d.rejected} rejected / ${d.submitted} submitted`,
  `Best share difficulty: ${Number(d.best_share_difficulty||0).toPrecision(5)}`,
  `Network-target candidates: ${d.block_candidates}`,
  `Offline events queued for backend: ${d.pending_events}`
 ].join('\n');
 if(populate){byId('host').value=d.host||'';byId('port').value=d.port||'';
 byId('username').value=d.username||'';}
 }catch(e){byId('status').textContent=String(e)}};
const post=async(path,data)=>{const r=await fetch(path,{method:'POST',headers:headers({'Content-Type':'application/json'}),body:JSON.stringify(data||{})});
 const d=await r.json().catch(()=>({error:r.statusText}));byId('result').textContent=JSON.stringify(d,null,2);await showStatus()};
byId('connect').onclick=()=>showStatus(true);
byId('save').onclick=()=>post('/api/config',{host:byId('host').value,port:Number(byId('port').value),username:byId('username').value,password:byId('password').value});
byId('start').onclick=()=>post('/api/start');
byId('stop').onclick=()=>post('/api/stop');
byId('pin').value=sessionStorage.getItem('minerPin')||'';
byId('pin').addEventListener('change',()=>sessionStorage.setItem('minerPin',pin()));
showStatus(true);setInterval(()=>showStatus(),5000);
</script></html>)HTML";

    void log_miner_internal_heap(const char *phase)
    {
        ESP_LOGI(TAG, "Miner internal RAM %s: free=%u, largest block=%u",
                 phase,
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
    }

    bool take_state_lock(TickType_t timeout = pdMS_TO_TICKS(250))
    {
        return state_mutex != nullptr && xSemaphoreTake(state_mutex, timeout) == pdTRUE;
    }

    void release_state_lock()
    {
        if (state_mutex != nullptr)
            xSemaphoreGive(state_mutex);
    }

    void close_active_socket_safely()
    {
        const int socket_fd = active_socket.exchange(-1);
        if (socket_fd >= 0)
        {
            shutdown(socket_fd, SHUT_RDWR);
            close(socket_fd);
        }
    }

    void notify_worker_tasks()
    {
        TaskHandle_t h_task = hash_task_handle;
        TaskHandle_t m_task = miner_task_handle;
        TaskHandle_t e_task = event_sync_task_handle;
        if (h_task != nullptr)
            xTaskNotifyGive(h_task);
        if (m_task != nullptr)
            xTaskNotifyGive(m_task);
        if (e_task != nullptr)
            xTaskNotifyGive(e_task);
    }

    bool copy_json_string(const cJSON *object, const char *name, char *output, size_t capacity)
    {
        const cJSON *value = cJSON_GetObjectItemCaseSensitive(object, name);
        if (!cJSON_IsString(value) || value->valuestring == nullptr ||
            std::strlen(value->valuestring) >= capacity)
        {
            return false;
        }
        std::snprintf(output, capacity, "%s", value->valuestring);
        return true;
    }

    bool is_token_char(char value)
    {
        return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
               (value >= '0' && value <= '9') || value == '.' || value == '_' ||
               value == '-' || value == ':';
    }

    bool valid_host(const char *host)
    {
        if (host == nullptr || *host == '\0')
            return false;
        size_t length = 0;
        for (const char *ch = host; *ch != '\0'; ++ch)
        {
            if (!(is_token_char(*ch) && *ch != '_' && *ch != ':'))
                return false;
            if (++length > 95)
                return false;
        }
        return host[0] != '.' && host[length - 1] != '.';
    }

    bool valid_token(const char *value, size_t max_length, bool required)
    {
        if (value == nullptr || std::strlen(value) > max_length)
            return false;
        if (required && value[0] == '\0')
            return false;
        for (const char *ch = value; *ch != '\0'; ++ch)
        {
            if (!is_token_char(*ch))
                return false;
        }
        return true;
    }

    bool valid_config(const PoolConfig &config)
    {
        return valid_host(config.host) && valid_token(config.username, sizeof(config.username) - 1, true) &&
               valid_token(config.password, sizeof(config.password) - 1, false) && config.port != 0;
    }

    void load_config()
    {
        PoolConfig loaded{};
        std::snprintf(loaded.password, sizeof(loaded.password), "x");
        nvs_handle_t handle;
        if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK)
        {
            size_t length = sizeof(loaded.host);
            nvs_get_str(handle, "pool_host", loaded.host, &length);
            length = sizeof(loaded.username);
            nvs_get_str(handle, "pool_user", loaded.username, &length);
            length = sizeof(loaded.password);
            nvs_get_str(handle, "pool_pass", loaded.password, &length);
            nvs_get_u16(handle, "pool_port", &loaded.port);
            nvs_close(handle);
        }
        if (take_state_lock())
        {
            pool_config = loaded;
            miner_state.config = loaded;
            miner_state.configured = valid_config(loaded);
            release_state_lock();
        }
    }

    esp_err_t persist_config(const PoolConfig &config)
    {
        nvs_handle_t handle;
        esp_err_t result = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
        if (result != ESP_OK)
            return result;
        result = nvs_set_str(handle, "pool_host", config.host);
        if (result == ESP_OK)
            result = nvs_set_str(handle, "pool_user", config.username);
        if (result == ESP_OK)
            result = nvs_set_str(handle, "pool_pass", config.password);
        if (result == ESP_OK)
            result = nvs_set_u16(handle, "pool_port", config.port);
        if (result == ESP_OK)
            result = nvs_commit(handle);
        nvs_close(handle);
        return result;
    }

    void event_key(size_t slot, char key[8])
    {
        std::snprintf(key, 8, "evt%02u", static_cast<unsigned>(slot));
    }

    bool encode_event(const MinerEvent &event, char *output, size_t capacity, size_t *length)
    {
        cJSON *object = cJSON_CreateObject();
        if (object == nullptr)
            return false;
        cJSON_AddStringToObject(object, "event_id", event.event_id);
        cJSON_AddStringToObject(object, "outcome", event.outcome);
        cJSON_AddStringToObject(object, "job_id", event.job_id);
        cJSON_AddStringToObject(object, "nonce", event.nonce);
        cJSON_AddStringToObject(object, "share_hash", event.share_hash);
        cJSON_AddNumberToObject(object, "share_difficulty", event.share_difficulty);
        cJSON_AddNumberToObject(object, "pool_difficulty", event.pool_difficulty);
        cJSON_AddBoolToObject(object, "block_candidate", event.block_candidate);
        char *encoded = cJSON_PrintUnformatted(object);
        cJSON_Delete(object);
        if (encoded == nullptr)
            return false;
        const size_t encoded_length = std::strlen(encoded);
        const bool fits = encoded_length < capacity;
        if (fits)
        {
            std::memcpy(output, encoded, encoded_length + 1);
            if (length != nullptr)
                *length = encoded_length;
        }
        cJSON_free(encoded);
        return fits;
    }

    bool decode_event(const char *encoded, MinerEvent &event)
    {
        cJSON *object = cJSON_Parse(encoded);
        if (object == nullptr)
            return false;
        const cJSON *event_id = cJSON_GetObjectItemCaseSensitive(object, "event_id");
        const cJSON *outcome = cJSON_GetObjectItemCaseSensitive(object, "outcome");
        const cJSON *job_id = cJSON_GetObjectItemCaseSensitive(object, "job_id");
        const cJSON *nonce = cJSON_GetObjectItemCaseSensitive(object, "nonce");
        const cJSON *share_hash = cJSON_GetObjectItemCaseSensitive(object, "share_hash");
        const cJSON *share_difficulty = cJSON_GetObjectItemCaseSensitive(object, "share_difficulty");
        const cJSON *pool_difficulty = cJSON_GetObjectItemCaseSensitive(object, "pool_difficulty");
        const cJSON *block_candidate = cJSON_GetObjectItemCaseSensitive(object, "block_candidate");
        const bool valid =
            cJSON_IsString(event_id) && event_id->valuestring != nullptr &&
            std::strlen(event_id->valuestring) == 32 &&
            cJSON_IsString(outcome) && outcome->valuestring != nullptr &&
            cJSON_IsString(job_id) && job_id->valuestring != nullptr &&
            std::strlen(job_id->valuestring) < sizeof(event.job_id) &&
            cJSON_IsString(nonce) && nonce->valuestring != nullptr &&
            std::strlen(nonce->valuestring) == 8 &&
            cJSON_IsString(share_hash) && share_hash->valuestring != nullptr &&
            std::strlen(share_hash->valuestring) == 64 &&
            cJSON_IsNumber(share_difficulty) && std::isfinite(share_difficulty->valuedouble) &&
            cJSON_IsNumber(pool_difficulty) && std::isfinite(pool_difficulty->valuedouble) &&
            cJSON_IsBool(block_candidate);
        if (valid)
        {
            std::snprintf(event.event_id, sizeof(event.event_id), "%s", event_id->valuestring);
            std::snprintf(event.outcome, sizeof(event.outcome), "%s", outcome->valuestring);
            std::snprintf(event.job_id, sizeof(event.job_id), "%s", job_id->valuestring);
            std::snprintf(event.nonce, sizeof(event.nonce), "%s", nonce->valuestring);
            std::snprintf(event.share_hash, sizeof(event.share_hash), "%s", share_hash->valuestring);
            for (const char *ch = event.share_hash; *ch != '\0'; ++ch)
            {
                if (!((*ch >= '0' && *ch <= '9') || (*ch >= 'a' && *ch <= 'f')))
                {
                    cJSON_Delete(object);
                    return false;
                }
            }
            event.share_difficulty = share_difficulty->valuedouble;
            event.pool_difficulty = pool_difficulty->valuedouble;
            event.block_candidate = cJSON_IsTrue(block_candidate);
            event.valid = std::strcmp(event.outcome, "pending") == 0 ||
                          std::strcmp(event.outcome, "accepted") == 0 ||
                          std::strcmp(event.outcome, "rejected") == 0 ||
                          std::strcmp(event.outcome, "unknown") == 0;
        }
        cJSON_Delete(object);
        return valid && event.valid;
    }

    void update_pending_event_count()
    {
        uint32_t count = 0;
        if (event_queue_mutex != nullptr &&
            xSemaphoreTake(event_queue_mutex, pdMS_TO_TICKS(100)) == pdTRUE)
        {
            for (const MinerEvent &event : pending_events)
            {
                if (event.valid)
                    ++count;
            }
            xSemaphoreGive(event_queue_mutex);
        }
        if (take_state_lock())
        {
            miner_state.pending_events = count;
            release_state_lock();
        }
    }

    void load_pending_events()
    {
        if (event_queue_mutex == nullptr ||
            xSemaphoreTake(event_queue_mutex, pdMS_TO_TICKS(250)) != pdTRUE)
        {
            ESP_LOGE(TAG, "Cannot lock the offline share-event queue");
            return;
        }
        pending_events.fill({});
        nvs_handle_t handle;
        const esp_err_t opened = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
        if (opened == ESP_OK)
        {
            for (size_t slot = 0; slot < pending_events.size(); ++slot)
            {
                char key[8]{};
                event_key(slot, key);
                size_t length = 0;
                esp_err_t result = nvs_get_str(handle, key, nullptr, &length);
                if (result == ESP_ERR_NVS_NOT_FOUND)
                    continue;
                if (result != ESP_OK || length == 0 || length > 768)
                {
                    ESP_LOGE(TAG, "Cannot read persisted share event in slot %u: %s",
                             static_cast<unsigned>(slot), esp_err_to_name(result));
                    continue;
                }
                std::array<char, 768> encoded{};
                result = nvs_get_str(handle, key, encoded.data(), &length);
                if (result != ESP_OK || !decode_event(encoded.data(), pending_events[slot]))
                {
                    ESP_LOGE(TAG, "Persisted share event in slot %u is invalid",
                             static_cast<unsigned>(slot));
                }
            }
            nvs_close(handle);
        }
        else if (opened != ESP_ERR_NVS_NOT_FOUND)
        {
            ESP_LOGE(TAG, "Cannot open persisted share-event queue: %s", esp_err_to_name(opened));
        }
        xSemaphoreGive(event_queue_mutex);
        update_pending_event_count();
    }

    bool save_pending_event(const MinerEvent &event)
    {
        if (event_queue_mutex == nullptr ||
            xSemaphoreTake(event_queue_mutex, pdMS_TO_TICKS(250)) != pdTRUE)
            return false;
        size_t slot = pending_events.size();
        for (size_t i = 0; i < pending_events.size(); ++i)
        {
            if (!pending_events[i].valid)
            {
                slot = i;
                break;
            }
        }
        if (slot == pending_events.size())
        {
            xSemaphoreGive(event_queue_mutex);
            return false;
        }
        char key[8]{};
        event_key(slot, key);
        std::array<char, 768> encoded{};
        size_t length = 0;
        bool saved = encode_event(event, encoded.data(), encoded.size(), &length);
        nvs_handle_t handle;
        esp_err_t result = saved ? nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) : ESP_FAIL;
        if (result == ESP_OK)
        {
            result = nvs_set_str(handle, key, encoded.data());
            if (result == ESP_OK)
                result = nvs_commit(handle);
            nvs_close(handle);
        }
        if (result == ESP_OK)
            pending_events[slot] = event;
        xSemaphoreGive(event_queue_mutex);
        if (result != ESP_OK)
        {
            ESP_LOGE(TAG, "Could not persist share event: %s", esp_err_to_name(result));
            return false;
        }
        update_pending_event_count();
        return true;
    }

    bool set_pending_event_outcome(const char *event_id, const char *outcome)
    {
        if (event_queue_mutex == nullptr ||
            xSemaphoreTake(event_queue_mutex, pdMS_TO_TICKS(250)) != pdTRUE)
            return false;
        size_t slot = pending_events.size();
        for (size_t i = 0; i < pending_events.size(); ++i)
        {
            if (pending_events[i].valid && std::strcmp(pending_events[i].event_id, event_id) == 0)
            {
                slot = i;
                break;
            }
        }
        if (slot == pending_events.size())
        {
            xSemaphoreGive(event_queue_mutex);
            return false;
        }
        MinerEvent updated = pending_events[slot];
        std::snprintf(updated.outcome, sizeof(updated.outcome), "%s", outcome);
        char key[8]{};
        event_key(slot, key);
        std::array<char, 768> encoded{};
        size_t length = 0;
        bool saved = encode_event(updated, encoded.data(), encoded.size(), &length);
        nvs_handle_t handle;
        esp_err_t result = saved ? nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) : ESP_FAIL;
        if (result == ESP_OK)
        {
            result = nvs_set_str(handle, key, encoded.data());
            if (result == ESP_OK)
                result = nvs_commit(handle);
            nvs_close(handle);
        }
        if (result == ESP_OK)
            pending_events[slot] = updated;
        xSemaphoreGive(event_queue_mutex);
        if (result != ESP_OK)
        {
            ESP_LOGE(TAG, "Could not update persisted share result: %s", esp_err_to_name(result));
            return false;
        }
        return true;
    }

    void remove_pending_event(const char *event_id)
    {
        if (event_queue_mutex == nullptr ||
            xSemaphoreTake(event_queue_mutex, pdMS_TO_TICKS(250)) != pdTRUE)
            return;
        for (size_t slot = 0; slot < pending_events.size(); ++slot)
        {
            if (!pending_events[slot].valid ||
                std::strcmp(pending_events[slot].event_id, event_id) != 0)
                continue;
            char key[8]{};
            event_key(slot, key);
            nvs_handle_t handle;
            esp_err_t result = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
            if (result == ESP_OK)
            {
                result = nvs_erase_key(handle, key);
                if (result == ESP_OK)
                    result = nvs_commit(handle);
                nvs_close(handle);
            }
            if (result == ESP_OK)
            {
                pending_events[slot] = {};
            }
            else
            {
                ESP_LOGE(TAG, "Could not remove synced share event: %s", esp_err_to_name(result));
            }
            break;
        }
        xSemaphoreGive(event_queue_mutex);
        update_pending_event_count();
    }

    void finish_stopped_mining();

    void event_sync_task(void *)
    {
        for (;;)
        {
            finish_stopped_mining();
            for (size_t slot = 0; slot < MAX_PENDING_EVENTS; ++slot)
            {
                if (mining_enabled.load())
                    break;
                MinerEvent event{};
                if (event_queue_mutex != nullptr &&
                    xSemaphoreTake(event_queue_mutex, pdMS_TO_TICKS(250)) == pdTRUE)
                {
                    event = pending_events[slot];
                    xSemaphoreGive(event_queue_mutex);
                }
                if (!event.valid || std::strcmp(event.outcome, "pending") == 0)
                    continue;
                std::array<char, 768> encoded{};
                size_t length = 0;
                if (!encode_event(event, encoded.data(), encoded.size(), &length))
                {
                    ESP_LOGE(TAG, "Cannot encode queued share event %s", event.event_id);
                    continue;
                }
                const esp_err_t result = DeviceNetwork::post_miner_event(encoded.data(), length);
                if (result == ESP_OK)
                {
                    remove_pending_event(event.event_id);
                }
                else if (result != ESP_ERR_INVALID_STATE)
                {
                    ESP_LOGW(TAG, "Share event sync deferred: %s", esp_err_to_name(result));
                }
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
        }
    }

    MinerSnapshot snapshot()
    {
        MinerSnapshot result{};
        if (take_state_lock())
        {
            result = miner_state;
            release_state_lock();
        }
        result.running = mining_enabled.load();
        return result;
    }

    void update_display()
    {
        const MinerSnapshot state = snapshot();
        char detail[48]{};
        char items[10][128]{};
        const char *item_ptrs[10] = {
            items[0], items[1], items[2], items[3],
            items[4], items[5], items[6], items[7],
            items[8], items[9]};
        char device_ip[16]{};
        const bool has_ip = DeviceNetwork::get_station_ip(device_ip, sizeof(device_ip));
        std::snprintf(detail, sizeof(detail), "PIN: %s", state.pin[0] ? state.pin : "------");
        std::snprintf(items[0], sizeof(items[0]), "Status: %s", state.status);
        if (state.config.host[0])
        {
            std::snprintf(items[1], sizeof(items[1]), "Pool: %s:%u", state.config.host,
                          static_cast<unsigned>(state.config.port));
        }
        else
        {
            std::snprintf(items[1], sizeof(items[1]), "Pool: not configured");
        }
        std::snprintf(items[2], sizeof(items[2]), "Rate: %.3g kH/s",
                      state.hashes_per_second / 1000.0);
        std::snprintf(items[3], sizeof(items[3]), "Total hashes: %llu",
                      static_cast<unsigned long long>(state.hashes));
        std::snprintf(items[4], sizeof(items[4]), "Best share: %.4g",
                      state.best_share_difficulty);
        std::snprintf(items[5], sizeof(items[5]), "Shares A/R/S: %llu/%llu/%llu",
                      static_cast<unsigned long long>(state.accepted),
                      static_cast<unsigned long long>(state.rejected),
                      static_cast<unsigned long long>(state.submitted));
        std::snprintf(items[6], sizeof(items[6]), "Net target hits: %llu",
                      static_cast<unsigned long long>(state.block_candidates));
        std::snprintf(items[7], sizeof(items[7]), "Queued events: %u",
                      static_cast<unsigned>(state.pending_events));
        std::snprintf(items[8], sizeof(items[8]), "Device IP: %s",
                      has_ip ? device_ip : "unavailable");
        if (has_ip)
        {
            std::snprintf(items[9], sizeof(items[9]), "URL: http://%s:%u/miner",
                          device_ip, static_cast<unsigned>(HTTP_PORT));
        }
        else
        {
            std::snprintf(items[9], sizeof(items[9]), "URL: unavailable until Wi-Fi connects");
        }
        const esp_err_t result = DeviceDisplay::set_dashboard(
            "miner", "BITCOIN MINER", detail, item_ptrs, 10, 0, 0, 0, 0, 0, nullptr, 0);
        if (result != ESP_OK && result != ESP_ERR_INVALID_STATE)
        {
            ESP_LOGW(TAG, "Cannot update miner display: %s", esp_err_to_name(result));
        }
    }

    void set_status(const char *text)
    {
        if (take_state_lock())
        {
            std::snprintf(miner_state.status, sizeof(miner_state.status), "%s", text);
            release_state_lock();
        }
        update_display();
    }

    void send_json_error(httpd_req_t *request, const char *status, const char *message)
    {
        httpd_resp_set_status(request, status);
        httpd_resp_set_type(request, "application/json");
        httpd_resp_sendstr(request, message);
    }

    bool authorize_request(httpd_req_t *request)
    {
        char supplied[16]{};
        if (httpd_req_get_hdr_value_str(request, "X-Miner-Pin", supplied, sizeof(supplied)) != ESP_OK)
        {
            send_json_error(request, "401 Unauthorized", "{\"error\":\"Enter the PIN shown on the device display.\"}");
            return false;
        }
        const int64_t now = esp_timer_get_time();
        bool accepted = false;
        bool locked = false;
        if (take_state_lock())
        {
            locked = now < pin_blocked_until_us;
            if (!locked && std::strcmp(supplied, miner_state.pin) == 0 && miner_state.pin[0] != '\0')
            {
                failed_pin_attempts = 0;
                accepted = true;
            }
            else if (!locked)
            {
                if (++failed_pin_attempts >= 5)
                {
                    failed_pin_attempts = 0;
                    pin_blocked_until_us = now + 30LL * 1000 * 1000;
                    locked = true;
                }
            }
            release_state_lock();
        }
        if (!accepted)
        {
            send_json_error(request, "401 Unauthorized",
                            locked ? "{\"error\":\"PIN attempts temporarily locked. Try again in 30 seconds.\"}"
                                   : "{\"error\":\"Incorrect miner PIN.\"}");
        }
        return accepted;
    }

    esp_err_t page_handler(httpd_req_t *request)
    {
        httpd_resp_set_type(request, "text/html; charset=utf-8");
        httpd_resp_set_hdr(request, "Cache-Control", "no-store");
        return httpd_resp_send(request, DASHBOARD_PAGE, HTTPD_RESP_USE_STRLEN);
    }

    esp_err_t status_handler(httpd_req_t *request)
    {
        if (!authorize_request(request))
            return ESP_OK;
        const MinerSnapshot state = snapshot();
        cJSON *body = cJSON_CreateObject();
        if (body == nullptr)
        {
            httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot create miner status");
            return ESP_OK;
        }
        cJSON_AddBoolToObject(body, "running", state.running);
        cJSON_AddBoolToObject(body, "configured", state.configured);
        cJSON_AddStringToObject(body, "state", state.status);
        cJSON_AddStringToObject(body, "host", state.config.host);
        cJSON_AddNumberToObject(body, "port", state.config.port);
        cJSON_AddStringToObject(body, "username", state.config.username);
        cJSON_AddNumberToObject(body, "hashes", static_cast<double>(state.hashes));
        cJSON_AddNumberToObject(body, "hashrate_hs", state.hashes_per_second);
        cJSON_AddNumberToObject(body, "hashrate_khs", state.hashes_per_second / 1000.0);
        cJSON_AddNumberToObject(body, "submitted", static_cast<double>(state.submitted));
        cJSON_AddNumberToObject(body, "accepted", static_cast<double>(state.accepted));
        cJSON_AddNumberToObject(body, "rejected", static_cast<double>(state.rejected));
        cJSON_AddNumberToObject(body, "best_share_difficulty", state.best_share_difficulty);
        cJSON_AddNumberToObject(body, "block_candidates", static_cast<double>(state.block_candidates));
        cJSON_AddNumberToObject(body, "pending_events", state.pending_events);
        char *encoded = cJSON_PrintUnformatted(body);
        cJSON_Delete(body);
        if (encoded == nullptr)
        {
            httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot encode miner status");
            return ESP_OK;
        }
        httpd_resp_set_type(request, "application/json");
        httpd_resp_set_hdr(request, "Cache-Control", "no-store");
        const esp_err_t result = httpd_resp_sendstr(request, encoded);
        cJSON_free(encoded);
        return result;
    }

    bool receive_json_body(httpd_req_t *request, char *body, size_t capacity)
    {
        if (request->content_len <= 0 || static_cast<size_t>(request->content_len) >= capacity)
            return false;
        size_t received = 0;
        while (received < static_cast<size_t>(request->content_len))
        {
            const int count = httpd_req_recv(request, body + received,
                                             std::min(capacity - received - 1, static_cast<size_t>(request->content_len) - received));
            if (count <= 0)
                return false;
            received += static_cast<size_t>(count);
        }
        body[received] = '\0';
        return true;
    }

    bool save_pool_config(const PoolConfig &config)
    {
        if (persist_config(config) != ESP_OK || !take_state_lock())
            return false;
        pool_config = config;
        miner_state.config = config;
        miner_state.configured = true;
        std::snprintf(miner_state.status, sizeof(miner_state.status), "Settings saved; stopped");
        release_state_lock();
        return true;
    }

    esp_err_t config_handler(httpd_req_t *request)
    {
        if (!authorize_request(request))
            return ESP_OK;
        std::array<char, MAX_REQUEST_BYTES> body{};
        if (!receive_json_body(request, body.data(), body.size()))
        {
            send_json_error(request, "400 Bad Request", "{\"error\":\"Invalid or oversized JSON body.\"}");
            return ESP_OK;
        }
        cJSON *parsed = cJSON_Parse(body.data());
        if (parsed == nullptr)
        {
            send_json_error(request, "400 Bad Request", "{\"error\":\"Malformed JSON.\"}");
            return ESP_OK;
        }
        PoolConfig submitted{};
        const cJSON *port = cJSON_GetObjectItemCaseSensitive(parsed, "port");
        const bool fields_valid =
            copy_json_string(parsed, "host", submitted.host, sizeof(submitted.host)) &&
            copy_json_string(parsed, "username", submitted.username, sizeof(submitted.username)) &&
            copy_json_string(parsed, "password", submitted.password, sizeof(submitted.password)) &&
            cJSON_IsNumber(port) && port->valuedouble >= 1 && port->valuedouble <= 65535 &&
            std::floor(port->valuedouble) == port->valuedouble;
        if (fields_valid)
            submitted.port = static_cast<uint16_t>(port->valueint);
        cJSON_Delete(parsed);
        if (fields_valid && submitted.password[0] == '\0')
        {
            if (take_state_lock())
            {
                std::snprintf(submitted.password, sizeof(submitted.password), "%s",
                              pool_config.password[0] ? pool_config.password : "x");
                release_state_lock();
            }
        }
        if (!fields_valid || !valid_config(submitted))
        {
            send_json_error(request, "400 Bad Request",
                            "{\"error\":\"Use a valid pool host, port, username, and simple password.\"}");
            return ESP_OK;
        }
        if (mining_enabled.load())
        {
            send_json_error(request, "409 Conflict", "{\"error\":\"Stop mining before changing pool settings.\"}");
            return ESP_OK;
        }
        if (!save_pool_config(submitted))
        {
            ESP_LOGE(TAG, "Could not persist pool settings");
            httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Could not save pool settings");
            return ESP_OK;
        }
        httpd_resp_set_type(request, "application/json");
        return httpd_resp_sendstr(request, "{\"ok\":true,\"message\":\"Pool settings saved.\"}");
    }

    esp_err_t send_action_json(httpd_req_t *request, bool ok, const char *message)
    {
        cJSON *body = cJSON_CreateObject();
        if (body == nullptr)
        {
            httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot create response");
            return ESP_OK;
        }
        cJSON_AddBoolToObject(body, "ok", ok);
        cJSON_AddStringToObject(body, "message", message ? message : "");
        char *encoded = cJSON_PrintUnformatted(body);
        cJSON_Delete(body);
        if (encoded == nullptr)
        {
            httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot encode response");
            return ESP_OK;
        }
        httpd_resp_set_type(request, "application/json");
        httpd_resp_set_hdr(request, "Cache-Control", "no-store");
        const esp_err_t result = httpd_resp_sendstr(request, encoded);
        cJSON_free(encoded);
        return result;
    }

    esp_err_t start_handler(httpd_req_t *request)
    {
        if (!authorize_request(request))
            return ESP_OK;
        char response[160]{};
        const bool handled = DeviceMiner::handle_voice_command("start bitcoin miner", response, sizeof(response));
        return send_action_json(request, handled && mining_enabled.load(), response);
    }

    esp_err_t stop_handler(httpd_req_t *request)
    {
        if (!authorize_request(request))
            return ESP_OK;
        char response[160]{};
        DeviceMiner::handle_voice_command("stop bitcoin miner", response, sizeof(response));
        return send_action_json(request, true, response);
    }

    esp_err_t register_dashboard_routes(httpd_handle_t server)
    {
        httpd_uri_t page = {.uri = "/miner", .method = HTTP_GET, .handler = page_handler, .user_ctx = nullptr};
        httpd_uri_t status = {.uri = "/api/status", .method = HTTP_GET, .handler = status_handler, .user_ctx = nullptr};
        httpd_uri_t config = {.uri = "/api/config", .method = HTTP_POST, .handler = config_handler, .user_ctx = nullptr};
        httpd_uri_t start = {.uri = "/api/start", .method = HTTP_POST, .handler = start_handler, .user_ctx = nullptr};
        httpd_uri_t stop = {.uri = "/api/stop", .method = HTTP_POST, .handler = stop_handler, .user_ctx = nullptr};
        if (httpd_register_uri_handler(server, &page) != ESP_OK ||
            httpd_register_uri_handler(server, &status) != ESP_OK ||
            httpd_register_uri_handler(server, &config) != ESP_OK ||
            httpd_register_uri_handler(server, &start) != ESP_OK ||
            httpd_register_uri_handler(server, &stop) != ESP_OK)
        {
            return ESP_FAIL;
        }
        return ESP_OK;
    }

    void hash_worker_task(void *);

    void dashboard_server_task(void *)
    {
        if (state_mutex == nullptr)
            state_mutex = xSemaphoreCreateMutex();
        if (lifecycle_mutex == nullptr)
            lifecycle_mutex = xSemaphoreCreateMutex();
        if (event_queue_mutex == nullptr)
            event_queue_mutex = xSemaphoreCreateMutex();
        if (hash_work_mutex == nullptr)
            hash_work_mutex = xSemaphoreCreateMutex();
        if (hash_candidates == nullptr)
            hash_candidates = xQueueCreate(16, sizeof(HashCandidate));
        if (state_mutex == nullptr || lifecycle_mutex == nullptr ||
            event_queue_mutex == nullptr || hash_work_mutex == nullptr ||
            hash_candidates == nullptr)
        {
            ESP_LOGE(TAG, "Cannot create miner synchronization primitives");
            server_task_pending.store(false);
            vTaskDelete(nullptr);
            return;
        }

        char pin[7]{};
        std::snprintf(pin, sizeof(pin), "%06u", static_cast<unsigned>(esp_random() % 1'000'000));
        if (take_state_lock())
        {
            std::snprintf(miner_state.pin, sizeof(miner_state.pin), "%s", pin);
            release_state_lock();
        }
        load_config();

        httpd_config_t config = HTTPD_DEFAULT_CONFIG();
        config.server_port = HTTP_PORT;
        config.ctrl_port = 32769;
        config.max_uri_handlers = 8;
        config.stack_size = 4096;
        config.core_id = 0;
        httpd_handle_t server = nullptr;
        esp_err_t result = httpd_start(&server, &config);
        if (result == ESP_OK)
            result = register_dashboard_routes(server);
        if (result != ESP_OK)
        {
            if (server != nullptr)
                httpd_stop(server);
            ESP_LOGE(TAG, "Cannot start miner dashboard on port %u: %s; free internal heap=%u, largest block=%u",
                     static_cast<unsigned>(HTTP_PORT), esp_err_to_name(result),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
            server_task_pending.store(false);
            vTaskDelete(nullptr);
            return;
        }
        const psa_status_t crypto_result = psa_crypto_init();
        crypto_initialized.store(crypto_result == PSA_SUCCESS);
        if (!crypto_initialized.load())
        {
            ESP_LOGE(TAG, "PSA crypto initialization failed: %d", static_cast<int>(crypto_result));
        }
        load_pending_events();
        const BaseType_t event_task_result = xTaskCreatePinnedToCore(
            event_sync_task, "miner_event_sync", 4096, nullptr, 2,
            &event_sync_task_handle, 0);
        if (event_task_result != pdPASS)
        {
            event_sync_task_handle = nullptr;
            ESP_LOGE(TAG, "Cannot start miner event-sync worker; free internal heap=%u, largest block=%u",
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
            httpd_stop(server);
            server_task_pending.store(false);
            vTaskDelete(nullptr);
            return;
        }
        ESP_LOGI(TAG, "Miner dashboard: http://<device-ip>:%u/miner; PIN=%s",
                 static_cast<unsigned>(HTTP_PORT), pin);
        set_status(snapshot().configured ? "Ready; mining is off" : "Configure pool; mining is off");
        dashboard_started.store(true);
        server_task_pending.store(false);
        vTaskDelete(nullptr);
    }

    int hex_nibble(char value)
    {
        if (value >= '0' && value <= '9')
            return value - '0';
        if (value >= 'a' && value <= 'f')
            return value - 'a' + 10;
        if (value >= 'A' && value <= 'F')
            return value - 'A' + 10;
        return -1;
    }

    bool decode_hex(const char *text, uint8_t *output, size_t capacity, size_t *output_size)
    {
        if (text == nullptr || output == nullptr || output_size == nullptr)
            return false;
        const size_t length = std::strlen(text);
        if ((length % 2) != 0 || length / 2 > capacity)
            return false;
        for (size_t i = 0; i < length / 2; ++i)
        {
            const int high = hex_nibble(text[i * 2]);
            const int low = hex_nibble(text[i * 2 + 1]);
            if (high < 0 || low < 0)
                return false;
            output[i] = static_cast<uint8_t>((high << 4) | low);
        }
        *output_size = length / 2;
        return true;
    }

    void encode_hex(const uint8_t *bytes, size_t length, char *output, size_t output_capacity)
    {
        static constexpr char HEX[] = "0123456789abcdef";
        if (output_capacity < length * 2 + 1)
        {
            if (output_capacity != 0)
                output[0] = '\0';
            return;
        }
        for (size_t i = 0; i < length; ++i)
        {
            output[i * 2] = HEX[bytes[i] >> 4];
            output[i * 2 + 1] = HEX[bytes[i] & 0x0f];
        }
        output[length * 2] = '\0';
    }

    bool sha256d(const uint8_t *data, size_t length, uint8_t output[32])
    {
        std::array<uint8_t, 32> first{};
        size_t written = 0;
        if (psa_hash_compute(PSA_ALG_SHA_256, data, length, first.data(), first.size(), &written) != PSA_SUCCESS ||
            written != first.size())
            return false;
        written = 0;
        return psa_hash_compute(PSA_ALG_SHA_256, first.data(), first.size(),
                                output, 32, &written) == PSA_SUCCESS &&
               written == 32;
    }

    bool target_from_difficulty(double difficulty, std::array<uint8_t, 32> &target)
    {
        if (!std::isfinite(difficulty) || difficulty <= 0 || difficulty > 1.0e9)
            return false;
        std::array<uint8_t, 32> numerator{};
        numerator[4] = 0xff;
        numerator[5] = 0xff;

        uint64_t divisor = 0;
        if (difficulty < 1.0e-6)
        {
            constexpr uint64_t scale = 1'000'000'000'000ULL;
            divisor = static_cast<uint64_t>(std::llround(difficulty * static_cast<double>(scale)));
            if (divisor == 0)
            {
                target.fill(0xff);
                return true;
            }
            std::array<uint8_t, 36> scaled{};
            uint64_t carry = 0;
            for (size_t i = numerator.size(); i-- > 0;)
            {
                const uint64_t value = static_cast<uint64_t>(numerator[i]) * scale + carry;
                scaled[i + 4] = static_cast<uint8_t>(value & 0xff);
                carry = value >> 8;
            }
            for (size_t i = 4; i-- > 0;)
            {
                scaled[i] = static_cast<uint8_t>(carry & 0xff);
                carry >>= 8;
            }
            uint64_t remainder = 0;
            std::array<uint8_t, 36> quotient{};
            for (size_t i = 0; i < scaled.size(); ++i)
            {
                const uint64_t value = remainder * 256 + scaled[i];
                quotient[i] = static_cast<uint8_t>(value / divisor);
                remainder = value % divisor;
            }
            if (quotient[0] != 0 || quotient[1] != 0 || quotient[2] != 0 || quotient[3] != 0)
            {
                target.fill(0xff);
            }
            else
            {
                std::copy(quotient.begin() + 4, quotient.end(), target.begin());
            }
            return true;
        }

        divisor = static_cast<uint64_t>(std::llround(difficulty * static_cast<double>(TARGET_SCALE)));
        if (divisor == 0)
            return false;
        uint64_t carry = 0;
        for (size_t i = numerator.size(); i-- > 0;)
        {
            const uint64_t value = static_cast<uint64_t>(numerator[i]) * TARGET_SCALE + carry;
            numerator[i] = static_cast<uint8_t>(value & 0xff);
            carry = value >> 8;
        }
        if (carry != 0)
        {
            target.fill(0xff);
            return true;
        }
        uint64_t remainder = 0;
        for (size_t i = 0; i < numerator.size(); ++i)
        {
            const uint64_t value = remainder * 256 + numerator[i];
            target[i] = static_cast<uint8_t>(value / divisor);
            remainder = value % divisor;
        }
        return true;
    }

    bool hash_meets_target(const uint8_t hash[32], const std::array<uint8_t, 32> &target)
    {
        for (size_t i = 0; i < target.size(); ++i)
        {
            const uint8_t value = hash[31 - i];
            if (value < target[i])
                return true;
            if (value > target[i])
                return false;
        }
        return true;
    }

    double difficulty_from_hash(const uint8_t hash[32])
    {
        std::array<uint8_t, 32> difficulty_one_target{};
        difficulty_one_target[4] = 0xff;
        difficulty_one_target[5] = 0xff;
        long double target_value = 0;
        long double hash_value = 0;
        for (size_t i = 0; i < difficulty_one_target.size(); ++i)
        {
            target_value = target_value * 256 + difficulty_one_target[i];
            hash_value = hash_value * 256 + hash[31 - i];
        }
        if (hash_value <= 0)
            return 1.0e30;
        return static_cast<double>(target_value / hash_value);
    }

    bool target_from_compact_bits(const char *compact_text, std::array<uint8_t, 32> &target)
    {
        if (compact_text == nullptr || std::strlen(compact_text) != 8)
            return false;
        uint32_t compact = 0;
        for (size_t i = 0; i < 8; ++i)
        {
            const int nibble = hex_nibble(compact_text[i]);
            if (nibble < 0)
                return false;
            compact = (compact << 4) | static_cast<uint32_t>(nibble);
        }
        const uint32_t exponent = compact >> 24;
        uint32_t mantissa = compact & 0x007fffff;
        if ((compact & 0x00800000) != 0 || mantissa == 0 || exponent == 0 || exponent > 32)
        {
            return false;
        }
        target.fill(0);
        if (exponent <= 3)
        {
            mantissa >>= 8 * (3 - exponent);
            for (size_t i = 0; i < exponent; ++i)
            {
                target[31 - i] = static_cast<uint8_t>(mantissa >> (i * 8));
            }
            return true;
        }
        const size_t start = 32 - exponent;
        target[start] = static_cast<uint8_t>(mantissa >> 16);
        if (start + 1 < target.size())
            target[start + 1] = static_cast<uint8_t>(mantissa >> 8);
        if (start + 2 < target.size())
            target[start + 2] = static_cast<uint8_t>(mantissa);
        return true;
    }

    bool copy_string_field(const cJSON *array, int index, char *output, size_t capacity)
    {
        const cJSON *value = cJSON_GetArrayItem(array, index);
        if (!cJSON_IsString(value) || value->valuestring == nullptr ||
            std::strlen(value->valuestring) >= capacity)
            return false;
        std::snprintf(output, capacity, "%s", value->valuestring);
        return true;
    }

    bool parse_job(const cJSON *params, Work &work)
    {
        if (!copy_string_field(params, 0, work.job_id, sizeof(work.job_id)) ||
            !copy_string_field(params, 1, work.previous_hash, sizeof(work.previous_hash)) ||
            !copy_string_field(params, 2, work.coinbase_first, sizeof(work.coinbase_first)) ||
            !copy_string_field(params, 3, work.coinbase_last, sizeof(work.coinbase_last)) ||
            !copy_string_field(params, 5, work.version, sizeof(work.version)) ||
            !copy_string_field(params, 6, work.nbits, sizeof(work.nbits)) ||
            !copy_string_field(params, 7, work.ntime, sizeof(work.ntime)))
            return false;
        for (const char *ch = work.job_id; *ch != '\0'; ++ch)
        {
            if (!is_token_char(*ch))
                return false;
        }
        if (std::strlen(work.previous_hash) != 64 || std::strlen(work.version) != 8 ||
            std::strlen(work.nbits) != 8 || std::strlen(work.ntime) != 8)
            return false;
        const cJSON *branches = cJSON_GetArrayItem(params, 4);
        if (!cJSON_IsArray(branches) || cJSON_GetArraySize(branches) > static_cast<int>(MAX_MERKLE_BRANCHES))
            return false;
        work.branch_count = static_cast<size_t>(cJSON_GetArraySize(branches));
        for (size_t i = 0; i < work.branch_count; ++i)
        {
            if (!copy_string_field(branches, static_cast<int>(i), work.branches[i], sizeof(work.branches[i])) ||
                std::strlen(work.branches[i]) != 64)
                return false;
        }
        const cJSON *clean = cJSON_GetArrayItem(params, 8);
        work.clean_jobs = cJSON_IsTrue(clean);
        work.valid = true;
        return true;
    }

    void update_share_result(StratumSession &session, uint32_t request_id, bool accepted)
    {
        for (PendingShare &share : session.pending_shares)
        {
            if (!share.in_use || share.request_id != request_id)
                continue;
            if (!set_pending_event_outcome(share.event_id, accepted ? "accepted" : "rejected"))
            {
                ESP_LOGE(TAG, "Could not persist pool result for share event %s", share.event_id);
            }
            share.in_use = false;
            if (take_state_lock())
            {
                if (accepted)
                    ++miner_state.accepted;
                else
                    ++miner_state.rejected;
                release_state_lock();
            }
            return;
        }
    }

    void process_stratum_message(const char *line, StratumSession &session)
    {
        cJSON *message = cJSON_Parse(line);
        if (message == nullptr)
        {
            ESP_LOGW(TAG, "Ignoring malformed Stratum JSON message");
            return;
        }
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(message, "id");
        const cJSON *result = cJSON_GetObjectItemCaseSensitive(message, "result");
        const cJSON *method = cJSON_GetObjectItemCaseSensitive(message, "method");
        const cJSON *params = cJSON_GetObjectItemCaseSensitive(message, "params");
        if (cJSON_IsNumber(id))
        {
            const int request_id = id->valueint;
            if (request_id == 1 && cJSON_IsArray(result))
            {
                size_t decoded = 0;
                std::array<uint8_t, 16> decoded_extra{};
                const cJSON *extra1 = cJSON_GetArrayItem(result, 1);
                const cJSON *extra2_size = cJSON_GetArrayItem(result, 2);
                if (extra1 != nullptr && extra2_size != nullptr && cJSON_IsString(extra1) &&
                    cJSON_IsNumber(extra2_size) &&
                    decode_hex(extra1->valuestring, decoded_extra.data(), decoded_extra.size(), &decoded) &&
                    decoded <= session.extra_nonce1.size() &&
                    extra2_size->valueint >= 1 && extra2_size->valueint <= 8)
                {
                    session.extra_nonce1 = decoded_extra;
                    session.extra_nonce1_size = decoded;
                    session.extra_nonce2_size = static_cast<size_t>(extra2_size->valueint);
                    session.subscribed = true;
                    session.job_changed = true;
                }
            }
            else if (request_id == 2)
            {
                session.authorized = cJSON_IsTrue(result);
                session.authorization_failed = !session.authorized;
                if (session.authorized)
                    session.job_changed = true;
            }
            else if (request_id >= 3)
            {
                update_share_result(session, static_cast<uint32_t>(request_id), cJSON_IsTrue(result));
            }
        }
        else if (cJSON_IsString(method) && method->valuestring != nullptr)
        {
            if (std::strcmp(method->valuestring, "mining.set_difficulty") == 0)
            {
                const cJSON *difficulty = cJSON_GetArrayItem(params, 0);
                if (cJSON_IsNumber(difficulty) &&
                    target_from_difficulty(difficulty->valuedouble, session.share_target))
                {
                    session.difficulty = difficulty->valuedouble;
                    session.difficulty_valid = true;
                    session.job_changed = true;
                }
            }
            else if (std::strcmp(method->valuestring, "mining.notify") == 0)
            {
                session.staged_work = {};
                if (parse_job(params, session.staged_work))
                {
                    session.work = session.staged_work;
                    session.job_changed = true;
                    if (session.staged_work.clean_jobs)
                        session.extra_nonce2.fill(0);
                }
                else
                {
                    ESP_LOGW(TAG, "Ignoring invalid Stratum job");
                }
            }
            else if (std::strcmp(method->valuestring, "mining.set_extranonce") == 0)
            {
                std::array<uint8_t, 16> extra1{};
                size_t decoded = 0;
                const cJSON *extra1_value = cJSON_GetArrayItem(params, 0);
                const cJSON *extra2_size = cJSON_GetArrayItem(params, 1);
                if (cJSON_IsString(extra1_value) && cJSON_IsNumber(extra2_size) &&
                    decode_hex(extra1_value->valuestring, extra1.data(), extra1.size(), &decoded) &&
                    extra2_size->valueint >= 1 && extra2_size->valueint <= 8)
                {
                    session.extra_nonce1 = extra1;
                    session.extra_nonce1_size = decoded;
                    session.extra_nonce2_size = static_cast<size_t>(extra2_size->valueint);
                    session.job_changed = true;
                }
            }
        }
        cJSON_Delete(message);
    }

    bool poll_stratum(int socket_fd, StratumSession &session)
    {
        std::array<char, 1024> received{};
        const int count = recv(socket_fd, received.data(), received.size(), MSG_DONTWAIT);
        if (count == 0)
            return false;
        if (count < 0)
        {
            return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
        }
        for (int i = 0; i < count; ++i)
        {
            const char ch = received[static_cast<size_t>(i)];
            if (ch == '\n')
            {
                session.line[session.line_size] = '\0';
                if (session.line_size > 0)
                    process_stratum_message(session.line.data(), session);
                session.line_size = 0;
            }
            else if (ch != '\r')
            {
                if (session.line_size + 1 >= session.line.size())
                {
                    ESP_LOGE(TAG, "Stratum message exceeded line limit");
                    return false;
                }
                session.line[session.line_size++] = ch;
            }
        }
        return true;
    }

    bool send_all(int socket_fd, const char *text)
    {
        size_t sent = 0;
        const size_t length = std::strlen(text);
        while (sent < length)
        {
            const int result = send(socket_fd, text + sent, length - sent, 0);
            if (result <= 0)
                return false;
            sent += static_cast<size_t>(result);
        }
        return true;
    }

    bool make_header(StratumSession &session, uint8_t header[80], char *extra_nonce2_hex,
                     size_t extra_nonce2_capacity)
    {
        const Work &work = session.work;
        size_t first_size = 0, last_size = 0;
        if (!decode_hex(work.coinbase_first, session.coinbase_first.data(),
                        session.coinbase_first.size(), &first_size) ||
            !decode_hex(work.coinbase_last, session.coinbase_last.data(),
                        session.coinbase_last.size(), &last_size))
            return false;
        const size_t coinbase_size = first_size + session.extra_nonce1_size +
                                     session.extra_nonce2_size + last_size;
        if (coinbase_size > session.coinbase.size())
            return false;
        size_t offset = 0;
        std::memcpy(session.coinbase.data() + offset, session.coinbase_first.data(), first_size);
        offset += first_size;
        std::memcpy(session.coinbase.data() + offset, session.extra_nonce1.data(),
                    session.extra_nonce1_size);
        offset += session.extra_nonce1_size;
        std::memcpy(session.coinbase.data() + offset, session.extra_nonce2.data(),
                    session.extra_nonce2_size);
        offset += session.extra_nonce2_size;
        std::memcpy(session.coinbase.data() + offset, session.coinbase_last.data(), last_size);

        if (!sha256d(session.coinbase.data(), coinbase_size, session.merkle.data()))
            return false;
        std::reverse(session.merkle.begin(), session.merkle.end());
        for (size_t i = 0; i < work.branch_count; ++i)
        {
            size_t branch_size = 0;
            if (!decode_hex(work.branches[i], session.branch.data(),
                            session.branch.size(), &branch_size) ||
                branch_size != session.branch.size())
                return false;
            std::reverse(session.branch.begin(), session.branch.end());
            std::copy(session.merkle.begin(), session.merkle.end(), session.merkle_pair.begin());
            std::copy(session.branch.begin(), session.branch.end(),
                      session.merkle_pair.begin() + 32);
            if (!sha256d(session.merkle_pair.data(), session.merkle_pair.size(),
                         session.merkle.data()))
                return false;
            std::reverse(session.merkle.begin(), session.merkle.end());
        }

        std::array<uint8_t, 4> field{};
        size_t field_size = 0;
        if (!decode_hex(work.version, field.data(), field.size(), &field_size) || field_size != 4)
            return false;
        std::reverse_copy(field.begin(), field.end(), header);
        std::array<uint8_t, 32> previous{};
        size_t previous_size = 0;
        if (!decode_hex(work.previous_hash, previous.data(), previous.size(), &previous_size) ||
            previous_size != previous.size())
            return false;
        for (size_t word = 0; word < 8; ++word)
        {
            for (size_t byte = 0; byte < 4; ++byte)
            {
                header[4 + word * 4 + byte] = previous[word * 4 + (3 - byte)];
            }
        }
        std::copy(session.merkle.begin(), session.merkle.end(), header + 36);
        if (!decode_hex(work.ntime, field.data(), field.size(), &field_size) || field_size != 4)
            return false;
        std::reverse_copy(field.begin(), field.end(), header + 68);
        if (!decode_hex(work.nbits, field.data(), field.size(), &field_size) || field_size != 4)
            return false;
        std::reverse_copy(field.begin(), field.end(), header + 72);
        encode_hex(session.extra_nonce2.data(), session.extra_nonce2_size,
                   extra_nonce2_hex, extra_nonce2_capacity);
        return extra_nonce2_hex[0] != '\0';
    }

    bool advance_extra_nonce(StratumSession &session)
    {
        for (size_t i = session.extra_nonce2_size; i-- > 0;)
        {
            if (++session.extra_nonce2[i] != 0)
                return true;
        }
        return false;
    }

    bool publish_hash_work(
        const StratumSession &session,
        const uint8_t header[80],
        const char *extra_nonce2)
    {
        if (hash_work_mutex == nullptr)
            return false;
        TaskHandle_t h_task = hash_task_handle;
        if (h_task == nullptr)
            return false;
        HashWork next{};
        std::memcpy(next.header, header, sizeof(next.header));
        MinerSha256::make_midstate(next.header, next.midstate);
        next.share_target = session.share_target;
        target_from_compact_bits(session.work.nbits, next.network_target);
        std::snprintf(next.job_id, sizeof(next.job_id), "%s", session.work.job_id);
        std::snprintf(next.extra_nonce2, sizeof(next.extra_nonce2), "%s", extra_nonce2);
        std::snprintf(next.ntime, sizeof(next.ntime), "%s", session.work.ntime);
        next.difficulty = session.difficulty;
        next.valid = true;
        if (xSemaphoreTake(hash_work_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
            return false;
        next.generation = published_hash_generation.load() + 1;
        if (next.generation == 0)
            next.generation = 1;
        shared_hash_work = next;
        published_hash_generation.store(next.generation);
        xSemaphoreGive(hash_work_mutex);
        xTaskNotifyGive(h_task);
        return true;
    }

    void update_hash_stats(uint64_t hashes, uint64_t &previous_hashes, int64_t &previous_time)
    {
        const int64_t now = esp_timer_get_time();
        if (!take_state_lock())
            return;
        miner_state.hashes += hashes;
        const int64_t elapsed = now - previous_time;
        if (elapsed >= 1'000'000)
        {
            const uint64_t delta = miner_state.hashes - previous_hashes;
            miner_state.hashes_per_second = static_cast<double>(delta) * 1'000'000.0 /
                                            static_cast<double>(elapsed);
            previous_hashes = miner_state.hashes;
            previous_time = now;
        }
        release_state_lock();
    }

    void hash_worker_task(void *)
    {
        ESP_LOGI(TAG, "Hash worker started; stack high-water mark=%u bytes",
                 static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
        uint32_t generation = 0;
        uint32_t nonce = 0;
        uint64_t previous_hashes = 0;
        int64_t previous_time = esp_timer_get_time();
        HashWork work{};
        uint8_t header[80]{};

        for (;;)
        {
            if (!mining_enabled.load() || published_hash_generation.load() == 0)
            {
                if (!mining_enabled.load())
                    hash_worker_quiesced.store(true);
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
                if (mining_enabled.load())
                    hash_worker_quiesced.store(false);
                continue;
            }
            hash_worker_quiesced.store(false);
            const uint32_t published = published_hash_generation.load();
            if (published != generation)
            {
                if (xSemaphoreTake(hash_work_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
                {
                    vTaskDelay(1);
                    continue;
                }
                work = shared_hash_work;
                xSemaphoreGive(hash_work_mutex);
                if (!work.valid || work.generation != published)
                {
                    generation = published;
                    vTaskDelay(pdMS_TO_TICKS(50));
                    continue;
                }
                std::memcpy(header, work.header, sizeof(header));
                generation = work.generation;
                nonce = 0;
            }

            uint64_t hashes = 0;
            for (size_t i = 0; i < 1024 && mining_enabled.load(); ++i)
            {
                if ((i & 63U) == 0 && published_hash_generation.load() != generation)
                    break;
                const uint32_t current_nonce = nonce++;
                header[76] = static_cast<uint8_t>(current_nonce);
                header[77] = static_cast<uint8_t>(current_nonce >> 8);
                header[78] = static_cast<uint8_t>(current_nonce >> 16);
                header[79] = static_cast<uint8_t>(current_nonce >> 24);
                std::array<uint8_t, 32> digest{};
                MinerSha256::sha256d_from_midstate(work.midstate, header + 64, digest.data());
                ++hashes;

                const bool block_candidate = hash_meets_target(digest.data(), work.network_target);
                if (block_candidate || hash_meets_target(digest.data(), work.share_target))
                {
                    HashCandidate candidate{};
                    candidate.generation = generation;
                    candidate.nonce = current_nonce;
                    candidate.share_difficulty = difficulty_from_hash(digest.data());
                    candidate.block_candidate = block_candidate;
                    std::array<uint8_t, 32> displayed_hash{};
                    for (size_t byte = 0; byte < digest.size(); ++byte)
                    {
                        displayed_hash[byte] = digest[digest.size() - byte - 1];
                    }
                    encode_hex(displayed_hash.data(), displayed_hash.size(),
                               candidate.share_hash, sizeof(candidate.share_hash));
                    std::snprintf(candidate.job_id, sizeof(candidate.job_id), "%s", work.job_id);
                    std::snprintf(candidate.extra_nonce2, sizeof(candidate.extra_nonce2), "%s", work.extra_nonce2);
                    std::snprintf(candidate.ntime, sizeof(candidate.ntime), "%s", work.ntime);
                    std::snprintf(candidate.event_id, sizeof(candidate.event_id),
                                  "%08x%08x%08x%08x",
                                  static_cast<unsigned>(esp_random()), static_cast<unsigned>(esp_random()),
                                  static_cast<unsigned>(esp_random()), static_cast<unsigned>(esp_random()));
                    MinerEvent event{};
                    std::snprintf(event.event_id, sizeof(event.event_id), "%s", candidate.event_id);
                    std::snprintf(event.job_id, sizeof(event.job_id), "%s", candidate.job_id);
                    std::snprintf(event.nonce, sizeof(event.nonce), "%08x", static_cast<unsigned>(current_nonce));
                    std::snprintf(event.share_hash, sizeof(event.share_hash), "%s", candidate.share_hash);
                    event.share_difficulty = candidate.share_difficulty;
                    event.pool_difficulty = work.difficulty;
                    event.block_candidate = block_candidate;
                    event.valid = true;
                    if (!save_pending_event(event))
                    {
                        hash_candidate_overflow.store(true);
                        mining_enabled.store(false);
                        ESP_LOGE(TAG, "Cannot persist share candidate; mining stopped to avoid losing it");
                        break;
                    }
                    if (take_state_lock())
                    {
                        if (candidate.share_difficulty > miner_state.best_share_difficulty)
                        {
                            miner_state.best_share_difficulty = candidate.share_difficulty;
                        }
                        if (block_candidate)
                            ++miner_state.block_candidates;
                        release_state_lock();
                    }
                    if (hash_candidates == nullptr ||
                        xQueueSend(hash_candidates, &candidate, pdMS_TO_TICKS(100)) != pdTRUE)
                    {
                        set_pending_event_outcome(candidate.event_id, "unknown");
                        hash_candidate_overflow.store(true);
                        mining_enabled.store(false);
                        ESP_LOGE(TAG, "Share result queue full; mining stopped");
                        break;
                    }
                }

                if (nonce == 0)
                {
                    HashCandidate exhausted{};
                    exhausted.generation = generation;
                    exhausted.nonce_exhausted = true;
                    if (hash_candidates == nullptr || xQueueSend(hash_candidates, &exhausted, 0) != pdTRUE)
                    {
                        hash_candidate_overflow.store(true);
                        mining_enabled.store(false);
                    }
                    break;
                }
            }
            if (hashes != 0)
                update_hash_stats(hashes, previous_hashes, previous_time);
            vTaskDelay(1);
        }
    }

    bool submit_share(StratumSession &session, const HashCandidate &candidate,
                      const PoolConfig &config)
    {
        PendingShare *pending = nullptr;
        for (PendingShare &entry : session.pending_shares)
        {
            if (!entry.in_use)
            {
                pending = &entry;
                break;
            }
        }
        if (pending == nullptr)
        {
            set_pending_event_outcome(candidate.event_id, "unknown");
            set_status("Share response queue full");
            hash_candidate_overflow.store(true);
            mining_enabled.store(false);
            return false;
        }
        char request[512]{};
        const uint32_t id = session.next_request_id++;
        const int written = std::snprintf(request, sizeof(request),
                                          "{\"id\":%u,\"method\":\"mining.submit\",\"params\":[\"%s\",\"%s\",\"%s\",\"%s\",\"%08x\"]}\n",
                                          static_cast<unsigned>(id), config.username, candidate.job_id, candidate.extra_nonce2,
                                          candidate.ntime, static_cast<unsigned>(candidate.nonce));
        if (written <= 0 || static_cast<size_t>(written) >= sizeof(request) ||
            !send_all(session.socket_fd, request))
        {
            set_pending_event_outcome(candidate.event_id, "unknown");
            return false;
        }
        pending->request_id = id;
        std::snprintf(pending->event_id, sizeof(pending->event_id), "%s", candidate.event_id);
        pending->in_use = true;
        if (take_state_lock())
        {
            ++miner_state.submitted;
            release_state_lock();
        }
        ESP_LOGI(TAG, "Submitted a share to the configured pool");
        return true;
    }

    bool connect_pool(const PoolConfig &config, int *socket_out)
    {
        char port_text[8]{};
        std::snprintf(port_text, sizeof(port_text), "%u", static_cast<unsigned>(config.port));
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo *addresses = nullptr;
        if (getaddrinfo(config.host, port_text, &hints, &addresses) != 0 || addresses == nullptr)
            return false;
        int connected_socket = -1;
        for (addrinfo *address = addresses; address != nullptr; address = address->ai_next)
        {
            const int candidate = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
            if (candidate < 0)
                continue;
            timeval timeout{5, 0};
            setsockopt(candidate, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            setsockopt(candidate, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
            if (connect(candidate, address->ai_addr, address->ai_addrlen) == 0)
            {
                connected_socket = candidate;
                break;
            }
            close(candidate);
        }
        freeaddrinfo(addresses);
        if (connected_socket < 0)
            return false;
        *socket_out = connected_socket;
        active_socket.store(connected_socket);
        return true;
    }

    void reset_stats()
    {
        if (!take_state_lock())
            return;
        miner_state.hashes = 0;
        miner_state.submitted = 0;
        miner_state.accepted = 0;
        miner_state.rejected = 0;
        miner_state.block_candidates = 0;
        miner_state.best_share_difficulty = 0;
        miner_state.hashes_per_second = 0;
        release_state_lock();
        hash_candidate_overflow.store(false);
    }

    void invalidate_hash_work()
    {
        if (hash_work_mutex != nullptr &&
            xSemaphoreTake(hash_work_mutex, pdMS_TO_TICKS(100)) == pdTRUE)
        {
            shared_hash_work.valid = false;
            uint32_t generation = published_hash_generation.load() + 1;
            if (generation == 0)
                generation = 1;
            published_hash_generation.store(generation);
            xSemaphoreGive(hash_work_mutex);
            TaskHandle_t h_task = hash_task_handle;
            if (h_task != nullptr)
                xTaskNotifyGive(h_task);
        }
    }

    void mark_session_shares_unknown(StratumSession &session)
    {
        for (PendingShare &share : session.pending_shares)
        {
            if (!share.in_use)
                continue;
            if (!set_pending_event_outcome(share.event_id, "unknown"))
            {
                ESP_LOGE(TAG, "Could not persist unknown result for share event %s", share.event_id);
            }
            share.in_use = false;
        }
    }

    void process_hash_candidates(
        StratumSession &session,
        const PoolConfig &config,
        uint8_t header[80],
        char *extra_nonce2_hex,
        size_t extra_nonce2_capacity,
        bool &header_ready,
        bool &connection_ok)
    {
        if (hash_candidates == nullptr)
            return;
        HashCandidate candidate{};
        while (xQueueReceive(hash_candidates, &candidate, 0) == pdTRUE)
        {
            if (candidate.nonce_exhausted)
            {
                if (candidate.generation != published_hash_generation.load())
                    continue;
                if (!advance_extra_nonce(session))
                {
                    set_status("Extra nonce exhausted");
                    connection_ok = false;
                    break;
                }
                header_ready = make_header(session, header, extra_nonce2_hex, extra_nonce2_capacity);
                if (!header_ready || !publish_hash_work(session, header, extra_nonce2_hex))
                {
                    set_status("Could not resume pool work");
                    connection_ok = false;
                    break;
                }
                continue;
            }
            if (candidate.generation != published_hash_generation.load())
            {
                set_pending_event_outcome(candidate.event_id, "unknown");
                continue;
            }
            if (!submit_share(session, candidate, config) && !mining_enabled.load())
            {
                connection_ok = false;
                break;
            }
        }
    }

    void mining_task(void *)
    {
        ESP_LOGI(TAG, "Pool worker started; stack high-water mark=%u bytes",
                 static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
        for (;;)
        {
            while (mining_enabled.load())
            {
                if (!station_connected.load())
                {
                    set_status("Waiting for Wi-Fi");
                    vTaskDelay(pdMS_TO_TICKS(1000));
                    continue;
                }
                PoolConfig config{};
                if (take_state_lock())
                {
                    config = pool_config;
                    release_state_lock();
                }
                if (!valid_config(config))
                {
                    set_status("Configure pool first");
                    mining_enabled.store(false);
                    break;
                }
                set_status("Connecting to pool");
                int socket_fd = -1;
                if (!connect_pool(config, &socket_fd))
                {
                    ESP_LOGW(TAG, "Pool connection failed; stack high-water mark=%u bytes",
                             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
                    set_status("Pool connect failed; retrying");
                    for (int i = 0; i < 50 && mining_enabled.load() && station_connected.load(); ++i)
                    {
                        vTaskDelay(pdMS_TO_TICKS(100));
                    }
                    continue;
                }
                ESP_LOGI(TAG, "Pool connected; stack high-water mark=%u bytes",
                         static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));

                invalidate_hash_work();
                void *session_memory = heap_caps_malloc(
                    sizeof(StratumSession), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                char *subscribe = static_cast<char *>(
                    heap_caps_malloc(128, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                char *authorize = static_cast<char *>(
                    heap_caps_malloc(384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (session_memory == nullptr || subscribe == nullptr || authorize == nullptr)
                {
                    if (session_memory != nullptr)
                        heap_caps_free(session_memory);
                    if (subscribe != nullptr)
                        heap_caps_free(subscribe);
                    if (authorize != nullptr)
                        heap_caps_free(authorize);
                    close_active_socket_safely();
                    set_status("Not enough PSRAM for pool session");
                    mining_enabled.store(false);
                    break;
                }
                auto &session = *new (session_memory) StratumSession{};
                session.socket_fd = socket_fd;
                ESP_LOGI(TAG, "Pool session ready; stack high-water mark=%u bytes",
                         static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
                target_from_difficulty(session.difficulty, session.share_target);
                std::snprintf(subscribe, 128,
                              "{\"id\":1,\"method\":\"mining.subscribe\",\"params\":[\"ESP32S3-Assistant\"]}\n");
                std::snprintf(authorize, 384,
                              "{\"id\":2,\"method\":\"mining.authorize\",\"params\":[\"%s\",\"%s\"]}\n",
                              config.username, config.password);
                bool connection_ok = send_all(socket_fd, subscribe) && send_all(socket_fd, authorize);
                uint8_t header[80]{};
                char extra_nonce2_hex[17]{};
                bool header_ready = false;
                int64_t last_display = esp_timer_get_time();
                while (connection_ok && mining_enabled.load() && station_connected.load())
                {
                    if (!poll_stratum(socket_fd, session))
                    {
                        connection_ok = false;
                        break;
                    }
                    if (session.authorization_failed)
                    {
                        set_status("Pool rejected worker login");
                        mining_enabled.store(false);
                        connection_ok = false;
                        break;
                    }
                    if (session.job_changed)
                    {
                        session.job_changed = false;
                        header_ready = session.subscribed && session.work.valid &&
                                       make_header(session, header, extra_nonce2_hex, sizeof(extra_nonce2_hex));
                        if (header_ready && session.difficulty_valid && session.authorized)
                        {
                            if (!publish_hash_work(session, header, extra_nonce2_hex))
                            {
                                set_status("Hash worker unavailable");
                                connection_ok = false;
                                break;
                            }
                        }
                        else
                        {
                            invalidate_hash_work();
                        }
                        if (!header_ready && session.work.valid)
                        {
                            ESP_LOGW(TAG, "Pool job could not be assembled; waiting for another job");
                        }
                        if (header_ready && session.authorized)
                            set_status("Mining");
                        else if (session.authorized)
                            set_status("Waiting for pool work");
                    }
                    if (session.authorized && header_ready && session.difficulty_valid)
                    {
                        process_hash_candidates(session, config, header, extra_nonce2_hex,
                                                sizeof(extra_nonce2_hex), header_ready, connection_ok);
                    }
                    else if (session.authorized && !session.work.valid)
                    {
                        set_status("Authorized; waiting for job");
                    }
                    if (hash_candidate_overflow.load())
                    {
                        set_status("Share queue full; mining stopped");
                        mining_enabled.store(false);
                        connection_ok = false;
                    }
                    if (connection_ok)
                        vTaskDelay(pdMS_TO_TICKS(10));
                    const int64_t now = esp_timer_get_time();
                    if (now - last_display >= 5LL * 1000 * 1000)
                    {
                        update_display();
                        last_display = now;
                    }
                }
                invalidate_hash_work();
                mark_session_shares_unknown(session);
                close_active_socket_safely();
                session.~StratumSession();
                heap_caps_free(session_memory);
                heap_caps_free(subscribe);
                heap_caps_free(authorize);
                if (mining_enabled.load())
                {
                    set_status("Pool disconnected; retrying");
                    for (int i = 0; i < 50 && mining_enabled.load() && station_connected.load(); ++i)
                    {
                        vTaskDelay(pdMS_TO_TICKS(100));
                    }
                }
            }
            if (mining_enabled.load())
                continue;
            const bool event_queue_failed = hash_candidate_overflow.exchange(false);
            if (take_state_lock())
            {
                miner_state.hashes_per_second = 0;
                std::snprintf(miner_state.status, sizeof(miner_state.status), "%s",
                              event_queue_failed ? "Share queue full; stopped" : "Stopped");
                release_state_lock();
            }
            update_display();
            miner_task_stopped.store(true);
            TaskHandle_t e_task = event_sync_task_handle;
            if (e_task != nullptr)
                xTaskNotifyGive(e_task);
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            miner_task_stopped.store(false);
        }
    }

    void finish_stopped_mining()
    {
        if (!mining_cleanup_pending.load() || mining_enabled.load() ||
            !miner_task_stopped.load() || !hash_worker_quiesced.load() ||
            lifecycle_mutex == nullptr ||
            xSemaphoreTake(lifecycle_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
        {
            return;
        }
        if (!mining_cleanup_pending.load() || mining_enabled.load() ||
            !miner_task_stopped.load() || !hash_worker_quiesced.load())
        {
            xSemaphoreGive(lifecycle_mutex);
            return;
        }

        TaskHandle_t pool_task = miner_task_handle;
        TaskHandle_t hash_task = hash_task_handle;
        miner_task_handle = nullptr;
        hash_task_handle = nullptr;
        mining_cleanup_pending.store(false);
        if (pool_task != nullptr)
            vTaskDeleteWithCaps(pool_task);
        if (hash_task != nullptr)
            vTaskDeleteWithCaps(hash_task);

        if (mining_services_paused.exchange(false))
        {
            const esp_err_t network_result = DeviceNetwork::resume_audio_streaming();
            if (network_result != ESP_OK)
            {
                ESP_LOGE(TAG, "Cannot resume backend audio after mining: %s",
                         esp_err_to_name(network_result));
            }
            const esp_err_t playback_result = AudioI2S::resume_playback();
            if (playback_result != ESP_OK)
            {
                ESP_LOGE(TAG, "Cannot resume audio playback after mining: %s",
                         esp_err_to_name(playback_result));
            }
        }
        log_miner_internal_heap("after stopping miner");
        xSemaphoreGive(lifecycle_mutex);
    }

    esp_err_t start_mining()
    {
        if (!station_connected.load() || !crypto_initialized.load())
            return ESP_ERR_INVALID_STATE;
        if (lifecycle_mutex == nullptr || state_mutex == nullptr)
            return ESP_ERR_INVALID_STATE;
        if (xSemaphoreTake(lifecycle_mutex, pdMS_TO_TICKS(500)) != pdTRUE)
            return ESP_ERR_TIMEOUT;
        if (!take_state_lock())
        {
            xSemaphoreGive(lifecycle_mutex);
            return ESP_ERR_TIMEOUT;
        }
        const bool configured = miner_state.configured;
        release_state_lock();
        if (!configured)
        {
            xSemaphoreGive(lifecycle_mutex);
            return ESP_ERR_INVALID_STATE;
        }
        if (mining_enabled.load())
        {
            xSemaphoreGive(lifecycle_mutex);
            return ESP_OK;
        }
        if (miner_task_handle != nullptr || hash_task_handle != nullptr ||
            mining_cleanup_pending.load())
        {
            xSemaphoreGive(lifecycle_mutex);
            return ESP_ERR_TIMEOUT;
        }

        esp_err_t pause_result = DeviceNetwork::pause_audio_streaming();
        if (pause_result != ESP_OK)
        {
            xSemaphoreGive(lifecycle_mutex);
            return pause_result;
        }
        pause_result = AudioI2S::pause_playback();
        if (pause_result != ESP_OK)
        {
            const esp_err_t resume_result = DeviceNetwork::resume_audio_streaming();
            if (resume_result != ESP_OK)
            {
                ESP_LOGE(TAG, "Cannot restore backend audio after miner startup failure: %s",
                         esp_err_to_name(resume_result));
            }
            xSemaphoreGive(lifecycle_mutex);
            return pause_result;
        }
        mining_services_paused.store(true);
        miner_task_stopped.store(false);
        hash_worker_quiesced.store(false);
        log_miner_internal_heap("after pausing audio");

        TaskHandle_t created_pool_task = nullptr;
        TaskHandle_t created_hash_task = nullptr;
        if (xTaskCreatePinnedToCoreWithCaps(mining_task, "bitcoin_miner", 8192, nullptr, 3,
                                            &created_pool_task, 0,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
        {
            log_miner_internal_heap("pool worker allocation failed");
            const esp_err_t network_result = DeviceNetwork::resume_audio_streaming();
            const esp_err_t playback_result = AudioI2S::resume_playback();
            mining_services_paused.store(false);
            xSemaphoreGive(lifecycle_mutex);
            if (network_result != ESP_OK || playback_result != ESP_OK)
            {
                ESP_LOGE(TAG, "Cannot restore audio services after miner allocation failure");
            }
            ESP_LOGE(TAG, "Cannot allocate stack for miner pool worker");
            return ESP_ERR_NO_MEM;
        }
        if (xTaskCreatePinnedToCoreWithCaps(hash_worker_task, "miner_hash", 4096, nullptr, 4,
                                            &created_hash_task, 1,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS)
        {
            log_miner_internal_heap("hash worker allocation failed");
            if (created_pool_task != nullptr)
            {
                vTaskDeleteWithCaps(created_pool_task);
            }
            const esp_err_t network_result = DeviceNetwork::resume_audio_streaming();
            const esp_err_t playback_result = AudioI2S::resume_playback();
            mining_services_paused.store(false);
            xSemaphoreGive(lifecycle_mutex);
            if (network_result != ESP_OK || playback_result != ESP_OK)
            {
                ESP_LOGE(TAG, "Cannot restore audio services after miner allocation failure");
            }
            ESP_LOGE(TAG, "Cannot allocate internal stack for miner hash worker");
            return ESP_ERR_NO_MEM;
        }
        miner_task_handle = created_pool_task;
        hash_task_handle = created_hash_task;
        reset_stats();
        mining_cleanup_pending.store(true);
        mining_enabled.store(true);
        xSemaphoreGive(lifecycle_mutex);
        set_status("Starting");
        notify_worker_tasks();
        return ESP_OK;
    }

    void stop_mining()
    {
        mining_enabled.store(false);
        close_active_socket_safely();
        notify_worker_tasks();
        set_status("Stopping");
    }

    esp_err_t ensure_dashboard_started()
    {
        if (dashboard_started.load())
            return ESP_OK;
        bool expected = false;
        if (!server_task_pending.compare_exchange_strong(expected, true))
            return ESP_OK;
        if (xTaskCreatePinnedToCore(dashboard_server_task, "miner_dashboard", 6144, nullptr, 3,
                                    nullptr, 0) != pdPASS)
        {
            server_task_pending.store(false);
            ESP_LOGE(TAG, "Cannot create miner dashboard worker; free internal heap=%u, largest block=%u",
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
            return ESP_ERR_NO_MEM;
        }
        return ESP_OK;
    }

} // namespace

namespace DeviceMiner
{

    void wifi_connected()
    {
        station_connected.store(true);
        const esp_err_t result = ensure_dashboard_started();
        if (result != ESP_OK)
            ESP_LOGE(TAG, "Cannot create miner dashboard task: %s", esp_err_to_name(result));
    }

    void wifi_disconnected()
    {
        station_connected.store(false);
        invalidate_hash_work();
        close_active_socket_safely();
        if (mining_enabled.load())
            set_status("Wi-Fi lost; waiting to reconnect");
    }

    bool handle_voice_command(const char *command, char *response, size_t response_capacity)
    {
        if (command == nullptr || response == nullptr || response_capacity == 0)
            return false;
        response[0] = '\0';
        if (std::strcmp(command, "start bitcoin miner") == 0 ||
            std::strcmp(command, "start the bitcoin miner") == 0)
        {
            const esp_err_t result = start_mining();
            if (result == ESP_OK)
            {
                std::snprintf(response, response_capacity, "Bitcoin miner started.");
            }
            else if (result == ESP_ERR_INVALID_STATE)
            {
                const MinerSnapshot state = snapshot();
                std::snprintf(response, response_capacity, "%s",
                              station_connected.load()
                                  ? (state.configured ? "Miner dashboard is not ready yet."
                                                      : "Configure the pool in the miner dashboard first.")
                                  : "Connect the device to Wi-Fi before mining.");
            }
            else if (result == ESP_ERR_NO_MEM)
            {
                std::snprintf(response, response_capacity,
                              "Not enough internal RAM to start mining.");
            }
            else if (result == ESP_ERR_TIMEOUT)
            {
                std::snprintf(response, response_capacity,
                              "Miner is busy; try starting it again.");
            }
            else
            {
                std::snprintf(response, response_capacity, "Could not start the miner.");
            }
            return true;
        }
        if (std::strcmp(command, "stop bitcoin miner") == 0 ||
            std::strcmp(command, "stop mining") == 0)
        {
            stop_mining();
            std::snprintf(response, response_capacity, "Bitcoin miner stopped.");
            return true;
        }
        if (std::strcmp(command, "bitcoin miner status") == 0 ||
            std::strcmp(command, "miner status") == 0)
        {
            update_display();
            const MinerSnapshot state = snapshot();
            std::snprintf(response, response_capacity, "Miner %s. Dashboard PIN is displayed on screen.",
                          state.running ? "running" : "stopped");
            return true;
        }
        return false;
    }

} // namespace DeviceMiner