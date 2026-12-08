#include "device_voice.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "audio_i2s.h"
#include "device_display.h"
#include "device_games.h"
#include "device_miner.h"
#include "device_storage.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "esp_timer.h"
#include "esp_vad.h"
#include "esp_wn_models.h"
#include "model_path.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

namespace {

constexpr char TAG[] = "device_voice";
constexpr int64_t SESSION_TIMEOUT_US = 25LL * 1000 * 1000;
constexpr int64_t ONLINE_WINDOW_US = 60LL * 1000 * 1000;
constexpr size_t MAX_AFE_FRAME_SAMPLES = 1024;
constexpr size_t MAX_MN_FRAME_SAMPLES = 1024;
constexpr size_t MAX_KNOWLEDGE_TERMS = 20;
constexpr size_t PROMPT_FILENAME_LENGTH = 32;

enum Command : int {
    CMD_LIST_GAMES = 1,
    CMD_START_TTT,
    CMD_START_RPS,
    CMD_START_NUMBER,
    CMD_START_TRIVIA,
    CMD_START_HANGMAN,
    CMD_START_WORD,
    CMD_START_DICE,
    CMD_START_ROULETTE,
    CMD_START_SYMBOLS,
    CMD_ONLINE,
    CMD_SLEEP,
    CMD_SEARCH_KB,
    CMD_ADD_NOTE,
    CMD_ADD_TODO,
    CMD_ADD_SCHEDULE,
    CMD_STOP_GAME,
    CMD_RESTART_GAME,
    CMD_START_SUDOKU,
    CMD_MINER_START,
    CMD_MINER_STOP,
    CMD_MINER_STATUS,
    CMD_GAME_INPUT = 100,
    CMD_ROCK = 150,
    CMD_PAPER,
    CMD_SCISSORS,
    CMD_TRIVIA_A = 160,
    CMD_TRIVIA_B,
    CMD_TRIVIA_C,
    CMD_TRIVIA_D,
    CMD_HANGMAN_A = 200,
    CMD_SUDOKU_CELL = 300,
};

constexpr const char* SUDOKU_NUMBERS[] = {
    "one", "two", "three", "four", "five", "six", "seven", "eight", "nine",
};

constexpr const char* WORD_GAME_WORDS[] = {
    "sun", "star", "light", "day", "warm", "hot", "sky", "bright", "summer", "sunny", "yellow", "heat", "ray",
    "ocean", "water", "wave", "blue", "sea", "fish", "salt", "beach", "deep", "whale", "ship", "tide", "shark",
    "book", "read", "story", "page", "words", "library", "author", "novel", "write", "paper", "chapter", "school", "pen",
    "music", "song", "sound", "rhythm", "melody", "band", "guitar", "piano", "dance", "singer", "note", "radio", "drum",
    "night", "dark", "moon", "stars", "sleep", "dream", "bed", "evening", "owl", "black", "quiet", "midnight", "late",
    "winter", "cold", "snow", "ice", "coat", "frost", "december", "freeze", "chill", "white", "scarf", "sled", "wind",
};

struct Phrase {
    int id;
    const char* text;
};

constexpr Phrase BASE_PHRASES[] = {
    {CMD_LIST_GAMES, "what games do you have"},
    {CMD_LIST_GAMES, "list games"},
    {CMD_START_TTT, "play tic tac toe"},
    {CMD_START_TTT, "start tic tac toe"},
    {CMD_START_RPS, "play rock paper scissors"},
    {CMD_START_NUMBER, "play number guessing"},
    {CMD_START_TRIVIA, "play trivia"},
    {CMD_START_HANGMAN, "play hangman"},
    {CMD_START_WORD, "play word association"},
    {CMD_START_SUDOKU, "play sudoku"},
    {CMD_START_SUDOKU, "start sudoku"},
    {CMD_START_DICE, "play dice"},
    {CMD_START_ROULETTE, "play roulette"},
    {CMD_START_SYMBOLS, "play decision symbols"},
    {CMD_ONLINE, "ask online"},
    {CMD_ONLINE, "search online"},
    {CMD_SLEEP, "go to sleep"},
    {CMD_SLEEP, "stop listening"},
    {CMD_STOP_GAME, "stop game"},
    {CMD_STOP_GAME, "stop"},
    {CMD_RESTART_GAME, "play again"},
    {CMD_ADD_NOTE, "remember"},
    {CMD_ADD_NOTE, "take a note"},
    {CMD_ADD_TODO, "add a task"},
    {CMD_ADD_TODO, "add a todo"},
    {CMD_ADD_SCHEDULE, "schedule"},
    {CMD_SEARCH_KB, "search knowledge"},
    {CMD_SEARCH_KB, "look up"},
    {CMD_SEARCH_KB, "search for"},
    {CMD_MINER_START, "start bitcoin miner"},
    {CMD_MINER_START, "start bitcoin mining"},
    {CMD_MINER_STOP, "stop bitcoin miner"},
    {CMD_MINER_STOP, "stop bitcoin mining"},
    {CMD_MINER_STATUS, "bitcoin miner status"},
    {CMD_MINER_STATUS, "miner status"},
};

constexpr Phrase GAME_INPUT_PHRASES[] = {
    {CMD_GAME_INPUT, "one"},
    {CMD_GAME_INPUT, "two"},
    {CMD_GAME_INPUT, "three"},
    {CMD_GAME_INPUT, "four"},
    {CMD_GAME_INPUT, "five"},
    {CMD_GAME_INPUT, "six"},
    {CMD_GAME_INPUT, "seven"},
    {CMD_GAME_INPUT, "eight"},
    {CMD_GAME_INPUT, "nine"},
    {CMD_GAME_INPUT, "ten"},
    {CMD_GAME_INPUT, "eleven"},
    {CMD_GAME_INPUT, "twelve"},
    {CMD_GAME_INPUT, "thirteen"},
    {CMD_GAME_INPUT, "fourteen"},
    {CMD_GAME_INPUT, "fifteen"},
    {CMD_GAME_INPUT, "sixteen"},
    {CMD_GAME_INPUT, "seventeen"},
    {CMD_GAME_INPUT, "eighteen"},
    {CMD_GAME_INPUT, "nineteen"},
    {CMD_GAME_INPUT, "twenty"},
    {CMD_GAME_INPUT, "thirty"},
    {CMD_GAME_INPUT, "forty"},
    {CMD_GAME_INPUT, "fifty"},
    {CMD_GAME_INPUT, "sixty"},
    {CMD_GAME_INPUT, "seventy"},
    {CMD_GAME_INPUT, "eighty"},
    {CMD_GAME_INPUT, "ninety"},
    {CMD_GAME_INPUT, "one hundred"},
    {CMD_GAME_INPUT, "top left"},
    {CMD_GAME_INPUT, "top middle"},
    {CMD_GAME_INPUT, "top center"},
    {CMD_GAME_INPUT, "top right"},
    {CMD_GAME_INPUT, "middle left"},
    {CMD_GAME_INPUT, "middle"},
    {CMD_GAME_INPUT, "center"},
    {CMD_GAME_INPUT, "middle right"},
    {CMD_GAME_INPUT, "bottom left"},
    {CMD_GAME_INPUT, "bottom middle"},
    {CMD_GAME_INPUT, "bottom center"},
    {CMD_GAME_INPUT, "bottom right"},
    {CMD_GAME_INPUT, "roll"},
    {CMD_GAME_INPUT, "spin"},
    {CMD_GAME_INPUT, "clear cell"},
    {CMD_ROCK, "rock"},
    {CMD_PAPER, "paper"},
    {CMD_SCISSORS, "scissors"},
    {CMD_TRIVIA_A, "answer a"},
    {CMD_TRIVIA_A, "option a"},
    {CMD_TRIVIA_B, "answer b"},
    {CMD_TRIVIA_B, "option b"},
    {CMD_TRIVIA_C, "answer c"},
    {CMD_TRIVIA_C, "option c"},
    {CMD_TRIVIA_D, "answer d"},
    {CMD_TRIVIA_D, "option d"},
};

constexpr size_t OFFLINE_COMMAND_COUNT =
    sizeof(BASE_PHRASES) / sizeof(BASE_PHRASES[0]) +
    sizeof(GAME_INPUT_PHRASES) / sizeof(GAME_INPUT_PHRASES[0]) +
    sizeof(WORD_GAME_WORDS) / sizeof(WORD_GAME_WORDS[0]) +
    26 + 81 + MAX_KNOWLEDGE_TERMS * 6;
static_assert(OFFLINE_COMMAND_COUNT <= ESP_MN_MAX_PHRASE_NUM,
              "Offline command grammar exceeds the MultiNet phrase limit");

std::atomic_bool recognition_ready{false};
std::atomic_bool model_waiter_created{false};
std::atomic_bool sleep_requested{false};
std::atomic_bool online_session_active{false};
std::atomic<int64_t> forward_until_us{0};
const esp_afe_sr_iface_t* afe_handle = nullptr;
esp_afe_sr_data_t* afe_data = nullptr;
const esp_mn_iface_t* multinet_handle = nullptr;
model_iface_data_t* multinet_data = nullptr;
QueueHandle_t prompt_queue = nullptr;

esp_err_t initialize_recognition();

esp_err_t add_phrase(int id, const char* phrase) {
    const esp_err_t result = esp_mn_commands_add(id, phrase);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "Cannot add offline command '%s': %s", phrase, esp_err_to_name(result));
    }
    return result;
}

