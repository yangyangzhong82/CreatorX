#include "input/BrushTools.h"
#include "command/CommandSupport.h"

#include "command/EditCommands.h"
#include "command/SelectionCommands.h"
#include "edit/Jobs.h"
#include "mod/Global.h"
#include "net/Enhancements.h"
#include "session/PlayerSession.h"
#include "visual/SelectionOutline.h"

#include "ll/api/command/CommandHandle.h"
#include "ll/api/command/CommandRegistrar.h"
#include "ll/api/event/EventBus.h"
#include "ll/api/event/command/ServerCommandRegisterEvent.h"
#include "ll/api/event/world/ServerLevelTickEvent.h"
#include "ll/api/service/Bedrock.h"
#include "mc/server/commands/CommandOutput.h"
#include "mc/server/commands/CommandRawText.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/item/ItemStack.h"
#include "mc/world/item/SaveContext.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/actor/BlockActor.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/phys/HitResult.h"

#include <array>
#include <algorithm>
#include <charconv>

namespace creatorx {

enum class BrushAction { sphere, cyl, smooth, clipboard, gravity };
enum class ToolAction { info, repl };

struct BrushParams {
    BrushAction                           action;
    ll::command::Optional<CommandRawText> arguments;
};
struct ToolParams {
    ToolAction                            action;
    ll::command::Optional<CommandRawText> arguments;
};
struct TextParams {
    ll::command::Optional<CommandRawText> arguments;
};

namespace {

constexpr int  maxRadius     = 64;
constexpr int  maxHeight     = 384;
constexpr int  maxIterations = 10;
constexpr int  maxRange      = 128;
constexpr auto clickInterval = std::chrono::milliseconds(75);
using Clock                  = std::chrono::steady_clock;

ll::event::ListenerPtr commandListener, previewListener;

enum class BindingOption { size, mat, mask, range, none };

bool canUseBindings(Player const& player) {
    return !player.isClientSide() && !player.getLevel().isClientSide()
        && player.getCommandPermissionLevel() >= CommandPermissionLevel::GameDirectors;
}

std::optional<core::Vec3i> traceTarget(Player const& player, int range) {
    auto hit = player.traceRay(float(range), false, true);
    if (hit.mType != HitResultType::Tile) return {};
    return core::Vec3i{hit.mBlock.x, hit.mBlock.y, hit.mBlock.z};
}

std::string_view rawText(ll::command::Optional<CommandRawText> const& value) {
    return value ? std::string_view(value->mText) : std::string_view{};
}

bool readNumber(std::string_view token, int& number, int maximum, Feedback const& output) {
    int value{};
    auto [end, ec] = std::from_chars(token.data(), token.data() + token.size(), value);
    if (ec != std::errc{} || end != token.data() + token.size() || value < 1 || value > maximum) {
        output.error(tr("brush.number", maximum));
        return false;
    }
    number = value;
    return true;
}

bool readPattern(Player& player, Feedback const& output, BrushBinding& binding, std::string_view text) {
    std::string error;
    auto        pattern = edit::Pattern::parse(text, player, error);
    if (!pattern) {
        output.error(error);
        return false;
    }
    binding.pattern = std::move(pattern);
    binding.patternText = std::string(text);
    if (text == "hand" || text == "offhand") {
        auto const& source = text == "hand" ? player.getSelectedItem() : player.getOffhandSlot();
        if (!source.isNull() && source.mBlock) binding.patternText = source.mBlock->getTypeName();
    }
    return true;
}

void bind(Player& player, Feedback const& output, BrushBinding binding, std::string_view name) {
    auto const& item = player.getSelectedItem();
    if (item.isNull()) {
        output.error(tr("brush.no_item"));
        return;
    }
    auto  type        = brushItemKey(item);
    auto& session     = getSession(player);
    auto  tool        = binding.tool;
    session.history.endStroke();
    session.lastBrushItem.clear();
    session.brushBindings.insert_or_assign(type, std::move(binding));
    if (syncBrushBinding(player, type, tool)) session.syncedBrushItem = type;
    saveSession(player.getUuid());
    output.success(tr("brush.bound", name, type));
}

void bindBrush(Player& player, Feedback const& output, BrushAction action, std::string_view raw) {
    bool shape = action == BrushAction::sphere || action == BrushAction::cyl;
    auto flags = action == BrushAction::cyl ? "hc" : shape ? "h" : action == BrushAction::clipboard ? "ao" : "";
    auto args = parseFlags(raw, flags, "help.brush", output);
    if (!args) return;
    auto const& tokens = args->positional;
    BrushBinding binding{};
    size_t i = 0;
    binding.hollow = args->has('h');
    binding.centered = args->has('c');
    if (action == BrushAction::clipboard) {
        if (!tokens.empty()) {
            output.error(tr("help.brush"));
            return;
        }
        binding.tool = BrushTool::clipboard;
        binding.skipAir = args->has('a');
        binding.original = args->has('o');
        bind(player, output, std::move(binding), "clipboard");
        return;
    }

    std::string_view name;
    switch (action) {
    case BrushAction::sphere:
        binding.tool = BrushTool::sphere;
        name         = "sphere";
        break;
    case BrushAction::cyl:
        binding.tool = BrushTool::cyl;
        name         = "cyl";
        break;
    case BrushAction::smooth:
        binding.tool = BrushTool::smooth;
        name         = "smooth";
        break;
    case BrushAction::gravity:
        binding.tool = BrushTool::gravity;
        name         = "gravity";
        break;
    case BrushAction::clipboard:
        return;
    }
    if (shape) {
        if (tokens.empty()) {
            output.error(tr("help.brush"));
            return;
        }
        // 图案可含空格。逗号后的下一项仍属于同一个图案。
        do {
            ++i;
        } while (i < tokens.size() && (tokens[i - 1].ends_with(',') || tokens[i].starts_with(',')));
        if (!readPattern(player, output, binding, args->join(0, i))) return;
    }
    if (i < tokens.size()) {
        if (!readNumber(tokens[i++], binding.radius, maxRadius, output)) return;
    }
    if (action == BrushAction::cyl && i < tokens.size()) {
        if (!readNumber(tokens[i++], binding.height, maxHeight, output)) return;
    }
    if (action == BrushAction::smooth && i < tokens.size()) {
        if (!readNumber(tokens[i++], binding.iterations, maxIterations, output)) return;
    }
    if (i != tokens.size()) {
        output.error(tr("help.brush"));
        return;
    }
    bind(player, output, std::move(binding), name);
}

void bindTool(Player& player, Feedback const& output, ToolAction action, std::string_view raw) {
    BrushBinding binding{};
    if (action == ToolAction::info) {
        if (!edit::splitTokens(raw).empty()) {
            output.error(tr("help.tool"));
            return;
        }
        binding.tool = BrushTool::info;
        bind(player, output, std::move(binding), "info");
    } else if (readPattern(player, output, binding, raw)) {
        binding.tool = BrushTool::repl;
        bind(player, output, std::move(binding), "repl");
    }
}

void updateBinding(Player& player, Feedback const& output, BindingOption option, std::string_view raw) {
    auto const& item    = player.getSelectedItem();
    auto&       session = getSession(player);
    auto        it      = session.brushBindings.find(brushItemKey(item));
    if (it == session.brushBindings.end()) {
        output.error(tr("brush.no_binding"));
        return;
    }
    auto& binding = it->second;
    auto  tokens  = edit::splitTokens(raw);
    switch (option) {
    case BindingOption::none:
        session.brushBindings.erase(it);
        session.history.endStroke();
        session.lastBrushItem.clear();
        if (syncBrushBinding(player, {}, {})) session.syncedBrushItem.clear();
        saveSession(player.getUuid());
        output.success(tr("brush.unbound"));
        return;
    case BindingOption::size:
        if (!hasRadius(binding.tool) || tokens.size() != 1) {
            output.error(tr("help.brush-size"));
            return;
        }
        if (!readNumber(tokens.front(), binding.radius, maxRadius, output)) return;
        break;
    case BindingOption::range:
        if (tokens.size() != 1) {
            output.error(tr("help.range"));
            return;
        }
        if (!readNumber(tokens.front(), binding.range, maxRange, output)) return;
        break;
    case BindingOption::mat:
        if (!binding.pattern) {
            output.error(tr("brush.no_material"));
            return;
        }
        if (!readPattern(player, output, binding, raw)) return;
        break;
    case BindingOption::mask:
        if (isTool(binding.tool)) {
            output.error(tr("brush.mask_only"));
            return;
        }
        if (tokens.empty()) {
            binding.mask.reset();
            binding.maskText.clear();
        } else {
            std::string error;
            auto        mask = edit::Mask::parse(raw, player, error);
            if (!mask) {
                output.error(error);
                return;
            }
            binding.mask = std::move(mask);
            binding.maskText = std::string(raw);
        }
        break;
    }
    saveSession(player.getUuid());
    output.success(tr("brush.updated"));
}

void registerBrushAction(ll::command::CommandHandle& root, bool subcommand) {
    subOverload<TextParams>(root, "brush", subcommand).text("size").required("arguments").execute(
        [](CommandOrigin const& origin, CommandOutput& output, TextParams const& params) {
            if (auto* player = getCommandPlayer(origin, output)) {
                updateBinding(*player, output, BindingOption::size, rawText(params.arguments));
            }
        }
    );
    for (auto shape : {BrushAction::sphere, BrushAction::cyl}) {
        auto name = shape == BrushAction::sphere ? "sphere" : "cyl";
        subOverload<BlockWithOptions>(root, "brush", subcommand).text(name).required("block").optional("options")
            .execute([shape](CommandOrigin const& origin, CommandOutput& output, BlockWithOptions const& args) {
                if (auto* player = getCommandPlayer(origin, output)) {
                    bindBrush(*player, output, shape, args.arguments());
                }
            });
    }
    auto brush = root.overload<BrushParams>();
    if (subcommand) (void)brush.text("brush");
    brush
        .required("action")
        .optional("arguments")
        .execute([](CommandOrigin const& origin, CommandOutput& output, BrushParams const& params) {
            if (auto* player = getCommandPlayer(origin, output)) {
                bindBrush(*player, output, params.action, rawText(params.arguments));
            }
        });
}

void registerToolAction(ll::command::CommandHandle& root, bool subcommand) {
    subOverload<BlockParams>(root, "tool", subcommand).text("repl").required("block")
        .execute([](CommandOrigin const& origin, CommandOutput& output, BlockParams const& args) {
            if (auto* player = getCommandPlayer(origin, output)) bindTool(*player, output, ToolAction::repl, args.block);
        });
    auto tool = root.overload<ToolParams>();
    if (subcommand) (void)tool.text("tool");
    tool
        .required("action")
        .optional("arguments")
        .execute([](CommandOrigin const& origin, CommandOutput& output, ToolParams const& params) {
            if (auto* player = getCommandPlayer(origin, output)) {
                bindTool(*player, output, params.action, rawText(params.arguments));
            }
        });
}

void registerNoneAction(ll::command::CommandHandle& root, bool subcommand) {
    auto none = root.overload();
    if (subcommand) (void)none.text("none");
    none.execute([](CommandOrigin const& origin, CommandOutput& output) {
        if (auto* player = getCommandPlayer(origin, output)) updateBinding(*player, output, BindingOption::none, {});
    });
}

void registerBindingOption(ll::command::CommandHandle& root, std::string_view name, BindingOption option, bool subcommand) {
    if (option == BindingOption::mask) {
        subOverload<MaskParams>(root, name, subcommand).required("mask")
            .execute([option](CommandOrigin const& origin, CommandOutput& output, MaskParams const& args) {
                if (auto* player = getCommandPlayer(origin, output)) updateBinding(*player, output, option, args.mask);
            });
    } else if (option == BindingOption::mat) {
        subOverload<BlockParams>(root, name, subcommand).required("block")
            .execute([option](CommandOrigin const& origin, CommandOutput& output, BlockParams const& args) {
                if (auto* player = getCommandPlayer(origin, output)) updateBinding(*player, output, option, args.block);
            });
    }
    auto overload = subOverload<TextParams>(root, name, subcommand);
    if (option == BindingOption::mask) (void)overload.optional("arguments");
    else (void)overload.required("arguments");
    overload.execute([option](CommandOrigin const& origin, CommandOutput& output, TextParams const& params) {
        if (auto* player = getCommandPlayer(origin, output)) updateBinding(*player, output, option, rawText(params.arguments));
    });
}

void registerCommands(CommandRegistry& registry) {
    auto& registrar = ll::command::CommandRegistrar::getServerInstance();
    auto& cx = registrar.getOrCreateCommand("cx", std::string(tr("command.cx")), CommandPermissionLevel::GameDirectors);
    registerBrushAction(cx, true);
    registerToolAction(cx, true);
    registerNoneAction(cx, true);

    auto registerShort = [&](std::string_view name, auto&& callback) {
        if (!shortCommandAvailable(registry, name)) return;
        auto& command = registrar.getOrCreateCommand(std::string(name), std::string(tr("command.cx")), CommandPermissionLevel::GameDirectors);
        callback(command);
    };
    registerShort("brush", [](auto& command) { registerBrushAction(command, false); });
    registerShort("tool", [](auto& command) { registerToolAction(command, false); });
    for (auto [name, option] : std::array{
             std::pair{"mat", BindingOption::mat}, std::pair{"mask", BindingOption::mask},
             std::pair{"range", BindingOption::range}
         }) {
        registerBindingOption(cx, name, option, true);
        registerShort(name, [name, option](auto& command) { registerBindingOption(command, name, option, false); });
    }
    registerShort("none", [](auto& command) { registerNoneAction(command, false); });
}

bool insideShape(BrushBinding const& binding, core::Vec3i offset) {
    double radius   = binding.shapeRadius();
    int    distance = offset.x * offset.x + offset.z * offset.z;
    if (binding.tool == BrushTool::sphere) distance += offset.y * offset.y;
    return distance <= radius * radius;
}

core::Box brushBounds(Player const& player, BrushBinding const& binding, core::Vec3i target) {
    auto const& range = *player.getDimension().mHeightRange;
    int radius = binding.radius;
    int bottom = target.y - radius, top = target.y + radius;
    if (binding.tool == BrushTool::cyl) {
        bottom = target.y - (binding.centered ? binding.height / 2 : 0);
        top = bottom + binding.height - 1;
    }
    return {
        {target.x - radius, std::max(int(range.mMin), bottom), target.z - radius},
        {target.x + radius, std::min(int(range.mMax) - 1, top), target.z + radius}
    };
}

void applyBrush(Player& player, Feedback const& output, BrushBinding const& binding, core::Vec3i target, bool held) {
    auto beginStroke = [key = brushItemKey(player.getSelectedItem()), target](Player& owner) {
        auto& session = getSession(owner);
        session.history.beginBrush(key, owner.getDimensionId());
        session.lastBrushTarget = target;
    };
    if (binding.tool == BrushTool::clipboard) {
        auto const& clipboard = getSession(player).clipboard;
        if (held && (binding.original || !clipboard || clipboard->volume() > config.limits.confirmThreshold)) return;
        pasteClipboardAtBrush(player, output, target, binding.skipAir, binding.original, binding.mask, beginStroke);
        return;
    }
    if (binding.pattern && !binding.pattern->isAllowed()) {
        output.error(tr("brush.denied_material"));
        return;
    }
    auto uuid      = player.getUuid();
    int  dimension = player.getDimensionId();
    if (binding.tool == BrushTool::repl) {
        submitEditJob(
            player,
            output,
            edit::makeRegionEdit(uuid, dimension, {target, target}, core::BoxShape::all, *binding.pattern, {}),
            1
        );
        return;
    }

    auto box = brushBounds(player, binding, target);
    auto estimate = box.volume();
    if (binding.tool == BrushTool::gravity) {
        auto const& range = *player.getDimension().mHeightRange;
        estimate = std::uint64_t(box.size().x) * box.size().z * (box.max.y - range.mMin + 1);
    }
    // 需要确认的大操作只响应初次按下，避免连续弹窗。
    if (held && estimate > config.limits.confirmThreshold) return;
    if (binding.tool == BrushTool::smooth || binding.tool == BrushTool::gravity) {
        auto job = edit::makeTerrainBrush(
            uuid,
            dimension,
            target,
            box,
            binding.radius,
            binding.tool == BrushTool::smooth ? binding.iterations : 0,
            binding.mask
        );
        submitEditJob(player, output, std::move(job), estimate, beginStroke);
        return;
    }

    auto filter = [binding, target](BlockSource& region, core::Vec3i p) {
        auto offset = p - target;
        if (!insideShape(binding, offset)) return false;
        if (binding.mask && !binding.mask->test(region.getBlock({p.x, p.y, p.z}),region,p)) return false;
        if (!binding.hollow) return true;
        constexpr core::Vec3i neighbors[]{
            {1,  0,  0 },
            {-1, 0,  0 },
            {0,  0,  1 },
            {0,  0,  -1},
            {0,  1,  0 },
            {0,  -1, 0 }
        };
        int count = binding.tool == BrushTool::sphere ? 6 : 4;
        return std::any_of(neighbors, neighbors + count, [&](core::Vec3i step) {
            return !insideShape(binding, offset + step);
        });
    };
    auto job = edit::makeComputedEdit(
        uuid,
        dimension,
        box,
        *binding.pattern,
        std::move(filter),
        binding.tool == BrushTool::cyl ? "brush cyl" : "brush sphere",
        binding.mask && binding.mask->needsNeighbors()
    );
    submitEditJob(player, output, std::move(job), estimate, beginStroke);
}

std::string blockStates(Block const& block) {
    auto const& definition = *block.mSerializationId;
    std::string states;
    if (definition.contains("states")) {
        for (auto const& [key, value] : definition["states"].get<CompoundTag>().mTags) {
            if (!states.empty()) states += ", ";
            states += key;
            states += '=';
            if (value.getId() == Tag::Type::Byte) states += bool(value) ? "true" : "false";
            else states += value.toSnbt(SnbtFormat::Minimize);
        }
    }
    return states;
}

void inspectBlock(Feedback const& output, BlockSource const& region, BlockPos const& pos, Block const& block) {
    output.success(tr("brush.block_info", pos.x, pos.y, pos.z, block.getTypeName(), blockStates(block)));
    if (auto* entity = region.getBlockEntity(pos)) {
        CompoundTag tag;
        if (entity->save(tag, SaveContext{})) output.success(tr("brush.block_nbt", tag.toSnbt(SnbtFormat::Minimize)));
    }
}

bool updatePreview(Player& player) {
    auto& session = getSession(player);
    if (session.brushBindings.empty() && session.syncedBrushItem.empty()) return true;
    auto const& item = player.getSelectedItem();
    auto        type = brushItemKey(item);
    auto        it   = session.brushBindings.find(type);
    if (!canUseBindings(player) || it == session.brushBindings.end()) {
        if (!session.syncedBrushItem.empty() && syncBrushBinding(player, {}, {})) session.syncedBrushItem.clear();
        return true;
    }
    auto const& binding = it->second;
    if (session.syncedBrushItem != type && syncBrushBinding(player, type, binding.tool)) {
        session.syncedBrushItem = std::move(type);
    }
    if (isTool(binding.tool) || config.visual.mode == "none" || config.visual.mode == "particles"
        || config.visual.maxDistance <= 0 || !hasEnhancedClient(player))
        return true;
    if (auto target = traceTarget(player, binding.range)) {
        showBrushTarget(player, *target, binding, brushBounds(player, binding, *target));
    }
    return true;
}

} // namespace

std::string brushItemKey(ItemStack const& item) {
    if (item.isNull()) return {};
    auto key = item.getTypeName();
    // 未命名物品保留原键，已保存的绑定可直接使用。
    if (auto name = item.getCustomName(); !name.empty()) key += " · " + name;
    return key;
}

std::string brushHud(Player const& player) {
    auto* session = findSession(player.getUuid());
    if (!session || session->brushBindings.empty() || !canUseBindings(player)) return {};
    auto it = session->brushBindings.find(brushItemKey(player.getSelectedItem()));
    if (it == session->brushBindings.end()) return {};
    auto const& binding = it->second;
    constexpr std::array names{"sphere", "cyl", "smooth", "clipboard", "gravity", "info", "repl"};
    std::string text(tr("menu.brush_" + std::string(names[size_t(binding.tool)])));
    if (hasRadius(binding.tool)) text += tr("hud.brush_radius", binding.radius);
    if (binding.tool == BrushTool::cyl) text += tr("hud.brush_height", binding.height);
    if (!binding.patternText.empty()) text += " | " + binding.patternText;
    return text;
}

void executeBrush(Player& player, Feedback const& output, std::string_view action, std::string_view arguments) {
    static constexpr std::array actions{"sphere", "cyl", "smooth", "clipboard", "gravity"};
    auto it = std::ranges::find(actions, action);
    if (it == actions.end()) {
        output.error(tr("help.brush"));
        return;
    }
    bindBrush(player, output, static_cast<BrushAction>(it - actions.begin()), arguments);
}

void executeTool(Player& player, Feedback const& output, std::string_view action, std::string_view arguments) {
    if (action == "info") bindTool(player, output, ToolAction::info, arguments);
    else if (action == "repl") bindTool(player, output, ToolAction::repl, arguments);
    else output.error(tr("help.tool"));
}

void executeBrushOption(Player& player, Feedback const& output, std::string_view option, std::string_view arguments) {
    if (option == "size") updateBinding(player, output, BindingOption::size, arguments);
    else if (option == "mat") updateBinding(player, output, BindingOption::mat, arguments);
    else if (option == "mask") updateBinding(player, output, BindingOption::mask, arguments);
    else if (option == "range") updateBinding(player, output, BindingOption::range, arguments);
    else if (option == "none") updateBinding(player, output, BindingOption::none, arguments);
}

void handleBrushInput(Player& player, BrushInput input, std::string_view itemKey) {
    auto const& item = player.getSelectedItem();
    if (itemKey.empty() || itemKey != brushItemKey(item) || !canUseBindings(player)) return;
    if (input == BrushInput::grow || input == BrushInput::shrink) {
        auto& session = getSession(player);
        auto it = session.brushBindings.find(std::string(itemKey));
        if (!player.isSneaking() || it == session.brushBindings.end() || !hasRadius(it->second.tool)) return;
        auto& radius = it->second.radius;
        auto next = std::clamp(radius + (input == BrushInput::grow ? 1 : -1), 1, maxRadius);
        if (next != radius) {
            radius = next;
            session.lastBrushTarget.reset();
            noteHudActivity(player);
            saveSession(player.getUuid());
        }
    } else if (input == BrushInput::right || input == BrushInput::left || input == BrushInput::held) {
        handleBrushClick(player, item, input == BrushInput::left, input == BrushInput::held);
    }
}

bool handleBrushClick(Player& player, ItemStack const& item, bool left, bool held) {
    if (!canUseBindings(player) || item.isNull()) return false;
    auto& session = getSession(player);
    if (session.brushBindings.empty()) return false;
    auto type = brushItemKey(item);
    auto it   = session.brushBindings.find(type);
    if (it == session.brushBindings.end() || (left && !handlesLeft(it->second.tool))) return false;
    auto const& selected = player.getSelectedItem();
    if (&selected != &item && brushItemKey(selected) != type) return false;
    auto& binding = it->second;
    if (held && (isTool(binding.tool) || type != session.lastBrushItem || exec::hasJob(player.getUuid()))) return true;

    auto  now  = Clock::now();
    auto& last = left ? session.lastBrushLeft : session.lastBrushRight;
    auto interval = left || isTool(binding.tool) ? std::chrono::milliseconds(200) : clickInterval;
    if (type == session.lastBrushItem && now - last < interval) return true;
    last = now;
    session.lastBrushItem = type;
    if (!held) session.lastBrushTarget.reset();

    Feedback output = held ? Feedback{} : Feedback(player);
    auto     target = traceTarget(player, binding.range);
    if (!target) {
        output.error(tr("selection.no_target", binding.range));
        return true;
    }
    if (binding.tool == BrushTool::info || left) {
        auto const& region = player.getDimensionBlockSource();
        BlockPos    pos{target->x, target->y, target->z};
        auto const& block = region.getBlock(pos);
        if (binding.tool == BrushTool::info) inspectBlock(output, region, pos, block);
        else if (edit::isDisallowed(block)) output.error(tr("pattern.disallowed", block.getTypeName()));
        else {
            binding.pattern = edit::Pattern::single(block);
            binding.patternText = block.getTypeName();
            if (!isTool(binding.tool)) {
                if (auto states = blockStates(block); !states.empty()) binding.patternText += "[" + states + "]";
                session.history.endStroke();
            }
            saveSession(player.getUuid());
            output.success(tr("brush.sampled", block.getTypeName()));
        }
    } else {
        if (!held || target != session.lastBrushTarget) applyBrush(player, output, binding, *target, held);
    }
    return true;
}

void enableBrushTools() {
    auto& bus       = ll::event::EventBus::getInstance();
    commandListener = bus.emplaceListener<ll::event::ServerCommandRegisterEvent>(
        [](auto& event) { registerCommands(event.commandRegistry()); },
        ll::event::EventPriority::Low
    );
    if (auto registry = ll::service::getCommandRegistry(false)) registerCommands(*registry);
    previewListener = bus.emplaceListener<ll::event::ServerLevelTickEvent>([ticks = 0](auto& event) mutable {
        if (++ticks < 3) return;
        ticks = 0;
        if (hasSessions()) event.level().forEachPlayer(std::function<bool(Player&)>(updatePreview));
    });
}

void disableBrushTools() {
    auto& bus = ll::event::EventBus::getInstance();
    if (commandListener) bus.removeListener(commandListener);
    if (previewListener) bus.removeListener(previewListener);
    commandListener.reset();
    previewListener.reset();
    if (auto level = ll::service::getLevel()) {
        level->forEachPlayer(std::function<bool(Player&)>([](Player& player) {
            auto* session = findSession(player.getUuid());
            if (session && !session->syncedBrushItem.empty()) syncBrushBinding(player, {}, {});
            return true;
        }));
    }
}

} // namespace creatorx
