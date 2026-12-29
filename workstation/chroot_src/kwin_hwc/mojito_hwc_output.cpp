#ifdef MOJITO_HAVE_PIPEWIRE
#include <pipewire/pipewire.h>
#include <spa/utils/dict.h>
#endif

#include "mojito_hwc_output.h"

#include "mojito_hwc_backend.h"
#include "mojito_hwc_egl_backend.h"
#include "mojito_hwc_protocol.h"
#include "mojito_render_signal.h"

#include "colors/colordevice.h"
#include "colors/colormanager.h"
#include "core/outputconfiguration.h"
#include "core/renderbackend.h"
#include "core/renderloop.h"
#include "core/renderloop_p.h"
#include "cursor.h"
#include "effect/effecthandler.h"
#include "main.h"
#include "utils/filedescriptor.h"
#include "utils/softwarevsyncmonitor.h"
#include "workspace.h"

#include <QMetaObject>
#include <QSocketNotifier>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace mojito_hwc {

namespace {

constexpr std::chrono::nanoseconds kIdleProbeLeadNs = std::chrono::milliseconds(1500);
constexpr std::chrono::nanoseconds kMediaHoldNs = std::chrono::milliseconds(1500);
constexpr std::chrono::nanoseconds kIdleMidThresholdNs = std::chrono::milliseconds(2000);
constexpr std::chrono::nanoseconds kIdleDeepThresholdNs = std::chrono::milliseconds(4000);
constexpr int kIdleMidRefreshMhz = 30000;
constexpr int kIdleDeepRefreshMhz = 20000;

std::chrono::nanoseconds steadyNowNs()
{
    return std::chrono::steady_clock::now().time_since_epoch();
}

bool isEnvTruthy(const char *name)
{
    if (!qEnvironmentVariableIsSet(name)) {
        return false;
    }
    const QByteArray val = qgetenv(name).trimmed().toLower();
    return !val.isEmpty() && val != "0" && val != "false" && val != "no" && val != "off";
}

bool firstDamageEnabled()
{
    static const bool enabled = MOJITO_HWC_INTERACTIVE || isEnvTruthy("MOJITO_HWC_PROBE_FIRST_DAMAGE");
    return enabled;
}

int watchdogIntervalMs(int refreshMhz, bool cpuShmMode = false)
{
    if (cpuShmMode) {
        return std::clamp(4'000'000 / std::max(1, refreshMhz) + 25, 80, 160);
    }
    return std::clamp(2'000'000 / std::max(1, refreshMhz) + 12, 20, 130);
}

bool isBuiltInPanelSize(const QSize &pixelSize)
{
    return (pixelSize.width() == 3840 && pixelSize.height() == 2560)
        || (pixelSize.width() == 2560 && pixelSize.height() == 3840);
}

uint64_t sizeCacheKey(const QSize &pixelSize)
{
    return (static_cast<uint64_t>(static_cast<uint32_t>(pixelSize.width())) << 32)
        | static_cast<uint32_t>(pixelSize.height());
}

std::chrono::nanoseconds safetyMarginForRefresh(int refreshMhz)
{
    return refreshMhz <= 65000 ? std::chrono::milliseconds(3) : std::chrono::microseconds(1500);
}

QSize computePhysicalSizeMm(const QSize &pixelSize, qreal scale)
{
    if (pixelSize.width() == 3840 && pixelSize.height() == 2560) {
        // Lenovo Legion Y900 13.0" BOE 3:2 panel (~355 PPI, 275x183 mm)
        return QSize(275, 183);
    }
    if (pixelSize.width() == 2560 && pixelSize.height() == 3840) {
        return QSize(183, 275);
    }
    const double effScale = std::clamp<double>(scale > 0.0 ? scale : 1.0, 0.5, 4.0);
    const double dpi = 96.0 * effScale;
    const int wMm = std::max(50, static_cast<int>(std::lround(pixelSize.width() * 25.4 / dpi)));
    const int hMm = std::max(50, static_cast<int>(std::lround(pixelSize.height() * 25.4 / dpi)));
    return QSize(wMm, hMm);
}

qreal defaultScaleForSize(const QSize &pixelSize, qreal builtInScale)
{
    if (isBuiltInPanelSize(pixelSize)) {
        return std::clamp<qreal>(builtInScale > 0.0 ? builtInScale : 2.0, 0.5, 4.0);
    }
    const int maxDim = std::max(pixelSize.width(), pixelSize.height());
    if (maxDim <= 1920) {
        return 1.0;
    }
    if (maxDim <= 2880) {
        return 1.25;
    }
    return 1.5;
}

} // namespace

// Optional monotonic correlation with the client commits and SF. The
// feedback timestamp here is compositor pacing, not a presentation fence.
// Log no key, pointer, window or content data. Defer all output until
// after the measured first frames, with no periodic work when idle.
struct MojitoHwcOutput::WakeTrace {
    qint64 input = 0;
    bool idle = false;
    bool margin = false;
    int rate = 0;
    unsigned count = 0;
    struct Frame {
        qint64 requested = 0;
        qint64 queued = 0;
        qint64 completed = 0;
        KWin::FileDescriptor renderFence;
        bool submitted = false;
        quint64 skipped = 0;
    } frames[4];
};

struct MojitoHwcOutput::PipeWireAudioMonitor
{
    explicit PipeWireAudioMonitor(MojitoHwcOutput *owner)
        : m_owner(owner)
    {
        m_reconnectTimer.setSingleShot(true);
        m_reconnectTimer.setInterval(5000);
        QObject::connect(&m_reconnectTimer, &QTimer::timeout, owner, [this]() {
            connectToPipeWire();
        });
        connectToPipeWire();
    }

    ~PipeWireAudioMonitor()
    {
        m_reconnectTimer.stop();
        disconnectPipeWire();
    }

    void connectToPipeWire()
    {
#ifdef MOJITO_HAVE_PIPEWIRE
        if (m_core) {
            return;
        }
        static bool s_pwInited = false;
        if (!s_pwInited) {
            pw_init(nullptr, nullptr);
            s_pwInited = true;
        }
        m_loop = pw_loop_new(nullptr);
        if (!m_loop) {
            m_reconnectTimer.start();
            return;
        }
        pw_loop_enter(m_loop);
        m_context = pw_context_new(m_loop, nullptr, 0);
        if (!m_context) {
            disconnectPipeWire();
            m_reconnectTimer.start();
            return;
        }
        m_core = pw_context_connect(m_context, nullptr, 0);
        if (!m_core) {
            disconnectPipeWire();
            m_reconnectTimer.start();
            return;
        }

        m_coreEvents = {};
        m_coreEvents.version = PW_VERSION_CORE_EVENTS;
        m_coreEvents.error = &PipeWireAudioMonitor::onCoreError;
        pw_core_add_listener(m_core, &m_coreListener, &m_coreEvents, this);

        m_registry = pw_core_get_registry(m_core, PW_VERSION_REGISTRY, 0);
        if (!m_registry) {
            disconnectPipeWire();
            m_reconnectTimer.start();
            return;
        }
        m_registryEvents = {};
        m_registryEvents.version = PW_VERSION_REGISTRY_EVENTS;
        m_registryEvents.global = &PipeWireAudioMonitor::onRegistryGlobal;
        m_registryEvents.global_remove = &PipeWireAudioMonitor::onRegistryGlobalRemove;
        pw_registry_add_listener(m_registry, &m_registryListener, &m_registryEvents, this);

        pw_loop_iterate(m_loop, 0);

        const int pwFd = pw_loop_get_fd(m_loop);
        if (pwFd >= 0) {
            m_notifier = std::make_unique<QSocketNotifier>(pwFd, QSocketNotifier::Read, m_owner);
            QObject::connect(m_notifier.get(), &QSocketNotifier::activated, m_owner, [this]() {
                if (m_loop && !m_disconnectQueued) {
                    pw_loop_iterate(m_loop, 0);
                }
            });
        }
#endif
    }

