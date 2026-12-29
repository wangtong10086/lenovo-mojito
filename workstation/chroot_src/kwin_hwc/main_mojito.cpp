#include "mojito_clipboard_bridge.h"
#include "mojito_display_peers.h"
#include "mojito_desktop_shortcuts.h"
#include "mojito_hwc_backend.h"
#include "mojito_hwc_protocol.h"
#include "mojito_occlusion.h"

#include "config-kwin.h"

#include "compositor_wayland.h"
#include "core/outputbackend.h"
#include "core/session.h"
#include "effect/effecthandler.h"
#include "inputmethod.h"
#include "main.h"
#include "tabletmodemanager.h"
#include "utils/realtime.h"
#include "wayland/display.h"
#include "wayland_server.h"
#include "window.h"
#include "workspace.h"

#if KWIN_BUILD_X11
#include "wayland/surface.h"
#include "x11window.h"
#include "xwayland/xwayland.h"
#include "xwayland/xwaylandlauncher.h"
#endif

#include <KConfigWatcher>
#include <KCrash>
#include <KDesktopFile>
#include <KLocalizedString>
#include <KShell>
#include <KSignalHandler>

#include <QCommandLineParser>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDebug>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QProcess>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QStandardPaths>
#include <QTimer>
#include <QtPlugin>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <iostream>
#include <linux/dma-buf.h>
#include <memory>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <wayland-server-core.h>

namespace {
struct PeerListener
{
    wl_listener listener;
    int fd;
};

void peerClosed(wl_listener *listener, void *)
{
    auto *peer = reinterpret_cast<PeerListener *>(listener);
    mojito_peer_close(peer->fd);
    wl_list_remove(&listener->link);
    delete peer;
}

void peerConnected(wl_listener *, void *data)
{
    auto *client = static_cast<wl_client *>(data);
    const int fd = wl_client_get_fd(client);
    mojito_peer_open(fd);
    auto *peer = new PeerListener{{{}, peerClosed}, fd};
    wl_client_add_destroy_listener(client, &peer->listener);
}
}

// Kernel 5.15.167 lacks DMA_BUF_IOCTL_EXPORT_SYNC_FILE (ENOTTY), and Mesa 25.0.7
// libgallium skips close(dmabuf_fd) on ENOTTY, leaking 2 dmabuf fds per frame.
// Returning fd = -1 (already-signaled sync_file) only when the kernel returns
// ENOTTY lets libgallium take its normal cleanup path while preserving real
// kernel sync_file behavior on newer kernels.
extern "C" __attribute__((visibility("default"))) int drmIoctl(int fd, unsigned long request, void *arg)
{
    using DrmIoctlFn = int (*)(int, unsigned long, void *);
    static std::atomic<DrmIoctlFn> realFn{nullptr};
    DrmIoctlFn fn = realFn.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<DrmIoctlFn>(dlsym(RTLD_NEXT, "drmIoctl"));
        if (!fn) {
            errno = ENOSYS;
            return -1;
        }
        realFn.store(fn, std::memory_order_release);
    }
    const int ret = fn(fd, request, arg);
    if (__builtin_expect(ret == -1 && errno == ENOTTY && request == DMA_BUF_IOCTL_EXPORT_SYNC_FILE && arg != nullptr, 0)) {
        auto *syncReq = static_cast<struct dma_buf_export_sync_file *>(arg);
        syncReq->fd = -1;
        errno = 0;
        return 0;
    }
    return ret;
}

Q_IMPORT_PLUGIN(KWinIntegrationPlugin)
#if KWIN_BUILD_GLOBALSHORTCUTS
Q_IMPORT_PLUGIN(KGlobalAccelImpl)
#endif
Q_IMPORT_PLUGIN(KWindowSystemKWinPlugin)
Q_IMPORT_PLUGIN(KWinIdleTimePoller)

namespace mojito_hwc {

namespace {

rlimit g_originalNofileLimit = {
    .rlim_cur = 0,
    .rlim_max = 0,
};

bool bumpNofileLimit()
{
    if (getrlimit(RLIMIT_NOFILE, &g_originalNofileLimit) == -1) {
        std::cerr << "Failed to bump RLIMIT_NOFILE limit, getrlimit() failed: " << std::strerror(errno) << std::endl;
        return false;
    }

    rlimit limit = g_originalNofileLimit;
    limit.rlim_cur = limit.rlim_max;
    if (setrlimit(RLIMIT_NOFILE, &limit) == -1) {
        std::cerr << "Failed to bump RLIMIT_NOFILE limit, setrlimit() failed: " << std::strerror(errno) << std::endl;
        return false;
    }
    return true;
}

void restoreNofileLimit()
{
    if (setrlimit(RLIMIT_NOFILE, &g_originalNofileLimit) == -1) {
        std::cerr << "Failed to restore RLIMIT_NOFILE limit" << std::endl;
    }
}

class ShengApplication : public KWin::Application
{
    Q_OBJECT

public:
    ShengApplication(int &argc, char **argv)
        : KWin::Application(OperationModeWayland, argc, argv)
    {
    }

    ~ShengApplication() override
    {
        setTerminating();
        if (!KWin::waylandServer()) {
            return;
        }

        destroyPlugins();

        if (KWin::effects) {
            KWin::effects->unloadAllEffects();
        }
#if KWIN_BUILD_X11
        m_xwayland.reset();
#endif
        m_clipboardBridge.reset();
        destroyColorManager();
        destroyWorkspace();

        destroyInputMethod();
        destroyCompositor();
        destroyInput();

        delete KWin::WaylandServer::self();
    }

