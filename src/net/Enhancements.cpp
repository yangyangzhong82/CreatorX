#include "net/Enhancements.h"
#include "mod/Global.h"
#include "session/PlayerSession.h"
#include "exec/JobScheduler.h"
#include "input/BrushTools.h"
#include "ll/api/network/packet/Packet.h"
#include "ll/api/event/EventBus.h"
#include "ll/api/event/world/ServerLevelTickEvent.h"
#include "ll/api/service/Bedrock.h"
#include "ll/api/thread/ServerThreadExecutor.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/network/NetworkIdentifier.h"
#include "mc/network/ServerNetworkHandler.h"
#include "mc/server/ServerPlayer.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/Level.h"
#ifdef LL_PLAT_C
#include "ll/api/event/world/ClientLevelTickEvent.h"
#include "ll/api/event/client/ClientExitLevelEvent.h"
#include "ll/api/event/input/MouseInputEvent.h"
#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/gui/GuiData.h"
#include "mc/deps/input/MouseAction.h"
#include "mc/world/item/ItemStack.h"
#endif
#include <mutex>
#include <atomic>
#include <algorithm>
#include <chrono>

namespace creatorx {
namespace {
using namespace ll::network;
using Clock = std::chrono::steady_clock;
class StatusPacket final : public ll::network::Packet {
public:
    static constexpr std::string_view CustomPacketId = "creatorx:status";
    static constexpr uint PacketVersion = 1;
    static constexpr bool Optional = true;
    static constexpr PacketSide Side = PacketSide::Client;
    std::string text;
    std::string_view getName() const override { return CustomPacketId; }
    PacketRuntimeId getRuntimeId() const override { return getPacketRuntimeId<StatusPacket>; }
    static bool canSendTo(Player const& player) { return ll::network::Packet::canSendTo(getPacketRuntimeId<StatusPacket>,player); }
    void write(BinaryStream& stream) const override { stream.writeString(text,nullptr,nullptr); }
    Bedrock::Result<void> read(ReadOnlyBinaryStream& stream) override { return stream.getString(text,16384); }
};

class BrushBindingPacket final : public ll::network::Packet {
public:
    static constexpr std::string_view CustomPacketId = "creatorx:brush_binding";
    static constexpr uint PacketVersion = 2;
    static constexpr bool Optional = true;
    static constexpr PacketSide Side = PacketSide::Client;

    std::string item;
    BrushTool tool{};

    std::string_view getName() const override { return CustomPacketId; }
    PacketRuntimeId getRuntimeId() const override { return getPacketRuntimeId<BrushBindingPacket>; }
    void write(BinaryStream& stream) const override {
        stream.writeByte(static_cast<uchar>(tool), nullptr, nullptr);
        stream.writeString(item, nullptr, nullptr);
    }
    Bedrock::Result<void> read(ReadOnlyBinaryStream& stream) override {
        auto value = stream.getByte();
        if (!value) return nonstd::unexpected(value.error());
        tool = static_cast<BrushTool>(*value);
        return stream.getString(item, 4096);
    }
};

class BrushClickPacket final : public ll::network::Packet {
public:
    static constexpr std::string_view CustomPacketId = "creatorx:brush_click";
    static constexpr uint PacketVersion = 2;
    static constexpr bool Optional = true;
    static constexpr PacketSide Side = PacketSide::Server;

    BrushInput input{};
    std::string item;

