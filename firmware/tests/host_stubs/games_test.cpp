#include "device_games.h"
#include "device_display.h"
#include "nvs.h"
#include <cassert>
#include <cstdio>
#include <cstring>

static unsigned next_random = 0;
static bool sequence_random = false;
static unsigned sequence_value = 0;
uint32_t esp_random() { return sequence_random ? sequence_value++ : next_random; }
int64_t esp_timer_get_time() { return 1000000; }
const char *esp_err_to_name(esp_err_t) { return "error"; }
esp_err_t nvs_open(const char *, int, nvs_handle_t *) { return 1; }
esp_err_t nvs_get_blob(nvs_handle_t, const char *, void *, size_t *) { return 1; }
esp_err_t nvs_set_blob(nvs_handle_t, const char *, const void *, size_t) { return 1; }
esp_err_t nvs_commit(nvs_handle_t) { return 1; }
void nvs_close(nvs_handle_t) {}

namespace DeviceDisplay {
static GameView last_game_view{};
esp_err_t set_game_view(const GameView &view) {
    last_game_view = view;
    return ESP_OK;
}
esp_err_t clear_game_view() { return ESP_OK; }
esp_err_t set_state(const char *) { return ESP_OK; }
esp_err_t set_dashboard(const char *, const char *, const char *, const char *const *, size_t,
                        uint16_t, uint16_t, uint16_t, uint16_t, uint16_t, const char *, uint32_t) {
    return ESP_OK;
}
}

int main()
{
    DeviceGames::Reply reply{};
    next_random = 0;
    DeviceGames::start("dice", "normal", reply);
    assert(reply.active && !reply.finished && std::strstr(reply.speech, "rolled a 1"));
    next_random = 5;
    DeviceGames::input("roll again", reply);
    assert(reply.active && std::strstr(reply.speech, "rolled a 6"));
    DeviceGames::input("what time is it", reply);
    assert(!reply.handled && reply.active);
    DeviceGames::input("cancel timer", reply);
    assert(!reply.handled && reply.active);
    DeviceGames::stop(reply);
    assert(!reply.active && reply.outcome[0] == '\0');

    sequence_random = true;
    sequence_value = 0;
    DeviceGames::start("trivia", "normal", reply);
    sequence_random = false;
    assert(reply.active);
    DeviceGames::input("pass this question", reply);
    assert(reply.active && !reply.finished && std::strstr(reply.speech, "Question passed"));
    assert(std::strcmp(DeviceDisplay::last_game_view.title, "TRIVIA 2/5") == 0);
    DeviceGames::input("close the game", reply);
    assert(!reply.active);

    sequence_random = true;
    sequence_value = 0;
    DeviceGames::start("word_association", "normal", reply);
    sequence_random = false;
    DeviceGames::input("pass", reply);
    assert(reply.active && std::strstr(reply.speech, "Turn passed"));
    assert(std::strstr(DeviceDisplay::last_game_view.status, "TURN 2 OF"));
    DeviceGames::stop(reply);

    DeviceGames::start("roulette", "normal", reply);
    for (unsigned number = 0; number <= 36; ++number)
    {
        next_random = number;
        DeviceGames::input("spin", reply);
        const bool red = number != 0 && ((number <= 10 || (number >= 19 && number <= 28))
                                            ? number % 2 == 1 : number % 2 == 0);
        char expected[32];
        std::snprintf(expected, sizeof(expected), "on %u, %s", number,
                      number == 0 ? "green" : red ? "red" : "black");
        assert(reply.active && std::strstr(reply.speech, expected));
    }
    DeviceGames::start("symbols", "normal", reply);
    next_random = 5;
    DeviceGames::input("choose again", reply);
    assert(reply.active && std::strstr(reply.speech, "triangle"));
    DeviceGames::input("stop", reply);
    assert(!reply.active);

    sequence_random = true;
    sequence_value = 0;
    DeviceGames::start("sudoku", "normal", reply);
    sequence_random = false;
    assert(reply.active && !reply.finished && std::strcmp(reply.game, "sudoku") == 0);
    assert(DeviceDisplay::last_game_view.layout == DeviceDisplay::GameLayout::Sudoku);
    unsigned empty_cells = 0;
    int empty_cell = -1;
    for (int index = 0; index < 81; ++index)
    {
        const uint8_t value = DeviceDisplay::last_game_view.sudoku[index];
        empty_cells += value == 0 ? 1U : 0U;
        if (value == 0 && empty_cell < 0)
            empty_cell = index;
    }
    assert(empty_cells == 36);

    char cell_command[32];
    std::snprintf(cell_command, sizeof(cell_command), "row %d column %d",
                  empty_cell / 9 + 1, empty_cell % 9 + 1);
    DeviceGames::input(cell_command, reply);
    assert(std::strstr(reply.speech, "Selected row"));
    assert(DeviceDisplay::last_game_view.selected_cell == empty_cell);
    DeviceGames::input("ten", reply);
    assert(std::strstr(reply.speech, "number from one to nine"));
    assert(DeviceDisplay::last_game_view.selected_cell == empty_cell);
    static constexpr const char *number_words[] = {
        "zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine"};
    const unsigned expected_value = static_cast<unsigned>((empty_cell / 9 * 3 + empty_cell / 9 / 3 +
                                                           empty_cell % 9) % 9 + 1);
    DeviceGames::input(number_words[expected_value], reply);
    assert(DeviceDisplay::last_game_view.sudoku[empty_cell] == expected_value);
    assert(DeviceDisplay::last_game_view.selected_cell == -1);

    int next_empty_cell = -1;
    for (int index = 0; index < 81; ++index)
    {
        if (index != empty_cell && DeviceDisplay::last_game_view.sudoku[index] == 0)
        {
            next_empty_cell = index;
            break;
        }
    }
    assert(next_empty_cell >= 0);
    std::snprintf(cell_command, sizeof(cell_command), "row %d column %d",
                  next_empty_cell / 9 + 1, next_empty_cell % 9 + 1);
    DeviceGames::input(cell_command, reply);
    DeviceGames::input("clear cell", reply);
    assert(DeviceDisplay::last_game_view.sudoku[next_empty_cell] == 0);
    DeviceGames::stop(reply);
    assert(!reply.active);
}
