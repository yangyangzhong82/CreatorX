#pragma once

#include "command/Feedback.h"
#include "core/region/Box.h"
#include "core/region/CuboidSelection.h"
#include "edit/Pattern.h"
#include "edit/PasteOptions.h"

#include <optional>
#include <string_view>
#include <memory>
#include <functional>

class Player;
namespace creatorx::exec { class Job; }
namespace creatorx::edit { struct Clipboard; }

namespace creatorx {

// 以下操作供命令与表单共用。返回 true 表示任务已提交或已弹出确认窗口。
bool regionEdit(
    Player&                         player,
    Feedback const&                 output,
    core::BoxShape                  shape,
    std::string_view                pattern,
    std::optional<std::string_view> mask
);
bool setSelectionBiome(Player& player, Feedback const& output, std::string biome);
bool setGlobalMask(Player& player, Feedback const& output, std::string_view text);
bool replaceBlocks(Player& player, Feedback const& output, std::string_view text);
bool copySelection(Player& player, Feedback const& output, bool cut, std::optional<std::string_view> pattern, std::optional<std::string_view> mask = {}, bool includeEntities = false);
bool pasteClipboard(Player& player, Feedback const& output, PasteOptions options);
bool placeStructure(
    Player& player, Feedback const& output, std::shared_ptr<edit::Clipboard const> clipboard,
    core::Vec3i min, bool skipAir, bool entities
);
bool confirmPastePreview(Player& player, Feedback const& output);
bool pasteClipboardAtBrush(
    Player& player, Feedback const& output, core::Vec3i target, bool skipAir, bool original, std::optional<edit::Mask> mask,
    std::function<void(Player&)> onSubmitted
);
enum class PreviewReference { current, initial };
bool adjustPastePreview(
    Player& player, Feedback const& output, core::Vec3i offset, int rotation,
    PreviewReference reference = PreviewReference::current
);
bool runHistory(Player& player, Feedback const& output, bool undo, int times, std::string_view target = {});
void cancelPlayerJob(Player& player, Feedback const& output);
void clearClipboard(Player& player, Feedback const& output);
void clearHistory(Player& player, Feedback const& output);
bool reloadConfiguration(Feedback const& output);
bool rotateClipboard(Player& player, Feedback const& output, int y, int x = 0, int z = 0);
bool flipClipboard(Player& player, Feedback const& output, core::Direction direction);

void enableEditCommands();
void disableEditCommands();
bool submitEditJob(Player& player, Feedback const& output, std::unique_ptr<exec::Job> job, std::uint64_t changes, std::function<void(Player&)> onSubmitted = {});

} // namespace creatorx
