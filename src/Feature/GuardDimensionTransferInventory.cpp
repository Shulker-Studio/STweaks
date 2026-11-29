#include <ll/api/event/EventBus.h>
#include <ll/api/event/player/PlayerDisconnectEvent.h>
#include <ll/api/event/world/ServerLevelTickEvent.h>
#include <ll/api/memory/Hook.h>
#include <ll/api/service/Bedrock.h>
#include <mc/common/SubClientId.h>
#include <mc/network/BatchedNetworkPeer.h>
#include <mc/network/NetworkConnection.h>
#include <mc/network/NetworkIdentifier.h>
#include <mc/network/NetworkPeer.h>
#include <mc/network/NetworkSystem.h>
#include <mc/network/ServerNetworkHandler.h>
#include <mc/server/ServerPlayer.h>
#include <mc/world/actor/player/Player.h>
#include <mc/world/level/ChangeDimensionRequest.h>
#include <mc/world/level/PlayerDimensionTransferer.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Config/Config.h"
#include "Entry/Entry.h"
#include "Feature/Features.h"
#include "Feature/HookResult.h"

namespace lk::features {
namespace {

constexpr std::uint32_t               kPacketIdMask                 = (1U << 10U) - 1U;
constexpr std::uint32_t               kChangeDimensionPacketId      = 61;
constexpr std::uint32_t               kInventoryTransactionPacketId = 30;
constexpr std::uint32_t               kItemStackRequestPacketId     = 147;
constexpr std::uint32_t               kPlayerAuthInputPacketId      = 144;
constexpr int                         kMinimumTimeoutSeconds        = 1;
constexpr int                         kMaximumTimeoutSeconds        = 120;
constexpr std::uint64_t               kTicksPerSecond               = 20;
constexpr std::array<std::int32_t, 5> kMutatingInputFlags{34, 35, 36, 53, 56};

struct TransferGuard {
    int           targetDimension = 0;
    std::uint64_t deadlineTick    = 0;
    std::uint64_t kickAtTick      = 0;
    bool          quarantined     = false;
    std::string   kickMessage;