esp_err_t register_commands() {
    ESP_RETURN_ON_ERROR(esp_mn_commands_alloc(multinet_handle, multinet_data), TAG,
                        "Cannot allocate offline command grammar");
    for (const Phrase& phrase : BASE_PHRASES) {
        ESP_RETURN_ON_ERROR(add_phrase(phrase.id, phrase.text), TAG,
                            "Cannot register offline command");
    }
    for (const Phrase& phrase : GAME_INPUT_PHRASES) {
        ESP_RETURN_ON_ERROR(add_phrase(phrase.id, phrase.text), TAG,
                            "Cannot register game command");
    }
    for (const char* word : WORD_GAME_WORDS) {
        ESP_RETURN_ON_ERROR(add_phrase(CMD_GAME_INPUT, word), TAG,
                            "Cannot register word-association command");
    }

    for (int letter = 0; letter < 26; ++letter) {
        char phrase[16]{};
        std::snprintf(phrase, sizeof(phrase), "letter %c", 'a' + letter);
        ESP_RETURN_ON_ERROR(add_phrase(CMD_HANGMAN_A + letter, phrase), TAG,
                            "Cannot register Hangman letter");
    }

    for (int row = 0; row < 9; ++row) {
        for (int column = 0; column < 9; ++column) {
            char phrase[40]{};
            const int written = std::snprintf(
                phrase, sizeof(phrase), "row %s column %s",
                SUDOKU_NUMBERS[row], SUDOKU_NUMBERS[column]);
            if (written < 0 || static_cast<size_t>(written) >= sizeof(phrase)) {
                return ESP_ERR_INVALID_SIZE;
            }
            ESP_RETURN_ON_ERROR(add_phrase(CMD_SUDOKU_CELL + row * 9 + column, phrase),
                                TAG, "Cannot register Sudoku cell command");
        }
    }

    char terms[MAX_KNOWLEDGE_TERMS][DeviceStorage::KNOWLEDGE_TERM_LENGTH]{};
    size_t term_count = 0;
    const esp_err_t terms_result = DeviceStorage::knowledge_terms(terms, MAX_KNOWLEDGE_TERMS, &term_count);
    if (terms_result != ESP_OK && terms_result != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "Knowledge command index unavailable: %s", esp_err_to_name(terms_result));
    }
    for (size_t index = 0; index < term_count; ++index) {
        constexpr struct {
            const char* prefix;
            int command;
        } prefixes[] = {
            {"search for", CMD_SEARCH_KB},
            {"look up", CMD_SEARCH_KB},
            {"remember", CMD_ADD_NOTE},
            {"take a note about", CMD_ADD_NOTE},
            {"add a task about", CMD_ADD_TODO},
            {"schedule", CMD_ADD_SCHEDULE},
        };
        for (const auto& prefix : prefixes) {
            char phrase[ESP_MN_MAX_PHRASE_LEN + 1]{};
            const int written = std::snprintf(phrase, sizeof(phrase), "%s %s", prefix.prefix, terms[index]);
            if (written < 0 || static_cast<size_t>(written) >= sizeof(phrase)) {
                ESP_LOGW(TAG, "Skipping overlong SD command phrase for term '%s'", terms[index]);
                continue;
            }
            if (add_phrase(prefix.command, phrase) != ESP_OK) {
                ESP_LOGW(TAG, "Skipping unsupported SD keyword '%s'", terms[index]);
            }
        }
    }

    esp_mn_error_t* errors = esp_mn_commands_update();
    if (errors != nullptr && errors->num > 0) {
        ESP_LOGW(TAG, "MultiNet rejected %d command phrase(s)", errors->num);
    }
    multinet_handle->print_active_speech_commands(multinet_data);
    return ESP_OK;
}