    void setMojitoHwcBackend(MojitoHwcBackend *backend)
    {
        m_hwcBackend = backend;
    }

#if KWIN_BUILD_X11
    void setStartXwayland(bool start)
    {
        m_startXWayland = start;
    }
    void addXwaylandSocketFileDescriptor(int fd)
    {
        m_xwaylandListenFds << fd;
    }
    void setXwaylandDisplay(const QString &display)
    {
        m_xwaylandDisplay = display;
    }
    void setXwaylandXauthority(const QString &xauthority)
    {
        m_xwaylandXauthority = xauthority;
    }
    KWin::XwaylandInterface *xwayland() const override
    {
        return m_xwayland.get();
    }
#endif

    void setApplicationsToStart(const QStringList &applications)
    {
        m_applicationsToStart = applications;
    }

    void setInputMethodServerToStart(const QString &inputMethodServer)
    {
        m_inputMethodServerToStart = inputMethodServer;
    }

    void setSessionArgument(const QString &session)
    {
        m_sessionArgument = session;
    }

protected:
    void performStartup() override
    {
        createOptions();

        if (!outputBackend()->initialize()) {
            std::exit(1);
        }

        createInput();
        createInputMethod();
        createTabletModeManager();

        auto compositor = KWin::WaylandCompositor::create();
        compositor->createRenderer();
        createWorkspace();
        installShowingDesktopGuard();
        QTimer::singleShot(0, KWin::workspace(), [] {
            auto *ws = KWin::workspace();
            new mojito_hwc::Occlusion(ws, ws);
        });
        createColorManager();
        if (!m_hwcBackend || !m_hwcBackend->drmDevice()) {
            // KWin 6.3.6 screencast.so unconditionally dereferences backend->drmDevice()->allocator()
            // in ScreenCastStream::testCreateDmaBuf() even when supportedFormats() is empty.
            // Disable screencast whenever no DRM device/allocator is active (CPU-SHM or surfaceless
            // fallback) so Plasma taskbar hover previews can never SIGSEGV KWin.
            config()->group(QStringLiteral("Plugins")).writeEntry(QStringLiteral("screencastEnabled"), false);
        }
        createPlugins();

        if (KWin::waylandServer() && KWin::waylandServer()->seat() && m_hwcBackend) {
            m_clipboardBridge = std::make_unique<MojitoClipboardBridge>(
                KWin::waylandServer()->seat(), m_hwcBackend, this);
        }

        if (!QQuickWindow::sceneGraphBackend().isEmpty()) {
            QQuickWindow::setSceneGraphBackend(QString());
            QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
        }
        compositor->start();

        if (!KWin::waylandServer()->start()) {
            qFatal("Failed to initialize the Wayland server, exiting now");
        }

#if KWIN_BUILD_X11
        if (m_startXWayland) {
            setXwaylandScale(config()->group(QStringLiteral("Xwayland")).readEntry("Scale", 1.0));

            trackXwaylandOutputs();
            m_xwayland = std::make_unique<KWin::Xwl::Xwayland>(this);
            m_xwayland->xwaylandLauncher()->setListenFDs(m_xwaylandListenFds);
            m_xwayland->xwaylandLauncher()->setDisplayName(m_xwaylandDisplay);
            m_xwayland->xwaylandLauncher()->setXauthority(m_xwaylandXauthority);
            m_xwayland->init();
            connect(m_xwayland.get(), &KWin::Xwl::Xwayland::started, this, &ShengApplication::applyXwaylandScale);
        }
#endif
        startSession();
    }

private:
#if KWIN_BUILD_X11
    void trackXwaylandOutputs()
    {
        // KWin 6.3 only associates native Wayland clients with their
        // primary wl_output. Without that association all presentation
        // feedback for Xwayland windows is discarded by the scene.
        auto *ws = KWin::workspace();
        connect(ws, &KWin::Workspace::windowAdded, this, [ws](KWin::Window *window) {
            if (!qobject_cast<KWin::X11Window *>(window)) {
                return;
            }
            const auto syncOutputs = [window] {
                auto *surface = window->surface();
                if (!surface || window->isDeleted() || !KWin::waylandServer()) {
                    return;
                }
                const QRect rect = window->frameGeometry().toAlignedRect();
                if (rect.isEmpty()) {
                    return;
                }
                auto *display = KWin::waylandServer()->display();
                surface->setOutputs(display->outputsIntersecting(rect),
                                    display->largestIntersectingOutput(rect));
            };
            connect(window, &KWin::Window::surfaceChanged, window, syncOutputs);
            connect(window, &KWin::Window::frameGeometryChanged, window, syncOutputs);
            connect(ws, &KWin::Workspace::outputsChanged, window, syncOutputs);
            syncOutputs();
        });
    }
#endif

    void installShowingDesktopGuard()
    {
        KWin::Workspace *ws = KWin::workspace();
        if (!ws) {
            return;
        }
        auto exitShowingDesktopIfNoDesktopWindow = [ws]() {
            if (!ws->showingDesktop()) {
                return;
            }
            bool hasVisibleDesktop = false;
            const auto windows = ws->windows();
            for (KWin::Window *w : windows) {
                if (w && !w->isDeleted() && w->isDesktop() && !w->isHidden()) {
                    hasVisibleDesktop = true;
                    break;
                }
            }
            if (!hasVisibleDesktop) {
                qWarning("MojitoHwc: auto-exiting showingDesktop (no visible desktop window)");
                ws->setShowingDesktop(false, /*animated=*/false);
            }
        };
        connect(ws, &KWin::Workspace::windowRemoved, this, [ws, exitShowingDesktopIfNoDesktopWindow](KWin::Window *w) {
            if (w && w->isDesktop() && ws->showingDesktop()) {
                QTimer::singleShot(0, ws, exitShowingDesktopIfNoDesktopWindow);
            }
        });
        connect(ws, &KWin::Workspace::showingDesktopChanged, this, [ws, exitShowingDesktopIfNoDesktopWindow](bool showing, bool) {
            if (showing) {
                QTimer::singleShot(0, ws, exitShowingDesktopIfNoDesktopWindow);
            }
        });
    }