    void disconnectPipeWire()
    {
#ifdef MOJITO_HAVE_PIPEWIRE
        m_disconnectQueued = false;
        if (m_notifier) {
            m_notifier->setEnabled(false);
            m_notifier.reset();
        }
        for (auto &[id, watched] : m_watchedSinks) {
            if (watched) {
                spa_hook_remove(&watched->listener);
                if (watched->node) {
                    pw_proxy_destroy(reinterpret_cast<struct pw_proxy *>(watched->node));
                    watched->node = nullptr;
                }
            }
        }
        m_watchedSinks.clear();
        if (m_registry) {
            spa_hook_remove(&m_registryListener);
            pw_proxy_destroy(reinterpret_cast<struct pw_proxy *>(m_registry));
            m_registry = nullptr;
        }
        if (m_core) {
            spa_hook_remove(&m_coreListener);
            pw_core_disconnect(m_core);
            m_core = nullptr;
        }
        if (m_context) {
            pw_context_destroy(m_context);
            m_context = nullptr;
        }
        if (m_loop) {
            pw_loop_leave(m_loop);
            pw_loop_destroy(m_loop);
            m_loop = nullptr;
        }
        if (m_anyRunning) {
            m_anyRunning = false;
            m_owner->setPipeWireAudioActive(false);
        }
#endif
    }

private:
#ifdef MOJITO_HAVE_PIPEWIRE
    struct WatchedSink {
        PipeWireAudioMonitor *monitor = nullptr;
        uint32_t id = 0;
        struct pw_node *node = nullptr;
        struct spa_hook listener{};
        bool running = false;
    };

    void updateAudioRunningState()
    {
        bool any = false;
        for (const auto &[id, watched] : m_watchedSinks) {
            if (watched && watched->running) {
                any = true;
                break;
            }
        }
        if (any != m_anyRunning) {
            m_anyRunning = any;
            m_owner->setPipeWireAudioActive(any);
        }
    }

    static void onCoreError(void *data, uint32_t id, int seq, int res, const char *message)
    {
        (void)seq;
        (void)res;
        (void)message;
        auto *self = static_cast<PipeWireAudioMonitor *>(data);
        if (!self || id != PW_ID_CORE || self->m_disconnectQueued) {
            return;
        }
        self->m_disconnectQueued = true;
        QMetaObject::invokeMethod(self->m_owner, [self]() {
            self->disconnectPipeWire();
            self->m_reconnectTimer.start();
        }, Qt::QueuedConnection);
    }

    static void onNodeInfo(void *data, const struct pw_node_info *info)
    {
        auto *watched = static_cast<WatchedSink *>(data);
        if (!watched || !watched->monitor || !info) {
            return;
        }
        const bool isRunning = (info->state == PW_NODE_STATE_RUNNING);
        if (watched->running != isRunning) {
            watched->running = isRunning;
            watched->monitor->updateAudioRunningState();
        }
    }

    static void onRegistryGlobal(void *data, uint32_t id, uint32_t permissions,
                                 const char *type, uint32_t version, const struct spa_dict *props)
    {
        (void)permissions;
        (void)version;
        auto *self = static_cast<PipeWireAudioMonitor *>(data);
        if (!self || !self->m_registry || !type || !props) {
            return;
        }
        if (std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0) {
            return;
        }
        const char *mediaClass = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        if (!mediaClass || std::strcmp(mediaClass, "Audio/Sink") != 0) {
            return;
        }
        if (self->m_watchedSinks.find(id) != self->m_watchedSinks.end()) {
            return;
        }
        auto *node = static_cast<struct pw_node *>(
            pw_registry_bind(self->m_registry, id, type, PW_VERSION_NODE, 0));
        if (!node) {
            return;
        }
        auto watched = std::make_unique<WatchedSink>();
        watched->monitor = self;
        watched->id = id;
        watched->node = node;
        self->m_nodeEvents = {};
        self->m_nodeEvents.version = PW_VERSION_NODE_EVENTS;
        self->m_nodeEvents.info = &PipeWireAudioMonitor::onNodeInfo;
        pw_node_add_listener(node, &watched->listener, &self->m_nodeEvents, watched.get());
        self->m_watchedSinks.emplace(id, std::move(watched));
    }

    static void onRegistryGlobalRemove(void *data, uint32_t id)
    {
        auto *self = static_cast<PipeWireAudioMonitor *>(data);
        if (!self) {
            return;
        }
        auto it = self->m_watchedSinks.find(id);
        if (it == self->m_watchedSinks.end()) {
            return;
        }
        if (it->second) {
            spa_hook_remove(&it->second->listener);
            if (it->second->node) {
                pw_proxy_destroy(reinterpret_cast<struct pw_proxy *>(it->second->node));
                it->second->node = nullptr;
            }
        }
        self->m_watchedSinks.erase(it);
        self->updateAudioRunningState();
    }

    struct pw_loop *m_loop = nullptr;
    struct pw_context *m_context = nullptr;
    struct pw_core *m_core = nullptr;
    struct spa_hook m_coreListener{};
    struct pw_core_events m_coreEvents{};
    struct pw_registry *m_registry = nullptr;
    struct spa_hook m_registryListener{};
    struct pw_registry_events m_registryEvents{};
    struct pw_node_events m_nodeEvents{};
    std::unordered_map<uint32_t, std::unique_ptr<WatchedSink>> m_watchedSinks;
    std::unique_ptr<QSocketNotifier> m_notifier;
    bool m_anyRunning = false;
    bool m_disconnectQueued = false;
#endif
    MojitoHwcOutput *const m_owner;
    QTimer m_reconnectTimer;
};

MojitoHwcOutput::MojitoHwcOutput(MojitoHwcBackend *backend, const QSize &pixelSize, qreal scale, int refreshMhz)
    : KWin::Output(backend)
    , m_backend(backend)
    , m_renderLoop(std::make_unique<KWin::RenderLoop>(this))
    , m_vsyncMonitor(KWin::SoftwareVsyncMonitor::create())
{
    connect(m_vsyncMonitor.get(), &KWin::VsyncMonitor::vblankOccurred, this, &MojitoHwcOutput::onSoftwareVblank);

    const qreal initialScale = (std::isfinite(scale) && scale >= 0.5 && scale <= 4.0) ? scale : 2.0;
    m_isExternalDisplay = !isBuiltInPanelSize(pixelSize);
    if (!m_isExternalDisplay) {
        m_builtInScale = initialScale;
    }

    Information info{};
    info.name = QStringLiteral("MOJITO-0");
    info.manufacturer = QStringLiteral("Lenovo");
    info.model = QStringLiteral("Mojito-Panel");
    info.serialNumber = QStringLiteral("MOJITO-HWC-0");
    // Virtual 3:2 physical size (~300 PPI on 3840x2560) so KWin chooseScale() (targetDpi=150) picks exact 2.0.
    info.physicalSize = computePhysicalSizeMm(pixelSize, initialScale);
    info.panelOrientation = KWin::OutputTransform::Kind::Normal;
    info.internal = true;
    setInformation(info);

    const int effectiveRefresh = refreshMhz > 0 ? refreshMhz : 144000;
    const auto modeList = buildAdaptiveModes(pixelSize, effectiveRefresh, m_isExternalDisplay);
    m_baseRefreshMhz = effectiveRefresh;
    m_lastInputActivityNs = steadyNowNs();

    bool paceValid = false;
    const int paceEnv = qEnvironmentVariableIntValue("MOJITO_HWC_IDLE_PACE", &paceValid);
    m_idlePacingEnabled = !(paceValid && paceEnv == 0);

    m_renderLoop->setRefreshRate(effectiveRefresh);
    m_renderLoop->setPresentationSafetyMargin(safetyMarginForRefresh(effectiveRefresh));
    m_vsyncMonitor->setRefreshRate(effectiveRefresh);

    State initialState{};
    initialState.position = QPoint(0, 0);
    initialState.scale = initialScale;
    initialState.modes = modeList;
    initialState.currentMode = m_peakMode;
    initialState.brightnessSetting = 1.0;
    initialState.currentBrightness = 1.0;
    initialState.allowSdrSoftwareBrightness = false;
    initialState.dimming = 1.0;
    setState(initialState);

    m_cpuShmMode = isEnvTruthy("LIBGL_ALWAYS_SOFTWARE")
        || (qEnvironmentVariableIntValue("MOJITO_HWC_NO_DRM") != 0
            && qgetenv("GALLIUM_DRIVER") != "zink");

    m_frameWatchdogTimer.setSingleShot(true);
    m_frameWatchdogTimer.setTimerType(Qt::CoarseTimer);
    m_frameWatchdogTimer.setInterval(watchdogIntervalMs(effectiveRefresh, m_cpuShmMode));
    connect(&m_frameWatchdogTimer, &QTimer::timeout, this, &MojitoHwcOutput::onWatchdogTimeout);
    if (firstDamageEnabled()) {
        m_firstDamageTimeout.setSingleShot(true);
        m_firstDamageTimeout.setTimerType(Qt::PreciseTimer);
        connect(&m_firstDamageTimeout, &QTimer::timeout, this, &MojitoHwcOutput::finishFirstDamage);
        connect(m_renderLoop.get(), &KWin::RenderLoop::frameRequested, this, &MojitoHwcOutput::finishFirstDamage);
    }

    m_visibilityPollTimer.setSingleShot(false);
    m_visibilityPollTimer.setInterval(500);
    connect(&m_visibilityPollTimer, &QTimer::timeout, this, &MojitoHwcOutput::onVisibilityPollTimeout);

    m_perfLogEnabled = qEnvironmentVariableIntValue("MOJITO_HWC_PERF_LOG") != 0;
    if (isEnvTruthy("MOJITO_HWC_TRACE_WAKE")) {
        m_wakeTrace = std::make_unique<WakeTrace>();
        m_traceWakeFences = isEnvTruthy("MOJITO_HWC_TRACE_FENCE");
        connect(m_renderLoop.get(), &KWin::RenderLoop::frameRequested, this, [this]() {
            auto &trace = *m_wakeTrace;
            if (trace.input && trace.count < 4) {
                trace.frames[trace.count].requested = steadyNowNs().count();
            }
        });
    }
    m_hwNightLightEnabled = qEnvironmentVariableIntValue("MOJITO_HW_NIGHTLIGHT") == 1
        && qEnvironmentVariableIntValue("MOJITO_SW_NIGHTLIGHT") != 1;

    if (m_idlePacingEnabled) {
        m_pwAudioMonitor = std::make_unique<PipeWireAudioMonitor>(this);
    }
}