    std::string_view getName() const override { return CustomPacketId; }
    PacketRuntimeId getRuntimeId() const override { return getPacketRuntimeId<BrushClickPacket>; }
    void write(BinaryStream& stream) const override {
        stream.writeByte(static_cast<uchar>(input), nullptr, nullptr);
        stream.writeString(item, nullptr, nullptr);
    }
    Bedrock::Result<void> read(ReadOnlyBinaryStream& stream) override {
        auto result = stream.getByte();
        if (!result) return nonstd::unexpected(result.error());
        input = static_cast<BrushInput>(*result);
        return stream.getString(item, 4096);
    }
};

class BrushClickHandler final : public IPacketHandler {
public:
    void handle(NetworkIdentifier const& source, NetEventCallback&, PacketSide, ll::network::Packet const& raw) const override {
        auto const& packet = static_cast<BrushClickPacket const&>(raw);
        ll::thread::ServerThreadExecutor::getDefault().execute([source, subId = packet.mSenderSubId,
                                                              input = packet.input, item = packet.item] {
            auto network = ll::service::getServerNetworkHandler(false);
            if (!network) return;
            if (auto* player = network->_getServerPlayer(source, subId)) {
                handleBrushInput(*player, input, item);
            }
        });
    }
} brushClickHandler;

ll::event::ListenerPtr serverTick;
#ifdef LL_PLAT_C
ll::event::ListenerPtr clientTick, exitListener, mouseListener;
std::mutex brushBindingMutex;
std::string boundBrushItem;
BrushTool boundTool{};
bool drawing = false;
Clock::time_point nextDab{};

class BrushBindingHandler final : public IPacketHandler {
public:
    void handle(NetworkIdentifier const&, NetEventCallback&, PacketSide, ll::network::Packet const& raw) const override {
        auto const& packet = static_cast<BrushBindingPacket const&>(raw);
        std::lock_guard lock(brushBindingMutex);
        boundBrushItem = packet.item;
        boundTool = packet.tool;
        drawing = false;
    }
} brushBindingHandler;

void resetBrushBinding() {
    std::lock_guard lock(brushBindingMutex);
    boundBrushItem.clear();
    drawing = false;
}

void sendBrushClick(ll::event::MouseInputEvent& event) {
    auto action = event.actionButtonId();
    if (action == MouseAction::ActionRight && event.buttonData() == MouseAction::DataUp) {
        std::lock_guard lock(brushBindingMutex);
        drawing = false;
        return;
    }
    bool wheel = action == MouseAction::ActionWheel;
    if (event.isCancelled() || (!wheel && event.buttonData() != MouseAction::DataDown)) return;
    if (!wheel && action != MouseAction::ActionLeft && action != MouseAction::ActionRight) return;
    auto client = ll::service::getClientInstance();
    if (!client || !client->isInGameInputEnabled()) return;
    auto* player = client->getLocalPlayer();
    if (!player) return;

    BrushClickPacket packet;
    if (!packet.canSendToServer()) return;
    {
        std::lock_guard lock(brushBindingMutex);
        if (boundBrushItem.empty() || brushItemKey(player->getSelectedItem()) != boundBrushItem) return;
        packet.item = boundBrushItem;
        if (wheel) {
            if (!hasRadius(boundTool) || !player->isSneaking() || !event.buttonData()) return;
            packet.input = event.buttonData() > 0 ? BrushInput::grow : BrushInput::shrink;
        } else if (action == MouseAction::ActionLeft) {
            if (!handlesLeft(boundTool)) return;
            packet.input = BrushInput::left;
        } else {
            packet.input = BrushInput::right;
            drawing = !isTool(boundTool);
            nextDab = Clock::now() + std::chrono::milliseconds(200);
        }
    }
    packet.mSenderSubId = player->getClientSubId();
    event.cancel();
    packet.sendToServer();
}

// 仅在按住时逐次采样，服务端不会在松开或断线后继续绘制。
void tickBrushInput() {
    std::unique_lock lock(brushBindingMutex);
    if (!drawing) return;
    auto client = ll::service::getClientInstance();
    auto* player = client && client->isInGameInputEnabled() ? client->getLocalPlayer() : nullptr;
    if (!player || brushItemKey(player->getSelectedItem()) != boundBrushItem) {
        drawing = false;
        return;
    }
    auto now = Clock::now();
    if (now < nextDab) return;
    nextDab = now + std::chrono::milliseconds(90);
    BrushClickPacket packet;
    packet.item = boundBrushItem;
    packet.input = BrushInput::held;
    packet.mSenderSubId = player->getClientSubId();
    lock.unlock();
    if (packet.canSendToServer()) packet.sendToServer();
}

std::atomic_bool hudEnabled=true,localCoordinates=true;
std::mutex hudMutex;
std::string hud;
std::string displayedHud;
Clock::time_point lastStatus;
Clock::time_point lastLocalActivity;

void clearDisplayedHud(GuiData& gui) {
    if (!displayedHud.empty() && *gui.mTitleMessage->mActionBarMessage == displayedHud) {
        gui.setActionBarMessage({}, std::nullopt);
    }
    displayedHud.clear();
}

void resetHud() {
    std::lock_guard lock(hudMutex);
    hud.clear();
    displayedHud.clear();
    lastStatus = {};
    lastLocalActivity = {};
}

class StatusHandler final : public IPacketHandler {
public:
    void handle(NetworkIdentifier const&, NetEventCallback&, PacketSide, ll::network::Packet const& raw) const override {
        std::lock_guard lock(hudMutex);
        hud=static_cast<StatusPacket const&>(raw).text;
        lastStatus=std::chrono::steady_clock::now();
    }
} handler;
#endif
}
bool hasEnhancedClient(Player const& player) { return StatusPacket::canSendTo(player); }

bool syncBrushBinding(Player const& player, std::string_view item, BrushTool tool) {
    BrushBindingPacket packet;
    if (!packet.canSendTo(player)) return false;
    packet.item = item;
    packet.tool = tool;
    packet.sendTo(player);
    return true;
}

void noteHudActivity(Player const& player) {
    getSession(player).lastHudActivity = Clock::now();
}

void setHudPreferences(Player const& player, bool show, int idleSeconds) {
    auto& session = getSession(player);
    session.showHud = show;
    session.hudIdleSeconds = std::clamp(idleSeconds, minHudIdleSeconds, maxHudIdleSeconds);
    session.lastHudActivity = Clock::now();
    if (!show && hasEnhancedClient(player)) {
        StatusPacket{}.sendTo(player);
        session.hudVisible = false;
    }
    saveSession(player.getUuid());
}

#ifdef LL_PLAT_C
void noteLocalHudActivity() {
    std::lock_guard lock(hudMutex);
    lastLocalActivity = Clock::now();
}
#endif

void registerEnhancementProtocol() {
    auto& registry=ll::network::PacketRegistrar::getInstance();
    registry.registerPacket("creatorx:status",getPacketRuntimeId<StatusPacket>,[] { return std::make_unique<StatusPacket>(); },StatusPacket::Side,StatusPacket::Optional);
    registry.registerPacket(BrushBindingPacket::CustomPacketId, getPacketRuntimeId<BrushBindingPacket>,
                            [] { return std::make_unique<BrushBindingPacket>(); }, BrushBindingPacket::Side,
                            BrushBindingPacket::Optional);
    registry.registerPacket(BrushClickPacket::CustomPacketId, getPacketRuntimeId<BrushClickPacket>,
                            [] { return std::make_unique<BrushClickPacket>(); }, brushClickHandler,
                            BrushClickPacket::Side, BrushClickPacket::Optional);
#ifdef LL_PLAT_C
    registry.registerHandler("creatorx:status",getPacketRuntimeId<StatusPacket>,handler,PacketSide::Client);
    registry.registerHandler(BrushBindingPacket::CustomPacketId, getPacketRuntimeId<BrushBindingPacket>,
                             brushBindingHandler, BrushBindingPacket::Side);
#endif
}
void refreshEnhancementOptions() {
#ifdef LL_PLAT_C
    hudEnabled=config.client.hud;
    localCoordinates=config.client.localCoordinates;
#endif
}
void enableEnhancements() {
    refreshEnhancementOptions();
    serverTick=ll::event::EventBus::getInstance().emplaceListener<ll::event::ServerLevelTickEvent>([ticks=0](auto& event) mutable {
        if (++ticks % 4) return;
        bool refreshAll = ticks == 20;
        if (refreshAll) ticks = 0;
        event.level().forEachPlayer(std::function<bool(Player&)>([refreshAll](Player& player) {
            if (!hasEnhancedClient(player)) return true;
            auto session=findSession(player.getUuid());
            if (!session) return true;
            auto brush = brushHud(player);
            if (!refreshAll && brush.empty() && !session->brushHudVisible) return true;
            session->brushHudVisible = !brush.empty();
            auto now = Clock::now();
            auto progress = exec::jobPercent(player.getUuid());
            if (progress) session->lastHudActivity = now;
            // 运行任务时由 JobScheduler 独占动作栏进度显示。
            bool visible = session->showHud && !progress
                && (!brush.empty() || (session->lastHudActivity != Clock::time_point{}
                && now - session->lastHudActivity < std::chrono::seconds(session->hudIdleSeconds)));
            if (!visible) {
                if (session->hudVisible != false) {
                    StatusPacket{}.sendTo(player);
                    session->hudVisible = false;
                }
                return true;
            }

            StatusPacket packet;
            packet.text = brush.empty() ? "CreatorX" : std::move(brush);
            if (session->dimension==int(player.getDimensionId())) if(auto size=session->cuboid.size()) packet.text+=tr("hud.selection",size->x,size->y,size->z);
            if(session->clipboard) {auto size=session->clipboard->size; packet.text+=tr("hud.clipboard",size.x,size.y,size.z);}
            packet.text+=tr("hud.history",session->history.undoCount(),session->history.redoCount());
            packet.sendTo(player);
            session->hudVisible = true;
            return true;
        }));
    });
#ifdef LL_PLAT_C
    mouseListener = ll::event::EventBus::getInstance().emplaceListener<ll::event::MouseInputEvent>(sendBrushClick);
    clientTick=ll::event::EventBus::getInstance().emplaceListener<ll::event::ClientLevelTickEvent>([ticks=0](auto&) mutable {
        tickBrushInput();
        if(++ticks<4) return;
        ticks=0;
        auto client=ll::service::getClientInstance();
        if(!client) return;
        auto player=client->getLocalPlayer();
        if(!player) return;
        auto& gui = *client->getGuiData();
        auto now = Clock::now();
        std::string text;
        bool showLocal = false;
        std::lock_guard lock(hudMutex);
        if (hudEnabled && client->isInGameInputEnabled()) {
            if (lastStatus == Clock::time_point{}) {
                showLocal = localCoordinates
                    && lastLocalActivity != Clock::time_point{}
                    && now - lastLocalActivity < std::chrono::seconds(defaultHudIdleSeconds);
            } else if (now - lastStatus < std::chrono::seconds(4)) {
                text = hud;
            }
        }
        if (showLocal) {
            auto pos = player->getFeetBlockPos();
            text = tr("hud.local", pos.x, pos.y, pos.z);
        }
        if (text.empty()) {
            clearDisplayedHud(gui);
        } else {
            gui.setActionBarMessage(text, std::nullopt);
            displayedHud = std::move(text);
        }
    });
    exitListener=ll::event::EventBus::getInstance().emplaceListener<ll::event::ClientExitLevelEvent>([](auto&) {
        resetHud();
        resetBrushBinding();
    });
#endif
}
void disableEnhancements() {
    auto& bus=ll::event::EventBus::getInstance();
    if(serverTick) bus.removeListener(serverTick);
    serverTick.reset();
#ifdef LL_PLAT_C
    if(clientTick) bus.removeListener(clientTick);
    if(exitListener) bus.removeListener(exitListener);
    if(mouseListener) bus.removeListener(mouseListener);
    clientTick.reset(); exitListener.reset();
    mouseListener.reset();
    resetHud();
    resetBrushBinding();
#endif
}
void unregisterEnhancementProtocol() {
    auto& registry = ll::network::PacketRegistrar::getInstance();
    registry.unregisterPacket(getPacketRuntimeId<BrushClickPacket>);
    registry.unregisterPacket(getPacketRuntimeId<BrushBindingPacket>);
    registry.unregisterPacket(getPacketRuntimeId<StatusPacket>);
}
}