    void refreshSettings(const KConfigGroup &group, const QByteArrayList &names)
    {
        if (group.name() == "Wayland" && names.contains("InputMethod")) {
            KDesktopFile file(group.readPathEntry("InputMethod", QString()));
            inputMethod()->setInputMethodCommand(file.desktopGroup().readEntry("Exec", QString()));
        }
#if KWIN_BUILD_X11
        if (group.name() == "Xwayland" && names.contains("Scale")) {
            const qreal scale = group.readEntry("Scale", 1.0);
            if (std::isfinite(scale) && scale > 0.0) {
                setXwaylandScale(std::clamp<qreal>(scale, 0.5, 4.0));
            }
        }
#endif
    }

    void startSession()
    {
        KSharedConfig::Ptr kwinSettings = config();
        m_settingsWatcher = KConfigWatcher::create(kwinSettings);
        connect(m_settingsWatcher.data(), &KConfigWatcher::configChanged, this, &ShengApplication::refreshSettings);

        if (!m_inputMethodServerToStart.isEmpty()) {
            inputMethod()->setInputMethodCommand(m_inputMethodServerToStart);
        } else {
            refreshSettings(kwinSettings->group(QStringLiteral("Wayland")), {"InputMethod"});
        }

        if (!m_sessionArgument.isEmpty()) {
            QStringList arguments = KShell::splitArgs(m_sessionArgument);
            if (!arguments.isEmpty()) {
                QString program = arguments.takeFirst();
                auto *p = new QProcess(this);
                p->setProcessChannelMode(QProcess::ForwardedChannels);
                p->setProcessEnvironment(processStartupEnvironment());
                connect(p, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this, [p](int code, QProcess::ExitStatus status) {
                    p->deleteLater();
                    if (status == QProcess::CrashExit) {
                        qWarning() << "Session process has crashed";
                        QCoreApplication::exit(-1);
                        return;
                    }
                    if (code) {
                        qWarning() << "Session process exited with code" << code;
                    }
                    QCoreApplication::exit(code);
                });
                p->setProgram(program);
                p->setArguments(arguments);
                p->start();
            } else {
                qWarning("Failed to launch the session process: %s is an invalid command",
                         qPrintable(m_sessionArgument));
            }
        }

        if (!m_applicationsToStart.isEmpty()) {
            for (const QString &application : std::as_const(m_applicationsToStart)) {
                QStringList arguments = KShell::splitArgs(application);
                if (arguments.isEmpty()) {
                    qWarning("Failed to launch application: %s is an invalid command",
                             qPrintable(application));
                    continue;
                }
                QString program = arguments.takeFirst();
                auto *p = new QProcess(this);
                p->setProcessChannelMode(QProcess::ForwardedChannels);
                p->setProcessEnvironment(processStartupEnvironment());
                p->setProgram(program);
                p->setArguments(arguments);
                p->startDetached();
                p->deleteLater();
            }
        }
    }

    MojitoHwcBackend *m_hwcBackend = nullptr;
    std::unique_ptr<MojitoClipboardBridge> m_clipboardBridge;
    QStringList m_applicationsToStart;
    QString m_inputMethodServerToStart;
    QString m_sessionArgument;

#if KWIN_BUILD_X11
    bool m_startXWayland = false;
    std::unique_ptr<KWin::Xwl::Xwayland> m_xwayland;
    QList<int> m_xwaylandListenFds;
    QString m_xwaylandDisplay;
    QString m_xwaylandXauthority;
#endif
    KConfigWatcher::Ptr m_settingsWatcher;
};

} // namespace

} // namespace mojito_hwc

static qreal sanitizeAndReadSavedOutputScale(const QString &connectorName, const QSize &startupSize, qreal fallbackScale)
{
    QString configDir = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    if (configDir.isEmpty()) {
        const QByteArray home = qgetenv("HOME");
        if (!home.isEmpty()) {
            configDir = QString::fromLocal8Bit(home) + QStringLiteral("/.config");
        }
    }
    if (configDir.isEmpty()) {
        return fallbackScale;
    }

    const QString configPath = configDir + QStringLiteral("/kwinoutputconfig.json");
    QFile file(configPath);
    if (!file.open(QIODevice::ReadOnly)) {
        return fallbackScale;
    }

    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &parseError);
    file.close();
    if (parseError.error != QJsonParseError::NoError || !doc.isArray()) {
        return fallbackScale;
    }

    qreal resultScale = fallbackScale;
    bool haveResultScale = false;
    bool modified = false;

    QJsonArray rootArray = doc.array();
    for (int i = 0; i < rootArray.size(); ++i) {
        const QJsonValue sectionVal = rootArray.at(i);
        if (!sectionVal.isObject()) {
            continue;
        }
        QJsonObject sectionObj = sectionVal.toObject();
        if (sectionObj.value(QStringLiteral("name")).toString() != QStringLiteral("outputs")) {
            continue;
        }
        const QJsonValue dataVal = sectionObj.value(QStringLiteral("data"));
        if (!dataVal.isArray()) {
            continue;
        }
        QJsonArray outputsArray = dataVal.toArray();
        bool sectionModified = false;
        for (int j = 0; j < outputsArray.size(); ++j) {
            const QJsonValue outVal = outputsArray.at(j);
            if (!outVal.isObject()) {
                continue;
            }
            QJsonObject outObj = outVal.toObject();
            if (outObj.value(QStringLiteral("connectorName")).toString() != connectorName) {
                continue;
            }
            if (!haveResultScale) {
                bool modeMatchesStartup = true;
                const QJsonValue modeVal = outObj.value(QStringLiteral("mode"));
                if (modeVal.isObject() && startupSize.isValid()) {
                    const QJsonObject modeObj = modeVal.toObject();
                    const int savedW = modeObj.value(QStringLiteral("width")).toInt(0);
                    const int savedH = modeObj.value(QStringLiteral("height")).toInt(0);
                    if (savedW > 0 && savedH > 0) {
                        modeMatchesStartup = (savedW == startupSize.width() && savedH == startupSize.height());
                    }
                }
                const QJsonValue scaleVal = outObj.value(QStringLiteral("scale"));
                if (modeMatchesStartup && scaleVal.isDouble()) {
                    const double savedScale = scaleVal.toDouble();
                    if (std::isfinite(savedScale) && savedScale > 0.0) {
                        resultScale = std::clamp<qreal>(savedScale, 0.5, 4.0);
                        haveResultScale = true;
                    }
                }
            }
            bool outModified = false;
            const QJsonValue allowSdrVal = outObj.value(QStringLiteral("allowSdrSoftwareBrightness"));
            if (!allowSdrVal.isBool() || allowSdrVal.toBool()) {
                outObj.insert(QStringLiteral("allowSdrSoftwareBrightness"), false);
                outModified = true;
            }
            if (outObj.contains(QStringLiteral("brightness"))) {
                const QJsonValue brightVal = outObj.value(QStringLiteral("brightness"));
                if (!brightVal.isDouble() || !std::isfinite(brightVal.toDouble())
                    || std::abs(brightVal.toDouble() - 1.0) > 1e-6) {
                    outObj.insert(QStringLiteral("brightness"), 1.0);
                    outModified = true;
                }
            }
            if (outModified) {
                outputsArray[j] = outObj;
                sectionModified = true;
            }
        }
        if (sectionModified) {
            sectionObj.insert(QStringLiteral("data"), outputsArray);
            rootArray[i] = sectionObj;
            modified = true;
        }
    }

    if (modified) {
        const QByteArray updatedBytes = QJsonDocument(rootArray).toJson(QJsonDocument::Indented);
        const QString tmpPath = configPath + QStringLiteral(".tmp");
        QFile tmpFile(tmpPath);
        if (tmpFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            const qint64 written = tmpFile.write(updatedBytes);
            const bool flushed = tmpFile.flush();
            tmpFile.close();
            if (written == updatedBytes.size() && flushed) {
                if (std::rename(QFile::encodeName(tmpPath).constData(),
                                QFile::encodeName(configPath).constData()) != 0) {
                    QFile::remove(tmpPath);
                }
            } else {
                QFile::remove(tmpPath);
            }
        }
    }

    return resultScale;
}