MojitoHwcOutput::~MojitoHwcOutput()
{
    m_pwAudioMonitor.reset();
    detachExternalVsync();
}

KWin::RenderLoop *MojitoHwcOutput::renderLoop() const
{
    return m_renderLoop.get();
}

bool MojitoHwcOutput::updateCursorLayer(std::optional<std::chrono::nanoseconds> allowedVrrDelay)
{
    (void)allowedVrrDelay;
    if (!m_backend) {
        return false;
    }
    if (auto *egl = m_backend->eglBackend()) {
        return egl->updateCursorLayer(this);
    }
    return false;
}

bool MojitoHwcOutput::setChannelFactors(const QVector3D &rgb)
{
    if (!m_hwNightLightEnabled) {
        return false;
    }

    auto linearToGamma22 = [](float c) -> float {
        const float clamped = std::clamp(c, 0.0f, 1.0f);
        if (clamped <= 0.0f) {
            return 0.0f;
        }
        if (clamped >= 1.0f) {
            return 1.0f;
        }
        return std::pow(clamped, 1.0f / 2.2f);
    };

    float r = linearToGamma22(rgb.x());
    float g = linearToGamma22(rgb.y());
    float b = linearToGamma22(rgb.z());

    uint32_t temp = 6500u;
    if (auto *app = KWin::kwinApp()) {
        if (auto *cm = app->colorManager()) {
            if (auto *dev = cm->findDevice(this)) {
                temp = std::clamp<uint32_t>(dev->temperature(), 1000u, 6500u);
            }
        }
    }

    const bool nonIdentity = (r < 0.9995f || g < 0.9995f || b < 0.9995f);
    bool active = nonIdentity && temp < 6500u;
    if (nonIdentity && temp >= 6500u) {
        // ColorDevice may invoke setChannelFactors before temperature query matches; keep active.
        active = true;
        temp = 3000u;
    }
    if (!active) {
        temp = 6500u;
        r = 1.0f;
        g = 1.0f;
        b = 1.0f;
    }

    const bool changed = (active != m_nightLightActive)
        || (temp != m_nightLightTemp)
        || (std::abs(r - m_nightLightR) > 1e-4f)
        || (std::abs(g - m_nightLightG) > 1e-4f)
        || (std::abs(b - m_nightLightB) > 1e-4f);

    m_nightLightActive = active;
    m_nightLightTemp = temp;
    m_nightLightR = r;
    m_nightLightG = g;
    m_nightLightB = b;

    if (changed && m_backend) {
        m_backend->sendSetNightLight(active, temp, r, g, b);
    }
    return true;
}

void MojitoHwcOutput::resendNightLightState()
{
    if (!m_hwNightLightEnabled || !m_backend) {
        return;
    }
    m_backend->sendSetNightLight(m_nightLightActive, m_nightLightTemp,
                                 m_nightLightR, m_nightLightG, m_nightLightB);
}

void MojitoHwcOutput::updateEnabled(bool enabled)
{
    State next = m_state;
    next.enabled = enabled;
    setState(next);
}

bool MojitoHwcOutput::isScaleGuardedAfterSwapchainResize() const
{
    return !m_applyingSwapchainConfig && steadyNowNs() < m_swapchainScaleGuardUntilNs;
}

QList<std::shared_ptr<KWin::OutputMode>> MojitoHwcOutput::buildAdaptiveModes(const QSize &pixelSize, int peakRefreshMhz, bool isExternal)
{
    m_nominalRefreshMhz = peakRefreshMhz > 0 ? peakRefreshMhz : 144000;
    m_peakMode = std::make_shared<KWin::OutputMode>(pixelSize, m_nominalRefreshMhz, KWin::OutputMode::Flag::Preferred);
    QList<std::shared_ptr<KWin::OutputMode>> modes{m_peakMode};
    // External DP monitors run at the fixed mode selected by Android DisplayManager.
    // Do not advertise synthetic 120/60Hz KScreen modes on external displays.
    if (isExternal) {
        m_mid120Mode.reset();
        m_adaptiveLowMode.reset();
        return modes;
    }
    if (m_nominalRefreshMhz >= 140000) {
        m_mid120Mode = std::make_shared<KWin::OutputMode>(pixelSize, 120000);
        modes.append(m_mid120Mode);
    } else {
        m_mid120Mode.reset();
    }
    if (m_nominalRefreshMhz > 65000) {
        m_adaptiveLowMode = std::make_shared<KWin::OutputMode>(pixelSize, 60000);
        modes.append(m_adaptiveLowMode);
    } else {
        m_adaptiveLowMode.reset();
    }
    return modes;
}

