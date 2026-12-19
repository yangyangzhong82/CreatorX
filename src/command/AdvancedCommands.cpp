#include "I18n/Errors.h"
#include "command/AdvancedCommands.h"
#include "command/CommandSupport.h"
#include "ll/api/event/world/ServerLevelTickEvent.h"
#include "command/EditCommands.h"
#include "command/SelectionCommands.h"
#include "edit/Jobs.h"
#include "schematic/JavaSchematic.h"
#include "schematic/Schematic.h"
#include "session/PlayerSession.h"
#include "storage/Nbt.h"
#include "ui/AdvancedMenu.h"
#include "mod/Global.h"
#include "ll/api/command/CommandHandle.h"
#include "ll/api/command/CommandRegistrar.h"
#include "ll/api/event/EventBus.h"
#include "ll/api/event/command/ServerCommandRegisterEvent.h"
#include "ll/api/form/ModalForm.h"
#include "ll/api/service/Bedrock.h"
#include "ll/api/thread/ThreadPoolExecutor.h"
#include "mc/server/commands/CommandOrigin.h"
#include "mc/server/commands/CommandOutput.h"
#include "mc/server/commands/CommandRawText.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/dimension/Dimension.h"
#include <charconv>
#include <cmath>
#include <map>
#include <future>
#include <limits>
#include <utility>

namespace creatorx {
struct AdvancedArgs { ll::command::Optional<CommandRawText> arguments; };

enum class AdvancedAction {
    count, distr, hollow, overlay, center, sphere, hsphere, cyl, hcyl, pyramid, hpyramid, move, stack
};

struct TransferArgs {
    ll::command::Optional<int> amount;
    core::Direction direction;
    ll::command::Optional<CommandRawText> flags;
};

struct HollowArgs {
    int thickness;
    BlockId block;
    ll::command::Optional<CommandRawText> flags;
};

enum class CreatorXSchematic {};
using SchematicName = ll::command::SoftEnum<CreatorXSchematic>;
struct SchematicFileArgs {
    SchematicName file;
    ll::command::Optional<CommandRawText> options;
};

struct SchematicListArgs {
    ll::command::Optional<CommandRawText> search;
};

namespace {
ll::event::ListenerPtr listener, writeListener;
std::vector<std::shared_future<void>> backgroundWrites;

void refreshSchematicNames() {
    try {
        updateSuggestions<SchematicName>(schematic::listFiles());
    } catch (std::filesystem::filesystem_error const& error) {
        logger.warn(tr("storage.failed", error.what()));
    }
}

std::unique_ptr<ll::thread::ThreadPoolExecutor> schematicReader;
int integer(std::string_view value, int min = 1, int max = 512) {
    int result;
    auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), result);
    if (ec != std::errc{} || end != value.data() + value.size() || result < min || result > max) throw UserError(tr("advanced.bad_number", min, max));
    return result;
}

core::Vec3i selectionCenter(core::Box const& box) {
    auto middle = [](int min, int max) { return int((std::int64_t(min) + max) / 2); };
    return {middle(box.min.x, box.max.x), middle(box.min.y, box.max.y), middle(box.min.z, box.max.z)};
}

core::Box shapeBounds(core::Vec3i center, int rx, int rz, int bottom, int top) {
    auto offset = [](int coordinate, int delta) {
        auto value = std::int64_t(coordinate) + delta;
        if (!std::in_range<int>(value) || value == std::numeric_limits<int>::max()) {
            throw LocalizedError("advanced.shape_coordinates");
        }
        return int(value);
    };
    return {
        {offset(center.x, -rx), offset(center.y, bottom), offset(center.z, -rz)},
        {offset(center.x, rx), offset(center.y, top), offset(center.z, rz)}
    };
}

using SchematicSource = std::variant<CompoundTag, schematic::JavaStructure>;
using schematic::FileFormat;

bool javaFormat(FileFormat format) { return format == FileFormat::schem || format == FileFormat::litematic; }

struct SchematicPlacement {
    int dimension;
    core::Vec3i min;
    bool skipAir;
    bool entities;
};