// Only the isolated fixture and the enforcing workstation domain can use
// compositor-only KGSL. Never open an Android display controller for a probe.
static bool displayNodeBlocked(const char *path)
{
    struct stat st;
    return ::stat(path, &st) < 0 && (errno == ENOENT || errno == EACCES);
}

static bool isEnvTruthy(const char *name)
{
    if (!qEnvironmentVariableIsSet(name)) {
        return false;
    }
    const QByteArray val = qgetenv(name).trimmed().toLower();
    return !val.isEmpty() && val != "0" && val != "false" && val != "no" && val != "off";
}

static bool hasMojitoVirtualDrmNode()
{
    struct stat st{};
    return ::stat("/dev/dri/renderD129", &st) == 0
        && S_ISCHR(st.st_mode)
        && major(st.st_rdev) == 226
        && minor(st.st_rdev) == 129
        && ::access("/dev/dri/renderD129", R_OK | W_OK) == 0;
}

int main(int argc, char *argv[])
{
    if (argc == 2 && std::strcmp(argv[1], "--print-hwc-sockets") == 0) {
        std::printf("%s\n%s\n%s\n", mojito_hwc::kDisplaySocketPath, mojito_hwc::kInputSocketPath,
                    mojito_hwc::kWakeSocketPath);
        return 0;
    }
    if (!mojito_hwc::matchesHwcChannel(std::getenv("MOJITO_HWC_EXPECT_SUBDIR"))) {
        std::fputs("HWC test channel mismatch, refusing to start\n", stderr);
        return 2;
    }
    KWin::Application::setupMalloc();
    KWin::Application::setupLocalizedString();
    KWin::gainRealTime();
    if (::sched_getscheduler(0) == SCHED_OTHER) {
        ::setpriority(PRIO_PROCESS, 0, -15);
    }

    std::signal(SIGPIPE, SIG_IGN);

    if (mojito_hwc::bumpNofileLimit()) {
        pthread_atfork(nullptr, nullptr, mojito_hwc::restoreNofileLimit);
    }

    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    QFile kgslAttempt;
    // PipeWire's RT module may put the *entire* process under a zero
    // RLIMIT_RTTIME if there is no RealtimeKit service. Use a drop-in only
    // in KWin, keeping the daemon, media clients and child apps unchanged.
    constexpr auto pwDir = "/usr/local/share/mojito/kwin-pipewire";
    const bool pwReady = QFile::exists(QString::fromLatin1(pwDir) + QStringLiteral("/client.conf"))
        && QFile::exists(QString::fromLatin1(pwDir) + QStringLiteral("/client.conf.d/10-no-rt.conf"));
    if (pwReady && !qEnvironmentVariableIsSet("PIPEWIRE_CONFIG_DIR")) {
        setenv("PIPEWIRE_CONFIG_DIR", pwDir, 1);
    }

    // Gate legacy Turnip+Zink+DRM implicit layer strictly on /etc/mojito-turnip-a830.enabled.
    // Otherwise prefer unified Layer 3 (/dev/dri/renderD129 + 10_mojito.json + mojito_gbm.so),
    // falling back to legacy KGSL-without-renderD129 (for isolated fixtures / rollback) or
    // software llvmpipe when software/recovery/crash-marker is active.
    const bool turnipA830Enabled =
        QFile::exists(QStringLiteral("/etc/mojito-turnip-a830.enabled"))
        && !isEnvTruthy("LIBGL_ALWAYS_SOFTWARE")
        && qEnvironmentVariableIntValue("MOJITO_HWC_NO_DRM") == 0;
    bool layer3Gpu = false;
    if (turnipA830Enabled) {
        setenv("ENABLE_MOJITO_DRM_LAYER", "1", 0);
        setenv("VK_ICD_FILENAMES", "/usr/share/vulkan/icd.d/freedreno_icd.json", 0);
        setenv("MESA_LOADER_DRIVER_OVERRIDE", "zink", 0);
        environment.remove(QStringLiteral("QT_QUICK_BACKEND"));
        environment.remove(QStringLiteral("QMLSCENE_DEVICE"));
    } else {
        const bool displayBlocked =
            displayNodeBlocked("/dev/dri/renderD128") && displayNodeBlocked("/dev/dri/card0");
        const bool fixture = qEnvironmentVariableIntValue("MOJITO_ZINK_SHM") == 1;
        bool softwareForced = QFile::exists(QStringLiteral("/etc/mojito-kwin-software"))
            || isEnvTruthy("MOJITO_KWIN_SOFTWARE")
            || qEnvironmentVariable("MOJITO_GPU_ENV_ROLE") == QStringLiteral("recovery");
        const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");

        const bool layer3Candidate = !fixture && !softwareForced && displayBlocked
            && pwReady && !runtime.isEmpty()
            && hasMojitoVirtualDrmNode()
            && ::access("/dev/kgsl-3d0", R_OK | W_OK) == 0
            && QFile::exists(QStringLiteral("/etc/glvnd/egl_vendor.d/10_mojito.json"))
            && QFile::exists(QStringLiteral("/etc/vulkan/icd.d/freedreno_icd.aarch64.json"))
            && QFile::exists(QStringLiteral("/usr/lib/aarch64-linux-gnu/gbm/mojito_gbm.so"));

        if (layer3Candidate) {
            // Keep the marker on an abnormal exit. The supervisor will get a
            // software compositor on relaunch, including startup failure loops.
            kgslAttempt.setFileName(runtime + QStringLiteral("/mojito-kwin-kgsl.active"));
            if (kgslAttempt.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
                kgslAttempt.write(QByteArray::number(getpid()) + '\n');
                kgslAttempt.flush();
                layer3Gpu = true;
            } else {
                qWarning("MojitoHwc: previous GPU session did not exit cleanly, using software");
                softwareForced = true;
            }
        }

        // Always strip KWin-private / legacy Layer 1-2 env overrides from child startup env.
        for (const char *var : {
                 "ENABLE_MOJITO_DRM_LAYER", "VK_ICD_FILENAMES", "VK_DRIVER_FILES",
                 "MESA_LOADER_DRIVER_OVERRIDE", "GALLIUM_DRIVER", "MOJITO_VK_DMABUF_WSI",
                 "MOJITO_ZINK_SHM", "MESA_VK_WSI_DEBUG", "MOJITO_WSI_DMA",
                 "MOJITO_X11_SHM", "LIBGL_KOPPER_DRI2", "MOJITO_PINNED_UPLOAD",
                 "__EGL_VENDOR_LIBRARY_FILENAMES", "PIPEWIRE_CONFIG_DIR",
             }) {
            environment.remove(QString::fromLatin1(var));
        }

        if (layer3Gpu) {
            // Unified Layer 3 mode: KWin uses /dev/dri/renderD129 via GBM (mojito_gbm.so),
            // GLVND (10_mojito.json), and auto-discovered Turnip Vulkan (226:129) — identical
            // to Xwayland Glamor and Wayland clients, with zero software-mode env leakage.
            for (const char *var : {
                     "LIBGL_ALWAYS_SOFTWARE", "MOJITO_HWC_NO_DRM", "LP_NUM_THREADS",
                     "ENABLE_MOJITO_DRM_LAYER", "VK_ICD_FILENAMES", "VK_DRIVER_FILES",
                     "__EGL_VENDOR_LIBRARY_FILENAMES", "MESA_LOADER_DRIVER_OVERRIDE",
                     "GALLIUM_DRIVER", "MOJITO_VK_DMABUF_WSI", "MESA_VK_WSI_DEBUG",
                     "MOJITO_WSI_DMA", "MOJITO_X11_SHM", "LIBGL_KOPPER_DRI2",
                 }) {
                unsetenv(var);
            }
            environment.remove(QStringLiteral("LIBGL_ALWAYS_SOFTWARE"));
            environment.remove(QStringLiteral("MOJITO_HWC_NO_DRM"));
            environment.remove(QStringLiteral("LP_NUM_THREADS"));
            environment.remove(QStringLiteral("QSG_RHI_BACKEND"));
            environment.remove(QStringLiteral("QT_QUICK_BACKEND"));
            environment.remove(QStringLiteral("QMLSCENE_DEVICE"));
            environment.remove(QStringLiteral("MOJITO_GPU_ENV_ROLE"));
            setenv("QSG_RHI_BACKEND", "opengl", 1);
            if (!QFile::exists(QStringLiteral("/etc/mojito-xwayland-stock"))) {
                qputenv("PATH", QByteArray("/usr/local/lib/mojito-kwin-kgsl:") + qgetenv("PATH"));
            }
            if (!QFile::exists(QStringLiteral("/etc/mojito-kwin-no-pinned"))) {
                setenv("MOJITO_PINNED_UPLOAD", "1", 1);
            }
            qInfo("MojitoHwc: unified Layer 3 GPU mode active (/dev/dri/renderD129)");
        } else {
            // Software fallback or legacy pre-Layer-3 KGSL (without renderD129 / isolated fixture).
            // Pin KWin's own EGL vendor to distro Mesa (50_mesa.json) so 10_mojito.json never
            // alters llvmpipe or legacy mojito-kwin-kgsl compositor startup.
            if (QFile::exists(QStringLiteral("/usr/share/glvnd/egl_vendor.d/50_mesa.json"))) {
                setenv("__EGL_VENDOR_LIBRARY_FILENAMES", "/usr/share/glvnd/egl_vendor.d/50_mesa.json", 1);
            }
            const bool noDrm = qEnvironmentVariableIntValue("MOJITO_HWC_NO_DRM") == 1 && displayBlocked;
            bool zinkShm = !softwareForced && fixture && noDrm
                && !qEnvironmentVariableIsEmpty("VK_DRIVER_FILES")
                && QFile::exists(qEnvironmentVariable("VK_DRIVER_FILES"));
            const auto icd = QStringLiteral("/usr/local/lib/mojito-kwin-kgsl/icd.json");
            if (!softwareForced && !fixture && noDrm && pwReady && !runtime.isEmpty()
                && QFile::exists(icd)
                && QFile::exists(QStringLiteral("/usr/local/lib/mojito-kwin-kgsl/libvulkan_freedreno.so"))) {
                kgslAttempt.setFileName(runtime + QStringLiteral("/mojito-kwin-kgsl.active"));
                if (kgslAttempt.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
                    kgslAttempt.write(QByteArray::number(getpid()) + '\n');
                    kgslAttempt.flush();
                    setenv("VK_DRIVER_FILES", QFile::encodeName(icd).constData(), 1);
                    zinkShm = true;
                } else {
                    qWarning("MojitoHwc: previous KGSL session did not exit cleanly, using software");
                }
            }
            unsetenv("ENABLE_MOJITO_DRM_LAYER");
            unsetenv("VK_ICD_FILENAMES");
            unsetenv("MESA_LOADER_DRIVER_OVERRIDE");
            unsetenv("GALLIUM_DRIVER");
            unsetenv("MOJITO_VK_DMABUF_WSI");
            unsetenv("MESA_VK_WSI_DEBUG");
            unsetenv("MOJITO_WSI_DMA");
            setenv("LIBGL_ALWAYS_SOFTWARE", "1", 0);
            setenv("MOJITO_HWC_NO_DRM", "1", 0);
            setenv("QSG_RHI_BACKEND", "opengl", 1);
            environment.insert(QStringLiteral("LIBGL_ALWAYS_SOFTWARE"), QStringLiteral("1"));
            environment.insert(QStringLiteral("MOJITO_HWC_NO_DRM"), QStringLiteral("1"));
            environment.insert(QStringLiteral("QSG_RHI_BACKEND"), QStringLiteral("opengl"));
            if (zinkShm) {
                if (!fixture && !QFile::exists(QStringLiteral("/etc/mojito-xwayland-stock"))) {
                    qputenv("PATH", QByteArray("/usr/local/lib/mojito-kwin-kgsl:") + qgetenv("PATH"));
                }
                if (!QFile::exists(QStringLiteral("/etc/mojito-kwin-no-pinned"))) {
                    setenv("MOJITO_PINNED_UPLOAD", "1", 1);
                }
                unsetenv("LIBGL_ALWAYS_SOFTWARE");
                setenv("GALLIUM_DRIVER", "zink", 1);
                setenv("MESA_LOADER_DRIVER_OVERRIDE", "zink", 1);
            } else {
                setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
                setenv("MOJITO_HWC_NO_DRM", "1", 1);
                unsetenv("VK_DRIVER_FILES");
            }
        }
    }
    // Disable Mesa glthread in KWin itself: eliminates kwin_wayla:gl0 futex ping-pong (~275 cs/s)
    // on GL fallback frames. Child apps inherit `environment` captured above, so they are unaffected.
    setenv("mesa_glthread", "false", 1);
    // Never spawn drkonqi on crash in KWin or spawned KDE daemons: drkonqi --platform wayland
    // connects back to the paused compositor's wayland-0 socket and deadlocks kwin_wayland_wrapper.
    setenv("KDE_DEBUG", "1", 1);
    environment.insert(QStringLiteral("KDE_DEBUG"), QStringLiteral("1"));
    // Default to hardware Night Light via Android SurfaceFlinger color transform (sysctrl_helper
    // set_night_light_cct RPC), allowing caller override with MOJITO_HW_NIGHTLIGHT=0 or MOJITO_SW_NIGHTLIGHT=1.
    if (qEnvironmentVariableIntValue("MOJITO_SW_NIGHTLIGHT") != 1) {
        setenv("MOJITO_HW_NIGHTLIGHT", "1", 0);
    }

    // Enforce KWin's internal QPA plugin and prevent stale software QtQuick env vars from
    // poisoning KWin's internal views (TabBox / Overview) before QGuiApplication init.
    unsetenv("QT_QUICK_BACKEND");
    unsetenv("QMLSCENE_DEVICE");
    setenv("KWIN_FORCE_OWN_QPA", "1", 1);
    setenv("QT_QPA_PLATFORM", "wayland-org.kde.kwin.qpa", 1);
    if (qEnvironmentVariableIsSet("MOJITO_DISABLE_SHADER_CACHE")) {
        QCoreApplication::setAttribute(Qt::AA_DisableShaderDiskCache);
    }

    mojito_hwc::ShengApplication a(argc, argv);

    // Qt 6.8 QQuickWindow::setGraphicsApi(OpenGL) does not clear a prior
    // setSceneGraphBackend("software") installed by KDEPlasmaPlatformTheme6's
    // Q_COREAPP_STARTUP_FUNCTION when kdeglobals has stale
    // [QtQuickRendererSettings] SceneGraphBackend=software. Reset to default RHI +
    // OpenGL here (before any QQuickWindow / contextFactory() runs) so TabBox
    // (Alt+Tab) and Overview keep WindowThumbnailItem::useGlThumbnails() == true.
    QQuickWindow::setSceneGraphBackend(QString());
    QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);

    qunsetenv("KWIN_FORCE_OWN_QPA");
    qunsetenv("QT_QPA_PLATFORM");

    KSignalHandler::self()->watchSignal(SIGTERM);
    KSignalHandler::self()->watchSignal(SIGINT);
    KSignalHandler::self()->watchSignal(SIGHUP);
    // These signals request an orderly shutdown. Forwarding their number to
    // exit(int) misclassifies a normal stop as a GPU crash on the next start.
    QObject::connect(KSignalHandler::self(), &KSignalHandler::signalReceived,
                     &a, [](int) { QCoreApplication::exit(0); });

    KWin::Application::createAboutData();
    KCrash::setDrKonqiEnabled(false);
    KCrash::initialize();
    KCrash::setDrKonqiEnabled(false);