void MojitoHwcOutput::updateGeometryFromSwapchain(const QSize &pixelSize, int refreshMhz, qreal requestedScale)
{
    const int effectiveRefresh = refreshMhz > 0 ? refreshMhz : m_nominalRefreshMhz;
    const bool nextExternal = !isBuiltInPanelSize(pixelSize);
    const bool displayClassChanged = (nextExternal != m_isExternalDisplay);

    qreal effectiveScale = 0.0;
    if (!nextExternal && m_hasUserBuiltInScale) {
        effectiveScale = m_builtInScale;
    } else if (nextExternal) {
        if (auto it = m_userExternalScales.find(sizeCacheKey(pixelSize)); it != m_userExternalScales.end()) {
            effectiveScale = it->second;
        }
    }
    if (effectiveScale <= 0.0) {
        effectiveScale = (std::isfinite(requestedScale) && requestedScale >= 0.5 && requestedScale <= 4.0)
            ? std::clamp<qreal>(requestedScale, 0.5, 4.0)
            : defaultScaleForSize(pixelSize, m_builtInScale);
    }

    const QSize targetPhysMm = computePhysicalSizeMm(pixelSize, effectiveScale);
    if (m_information.physicalSize != targetPhysMm) {
        Information info = m_information;
        info.physicalSize = targetPhysMm;
        setInformation(info);
    }

    m_frameWatchdogTimer.setInterval(watchdogIntervalMs(effectiveRefresh, m_cpuShmMode));

    const bool sizeChanged = (pixelSize != modeSize());
    const bool refreshChanged = (effectiveRefresh != m_nominalRefreshMhz);
    const bool scaleChanged = (std::abs(effectiveScale - scale()) >= 1e-4);
    if (!sizeChanged && !refreshChanged && !scaleChanged && !displayClassChanged) {
        return;
    }

    // Never let a prior internal KScreen rate lock clamp a hotplugged external
    // display or a newly negotiated display mode.
    if (sizeChanged || refreshChanged || displayClassChanged || nextExternal) {
        m_userModeLocked = false;
        m_userRefreshMhz = 0;
    }
    m_isExternalDisplay = nextExternal;

    const auto modeList = buildAdaptiveModes(pixelSize, effectiveRefresh, m_isExternalDisplay);

    if (auto *ws = KWin::workspace()) {
        KWin::OutputConfiguration cfg;
        auto props = cfg.changeSet(this);
        props->enabled = true;
        props->pos = QPoint(0, 0);
        props->mode = m_peakMode;
        props->desiredModeSize = pixelSize;
        props->desiredModeRefreshRate = effectiveRefresh;
        props->scale = effectiveScale;
        props->transform = KWin::OutputTransform::Kind::Normal;
        props->manualTransform = KWin::OutputTransform::Kind::Normal;

        m_applyingSwapchainConfig = true;
        const bool ok = ws->applyOutputConfiguration(cfg);
        m_applyingSwapchainConfig = false;
        if (ok) {
            if (sizeChanged || scaleChanged) {
                m_swapchainScaleGuardUntilNs = steadyNowNs() + std::chrono::milliseconds(1500);
            }
            qInfo("MojitoHwcOutput: applied swapchain geometry %dx%d@%dmHz scale=%.3f (logical %.0fx%.0f)",
                  modeSize().width(), modeSize().height(), refreshRate(), scale(),
                  geometryF().width(), geometryF().height());
            return;
        }
        qWarning("MojitoHwcOutput: workspace()->applyOutputConfiguration failed; falling back to direct setState");
    }

    State next = m_state;
    next.modes = modeList;
    next.currentMode = m_peakMode;
    next.scale = effectiveScale;

    m_baseRefreshMhz = effectiveRefresh;
    m_lastInputActivityNs = steadyNowNs();
    m_idlePaceTier = IdlePaceTier::None;
    m_renderLoop->setRefreshRate(effectiveRefresh);
    m_renderLoop->setPresentationSafetyMargin(
        effectiveRefresh <= 65000 ? std::chrono::milliseconds(3) : std::chrono::microseconds(1500));
    m_vsyncMonitor->setRefreshRate(effectiveRefresh);
    m_frameWatchdogTimer.setInterval(watchdogIntervalMs(effectiveRefresh, m_cpuShmMode));
    setState(next);
    Q_EMIT changed();
    qInfo("MojitoHwcOutput: updated swapchain geometry (direct) %dx%d@%dmHz scale=%.3f",
          modeSize().width(), modeSize().height(), refreshRate(), scale());
}

void MojitoHwcOutput::applyChanges(const KWin::OutputConfiguration &config)
{
    auto props = config.constChangeSet(this);
    if (!props) {
        return;
    }

    // setState compares pointers to decide whether to publish the new
    // mode to KScreen, wl_output and Xwayland. The live presentation
    // interval below can already match a mode the user is selecting.
    // Compare against the last advertised mode, not the transient one.
    if (!m_applyingSwapchainConfig && !m_userModeLocked && m_peakMode) {
        m_state.currentMode = m_peakMode;
    }
    Q_EMIT aboutToChange(props.get());

    const qreal oldScale = m_state.scale;
    const KWin::OutputTransform oldTransform = m_state.transform;
    const std::shared_ptr<KWin::OutputMode> oldMode = m_state.currentMode;

    State next = m_state;
    next.enabled = props->enabled.value_or(m_state.enabled);
    next.transform = props->transform.value_or(m_state.transform);
    next.manualTransform = props->manualTransform.value_or(m_state.manualTransform);
    next.position = props->pos.value_or(m_state.position);
    if (props->scale.has_value() && std::isfinite(*props->scale)) {
        next.scale = std::clamp<qreal>(*props->scale, 0.5, 4.0);
    }
    next.desiredModeSize = props->desiredModeSize.value_or(m_state.desiredModeSize);
    next.desiredModeRefreshRate = props->desiredModeRefreshRate.value_or(m_state.desiredModeRefreshRate);
    next.currentMode = props->mode.value_or(m_state.currentMode).lock();
    if (m_applyingSwapchainConfig && m_peakMode) {
        QList<std::shared_ptr<KWin::OutputMode>> modes{m_peakMode};
        if (m_mid120Mode) {
            modes.append(m_mid120Mode);
        }
        if (m_adaptiveLowMode) {
            modes.append(m_adaptiveLowMode);
        }
        next.modes = modes;
        if (!m_isExternalDisplay && m_userModeLocked && m_userRefreshMhz > 0) {
            std::shared_ptr<KWin::OutputMode> matched;
            for (const auto &m : modes) {
                if (m && static_cast<int>(m->refreshRate()) == m_userRefreshMhz) {
                    matched = m;
                    break;
                }
            }
            next.currentMode = matched ? matched : m_peakMode;
        } else {
            next.currentMode = m_peakMode;
        }
    } else {
        if (!next.currentMode || (!next.modes.isEmpty() && !next.modes.contains(next.currentMode))) {
            std::shared_ptr<KWin::OutputMode> matched;
            if (next.desiredModeRefreshRate > 0) {
                for (const auto &m : std::as_const(next.modes)) {
                    if (m && std::abs(static_cast<int>(m->refreshRate()) - static_cast<int>(next.desiredModeRefreshRate)) <= 2000) {
                        matched = m;
                        break;
                    }
                }
            }
            next.currentMode = matched ? matched : (m_peakMode ? m_peakMode : (!next.modes.isEmpty() ? next.modes.front() : nullptr));
        }
        if (props->mode.has_value() && next.currentMode) {
            if (next.currentMode == m_peakMode) {
                m_userModeLocked = false;
                m_userRefreshMhz = 0;
            } else {
                m_userModeLocked = true;
                m_userRefreshMhz = next.currentMode->refreshRate();
            }
        }
    }
    next.brightnessSetting = 1.0;
    next.currentBrightness = 1.0;
    next.allowSdrSoftwareBrightness = false;
    next.dimming = 1.0;

    if (!m_applyingSwapchainConfig && next.currentMode) {
        if (isBuiltInPanelSize(next.currentMode->size())) {
            if (props->scale.has_value() && std::abs(next.scale - oldScale) >= 1e-4) {
                m_hasUserBuiltInScale = true;
            }
            m_builtInScale = next.scale;
        } else if (props->scale.has_value() && std::abs(next.scale - oldScale) >= 1e-4) {
            m_userExternalScales[sizeCacheKey(next.currentMode->size())] = next.scale;
        }
    }

    const bool needsFullRepaint = (next.scale != oldScale)
        || (next.transform != oldTransform)
        || (next.currentMode != oldMode);

    setState(next);
    if (next.currentMode) {
        const int modeRefresh = next.currentMode->refreshRate();
        m_baseRefreshMhz = modeRefresh;
        m_lastInputActivityNs = steadyNowNs();
        m_idlePaceTier = IdlePaceTier::None;
        m_renderLoop->setRefreshRate(modeRefresh);
        m_renderLoop->setPresentationSafetyMargin(safetyMarginForRefresh(modeRefresh));
        m_vsyncMonitor->setRefreshRate(modeRefresh);
        m_frameWatchdogTimer.setInterval(watchdogIntervalMs(modeRefresh, m_cpuShmMode));
    }

    Q_EMIT changed();

    if (needsFullRepaint) {
        if (m_backend) {
            if (auto *egl = m_backend->eglBackend()) {
                egl->scheduleFullRepaint(this);
            }
        }
        m_renderLoop->scheduleRepaint();
    }
}