bool add_prompt(const char* filename) {
    if (prompt_queue == nullptr || filename == nullptr ||
        std::strlen(filename) >= PROMPT_FILENAME_LENGTH) {
        return false;
    }
    char queued[PROMPT_FILENAME_LENGTH]{};
    std::snprintf(queued, sizeof(queued), "%s", filename);
    return xQueueSend(prompt_queue, queued, 0) == pdTRUE;
}

void prompt_task(void*) {
    char filename[PROMPT_FILENAME_LENGTH]{};
    while (true) {
        if (xQueueReceive(prompt_queue, filename, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        const esp_err_t result = DeviceStorage::play_wav(filename);
        if (result != ESP_OK && result != ESP_ERR_NOT_FOUND && result != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "Cannot play prompt '%s': %s", filename, esp_err_to_name(result));
        }
    }
}

void feed_task(void*) {
    QueueHandle_t queue = AudioI2S::local_capture_queue();
    AudioI2S::PcmBlock block{};
    std::array<int16_t, MAX_AFE_FRAME_SAMPLES> frame{};
    size_t buffered = 0;
    const int chunk_size = afe_handle->get_feed_chunksize(afe_data);
    const int channels = afe_handle->get_feed_channel_num(afe_data);
    if (chunk_size <= 0 || static_cast<size_t>(chunk_size) > frame.size() || channels != 1) {
        ESP_LOGE(TAG, "Unsupported AFE input shape (chunk=%d, channels=%d)", chunk_size, channels);
        recognition_ready.store(false);
        vTaskDelete(nullptr);
        return;
    }

    while (true) {
        if (xQueueReceive(queue, &block, pdMS_TO_TICKS(100)) != pdTRUE) {
            continue;
        }
        if (!DeviceStorage::available()) {
            buffered = 0;
            continue;
        }
        if (block.sample_count == 0 ||
            block.sample_count > sizeof(block.samples) / sizeof(block.samples[0])) {
            continue;
        }
        size_t source_offset = 0;
        while (source_offset < block.sample_count) {
            const size_t copy_count = std::min(
                static_cast<size_t>(chunk_size) - buffered,
                static_cast<size_t>(block.sample_count) - source_offset);
            if (AudioI2S::playback_active()) {
                std::fill_n(frame.data() + buffered, copy_count, 0);
            } else {
                std::memcpy(frame.data() + buffered, block.samples + source_offset,
                            copy_count * sizeof(frame[0]));
            }
            buffered += copy_count;
            source_offset += copy_count;
            if (buffered == static_cast<size_t>(chunk_size)) {
                const int fed = afe_handle->feed(afe_data, frame.data());
                if (fed <= 0) {
                    ESP_LOGW(TAG, "AFE rejected microphone frame (%d)", fed);
                }
                buffered = 0;
            }
        }
    }
}

void set_listening_display(bool listening) {
    const esp_err_t result = DeviceDisplay::set_state(listening ? "listening" : "idle");
    if (result != ESP_OK) {
        ESP_LOGW(TAG, "Cannot update offline voice display: %s", esp_err_to_name(result));
    }
}

void record_command(const char* command) {
    const esp_err_t result = DeviceStorage::append_event("command", command);
    if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Cannot log offline command: %s", esp_err_to_name(result));
    }
}