#if KWIN_BUILD_X11
    QCommandLineOption xwaylandOption(QStringLiteral("xwayland"),
                                      i18n("Start a rootless Xwayland server."));
#endif
    QCommandLineOption waylandSocketOption(QStringList{QStringLiteral("s"), QStringLiteral("socket")},
                                           i18n("Name of the Wayland socket to listen on. If not set \"wayland-0\" is used."),
                                           QStringLiteral("socket"));
    QCommandLineOption waylandSocketFdOption(QStringLiteral("wayland-fd"),
                                             i18n("Wayland socket to use for incoming connections."),
                                             QStringLiteral("wayland-fd"));
#if KWIN_BUILD_X11
    QCommandLineOption xwaylandListenFdOption(QStringLiteral("xwayland-fd"),
                                              i18n("XWayland socket to use for Xwayland's incoming connections"),
                                              QStringLiteral("xwayland-fds"));
    QCommandLineOption xwaylandDisplayOption(QStringLiteral("xwayland-display"),
                                             i18n("Name of the xwayland display that has been pre-set up"),
                                             QStringLiteral("xwayland-display"));
    QCommandLineOption xwaylandXAuthorityOption(QStringLiteral("xwayland-xauthority"),
                                                i18n("Name of the xauthority file"),
                                                QStringLiteral("xwayland-xauthority"));