void MojitoHwcOutput::attachExternalVsync(int shmFd, int eventFd, int refreshMhz, bool kgslSlots)
{
    detachExternalVsync();

    if (shmFd < 0 || eventFd < 0) {
        if (shmFd >= 0) {
            ::close(shmFd);
        }
        if (eventFd >= 0) {
            ::close(eventFd);
        }
        return;
    }

    struct stat st{};
    size_t shmSize = 0;
    if (::fstat(shmFd, &st) == 0) {
        if (st.st_size > 0) {
            shmSize = static_cast<size_t>(st.st_size);
        } else if (S_ISCHR(st.st_mode)) {
            constexpr unsigned long kAshmemGetSize = _IO(0x77, 4);
            const int ashmemSize = ::ioctl(shmFd, kAshmemGetSize, 0);
            if (ashmemSize > 0) {
                shmSize = static_cast<size_t>(ashmemSize);
            }
        }
    }
    if (shmSize < sizeof(ShwcVsyncShm)) {
        qWarning("MojitoHwcOutput: invalid vsync_shm_fd size (%zu, st_size=%ld)",
                 shmSize, static_cast<long>(st.st_size));
        ::close(shmFd);
        ::close(eventFd);
        return;
    }

    void *mapped = ::mmap(nullptr, shmSize, PROT_READ, MAP_SHARED, shmFd, 0);
    if (mapped == MAP_FAILED) {
        qWarning("MojitoHwcOutput: mmap vsync_shm_fd failed: %s", std::strerror(errno));
        ::close(shmFd);
        ::close(eventFd);
        return;
    }

    const int flags = ::fcntl(eventFd, F_GETFL, 0);
    if (flags >= 0) {
        ::fcntl(eventFd, F_SETFL, flags | O_NONBLOCK);
    }

    m_vsyncShmFd = shmFd;
    m_kgslSlots = kgslSlots;
    m_cpuShmMode = !kgslSlots && qEnvironmentVariableIntValue("ENABLE_MOJITO_DRM_LAYER") == 0;
    m_vsyncEventFd = eventFd;
    m_shmMap = mapped;
    m_shmMapSize = shmSize;
    m_shm = static_cast<const ShwcVsyncShm *>(mapped);

    m_lastExternalVsyncTimeNs = std::chrono::nanoseconds::zero();
    m_staleShmTimeNs = 0;
    m_softwareFallbackActive = false;

    m_vsyncNotifier = std::make_unique<QSocketNotifier>(m_vsyncEventFd, QSocketNotifier::Read, this);
    connect(m_vsyncNotifier.get(), &QSocketNotifier::activated, this, &MojitoHwcOutput::onExternalVsyncReadable);

    if (refreshMhz > 0) {
        const int targetRefresh = (!m_isExternalDisplay && m_userModeLocked && m_userRefreshMhz > 0)
            ? std::min(refreshMhz, m_userRefreshMhz)
            : refreshMhz;
        m_baseRefreshMhz = targetRefresh;
        m_lastInputActivityNs = steadyNowNs();
        m_idlePaceTier = IdlePaceTier::None;
        m_renderLoop->setRefreshRate(targetRefresh);
        m_renderLoop->setPresentationSafetyMargin(safetyMarginForRefresh(targetRefresh));
        m_vsyncMonitor->setRefreshRate(targetRefresh);
        m_frameWatchdogTimer.setInterval(watchdogIntervalMs(targetRefresh, m_cpuShmMode));
    }

    const bool visible = queryDisplayVisible();
    setVisibilityInhibited(!visible);
    if (visible) {
        if (auto *egl = m_backend->eglBackend()) {
            egl->scheduleFullRepaint(this);
        }
        m_renderLoop->scheduleRepaint();
    }
}

void MojitoHwcOutput::detachExternalVsync()
{
    m_kgslSlots = false;
    m_resumePending = false;
    m_resumePacing = {};
    m_frameWatchdogTimer.stop();
    m_visibilityPollTimer.stop();
    m_lastExternalVsyncTimeNs = std::chrono::nanoseconds::zero();
    m_staleShmTimeNs = 0;
    m_softwareFallbackActive = false;

    if (m_vsyncNotifier) {
        m_vsyncNotifier->setEnabled(false);
        m_vsyncNotifier.reset();
    }
    if (m_shmMap) {
        ::munmap(m_shmMap, m_shmMapSize);
        m_shmMap = nullptr;
        m_shmMapSize = 0;
        m_shm = nullptr;
    }
    if (m_vsyncShmFd >= 0) {
        ::close(m_vsyncShmFd);
        m_vsyncShmFd = -1;
    }
    if (m_vsyncEventFd >= 0) {
        ::close(m_vsyncEventFd);
        m_vsyncEventFd = -1;
    }

    setVisibilityInhibited(true);
    completePendingFrame(nextMonotonicTimestamp());
}

bool MojitoHwcOutput::isInhibitedByVisibility() const
{
    return m_inhibitedByVisibility;
}

bool MojitoHwcOutput::supportsDamageLists() const
{
    return m_shm && (m_cpuShmMode || m_kgslSlots)
        && (m_shm->capabilities.load(std::memory_order_acquire) & kDamageLists);
}

bool MojitoHwcOutput::queryDisplayVisible() const
{
    if (!m_shm) {
        return false;
    }
    return m_shm->display_visible.load(std::memory_order_acquire) != 0;
}

void MojitoHwcOutput::setVisibilityInhibited(bool inhibited)
{
    if (inhibited == m_inhibitedByVisibility) {
        return;
    }
    finishFirstDamage();
    m_inhibitedByVisibility = inhibited;
    if (inhibited) {
        m_contentActivity = {};
        m_renderLoop->inhibit();
        completePendingFrame(nextMonotonicTimestamp());
        if (m_shm) {
            m_visibilityPollTimer.start();
        }
    } else {
        m_visibilityPollTimer.stop();
        m_lastInputActivityNs = steadyNowNs();
        m_idlePaceTier = IdlePaceTier::None;
        const int resumeMhz = (!m_isExternalDisplay && m_userModeLocked && m_userRefreshMhz > 0)
            ? std::min(m_nominalRefreshMhz, m_userRefreshMhz)
            : m_nominalRefreshMhz;
        m_baseRefreshMhz = resumeMhz;
        m_renderLoop->setRefreshRate(resumeMhz);
        m_renderLoop->setPresentationSafetyMargin(safetyMarginForRefresh(resumeMhz));
        m_renderLoop->uninhibit();
        if (auto *egl = m_backend->eglBackend()) {
            egl->scheduleFullRepaint(this);
        }
        m_renderLoop->scheduleRepaint();
        // Promote hardware cursor now that SurfaceFlinger has an active visible surface,
        // then trigger a lightweight primary repaint so static desktops promote straight to
        // multi-plane direct scanout once the hardware cursor layer is enabled.
        QMetaObject::invokeMethod(this, [this]() {
            if (auto *cursors = KWin::Cursors::self()) {
                Q_EMIT cursors->currentCursorChanged(cursors->currentCursor());
            }
            if (m_backend && m_backend->eglBackend()) {
                if (KWin::OutputLayer *primary = m_backend->eglBackend()->primaryLayer(this)) {
                    primary->addRepaint(QRect(0, 0, 1, 1));
                    m_renderLoop->scheduleRepaint();
                }
            }
        }, Qt::QueuedConnection);
    }
}

std::chrono::nanoseconds MojitoHwcOutput::nextMonotonicTimestamp(uint64_t hintNs)
{
    const auto now = steadyNowNs();
    std::chrono::nanoseconds ts = now;
    if (hintNs > 0) {
        const auto hint = std::chrono::nanoseconds(static_cast<int64_t>(hintNs));
        const auto diff = hint > now ? (hint - now) : (now - hint);
        if (diff < std::chrono::seconds(1)) {
            ts = hint;
        }
    }
    if (ts <= m_lastPresentedNs) {
        ts = m_lastPresentedNs + std::chrono::nanoseconds(1);
    }
    return ts;
}

