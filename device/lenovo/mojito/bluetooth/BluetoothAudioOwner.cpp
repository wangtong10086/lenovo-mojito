// SPDX-License-Identifier: Apache-2.0
// The GRF audio session is a singleton per SessionType, while openProvider()
// returns independent providers. Transfer ownership before handing a stream to
// a new port. All codec negotiation, offload and FMQ I/O stay in the vendor HAL.
#define LOG_TAG "BluetoothAudioOwner"
#include <aidl/android/hardware/bluetooth/audio/BnBluetoothAudioPort.h>
#include <aidl/android/hardware/bluetooth/audio/BnBluetoothAudioProvider.h>
#include <android/binder_manager.h>
#include <log/log.h>

#include <array>
#include <memory>
#include <mutex>

#include "BluetoothAudioProviderFactory.h"
#include "session/BluetoothAudioCodecs.h"
#include "session/BluetoothAudioSession.h"

namespace {
using namespace aidl::android::hardware::bluetooth::audio;
using aidl::android::hardware::audio::common::SinkMetadata;
using aidl::android::hardware::audio::common::SourceMetadata;
using aidl::android::hardware::common::fmq::MQDescriptor;
using aidl::android::hardware::common::fmq::SynchronizedReadWrite;
using Status = ndk::ScopedAStatus;
using Queue = MQDescriptor<int8_t, SynchronizedReadWrite>;
using Type = SessionType;
using Tag = AudioConfiguration::Tag;

// These are the frozen 64-bit GRF 202404 headers. Never construct a V6
// implementation or marshal newer, larger configurations in this process.
static_assert(IBluetoothAudioProviderFactory::version == 4);
static_assert(sizeof(BluetoothAudioProviderFactory) == 136);
static_assert(sizeof(AudioConfiguration) == 120);
static_assert(sizeof(AudioCapabilities) == 408);

// Keep the real remote death link here. Letting the vendor provider also
// observe remote deaths would let a queued death tear down a later session.
// A V5/V6 client can supply a newer port: forward only the V4 contract.
class LocalPort final : public BnBluetoothAudioPort {
  public:
    explicit LocalPort(std::shared_ptr<IBluetoothAudioPort> port) : port_(std::move(port)) {}
    Status getPresentationPosition(PresentationPosition* out) override {
        return port_->getPresentationPosition(out);
    }
    Status startStream(bool lowLatency) override { return port_->startStream(lowLatency); }
    Status stopStream() override { return port_->stopStream(); }
    Status suspendStream() override { return port_->suspendStream(); }
    Status updateSourceMetadata(const SourceMetadata& meta) override {
        return port_->updateSourceMetadata(meta);
    }
    Status updateSinkMetadata(const SinkMetadata& meta) override {
        return port_->updateSinkMetadata(meta);
    }
    Status setLatencyMode(LatencyMode mode) override { return port_->setLatencyMode(mode); }