void show_reply(const DeviceGames::Reply& reply, bool display_text = false) {
    if (reply.sound != nullptr) {
        const esp_err_t sound_result = AudioI2S::queue_sound_effect(reply.sound);
        if (sound_result != ESP_OK) {
            ESP_LOGW(TAG, "Cannot play local response sound: %s", esp_err_to_name(sound_result));
        }
    }
    if (display_text && reply.speech[0] != '\0') {
        const esp_err_t display_result = DeviceDisplay::set_dashboard(
            "offline", "BUDDY", reply.speech, nullptr, 0, 0, 0, 0, 0, 0, "🙂");
        if (display_result != ESP_OK) {
            ESP_LOGW(TAG, "Cannot show local reply: %s", esp_err_to_name(display_result));
        }
    }
    if (reply.speech[0] != '\0') {
        add_prompt("reply.wav");
    }
}

void extract_payload(const char* recognized, const char* prefix, char* output, size_t capacity) {
    if (recognized == nullptr || prefix == nullptr || output == nullptr || capacity == 0) {
        return;
    }
    output[0] = '\0';
    const size_t prefix_length = std::strlen(prefix);
    const char* match = std::strstr(recognized, prefix);
    if (match == nullptr) {
        return;
    }
    match += prefix_length;
    while (*match == ' ') ++match;
    std::snprintf(output, capacity, "%s", match);
}

void append_local_item(esp_err_t (*append)(const char*), const char* command,
                       const char* recognized, const char* prefix,
                       DeviceGames::Reply& reply) {
    char payload[128]{};
    extract_payload(recognized, prefix, payload, sizeof(payload));
    if (payload[0] == '\0') {
        std::snprintf(reply.speech, sizeof(reply.speech),
                      "Say %s followed by a keyword from your SD knowledge index.", command);
        reply.sound = "error";
        reply.handled = true;
        return;
    }
    const esp_err_t result = append(payload);
    if (result != ESP_OK) {
        ESP_LOGW(TAG, "Cannot save local %s: %s", command, esp_err_to_name(result));
        std::snprintf(reply.speech, sizeof(reply.speech),
                      "I could not save that %s to the SD card.", command);
        reply.sound = "error";
        reply.handled = true;
        return;
    }
    std::snprintf(reply.speech, sizeof(reply.speech), "Saved %s: %s.", command, payload);
    reply.sound = "success";
    reply.handled = true;
}