void MojitoHwcOutput::completePendingFrame(std::chrono::nanoseconds timestamp)
{
    // Clear deadline instead of calling m_frameWatchdogTimer.stop() on every frame
    // (eliminates 288 timerfd_settime/s syscalls at 144Hz; timer naturally idles out).
    m_pendingFrameDeadlineNs = std::chrono::nanoseconds::zero();
    m_resumePending = false;
    if (m_frame) {
        if (m_wakeTrace && m_wakeTrace->input && m_wakeTrace->count > 0 && m_wakeTrace->count <= 4) {
            auto &f = m_wakeTrace->frames[m_wakeTrace->count - 1];
            if (!f.completed) {
                f.completed = steadyNowNs().count();
            }
        }
        if (m_perfLogEnabled) {
            const auto now = steadyNowNs();
            if (m_perfWindowStartNs.count() == 0) {
                m_perfWindowStartNs = now;
            }
            if (m_perfLastPresentStartNs.count() > 0 && now >= m_perfLastPresentStartNs) {
                const uint64_t waitUs = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(now - m_perfLastPresentStartNs).count());
                m_perfPresentToVblankSumUs += waitUs;
                m_perfPresentToVblankMaxUs = std::max(m_perfPresentToVblankMaxUs, waitUs);
            }
            if (m_perfLastVblankNs.count() > 0 && timestamp > m_perfLastVblankNs) {
                const uint64_t dtUs = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(timestamp - m_perfLastVblankNs).count());
                if (dtUs < 500'000ULL) {
                    m_perfIntervalSumUs += dtUs;
                    m_perfIntervalMaxUs = std::max(m_perfIntervalMaxUs, dtUs);
                }
            }
            m_perfLastVblankNs = timestamp;
            m_perfFrames++;

            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_perfWindowStartNs).count();
            if (elapsedMs >= 3000 && m_perfFrames > 0) {
                const double fps = (static_cast<double>(m_perfFrames) * 1000.0) / static_cast<double>(elapsedMs);
                const double avgWaitMs = (static_cast<double>(m_perfPresentToVblankSumUs) / static_cast<double>(m_perfFrames)) / 1000.0;
                const double maxWaitMs = static_cast<double>(m_perfPresentToVblankMaxUs) / 1000.0;
                const double avgDtMs = (static_cast<double>(m_perfIntervalSumUs) / static_cast<double>(m_perfFrames)) / 1000.0;
                const double maxDtMs = static_cast<double>(m_perfIntervalMaxUs) / 1000.0;
                qInfo("MojitoHwcPerf: frames=%llu fps=%.1f dt_avg=%.2fms dt_max=%.2fms wait_avg=%.2fms wait_max=%.2fms slot_skips=%llu watchdogs=%llu",
                      static_cast<unsigned long long>(m_perfFrames), fps, avgDtMs, maxDtMs,
                      avgWaitMs, maxWaitMs,
                      static_cast<unsigned long long>(m_perfSlotSkips),
                      static_cast<unsigned long long>(m_perfWatchdogFallbacks));
                m_perfWindowStartNs = now;
                m_perfFrames = 0;
                m_perfSlotSkips = 0;
                m_perfWatchdogFallbacks = 0;
                m_perfPresentToVblankSumUs = 0;
                m_perfPresentToVblankMaxUs = 0;
                m_perfIntervalSumUs = 0;
                m_perfIntervalMaxUs = 0;
            }
        }
        m_lastPresentedNs = timestamp;
        auto frame = std::move(m_frame);
        frame->presented(timestamp, KWin::PresentationMode::VSync);
    }
}

void MojitoHwcOutput::armFirstDamage()
{
    // A blinking cursor keeps RenderLoop's long-idle heuristic from kicking in.
    // Give the first actual repaint one period of lead time. Don't manufacture
    // a frame, change its target timestamp, or bypass a pending page flip.
    if (!firstDamageEnabled() || m_isExternalDisplay || m_userModeLocked || m_cpuShmMode || m_inhibitedByVisibility
        || m_idlePaceTier != IdlePaceTier::None || m_firstDamageMargin.count()) {
        return;
    }
    auto *loop = KWin::RenderLoopPrivate::get(m_renderLoop.get());
    if (!loop || loop->refreshRate < 90000 || loop->presentationMode != KWin::PresentationMode::VSync
        || loop->maxPendingFrameCount != 1 || loop->wasTripleBuffering || loop->inhibitCount
        || loop->pendingFrameCount || loop->pendingRepaint || loop->pendingReschedule || loop->compositeTimer.isActive()) {
        return;
    }
    const std::chrono::nanoseconds period(1'000'000'000'000LL / loop->refreshRate);
    if (loop->safetyMargin >= period) {
        return;
    }
    m_savedMargin = loop->safetyMargin;
    m_firstDamageMargin = period;
    m_renderLoop->setPresentationSafetyMargin(period);
    m_firstDamageTimeout.start(35);
}

void MojitoHwcOutput::finishFirstDamage()
{
    if (!m_firstDamageMargin.count()) {
        return;
    }
    // A mode change can supersede this temporary value before frameRequested.
    if (KWin::RenderLoopPrivate::get(m_renderLoop.get())->safetyMargin == m_firstDamageMargin) {
        m_renderLoop->setPresentationSafetyMargin(m_savedMargin);
    }
    m_firstDamageTimeout.stop();
    m_firstDamageMargin = std::chrono::nanoseconds::zero();
}

void MojitoHwcOutput::rememberWakeFence(const KWin::FileDescriptor &fence)
{
    if (m_wakeTrace && m_wakeTrace->input && m_wakeTrace->count < 4) {
        // The sender consumes the original. Failure to duplicate only
        // suppresses this timing sample and never affects submission.
        m_wakeTrace->frames[m_wakeTrace->count].renderFence = fence.duplicate();
    }
}

void MojitoHwcOutput::notifyUserActivity()
{
    const auto now = steadyNowNs();
    const bool first = now - m_lastInputActivityNs >= std::chrono::milliseconds(300);
    if (first)
        m_inputWakeNs = now;
    m_lastInputActivityNs = now;
    const bool wasIdle = (m_idlePaceTier != IdlePaceTier::None);
    const int targetActiveMhz = (!m_isExternalDisplay && m_userModeLocked && m_userRefreshMhz > 0)
        ? std::min(m_nominalRefreshMhz, m_userRefreshMhz)
        : m_nominalRefreshMhz;
    if (m_baseRefreshMhz < targetActiveMhz) {
        m_baseRefreshMhz = targetActiveMhz;
    }
    if (wasIdle || std::abs(m_renderLoop->refreshRate() - m_baseRefreshMhz) >= 1000) {
        applyEffectiveRefreshRate(now, /*wakeRenderLoopTimer=*/true, "input");
    }
    if (first) {
        armFirstDamage();
        if (m_wakeTrace && !m_isExternalDisplay && !m_inhibitedByVisibility) {
            auto &trace = *m_wakeTrace;
            trace = {};
            trace.input = now.count();
            trace.idle = wasIdle;
            trace.margin = m_firstDamageMargin.count() > 0;
            trace.rate = m_renderLoop->refreshRate();
            QTimer::singleShot(160, this, [this, now]() {
                auto &wake = *m_wakeTrace;
                if (wake.input != now.count()) {
                    return;
                }
                for (unsigned i = 0; i < wake.count && i < 4; ++i) {
                    auto &f = wake.frames[i];
                    const quint64 signal = f.submitted && f.renderFence.isValid()
                        ? renderSignalNs(f.renderFence.get(), steadyNowNs().count()) : 0;
                    f.renderFence.reset();
                    qInfo("MojitoWake: input=%lld idle=%d margin=%d mhz=%d frame=%u request=%lld enqueue=%lld ack=%lld submitted=%d skips=%llu render=%llu",
                          wake.input, int(wake.idle), int(wake.margin), wake.rate, i,
                          f.requested, f.queued, f.completed, int(f.submitted), f.skipped, signal);
                }
                wake.input = 0;
            });
        }
    }
}

void MojitoHwcOutput::notifyMediaActivity()
{
    const auto now = steadyNowNs();
    m_lastMediaActivityNs = now;
    const int minMediaMhz = std::min(m_nominalRefreshMhz, 60000);
    if (m_idlePaceTier == IdlePaceTier::None && m_renderLoop->refreshRate() >= minMediaMhz - 1000) {
        return;
    }
    applyEffectiveRefreshRate(now, /*wakeRenderLoopTimer=*/true, "media");
}

void MojitoHwcOutput::setPipeWireAudioActive(bool active)
{
    const auto now = steadyNowNs();
    const bool changed = (m_pipewireAudioActive != active);
    m_pipewireAudioActive = active;
    if (active) {
        m_lastMediaActivityNs = now;
        applyEffectiveRefreshRate(now, /*wakeRenderLoopTimer=*/true, "audio");
    } else if (changed) {
        m_lastMediaActivityNs = now;
    }
}

