#include "I18n/Errors.h"
#include "edit/ChangeSet.h"
#include "edit/Biome.h"

#include "mod/Global.h"
#include "storage/Nbt.h"
#include <chrono>
#include <atomic>
#include <optional>
#include <utility>
#include <fmt/chrono.h>

#include "mc/deps/nbt/CompoundTag.h"
#include "mc/world/item/SaveContext.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/ChunkBlockPos.h"
#include "mc/world/level/ChunkPos.h"
#include "mc/world/level/biome/Biome.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/BlockChangeContext.h"
#include "mc/world/level/block/BlockType.h"
#include "mc/world/level/block/actor/BlockActor.h"
#include "mc/world/level/block/actor/BlockActorType.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/Level.h"
#include "mc/world/actor/Actor.h"
#include "mc/legacy/ActorUniqueID.h"

namespace creatorx::edit {
namespace {

std::optional<core::Vec3i> secondPartOffset(Block const& block) {
    auto const& tag = *block.mSerializationId;
    if (!tag.contains("states")) return std::nullopt;
    auto const& states = tag["states"].get<CompoundTag>();
    if (states.contains("upper_block_bit")) return core::Vec3i{0, bool(states["upper_block_bit"]) ? -1 : 1, 0};
    if (states.contains("head_piece_bit") && states.contains("direction")) {
        static constexpr core::Vec3i direction[]{{0,0,1}, {-1,0,0}, {0,0,-1}, {1,0,0}};
        auto offset = direction[int(states["direction"]) & 3];
        return bool(states["head_piece_bit"]) ? core::Vec3i{} - offset : offset;
    }
    return std::nullopt;
}

std::optional<bool> hasSecondPart(BlockSource& region, core::Vec3i pos, Block const& block, core::Vec3i offset) {
    auto other = pos + offset;
    BlockPos otherPos{other.x, other.y, other.z};
    if (((pos.x >> 4) != (other.x >> 4) || (pos.z >> 4) != (other.z >> 4))
        && !region.getChunkSource().getAvailableChunk(ChunkPos{otherPos})) return std::nullopt;
    auto const& adjacent = region.getBlock(otherPos);
    return &adjacent.getBlockType() == &block.getBlockType()
        && secondPartOffset(adjacent) == core::Vec3i{} - offset;
}

int updateFlags(BlockSource& region, core::Vec3i pos, Block const& oldBlock, Block const& newBlock) {
    // 1 通知邻居，2 同步客户端。第一半拆除或就位时先只同步。
    if (!config.performance.physics) return 2;
    auto oldOffset = secondPartOffset(oldBlock);
    auto newOffset = secondPartOffset(newBlock);
    bool samePart = &oldBlock.getBlockType() == &newBlock.getBlockType() && oldOffset == newOffset;
    if (oldOffset && !samePart && hasSecondPart(region, pos, oldBlock, *oldOffset).value_or(true)) return 2;
    if (newOffset && !hasSecondPart(region, pos, newBlock, *newOffset).value_or(false)) return 2;
    return 3;
}

} // namespace

std::uint32_t ChangeSet::Pool::indexOf(Block const& block) {
    auto [it, inserted] = indices.try_emplace(&block, std::uint32_t(blocks.size()));
    if (inserted) blocks.push_back(&block);
    return it->second;
}

std::int32_t ChangeSet::Pool::addEntity(std::unique_ptr<CompoundTag> tag) {
    if (!tag) return -1;
    entities.push_back(std::move(tag));
    return std::int32_t(entities.size() - 1);
}

ChangeSet::ChangeSet(int dimension) : mDimension(dimension), mPool(std::make_shared<Pool>()) {
    created = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

CompoundTag ChangeSet::serialize() const {
    if (!mPool) return storage::readNbt(mDiskPath);
    using storage::Nbt;
    CompoundTag tag;
    tag["dimension"] = mDimension;
    tag["label"] = label;
    tag["created"] = created;
    auto palette = Nbt::array();
    for (auto block : mPool->blocks) palette.push_back(*block->mSerializationId);
    tag["palette"] = std::move(palette);
    auto entities = Nbt::array();
    for (auto const& entity : mPool->entities) entities.push_back(*entity);
    tag["entities"] = std::move(entities);
    IntArrayTag entries;
    entries.reserve(mEntries.size()*9);
    for (auto const& e : mEntries) {
        entries.insert(entries.end(),{e.pos.x, e.pos.y, e.pos.z, int(e.oldBlock), int(e.oldExtra), int(e.newBlock), int(e.newExtra), e.oldEntity, e.newEntity});
    }
    tag["entries"] = std::move(entries);
    auto actors=Nbt::array();
    for(auto const& actor:mActors) actors.push_back(Nbt::object({
        {"pos",storage::vector(actor.pos)},{"id",actor.id},{"added",actor.added},{"nbt",*actor.tag}
    }));
    tag["actors"]=std::move(actors);
    auto biomes = Nbt::array();
    for (auto const& entry : mBiomes) biomes.push_back(Nbt::object({
        {"pos", storage::vector(entry.pos)}, {"old", entry.oldBiome}, {"new", entry.newBiome}
    }));
    tag["biomes"] = std::move(biomes);
    return tag;
}

ChangeSet ChangeSet::deserialize(CompoundTag const& tag) {
    ChangeSet result{int(tag["dimension"])};
    result.label = std::string(std::string_view(tag["label"]));
    result.created = tag["created"].get<std::int64_t>();
    for (auto const& item : tag["palette"].get<ListTag>()) {
        auto block = Block::tryGetFromRegistry(item.get<CompoundTag>());
        if (!block) throw LocalizedError("history.unknown_block");
        result.mPool->indices.emplace(block.as_ptr(), std::uint32_t(result.mPool->blocks.size()));
        result.mPool->blocks.push_back(block.as_ptr());
    }
    for (auto const& entity : tag["entities"].get<ListTag>()) {
        result.mPool->entities.push_back(std::make_unique<CompoundTag>(entity.get<CompoundTag>()));
    }
    auto const& entries=tag["entries"].get<IntArrayTag>();
    if(entries.size()%9) throw LocalizedError("history.invalid_entry");
    for(size_t i=0;i<entries.size();i+=9) {
        auto e=entries.data()+i;
        Entry entry{{e[0],e[1],e[2]}, std::uint32_t(e[3]),std::uint32_t(e[4]),std::uint32_t(e[5]),std::uint32_t(e[6]),e[7],e[8]};
        auto blocks = result.mPool->blocks.size();
        auto entities = result.mPool->entities.size();
        if (entry.oldBlock >= blocks || entry.oldExtra >= blocks || entry.newBlock >= blocks || entry.newExtra >= blocks
            || entry.oldEntity < -1 || entry.newEntity < -1
            || (entry.oldEntity >= 0 && size_t(entry.oldEntity) >= entities)
            || (entry.newEntity >= 0 && size_t(entry.newEntity) >= entities)) throw LocalizedError("history.palette_index");
        result.mEntries.push_back(entry);
    }
    if(tag.contains("actors")) for(auto const& value:tag["actors"].get<ListTag>()) {
        auto const& actor=value.get<CompoundTag>();
        result.mActors.push_back({storage::vector(actor["pos"]),actor["id"].get<std::int64_t>(),bool(actor["added"]),std::make_shared<CompoundTag>(actor["nbt"].get<CompoundTag>())});
    }
    if (tag.contains("biomes")) for (auto const& value : tag["biomes"].get<ListTag>()) {
        auto const& entry = value.get<CompoundTag>();
        result.mBiomes.push_back({storage::vector(entry["pos"]), std::string(entry["old"]), std::string(entry["new"])});
    }
    return result;
}

bool ChangeSet::trySpill() {
    if (!mPool || empty()) return true;
    if (mDiskPath.empty()) persist();
    if (mWrite.valid()) {
        if (mWrite.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
        mWrite.get();
    }
    std::vector<Entry>{}.swap(mEntries);
    std::vector<ActorEntry>{}.swap(mActors);
    std::vector<BiomeEntry>{}.swap(mBiomes);
    mPool.reset();
    return true;
}

void ChangeSet::persist() {
    if (empty()) return;
    if (!mDiskPath.empty()) {
        if (!mWrite.valid() || mWrite.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        try {
            mWrite.get();
            return;
        } catch (std::exception const&) {
            // 上一次写入失败，保留的内存记录可以重新提交。
            mDiskPath.clear();
        }
    }
    static std::atomic_uint64_t sequence{0};
    auto nonce=std::chrono::system_clock::now().time_since_epoch().count();
    auto path = storage::dataDir() / "history-cache" / fmt::format("{}-{}.nbt", nonce, ++sequence);
    mWrite=storage::queueNbt(path, serialize());
    mStoredSize = size();
    mDiskPath = std::move(path);
}

CompoundTag ChangeSet::reference() {
    persist();
    CompoundTag tag;
    tag["file"]=mDiskPath.filename().string();
    tag["size"]=std::int64_t(size());
    tag["dimension"]=mDimension;
    tag["label"]=label;
    tag["created"]=created;
    if (stroke) tag["stroke"] = stroke;
    return tag;
}

ChangeSet ChangeSet::fromReference(CompoundTag const& tag) {
    ChangeSet result{int(tag["dimension"])};
    std::string file{std::string_view(tag["file"])};
    if(std::filesystem::path(file).filename()!=file) throw LocalizedError("history.invalid_file");
    result.mDiskPath=storage::dataDir()/"history-cache"/file;
    result.mStoredSize=tag["size"].get<size_t>();
    result.label=std::string(std::string_view(tag["label"]));
    result.created=tag["created"].get<std::int64_t>();
    if (tag.contains("stroke")) result.stroke = tag["stroke"].get<std::int64_t>();
    result.mPool.reset();
    return result;
}

void ChangeSet::ensureLoaded() {
    if (mPool) return;
    if (mWrite.valid()) mWrite.get();
    auto path = mDiskPath;
    auto restored = deserialize(storage::readNbt(path));
    restored.mStoredSize = restored.size();
    restored.mDiskPath = std::move(path);
    restored.stroke = stroke;
    *this = std::move(restored);
}

void ChangeSet::record(
    core::Vec3i                  pos,
    Block const&                 oldBlock,
    Block const&                 oldExtra,
    std::unique_ptr<CompoundTag> oldEntity,
    Block const&                 newBlock,
    Block const&                 newExtra,
    CompoundTag const*           newEntity
) {
    mDiskPath.clear();
    mEntries.push_back({
        pos,
        mPool->indexOf(oldBlock),
        mPool->indexOf(oldExtra),
        mPool->indexOf(newBlock),
        mPool->indexOf(newExtra),
        mPool->addEntity(std::move(oldEntity)),
        mPool->addEntity(newEntity ? newEntity->clone() : nullptr),
    });
}

void ChangeSet::recordActor(core::Vec3i pos,std::int64_t id,CompoundTag tag,bool added) {
    mDiskPath.clear();
    mActors.push_back({pos,id,added,std::make_shared<CompoundTag>(std::move(tag))});
}

void ChangeSet::recordBiome(core::Vec3i pos, std::string oldBiome, std::string newBiome) {
    mDiskPath.clear();
    mBiomes.push_back({pos, std::move(oldBiome), std::move(newBiome)});
}

bool ChangeSet::conflicts(BlockSource& region, size_t index, bool undo) const {
    auto p = position(index);
    BlockPos pos{p.x, p.y, p.z};
    if (isBiome(index)) {
        if (p.y < region.getMinHeight() || p.y >= region.getMaxHeight()) return false;
        auto const& entry = mBiomes[index - mEntries.size() - mActors.size()];
        auto* chunk = region.getChunk(ChunkPos{pos});
        if (!chunk) return false;
        auto const& current = chunk->getBiome(ChunkBlockPos{pos, region.getMinHeight()});
        return current.mHash->getString() != (undo ? entry.newBiome : entry.oldBiome);
    }
    if (index >= mEntries.size()) return false;

    // 撤销前应当仍是上次写入的新值，重做前应当是撤销恢复的旧值。
    auto const& entry = mEntries[index];
    if (&region.getBlock(pos) != mPool->blocks[undo ? entry.newBlock : entry.oldBlock]
        || &region.getExtraBlock(pos) != mPool->blocks[undo ? entry.newExtra : entry.oldExtra]) return true;

    auto entity = undo ? entry.newEntity : entry.oldEntity;
    auto* actor = region.getBlockEntity(pos);
    if (entity < 0) return actor != nullptr;
    CompoundTag current;
    return !actor || !actor->save(current, SaveContext{}) || !current.equals(*mPool->entities[entity]);
}

void ChangeSet::apply(BlockSource& region, size_t index, bool undo) {
    if (isBiome(index)) {
        auto const& entry = mBiomes[index-mEntries.size()-mActors.size()];
        auto biome = findBiome(region.getLevel(), undo ? entry.oldBiome : entry.newBiome);
        if (!biome) throw LocalizedError("history.unknown_biome");
        writeBiome(region, entry.pos, *biome);
        return;
    }
    if(index>=mEntries.size()) {
        auto& actor=mActors[index-mEntries.size()];
        mDiskPath.clear();
        if(actor.added==undo) {
            if(auto existing=region.getLevel().fetchEntity(ActorUniqueID{actor.id},false)) if(!existing->isPlayer()) existing->remove();
        } else {
            auto tag=*actor.tag;
            tag.erase("UniqueID");
            auto spawned=region.spawnActor(tag);
            if(!spawned) throw LocalizedError("history.entity_restore");
            actor.id=spawned->getOrCreateUniqueID().rawID;
        }
        return;
    }
    auto const& entry  = mEntries[index];
    auto        block  = undo ? entry.oldBlock : entry.newBlock;
    auto        extra  = undo ? entry.oldExtra : entry.newExtra;
    auto        entity = undo ? entry.oldEntity : entry.newEntity;
    writeBlock(
        region,
        entry.pos,
        *mPool->blocks[block],
        *mPool->blocks[extra],
        entity < 0 ? nullptr : mPool->entities[entity].get(),
        nullptr
    );
}

ChangeSet ChangeSet::splitTail(size_t from) {
    ensureLoaded();
    mDiskPath.clear();
    ChangeSet tail(mDimension);
    tail.mPool = mPool;
    tail.label = label;
    tail.created = created;
    tail.stroke = stroke;
    if(from<mEntries.size()) {
        tail.mEntries.assign(mEntries.begin()+std::ptrdiff_t(from),mEntries.end());
        mEntries.resize(from);
        tail.mActors=std::move(mActors);
        tail.mBiomes=std::move(mBiomes);
    } else if (from < mEntries.size()+mActors.size()) {
        auto offset=from-mEntries.size();
        tail.mActors.assign(mActors.begin()+std::ptrdiff_t(offset),mActors.end());
        mActors.resize(offset);
        tail.mBiomes=std::move(mBiomes);
    } else {
        auto offset = from-mEntries.size()-mActors.size();
        tail.mBiomes.assign(mBiomes.begin()+std::ptrdiff_t(offset), mBiomes.end());
        mBiomes.resize(offset);
    }
    return tail;
}

bool writeBlock(
    BlockSource&       region,
    core::Vec3i        p,
    Block const&       block,
    Block const&       extra,
    CompoundTag const* entity,
    ChangeSet*         changes,
    Block const*       knownOldBlock
) {
    BlockPos    pos{p.x, p.y, p.z};
    auto const& oldBlock = knownOldBlock ? *knownOldBlock : region.getBlock(pos);
    auto const& oldExtra = region.getExtraBlock(pos);
    if (&oldBlock == &block && &oldExtra == &extra && !entity) return false;

    std::optional<CompoundTag> relocated;
    if(entity) {
        relocated=*entity;
        if(entity->contains("pairx") && entity->contains("x")) (*relocated)["pairx"]=int((*entity)["pairx"])+p.x-int((*entity)["x"]);
        if(entity->contains("pairz") && entity->contains("z")) (*relocated)["pairz"]=int((*entity)["pairz"])+p.z-int((*entity)["z"]);
        (*relocated)["x"]=p.x; (*relocated)["y"]=p.y; (*relocated)["z"]=p.z;
        entity=&*relocated;
    }

    std::unique_ptr<CompoundTag> oldEntity;
    if (changes && oldBlock.getBlockType().mBlockEntityType != BlockActorType::Undefined) {
        if (auto* actor = region.getBlockEntity(pos)) {
            oldEntity = std::make_unique<CompoundTag>();
            if (!actor->save(*oldEntity, SaveContext{})) oldEntity.reset();
        }
    }

    int                flags = updateFlags(region, p, oldBlock, block);
    BlockChangeContext context{};
    if (entity) {
        auto actor = BlockActor::create(*entity, pos);
        region.setBlock(pos, block, flags, actor, nullptr, context);
        if (actor) actor->refresh(region);
    } else if (&oldBlock != &block) {
        region.setBlock(pos, block, flags, nullptr, context);
    }
    // 换方块可能顺带清掉含水层，以写入后的实际状态为准。
    if (&region.getExtraBlock(pos) != &extra) region.setExtraBlock(pos, extra, flags);
    if (changes) {
        std::optional<CompoundTag> actualEntity;
        if (block.getBlockType().mBlockEntityType != BlockActorType::Undefined) {
            if (auto* actor = region.getBlockEntity(pos)) {
                actualEntity.emplace();
                if (!actor->save(*actualEntity, SaveContext{})) actualEntity.reset();
            }
        }
        changes->record(p, oldBlock, oldExtra, std::move(oldEntity), block, extra,
                       actualEntity ? &*actualEntity : nullptr);
    }
    return true;
}

void History::beginBrush(std::string const& item, int dimension) {
    auto now = std::chrono::steady_clock::now();
    bool continuing = !mUndo.empty() && mUndo.back().stroke && mUndo.back().dimension() == dimension
        && item == mLastBrush && now - mLastBrushTime <= std::chrono::seconds(1);
    mPendingStroke = continuing ? mUndo.back().stroke : std::chrono::system_clock::now().time_since_epoch().count();
    mLastBrush = item;
    mLastBrushTime = now;
}

bool History::push(ChangeSet changes) {
    changes.stroke = std::exchange(mPendingStroke, 0);
    bool continuing = !mUndo.empty() && changes.sameStroke(mUndo.back());
    if (!changes.stroke || (changes.empty() && !continuing)) endStroke();
    if (changes.empty()) return continuing;
    mRedo.clear();
    mUndo.push_back(std::move(changes));
    trim();
    return continuing;
}

void History::pushUndo(ChangeSet changes) {
    if (changes.empty()) return;
    mUndo.push_back(std::move(changes));
    trim();
}

void History::pushRedo(ChangeSet changes) {
    if (changes.empty()) return;
    mRedo.push_back(std::move(changes));
    trim();
}

namespace {
size_t stepCount(std::deque<ChangeSet> const& stack) {
    size_t count = 0;
    for (size_t i = 0; i < stack.size(); ++i) {
        if (!i || !stack[i].sameStroke(stack[i - 1])) ++count;
    }
    return count;
}

std::vector<ChangeSet> popBack(std::deque<ChangeSet>& stack, size_t count) {
    std::vector<ChangeSet> result;
    while (count-- && !stack.empty()) {
        do {
            result.push_back(std::move(stack.back()));
            stack.pop_back();
        } while (!stack.empty() && result.back().sameStroke(stack.back()));
    }
    return result;
}
} // namespace

size_t History::undoCount() const { return stepCount(mUndo); }
size_t History::redoCount() const { return stepCount(mRedo); }

std::vector<ChangeSet> History::popUndo(size_t count) { endStroke(); return popBack(mUndo, count); }

std::vector<ChangeSet> History::popRedo(size_t count) { endStroke(); return popBack(mRedo, count); }

void History::clear() {
    endStroke();
    mUndo.clear();
    mRedo.clear();
}

CompoundTag History::serialize() {
    CompoundTag tag;
    tag["version"] = 1;
    auto undo = storage::Nbt::array(), redo = storage::Nbt::array();
    for (auto& changes : mUndo) undo.push_back(changes.reference());
    for (auto& changes : mRedo) redo.push_back(changes.reference());
    // reference() 可能重新提交先前失败的写入，下一 tick 再检查内存预算。
    mSpillPending = true;
    tag["undo"] = std::move(undo);
    tag["redo"] = std::move(redo);
    return tag;
}

std::vector<std::shared_future<void>> History::pendingWrites() const {
    std::vector<std::shared_future<void>> result;
    for(auto stack:{&mUndo,&mRedo}) for(auto const& changes:*stack) if(auto write=changes.pendingWrite();write.valid()) result.push_back(std::move(write));
    return result;
}

void History::deserialize(CompoundTag const& tag) {
    if (int(tag["version"]) != 1) throw LocalizedError("history.version");
    std::deque<ChangeSet> undo, redo;
    for (auto const& changes : tag["undo"].get<ListTag>()) undo.push_back(ChangeSet::fromReference(changes.get<CompoundTag>()));
    for (auto const& changes : tag["redo"].get<ListTag>()) redo.push_back(ChangeSet::fromReference(changes.get<CompoundTag>()));
    mUndo = std::move(undo);
    mRedo = std::move(redo);
}

std::string History::describe() const {
    std::string result;
    auto describe=[&](auto const& stack,std::string_view heading) {
        result+=std::string(tr(heading))+"\n";
        size_t number=0;
        for(auto it=stack.rbegin();it!=stack.rend();) {
            size_t blocks = it->size();
            auto next = std::next(it);
            while (next != stack.rend() && it->sameStroke(*next)) blocks += (next++)->size();
            auto timestamp=std::time_t(it->created);
            std::tm time{};
            localtime_s(&time,&timestamp);
            result+=fmt::format("{}. {} | {} | {:%Y-%m-%d %H:%M:%S}\n",++number,tr("operation."+it->label),blocks,time);
            it = next;
        }
    };
    describe(mUndo,"history.undo_heading");
    describe(mRedo,"history.redo_heading");
    return result;
}

void History::trim() {
    for (auto steps = undoCount(); steps > config.history.size; --steps) {
        while (mUndo.size() > 1 && mUndo[0].sameStroke(mUndo[1])) mUndo.pop_front();
        mUndo.pop_front();
    }
    mSpillPending = false;
    size_t total = 0;
    for (auto const& changes : mUndo) total += changes.residentSize();
    for (auto const& changes : mRedo) total += changes.residentSize();
    size_t pending = 0;
    for (auto* stack : {&mRedo, &mUndo}) {
        for (auto& changes : *stack) {
            // 正在写盘的记录仍驻留内存，只在决定是否继续发起写入时扣除。
            if (total - pending <= config.history.maxBlocksInMemory) return;
            auto resident = changes.residentSize();
            try {
                if (changes.trySpill()) {
                    total -= resident;
                } else {
                    pending += resident;
                    mSpillPending = true;
                }
            } catch (std::exception const&) {
                // 写入线程已记录错误；下次保存索引时重试。
            }
        }
    }
}

} // namespace creatorx::edit