std::string schematicFilename(std::filesystem::path const& path) {
    auto name = path.filename().u8string();
    return {name.begin(), name.end()};
}

class SchematicJob final : public exec::Job {
public:
    SchematicJob(mce::UUID owner, std::string filename, std::future<SchematicSource> read, std::optional<SchematicPlacement> placement)
    : mOwner(owner), mFilename(std::move(filename)), mRead(std::move(read)), mPlacement(placement) {}

    SchematicJob(mce::UUID owner, std::string filename, std::shared_future<void> write, std::shared_ptr<schematic::JavaWarnings> warnings)
    : mOwner(owner), mFilename(std::move(filename)), mWrite(std::move(write)), mWriteWarnings(std::move(warnings)) {}

    std::uint64_t total() const override { return mImport ? mImport->total() : 1; }
    std::uint64_t progress() const override { return mImport ? mImport->progress() : 0; }

    exec::JobState run(Level&, exec::Budget const& budget) override {
        try {
            if (mWrite.valid()) {
                if (mWrite.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return exec::JobState::running;
                try {
                    mWrite.get();
                    refreshSchematicNames();
                } catch (std::system_error const& error) {
                    if (error.code() != std::errc::file_exists) throw;
                    mError = tr("schematic.file_created");
                    return exec::JobState::failed;
                }
                return exec::JobState::done;
            }
            if (mRead.valid()) {
                if (mRead.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return exec::JobState::running;
                auto data = mRead.get();
                if (auto tag = std::get_if<CompoundTag>(&data)) mClipboard = schematic::deserialize(*tag, mSkipped);
                else mImport.emplace(std::get<schematic::JavaStructure>(std::move(data)));
            }
            if (mImport) {
                if (!mImport->step(budget)) return exec::JobState::running;
                mClipboard = mImport->clipboard();
            }
            if (!mPlacement) {
                if (auto* session = findSession(mOwner)) {
                    session->clipboard = std::move(mClipboard);
                    saveClipboard(mOwner);
                }
            }
            return exec::JobState::done;
        } catch (std::exception const&) {
            mError = currentErrorMessage();
            return exec::JobState::failed;
        }
    }

    void finish(Player* player, exec::JobEnd end) override {
        if (end == exec::JobEnd::cancelled && mWrite.valid() && writeListener) backgroundWrites.push_back(mWrite);
        if (!player) return;
        if (end == exec::JobEnd::failed) {
            player->sendMessage(mError);
            return;
        }
        if (end == exec::JobEnd::cancelled) {
            player->sendMessage(tr(mWrite.valid() ? "schematic.save_continues" : "schematic.cancelled"));
            return;
        }
        if (mSkipped) player->sendMessage(tr("schematic.unknown_blocks", mSkipped));
        auto warnings = mImport ? &mImport->warnings() : mWriteWarnings.get();
        if (warnings && (warnings->blocks || warnings->blockEntities || warnings->actors)) {
            player->sendMessage(tr("schematic.java_warnings", warnings->blocks, warnings->blockEntities, warnings->actors));
        }
        if (mPlacement) {
            if (int(player->getDimensionId()) != mPlacement->dimension) {
                player->sendMessage(tr("schematic.dimension_changed"));
                return;
            }
            if (!placeStructure(*player, Feedback(*player), std::move(mClipboard), mPlacement->min,
                                mPlacement->skipAir, mPlacement->entities)) return;
        } else {
            player->sendMessage(tr("schematic.done"));
        }
        rememberRecent(getSession(*player).menu.recentSchematics, mFilename);
    }

private:
    mce::UUID mOwner;
    std::string mFilename;
    std::future<SchematicSource> mRead;
    std::optional<SchematicPlacement> mPlacement;
    std::shared_future<void> mWrite;
    std::shared_ptr<schematic::JavaWarnings> mWriteWarnings;
    std::optional<schematic::JavaImport> mImport;
    size_t mSkipped = 0;
    std::shared_ptr<edit::Clipboard const> mClipboard;
};

std::unique_ptr<exec::Job> saveSchematic(
    mce::UUID owner, std::filesystem::path const& path, FileFormat format,
    std::shared_ptr<edit::Clipboard const> clipboard, bool overwrite
) {
    auto warnings = javaFormat(format) ? std::make_shared<schematic::JavaWarnings>() : nullptr;
    auto write = storage::queueBytes(path, [clipboard = std::move(clipboard), format, warnings] {
        if (warnings) return schematic::writeJavaStructure(*clipboard, format == FileFormat::litematic, *warnings);
        return schematic::serialize(*clipboard, format == FileFormat::mcstructure).toBinaryNbt();
    }, {}, overwrite);
    return std::make_unique<SchematicJob>(owner, schematicFilename(path), std::move(write), std::move(warnings));
}

std::future<SchematicSource> readSchematic(std::filesystem::path const& path, FileFormat format) {
    if (!schematicReader) schematicReader = std::make_unique<ll::thread::ThreadPoolExecutor>("CreatorX Schematic", 2);
    auto task = std::make_shared<std::packaged_task<SchematicSource()>>(
        [path, format, write = storage::pendingWrite(path), limit = config.limits.maxSelectionVolume]() -> SchematicSource {
            if (write.valid()) write.get();
            if (!std::filesystem::is_regular_file(path)) throw LocalizedError("schematic.missing");
            if (javaFormat(format)) return schematic::readJavaStructure(path, format == FileFormat::litematic, limit);
            if (std::filesystem::file_size(path) > 256ull * 1024 * 1024) throw LocalizedError("schematic.too_large");
            return storage::readNbt(path);
        }
    );
    auto read = task->get_future();
    schematicReader->execute([task] { (*task)(); });
    return read;
}

bool runSchematic(
    Player& player, Feedback const& output, std::string_view action, std::string name, std::string extension,
    bool skipAir, bool entities, bool confirmed
) {
    auto path = schematic::path(name, extension);
    auto format = schematic::fileFormat(path);
    auto owner = player.getUuid();
    auto dimension = int(player.getDimensionId());
    std::string error;
    if (!exec::canSubmit(owner, error)) {
        output.error(error);
        return false;
    }

    bool deleting = action == "delete";
    bool writing = action == "save" || action == "export";
    std::shared_ptr<edit::Clipboard const> clipboard;
    core::CuboidSelection* selection = nullptr;
    if (action == "save") {
        clipboard = getSession(player).clipboard;
        if (!clipboard) throw LocalizedError("clipboard.empty");
    } else if (action == "export") {
        selection = completeSelection(player, output);
        if (!selection) return false;
    }
    if (!confirmed && (deleting || writing)) {
        bool exists = storage::pendingWrite(path).valid() || std::filesystem::exists(path);
        if (deleting && !exists) throw LocalizedError("schematic.missing");
        if (exists) {
            auto filename = path.filename().u8string();
            ll::form::ModalForm form(
                std::string(tr(deleting ? "menu.schem_delete" : "schematic.overwrite")),
                tr(deleting ? "menu.schem_delete_confirm" : "schematic.overwrite_confirm",
                   std::string(filename.begin(), filename.end())),
                std::string(tr("menu.confirm_yes")), std::string(tr("menu.confirm_no"))
            );
            bool sent = form.sendTo(player, [
                action = std::string(action), name = std::move(name), extension = std::move(extension), skipAir, entities
            ](Player& target, ll::form::ModalFormResult result, ll::form::FormCancelReason) {
                if (result != ll::form::ModalFormSelectedButton::Upper) {
                    target.sendMessage(tr("schematic.cancelled"));
                    return;
                }
                if (target.getCommandPermissionLevel() < CommandPermissionLevel::GameDirectors) {
                    target.sendMessage(tr("command.no_permission"));
                    return;
                }
                executeSchematic(target, Feedback(target), action, name, extension, skipAir, entities, true);
            });
            if (!sent) output.error(tr("schematic.confirm_failed"));
            return sent;
        }
    }

    std::unique_ptr<exec::Job> job;
    if (action == "save") {
        job = saveSchematic(owner, path, format, std::move(clipboard), confirmed);
    } else if (action == "export") {
        job = edit::makeCopy(owner, dimension, *selection->box(), {}, {}, {}, entities,
            [owner, path, format, confirmed](std::shared_ptr<edit::Clipboard const> clipboard) {
                return saveSchematic(owner, path, format, std::move(clipboard), confirmed);
            }
        );
    } else if (action == "load" || action == "place") {
        std::optional<SchematicPlacement> placement;
        if (action == "place") {
            auto feet = player.getFeetBlockPos();
            placement = SchematicPlacement{dimension, {feet.x, feet.y, feet.z}, skipAir, entities};
        } else {
            getSession(player);
        }
        job = std::make_unique<SchematicJob>(owner, schematicFilename(path), readSchematic(path, format), placement);
    } else if (action == "delete") {
        storage::waitForWrite(path);
        if (!std::filesystem::remove(path)) throw LocalizedError("schematic.missing");
        auto& menu = getSession(player).menu;
        auto filename = schematicFilename(path);
        std::erase(menu.recentSchematics, filename);
        std::erase(menu.favoriteSchematics, filename);
        refreshSchematicNames();
        output.success(tr("schematic.done"));
        return true;
    } else {
        throw LocalizedError("schematic.usage");
    }

    if (exec::submitJob(player, std::move(job), error)) return true;
    output.error(error);
    return false;
}

void runSchematicFile(Player& player, Feedback const& output, std::string_view action, std::string_view raw) {
    auto allowed = action == "place" ? "ae" : action == "export" ? "e" : "";
    auto args = parseFlags(raw, allowed, "schematic.usage", output);
    if (!args) return;
    auto const& tokens = args->positional;
    if (tokens.empty() || tokens.size() > 2) throw LocalizedError("schematic.usage");
    auto file = tokens.front();
    if (file.size() >= 2 && file.front() == '"' && file.back() == '"') file = file.substr(1, file.size() - 2);
    std::string format = tokens.size() == 2 ? std::string(tokens[1])
        : action == "export" || action == "place" ? "mcstructure" : "cxs";
    executeSchematic(player, output, action, std::string(file), std::move(format), args->has('a'), args->has('e'));
}

void execute(
    Player& player, Feedback const& output, std::string_view name, std::string_view raw,
    std::optional<std::string_view> suppliedMask
) {
    bool transfer = name == "move" || name == "stack";
    bool sphere = name == "sphere" || name == "hsphere";
    bool region = name == "hollow" || name == "overlay" || name == "center";
    auto allowed = transfer ? "asem" : sphere ? "crm" : region ? "m"
                 : name == "distr" ? "c" : name == "count" ? "" : "cm";
    auto args = parseFlags(raw, allowed, "help." + std::string(name), output, suppliedMask);
    if (!args) return;
    auto const& tokens = args->positional;
    if (transfer) {
        auto selection = completeSelection(player, output);
        if (!selection) return;
        int amount = 1;
        size_t cursor = 0;
        if (!tokens.empty() && tokens[0].find_first_not_of("0123456789") == std::string_view::npos) {
            amount = integer(tokens[cursor++], 1, 4096);
        }
        auto direction = core::Direction::me;
        if (cursor < tokens.size()) {
            auto parsed = magic_enum::enum_cast<core::Direction>(tokens[cursor++]);
            if (!parsed || cursor != tokens.size()) throw LocalizedError("advanced.transfer_usage");
            direction = *parsed;
        }
        if (direction == core::Direction::me) direction = facingDirection(player);
        auto dir = directionOffset(direction, 1);
        std::optional<edit::Mask> mask;
        if (args->mask) {
            std::string error;
            mask = edit::Mask::parse(*args->mask, player, error);
            if (!mask) throw UserError(error);
        }
        auto source=*selection->box();
        auto size=source.size();
        bool move=name=="move";
        core::Vec3i offset = move ? core::Vec3i{dir.x*amount,dir.y*amount,dir.z*amount} : core::Vec3i{dir.x*size.x,dir.y*size.y,dir.z*size.z};
        int copies=move ? 1 : amount;
        auto delta=core::Vec3i{offset.x*copies,offset.y*copies,offset.z*copies};
        auto destination=source.shifted(delta);
        auto const& height=*player.getDimension().mHeightRange;
        if(destination.min.y<height.mMin || destination.max.y>=height.mMax) throw LocalizedError("clipboard.out_of_height");
        auto changed=source.volume()*(copies+(move ? 1 : 0));
        auto job = edit::makeTransfer(
            player.getUuid(), player.getDimensionId(), source, offset, copies, move, args->has('a'), std::move(mask), args->has('e')
        );
        std::function<void(Player&)> follow;
        if (args->has('s')) {
            auto selected=*selection;
            selected.shift(delta);
            follow=[selected=std::move(selected)](Player& target) {selectRegion(target,selected);};
        }
        submitEditJob(player,output,std::move(job),changed,std::move(follow));
        return;
    }
    if (name == "distr" && !tokens.empty()) throw LocalizedError("help.distr");
    if (name == "distr" && args->has('c')) {
        auto clipboard = getSession(player).clipboard;
        if (!clipboard) throw LocalizedError("clipboard.empty");
        std::string error;
        if(!exec::submitJob(player,edit::makeClipboardInspect(player.getUuid(),std::move(clipboard)),error)) output.error(error);
        return;
    }
    if (name == "count" || name == "distr") {
        auto selection = completeSelection(player, output);
        if (!selection) return;
        std::optional<edit::Mask> mask;
        if (name == "count") {
            std::string error;
            mask = edit::Mask::parse(raw, player, error);
            if (!mask) throw UserError(error);
        }
        auto job = edit::makeInspect(player.getUuid(), player.getDimensionId(), *selection->box(), std::move(mask));
        std::string error;
        if (!exec::submitJob(player, std::move(job), error)) {
            output.error(error);
        } else if (name == "count" && raw != "#existing" && raw != "hand" && raw != "offhand") {
            rememberRecent(getSession(player).recentMasks, raw);
        }
        return;
    }
    core::Box box;
    edit::EditFilter filter;
    std::string patternText;
    auto maskText = args->mask.value_or(std::string_view{});
    bool neighbors=false;
    if (region) {
        auto selection = completeSelection(player, output);
        if (!selection) return;
        box = *selection->box();
        if (name == "hollow") {
            bool hasThickness=!tokens.empty() && tokens[0].find_first_not_of("0123456789")==std::string_view::npos;
            int thickness=hasThickness ? integer(tokens[0]) : 1;
            patternText = args->join(hasThickness ? 1 : 0);
            if (patternText.empty()) patternText = "air";
            filter = [box, thickness](BlockSource&, core::Vec3i p) {
                if(box.region) {
                    for(int n=1;n<=thickness;++n) for(auto offset:{core::Vec3i{n,0,0},core::Vec3i{-n,0,0},core::Vec3i{0,n,0},core::Vec3i{0,-n,0},core::Vec3i{0,0,n},core::Vec3i{0,0,-n}})
                        if(!box.contains(p+offset)) return false;
                    return true;
                }
                return p.x >= box.min.x + thickness && p.x <= box.max.x - thickness
                    && p.y >= box.min.y + thickness && p.y <= box.max.y - thickness
                    && p.z >= box.min.z + thickness && p.z <= box.max.z - thickness;
            };
        } else if (name == "center") {
            patternText = args->join();
            auto center = selectionCenter(box);
            box = {center, center};
            filter = [](BlockSource&, core::Vec3i) { return true; };
        } else {
            patternText = args->join();
            auto original = box;
            ++box.max.y;
            if(original.region) box.region=[original](core::Vec3i p) {return original.contains(p) || original.contains(p-core::Vec3i{0,1,0});};
            auto heights = std::make_shared<std::map<std::pair<int,int>, int>>();
            filter = [original, heights](BlockSource& region, core::Vec3i p) {
                auto key = std::pair{p.x, p.z};
                auto [it, inserted] = heights->try_emplace(key, original.min.y - 2);
                if (inserted) for (int y = original.max.y; y >= original.min.y; --y) {
                    if (original.contains({p.x,y,p.z}) && region.getBlock({p.x, y, p.z})._isSolid()) { it->second = y; break; }
                }
                return p.y == it->second + 1;
            };
        }
    } else {
        size_t argument = 1;
        while (argument < tokens.size() && (tokens[argument - 1].ends_with(',') || tokens[argument].starts_with(','))) ++argument;
        if (tokens.size() <= argument) throw LocalizedError("advanced.shape_usage");
        patternText = args->join(0, argument);
        auto extent = tokens[argument++];
        bool cylinder = name == "cyl" || name == "hcyl";
        bool hollow = name.starts_with('h');
        int height = 1;
        if (cylinder && argument < tokens.size()) height = integer(tokens[argument++], 1, 2048);
        if (argument != tokens.size()) throw LocalizedError("advanced.shape_usage");
        bool raised = args->has('r'), atSelection = args->has('c');
        auto feet = player.getFeetBlockPos();
        core::Vec3i center{feet.x, feet.y, feet.z};
        if (atSelection) {
            auto* selection = completeSelection(player, output);
            if (!selection) return;
            center = selectionCenter(*selection->box());
        }
        if (sphere || cylinder) {
            std::vector<int> radii;
            auto values = extent;
            for (;;) {
                auto comma = values.find(',');
                radii.push_back(integer(values.substr(0, comma)));
                if (comma == std::string_view::npos) break;
                values.remove_prefix(comma + 1);
            }
            if (radii.size() > (sphere ? 3u : 2u)) throw LocalizedError("advanced.shape_usage");
            int rx = radii[0], ry = sphere && radii.size() > 1 ? radii[1] : radii[0];
            int rz = radii.size() > (sphere ? 2u : 1u) ? radii.back() : radii[0];
            int cy = raised ? ry : 0;
            box = shapeBounds(center, rx, rz, sphere ? cy - ry : 0, sphere ? cy + ry : height - 1);
            auto inside = [=](core::Vec3i p) {
                double x = double(p.x)/(rx+0.5), z = double(p.z)/(rz+0.5);
                double y = sphere ? double(p.y-cy)/(ry+0.5) : 0;
                return x*x+y*y+z*z <= 1;
            };
            filter = [=](BlockSource&, core::Vec3i p) {
                p = p - center;
                if (!inside(p)) return false;
                if (!hollow) return true;
                return !inside(p+core::Vec3i{1,0,0}) || !inside(p+core::Vec3i{-1,0,0})
                    || !inside(p+core::Vec3i{0,0,1}) || !inside(p+core::Vec3i{0,0,-1})
                    || (sphere && (!inside(p+core::Vec3i{0,1,0}) || !inside(p+core::Vec3i{0,-1,0})));
            };
        } else {
            int layers = integer(extent);
            box = shapeBounds(center, layers - 1, layers - 1, 0, layers - 1);
            filter = [=](BlockSource&, core::Vec3i p) {
                p = p - center;
                int extent = layers - 1 - p.y;
                int distance = std::max(std::abs(p.x), std::abs(p.z));
                return hollow ? distance == extent : distance <= extent;
            };
        }
    }
    auto const& range = *player.getDimension().mHeightRange;
    if (box.min.y < range.mMin || box.max.y >= range.mMax) throw LocalizedError("clipboard.out_of_height");
    if (box.volume() > config.limits.maxSelectionVolume) throw UserError(tr("selection.too_large", config.limits.maxSelectionVolume));
    std::string error;
    auto pattern = edit::Pattern::parse(patternText, player, error);
    if (!pattern) throw UserError(error);
    if (!maskText.empty()) {
        auto mask = edit::Mask::parse(maskText, player, error);
        if (!mask) throw UserError(error);
        neighbors=mask->needsNeighbors();
        filter = [shape = std::move(filter), mask = std::move(*mask)](BlockSource& region, core::Vec3i p) {
            return shape(region, p) && mask.test(region.getBlock({p.x, p.y, p.z}),region,p);
        };
    }
    auto job = edit::makeComputedEdit(player.getUuid(), player.getDimensionId(), box, std::move(*pattern), std::move(filter), std::string(name),neighbors);
    submitEditJob(player, output, std::move(job), box.volume(), [pattern = std::string(patternText), mask = std::string(maskText)](Player& target) {
        if (pattern != "hand" && pattern != "offhand") rememberRecent(getSession(target).recentPatterns, pattern);
        if (!mask.empty()) rememberRecent(getSession(target).recentMasks, mask);
    });
}
void registerSchematicCommands(ll::command::CommandHandle& handle, bool subcommand) {
    auto menu = handle.overload();
    if (subcommand) (void)menu.text("schem");
    menu.execute([](CommandOrigin const& origin, CommandOutput& output) {
        if (auto* player = getCommandPlayer(origin, output)) {
            ui::openSchematicMenu(*player);
            output.success(tr("menu.opened"));
        }
    });

    auto list = handle.overload<SchematicListArgs>();
    if (subcommand) (void)list.text("schem");
    list.text("list").optional("search").execute(
        [](CommandOrigin const& origin, CommandOutput& output, SchematicListArgs const& args) {
            if (!isConsole(origin) && !getCommandPlayer(origin, output)) return;
            try {
                auto tokens = edit::splitTokens(args.search ? args.search->mText : std::string_view{});
                output.success(schematic::list(tokens.empty() ? std::string_view{} : tokens.front()));
            } catch (std::exception const&) {
                output.error(currentErrorMessage());
            }
        }
    );

    for (std::string_view action : {"export", "place", "save", "load", "delete"}) {
        auto run = [action](CommandOrigin const& origin, CommandOutput& output, std::string_view text) {
            if (auto* player = getCommandPlayer(origin, output)) {
                try {
                    runSchematicFile(*player, output, action, text);
                } catch (std::exception const&) {
                    output.error(currentErrorMessage());
                }
            }
        };
        subOverload<SchematicFileArgs>(handle, "schem", subcommand).text(action).required("file").optional("options")
            .execute([run](CommandOrigin const& origin, CommandOutput& output, SchematicFileArgs const& args) {
                if (args.file.find_first_not_of(" \t") == std::string::npos) {
                    output.error(tr("schematic.invalid_name"));
                    return;
                }
                std::string file = args.file;
                if (file.find(' ') != std::string::npos && !file.starts_with('"')) file = '"' + file + '"';
                if (args.options) file += " " + args.options->mText;
                run(origin, output, file);
            });
        subOverload<AdvancedArgs>(handle, "schem", subcommand).text(action).required("arguments")
            .execute([run](CommandOrigin const& origin, CommandOutput& output, AdvancedArgs const& args) {
                run(origin, output, args.arguments->mText);
            });
    }
}

void registerAdvancedAction(ll::command::CommandHandle& handle, std::string_view name, bool subcommand) {
    using Origin = CommandOrigin const&;
    using Output = CommandOutput&;
    auto run = [name](Origin origin, Output output, std::string_view text, std::optional<std::string_view> mask = {}) {
        if (auto* player = getCommandPlayer(origin, output)) executeAdvanced(*player, output, name, text, mask);
    };
    if (name != "count" && name != "distr") {
        subOverload<MaskOptions>(handle, name, subcommand).text("-m").required("mask").optional("tail")
            .execute([run](Origin origin, Output output, MaskOptions const& args) {
                run(origin, output, args.tailText(), args.mask);
            });
    }
    if (name == "move" || name == "stack") {
        auto directed = [run](Origin origin, Output output, TransferArgs const& args) {
            std::string text;
            if (args.amount) text = std::to_string(*args.amount) + " ";
            text += magic_enum::enum_name(args.direction);
            if (args.flags) text += " " + args.flags->mText;
            run(origin, output, text);
        };
        subOverload<TransferArgs>(handle, name, subcommand).required("direction").optional("flags").execute(directed);
        subOverload<TransferArgs>(handle, name, subcommand).required("amount").required("direction").optional("flags").execute(directed);
    } else if (name == "count") {
        subOverload<MaskParams>(handle, name, subcommand).required("mask")
            .execute([run](Origin origin, Output output, MaskParams const& args) { run(origin, output, args.mask); });
    } else if (name != "distr") {
        subOverload<BlockWithOptions>(handle, name, subcommand).required("block").optional("options")
            .execute([run](Origin origin, Output output, BlockWithOptions const& args) {
                run(origin, output, args.arguments());
            });
        if (name == "hollow") {
            subOverload<HollowArgs>(handle, name, subcommand).required("thickness").required("block").optional("flags")
                .execute([run](Origin origin, Output output, HollowArgs const& args) {
                    auto text = std::to_string(args.thickness) + " " + args.block;
                    if (args.flags) text += " " + args.flags->mText;
                    run(origin, output, text);
                });
        }
    }
    // 保留原始文本入口，允许前置开关、复杂图案和带空格的掩码。
    subOverload<AdvancedArgs>(handle, name, subcommand).optional("arguments")
        .execute([run](Origin origin, Output output, AdvancedArgs const& args) {
            run(origin, output, args.arguments ? std::string_view(args.arguments->mText) : std::string_view{});
        });
}

void registerCommands(CommandRegistry& registry) {
    auto& registrar = ll::command::CommandRegistrar::getServerInstance();
    auto description = std::string(tr("command.cx"));
    auto& root = registrar.getOrCreateCommand("cx", description, CommandPermissionLevel::GameDirectors);
    refreshSchematicNames();
    registerSchematicCommands(root, true);
    if (shortCommandAvailable(registry, "schem")) {
        registerSchematicCommands(registrar.getOrCreateCommand("schem", description, CommandPermissionLevel::GameDirectors), false);
    }
    for (auto action : magic_enum::enum_values<AdvancedAction>()) {
        auto name = magic_enum::enum_name(action);
        registerAdvancedAction(root, name, true);
        if (shortCommandAvailable(registry, name)) {
            auto& command = registrar.getOrCreateCommand(std::string(name), description, CommandPermissionLevel::GameDirectors);
            registerAdvancedAction(command, name, false);
        }
    }
}
} // namespace
bool executeSchematic(
    Player& player, Feedback const& output, std::string_view action, std::string name, std::string format,
    bool skipAir, bool entities, bool confirmed
) {
    try {
        return runSchematic(player, output, action, std::move(name), std::move(format), skipAir, entities, confirmed);
    } catch (std::exception const&) {
        output.error(currentErrorMessage());
        return false;
    }
}

void executeAdvanced(
    Player& player, Feedback const& output, std::string_view operation, std::string_view arguments,
    std::optional<std::string_view> mask
) {
    try { execute(player, output, operation, arguments, mask); }
    catch (std::exception const&) { output.error(currentErrorMessage()); }
}
void enableAdvancedCommands() {
    // 取消保存只会停止等待，后台写入完成后仍要刷新文件名。
    writeListener = ll::event::EventBus::getInstance().emplaceListener<ll::event::ServerLevelTickEvent>([](auto&) {
        if (std::erase_if(backgroundWrites, [](auto const& write) {
            return write.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        })) refreshSchematicNames();
    });
    listener = ll::event::EventBus::getInstance().emplaceListener<ll::event::ServerCommandRegisterEvent>(
        [](auto& event) { registerCommands(event.commandRegistry()); },
        ll::event::EventPriority::Low
    );
    if (auto registry = ll::service::getCommandRegistry(false)) registerCommands(*registry);
}
void disableAdvancedCommands() {
    if (listener) ll::event::EventBus::getInstance().removeListener(listener);
    listener.reset();
    if (writeListener) ll::event::EventBus::getInstance().removeListener(writeListener);
    writeListener.reset();
    backgroundWrites.clear();
    schematicReader.reset();
}
} // namespace creatorx
