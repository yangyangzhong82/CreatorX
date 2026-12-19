#pragma once

#include "core/region/CuboidSelection.h"
#include "edit/ChangeSet.h"
#include "edit/Clipboard.h"
#include "edit/PasteOptions.h"
#include "input/BrushTools.h"

#include "mc/platform/UUID.h"

#include <chrono>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

class Player;

namespace creatorx {

inline constexpr int minHudIdleSeconds = 5;
inline constexpr int maxHudIdleSeconds = 60;
inline constexpr int defaultHudIdleSeconds = 15;

struct WandClick {
    core::Vec3i                           position;
    int                                   dimension;
    std::chrono::steady_clock::time_point time;
};

struct TransformOptions {
    bool flip{};
    size_t axis{};
    std::string y = "90", x = "0", z = "0";
};

struct PreviewAdjustment {
    core::Vec3i offset{};
    int rotation{};
};

struct MenuPreferences {
    size_t fillShape{};
    std::string fillPattern;
    bool instantFill{};
    PasteOptions paste{true, false, true, true, false, {}};
    bool placeSkipAir = true;
    bool placeEntities{};
    TransformOptions transform;
    std::optional<PreviewAdjustment> lastAdjustment;
    std::deque<std::string> recentSchematics;
    std::deque<std::string> favoriteSchematics;
};

struct PlayerSession {
    MenuPreferences menu;
    std::string world;
    int                                    dimension{};
    core::CuboidSelection                  cuboid;
    bool                                   wandEnabled = true;
    bool                                   remoteWand = false;
    bool                                   showOutline = true;
    bool                                   showHud = true;
    int                                    hudIdleSeconds = defaultHudIdleSeconds;
    std::chrono::steady_clock::time_point  lastHudActivity{};
    std::optional<bool>                    hudVisible;
    bool                                   brushHudVisible = false;
    std::optional<WandClick>               lastLeftClick;
    std::chrono::steady_clock::time_point  lastMenuOpen{};
    std::shared_ptr<edit::Clipboard const> clipboard;
    std::string                            clipboardNotice;
    edit::History                          history;
    std::optional<edit::Mask>               globalMask;
    std::string                             globalMaskText;
    std::deque<std::string>                recentPatterns; // 最近使用的图案，最新的在前
    std::deque<std::string>                recentMasks;
    std::unordered_map<std::string, BrushBinding> brushBindings;
    bool                                          brushBindingsRestored = false;
    std::chrono::steady_clock::time_point         lastBrushLeft{};
    std::chrono::steady_clock::time_point         lastBrushRight{};
    std::string                                   lastBrushItem;
    std::optional<core::Vec3i>                    lastBrushTarget;
    std::string                                   syncedBrushItem;
};

// 记入最近使用列表：去重、置顶，最多保留 10 条。
void rememberRecent(std::deque<std::string>& list, std::string_view text);

PlayerSession& getSession(Player const& player);
PlayerSession& getSession(mce::UUID const& uuid);
PlayerSession* findSession(mce::UUID const& uuid);
bool           hasSessions();
void saveSession(mce::UUID const& uuid);
void closeSession(mce::UUID const& uuid);
void saveClipboard(mce::UUID const& uuid);

// 玩家退出时取消其发起的任务；被其他玩家操作的历史保留至任务结束。
void enableSessions();
void disableSessions();

} // namespace creatorx