#endif
    QCommandLineOption widthOption(QStringLiteral("width"),
                                   QStringLiteral("Output pixel width (default 3840)."),
                                   QStringLiteral("width"));
    widthOption.setDefaultValue(QStringLiteral("3840"));

    QCommandLineOption heightOption(QStringLiteral("height"),
                                    QStringLiteral("Output pixel height (default 2560)."),
                                    QStringLiteral("height"));
    heightOption.setDefaultValue(QStringLiteral("2560"));

    QCommandLineOption scaleOption(QStringLiteral("scale"),
                                   QStringLiteral("Output logical scale factor (default 2.0)."),
                                   QStringLiteral("scale"));
    scaleOption.setDefaultValue(QStringLiteral("2.0"));

    QCommandLineOption refreshOption(QStringLiteral("refresh"),
                                     QStringLiteral("Output refresh rate in mHz (default 144000)."),
                                     QStringLiteral("refresh"));
    refreshOption.setDefaultValue(QStringLiteral("144000"));

    QCommandLineOption replaceOption(QStringLiteral("replace"),
                                     i18n("Exits this instance so it can be restarted."));
    QCommandLineOption locale1Option(QStringLiteral("locale1"),
                                     i18n("Extract locale information from locale1 rather than the user's configuration"));
    QCommandLineOption inputMethodOption(QStringLiteral("inputmethod"),
                                         i18n("Input method that KWin starts."),
                                         QStringLiteral("path/to/imserver"));