void MojitoHwcOutput::applyEffectiveRefreshRate(std::chrono::nanoseconds now, bool wakeRenderLoopTimer, const char *wakeReason)
{
    const int baseMhz = std::clamp(m_baseRefreshMhz > 0 ? m_baseRefreshMhz : m_nominalRefreshMhz, 10000, 240000);
    IdlePaceTier desiredTier = IdlePaceTier::None;
    static const bool earlyMotion = MOJITO_HWC_INTERACTIVE || isEnvTruthy("MOJITO_HWC_PROBE_EARLY_MOTION");
    int desiredMhz = baseMhz;

    const bool interactiveEffect = (KWin::workspace() && KWin::workspace()->moveResizeWindow() != nullptr)
        || (KWin::effects && (KWin::effects->blocksDirectScanout() || KWin::effects->hasActiveFullScreenEffect()));

    if (m_isExternalDisplay) {
        // External DP runs at a fixed hardware scanout rate: never throttle
        // KWin's RenderLoop down to 30/20Hz idle tiers, and keep active
        // input/media/motion locked to the monitor's native peak refresh.
        const auto inputIdleNs = (m_lastInputActivityNs.count() > 0 && now >= m_lastInputActivityNs)
            ? (now - m_lastInputActivityNs)
            : std::chrono::nanoseconds::zero();
        const bool interactiveActive = (inputIdleNs < kIdleMidThresholdNs);
        const bool mediaActive = m_pipewireAudioActive
            || (m_lastMediaActivityNs.count() > 0 && now >= m_lastMediaActivityNs
                && (now - m_lastMediaActivityNs) < kMediaHoldNs);
        if ((interactiveActive || mediaActive || m_contentActivity.active(now) || interactiveEffect)
            && desiredMhz < m_nominalRefreshMhz) {
            desiredMhz = m_nominalRefreshMhz;
            if (!wakeReason && m_contentActivity.active(now)) {
                wakeReason = "motion";
            }
        }
    } else if (m_idlePacingEnabled && !interactiveEffect && !m_inhibitedByVisibility) {
        const auto inputIdleNs = (m_lastInputActivityNs.count() > 0 && now >= m_lastInputActivityNs)
            ? (now - m_lastInputActivityNs)
            : std::chrono::nanoseconds::zero();

        // Use visible content and session audio. A device-wide VPU IRQ
        // also counts Android playback and independent headless encoders.
        const bool interactiveActive = (inputIdleNs < kIdleMidThresholdNs);
        const bool mediaActive = m_pipewireAudioActive
            || (m_lastMediaActivityNs.count() > 0 && now >= m_lastMediaActivityNs
                && (now - m_lastMediaActivityNs) < kMediaHoldNs);

        if (interactiveActive) {
            // Keep interactive input responsive even if SF is still transitioning out of 30Hz Low30.
            if (desiredMhz < 55000 && m_nominalRefreshMhz >= 55000) {
                desiredMhz = m_nominalRefreshMhz;
            }
        } else if (mediaActive) {
            // Ensure active video/audio playback exits Android's Low30 (30Hz) tier cleanly.
            if (desiredMhz < 55000 && m_nominalRefreshMhz >= 55000) {
                desiredMhz = std::min(m_nominalRefreshMhz, 60000);
            }
        } else if (earlyMotion && !m_cpuShmMode && !m_userModeLocked && m_contentActivity.observing(now)) {
            // Pace callbacks for the first few large updates, then settle
            // at the normal media rate. No SurfaceFlinger vote or redraw.
            desiredMhz = std::min(m_nominalRefreshMhz, m_contentActivity.starting(now) ? 120000 : 60000);
            wakeReason = "motion";
        } else if (m_contentActivity.active(now)) {
            // Android leaves the 30 Hz tier when submissions exceed 26.5 fps.
            // Give sustained motion a chance to do so. Never vote for peak
            // refresh, generate frames or override a slower user-selected mode.
            desiredMhz = std::min(m_nominalRefreshMhz, 60000);
            wakeReason = "motion";
        } else if (inputIdleNs >= kIdleDeepThresholdNs) {
            desiredTier = IdlePaceTier::Deep20;
            desiredMhz = std::min(baseMhz, kIdleDeepRefreshMhz);
        } else if (inputIdleNs >= kIdleMidThresholdNs) {
            desiredTier = IdlePaceTier::Mid30;
            desiredMhz = std::min(baseMhz, kIdleMidRefreshMhz);
        }
    }

    // Also respect a manual cap when input wakes the internal panel from 30 Hz.
    if (!m_isExternalDisplay && m_userModeLocked && m_userRefreshMhz > 0) {
        desiredMhz = std::min(desiredMhz, m_userRefreshMhz);
    }
    // Short wake scheduling remains a probe until the idle tail meets the
    // presentation target. Keep the normal pacing path for production.
    static const bool probeWake = isEnvTruthy("MOJITO_HWC_PROBE_INPUT_WAKE");
    const bool probeInternal = probeWake && !m_isExternalDisplay && !m_userModeLocked
        && desiredTier == IdlePaceTier::None;
    if (probeInternal) {
        desiredMhz = wakeRefresh(desiredMhz, m_nominalRefreshMhz, now - m_inputWakeNs);
    }
    const bool wakingRate = probeInternal && m_renderLoop->refreshRate() <= 65000 && desiredMhz > 65000;
    const IdlePaceTier prevTier = m_idlePaceTier;
    m_idlePaceTier = desiredTier;

    if (prevTier != desiredTier) {
        if (desiredTier == IdlePaceTier::None) {
            qInfo("MojitoHwcOutput: idle pacing -> active (%dmHz, reason=%s)",
                  desiredMhz, wakeReason ? wakeReason : (interactiveEffect ? "effect" : "media"));
        } else {
            qInfo("MojitoHwcOutput: idle pacing -> %s (%dmHz)",
                  desiredTier == IdlePaceTier::Deep20 ? "20Hz" : "30Hz", desiredMhz);
        }
    }

    if (std::abs(desiredMhz - m_renderLoop->refreshRate()) >= 1000) {
        m_renderLoop->setRefreshRate(desiredMhz);
        m_renderLoop->setPresentationSafetyMargin(
            desiredMhz <= 65000 ? std::chrono::milliseconds(3) : std::chrono::microseconds(1500));
        m_vsyncMonitor->setRefreshRate(desiredMhz);
        m_frameWatchdogTimer.setInterval(watchdogIntervalMs(std::max(desiredMhz, 20000), m_cpuShmMode));
    }

    // When waking from idle pacing back to active (first mouse/key/touch or media start),
    // immediately cancel any long idle compositeTimer (e.g. 50ms) and reschedule at the new
    // native refresh interval so the next frame dispatches within <1ms.
    if (wakeRenderLoopTimer && (prevTier != IdlePaceTier::None || wakingRate) && desiredTier == IdlePaceTier::None
        && !m_inhibitedByVisibility) {
        if (auto *rlp = KWin::RenderLoopPrivate::get(m_renderLoop.get())) {
            if (rlp->compositeTimer.isActive()) {
                rlp->compositeTimer.stop();
                rlp->nextPresentationTimestamp = rlp->lastPresentationTimestamp;
                rlp->scheduleRepaint(rlp->lastPresentationTimestamp);
            }
        }
    }
}

void MojitoHwcOutput::syncRenderLoopRefreshFromShm(uint64_t shmPeriodNs)
{
    if (shmPeriodNs >= 4'000'000ULL && shmPeriodNs <= 100'000'000ULL) {
        const int liveMhz = std::clamp<int>(
            static_cast<int>(std::llround(1'000'000'000'000.0 / static_cast<double>(shmPeriodNs))),
            10000,
            240000);
        if (!m_isExternalDisplay && m_userModeLocked && m_userRefreshMhz > 0) {
            m_baseRefreshMhz = std::min(liveMhz, m_userRefreshMhz);
        } else {
            m_baseRefreshMhz = liveMhz;
            // Keep Output::refreshRate() (and therefore wp_presentation_feedback's refresh duration)
            // synchronized with live adaptive pacing WITHOUT emitting currentModeChanged/KScreen churn
            // so Chrome's Viz BeginFrameSource and VideoRendererAlgorithm see the exact 16.67ms
            // window at 60Hz instead of dropping 60fps video frames against a stale 6.94ms interval.
            const auto targetMode = m_isExternalDisplay
                ? m_peakMode
                : ((liveMhz <= 65000 && m_adaptiveLowMode)
                    ? m_adaptiveLowMode
                    : ((liveMhz <= 125000 && liveMhz >= 110000 && m_mid120Mode) ? m_mid120Mode : m_peakMode));
            if (targetMode && m_state.currentMode != targetMode) {
                m_state.currentMode = targetMode;
            }
        }
    }
    applyEffectiveRefreshRate(steadyNowNs(), /*wakeRenderLoopTimer=*/false, nullptr);
}

