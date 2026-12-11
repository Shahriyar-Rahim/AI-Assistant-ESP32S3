#include "device_voice.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "audio_i2s.h"
#include "device_display.h"
#include "device_games.h"
#include "device_schedule.h"
#include "device_storage.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "esp_timer.h"
#include "esp_vad.h"
#include "esp_wn_models.h"
#include "model_path.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"

namespace {

constexpr char TAG[] = "device_voice";
constexpr int64_t SESSION_TIMEOUT_US = 25LL * 1000 * 1000;
constexpr int64_t ONLINE_WINDOW_US = 60LL * 1000 * 1000;
constexpr size_t MAX_AFE_FRAME_SAMPLES = 1024;
constexpr size_t MAX_MN_FRAME_SAMPLES = 1024;
constexpr size_t MAX_KNOWLEDGE_TERMS = 17;
constexpr size_t PROMPT_FILENAME_LENGTH = 32;
constexpr int64_t VALID_TIME_FLOOR = 1'700'000'000;
constexpr size_t MIN_SR_DMA_FREE_BYTES = 24 * 1024;
constexpr size_t MIN_SR_DMA_LARGEST_BLOCK_BYTES = 12 * 1024;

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
    CMD_TIME,
    CMD_DATE,
    CMD_JOKE,
    CMD_LIST_TODOS,
    CMD_LIST_NOTES,
    CMD_LIST_SCHEDULE,
    CMD_SET_TIMER,
    CMD_SET_REMINDER,
    CMD_SET_ALARM,
    CMD_STORAGE_STATUS,
    CMD_LIST_USB,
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
    CMD_UNIT_SECONDS = 400,
    CMD_UNIT_MINUTES,
    CMD_UNIT_HOURS,
    CMD_AM,
    CMD_PM,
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
    {CMD_START_TTT, "play tic tac toe"},
    {CMD_STOP_GAME, "exit the game"},
    {CMD_STOP_GAME, "close the game"},
    {CMD_START_RPS, "play rock paper scissors"},
    {CMD_START_NUMBER, "play number guessing"},
    {CMD_START_TRIVIA, "play trivia"},
    {CMD_START_HANGMAN, "play hangman"},
    {CMD_START_WORD, "play word association"},
    {CMD_START_SUDOKU, "play sudoku"},
    {CMD_START_DICE, "play dice"},
    {CMD_START_ROULETTE, "play roulette"},
    {CMD_START_SYMBOLS, "play decision symbols"},
    {CMD_ONLINE, "ask online"},
    {CMD_SLEEP, "go to sleep"},
    {CMD_SLEEP, "stop listening"},
    {CMD_STOP_GAME, "quit the game"},
    {CMD_STOP_GAME, "stop"},
    {CMD_STOP_GAME, "stop game"},
    {CMD_RESTART_GAME, "play again"},
    {CMD_ADD_NOTE, "remember"},
    {CMD_ADD_NOTE, "take a note"},
    {CMD_ADD_TODO, "add a task"},
    {CMD_ADD_TODO, "add a todo"},
    {CMD_ADD_SCHEDULE, "schedule"},
    {CMD_SEARCH_KB, "search for"},
    {CMD_TIME, "what time is it"},
    {CMD_DATE, "what is the date"},
    {CMD_JOKE, "tell me a joke"},
    {CMD_LIST_TODOS, "list my tasks"},
    {CMD_STOP_GAME, "cancel the game"},
    {CMD_LIST_NOTES, "list my notes"},
    {CMD_LIST_SCHEDULE, "list my reminders"},
    {CMD_LIST_SCHEDULE, "list my alarms"},
    {CMD_LIST_SCHEDULE, "list timers"},
    {CMD_SET_TIMER, "set a timer"},
    {CMD_SET_REMINDER, "set a reminder"},
    {CMD_SET_ALARM, "set an alarm"},
    {CMD_STORAGE_STATUS, "check storage"},
    {CMD_LIST_USB, "list usb files"},
};

struct TodoPhrase {
    const char* text;
};

constexpr TodoPhrase TODO_PHRASES[] = {
    {"add todo buy milk"},
    {"add todo buy groceries"},
    {"add todo take medicine"},
    {"add todo call family"},
    {"add todo water plants"},
    {"add todo pay bills"},
    {"add todo clean room"},
    {"add todo do laundry"},
    {"add todo exercise"},
    {"add todo read a book"},
};