void handle_command(const esp_mn_results_t* results) {
    if (results == nullptr || results->num <= 0) {
        return;
    }
    const int command = results->command_id[0];
    const char* recognized = results->raw_string[0] != '\0'
        ? results->raw_string
        : results->string;
    char normalized[256]{};
    for (size_t index = 0; recognized[index] != '\0' && index + 1 < sizeof(normalized); ++index) {
        normalized[index] = static_cast<char>(std::tolower(static_cast<unsigned char>(recognized[index])));
    }
    if (online_session_active.load() && command != CMD_SLEEP) {
        return;
    }
    record_command(normalized);

    if (command == CMD_ONLINE) {
        AudioI2S::clear_capture_queue();
        DeviceVoice::start_online_session();
        ESP_LOGI(TAG, "Backend conversation started by explicit request");
        DeviceGames::Reply reply{};
        std::snprintf(reply.speech, sizeof(reply.speech),
                      "Online help is ready. Keep talking, or say stop listening.");
        reply.sound = "online";
        reply.handled = true;
        show_reply(reply, true);
        return;
    }
    if (command == CMD_SLEEP) {
        AudioI2S::clear_capture_queue();
        DeviceVoice::end_online_session();
        sleep_requested.store(true);
        return;
    }

    DeviceGames::Reply reply{};
    switch (command) {
    case CMD_LIST_GAMES:
        DeviceGames::list(reply);
        break;
    case CMD_START_TTT:
        DeviceGames::start("tic tac toe", "normal", reply);
        break;
    case CMD_START_RPS:
        DeviceGames::start("rock paper scissors", "normal", reply);
        break;
    case CMD_START_NUMBER:
        DeviceGames::start("number guessing", "normal", reply);
        break;
    case CMD_START_TRIVIA:
        DeviceGames::start("trivia", "normal", reply);
        break;
    case CMD_START_HANGMAN:
        DeviceGames::start("hangman", "normal", reply);
        break;
    case CMD_START_WORD:
        DeviceGames::start("word association", "normal", reply);
        break;
    case CMD_START_SUDOKU:
        DeviceGames::start("sudoku", "normal", reply);
        break;
    case CMD_START_DICE:
        DeviceGames::start("dice", "normal", reply);
        break;
    case CMD_START_ROULETTE:
        DeviceGames::start("roulette", "normal", reply);
        break;
    case CMD_START_SYMBOLS:
        DeviceGames::start("symbols", "normal", reply);
        break;
    case CMD_STOP_GAME:
        DeviceGames::stop(reply);
        break;
    case CMD_MINER_START: {
        const esp_err_t result = DeviceMiner::start();
        if (result == ESP_OK) {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          "Bitcoin mining start requested. Say miner status to check the pool connection.");
            reply.sound = "success";
        } else {
            if (result != ESP_ERR_INVALID_STATE)
                ESP_LOGE(TAG, "Cannot start Bitcoin miner: %s", esp_err_to_name(result));
            std::snprintf(reply.speech, sizeof(reply.speech),
                          "The miner is not ready. Configure the pool and payout address on the device dashboard first.");
            reply.sound = "error";
        }
        reply.handled = true;
        break;
    }
    case CMD_MINER_STOP: {
        const esp_err_t result = DeviceMiner::stop();
        if (result == ESP_OK) {
            std::snprintf(reply.speech, sizeof(reply.speech), "Bitcoin mining stopped.");
            reply.sound = "success";
        } else {
            ESP_LOGE(TAG, "Cannot stop Bitcoin miner: %s", esp_err_to_name(result));
            std::snprintf(reply.speech, sizeof(reply.speech), "The Bitcoin miner is not initialized.");
            reply.sound = "error";
        }
        reply.handled = true;
        break;
    }
    case CMD_MINER_STATUS: {
        DeviceMiner::handle_control("status");
        const DeviceMiner::Status status = DeviceMiner::status();
        if (!status.configured) {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          "The Bitcoin miner is not configured. Open the device dashboard to set a pool and payout address.");
        } else {
            const char* pool_state = status.authorized ? "authorized" :
                                     status.connected ? "connected but not authorized" : "disconnected";
            std::snprintf(reply.speech, sizeof(reply.speech),
                          "The miner is %s and the pool is %s. Hash rate is %.1f kilohashes per second. "
                          "%lu shares accepted out of %lu submitted.",
                          status.running ? "running" : "stopped",
                          pool_state,
                          status.hashrate_khs,
                          static_cast<unsigned long>(status.shares_accepted),
                          static_cast<unsigned long>(status.shares_submitted));
        }
        reply.sound = "success";
        reply.handled = true;
        break;
    }
    case CMD_RESTART_GAME:
        DeviceGames::input("play again", reply);
        break;
    case CMD_ROCK:
        DeviceGames::input("rock", reply);
        break;
    case CMD_PAPER:
        DeviceGames::input("paper", reply);
        break;
    case CMD_SCISSORS:
        DeviceGames::input("scissors", reply);
        break;
    case CMD_TRIVIA_A:
    case CMD_TRIVIA_B:
    case CMD_TRIVIA_C:
    case CMD_TRIVIA_D: {
        char answer[16]{};
        std::snprintf(answer, sizeof(answer), "answer %c", 'a' + command - CMD_TRIVIA_A);
        DeviceGames::input(answer, reply);
        break;
    }
    case CMD_SEARCH_KB: {
        char query[96]{};
        extract_payload(normalized, "search for", query, sizeof(query));
        if (query[0] == '\0') extract_payload(normalized, "look up", query, sizeof(query));
        if (query[0] == '\0') extract_payload(normalized, "search knowledge", query, sizeof(query));
        char answer[192]{};
        const esp_err_t search_result = DeviceStorage::search_knowledge(query, answer, sizeof(answer));
        if (search_result == ESP_OK) {
            std::snprintf(reply.speech, sizeof(reply.speech), "%s", answer);
            reply.sound = "success";
        } else {
            std::snprintf(reply.speech, sizeof(reply.speech), "I could not find that in the SD knowledge base.");
            reply.sound = "error";
            if (search_result != ESP_ERR_NOT_FOUND) {
                ESP_LOGW(TAG, "SD knowledge search failed: %s", esp_err_to_name(search_result));
            }
        }
        reply.handled = true;
        break;
    }
    case CMD_ADD_NOTE:
        if (std::strstr(normalized, "take a note about") == nullptr) {
            append_local_item(DeviceStorage::append_note, "note", normalized, "remember", reply);
        } else {
            append_local_item(DeviceStorage::append_note, "note", normalized, "take a note about", reply);
        }
        break;
    case CMD_ADD_TODO:
        if (std::strstr(normalized, "add a task about") == nullptr) {
            append_local_item(DeviceStorage::append_todo, "task", normalized, "add a todo", reply);
        } else {
            append_local_item(DeviceStorage::append_todo, "task", normalized, "add a task about", reply);
        }
        break;
    case CMD_ADD_SCHEDULE:
        append_local_item(DeviceStorage::append_schedule, "schedule item", normalized, "schedule", reply);
        break;
    default:
        if (command >= CMD_SUDOKU_CELL && command < CMD_SUDOKU_CELL + 81) {
            const int cell = command - CMD_SUDOKU_CELL;
            char cell_command[48]{};
            std::snprintf(
                cell_command, sizeof(cell_command), "row %s column %s",
                SUDOKU_NUMBERS[cell / 9], SUDOKU_NUMBERS[cell % 9]);
            DeviceGames::input(cell_command, reply);
        } else if (DeviceGames::active()) {
            if (command >= CMD_HANGMAN_A && command < CMD_HANGMAN_A + 26) {
                char letter[16]{};
                std::snprintf(letter, sizeof(letter), "letter %c", 'a' + command - CMD_HANGMAN_A);
                DeviceGames::input(letter, reply);
            } else {
                DeviceGames::input(recognized, reply);
            }
        } else {
            reply.handled = false;
        }
        break;
    }

    if (reply.handled) {
        show_reply(reply, command == CMD_SEARCH_KB || command == CMD_ADD_NOTE ||
                          command == CMD_ADD_TODO || command == CMD_ADD_SCHEDULE);
    } else {
        const esp_err_t sound_result = AudioI2S::queue_sound_effect("error");
        if (sound_result != ESP_OK) {
            ESP_LOGW(TAG, "Cannot play unhandled-command tone: %s", esp_err_to_name(sound_result));
        }
    }
}