#if KWIN_BUILD_SCREENLOCKER
    QCommandLineOption screenLockerOption(QStringLiteral("lockscreen"),
                                          i18n("Starts the session in locked mode."));
    QCommandLineOption noScreenLockerOption(QStringLiteral("no-lockscreen"),
                                            i18n("Starts the session without lock screen support."));
#endif
    QCommandLineOption noGlobalShortcutsOption(QStringLiteral("no-global-shortcuts"),
                                               i18n("Starts the session without global shortcuts support."));
#if KWIN_BUILD_ACTIVITIES
    QCommandLineOption noActivitiesOption(QStringLiteral("no-kactivities"),
                                          i18n("Disable KActivities integration."));
#endif
    QCommandLineOption exitWithSessionOption(QStringLiteral("exit-with-session"),
                                             i18n("Exit after the session application, which is started by KWin, closed."),
                                             QStringLiteral("/path/to/session"));

    QCommandLineParser parser;
    a.setupCommandLine(&parser);
#if KWIN_BUILD_X11
    parser.addOption(xwaylandOption);
    parser.addOption(xwaylandListenFdOption);
    parser.addOption(xwaylandDisplayOption);
    parser.addOption(xwaylandXAuthorityOption);
#endif
    parser.addOption(waylandSocketOption);
    parser.addOption(waylandSocketFdOption);
    parser.addOption(widthOption);
    parser.addOption(heightOption);
    parser.addOption(scaleOption);
    parser.addOption(refreshOption);
    parser.addOption(replaceOption);
    parser.addOption(locale1Option);
    parser.addOption(inputMethodOption);
#if KWIN_BUILD_SCREENLOCKER
    parser.addOption(screenLockerOption);
    parser.addOption(noScreenLockerOption);
#endif
    parser.addOption(noGlobalShortcutsOption);
#if KWIN_BUILD_ACTIVITIES
    parser.addOption(noActivitiesOption);
#endif
    parser.addOption(exitWithSessionOption);
    parser.addPositionalArgument(QStringLiteral("applications"),
                                 i18n("Applications to start once Wayland and Xwayland server are started"),
                                 QStringLiteral("[/path/to/application...]"));

    parser.process(a);
    a.processCommandLine(&parser);

#if KWIN_BUILD_ACTIVITIES
    if (parser.isSet(noActivitiesOption)) {
        a.setUseKActivities(false);
    }