constexpr Phrase UNIT_PHRASES[] = {
    {CMD_UNIT_SECONDS, "second"},
    {CMD_UNIT_SECONDS, "seconds"},
    {CMD_UNIT_MINUTES, "minute"},
    {CMD_UNIT_MINUTES, "minutes"},
    {CMD_UNIT_HOURS, "hour"},
    {CMD_UNIT_HOURS, "hours"},
    {CMD_AM, "am"},
    {CMD_PM, "pm"},
};

constexpr Phrase GAME_INPUT_PHRASES[] = {
    {CMD_GAME_INPUT, "zero"},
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
    {CMD_GAME_INPUT, "skip"},
    {CMD_GAME_INPUT, "top right"},
    {CMD_GAME_INPUT, "middle left"},
    {CMD_GAME_INPUT, "middle"},
    {CMD_GAME_INPUT, "pass"},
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
    sizeof(TODO_PHRASES) / sizeof(TODO_PHRASES[0]) +
    sizeof(UNIT_PHRASES) / sizeof(UNIT_PHRASES[0]) +
    26 + 81 +         MAX_KNOWLEDGE_TERMS * 6;
static_assert(OFFLINE_COMMAND_COUNT <= ESP_MN_MAX_PHRASE_NUM,
              "Offline command grammar exceeds the MultiNet phrase limit");

enum class PendingAction : uint8_t {
    None,
    TimerValue,
    TimerUnit,
    ReminderValue,
    ReminderUnit,
    AlarmHour,
    AlarmMinute,
    AlarmMeridiem,
};

std::atomic_bool recognition_ready{false};
std::atomic_bool model_waiter_created{false};
std::atomic_bool retryable_model_memory_failure{false};
std::atomic_bool sleep_requested{false};
std::atomic_bool online_session_active{false};
std::atomic<int64_t> forward_until_us{0};
PendingAction pending_action = PendingAction::None;
uint32_t pending_value = 0;
int pending_alarm_hour = 0;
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
    for (const TodoPhrase& phrase : TODO_PHRASES) {
        ESP_RETURN_ON_ERROR(add_phrase(CMD_ADD_TODO, phrase.text), TAG,
                            "Cannot register common to-do command");
    }
    for (const Phrase& phrase : UNIT_PHRASES) {
        ESP_RETURN_ON_ERROR(add_phrase(phrase.id, phrase.text), TAG,
                            "Cannot register local time unit");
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
            {"add a task about", CMD_ADD_TODO},
            {"add todo", CMD_ADD_TODO},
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
        vTaskDeleteWithCaps(nullptr);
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
                       const char* recognized, const char* const* prefixes,
                       size_t prefix_count, DeviceGames::Reply& reply) {
    char payload[128]{};
    for (size_t index = 0; index < prefix_count && payload[0] == '\0'; ++index) {
        extract_payload(recognized, prefixes[index], payload, sizeof(payload));
    }
    if (payload[0] == '\0') {
        std::snprintf(reply.speech, sizeof(reply.speech),
                      "Say %s followed by a supported phrase, or use a saved SD keyword.", command);
        reply.sound = "error";
        reply.handled = true;
        return;
    }
    const esp_err_t result = append(payload);
    if (result != ESP_OK) {
        ESP_LOGW(TAG, "Cannot save local %s: %s", command, esp_err_to_name(result));
        std::snprintf(reply.speech, sizeof(reply.speech),
                      "I could not save that %s to local storage.", command);
        reply.sound = "error";
        reply.handled = true;
        return;
    }
    std::snprintf(reply.speech, sizeof(reply.speech), "Saved %s: %s.", command, payload);
    reply.sound = "success";
    reply.handled = true;
}

bool parse_spoken_number(const char* text, uint32_t* value) {
    if (text == nullptr || value == nullptr) return false;
    constexpr const char* small_numbers[] = {
        "zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine",
        "ten", "eleven", "twelve", "thirteen", "fourteen", "fifteen", "sixteen",
        "seventeen", "eighteen", "nineteen", "twenty",
    };
    for (uint32_t number = 0; number < sizeof(small_numbers) / sizeof(small_numbers[0]); ++number) {
        if (std::strcmp(text, small_numbers[number]) == 0) {
            *value = number;
            return true;
        }
    }
    constexpr struct {
        const char* word;
        uint32_t number;
    } tens[] = {
        {"thirty", 30}, {"forty", 40}, {"fifty", 50}, {"sixty", 60},
        {"seventy", 70}, {"eighty", 80}, {"ninety", 90}, {"one hundred", 100},
    };
    for (const auto& entry : tens) {
        if (std::strcmp(text, entry.word) == 0) {
            *value = entry.number;
            return true;
        }
    }
    return false;
}

void prompt_for_local_value(PendingAction action, const char* title, const char* detail) {
    pending_action = action;
    const esp_err_t sound_result = AudioI2S::queue_sound_effect("notification");
    if (sound_result != ESP_OK) {
        ESP_LOGW(TAG, "Cannot play local prompt tone: %s", esp_err_to_name(sound_result));
    }
    const esp_err_t display_result = DeviceDisplay::set_dashboard(
        "offline", title, detail, nullptr, 0, 0, 0, 0, 0, 0, "⏱️");
    if (display_result != ESP_OK) {
        ESP_LOGW(TAG, "Cannot display local prompt: %s", esp_err_to_name(display_result));
    }
}

void show_list(const char* title, const char* detail, char (*items)[64],
               size_t count, size_t total_count) {
    const char* display_items[6]{};
    for (size_t index = 0; index < count && index < 6; ++index) {
        display_items[index] = items[index];
    }
    if (total_count > count && count < 6) {
        std::snprintf(items[count], 64, "And %u more", static_cast<unsigned>(total_count - count));
        display_items[count] = items[count];
        ++count;
    }
    const esp_err_t sound_result = AudioI2S::queue_sound_effect("success");
    if (sound_result != ESP_OK) {
        ESP_LOGW(TAG, "Cannot play local list tone: %s", esp_err_to_name(sound_result));
    }
    const esp_err_t display_result = DeviceDisplay::set_dashboard(
        "offline", title, detail, display_items, count, 0, 0, 0, 0, 0, "📋");
    if (display_result != ESP_OK) {
        ESP_LOGW(TAG, "Cannot display local list: %s", esp_err_to_name(display_result));
    }
}

bool handle_pending_command(int command, const char* normalized) {
    if (pending_action == PendingAction::None) return false;

    if ((pending_action == PendingAction::TimerValue ||
         pending_action == PendingAction::ReminderValue ||
         pending_action == PendingAction::AlarmHour ||
         pending_action == PendingAction::AlarmMinute) &&
        command == CMD_GAME_INPUT) {
        uint32_t value = 0;
        const bool duration_value = pending_action == PendingAction::TimerValue ||
                                    pending_action == PendingAction::ReminderValue;
        const uint32_t maximum = pending_action == PendingAction::AlarmHour ? 12 :
            pending_action == PendingAction::AlarmMinute ? 59 : 100;
        if (!parse_spoken_number(normalized, &value) || value > maximum ||
            ((pending_action == PendingAction::AlarmHour || duration_value) && value == 0)) {
            pending_action = PendingAction::None;
            DeviceGames::Reply reply{};
            std::snprintf(reply.speech, sizeof(reply.speech), "That number is out of range.");
            reply.sound = "error";
            reply.handled = true;
            show_reply(reply, true);
            return true;
        }
        pending_value = value;
        if (pending_action == PendingAction::TimerValue) {
            pending_action = PendingAction::TimerUnit;
            prompt_for_local_value(
                pending_action, "TIMER",
                "Say a number: 1-20, 30, 40, 50, 60, 70, 80, 90, or 100.");
        } else if (pending_action == PendingAction::ReminderValue) {
            pending_action = PendingAction::ReminderUnit;
            prompt_for_local_value(
                pending_action, "REMINDER",
                "Say a number: 1-20, 30, 40, 50, 60, 70, 80, 90, or 100.");
        } else if (pending_action == PendingAction::AlarmHour) {
            pending_alarm_hour = static_cast<int>(value);
            pending_action = PendingAction::AlarmMinute;
            prompt_for_local_value(pending_action, "ALARM", "Say 0-20, 30, 40, or 50 minutes.");
        } else {
            pending_value = pending_alarm_hour * 100 + value;
            pending_action = PendingAction::AlarmMeridiem;
            prompt_for_local_value(pending_action, "ALARM", "Say AM or PM. Alarm times use UTC.");
        }
        return true;
    }

    if ((pending_action == PendingAction::TimerUnit ||
         pending_action == PendingAction::ReminderUnit) &&
        (command == CMD_UNIT_SECONDS || command == CMD_UNIT_MINUTES ||
         command == CMD_UNIT_HOURS)) {
        uint32_t multiplier = command == CMD_UNIT_SECONDS ? 1 :
            command == CMD_UNIT_MINUTES ? 60 : 3600;
        const bool reminder = pending_action == PendingAction::ReminderUnit;
        const uint32_t delay_seconds = pending_value * multiplier;
        bool persisted = false;
        const esp_err_t result = DeviceSchedule::add_after(
            reminder ? "Reminder" : "Timer", reminder ? "reminder" : "timer",
            delay_seconds, &persisted);
        pending_action = PendingAction::None;
        DeviceGames::Reply reply{};
        if (result != ESP_OK) {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          "I could not save that %s.", reminder ? "reminder" : "timer");
            reply.sound = "error";
        } else if (persisted) {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          "%s set for %lu %s.",
                          reminder ? "Reminder" : "Timer",
                          static_cast<unsigned long>(pending_value),
                          command == CMD_UNIT_SECONDS ? "seconds" :
                              command == CMD_UNIT_MINUTES ? "minutes" : "hours");
            reply.sound = "success";
        } else {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          "%s started, but will not survive a reboot until the clock is synced.",
                          reminder ? "Reminder" : "Timer");
            reply.sound = "notification";
        }
        reply.handled = true;
        show_reply(reply, true);
        return true;
    }

    if (pending_action == PendingAction::AlarmMeridiem &&
        (command == CMD_AM || command == CMD_PM)) {
        const int hour12 = static_cast<int>(pending_value / 100);
        const int minute = static_cast<int>(pending_value % 100);
        const int hour24 = (hour12 % 12) + (command == CMD_PM ? 12 : 0);
        const esp_err_t result = DeviceSchedule::add_alarm_utc(hour24, minute);
        pending_action = PendingAction::None;
        DeviceGames::Reply reply{};
        if (result == ESP_OK) {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          "Alarm set for %02d:%02d %s UTC.", hour12, minute,
                          command == CMD_PM ? "PM" : "AM");
            reply.sound = "success";
        } else {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          "I need a synchronized clock to save that alarm.");
            reply.sound = "error";
        }
        reply.handled = true;
        show_reply(reply, true);
        return true;
    }

    if (command == CMD_SLEEP) {
        pending_action = PendingAction::None;
        return false;
    }
    pending_action = PendingAction::None;
    return false;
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
        pending_action = PendingAction::None;
        sleep_requested.store(true);
        return;
    }

    if (handle_pending_command(command, normalized)) {
        return;
    }

    DeviceGames::Reply reply{};
    switch (command) {
    case CMD_LIST_GAMES:
        DeviceGames::list(reply);
        break;
    case CMD_TIME: {
        const time_t now = time(nullptr);
        if (now < VALID_TIME_FLOOR) {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          "The clock is not synchronized yet. Connect to Wi-Fi once to set it.");
            reply.sound = "error";
        } else {
            struct tm timeinfo{};
            char formatted[48]{};
            if (gmtime_r(&now, &timeinfo) == nullptr ||
                std::strftime(formatted, sizeof(formatted), "%H:%M UTC", &timeinfo) == 0) {
                std::snprintf(reply.speech, sizeof(reply.speech), "I could not read the clock.");
                reply.sound = "error";
            } else {
                std::snprintf(reply.speech, sizeof(reply.speech), "The time is %s.", formatted);
                reply.sound = "success";
            }
        }
        reply.handled = true;
        show_reply(reply, true);
        return;
    }
    case CMD_DATE: {
        const time_t now = time(nullptr);
        if (now < VALID_TIME_FLOOR) {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          "The date is unavailable until the clock is synchronized.");
            reply.sound = "error";
        } else {
            struct tm timeinfo{};
            char formatted[64]{};
            if (gmtime_r(&now, &timeinfo) == nullptr ||
                std::strftime(formatted, sizeof(formatted), "%A, %B %d, %Y UTC", &timeinfo) == 0) {
                std::snprintf(reply.speech, sizeof(reply.speech), "I could not read the date.");
                reply.sound = "error";
            } else {
                std::snprintf(reply.speech, sizeof(reply.speech), "Today is %s.", formatted);
                reply.sound = "success";
            }
        }
        reply.handled = true;
        show_reply(reply, true);
        return;
    }
    case CMD_JOKE: {
        constexpr const char* JOKES[] = {
            "Why did the computer go to the doctor? It had a virus.",
            "Why was the math book sad? It had too many problems.",
            "What do computers eat? Microchips.",
            "Why did the robot go on vacation? It needed to recharge.",
            "What is a computer's favorite snack? A byte.",
        };
        const size_t joke = esp_random() % (sizeof(JOKES) / sizeof(JOKES[0]));
        std::snprintf(reply.speech, sizeof(reply.speech), "%s", JOKES[joke]);
        reply.sound = "success";
        reply.handled = true;
        show_reply(reply, true);
        return;
    }
    case CMD_LIST_TODOS: {
        char items[6][64]{};
        size_t count = 0;
        size_t total_count = 0;
        const esp_err_t result = DeviceStorage::list_todos(items, 5, &count, &total_count);
        if (result == ESP_OK) {
            show_list("MY TASKS", "Saved offline tasks", items, count, total_count);
        } else {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          result == ESP_ERR_NOT_FOUND ? "You have no saved tasks." :
                              "I could not read your saved tasks.");
            reply.sound = result == ESP_ERR_NOT_FOUND ? "success" : "error";
            reply.handled = true;
            show_reply(reply, true);
            if (result != ESP_ERR_NOT_FOUND && result != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(TAG, "Cannot list local tasks: %s", esp_err_to_name(result));
            }
        }
        return;
    }
    case CMD_LIST_NOTES: {
        char items[6][64]{};
        size_t count = 0;
        size_t total_count = 0;
        const esp_err_t result = DeviceStorage::list_notes(items, 5, &count, &total_count);
        if (result == ESP_OK) {
            show_list("MY NOTES", "Saved offline notes", items, count, total_count);
        } else {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          result == ESP_ERR_NOT_FOUND ? "You have no saved notes." :
                              "I could not read your saved notes.");
            reply.sound = result == ESP_ERR_NOT_FOUND ? "success" : "error";
            reply.handled = true;
            show_reply(reply, true);
            if (result != ESP_ERR_NOT_FOUND && result != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(TAG, "Cannot list local notes: %s", esp_err_to_name(result));
            }
        }
        return;
    }
    case CMD_LIST_SCHEDULE: {
        char items[6][64]{};
        size_t count = 0;
        size_t total_count = 0;
        const esp_err_t result = DeviceSchedule::list(items, 5, &count, &total_count);
        if (result == ESP_OK) {
            show_list("REMINDERS", "Upcoming alarms, timers, and reminders", items,
                      count, total_count);
        } else {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          result == ESP_ERR_NOT_FOUND ? "You have no upcoming reminders." :
                              "I could not read the local schedule.");
            reply.sound = result == ESP_ERR_NOT_FOUND ? "success" : "error";
            reply.handled = true;
            show_reply(reply, true);
            if (result != ESP_ERR_NOT_FOUND && result != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(TAG, "Cannot list local schedule: %s", esp_err_to_name(result));
            }
        }
        return;
    }
    case CMD_STORAGE_STATUS: {
        const bool usb_ready = DeviceStorage::usb_msc_available();
        const bool sd_ready = DeviceStorage::sd_card_available();
        if (usb_ready && sd_ready) {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          "The USB drive and microSD card are both connected.");
        } else if (usb_ready) {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          "The USB drive is connected. The microSD card is not detected.");
        } else if (sd_ready) {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          "The microSD card is connected. The USB drive is not detected.");
        } else {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          "I cannot detect a USB drive or microSD card.");
        }
        reply.sound = usb_ready || sd_ready ? "success" : "error";
        reply.handled = true;
        show_reply(reply, true);
        return;
    }
    case CMD_LIST_USB: {
        DeviceStorage::SdDirectoryEntry entries[6]{};
        size_t count = 0;
        const esp_err_t result = DeviceStorage::list_usb_directory(
            "", entries, 5, &count);
        if (result == ESP_OK) {
            char items[6][64]{};
            for (size_t index = 0; index < count; ++index) {
                if (entries[index].is_directory) {
                    std::snprintf(items[index], sizeof(items[index]), "Folder: %.55s",
                                  entries[index].name);
                } else {
                    std::snprintf(items[index], sizeof(items[index]), "%.63s",
                                  entries[index].name);
                }
            }
            show_list("USB DRIVE", "Files at /usb", items, count, count);
        } else {
            std::snprintf(reply.speech, sizeof(reply.speech),
                          result == ESP_ERR_INVALID_STATE
                              ? "No USB drive is mounted."
                              : "I could not read the USB drive.");
            reply.sound = "error";
            reply.handled = true;
            show_reply(reply, true);
            if (result != ESP_ERR_INVALID_STATE && result != ESP_ERR_NOT_FOUND) {
                ESP_LOGW(TAG, "Cannot list USB drive: %s", esp_err_to_name(result));
            }
        }
        return;
    }
    case CMD_SET_TIMER:
        pending_value = 0;
        prompt_for_local_value(PendingAction::TimerValue, "TIMER",
                               "Say a number: 1-20, 30, 40, 50, 60, 70, 80, 90, or 100.");
        return;
    case CMD_SET_REMINDER:
        pending_value = 0;
        prompt_for_local_value(PendingAction::ReminderValue, "REMINDER",
                               "Say a number: 1-20, 30, 40, 50, 60, 70, 80, 90, or 100.");
        return;
    case CMD_SET_ALARM:
        pending_value = 0;
        pending_alarm_hour = 0;
        prompt_for_local_value(PendingAction::AlarmHour, "ALARM",
                               "Say the hour from one to twelve.");
        return;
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
            std::snprintf(reply.speech, sizeof(reply.speech),
                          "I could not find that in the local SD or USB knowledge base.");
            reply.sound = "error";
            if (search_result != ESP_ERR_NOT_FOUND) {
                ESP_LOGW(TAG, "SD knowledge search failed: %s", esp_err_to_name(search_result));
            }
        }
        reply.handled = true;
        break;
    }
    case CMD_ADD_NOTE: {
        constexpr const char* prefixes[] = {
            "take a note about", "add a note about", "remember", "take a note", "add a note",
        };
        append_local_item(DeviceStorage::append_note, "note", normalized, prefixes,
                          sizeof(prefixes) / sizeof(prefixes[0]), reply);
        break;
    }
    case CMD_ADD_TODO: {
        constexpr const char* prefixes[] = {
            "add a todo about", "add a task about", "add a todo", "add todo",
            "create a todo", "make a todo", "add a task", "create a task",
        };
        append_local_item(DeviceStorage::append_todo, "task", normalized, prefixes,
                          sizeof(prefixes) / sizeof(prefixes[0]), reply);
        break;
    }
    case CMD_ADD_SCHEDULE:
        {
            constexpr const char* prefixes[] = {"schedule"};
            append_local_item(DeviceStorage::append_schedule, "schedule item", normalized,
                              prefixes, sizeof(prefixes) / sizeof(prefixes[0]), reply);
        }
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
        vTaskDeleteWithCaps(nullptr);
        return;
    }
    bool session_active = false;
    bool command_speech_active = false;
    bool command_detected_in_speech = false;
    bool vad_cache_fed = false;
    int64_t last_activity_us = 0;
    int64_t last_command_speech_us = 0;
    std::array<int16_t, MAX_AFE_FRAME_SAMPLES> silence{};
    auto feed_recognizer = [&](const int16_t* samples, size_t sample_count) -> bool {
        size_t offset = 0;
        while (offset < sample_count && !command_detected_in_speech) {
            const size_t copy_count = std::min(
                static_cast<size_t>(mn_chunk) - mn_buffered,
                sample_count - offset);
            std::memcpy(mn_frame.data() + mn_buffered, samples + offset,
                        copy_count * sizeof(mn_frame[0]));
            mn_buffered += copy_count;
            offset += copy_count;
            if (mn_buffered != static_cast<size_t>(mn_chunk)) {
                continue;
            }
            const esp_mn_state_t state = multinet_handle->detect(multinet_data, mn_frame.data());
            mn_buffered = 0;
            if (state == ESP_MN_STATE_DETECTED) {
                const esp_mn_results_t* recognized = multinet_handle->get_results(multinet_data);
                if (recognized != nullptr && recognized->num > 0) {
                    const esp_err_t display_result = DeviceDisplay::set_state("thinking");
                    if (display_result != ESP_OK) {
                        ESP_LOGW(TAG, "Cannot show local thinking state: %s",
                                 esp_err_to_name(display_result));
                    }
                    handle_command(recognized);
                    command_detected_in_speech = true;
                    if (sleep_requested.exchange(false)) {
                        return false;
                    }
                    set_listening_display(true);
                }
                multinet_handle->clean(multinet_data);
            } else if (state == ESP_MN_STATE_TIMEOUT) {
                multinet_handle->clean(multinet_data);
            }
        }
        return true;
    };
    while (true) {
        afe_fetch_result_t* result = afe_handle->fetch_with_delay(afe_data, pdMS_TO_TICKS(100));
        if (result == nullptr || result->ret_value == ESP_FAIL) {
            continue;
        }
        if (!DeviceStorage::available()) {
            if (session_active) {
                session_active = false;
                mn_buffered = 0;
                command_speech_active = false;
                command_detected_in_speech = false;
                vad_cache_fed = false;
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
            command_speech_active = false;
            command_detected_in_speech = false;
            vad_cache_fed = false;
            pending_action = PendingAction::None;
            pending_value = 0;
            pending_alarm_hour = 0;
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
        const int64_t now = esp_timer_get_time();
        const bool speech = result->vad_state == VAD_SPEECH;
        if (speech) {
            last_activity_us = now;
            last_command_speech_us = now;
            command_speech_active = true;
        }
        if (now - last_activity_us >= SESSION_TIMEOUT_US) {
            session_active = false;
            mn_buffered = 0;
            command_speech_active = false;
            command_detected_in_speech = false;
            vad_cache_fed = false;
            pending_action = PendingAction::None;
            pending_value = 0;
            pending_alarm_hour = 0;
            multinet_handle->clean(multinet_data);
            set_listening_display(false);
            ESP_LOGI(TAG, "Offline voice session timed out");
            continue;
        }
        if (speech && !command_detected_in_speech) {
            if (!vad_cache_fed && result->vad_cache != nullptr && result->vad_cache_size > 0 &&
                result->vad_cache_size % static_cast<int>(sizeof(int16_t)) == 0 &&
                !feed_recognizer(
                    result->vad_cache,
                    static_cast<size_t>(result->vad_cache_size) / sizeof(int16_t))) {
                session_active = false;
                command_speech_active = false;
                command_detected_in_speech = false;
                vad_cache_fed = false;
                mn_buffered = 0;
                multinet_handle->clean(multinet_data);
                set_listening_display(false);
                continue;
            }
            if (result->vad_cache != nullptr && result->vad_cache_size > 0 &&
                result->vad_cache_size % static_cast<int>(sizeof(int16_t)) == 0) {
                vad_cache_fed = true;
            }
            if (result->data != nullptr && result->data_size > 0 &&
                result->data_size % static_cast<int>(sizeof(int16_t)) == 0 &&
                !command_detected_in_speech &&
                !feed_recognizer(
                    result->data,
                    static_cast<size_t>(result->data_size) / sizeof(int16_t))) {
                session_active = false;
                command_speech_active = false;
                command_detected_in_speech = false;
                vad_cache_fed = false;
                mn_buffered = 0;
                multinet_handle->clean(multinet_data);
                set_listening_display(false);
                continue;
            }
        } else if (!speech && command_speech_active && !command_detected_in_speech &&
                   result->data_size > 0 &&
                   result->data_size % static_cast<int>(sizeof(int16_t)) == 0) {
            size_t remaining = static_cast<size_t>(result->data_size) / sizeof(int16_t);
            while (remaining > 0) {
                const size_t count = std::min(remaining, silence.size());
                if (!feed_recognizer(silence.data(), count)) {
                    session_active = false;
                    command_speech_active = false;
                    command_detected_in_speech = false;
                    vad_cache_fed = false;
                    mn_buffered = 0;
                    multinet_handle->clean(multinet_data);
                    set_listening_display(false);
                    break;
                }
                remaining -= count;
            }
        }
        if (!speech && command_speech_active &&
            now - last_command_speech_us >= 1'000'000) {
            command_speech_active = false;
            command_detected_in_speech = false;
            vad_cache_fed = false;
            mn_buffered = 0;
            multinet_handle->clean(multinet_data);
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
            if (retryable_model_memory_failure.load()) {
                ESP_LOGW(TAG, "Waiting for internal DMA memory before loading offline speech models");
                continue;
            }
            ESP_LOGE(TAG, "Offline voice initialization after card insertion failed: %s",
                     esp_err_to_name(result));
        }
        break;
    }
    model_waiter_created.store(false);
    vTaskDeleteWithCaps(nullptr);
}

esp_err_t initialize_recognition() {
    retryable_model_memory_failure.store(false);
    if (recognition_ready.load()) {
        return ESP_OK;
    }
    if (!DeviceStorage::speech_models_ready()) {
        return ESP_ERR_NOT_FOUND;
    }
    const size_t dma_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    const size_t dma_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (dma_free < MIN_SR_DMA_FREE_BYTES || dma_largest < MIN_SR_DMA_LARGEST_BLOCK_BYTES) {
        retryable_model_memory_failure.store(true);
        ESP_LOGW(TAG, "Deferring ESP-SR startup: internal DMA heap free=%u largest=%u bytes",
                 static_cast<unsigned>(dma_free), static_cast<unsigned>(dma_largest));
        return ESP_ERR_NO_MEM;
    }
    char model_root[48]{};
    const esp_err_t root_result = DeviceStorage::speech_models_root(model_root, sizeof(model_root));
    if (root_result != ESP_OK) {
        ESP_LOGE(TAG, "Cannot locate offline speech models: %s", esp_err_to_name(root_result));
        return root_result;
    }
    srmodel_list_t* models = esp_srmodel_init(model_root);
    if (models == nullptr) {
        ESP_LOGE(TAG, "Cannot initialize ESP-SR models from %s", model_root);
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
    config->wakenet_init = false;
    config->wakenet_model_name = wake_model;
    config->wakenet_mode = DET_MODE_90;
    config->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
    config->afe_linear_gain = 1.0f;
    config->ns_init = true;
    config->afe_ns_mode = AFE_NS_MODE_WEBRTC;
    config->vad_min_speech_ms = 192;
    config->vad_min_noise_ms = 500;
    config->vad_delay_ms = 192;
    config->vad_energy_threshold = -56.0f;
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
    if (afe_handle->add_wakenet_model == nullptr ||
        afe_handle->add_wakenet_model(afe_data, wake_model) <= 0) {
        afe_handle->destroy(afe_data);
        afe_data = nullptr;
        ESP_LOGE(TAG, "AFE could not load required WakeNet model '%s'", wake_model);
        return ESP_ERR_NOT_FOUND;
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
        xTaskCreateWithCaps(prompt_task, "voice_prompt", 4096, nullptr, 4, nullptr,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "Cannot create offline prompt worker");
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreateWithCaps(feed_task, "voice_feed", 6144, nullptr, 6, nullptr,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS ||
        xTaskCreateWithCaps(fetch_task, "voice_fetch", 8192, nullptr, 6, nullptr,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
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
        ESP_LOGI(TAG,
                 "Offline speech model assets are incomplete or not installed; backend microphone mode remains enabled");
    } else {
        const esp_err_t result = initialize_recognition();
        if (result == ESP_OK) {
            return ESP_OK;
        }
        if (!retryable_model_memory_failure.load()) {
            return result;
        }
        ESP_LOGW(TAG, "Offline voice startup deferred until internal DMA memory is available");
    }
    {
        bool expected = false;
        if (model_waiter_created.compare_exchange_strong(expected, true) &&
            xTaskCreateWithCaps(model_wait_task, "voice_model_wait", 4096, nullptr, 4, nullptr,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            model_waiter_created.store(false);
            ESP_LOGE(TAG, "Cannot create offline model insertion watcher");
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_ERR_NOT_FOUND;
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
