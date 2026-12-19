#include "I18n/Errors.h"
#include "command/EditCommands.h"
#include "command/CommandSupport.h"
#include "ll/api/event/player/PlayerJoinEvent.h"
#include "ll/api/event/player/PlayerDisconnectEvent.h"
#include "ll/api/event/world/ServerLevelTickEvent.h"

#include "command/SelectionCommands.h"
#include "edit/Jobs.h"
#include "edit/Biome.h"
#include "edit/Pattern.h"
#include "Config/ConfigManager.h"
#include "visual/PastePreview.h"
#include "visual/SelectionOutline.h"
#include "net/Enhancements.h"
#include "exec/JobScheduler.h"
#include "mod/Global.h"
#include "session/PlayerSession.h"
#include "ui/Menu.h"

#include "ll/api/command/CommandHandle.h"
#include "ll/api/command/CommandRegistrar.h"
#include "ll/api/event/EventBus.h"
#include "ll/api/event/command/ServerCommandRegisterEvent.h"
#include "ll/api/form/ModalForm.h"
#include "ll/api/service/Bedrock.h"
#include "mc/server/commands/CommandOrigin.h"
#include "mc/server/commands/CommandOutput.h"
#include "mc/server/commands/CommandRawText.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/Level.h"

#include <array>
#include <charconv>
#include <functional>
#include <limits>
#include <unordered_map>