void fetch_task(void*) {
    std::array<int16_t, MAX_MN_FRAME_SAMPLES> mn_frame{};
    size_t mn_buffered = 0;
    const int mn_chunk = multinet_handle->get_samp_chunksize(multinet_data);
    if (mn_chunk <= 0 || static_cast<size_t>(mn_chunk) > mn_frame.size()) {
        ESP_LOGE(TAG, "Unsupported MultiNet input frame size: %d", mn_chunk);
        recognition_ready.store(false);
        vTaskDelete(nullptr);
        return;
    }
    bool session_active = false;
    int64_t last_activity_us = 0;
    while (true) {
        afe_fetch_result_t* result = afe_handle->fetch_with_delay(afe_data, pdMS_TO_TICKS(100));
        if (result == nullptr || result->ret_value == ESP_FAIL) {
            continue;
        }
        if (!DeviceStorage::available()) {
            if (session_active) {
                session_active = false;
                mn_buffered = 0;
                multinet_handle->clean(multinet_data);
                set_listening_display(false);
            }
            continue;
        }
        if (!session_active && result->wakeup_state == WAKENET_DETECTED &&
            !AudioI2S::playback_active()) {
            session_active = true;
            last_activity_us = esp_timer_get_time();
            mn_buffered = 0;
            multinet_handle->clean(multinet_data);
            set_listening_display(true);
            const esp_err_t wake_result = AudioI2S::queue_sound_effect("wake");
            if (wake_result != ESP_OK) {
                ESP_LOGW(TAG, "Cannot play wake tone: %s", esp_err_to_name(wake_result));
            }
            add_prompt("wake.wav");
            ESP_LOGI(TAG, "Wake word detected; offline voice session started");
        }
        if (!session_active) {
            continue;
        }
        if (result->vad_state == VAD_SPEECH) {
            last_activity_us = esp_timer_get_time();
        }
        const int64_t now = esp_timer_get_time();
        if (now - last_activity_us >= SESSION_TIMEOUT_US) {
            session_active = false;
            mn_buffered = 0;
            multinet_handle->clean(multinet_data);
            set_listening_display(false);
            ESP_LOGI(TAG, "Offline voice session timed out");
            continue;
        }
        if (result->data == nullptr || result->data_size <= 0 ||
            result->data_size % static_cast<int>(sizeof(int16_t)) != 0) {
            continue;
        }
        const size_t result_samples = static_cast<size_t>(result->data_size) / sizeof(int16_t);
        size_t result_offset = 0;
        while (result_offset < result_samples) {
            const size_t copy_count = std::min(
                static_cast<size_t>(mn_chunk) - mn_buffered,
                result_samples - result_offset);
            std::memcpy(mn_frame.data() + mn_buffered, result->data + result_offset,
                        copy_count * sizeof(mn_frame[0]));
            mn_buffered += copy_count;
            result_offset += copy_count;
            if (mn_buffered == static_cast<size_t>(mn_chunk)) {
                const esp_mn_state_t state = multinet_handle->detect(multinet_data, mn_frame.data());
                mn_buffered = 0;
                if (state == ESP_MN_STATE_DETECTED) {
                    last_activity_us = esp_timer_get_time();
                    const esp_mn_results_t* recognized = multinet_handle->get_results(multinet_data);
                    if (recognized != nullptr && recognized->num > 0) {
                        const esp_err_t display_result = DeviceDisplay::set_state("thinking");
                        if (display_result != ESP_OK) {
                            ESP_LOGW(TAG, "Cannot show local thinking state: %s",
                                     esp_err_to_name(display_result));
                        }
                        handle_command(recognized);
                        if (sleep_requested.exchange(false)) {
                            session_active = false;
                            mn_buffered = 0;
                            multinet_handle->clean(multinet_data);
                            set_listening_display(false);
                            continue;
                        }
                        set_listening_display(true);
                    }
                    multinet_handle->clean(multinet_data);
                } else if (state == ESP_MN_STATE_TIMEOUT) {
                    multinet_handle->clean(multinet_data);
                }
            }
        }
    }
}