    // The first callback may still occur in the completion tick.
    int ticksBeforeRelease = 0;
};

struct RuntimeSettings {
    std::uint64_t timeoutTicks = kTicksPerSecond * 10;
    std::string   kickMessage;
};

enum class GuardState { None, Active, Quarantined };

struct KickRequest {
    NetworkIdentifier source;
    std::string       message;
};

std::unordered_map<NetworkIdentifier, TransferGuard> gActiveGuards;
std::mutex                                           gGuardsMutex;
RuntimeSettings                                      gRuntimeSettings;
std::mutex                                           gSettingsMutex;
ll::event::ListenerPtr                               gTickListener;
ll::event::ListenerPtr                               gDisconnectListener;
std::atomic_bool                                     gEnabled{false};
std::atomic_bool                                     gCreateGuards{false};
std::atomic_uint64_t                                 gServerTicks{0};

bool canStartGuard() {
    return gEnabled.load(std::memory_order_relaxed) && gCreateGuards.load(std::memory_order_relaxed);
}

void refreshRuntimeSettings() {
    auto const timeoutSeconds = std::clamp(
        config::gConfig.dimensionTransferGuard.timeoutSeconds,
        kMinimumTimeoutSeconds,
        kMaximumTimeoutSeconds
    );
    std::scoped_lock lock(gSettingsMutex);
    gRuntimeSettings = RuntimeSettings{
        .timeoutTicks = static_cast<std::uint64_t>(timeoutSeconds) * kTicksPerSecond,
        .kickMessage  = config::gConfig.dimensionTransferGuard.kickMessage
    };
}

RuntimeSettings getRuntimeSettings() {
    std::scoped_lock lock(gSettingsMutex);
    return gRuntimeSettings;
}

struct UnsignedVarInt {
    std::uint32_t value;
    std::size_t   nextOffset;
};

struct UnsignedVarInt64 {
    std::uint64_t value;
    std::size_t   nextOffset;
};

std::optional<UnsignedVarInt> readUnsignedVarInt(std::string_view data, std::size_t offset) {
    std::uint32_t value = 0;
    for (std::uint32_t shift = 0; shift < 32; shift += 7) {
        if (offset == data.size()) return std::nullopt;

        auto const byte = static_cast<std::uint8_t>(data[offset++]);
        if (shift == 28 && (byte & 0xf0U) != 0) return std::nullopt;

        value |= static_cast<std::uint32_t>(byte & 0x7fU) << shift;
        if ((byte & 0x80U) == 0) return UnsignedVarInt{value, offset};
    }
    return std::nullopt;
}

std::optional<UnsignedVarInt64> readUnsignedVarInt64(std::string_view data, std::size_t offset) {
    std::uint64_t value = 0;
    for (std::uint32_t shift = 0; shift < 64; shift += 7) {
        if (offset == data.size()) return std::nullopt;

        auto const byte = static_cast<std::uint8_t>(data[offset++]);
        if (shift == 63 && (byte & 0xfeU) != 0) return std::nullopt;

        value |= static_cast<std::uint64_t>(byte & 0x7fU) << shift;
        if ((byte & 0x80U) == 0) return UnsignedVarInt64{value, offset};
    }
    return std::nullopt;
}

std::int32_t decodeZigZag32(std::uint32_t value) {
    return static_cast<std::int32_t>((value >> 1U) ^ -static_cast<std::int32_t>(value & 1U));
}

std::optional<std::uint32_t> packetId(std::string_view wireData) {
    auto const header = readUnsignedVarInt(wireData, 0);
    if (!header) return std::nullopt;

    return header->value & kPacketIdMask;
}

std::optional<int> changeDimensionTarget(std::string_view wireData) {
    auto const header = readUnsignedVarInt(wireData, 0);
    if (!header || (header->value & kPacketIdMask) != kChangeDimensionPacketId) return std::nullopt;

    auto const target = readUnsignedVarInt(wireData, header->nextOffset);
    if (!target) return std::nullopt;

    return static_cast<int>(decodeZigZag32(target->value));
}

bool isSafeTransferAuthInput(std::string_view wireData) {
    auto const header = readUnsignedVarInt(wireData, 0);
    if (!header || (header->value & kPacketIdMask) != kPlayerAuthInputPacketId) return false;

    auto       offset         = header->nextOffset;
    auto const inputFlagCount = readUnsignedVarInt(wireData, offset);
    if (!inputFlagCount || inputFlagCount->value > 66) return false;
    offset = inputFlagCount->nextOffset;

    for (std::uint32_t index = 0; index < inputFlagCount->value; ++index) {
        auto const flag = readUnsignedVarInt(wireData, offset);
        if (!flag) return false;
        offset = flag->nextOffset;

        auto const inputFlag = decodeZigZag32(flag->value);
        if (inputFlag < 0 || inputFlag >= 66
            || std::find(kMutatingInputFlags.begin(), kMutatingInputFlags.end(), inputFlag)
                   != kMutatingInputFlags.end()) {
            return false;
        }
    }

    auto const inputMode = readUnsignedVarInt(wireData, offset);
    if (!inputMode) return false;
    offset = inputMode->nextOffset;

    auto const playMode = readUnsignedVarInt(wireData, offset);
    if (!playMode) return false;
    offset = playMode->nextOffset;

    auto const interactionModel = readUnsignedVarInt(wireData, offset);
    if (!interactionModel) return false;
    offset = interactionModel->nextOffset;

    // Interact rotation, client tick, and position delta.
    if (wireData.size() - offset < 8) return false;
    offset                += 8;
    auto const clientTick  = readUnsignedVarInt64(wireData, offset);
    if (!clientTick || wireData.size() - clientTick->nextOffset < 12) return false;
    offset = clientTick->nextOffset + 12;

    // The three independent action optionals must all be absent.
    for (int index = 0; index < 3; ++index) {
        if (offset == wireData.size() || wireData[offset] != '\0') return false;
        ++offset;
    }

    if (offset == wireData.size() || (wireData[offset] != '\0' && wireData[offset] != '\1')) return false;
    auto const hasVehicleRotation = wireData[offset++] == '\1';
    if (hasVehicleRotation) {
        if (wireData.size() - offset < 8) return false;
        offset += 8;
    }

    if (offset == wireData.size() || (wireData[offset] != '\0' && wireData[offset] != '\1')) return false;
    auto const hasPredictedVehicle = wireData[offset++] == '\1';
    if (hasPredictedVehicle) {
        auto const predictedVehicle = readUnsignedVarInt64(wireData, offset);
        if (!predictedVehicle) return false;
        offset = predictedVehicle->nextOffset;
    }

    // Analog move (Vec2), camera rotation (Vec3), and raw move (Vec2).
    return wireData.size() - offset == 28;
}

std::optional<NetworkIdentifier> getConnectionId(BatchedNetworkPeer const& peer) {
    auto network = ll::service::getNetworkSystem();
    if (!network) return std::nullopt;

    std::scoped_lock lock(network->mConnectionsMutex.get());
    for (auto const& connection : network->mConnections.get()) {
        for (auto const* current = connection->mPeer.get(); current != nullptr; current = current->mPeer.get()) {
            if (current == &peer) return connection->mId.get();
        }
    }
    return std::nullopt;
}

void startGuard(BatchedNetworkPeer const& peer, std::string_view wireData) {
    if (!canStartGuard()) return;

    auto const targetDimension = changeDimensionTarget(wireData);
    auto const source          = getConnectionId(peer);
    if (!targetDimension || !source) return;

    auto const settings = getRuntimeSettings();
    auto const deadline = gServerTicks.load(std::memory_order_relaxed) + settings.timeoutTicks;

    // A subsequent ChangeDimension replaces the earlier transfer. Any release
    // countdown for the older transfer is discarded with its state.
    std::scoped_lock lock(gGuardsMutex);
    if (!canStartGuard()) return;
    auto const existing = gActiveGuards.find(*source);
    if (existing != gActiveGuards.end() && existing->second.quarantined) return;

    gActiveGuards.insert_or_assign(
        *source,
        TransferGuard{
            .targetDimension = *targetDimension,
            .deadlineTick    = deadline,
            .kickMessage     = settings.kickMessage
        }
    );
}

GuardState getGuardState(BatchedNetworkPeer const& peer) {
    if (!gEnabled.load(std::memory_order_relaxed)) return GuardState::None;

    auto const source = getConnectionId(peer);
    if (!source) return GuardState::None;

    std::scoped_lock lock(gGuardsMutex);
    if (!gEnabled.load(std::memory_order_relaxed)) return GuardState::None;

    auto const guard = gActiveGuards.find(*source);
    if (guard == gActiveGuards.end()) return GuardState::None;

    return guard->second.quarantined ? GuardState::Quarantined : GuardState::Active;
}

void completeGuard(Player const& player, ChangeDimensionRequest const& changeRequest) {
    if (!gEnabled.load(std::memory_order_relaxed)) return;

    auto const       source = player.getNetworkIdentifier();
    std::scoped_lock lock(gGuardsMutex);
    if (!gEnabled.load(std::memory_order_relaxed)) return;
    auto const it = gActiveGuards.find(source);
    if (it == gActiveGuards.end()) return;
    if (it->second.quarantined) return;

    auto const targetDimension = changeRequest.mToDimensionId.get().mValue;
    if (it->second.targetDimension != targetDimension || player.getDimensionId().mValue != targetDimension) return;

    it->second.ticksBeforeRelease = 2;
}

void kickConnection(KickRequest const& request) {
    auto const networkHandler = ll::service::getServerNetworkHandler();
    if (!networkHandler) return;

    auto* const player = networkHandler->_getServerPlayer(request.source, SubClientId::PrimaryClient);
    if (player == nullptr || !(player->getNetworkIdentifier() == request.source)) return;

    static_cast<Player const&>(*player).disconnect(request.message);
}

void advanceGuards() {
    if (!gEnabled.load(std::memory_order_relaxed)) return;

    auto const                     tick = gServerTicks.fetch_add(1, std::memory_order_relaxed) + 1;
    std::vector<NetworkIdentifier> timedOutConnections;
    std::vector<KickRequest>       kickRequests;

    {
        std::scoped_lock lock(gGuardsMutex);
        if (!gEnabled.load(std::memory_order_relaxed)) return;

        for (auto it = gActiveGuards.begin(); it != gActiveGuards.end();) {
            auto& guard = it->second;
            if (guard.ticksBeforeRelease > 0) {
                if (--guard.ticksBeforeRelease == 0) {
                    it = gActiveGuards.erase(it);
                    continue;
                }
                ++it;
                continue;
            }
            if (!guard.quarantined && tick >= guard.deadlineTick) {
                guard.quarantined = true;
                guard.kickAtTick  = tick + 1;
                timedOutConnections.push_back(it->first);
            } else if (guard.quarantined && guard.kickAtTick != 0 && tick >= guard.kickAtTick) {
                guard.kickAtTick = 0;
                kickRequests.push_back(KickRequest{it->first, guard.kickMessage});
            }
            ++it;
        }
    }

    for (auto const& source : timedOutConnections) {
        Entry::getInstance().getSelf().getLogger().warn(
            "Dimension transfer for {} did not complete safely; connection quarantined and kick scheduled.",
            source.getIPAndPort()
        );
    }
    for (auto const& request : kickRequests) {
        kickConnection(request);
    }
}

} // namespace

LL_TYPE_INSTANCE_HOOK(
    ChangeDimensionPacketSentHook,
    ll::memory::HookPriority::Normal,
    BatchedNetworkPeer,
    &BatchedNetworkPeer::$sendPacket,
    void,
    ::std::string const&       wireData,
    ::NetworkPeer::Reliability reliability,
    ::Compressibility          compressible
) {
    startGuard(*this, wireData);
    origin(wireData, reliability, compressible);
}

LL_TYPE_INSTANCE_HOOK(
    InventoryPacketReceiveHook,
    ll::memory::HookPriority::High,
    BatchedNetworkPeer,
    &BatchedNetworkPeer::$_receivePacket,
    ::NetworkPeer::DataStatus,
    ::std::string&                                                    wireData,
    ::std::shared_ptr<::std::chrono::steady_clock::time_point> const& timepointPtr
) {
    while (true) {
        auto const status = origin(wireData, timepointPtr);
        if (status != NetworkPeer::DataStatus::HasData) return status;

        auto const guardState   = getGuardState(*this);
        auto const id           = packetId(wireData);
        auto const blocksPacket = guardState == GuardState::Quarantined
                               || (guardState == GuardState::Active && id
                                   && (*id == kInventoryTransactionPacketId || *id == kItemStackRequestPacketId
                                       || (*id == kPlayerAuthInputPacketId && !isSafeTransferAuthInput(wireData))));
        if (!blocksPacket) {
            return status;
        }
    }
}

LL_TYPE_INSTANCE_HOOK(
    DimensionTransferCompletedHook,
    ll::memory::HookPriority::Normal,
    PlayerDimensionTransferer,
    &PlayerDimensionTransferer::_finalizeDimensionChange,
    void,
    ::Player&                       player,
    ::ChangeDimensionRequest const& changeRequest
) {
    origin(player, changeRequest);
    completeGuard(player, changeRequest);
}

bool enableDimensionTransferInventoryGuard() {
    if (gEnabled.load(std::memory_order_relaxed)) return true;

    if (!hookSucceeded(ChangeDimensionPacketSentHook::hook())) return false;
    if (!hookSucceeded(InventoryPacketReceiveHook::hook())) {
        ChangeDimensionPacketSentHook::unhook();
        return false;
    }
    if (!hookSucceeded(DimensionTransferCompletedHook::hook())) {
        InventoryPacketReceiveHook::unhook();
        ChangeDimensionPacketSentHook::unhook();
        return false;
    }

    refreshRuntimeSettings();
    gCreateGuards.store(config::gConfig.features.guardDimensionTransferInventory, std::memory_order_relaxed);
    gTickListener = ll::event::EventBus::getInstance().emplaceListener<ll::event::ServerLevelTickEvent>(
        [](ll::event::ServerLevelTickEvent&) { advanceGuards(); }
    );
    if (!gTickListener) {
        DimensionTransferCompletedHook::unhook();
        InventoryPacketReceiveHook::unhook();
        ChangeDimensionPacketSentHook::unhook();
        return false;
    }
    gDisconnectListener = ll::event::EventBus::getInstance().emplaceListener<ll::event::PlayerDisconnectEvent>(
        [](ll::event::PlayerDisconnectEvent& event) {
            std::scoped_lock lock(gGuardsMutex);
            gActiveGuards.erase(event.self().getNetworkIdentifier());
        }
    );
    if (!gDisconnectListener) {
        ll::event::EventBus::getInstance().removeListener<ll::event::ServerLevelTickEvent>(gTickListener);
        gTickListener.reset();
        DimensionTransferCompletedHook::unhook();
        InventoryPacketReceiveHook::unhook();
        ChangeDimensionPacketSentHook::unhook();
        return false;
    }

    gEnabled.store(true, std::memory_order_relaxed);
    return true;
}

void disableDimensionTransferInventoryGuard() {
    if (!gEnabled.exchange(false, std::memory_order_relaxed)) return;

    gCreateGuards.store(false, std::memory_order_relaxed);

    DimensionTransferCompletedHook::unhook();
    InventoryPacketReceiveHook::unhook();
    ChangeDimensionPacketSentHook::unhook();
    ll::event::EventBus::getInstance().removeListener<ll::event::PlayerDisconnectEvent>(gDisconnectListener);
    gDisconnectListener.reset();
    ll::event::EventBus::getInstance().removeListener<ll::event::ServerLevelTickEvent>(gTickListener);
    gTickListener.reset();
    std::scoped_lock lock(gGuardsMutex);
    gActiveGuards.clear();
}

void onDimensionTransferInventoryGuardConfigReloaded() {
    refreshRuntimeSettings();
    gCreateGuards.store(config::gConfig.features.guardDimensionTransferInventory, std::memory_order_relaxed);
}

} // namespace lk::features