void MojitoHwcOutput::present(const std::shared_ptr<KWin::OutputFrame> &frame, bool frameSubmitted, uint64_t slotBusySkips)
{
    if (m_frame) {
        completePendingFrame(nextMonotonicTimestamp());
    }

    if (m_perfLogEnabled) {
        m_perfLastPresentStartNs = steadyNowNs();
        m_perfSlotSkips += slotBusySkips;
    }

    m_frame = frame;
    if (m_wakeTrace && m_wakeTrace->input && m_wakeTrace->count < 4) {
        auto &f = m_wakeTrace->frames[m_wakeTrace->count++];
        f.queued = steadyNowNs().count();
        f.submitted = frameSubmitted;
        f.skipped = slotBusySkips;
    }
    Q_EMIT outputChange(frame->damage());

    if (!queryDisplayVisible()) {
        setVisibilityInhibited(true);
        completePendingFrame(nextMonotonicTimestamp());
        return;
    }

    const auto now = steadyNowNs();
    if (frameSubmitted && m_idlePacingEnabled && now - m_lastInputActivityNs >= kIdleProbeLeadNs) {
        m_contentActivity.submitted(now, frame->damage(), geometry().size());
    }
    if (m_vsyncNotifier) {
        const uint64_t shmTimeNs = m_shm ? m_shm->frame_time_ns.load(std::memory_order_acquire) : 0;
        const uint64_t shmPeriodNs = m_shm ? m_shm->period_ns.load(std::memory_order_acquire) : 0;
        syncRenderLoopRefreshFromShm(shmPeriodNs);
        // Use live Choreographer / external software-paced VSync period when valid (handles
        // 144Hz <-> 60Hz and external 120Hz <-> 60Hz adaptive switching cleanly).
        const int64_t fallbackPeriodNs = 1'000'000'000'000LL / std::max<int64_t>(1, m_baseRefreshMhz);
        const auto framePeriodNs = std::chrono::nanoseconds(
            (shmPeriodNs >= 4'000'000ULL && shmPeriodNs <= 100'000'000ULL)
                ? static_cast<int64_t>(shmPeriodNs)
                : fallbackPeriodNs);
        const auto maxStale = m_cpuShmMode
            ? std::max(framePeriodNs * 4, std::chrono::nanoseconds(75'000'000LL))
            : (framePeriodNs * 3);
        const bool haveRecentExternal =
            m_lastExternalVsyncTimeNs.count() > 0 && (now - m_lastExternalVsyncTimeNs) <= maxStale;
        const bool haveRecentShm =
            shmTimeNs > 0
            && shmTimeNs != m_staleShmTimeNs
            && now >= std::chrono::nanoseconds(static_cast<int64_t>(shmTimeNs))
            && (now - std::chrono::nanoseconds(static_cast<int64_t>(shmTimeNs))) <= maxStale;

        if (haveRecentExternal || haveRecentShm) {
            m_softwareFallbackActive = false;
            if (frameSubmitted) {
                const auto delay = m_resumePacing.takeDelay(now, framePeriodNs, m_renderLoop->refreshRate());
                if (delay.count() > 0) {
                    m_resumePending = true;
                    m_pendingFrameDeadlineNs = now + delay;
                    m_frameWatchdogTimer.start(std::chrono::ceil<std::chrono::milliseconds>(delay));
                    return;
                }
            }
            const int liveWatchdogMs = m_cpuShmMode
                ? std::clamp<int>(
                      static_cast<int>((framePeriodNs.count() * 4) / 1'000'000LL) + 25,
                      80,
                      160)
                : std::clamp<int>(
                      static_cast<int>((framePeriodNs.count() * 3) / 1'000'000LL) + 12,
                      24,
                      130);
            m_pendingFrameDeadlineNs = now + std::chrono::milliseconds(liveWatchdogMs);
            if (!m_frameWatchdogTimer.isActive()) {
                m_frameWatchdogTimer.start(liveWatchdogMs);
            }
            return;
        }

        // Only ping wake.sock when waking from idle (>3 VSyncs since last external VSync)
        // so steady-state frames lock strictly to Android Choreographer / external timerfd VSync.
        if (frameSubmitted) {
            m_backend->pingWakeSocket('W');
        }
        m_softwareFallbackActive = true;
        m_vsyncMonitor->arm();
        return;
    }

    applyEffectiveRefreshRate(now, /*wakeRenderLoopTimer=*/false, nullptr);
    m_softwareFallbackActive = false;
    m_vsyncMonitor->arm();
}

void MojitoHwcOutput::onSoftwareVblank(std::chrono::nanoseconds timestamp)
{
    if (m_vsyncNotifier && !m_softwareFallbackActive) {
        return;
    }
    m_softwareFallbackActive = false;
    completePendingFrame(nextMonotonicTimestamp(static_cast<uint64_t>(std::max<int64_t>(0, timestamp.count()))));
}

void MojitoHwcOutput::onExternalVsyncReadable()
{
    uint64_t counter = 0;
    while (true) {
        const ssize_t n = ::read(m_vsyncEventFd, &counter, sizeof(counter));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
    }

    if (!m_shm) {
        return;
    }

    const bool visible = queryDisplayVisible();
    if (!visible) {
        setVisibilityInhibited(true);
        completePendingFrame(nextMonotonicTimestamp());
        return;
    }

    const auto now = steadyNowNs();
    m_resumePacing.pulse(now, m_lastExternalVsyncTimeNs, m_lastInputActivityNs, m_kgslSlots);
    m_lastExternalVsyncTimeNs = now;
    m_softwareFallbackActive = false;
    m_staleShmTimeNs = 0;

    if (m_inhibitedByVisibility) {
        setVisibilityInhibited(false);
    }

    const uint64_t shmPeriodNs = m_shm->period_ns.load(std::memory_order_acquire);
    syncRenderLoopRefreshFromShm(shmPeriodNs);

    const uint64_t shmTimeNs = m_shm->frame_time_ns.load(std::memory_order_acquire);
    completePendingFrame(nextMonotonicTimestamp(shmTimeNs));
}

void MojitoHwcOutput::onWatchdogTimeout()
{
    if (!m_frame || m_pendingFrameDeadlineNs.count() == 0) {
        // Coalesced watchdog expired after frame already presented; stay disarmed at idle.
        return;
    }
    const auto now = steadyNowNs();
    if (now < m_pendingFrameDeadlineNs) {
        const int remMs = std::max<int>(
            m_resumePending ? 1 : 8,
            static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(m_pendingFrameDeadlineNs - now).count()) + 1);
        m_frameWatchdogTimer.start(remMs);
        return;
    }
    if (m_resumePending) {
        // Keep the real clock attached and let a late callback resynchronise.
        completePendingFrame(nextMonotonicTimestamp());
        return;
    }
    if (m_perfLogEnabled) {
        m_perfWatchdogFallbacks++;
    }
    m_lastExternalVsyncTimeNs = std::chrono::nanoseconds::zero();
    m_softwareFallbackActive = false;
    m_staleShmTimeNs = m_shm ? m_shm->frame_time_ns.load(std::memory_order_acquire) : 0;

    if (!m_shm) {
        completePendingFrame(nextMonotonicTimestamp());
        return;
    }
    if (!queryDisplayVisible()) {
        setVisibilityInhibited(true);
        completePendingFrame(nextMonotonicTimestamp());
        return;
    }
    completePendingFrame(nextMonotonicTimestamp());
}

void MojitoHwcOutput::onVisibilityPollTimeout()
{
    if (!m_shm) {
        m_visibilityPollTimer.stop();
        return;
    }
    if (queryDisplayVisible()) {
        setVisibilityInhibited(false);
    }
}

} // namespace mojito_hwc
