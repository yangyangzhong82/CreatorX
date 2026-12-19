#pragma once

#include "edit/Pattern.h"
#include "command/Feedback.h"

class ItemStack;
class Player;

namespace creatorx {

enum class BrushTool { sphere, cyl, smooth, clipboard, gravity, info, repl };
enum class BrushInput : unsigned char { right, left, held, grow, shrink };

constexpr bool isTool(BrushTool tool) { return tool == BrushTool::info || tool == BrushTool::repl; }
constexpr bool hasRadius(BrushTool tool) { return !isTool(tool) && tool != BrushTool::clipboard; }
constexpr bool handlesLeft(BrushTool tool) { return isTool(tool) || tool == BrushTool::sphere || tool == BrushTool::cyl; }

struct BrushBinding {
    BrushTool                    tool;
    std::optional<edit::Pattern> pattern;
    std::optional<edit::Mask>    mask;
    std::string                  patternText;
    std::string                  maskText;
    int                          radius     = 3;
    int                          height     = 1;
    int                          iterations = 1;
    int                          range      = 32;
    bool                         hollow     = false;
    bool                         centered   = false;
    bool                         skipAir    = false;
    bool                         original   = false;

    double shapeRadius() const { return radius + (tool == BrushTool::sphere || tool == BrushTool::cyl ? 0.5 : 0.0); }
};

void enableBrushTools();
void disableBrushTools();
std::string brushItemKey(ItemStack const& item);
std::string brushHud(Player const& player);
bool handleBrushClick(Player& player, ItemStack const& item, bool left, bool held = false);
void handleBrushInput(Player& player, BrushInput input, std::string_view itemKey);

// GUI and other non-command callers use the same parser as the command handlers.
void executeBrush(Player& player, Feedback const& output, std::string_view action, std::string_view arguments);
void executeTool(Player& player, Feedback const& output, std::string_view action, std::string_view arguments);
void executeBrushOption(Player& player, Feedback const& output, std::string_view option, std::string_view arguments);

} // namespace creatorx
