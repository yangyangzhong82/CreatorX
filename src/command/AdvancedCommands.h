#pragma once
#include "command/Feedback.h"
#include <optional>
#include <string_view>
class Player;
namespace creatorx {
void executeAdvanced(
    Player& player, Feedback const& output, std::string_view operation, std::string_view arguments,
    std::optional<std::string_view> mask = {}
);
bool executeSchematic(
    Player& player, Feedback const& output, std::string_view action, std::string name,
    std::string format = "cxs", bool skipAir = false, bool entities = false, bool confirmed = false
);
void enableAdvancedCommands();
void disableAdvancedCommands();
}