namespace creatorx {

enum class CreatorXPlayer {};
using PlayerName = ll::command::SoftEnum<CreatorXPlayer>;
enum class CreatorXHelpTopic {};
using HelpTopic = ll::command::SoftEnum<CreatorXHelpTopic>;
enum class CreatorXBiomeId {};
using BiomeId = ll::command::SoftEnum<CreatorXBiomeId>;
struct BiomeParams { BiomeId biome; };

struct ReplaceParams {
    MaskId mask;
    BlockId pattern;
};

struct PlayerHistoryParams {
    ll::command::Optional<int> times;
    PlayerName player;
};

struct PatternParams {
    CommandRawText pattern;
};

struct OptionalPatternParams {
    ll::command::Optional<CommandRawText> pattern;
};

struct FlagsParams {
    ll::command::Optional<CommandRawText> flags;
};

struct HistoryParams {
    ll::command::Optional<CommandRawText> timesOrPlayer;
};

struct RotateParams {
    int quarterTurns;
    ll::command::Optional<int> x;
    ll::command::Optional<int> z;
};

struct FlipParams {
    ll::command::Optional<core::Direction> direction;
};
struct HelpParams { ll::command::Optional<HelpTopic> topic; };

enum class SimpleEditAction { cancel, clearclipboard, clearhistory, menu, reload, history, confirm };

struct PreviewAdjustParams {
    int x;
    int y;
    int z;
    ll::command::Optional<int> rotation;
};

struct SimpleEditParams {
    SimpleEditAction action;
};

namespace {

constexpr std::array<std::string_view, 16> commandNames{
    "setbiome",
    "gmask",
    "set",
    "replace",
    "walls",
    "faces",
    "outline",
    "copy",
    "cut",
    "paste",
    "undo",
    "redo",
    "help",
    "rotate",
    "flip",
    "pastepreview"
};
ll::event::ListenerPtr registerListener, joinListener, leaveListener, expiryListener;

using Clock = std::chrono::steady_clock;
constexpr auto confirmTimeout = std::chrono::seconds(60);
struct PendingEdit {
    std::uint64_t id;
    int dimension;
    Clock::time_point expires;
    std::unique_ptr<exec::Job> job;
    std::function<void(Player&)> onSubmitted;
};
std::unordered_map<mce::UUID, PendingEdit> pendingEdits;
std::uint64_t nextEditId = 0;

void confirmEdit(Player& player, Feedback const& output) {
    auto it = pendingEdits.find(player.getUuid());
    if (it == pendingEdits.end()) {
        if (getPastePreview(player)) confirmPastePreview(player, output);
        else output.error(tr("job.confirm_none"));
        return;
    }
    auto& pending = it->second;
    if (pending.dimension != int(player.getDimensionId()) || Clock::now() >= pending.expires
        || player.getCommandPermissionLevel() < CommandPermissionLevel::GameDirectors) {
        pendingEdits.erase(it);
        output.error(tr("job.confirm_expired"));
        return;
    }
    std::string error;
    if (!exec::canSubmit(player.getUuid(), error)) {
        output.error(error);
        return;
    }
    auto edit = std::move(pending);
    pendingEdits.erase(it);
    if (!exec::submitJob(player, std::move(edit.job), error)) {
        output.error(error);
        return;
    }
    if (edit.onSubmitted) edit.onSubmitted(player);
    output.success(tr("job.started_confirmed"));
}

// 表单和命令共用同一个待确认任务，提交成功才调用 onSubmitted。
bool startJob(
    Player&                       player,
    Feedback const&               output,
    std::unique_ptr<exec::Job>    job,
    std::uint64_t                 changes,
    std::function<void(Player&)> onSubmitted = {},
    bool confirmed = false
) {
    std::string error;
    if (!exec::canSubmit(player.getUuid(), error)) {
        output.error(error);
        return false;
    }
    if (changes > config.limits.maxChangesPerOperation) {
        output.error(tr("job.too_many_changes", changes, config.limits.maxChangesPerOperation));
        return false;
    }
    if (changes <= config.limits.confirmThreshold || confirmed) {
        if (!exec::submitJob(player, std::move(job), error)) {
            output.error(error);
            return false;
        }
        if (onSubmitted) onSubmitted(player);
        if (changes) output.success(tr("job.started", changes));
        return true;
    }

    if (cancelPastePreview(player)) output.success(tr("preview.cancelled"));
    auto id = ++nextEditId;
    auto inserted = pendingEdits.insert_or_assign(player.getUuid(), PendingEdit{
        id, int(player.getDimensionId()), Clock::now() + confirmTimeout, std::move(job), std::move(onSubmitted)
    });
    if (!inserted.second) output.success(tr("job.confirm_replaced"));
    ll::form::ModalForm form(
        std::string(tr("job.confirm_title")),
        tr("job.confirm_content", changes),
        std::string(tr("job.confirm_yes")),
        std::string(tr("job.confirm_no"))
    );
    form.sendTo(
        player,
        [id](Player& target, ll::form::ModalFormResult result, ll::form::FormCancelReason) {
            auto it = pendingEdits.find(target.getUuid());
            if (it == pendingEdits.end() || it->second.id != id) return;
            if (!result) {
                target.sendMessage(tr("job.confirm_pending"));
            } else if (*result == ll::form::ModalFormSelectedButton::Lower) {
                pendingEdits.erase(it);
                target.sendMessage(tr("job.confirm_declined"));
            } else {
                confirmEdit(target, Feedback(target));
            }
        }
    );
    output.success(tr("job.confirm_sent", changes, confirmTimeout.count()));
    return true;
}

bool submitHistory(Player* player, Feedback const& output, bool undo, int times, std::string_view target) {
    if (!player && target.empty()) {
        output.error(tr("history.console_target"));
        return false;
    }
    if (times < 1) {
        output.error(tr("history.bad_times"));
        return false;
    }
    auto requester = player ? std::optional{player->getUuid()} : std::nullopt;
    auto owner = requester;
    auto level = ll::service::getLevel();
    if (!level) {
        output.error(tr("job.no_dimension"));
        return false;
    }
    if (!target.empty()) {
        if (auto other = level->getPlayer(std::string(target))) owner = other->getUuid();
        else {
            auto parsed = mce::UUID::tryFromString(target);
            if (!parsed) {
                output.error(tr("history.player_missing"));
                return false;
            }
            owner = *parsed;
        }
    }
    std::string error;
    if (!exec::canSubmit(*owner, error) || (requester && requester != owner && !exec::canSubmit(*requester, error))) {
        output.error(error);
        return false;
    }
    auto& stack = getSession(*owner).history;
    auto sets = undo ? stack.popUndo(size_t(times)) : stack.popRedo(size_t(times));
    if (sets.empty()) {
        output.error(tr(undo ? "history.nothing_to_undo" : "history.nothing_to_redo"));
        return false;
    }
    auto job = edit::makeHistory(*owner, undo, std::move(sets), requester);
    if (!exec::submitJob(*owner, requester, std::move(job), error)) {
        output.error(error);
        return false;
    }
    output.success(tr(undo ? "history.undo_started" : "history.redo_started"));
    return true;
}

void runHistoryCommand(CommandOrigin const& origin, CommandOutput& output, bool undo, std::string_view text) {
    bool console = undo && isConsole(origin);
    auto* player = console ? nullptr : getCommandPlayer(origin, output);
    if (!console && !player) return;
    auto tokens = edit::splitTokens(text);
    if (tokens.empty()) {
        submitHistory(player, output, undo, 1, {});
        return;
    }
    int times = 1;
    auto first = tokens.front();
    auto [end, error] = std::from_chars(first.data(), first.data() + first.size(), times);
    // 只有完整的整数才是步数，玩家名和 UUID 也可能以数字开头。
    if (end == first.data() + first.size()) {
        if (error != std::errc{}) {
            output.error(tr("history.bad_times"));
            return;
        }
        tokens.erase(tokens.begin());
    } else {
        times = 1;
    }
    std::string_view target;
    bool suppliedEmptyTarget = false;
    if (!tokens.empty()) {
        auto begin = tokens.front().data();
        target = std::string_view(begin, tokens.back().data() + tokens.back().size() - begin);
        if (target.size() >= 2 && target.front() == '"' && target.back() == '"') {
            target = target.substr(1, target.size() - 2);
            suppliedEmptyTarget = target.empty();
        }
    }
    if (suppliedEmptyTarget) {
        output.error(tr("history.player_missing"));
        return;
    }
    submitHistory(player, output, undo, times, target);
}

bool isHandPattern(std::string_view text) { return text == "hand" || text == "offhand"; }

void runClipboardCommand(
    Player& player, Feedback const& output, std::string_view name, std::string_view text,
    std::optional<std::string_view> mask = {}
) {
    bool paste = name == "paste";
    bool cut = name == "cut";
    auto usage = paste ? "help.paste" : cut ? "help.cut" : "clipboard.copy_usage";
    auto args = parseFlags(text, paste ? "aospem" : "em", usage, output, mask);
    if (!args) return;
    if (!cut && !args->positional.empty()) {
        output.error(tr(usage));
        return;
    }
    if (paste) {
        PasteOptions options{args->has('a'), args->has('o'), args->has('s'), args->has('p'), args->has('e')};
        if (args->mask) options.mask = std::string(*args->mask);
        pasteClipboard(player, output, std::move(options));
    } else {
        auto pattern = args->join();
        copySelection(player, output, cut, pattern.empty() ? std::nullopt : std::optional<std::string_view>{pattern},
                      args->mask, args->has('e'));
    }
}

void executeSimpleEdit(SimpleEditAction action, CommandOrigin const& origin, CommandOutput& output) {
    if (action == SimpleEditAction::reload && isConsole(origin)) {
        reloadConfiguration(output);
        return;
    }
    auto* player = getCommandPlayer(origin, output);
    if (!player) return;
    switch (action) {
    case SimpleEditAction::cancel:
        cancelPlayerJob(*player, output);
        break;
    case SimpleEditAction::clearclipboard:
        clearClipboard(*player, output);
        break;
    case SimpleEditAction::clearhistory:
        clearHistory(*player, output);
        break;
    case SimpleEditAction::menu:
        ui::openMainMenu(*player);
        output.success(tr("menu.opened"));
        break;
    case SimpleEditAction::reload:
        reloadConfiguration(output);
        break;
    case SimpleEditAction::history:
        output.success(getSession(*player).history.describe());
        break;
    case SimpleEditAction::confirm:
        confirmEdit(*player, output);
        break;
    }
}

void registerEditCommand(ll::command::CommandHandle& handle, std::string_view name, bool subcommand) {
    using Origin = CommandOrigin const&;
    using Output = CommandOutput&;

    if (name == "setbiome") {
        subOverload<BiomeParams>(handle, name, subcommand).required("biome")
            .execute([](Origin origin, Output output, BiomeParams const& args) {
                auto* player = getCommandPlayer(origin, output);
                if (!player) return;
                setSelectionBiome(*player, output, args.biome);
            });
        return;
    }

    if (name == "gmask" || name == "replace" || name == "set" || name == "walls" || name == "faces" || name == "outline") {
        auto run = [name](Origin origin, Output output, std::string_view text) {
            auto* player = getCommandPlayer(origin, output);
            if (!player) return;
            if (name == "gmask") {
                setGlobalMask(*player, output, text);
            } else if (name == "replace") {
                replaceBlocks(*player, output, text);
            } else {
                auto shape = name == "set" ? core::BoxShape::all : name == "walls" ? core::BoxShape::walls : core::BoxShape::faces;
                regionEdit(*player, output, shape, text, std::nullopt);
            }
        };
        if (name == "gmask") {
            subOverload<MaskParams>(handle, name, subcommand).required("mask")
                .execute([run](Origin origin, Output output, MaskParams const& args) { run(origin, output, args.mask); });
        } else {
            subOverload<BlockParams>(handle, name, subcommand).required("block")
                .execute([run](Origin origin, Output output, BlockParams const& args) { run(origin, output, args.block); });
        }
        if (name == "replace") {
            subOverload<ReplaceParams>(handle, name, subcommand).required("mask").required("pattern")
                .execute([run](Origin origin, Output output, ReplaceParams const& args) {
                    run(origin, output, args.mask + " " + args.pattern);
                });
        }
        if (name == "gmask") {
            subOverload<OptionalPatternParams>(handle, name, subcommand).optional("pattern")
                .execute([run](Origin origin, Output output, OptionalPatternParams const& args) {
                    run(origin, output, args.pattern ? std::string_view(args.pattern->mText) : std::string_view{});
                });
        } else {
            subOverload<PatternParams>(handle, name, subcommand).required("pattern")
                .execute([run](Origin origin, Output output, PatternParams const& args) { run(origin, output, args.pattern.mText); });
        }
    } else if (name == "copy" || name == "cut" || name == "paste") {
        subOverload<MaskOptions>(handle, name, subcommand).text("-m").required("mask").optional("tail")
            .execute([name](Origin origin, Output output, MaskOptions const& args) {
                if (auto* player = getCommandPlayer(origin, output)) {
                    runClipboardCommand(*player, output, name, args.tailText(), args.mask);
                }
            });
        if (name == "cut") {
            subOverload<BlockWithOptions>(handle, name, subcommand).required("block").optional("options")
                .execute([name](Origin origin, Output output, BlockWithOptions const& args) {
                    if (auto* player = getCommandPlayer(origin, output)) {
                        runClipboardCommand(*player, output, name, args.arguments());
                    }
                });
        }
        subOverload<FlagsParams>(handle, name, subcommand).optional("flags")
            .execute([name](Origin origin, Output output, FlagsParams const& args) {
                if (auto* player = getCommandPlayer(origin, output)) {
                    runClipboardCommand(*player, output, name, args.flags ? std::string_view(args.flags->mText) : std::string_view{});
                }
            });
    } else if (name == "undo" || name == "redo") {
        bool undo = name == "undo";
        auto named = [undo](Origin origin, Output output, PlayerHistoryParams const& args) {
            if (args.player.find_first_not_of(" \t") == std::string::npos) {
                output.error(tr("history.player_missing"));
                return;
            }
            auto text = args.times ? std::to_string(*args.times) + " " : std::string{};
            if (args.player.find(' ') != std::string::npos && !args.player.starts_with('"')) text += '"' + args.player + '"';
            else text += args.player;
            runHistoryCommand(origin, output, undo, text);
        };
        subOverload<PlayerHistoryParams>(handle, name, subcommand).required("player").execute(named);
        subOverload<PlayerHistoryParams>(handle, name, subcommand).required("times").required("player").execute(named);
        subOverload<HistoryParams>(handle, name, subcommand).optional("timesOrPlayer")
            .execute([undo](Origin origin, Output output, HistoryParams const& args) {
                auto text = args.timesOrPlayer ? std::string_view(args.timesOrPlayer->mText) : std::string_view{};
                runHistoryCommand(origin, output, undo, text);
            });
    } else if (name == "rotate") {
        subOverload<RotateParams>(handle, name, subcommand)
            .required("quarterTurns").optional("x").optional("z")
            .execute([](Origin origin, Output output, RotateParams const& args) {
                if (auto* player = getCommandPlayer(origin, output)) rotateClipboard(*player, output, args.quarterTurns,args.x.value_or(0),args.z.value_or(0));
            });
    } else if (name == "flip") {
        subOverload<FlipParams>(handle, name, subcommand)
            .optional("direction")
            .execute([](Origin origin, Output output, FlipParams const& args) {
                if (auto* player = getCommandPlayer(origin, output)) {
                    auto direction = args.direction.value_or(core::Direction::me);
                    flipClipboard(*player, output, direction);
                }
            });
    } else if (name == "pastepreview") {
        subOverload<PreviewAdjustParams>(handle, name, subcommand)
            .required("x").required("y").required("z").optional("rotation")
            .execute([](Origin origin, Output output, PreviewAdjustParams const& args) {
                if (auto* player = getCommandPlayer(origin, output)) {
                    adjustPastePreview(*player, output, {args.x, args.y, args.z}, args.rotation.value_or(0));
                }
            });
    } else if(name=="help") {
        subOverload<HelpParams>(handle,name,subcommand).optional("topic").execute([](Origin origin,Output output,HelpParams const& args) {
            if(!getCommandPlayer(origin,output)) return;
            auto key = args.topic ? "help." + *args.topic : "help.index";
            auto message=tr(key);
            if(message==key) output.error(tr("help.unknown"));
            else output.success(message);
        });
    }
}

void registerCommands(CommandRegistry& registry) {
    auto& registrar = ll::command::CommandRegistrar::getServerInstance();
    auto blockIds = edit::registeredBlockIds();
    auto fullIds = blockIds.size();
    for (size_t i = 0; i < fullIds; ++i) {
        if (blockIds[i].starts_with("minecraft:")) blockIds.push_back(blockIds[i].substr(10));
    }
    blockIds.insert(blockIds.end(), {"hand", "offhand"});
    auto masks = blockIds;
    masks.insert(masks.end(), {"#existing", "#solid", "#air", "#surface"});
    updateSuggestions<MaskId>(std::move(masks));
    blockIds.push_back("#clipboard");
    updateSuggestions<BlockId>(std::move(blockIds));
    updateSuggestions<HelpTopic>(I18n::getInstance().helpTopics());
    std::vector<std::string> players;
    if (auto level = ll::service::getLevel()) {
        updateSuggestions<BiomeId>(edit::registeredBiomeIds(*level));
        level->forEachPlayer(std::function<bool(Player&)>([&](Player& player) {
            players.push_back(player.getRealName());
            return true;
        }));
    }
    updateSuggestions<PlayerName>(std::move(players));

    auto& cx = registrar.getOrCreateCommand("cx", std::string(tr("command.cx")), CommandPermissionLevel::GameDirectors);
    // 共用一个重载，减少进入存档时原版解析器注册的规则。
    cx.overload<SimpleEditParams>().required("action").execute(
        [](CommandOrigin const& origin, CommandOutput& output, SimpleEditParams const& args) {
            executeSimpleEdit(args.action, origin, output);
        }
    );

    auto registerShortCommand = [&](std::string_view name, auto&& addOverloads) {
        if (!shortCommandAvailable(registry, name)) return;
        auto description = std::string(tr(fmt::format("command.{}", name)));
        auto& handle =
            registrar.getOrCreateCommand(std::string(name), description, CommandPermissionLevel::GameDirectors);
        addOverloads(handle);
    };
    for (auto name : commandNames) {
        registerEditCommand(cx, name, true);
        registerShortCommand(name, [&](ll::command::CommandHandle& handle) {
            registerEditCommand(handle, name, false);
        });
    }
    for (auto action : magic_enum::enum_values<SimpleEditAction>()) {
        registerShortCommand(magic_enum::enum_name(action), [action](ll::command::CommandHandle& handle) {
            handle.overload().execute([action](CommandOrigin const& origin, CommandOutput& output) {
                executeSimpleEdit(action, origin, output);
            });
        });
    }
}

} // namespace

bool submitEditJob(Player& player, Feedback const& output, std::unique_ptr<exec::Job> job, std::uint64_t changes,std::function<void(Player&)> onSubmitted) {
    return startJob(player, output, std::move(job), changes,std::move(onSubmitted));
}

bool reloadConfiguration(Feedback const& output) {
    if(!ConfigManager::getInstance().reload()) {output.error(tr("config.load_error"));return false;}
    I18n::getInstance().setLanguage(config.language);
    edit::refreshBlockBlacklist();
    refreshEnhancementOptions();
    if(auto level=ll::service::getLevel()) level->forEachPlayer(std::function<bool(Player&)>([](Player& player) {
        clearSelectionOutline(player);
        if (pendingEdits.erase(player.getUuid())) player.sendMessage(tr("job.confirm_declined"));
        cancelPastePreview(player);
        if(auto session=findSession(player.getUuid())) if(session->showOutline && session->dimension==int(player.getDimensionId())) showSelectionOutline(player,session->cuboid);
        return true;
    }));
    output.success(tr("config.reloaded"));
    return true;
}

bool setSelectionBiome(Player& player, Feedback const& output, std::string biome) {
    auto* selection = completeSelection(player, output);
    if (!selection) return false;
    if (!edit::findBiome(player.getLevel(), biome)) {
        output.error(tr("biome.unknown", biome));
        return false;
    }
    auto box = *selection->box();
    auto job = edit::makeBiomeEdit(player.getUuid(), player.getDimensionId(), box, std::move(biome));
    return startJob(player, output, std::move(job), box.volume());
}

bool setGlobalMask(Player& player, Feedback const& output, std::string_view text) {
    auto& session = getSession(player);
    if (text.find_first_not_of(" \t") == std::string_view::npos || text == "off") {
        session.globalMask.reset();
        session.globalMaskText.clear();
        output.success(tr("mask.global_cleared"));
    } else {
        std::string error;
        auto mask = edit::Mask::parse(text, player, error);
        if (!mask) {
            output.error(error);
            return false;
        }
        session.globalMask = std::move(mask);
        session.globalMaskText = text;
        output.success(tr("mask.global_set", text));
    }
    saveSession(player.getUuid());
    return true;
}

bool regionEdit(
    Player&                         player,
    Feedback const&                 output,
    core::BoxShape                  shape,
    std::string_view                patternText,
    std::optional<std::string_view> maskText
) {
    auto* selection = completeSelection(player, output);
    if (!selection) return false;
    std::string error;
    auto        pattern = edit::Pattern::parse(patternText, player, error);
    if (!pattern) {
        output.error(error);
        return false;
    }
    std::optional<edit::Mask> mask;
    if (maskText) {
        mask = edit::Mask::parse(*maskText, player, error);
        if (!mask) {
            output.error(error);
            return false;
        }
    }
    auto box = *selection->box();
    auto job = edit::makeRegionEdit(
        player.getUuid(),
        player.getDimensionId(),
        box,
        shape,
        std::move(*pattern),
        std::move(mask)
    );
    return startJob(player, output, std::move(job), core::shapeVolume(box, shape),
        [pattern=std::string(patternText),mask=maskText ? std::optional<std::string>(*maskText) : std::nullopt](Player& target) {
            auto& session=getSession(target);
            if(!isHandPattern(pattern)) rememberRecent(session.recentPatterns,pattern);
            if(mask && *mask!="#existing" && !isHandPattern(*mask)) rememberRecent(session.recentMasks,*mask);
            saveSession(target.getUuid());
        });
}

bool replaceBlocks(Player& player, Feedback const& output, std::string_view text) {
    auto tokens = edit::splitTokens(text);
    if (tokens.empty()) {
        output.error(tr("edit.replace_usage"));
        return false;
    }
    // 最后一个图案可能写成 `60%stone, dirt`，逗号后的空格不算分隔。
    auto first = tokens.size() - 1;
    while (first > 0 && tokens[first - 1].ends_with(',')) --first;
    auto start  = size_t(tokens[first].data() - text.data());
    auto target = text.substr(start);
    auto mask   = first > 0 ? text.substr(0, start) : std::string_view("#existing");
    return regionEdit(player, output, core::BoxShape::all, target, mask);
}

bool copySelection(Player& player, Feedback const& output, bool cut, std::optional<std::string_view> patternText, std::optional<std::string_view> maskText, bool includeEntities) {
    auto* selection = completeSelection(player, output);
    if (!selection) return false;
    std::optional<edit::Pattern> pattern;
    if (cut) {
        std::string error;
        pattern = patternText ? edit::Pattern::parse(*patternText, player, error) : edit::Pattern::single(edit::airBlock());
        if (!pattern) {
            output.error(error);
            return false;
        }
    }
    std::optional<edit::Mask> mask;
    if(maskText) {
        std::string error;
        mask=edit::Mask::parse(*maskText,player,error);
        if(!mask) {output.error(error);return false;}
    }
    auto box    = *selection->box();
    auto feet   = player.getFeetBlockPos();
    auto offset = box.min - core::Vec3i{feet.x, feet.y, feet.z};
    auto job    = edit::makeCopy(player.getUuid(), player.getDimensionId(), box, offset, std::move(pattern),std::move(mask),includeEntities);
    // 复制不改动世界，只有剪切需要计入改动上限。
    return startJob(player, output, std::move(job), cut ? box.volume() : 0);
}

namespace {
std::optional<core::Box> placementBox(
    Player& player, Feedback const& output, core::Vec3i base, core::Vec3i offset, core::Vec3i size
) {
    auto x = std::int64_t(base.x) + offset.x;
    auto y = std::int64_t(base.y) + offset.y;
    auto z = std::int64_t(base.z) + offset.z;
    auto const& height = *player.getDimension().mHeightRange;
    if (y < height.mMin || y + size.y > height.mMax) {
        output.error(tr("clipboard.out_of_height"));
        return {};
    }
    if (x < std::numeric_limits<int>::min() || z < std::numeric_limits<int>::min()
        || x + size.x > std::numeric_limits<int>::max() || z + size.z > std::numeric_limits<int>::max()) {
        output.error(tr("selection.expand_range"));
        return {};
    }
    return core::Box{{int(x), int(y), int(z)}, {int(x + size.x - 1), int(y + size.y - 1), int(z + size.z - 1)}};
}

bool submitPaste(Player& player, Feedback const& output, PastePlacement placement, core::Box box, bool confirmed) {
    auto changes = placement.clipboard->volume();
    auto job = edit::makePaste(
        player.getUuid(), player.getDimensionId(), std::move(placement.clipboard), box.min,
        placement.skipAir, std::move(placement.mask), placement.entities
    );
    auto onSubmitted = [box, select = placement.select](Player& target) {
        cancelPastePreview(target);
        if (select) selectBox(target, box);
    };
    return startJob(player, output, std::move(job), changes, onSubmitted, confirmed);
}
} // namespace

bool placeStructure(
    Player& player, Feedback const& output, std::shared_ptr<edit::Clipboard const> clipboard,
    core::Vec3i min, bool skipAir, bool entities
) {
    auto box = placementBox(player, output, min, {}, clipboard->size);
    return box && submitPaste(player, output, {std::move(clipboard), min, skipAir, false, entities, {}}, *box, false);
}

bool pasteClipboardAtBrush(
    Player& player, Feedback const& output, core::Vec3i target, bool skipAir, bool original, std::optional<edit::Mask> mask,
    std::function<void(Player&)> onSubmitted
) {
    auto clipboard = getSession(player).clipboard;
    if (!clipboard) {
        output.error(tr("clipboard.empty"));
        return false;
    }
    auto box = placementBox(player, output, original ? clipboard->origin : target,
                            original ? core::Vec3i{} : clipboard->offset, clipboard->size);
    if (!box) return false;
    auto job = edit::makePaste(player.getUuid(), player.getDimensionId(), clipboard, box->min, skipAir, std::move(mask),
                              false, true);
    return startJob(player, output, std::move(job), clipboard->volume(), std::move(onSubmitted));
}

bool pasteClipboard(Player& player, Feedback const& output, PasteOptions options) {
    auto clipboard = getSession(player).clipboard;
    if (!clipboard) {
        output.error(tr("clipboard.empty"));
        return false;
    }
    auto feet = player.getFeetBlockPos();
    auto box = placementBox(player, output, options.original ? clipboard->origin : core::Vec3i{feet.x, feet.y, feet.z},
                            options.original ? core::Vec3i{} : clipboard->offset, clipboard->size);
    if (!box) return false;
    std::optional<edit::Mask> mask;
    if(options.mask) {
        std::string error;
        mask=edit::Mask::parse(*options.mask,player,error);
        if(!mask) {output.error(error);return false;}
    }
    PastePlacement placement{clipboard, box->min, options.skipAir, options.select, options.entities, std::move(mask)};
    if (!options.preview) return submitPaste(player, output, std::move(placement), *box, false);
    if (clipboard->volume() > config.limits.maxChangesPerOperation) {
        output.error(tr("job.too_many_changes", clipboard->volume(), config.limits.maxChangesPerOperation));
        return false;
    }
    if (pendingEdits.erase(player.getUuid())) output.success(tr("job.confirm_declined"));
    placement.initialMin = placement.min;
    showPastePreview(player, std::move(placement));
    output.success(tr("preview.ready", config.visual.previewSeconds));
    return true;
}

bool confirmPastePreview(Player& player, Feedback const& output) {
    auto placement = getPastePreview(player);
    if (!placement) {
        output.error(tr("preview.none"));
        return false;
    }
    auto box = placementBox(player, output, placement->min, {}, placement->clipboard->size);
    return box && submitPaste(player, output, *placement, *box, true);
}

bool adjustPastePreview(
    Player& player, Feedback const& output, core::Vec3i offset, int rotation, PreviewReference reference
) {
    auto current = getPastePreview(player);
    if (!current) {
        output.error(tr("preview.none"));
        return false;
    }
    if (rotation % 90 != 0) {
        output.error(tr("clipboard.rotation_invalid"));
        return false;
    }
    auto placement = *current;
    auto base = reference == PreviewReference::initial ? placement.initialMin : placement.min;
    auto turns = rotation / 90 % 4;
    if (reference == PreviewReference::initial) turns -= placement.quarterTurns;
    placement.quarterTurns = (placement.quarterTurns + turns + 4) % 4;
    try {
        if (turns) placement.clipboard = edit::rotateClipboard(placement.clipboard, turns);
    } catch (std::exception const&) {
        output.error(currentErrorMessage());
        return false;
    }
    auto box = placementBox(player, output, base, offset, placement.clipboard->size);
    if (!box) return false;
    placement.min = box->min;
    showPastePreview(player, std::move(placement));
    output.success(tr("preview.moved", box->min.x, box->min.y, box->min.z, config.visual.previewSeconds));
    return true;
}

bool runHistory(Player& player, Feedback const& output, bool undo, int times, std::string_view target) {
    return submitHistory(&player, output, undo, times, target);
}

void cancelPlayerJob(Player& player, Feedback const& output) {
    if (pendingEdits.erase(player.getUuid())) output.success(tr("job.confirm_declined"));
    else if (cancelPastePreview(player)) output.success(tr("preview.cancelled"));
    else if (exec::cancelJob(player.getUuid())) output.success(tr("job.cancel_requested"));
    else output.error(tr("job.none"));
}

void clearClipboard(Player& player, Feedback const& output) {
    getSession(player).clipboard.reset();
    saveClipboard(player.getUuid());
    output.success(tr("clipboard.cleared"));
}

void clearHistory(Player& player, Feedback const& output) {
    getSession(player).history.clear();
    saveSession(player.getUuid());
    output.success(tr("history.cleared"));
}

bool rotateClipboard(Player& player, Feedback const& output, int quarterTurns,int x,int z) {
    auto& clipboard = getSession(player).clipboard;
    if (!clipboard) {
        output.error(tr("clipboard.empty"));
        return false;
    }
    if (quarterTurns % 90 != 0 || x%90!=0 || z%90!=0) { output.error(tr("clipboard.rotation_invalid")); return false; }
    try {
        auto result=edit::rotateClipboard(clipboard,quarterTurns/90,1);
        result=edit::rotateClipboard(result,x/90,0);
        result=edit::rotateClipboard(result,z/90,2);
        clipboard=std::move(result);
    }
    catch (std::exception const&) { output.error(currentErrorMessage()); return false; }
    output.success(tr("clipboard.rotated",quarterTurns,x,z));
    saveClipboard(player.getUuid());
    return true;
}

bool flipClipboard(Player& player, Feedback const& output, core::Direction direction) {
    auto& clipboard = getSession(player).clipboard;
    if (!clipboard) {
        output.error(tr("clipboard.empty"));
        return false;
    }
    if (direction == core::Direction::me) direction = facingDirection(player);
    try { clipboard = edit::flipClipboard(clipboard, direction); }
    catch (std::exception const&) { output.error(currentErrorMessage()); return false; }
    output.success(tr("clipboard.flipped"));
    saveClipboard(player.getUuid());
    return true;
}

void enableEditCommands() {
    auto& bus = ll::event::EventBus::getInstance();
    joinListener = bus.emplaceListener<ll::event::PlayerJoinEvent>([](auto& event) {
        ll::command::CommandRegistrar::getServerInstance().addSoftEnumValues(
            ll::command::enum_name_v<PlayerName>, {event.self().getRealName()}
        );
    });
    leaveListener = bus.emplaceListener<ll::event::PlayerDisconnectEvent>([](auto& event) {
        pendingEdits.erase(event.self().getUuid());
        ll::command::CommandRegistrar::getServerInstance().removeSoftEnumValues(
            ll::command::enum_name_v<PlayerName>, {event.self().getRealName()}
        );
    });
    expiryListener = bus.emplaceListener<ll::event::ServerLevelTickEvent>([ticks = 0](auto& event) mutable {
        if (pendingEdits.empty() || ++ticks < 20) return;
        ticks = 0;
        std::erase_if(pendingEdits, [&](auto const& entry) {
            auto* player = event.level().getPlayer(entry.first);
            if (!player) return true;
            if (Clock::now() < entry.second.expires && int(player->getDimensionId()) == entry.second.dimension) return false;
            player->sendMessage(tr("job.confirm_expired"));
            return true;
        });
    });
    registerListener = ll::event::EventBus::getInstance().emplaceListener<ll::event::ServerCommandRegisterEvent>(
        [](auto& event) { registerCommands(event.commandRegistry()); },
        ll::event::EventPriority::Low
    );
    if (auto registry = ll::service::getCommandRegistry(false)) registerCommands(*registry);
}

void disableEditCommands() {
    pendingEdits.clear();
    for (auto* listener : {&registerListener, &joinListener, &leaveListener, &expiryListener}) {
        if (*listener) ll::event::EventBus::getInstance().removeListener(*listener);
        listener->reset();
    }
}

} // namespace creatorx