void model_wait_task(void*) {
    while (!recognition_ready.load()) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        if (recognition_ready.load() || !DeviceStorage::speech_models_ready()) {
            continue;
        }
        const esp_err_t result = initialize_recognition();
        if (result != ESP_OK) {
            ESP_LOGE(TAG, "Offline voice initialization after card insertion failed: %s",
                     esp_err_to_name(result));
        }
        break;
    }
    model_waiter_created.store(false);
    vTaskDelete(nullptr);
}

esp_err_t initialize_recognition() {
    if (recognition_ready.load()) {
        return ESP_OK;
    }
    if (!DeviceStorage::speech_models_ready()) {
        return ESP_ERR_NOT_FOUND;
    }
    srmodel_list_t* models = esp_srmodel_init("/sd/models");
    if (models == nullptr) {
        ESP_LOGE(TAG, "Cannot initialize ESP-SR models from microSD");
        return ESP_FAIL;
    }
    char* wake_model = esp_srmodel_filter(models, ESP_WN_PREFIX, "wn10_en_heybuddy");
    char* command_model = esp_srmodel_filter(models, ESP_MN_PREFIX, "mn7_en");
    if (wake_model == nullptr || command_model == nullptr) {
        ESP_LOGE(TAG, "Required Hey Buddy WakeNet10 or English MultiNet7 model is missing");
        return ESP_ERR_NOT_FOUND;
    }

    afe_config_t* config = afe_config_init("M", models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
    if (config == nullptr) {
        ESP_LOGE(TAG, "Cannot allocate ESP-SR AFE configuration");
        return ESP_ERR_NO_MEM;
    }
    config->wakenet_init = true;
    config->wakenet_model_name = wake_model;
    config->wakenet_mode = DET_MODE_90;
    config->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
    config->afe_linear_gain = 1.0f;
    afe_handle = esp_afe_handle_from_config(config);
    if (afe_handle == nullptr) {
        afe_config_free(config);
        ESP_LOGE(TAG, "No AFE implementation is available for this target");
        return ESP_ERR_NOT_SUPPORTED;
    }
    afe_data = afe_handle->create_from_config(config);
    afe_config_free(config);
    if (afe_data == nullptr) {
        ESP_LOGE(TAG, "Cannot create ESP-SR AFE instance");
        return ESP_ERR_NO_MEM;
    }

    multinet_handle = esp_mn_handle_from_name(command_model);
    if (multinet_handle == nullptr) {
        ESP_LOGE(TAG, "No MultiNet implementation for model '%s'", command_model);
        return ESP_ERR_NOT_SUPPORTED;
    }
    multinet_data = multinet_handle->create(command_model, 25000);
    if (multinet_data == nullptr) {
        ESP_LOGE(TAG, "Cannot create English MultiNet recognizer");
        return ESP_ERR_NO_MEM;
    }
    if (AudioI2S::local_capture_queue() == nullptr) {
        ESP_LOGE(TAG, "Offline microphone queue is unavailable");
        return ESP_ERR_NO_MEM;
    }
    const int afe_chunk = afe_handle->get_feed_chunksize(afe_data);
    const int afe_channels = afe_handle->get_feed_channel_num(afe_data);
    const int mn_chunk = multinet_handle->get_samp_chunksize(multinet_data);
    if (afe_chunk <= 0 || static_cast<size_t>(afe_chunk) > MAX_AFE_FRAME_SAMPLES ||
        afe_channels != 1 || mn_chunk <= 0 ||
        static_cast<size_t>(mn_chunk) > MAX_MN_FRAME_SAMPLES) {
        ESP_LOGE(TAG, "Unsupported recognizer frame dimensions (AFE=%d/%d, MultiNet=%d)",
                 afe_chunk, afe_channels, mn_chunk);
        return ESP_ERR_INVALID_SIZE;
    }
    const esp_err_t grammar_result = register_commands();
    if (grammar_result != ESP_OK) {
        return grammar_result;
    }

    prompt_queue = xQueueCreate(4, PROMPT_FILENAME_LENGTH);
    if (prompt_queue == nullptr ||
        xTaskCreate(prompt_task, "voice_prompt", 4096, nullptr, 4, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Cannot create offline prompt worker");
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(feed_task, "voice_feed", 6144, nullptr, 6, nullptr) != pdPASS ||
        xTaskCreate(fetch_task, "voice_fetch", 8192, nullptr, 6, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Cannot create offline recognition tasks");
        return ESP_ERR_NO_MEM;
    }
    const esp_err_t capture_result = AudioI2S::set_local_capture_enabled(true);
    if (capture_result != ESP_OK) {
        ESP_LOGE(TAG, "Cannot enable offline microphone capture: %s", esp_err_to_name(capture_result));
        return capture_result;
    }
    recognition_ready.store(true);
    afe_handle->print_pipeline(afe_data);
    ESP_LOGI(TAG, "Offline voice ready (wake=%s, commands=%s)", wake_model, command_model);
    return ESP_OK;
}

} // namespace

namespace DeviceVoice {

esp_err_t start() {
    if (!DeviceStorage::speech_models_ready()) {
        ESP_LOGI(TAG, "Offline speech models are not installed; backend microphone mode remains enabled");
        bool expected = false;
        if (model_waiter_created.compare_exchange_strong(expected, true) &&
            xTaskCreate(model_wait_task, "voice_model_wait", 4096, nullptr, 4, nullptr) != pdPASS) {
            model_waiter_created.store(false);
            ESP_LOGE(TAG, "Cannot create offline model insertion watcher");
            return ESP_ERR_NO_MEM;
        }
        return ESP_ERR_NOT_FOUND;
    }
    return initialize_recognition();
}

bool offline_ready() {
    return recognition_ready.load();
}

bool should_forward_audio() {
    if (!recognition_ready.load() || !DeviceStorage::available()) {
        return true;
    }
    return esp_timer_get_time() < forward_until_us.load();
}

void start_online_session() {
    online_session_active.store(true);
    forward_until_us.store(esp_timer_get_time() + ONLINE_WINDOW_US);
}

void refresh_online_session() {
    const int64_t now = esp_timer_get_time();
    int64_t deadline = forward_until_us.load();
    while (deadline > now &&
           !forward_until_us.compare_exchange_weak(deadline, now + ONLINE_WINDOW_US)) {
    }
}

void end_online_session() {
    online_session_active.store(false);
    forward_until_us.store(0);
}

} // namespace DeviceVoice