  private:
    const std::shared_ptr<IBluetoothAudioPort> port_;
};

bool accepts(Type type, const AudioConfiguration& cfg) {
    switch (type) {
        case Type::A2DP_HARDWARE_OFFLOAD_ENCODING_DATAPATH:
        case Type::A2DP_HARDWARE_OFFLOAD_DECODING_DATAPATH:
            return cfg.getTag() == Tag::a2dp ||
                   (cfg.getTag() == Tag::a2dpConfig &&
                    BluetoothAudioCodecs::IsOffloadCodecConfigurationValid(
                        type, cfg.get<Tag::a2dpConfig>()));
        case Type::LE_AUDIO_HARDWARE_OFFLOAD_ENCODING_DATAPATH:
        case Type::LE_AUDIO_HARDWARE_OFFLOAD_DECODING_DATAPATH:
            return cfg.getTag() == Tag::leAudioConfig;
        case Type::LE_AUDIO_BROADCAST_HARDWARE_OFFLOAD_ENCODING_DATAPATH:
            return cfg.getTag() == Tag::leAudioBroadcastConfig;
        case Type::HFP_HARDWARE_OFFLOAD_DATAPATH:
            return cfg.getTag() == Tag::hfpConfig;
        default:
            return cfg.getTag() == Tag::pcmConfig &&
                   BluetoothAudioCodecs::IsSoftwarePcmConfigurationValid(cfg.get<Tag::pcmConfig>());
    }
}

// The GRF default module calls the AIDL metadata overloads. QTI exports
// only the legacy audio.h overloads. Loading a second session library here
// interposes the singleton map and mutex across incompatible object layouts.
// Identify the vendor object by address only. Keep the full AIDL payload,
// including track tags, and never hold a lock across a port transaction.
struct MetadataRoute {
    const BluetoothAudioSession* key = nullptr;
    std::weak_ptr<IBluetoothAudioPort> port;
};

std::mutex metadataMutex;
std::array<MetadataRoute, std::size(ndk::internal::enum_values<Type>)> routes;

MetadataRoute* publishMetadata(Type type, const std::shared_ptr<IBluetoothAudioPort>& port) {
    // Same exclusions as the GRF BluetoothAudioSession AIDL overloads.
    switch (type) {
        case Type::A2DP_SOFTWARE_ENCODING_DATAPATH:
        case Type::A2DP_HARDWARE_OFFLOAD_ENCODING_DATAPATH:
        case Type::A2DP_SOFTWARE_DECODING_DATAPATH:
        case Type::A2DP_HARDWARE_OFFLOAD_DECODING_DATAPATH:
        case Type::HFP_SOFTWARE_ENCODING_DATAPATH:
        case Type::HFP_SOFTWARE_DECODING_DATAPATH:
            return nullptr;
        default:
            break;
    }
    auto session = BluetoothAudioSessionInstance::GetSessionInstance(type);
    if (!session) return nullptr;
    std::lock_guard lock(metadataMutex);
    auto& route = routes[static_cast<size_t>(type)];
    route = {session.get(), port};
    return &route;
}

std::shared_ptr<IBluetoothAudioPort> metadataPort(const BluetoothAudioSession* session) {
    std::lock_guard lock(metadataMutex);
    for (const auto& route : routes) {
        if (route.key == session) return route.port.lock();
    }
    return nullptr;
}

struct Session {
    MetadataRoute* metadata = nullptr;
    std::mutex mutex;
    uint64_t serial = 0;
    uint64_t active = 0;
    std::shared_ptr<IBluetoothAudioProvider> backend;
    ndk::ScopedAIBinder_DeathRecipient death;

    Status closeLocked() {
        if (!backend) return Status::ok();
        auto result = backend->endSession();
        if (result.isOk()) {
            if (metadata) {
                std::lock_guard lock(metadataMutex);
                *metadata = {};
                metadata = nullptr;
            }
            active = 0;
            death.set(nullptr);
            backend.reset();
        }
        return result;
    }
};

struct Watch {
    std::weak_ptr<Session> session;
    uint64_t serial;
    static void died(void* cookie) {
        const auto& watch = *static_cast<Watch*>(cookie);
        if (auto session = watch.session.lock()) {
            std::lock_guard lock(session->mutex);
            if (session->active == watch.serial && !session->closeLocked().isOk()) {
                ALOGE("Could not close disconnected Bluetooth session");
            }
        }
    }
    static void unlinked(void* cookie) { delete static_cast<Watch*>(cookie); }
};

class Provider final : public IBluetoothAudioProviderDelegator {
  public:
    Provider(const std::shared_ptr<IBluetoothAudioProvider>& backend, Type type,
             std::shared_ptr<Session> session)
        : IBluetoothAudioProviderDelegator(backend),
          backend_(backend),
          type_(type),
          session_(std::move(session)) {}
    ~Provider() override { endSession(); }