#endif

    if (parser.isSet(replaceOption)) {
        QDBusMessage msg = QDBusMessage::createMethodCall(QStringLiteral("org.kde.KWin"), QStringLiteral("/KWin"),
                                                          QStringLiteral("org.kde.KWin"), QStringLiteral("replace"));
        QDBusConnection::sessionBus().call(msg, QDBus::NoBlock);
        return 0;
    }

    if (parser.isSet(exitWithSessionOption)) {
        a.setSessionArgument(parser.value(exitWithSessionOption));
    }

    if (parser.isSet(locale1Option)) {
        a.setFollowLocale1(true);
    } else {
        a.setFollowLocale1(a.config()->group(QStringLiteral("Wayland")).readEntry("FollowLocale1", false));
    }

    bool ok = false;
    const int width = parser.value(widthOption).toInt(&ok);
    if (!ok || width <= 0) {
        std::cerr << "FATAL ERROR incorrect value for width" << std::endl;
        return 1;
    }
    const int height = parser.value(heightOption).toInt(&ok);
    if (!ok || height <= 0) {
        std::cerr << "FATAL ERROR incorrect value for height" << std::endl;
        return 1;
    }
    qreal scale = parser.value(scaleOption).toDouble(&ok);
    if (!ok || !std::isfinite(scale) || scale <= 0.0) {
        std::cerr << "FATAL ERROR incorrect value for scale" << std::endl;
        return 1;
    }
    const qreal sanitizedScale =
        sanitizeAndReadSavedOutputScale(QStringLiteral("MOJITO-0"), QSize(width, height), scale);
    if (!parser.isSet(scaleOption)) {
        scale = sanitizedScale;
    }
    const int refreshMhz = parser.value(refreshOption).toInt(&ok);
    if (!ok || refreshMhz <= 0) {
        std::cerr << "FATAL ERROR incorrect value for refresh" << std::endl;
        return 1;
    }

    a.setSession(KWin::Session::create(KWin::Session::Type::Noop));
    auto backend = std::make_unique<mojito_hwc::MojitoHwcBackend>(QSize(width, height), scale, refreshMhz);
    a.setMojitoHwcBackend(backend.get());
    a.setOutputBackend(std::move(backend));

    KWin::WaylandServer *server = KWin::WaylandServer::create();
    static wl_listener peerCreated{{}, peerConnected};
    if (access("/usr/local/lib/mojito-gpu/active/env.sh", R_OK) == 0) {
        mojito_peers_init("mojito-display-v1-wayland");
        if (mojito_peers)
            wl_display_add_client_created_listener(*server->display(), &peerCreated);
    }
#if KWIN_BUILD_SCREENLOCKER
    if (parser.isSet(screenLockerOption)) {
        a.setInitiallyLocked(true);
    } else if (parser.isSet(noScreenLockerOption)) {
        a.setSupportsLockScreen(false);
    }
#endif
    if (parser.isSet(noGlobalShortcutsOption)) {
        a.setSupportsGlobalShortcuts(false);
    }

    const QString socketName = parser.value(waylandSocketOption);
    if (parser.isSet(waylandSocketFdOption)) {
        bool fdOk = false;
        const int fd = parser.value(waylandSocketFdOption).toInt(&fdOk);
        if (fdOk) {
            fcntl(fd, F_SETFD, FD_CLOEXEC);
            server->display()->addSocketFileDescriptor(fd, socketName);
        } else {
            std::cerr << "FATAL ERROR: could not parse socket FD" << std::endl;
            return 1;
        }
    } else {
        if (!server->display()->addSocketName(socketName)) {
            std::cerr << "FATAL ERROR: could not add wayland socket " << qPrintable(socketName) << std::endl;
            return 1;
        }
        qInfo() << "Accepting client connections on sockets:" << server->display()->socketNames();
    }

    if (!server->init()) {
        std::cerr << "FATAL ERROR: could not create Wayland server" << std::endl;
        return 1;
    }

    QObject::connect(&a, &KWin::Application::workspaceCreated, server, &KWin::WaylandServer::initWorkspace);

#if KWIN_BUILD_X11
    if (parser.isSet(xwaylandOption)) {
        a.setStartXwayland(true);

        if (parser.isSet(xwaylandListenFdOption)) {
            const QStringList fdStrings = parser.values(xwaylandListenFdOption);
            for (const QString &fdString : fdStrings) {
                bool fdOk = false;
                const int fd = fdString.toInt(&fdOk);
                if (fdOk) {
                    fcntl(fd, F_SETFD, FD_CLOEXEC);
                    a.addXwaylandSocketFileDescriptor(fd);
                }
            }
            if (parser.isSet(xwaylandDisplayOption)) {
                a.setXwaylandDisplay(parser.value(xwaylandDisplayOption));
            } else {
                std::cerr << "Using xwayland-fd without xwayland-display is undefined" << std::endl;
                return 1;
            }
            if (parser.isSet(xwaylandXAuthorityOption)) {
                a.setXwaylandXauthority(parser.value(xwaylandXAuthorityOption));
            }
        }
    }
#endif

    if (!turnipA830Enabled && !layer3Gpu) {
        // KWin 6.3.6 screencast.so unconditionally dereferences backend->drmDevice()->allocator()
        // in ScreenCastStream::testCreateDmaBuf() even when supportedFormats() is empty.
        // Force-disable the screencast plugin while drmDevice() == nullptr (CPU-SHM mode) so
        // Plasma taskbar hover previews can never SIGSEGV KWin even if kwinrc is deleted/reset.
        // In Layer 3 mode (/dev/dri/renderD129), mojito_gbm.so provides a valid allocator.
        a.config()->group(QStringLiteral("Plugins")).writeEntry(QStringLiteral("screencastEnabled"), false);
    }

    a.setProcessStartupEnvironment(environment);
    a.setApplicationsToStart(parser.positionalArguments());
    a.setInputMethodServerToStart(parser.value(inputMethodOption));
    a.start();
    mojito_hwc::watchShortcuts(&a);

    const int status = a.exec();
    if (status == 0 && kgslAttempt.isOpen()) {
        kgslAttempt.remove();
    }
    return status;
}

#include "main_mojito.moc"