    Status startSession(const std::shared_ptr<IBluetoothAudioPort>& port,
                        const AudioConfiguration& cfg, const std::vector<LatencyMode>& modes,
                        Queue* out) override {
        *out = {};
        if (!port || !accepts(type_, cfg)) return Status::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        std::lock_guard lock(session_->mutex);
        const auto serial = ++session_->serial;
        const auto binder = port->asBinder();
        ndk::ScopedAIBinder_DeathRecipient death;
        if (port->isRemote()) {
            death.set(AIBinder_DeathRecipient_new(Watch::died));
            AIBinder_DeathRecipient_setOnUnlinked(death.get(), Watch::unlinked);
            // On failure the NDK still invokes onUnlinked, the sole cookie deleter.
            auto status =
                AIBinder_linkToDeath(binder.get(), death.get(), new Watch{session_, serial});
            if (status != STATUS_OK) return Status::fromStatus(status);
        }
        auto old = session_->closeLocked();
        if (!old.isOk()) return old;

        auto local = ndk::SharedRefBase::make<LocalPort>(port);
        auto result = backend_->startSession(local, cfg, modes, out);
        if (!result.isOk() || !AIBinder_isAlive(binder.get())) {
            *out = {};
            backend_->endSession();
            if (result.isOk()) return Status::fromStatus(STATUS_DEAD_OBJECT);
            return result;
        }
        serial_ = session_->active = serial;
        session_->metadata = publishMetadata(type_, local);
        session_->backend = backend_;
        session_->death = std::move(death);
        return result;
    }
    Status endSession() override {
        std::lock_guard lock(session_->mutex);
        return ownsLocked() ? session_->closeLocked() : Status::ok();
    }
    Status streamStarted(BluetoothAudioStatus status) override {
        std::lock_guard lock(session_->mutex);
        return ownsLocked() ? backend_->streamStarted(status) : Status::ok();
    }
    Status streamSuspended(BluetoothAudioStatus status) override {
        std::lock_guard lock(session_->mutex);
        return ownsLocked() ? backend_->streamSuspended(status) : Status::ok();
    }
    Status updateAudioConfiguration(const AudioConfiguration& cfg) override {
        std::lock_guard lock(session_->mutex);
        if (!ownsLocked()) return Status::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        return backend_->updateAudioConfiguration(cfg);
    }
    Status setLowLatencyModeAllowed(bool allowed) override {
        std::lock_guard lock(session_->mutex);
        if (!ownsLocked()) return Status::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        return backend_->setLowLatencyModeAllowed(allowed);
    }

  private:
    bool ownsLocked() const { return serial_ && serial_ == session_->active; }
    const std::shared_ptr<IBluetoothAudioProvider> backend_;
    const Type type_;
    const std::shared_ptr<Session> session_;
    uint64_t serial_ = 0;
};

class Factory final : public IBluetoothAudioProviderFactoryDelegator {
  public:
    Factory()
        : IBluetoothAudioProviderFactoryDelegator(
              ndk::SharedRefBase::make<BluetoothAudioProviderFactory>()) {
        for (auto& session : sessions_) session = std::make_shared<Session>();
    }
    Status openProvider(Type type, std::shared_ptr<IBluetoothAudioProvider>* out) override {
        const auto i = static_cast<size_t>(type);
        if (i == 0 || i >= sessions_.size()) return Status::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        std::shared_ptr<IBluetoothAudioProvider> backend;
        auto result = IBluetoothAudioProviderFactoryDelegator::openProvider(type, &backend);
        if (!result.isOk()) return result;
        if (!backend) return Status::fromExceptionCode(EX_ILLEGAL_STATE);
        *out = ndk::SharedRefBase::make<Provider>(backend, type, sessions_[i]);
        return result;
    }

  private:
    std::array<std::shared_ptr<Session>, std::size(ndk::internal::enum_values<Type>)> sessions_;
};

binder_status_t registerFactory() {
    static std::mutex mutex;
    static std::shared_ptr<Factory> registered;
    std::lock_guard lock(mutex);
    if (registered) return STATUS_OK;
    auto service = ndk::SharedRefBase::make<Factory>();
    const std::string name = std::string(Factory::descriptor) + "/default";
    auto result = AServiceManager_addService(service->asBinder().get(), name.c_str());
    if (result == STATUS_OK) {
        registered = std::move(service);
        ALOGI("Registered %s V4 with per-session ownership", name.c_str());
    } else {
        ALOGE("Cannot register %s (%d)", name.c_str(), result);
    }
    return result;
}
}  // namespace

namespace aidl::android::hardware::bluetooth::audio {
__attribute__((visibility("default"))) bool BluetoothAudioSession::UpdateSourceMetadata(
        const SourceMetadata& meta) {
    auto port = metadataPort(this);
    return port && port->updateSourceMetadata(meta).isOk();
}

__attribute__((visibility("default"))) bool BluetoothAudioSession::UpdateSinkMetadata(
        const SinkMetadata& meta) {
    auto port = metadataPort(this);
    return port && port->updateSinkMetadata(meta).isOk();
}
}  // namespace aidl::android::hardware::bluetooth::audio

// Both vendor entry points run inside audiohalservice.qti.
__attribute__((visibility("default"))) binder_status_t createIBluetoothAudioProviderFactory() {
    return registerFactory();
}
extern "C" __attribute__((visibility("default"))) binder_status_t
registerDefaultFactory() __asm__("createIBluetoothAudioProviderFactory");
extern "C" binder_status_t registerDefaultFactory() { return registerFactory(); }
