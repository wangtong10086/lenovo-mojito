#include "mojito_hwc_input.h"

#include "mojito_hwc_backend.h"
#include "mojito_hwc_output.h"
#include "mojito_input_dbus.h"

#include "core/output.h"
#include "cursor.h"
#include "effect/globals.h"
#include "input.h"
#include "keyboard_input.h"
#include "main.h"
#include "wayland/clientconnection.h"
#include "wayland/display.h"
#include "wayland/seat.h"
#include "wayland/surface.h"
#include "wayland/textinput_v1.h"
#include "wayland/textinput_v2.h"
#include "wayland/textinput_v3.h"
#include "wayland_server.h"
#include "workspace.h"
#include "xkb.h"

#include <QProcess>
#include <QSocketNotifier>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <linux/input-event-codes.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace mojito_hwc {

namespace {

uint64_t steadyNowUs()
{
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch());
    return static_cast<uint64_t>(std::max<int64_t>(0, us.count()));
}

// KWin consumes logical pixels. Absolute and legacy packets already use
// logical coordinates. Calibrated mouse packets scale with the active
// Android display density (matching output->scale()), whereas touchpad
// packets are always calibrated in internal-panel physical pixels (~355 PPI,
// 2.0x reference scale) — dividing them by a 1.0x/1.25x external monitor
// scale would double cursor speed.
QPointF relativeDelta(const ShwcInputPacket &pkt, const KWin::Output *output)
{
    const QPointF pixels(pkt.x, pkt.y);
    if (!(pkt.flags & kInputFlagPanelPixels) || !output || output->scale() <= 0) {
        return pixels;
    }
    qreal divisor = output->scale();
    if (pkt.flags & kInputFlagTouchpad) {
        if (const auto *hwcOut = qobject_cast<const MojitoHwcOutput *>(output);
            hwcOut && !hwcOut->isInternalDisplay() && hwcOut->builtInScale() > 0.0) {
            divisor = hwcOut->builtInScale();
        }
    }
    return pixels / divisor;
}

// Consumer-page actions are distinct from plain F8..F11 sent to clients.
// Do not run a shell, expose the compositor GPU environment, or act over
// the lock screen. Use the same session environment as other KWin apps.
void handlePogoAction(uint32_t action)
{
    auto *ws = KWin::workspace();
    if (!ws || !KWin::waylandServer() || KWin::waylandServer()->isScreenLocked()) {
        return;
    }
    QProcess app;
    switch (action) {
    case KEY_FULL_SCREEN:
        if (ws->activeWindow()) {
            ws->slotWindowFullScreen();
        }
        return;
    case KEY_SCALE:
        if (ws->activeWindow()) {
            ws->quickTileWindow(KWin::QuickTileFlag::Left);
        }
        return;
    case KEY_SELECTIVE_SCREENSHOT:
        app.setProgram(QStringLiteral("/usr/bin/spectacle"));
        app.setArguments({QStringLiteral("-r")});
        break;
    case KEY_SEARCH:
        app.setProgram(QStringLiteral("/usr/bin/krunner"));
        break;
    case KEY_CONFIG:
        app.setProgram(QStringLiteral("/usr/bin/systemsettings"));
        break;
    default:
        return;
    }
    app.setProcessEnvironment(KWin::kwinApp()->processStartupEnvironment());
    if (!app.startDetached()) {
        qWarning("MojitoHwcInputBackend: failed to launch keyboard action %u", action);
    }
}

} // namespace

class ShengTabletTool : public KWin::InputDeviceTabletTool
{
public:
    explicit ShengTabletTool(QObject *parent = nullptr)
        : KWin::InputDeviceTabletTool(parent)
    {
    }

    quint64 serialId() const override
    {
        return 1;
    }

    quint64 uniqueId() const override
    {
        return 1;
    }

    Type type() const override
    {
        return Pen;
    }

    QList<Capability> capabilities() const override
    {
        return {Tilt, Pressure};
    }
};

class ShengInputDevice : public KWin::InputDevice
{
public:
    enum Capability {
        CapKeyboard = 1 << 0,
        CapPointer = 1 << 1,
        CapTouch = 1 << 2,
        CapTabletTool = 1 << 3,
        CapTouchpad = 1 << 4,
    };

    ShengInputDevice(QString name, quint32 caps, QObject *parent = nullptr)
        : KWin::InputDevice(parent)
        , m_name(std::move(name))
        , m_caps(caps)
    {
    }

    QString name() const override
    {
        return m_name;
    }

    bool isEnabled() const override
    {
        return m_enabled;
    }

    void setEnabled(bool enabled) override
    {
        m_enabled = enabled;
    }

    KWin::LEDs leds() const override
    {
        return m_leds;
    }

    void setLeds(KWin::LEDs leds) override
    {
        if (m_leds == leds) {
            return;
        }
        m_leds = leds;
        if (m_ledsCallback) {
            m_ledsCallback(leds);
        }
    }

    void setLedsCallback(std::function<void(KWin::LEDs)> cb)
    {
        m_ledsCallback = std::move(cb);
    }

    bool isKeyboard() const override
    {
        return (m_caps & CapKeyboard) != 0;
    }

    bool isPointer() const override
    {
        return (m_caps & CapPointer) != 0;
    }

    bool isTouchpad() const override
    {
        return (m_caps & CapTouchpad) != 0;
    }

    bool isTouch() const override
    {
        return (m_caps & CapTouch) != 0;
    }

    bool isTabletTool() const override
    {
        return (m_caps & CapTabletTool) != 0;
    }

    bool isTabletPad() const override
    {
        return false;
    }

    bool isTabletModeSwitch() const override
    {
        return false;
    }

    bool isLidSwitch() const override
    {
        return false;
    }

private:
    QString m_name;
    quint32 m_caps = 0;
    bool m_enabled = true;
    KWin::LEDs m_leds;
    std::function<void(KWin::LEDs)> m_ledsCallback;
};

MojitoHwcInputBackend::MojitoHwcInputBackend(MojitoHwcBackend *backend, QObject *parent)
    : KWin::InputBackend(parent)
    , m_backend(backend)
    , m_keyboard(std::make_unique<ShengInputDevice>(QStringLiteral("Lenovo Keyboard Pack For Yoga Tab Keyboard"), ShengInputDevice::CapKeyboard))
    , m_pointer(std::make_unique<ShengInputDevice>(QStringLiteral("Mojito Virtual Mouse"), ShengInputDevice::CapPointer))
    , m_touchpad(std::make_unique<ShengInputDevice>(QStringLiteral("Lenovo Keyboard Pack For Yoga Tab Touchpad"), ShengInputDevice::CapPointer | ShengInputDevice::CapTouchpad))
    , m_touch(std::make_unique<ShengInputDevice>(QStringLiteral("Mojito Virtual Touch"), ShengInputDevice::CapTouch))
    , m_tablet(std::make_unique<ShengInputDevice>(QStringLiteral("Mojito Virtual Stylus"), ShengInputDevice::CapTabletTool))
    , m_tabletTool(std::make_unique<ShengTabletTool>())
{
    m_reconnectTimer.setSingleShot(false);
    m_reconnectTimer.setInterval(1000);
    connect(&m_reconnectTimer, &QTimer::timeout, this, &MojitoHwcInputBackend::tryConnectInputMux);
}

MojitoHwcInputBackend::~MojitoHwcInputBackend()
{
    m_inputDbus.reset();
    releaseAllUnlockedInputs();
    setTouchCursorHidden(false);
    disconnectInputMux();
    if (m_backend) {
        m_backend->clearInputBackend(this);
    }

    Q_EMIT deviceRemoved(m_tablet.get());
    Q_EMIT deviceRemoved(m_touch.get());
    Q_EMIT deviceRemoved(m_touchpad.get());
    Q_EMIT deviceRemoved(m_pointer.get());
    Q_EMIT deviceRemoved(m_keyboard.get());
}

void MojitoHwcInputBackend::initialize()
{
    QString outputName = QStringLiteral("MOJITO-0");
    if (auto *out = m_backend->primaryOutput()) {
        outputName = out->name();
        m_touch->setOutputName(outputName);
        m_tablet->setOutputName(outputName);
    }

    m_keyboard->setLedsCallback([this](KWin::LEDs) {
        sendCurrentLedsToMux();
    });

    Q_EMIT deviceAdded(m_keyboard.get());
    Q_EMIT deviceAdded(m_pointer.get());
    Q_EMIT deviceAdded(m_touchpad.get());
    Q_EMIT deviceAdded(m_touch.get());
    Q_EMIT deviceAdded(m_tablet.get());

    m_inputDbus = std::make_unique<MojitoInputDeviceManagerDbus>(
        outputName,
        [this]() {
            onInputDbusConfigChanged();
        },
        this);
    m_touch->setEnabled(m_inputDbus->isTouchscreenEnabled());

    tryConnectInputMux();
    if (m_inputFd < 0) {
        m_reconnectTimer.start();
    }
}

void MojitoHwcInputBackend::tryConnectInputMux()
{
    if (m_inputFd >= 0) {
        return;
    }

    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (std::strlen(kInputSocketPath) >= sizeof(addr.sun_path)) {
        ::close(fd);
        return;
    }
    std::strcpy(addr.sun_path, kInputSocketPath);

    if (::connect(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return;
    }

    const char role = 'K';
    if (::send(fd, &role, 1, MSG_NOSIGNAL) != 1) {
        ::close(fd);
        return;
    }

    m_inputFd = fd;
    m_reconnectTimer.stop();
    m_inputNotifier = std::make_unique<QSocketNotifier>(m_inputFd, QSocketNotifier::Read, this);
    connect(m_inputNotifier.get(), &QSocketNotifier::activated, this, &MojitoHwcInputBackend::onInputMuxReadable);

    sendInputConfigToMux();
    sendCurrentLedsToMux();
}

bool MojitoHwcInputBackend::sendKmuxPacket(const ShwcKmuxPacket &pkt)
{
    if (m_inputFd < 0) {
        return false;
    }
    const auto *data = reinterpret_cast<const uint8_t *>(&pkt);
    size_t sent = 0;
    while (sent < sizeof(pkt)) {
        const ssize_t n = ::send(m_inputFd, data + sent, sizeof(pkt) - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

void MojitoHwcInputBackend::sendCurrentLedsToMux()
{
    if (m_inputFd < 0) {
        return;
    }
    KWin::LEDs leds = m_keyboard ? m_keyboard->leds() : KWin::LEDs();
    if (KWin::input() && KWin::input()->keyboard() && KWin::input()->keyboard()->xkb()) {
        leds = KWin::input()->keyboard()->xkb()->leds();
    }
    // KWin::LED bit order: NumLock=1<<0, CapsLock=1<<1, ScrollLock=1<<2.
    // Wire ShwcKmuxPacket::led_mask bit order: bit0=CapsLock, bit1=NumLock, bit2=ScrollLock.
    uint32_t mask = 0;
    if (leds.testFlag(KWin::LED::CapsLock)) {
        mask |= 0x1u;
    }
    if (leds.testFlag(KWin::LED::NumLock)) {
        mask |= 0x2u;
    }
    if (leds.testFlag(KWin::LED::ScrollLock)) {
        mask |= 0x4u;
    }
    ShwcKmuxPacket pkt{};
    pkt.magic = kKmuxMagic;
    pkt.type = SHWC_KMUX_SET_LEDS;
    pkt.led_mask = mask;
    sendKmuxPacket(pkt);
}

void MojitoHwcInputBackend::sendInputConfigToMux()
{
    if (m_inputFd < 0 || !m_inputDbus) {
        return;
    }
    ShwcKmuxPacket pkt = m_inputDbus->buildKmuxConfigPacket();
    pkt.flags |= kKmuxFlagHasDisplayMode;
    if (m_backend) {
        if (const auto *hwcOut = qobject_cast<const MojitoHwcOutput *>(m_backend->primaryOutput());
            hwcOut && !hwcOut->isInternalDisplay()) {
            pkt.flags |= kKmuxFlagExternalDisplay;
        }
    }
    sendKmuxPacket(pkt);
}

void MojitoHwcInputBackend::onDisplayTopologyChanged()
{
    if (m_backend) {
        if (const auto *hwcOut = qobject_cast<const MojitoHwcOutput *>(m_backend->primaryOutput());
            hwcOut && !hwcOut->isInternalDisplay()) {
            releaseTablet(resolveTimeUs(0));
        }
    }
    sendInputConfigToMux();
}

void MojitoHwcInputBackend::onInputDbusConfigChanged()
{
    if (!m_inputDbus) {
        return;
    }
    const bool touchEnabled = m_inputDbus->isTouchscreenEnabled();
    if (m_touch && m_touch->isEnabled() != touchEnabled) {
        m_touch->setEnabled(touchEnabled);
        if (!touchEnabled && !m_activeTouchIds.empty()) {
            m_activeTouchIds.clear();
            Q_EMIT m_touch->touchCanceled(m_touch.get());
            Q_EMIT m_touch->touchFrame(m_touch.get());
        }
    }
    sendInputConfigToMux();
}

void MojitoHwcInputBackend::disconnectInputMux()
{
    m_rxBuffer.clear();
    if (m_inputNotifier) {
        m_inputNotifier->setEnabled(false);
        m_inputNotifier.reset();
    }
    if (m_inputFd >= 0) {
        ::close(m_inputFd);
        m_inputFd = -1;
    }
    releaseAllMuxInputs();
}

void MojitoHwcInputBackend::onInputMuxReadable()
{
    uint8_t buf[4096];
    bool closed = false;

    while (m_inputFd >= 0) {
        const ssize_t n = ::recv(m_inputFd, buf, sizeof(buf), 0);
        if (n > 0) {
            m_rxBuffer.append(reinterpret_cast<const char *>(buf), static_cast<qsizetype>(n));
        } else if (n == 0) {
            closed = true;
            break;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        } else {
            closed = true;
            break;
        }
    }

    qsizetype offset = 0;
    const qsizetype pktSize = static_cast<qsizetype>(sizeof(ShwcInputPacket));
    ShengInputDevice *dirtyPointerFrameDev = nullptr;
    bool dispatchedAny = false;

    bool hasPendingRel = false;
    bool pendingRelTouchpad = false;
    qreal pendingRelDx = 0.0;
    qreal pendingRelDy = 0.0;
    uint64_t pendingRelTimeUs = 0;

    bool hasPendingScroll = false;
    bool pendingScrollTouchpad = false;
    bool pendingScrollInverted = false;
    KWin::PointerAxisSource pendingScrollSource = KWin::PointerAxisSource::Wheel;
    bool pendingScrollHasV = false;
    bool pendingScrollHasH = false;
    qreal pendingScrollDeltaV = 0.0;
    qreal pendingScrollDeltaH = 0.0;
    int64_t pendingScrollV120 = 0;
    int64_t pendingScrollH120 = 0;
    uint64_t pendingScrollTimeUs = 0;

    auto flushPendingRel = [&]() {
        if (!hasPendingRel) {
            return;
        }
        ShengInputDevice *dev = (pendingRelTouchpad && m_touchpad) ? m_touchpad.get() : m_pointer.get();
        if (dirtyPointerFrameDev && dirtyPointerFrameDev != dev) {
            Q_EMIT dirtyPointerFrameDev->pointerFrame(dirtyPointerFrameDev);
            dirtyPointerFrameDev = nullptr;
        }
        if (dev) {
            setTouchCursorHidden(false);
            const QPointF delta(pendingRelDx, pendingRelDy);
            Q_EMIT dev->pointerMotion(delta, delta, resolveTimeUs(pendingRelTimeUs), dev);
            dirtyPointerFrameDev = dev;
        }
        hasPendingRel = false;
        pendingRelDx = 0.0;
        pendingRelDy = 0.0;
        pendingRelTimeUs = 0;
    };

    auto flushPendingScroll = [&]() {
        if (!hasPendingScroll) {
            return;
        }
        ShengInputDevice *dev = (pendingScrollTouchpad && m_touchpad) ? m_touchpad.get() : m_pointer.get();
        if (dirtyPointerFrameDev && dirtyPointerFrameDev != dev) {
            Q_EMIT dirtyPointerFrameDev->pointerFrame(dirtyPointerFrameDev);
            dirtyPointerFrameDev = nullptr;
        }
        if (dev) {
            setTouchCursorHidden(false);
            const auto ts = resolveTimeUs(pendingScrollTimeUs);
            if (pendingScrollHasV) {
                const qint32 v120 = static_cast<qint32>(std::clamp<int64_t>(pendingScrollV120, INT32_MIN, INT32_MAX));
                Q_EMIT dev->pointerAxisChanged(KWin::PointerAxis::Vertical, pendingScrollDeltaV, v120,
                                               pendingScrollSource, pendingScrollInverted, ts, dev);
            }
            if (pendingScrollHasH) {
                const qint32 h120 = static_cast<qint32>(std::clamp<int64_t>(pendingScrollH120, INT32_MIN, INT32_MAX));
                Q_EMIT dev->pointerAxisChanged(KWin::PointerAxis::Horizontal, pendingScrollDeltaH, h120,
                                               pendingScrollSource, pendingScrollInverted, ts, dev);
            }
            dirtyPointerFrameDev = dev;
        }
        hasPendingScroll = false;
        pendingScrollHasV = false;
        pendingScrollHasH = false;
        pendingScrollDeltaV = 0.0;
        pendingScrollDeltaH = 0.0;
        pendingScrollV120 = 0;
        pendingScrollH120 = 0;
        pendingScrollTimeUs = 0;
    };

    while (m_rxBuffer.size() - offset >= pktSize) {
        ShwcInputPacket pkt{};
        std::memcpy(&pkt, m_rxBuffer.constData() + offset, sizeof(pkt));
        if (pkt.magic != kInputMagic) {
            qWarning("MojitoHwcInputBackend: bad ShwcInputPacket magic 0x%x; reconnecting input.sock", pkt.magic);
            closed = true;
            break;
        }
        offset += pktSize;
        dispatchedAny = true;

        if (pkt.type == SHWC_INPUT_REL_MOTION) {
            flushPendingScroll();
            const bool isTp = (pkt.flags & kInputFlagTouchpad) != 0;
            if (hasPendingRel && pendingRelTouchpad != isTp) {
                flushPendingRel();
            }
            pendingRelTouchpad = isTp;
            const QPointF delta = relativeDelta(pkt, m_backend->primaryOutput());
            pendingRelDx += delta.x();
            pendingRelDy += delta.y();
            pendingRelTimeUs = pkt.time_usec;
            hasPendingRel = true;
            continue;
        }

        if (pkt.type == SHWC_INPUT_SCROLL) {
            flushPendingRel();
            const bool isTp = (pkt.flags & kInputFlagTouchpad) != 0;
            const bool isHoriz = (pkt.code == 1);
            const qreal delta = isHoriz ? static_cast<qreal>(pkt.x) : static_cast<qreal>(pkt.y);
            const auto source = ((pkt.flags & 0x0Fu) == 1u)
                ? KWin::PointerAxisSource::Finger
                : KWin::PointerAxisSource::Wheel;
            const bool inverted = (pkt.flags & kInputFlagScrollInverted) != 0;
            const bool isAxisStop = (delta == 0.0 && pkt.value == 0);
            if (!isAxisStop) {
                if (hasPendingScroll &&
                    (pendingScrollTouchpad != isTp ||
                     pendingScrollSource != source ||
                     pendingScrollInverted != inverted)) {
                    flushPendingScroll();
                }
                pendingScrollTouchpad = isTp;
                pendingScrollSource = source;
                pendingScrollInverted = inverted;
                if (isHoriz) {
                    pendingScrollDeltaH += delta;
                    pendingScrollH120 += pkt.value;
                    pendingScrollHasH = true;
                } else {
                    pendingScrollDeltaV += delta;
                    pendingScrollV120 += pkt.value;
                    pendingScrollHasV = true;
                }
                pendingScrollTimeUs = pkt.time_usec;
                hasPendingScroll = true;
                continue;
            }
            // Zero-delta axis_stop must follow any accumulated motion in its own pointerFrame.
            flushPendingScroll();
            if (dirtyPointerFrameDev) {
                Q_EMIT dirtyPointerFrameDev->pointerFrame(dirtyPointerFrameDev);
                dirtyPointerFrameDev = nullptr;
            }
            dispatchInputPacket(pkt, true, &dirtyPointerFrameDev);
            continue;
        }

        flushPendingRel();
        flushPendingScroll();
        dispatchInputPacket(pkt, true, &dirtyPointerFrameDev);
    }

    flushPendingRel();
    flushPendingScroll();

    if (offset > 0) {
        if (offset >= m_rxBuffer.size()) {
            m_rxBuffer.clear();
        } else {
            m_rxBuffer.remove(0, offset);
        }
    }

    if (dirtyPointerFrameDev) {
        Q_EMIT dirtyPointerFrameDev->pointerFrame(dirtyPointerFrameDev);
        dirtyPointerFrameDev = nullptr;
    }

    if (dispatchedAny && m_backend) {
        m_backend->notifyUserActivity();
        const uint64_t nowUs = steadyNowUs();
        // The first input can race an already scheduled repaint. Flush
        // completed event batches before that work runs. Do not dispatch
        // clients recursively or flush every pointer sample.
        static const bool earlyFlush = MOJITO_HWC_INTERACTIVE
            || qEnvironmentVariableIntValue("MOJITO_HWC_PROBE_INPUT_FLUSH") == 1;
        if (earlyFlush && nowUs >= m_lastInputBoostPingUs + 300'000ULL) {
            if (auto *server = KWin::waylandServer(); server && server->display()) {
                server->display()->flush();
            }
        }
        if (nowUs >= m_lastInputBoostPingUs + 16'000ULL) {
            m_lastInputBoostPingUs = nowUs;
            m_backend->pingWakeSocket('I');
        }
    }

    if (closed) {
        disconnectInputMux();
        m_reconnectTimer.start();
    }
}

QPointF MojitoHwcInputBackend::normToOutputGlobal(KWin::Output *output, float xNorm, float yNorm) const
{
    KWin::Output *effectiveOutput = output ? output : m_backend->primaryOutput();
    const QRectF geo = effectiveOutput ? effectiveOutput->geometryF() : QRectF(0.0, 0.0, 1524.0, 1016.0);
    const qreal nx = std::clamp(static_cast<qreal>(xNorm), 0.0, 1.0);
    const qreal ny = std::clamp(static_cast<qreal>(yNorm), 0.0, 1.0);
    const qreal maxX = std::max(geo.left(), geo.right() - 0.5);
    const qreal maxY = std::max(geo.top(), geo.bottom() - 0.5);
    return QPointF(std::clamp(geo.left() + nx * geo.width(), geo.left(), maxX),
                   std::clamp(geo.top() + ny * geo.height(), geo.top(), maxY));
}

void MojitoHwcInputBackend::setTouchCursorHidden(bool hidden)
{
    if (m_cursorHiddenByTouch == hidden) {
        return;
    }
    KWin::Cursors *cursors = KWin::Cursors::self();
    if (!cursors) {
        return;
    }
    if (hidden) {
        cursors->hideCursor();
        m_cursorHiddenByTouch = true;
    } else {
        m_cursorHiddenByTouch = false;
        cursors->showCursor();
    }
}

std::chrono::microseconds MojitoHwcInputBackend::resolveTimeUs(uint64_t timeUsec) const
{
    const uint64_t nowUs = steadyNowUs();
    uint64_t us = nowUs;
    if (timeUsec > 0) {
        const uint64_t diff = (timeUsec > nowUs) ? (timeUsec - nowUs) : (nowUs - timeUsec);
        if (diff <= 1'000'000ULL) {
            us = timeUsec;
        }
    }
    if (us < m_lastInputTimeUs) {
        us = m_lastInputTimeUs;
    } else {
        m_lastInputTimeUs = us;
    }
    return std::chrono::microseconds(static_cast<int64_t>(us));
}

bool MojitoHwcInputBackend::isModifierKeyCode(quint32 code)
{
    switch (code) {
    case KEY_LEFTCTRL:
    case KEY_RIGHTCTRL:
    case KEY_LEFTALT:
    case KEY_RIGHTALT:
    case KEY_LEFTMETA:
    case KEY_RIGHTMETA:
    case KEY_LEFTSHIFT:
    case KEY_RIGHTSHIFT:
        return true;
    default:
        return false;
    }
}

bool MojitoHwcInputBackend::isKeyDownUnified(quint32 code) const
{
    return m_muxKeysDown.count(code) > 0 || m_unlockedKeysDown.count(code) > 0;
}

bool MojitoHwcInputBackend::isButtonDownUnified(quint32 btn) const
{
    return m_muxButtonsDown.count(btn) > 0 || m_unlockedButtonsDown.count(btn) > 0;
}

void MojitoHwcInputBackend::resyncClearedXkbModifiersIfIdle()
{
    if (!m_muxKeysDown.empty() || !m_unlockedKeysDown.empty()) {
        return;
    }
    if (!KWin::input() || !KWin::input()->keyboard() || !KWin::input()->keyboard()->xkb()) {
        return;
    }
    KWin::Xkb *xkb = KWin::input()->keyboard()->xkb();
    if (xkb->depressedModifiers() != KWin::Xkb::NoModifier ||
        xkb->latchedModifiers() != KWin::Xkb::NoModifier) {
        xkb->updateModifiers(0, 0, xkb->modifierState().locked, xkb->currentLayout());
    }
}

void MojitoHwcInputBackend::handleKeyEventFromSource(std::set<quint32> &sourceSet,
                                                    std::set<quint32> &otherSet,
                                                    quint32 code,
                                                    int32_t value,
                                                    std::chrono::microseconds ts)
{
    if (code == 0 || !m_keyboard) {
        return;
    }
    if (value == 1) {
        const bool wasDown = isKeyDownUnified(code);
        sourceSet.insert(code);
        if (!wasDown) {
            Q_EMIT m_keyboard->keyChanged(code, KWin::KeyboardKeyState::Pressed, ts, m_keyboard.get());
        }
    } else if (value == 0) {
        bool erased = (sourceSet.erase(code) > 0);
        if (!erased) {
            // Cross-path release recovery: if a key/modifier was pressed on path A and released
            // on path B across a grab/focus transition, still release it so XKB never sticks.
            erased = (otherSet.erase(code) > 0);
        }
        if (erased && !isKeyDownUnified(code)) {
            Q_EMIT m_keyboard->keyChanged(code, KWin::KeyboardKeyState::Released, ts, m_keyboard.get());
            resyncClearedXkbModifiersIfIdle();
        }
    } else if (value == 2) {
        if (isKeyDownUnified(code)) {
            Q_EMIT m_keyboard->keyChanged(code, KWin::KeyboardKeyState::Repeated, ts, m_keyboard.get());
        }
    }
}

void MojitoHwcInputBackend::handleButtonEventFromSource(std::set<quint32> &sourceSet,
                                                       std::set<quint32> &otherSet,
                                                       quint32 btn,
                                                       bool pressed,
                                                       std::chrono::microseconds ts,
                                                       ShengInputDevice *pointerDev)
{
    ShengInputDevice *dev = pointerDev ? pointerDev : m_pointer.get();
    if (btn == 0 || !dev) {
        return;
    }
    const bool isMuxSource = (&sourceSet == &m_muxButtonsDown);
    if (pressed) {
        const bool wasDown = isButtonDownUnified(btn);
        sourceSet.insert(btn);
        if (isMuxSource) {
            m_muxButtonDevs[btn] = dev;
        }
        if (!wasDown) {
            Q_EMIT dev->pointerButtonChanged(btn, KWin::PointerButtonState::Pressed, ts, dev);
            Q_EMIT dev->pointerFrame(dev);
        }
    } else {
        bool erased = (sourceSet.erase(btn) > 0);
        bool erasedFromMux = isMuxSource && erased;
        if (!erased) {
            erased = (otherSet.erase(btn) > 0);
            erasedFromMux = (!isMuxSource) && erased;
        }
        ShengInputDevice *releaseDev = dev;
        if (erasedFromMux) {
            auto it = m_muxButtonDevs.find(btn);
            if (it != m_muxButtonDevs.end()) {
                if (it->second) {
                    releaseDev = it->second;
                }
                m_muxButtonDevs.erase(it);
            }
        }
        if (erased && !isButtonDownUnified(btn)) {
            Q_EMIT releaseDev->pointerButtonChanged(btn, KWin::PointerButtonState::Released, ts, releaseDev);
            Q_EMIT releaseDev->pointerFrame(releaseDev);
        }
    }
}

void MojitoHwcInputBackend::releaseKeySetOrdered(std::set<quint32> &sourceSet,
                                                const std::set<quint32> &otherSet,
                                                std::chrono::microseconds ts)
{
    if (sourceSet.empty() || !m_keyboard) {
        return;
    }
    const auto keys = sourceSet;
    sourceSet.clear();
    // Pass 1: release non-modifier keys first so modifiers stay intact during chord teardown.
    for (quint32 code : keys) {
        if (!isModifierKeyCode(code) && otherSet.count(code) == 0) {
            Q_EMIT m_keyboard->keyChanged(code, KWin::KeyboardKeyState::Released, ts, m_keyboard.get());
        }
    }
    // Pass 2: release modifier keys last.
    for (quint32 code : keys) {
        if (isModifierKeyCode(code) && otherSet.count(code) == 0) {
            Q_EMIT m_keyboard->keyChanged(code, KWin::KeyboardKeyState::Released, ts, m_keyboard.get());
        }
    }
    resyncClearedXkbModifiersIfIdle();
}

void MojitoHwcInputBackend::releaseAllMuxInputs()
{
    const auto ts = resolveTimeUs(0);
    releaseKeySetOrdered(m_muxKeysDown, m_unlockedKeysDown, ts);

    if (!m_muxButtonsDown.empty()) {
        const auto buttons = m_muxButtonsDown;
        const auto buttonDevs = m_muxButtonDevs;
        m_muxButtonsDown.clear();
        m_muxButtonDevs.clear();
        std::set<ShengInputDevice *> dirtyDevs;
        for (quint32 btn : buttons) {
            if (m_unlockedButtonsDown.count(btn) == 0) {
                auto it = buttonDevs.find(btn);
                ShengInputDevice *dev = (it != buttonDevs.end() && it->second) ? it->second : m_pointer.get();
                if (dev) {
                    Q_EMIT dev->pointerButtonChanged(btn, KWin::PointerButtonState::Released, ts, dev);
                    dirtyDevs.insert(dev);
                }
            }
        }
        for (ShengInputDevice *dev : dirtyDevs) {
            Q_EMIT dev->pointerFrame(dev);
        }
    } else {
        m_muxButtonDevs.clear();
    }

    releaseTablet(ts);
}

void MojitoHwcInputBackend::releaseTablet(std::chrono::microseconds ts)
{
    if (m_tablet && m_tabletTool &&
        (m_tabletBtn1 || m_tabletBtn2 || m_tabletTipDown || m_tabletInProximity)) {
        // An interrupted stroke has no new position or tilt. End it in the
        // coordinates last sent to the client, even during a display rotation.
        const auto pos = m_lastTabletPosition;
        const auto tilt = m_lastTabletTilt;
        if (m_tabletBtn1) {
            Q_EMIT m_tablet->tabletToolButtonEvent(BTN_STYLUS, false, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletBtn1 = false;
        }
        if (m_tabletBtn2) {
            Q_EMIT m_tablet->tabletToolButtonEvent(BTN_STYLUS2, false, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletBtn2 = false;
        }
        if (m_tabletTipDown) {
            Q_EMIT m_tablet->tabletToolTipEvent(pos, 0.0, tilt.x(), tilt.y(), 0.0, 0.0,
                                                 false, m_tabletInProximity, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletTipDown = false;
        }
        if (m_tabletInProximity) {
            Q_EMIT m_tablet->tabletToolProximityEvent(pos, 0.0, tilt.x(), tilt.y(), 0.0, 0.0,
                                                       false, false, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletInProximity = false;
        }
    }
}

void MojitoHwcInputBackend::dispatchInputPacket(const ShwcInputPacket &pkt,
                                                bool deferPointerFrame,
                                                ShengInputDevice **dirtyPointerFrameDev)
{
    const auto ts = resolveTimeUs(pkt.time_usec);
    KWin::Output *output = m_backend->primaryOutput();
    ShengInputDevice *pointerDev = ((pkt.flags & kInputFlagTouchpad) != 0 && m_touchpad)
        ? m_touchpad.get()
        : m_pointer.get();

    auto flushPendingPointerFrame = [&]() {
        if (deferPointerFrame && dirtyPointerFrameDev && *dirtyPointerFrameDev) {
            Q_EMIT (*dirtyPointerFrameDev)->pointerFrame(*dirtyPointerFrameDev);
            *dirtyPointerFrameDev = nullptr;
        }
    };
    auto markPointerFrame = [&](ShengInputDevice *dev) {
        if (!dev) {
            return;
        }
        if (deferPointerFrame && dirtyPointerFrameDev) {
            if (*dirtyPointerFrameDev && *dirtyPointerFrameDev != dev) {
                Q_EMIT (*dirtyPointerFrameDev)->pointerFrame(*dirtyPointerFrameDev);
            }
            *dirtyPointerFrameDev = dev;
        } else {
            Q_EMIT dev->pointerFrame(dev);
        }
    };

    switch (pkt.type) {
    case SHWC_INPUT_KEY: {
        flushPendingPointerFrame();
        if (pkt.flags & kInputFlagPogoAction) {
            if (pkt.value == 1) {
                handlePogoAction(pkt.code);
            }
            break;
        }
        handleKeyEventFromSource(m_muxKeysDown, m_unlockedKeysDown, pkt.code, pkt.value, ts);
        break;
    }
    case SHWC_INPUT_REL_MOTION: {
        setTouchCursorHidden(false);
        if (pointerDev) {
            const QPointF delta = relativeDelta(pkt, m_backend->primaryOutput());
            Q_EMIT pointerDev->pointerMotion(delta, delta, ts, pointerDev);
            markPointerFrame(pointerDev);
        }
        break;
    }
    case SHWC_INPUT_POINTER_BTN: {
        flushPendingPointerFrame();
        setTouchCursorHidden(false);
        handleButtonEventFromSource(m_muxButtonsDown, m_unlockedButtonsDown, pkt.code, pkt.value != 0, ts, pointerDev);
        break;
    }
    case SHWC_INPUT_SCROLL: {
        setTouchCursorHidden(false);
        if (pointerDev) {
            const auto axis = (pkt.code == 1) ? KWin::PointerAxis::Horizontal : KWin::PointerAxis::Vertical;
            const qreal delta = (axis == KWin::PointerAxis::Horizontal) ? static_cast<qreal>(pkt.x) : static_cast<qreal>(pkt.y);
            const auto source = ((pkt.flags & 0x0Fu) == 1u) ? KWin::PointerAxisSource::Finger : KWin::PointerAxisSource::Wheel;
            const bool inverted = (pkt.flags & kInputFlagScrollInverted) != 0;
            Q_EMIT pointerDev->pointerAxisChanged(axis, delta, pkt.value, source, inverted, ts, pointerDev);
            markPointerFrame(pointerDev);
        }
        break;
    }
    case SHWC_INPUT_ABS_MOTION: {
        setTouchCursorHidden(false);
        if (pointerDev) {
            const QPointF pos = normToOutputGlobal(output, pkt.x, pkt.y);
            Q_EMIT pointerDev->pointerMotionAbsolute(pos, ts, pointerDev);
            markPointerFrame(pointerDev);
        }
        break;
    }
    case SHWC_INPUT_TABLET_TOOL: {
        const auto *hwcOut = qobject_cast<const MojitoHwcOutput *>(output ? output : m_backend->primaryOutput());
        if (hwcOut && !hwcOut->isInternalDisplay()) {
            releaseTablet(ts);
            break;
        }
        if (!(pkt.flags & SHWC_TABLET_IN_PROXIMITY)) {
            releaseTablet(ts);
            break;
        }
        const QPointF pos = normToOutputGlobal(output, pkt.x, pkt.y);
        const qreal pressure = std::clamp(static_cast<qreal>(pkt.pressure), 0.0, 1.0);
        const qreal tiltX = static_cast<qreal>(pkt.tilt_x);
        const qreal tiltY = static_cast<qreal>(pkt.tilt_y);
        m_lastTabletPosition = pos;
        m_lastTabletTilt = QPointF(tiltX, tiltY);
        const bool tipDown = (pkt.flags & SHWC_TABLET_TIP_DOWN) != 0;
        const bool btn1 = (pkt.flags & SHWC_TABLET_BTN1) != 0;
        const bool btn2 = (pkt.flags & SHWC_TABLET_BTN2) != 0;

        if (!m_tabletInProximity) {
            Q_EMIT m_tablet->tabletToolProximityEvent(pos, pressure, tiltX, tiltY, 0.0, 0.0, tipDown, true, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletInProximity = true;
        }
        if (tipDown != m_tabletTipDown) {
            Q_EMIT m_tablet->tabletToolTipEvent(pos, pressure, tiltX, tiltY, 0.0, 0.0, tipDown, true, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletTipDown = tipDown;
        }
        Q_EMIT m_tablet->tabletToolAxisEvent(pos, pressure, tiltX, tiltY, 0.0, 0.0, tipDown, true, m_tabletTool.get(), ts, m_tablet.get());
        if (btn1 != m_tabletBtn1) {
            Q_EMIT m_tablet->tabletToolButtonEvent(BTN_STYLUS, btn1, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletBtn1 = btn1;
        }
        if (btn2 != m_tabletBtn2) {
            Q_EMIT m_tablet->tabletToolButtonEvent(BTN_STYLUS2, btn2, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletBtn2 = btn2;
        }
        break;
    }
    default:
        qWarning("MojitoHwcInputBackend: unknown input packet type %u", pkt.type);
        break;
    }
}

void MojitoHwcInputBackend::handleTouchEvent(const ShwcTouchEvent &ev, KWin::Output *output)
{
    if (!m_touch || !m_touch->isEnabled()) {
        if (!m_activeTouchIds.empty() && m_touch) {
            m_activeTouchIds.clear();
            Q_EMIT m_touch->touchCanceled(m_touch.get());
            Q_EMIT m_touch->touchFrame(m_touch.get());
        }
        return;
    }
    if (m_backend) {
        m_backend->notifyUserActivity();
    }
    const auto ts = resolveTimeUs(ev.time_ns / 1000ULL);
    switch (ev.action) {
    case SHWC_TOUCH_DOWN:
        setTouchCursorHidden(true);
        m_activeTouchIds.insert(ev.pointer_id);
        Q_EMIT m_touch->touchDown(ev.pointer_id, normToOutputGlobal(output, ev.x_norm, ev.y_norm), ts, m_touch.get());
        break;
    case SHWC_TOUCH_MOVE:
        Q_EMIT m_touch->touchMotion(ev.pointer_id, normToOutputGlobal(output, ev.x_norm, ev.y_norm), ts, m_touch.get());
        break;
    case SHWC_TOUCH_UP:
        m_activeTouchIds.erase(ev.pointer_id);
        Q_EMIT m_touch->touchUp(ev.pointer_id, ts, m_touch.get());
        break;
    case SHWC_TOUCH_CANCEL:
        m_activeTouchIds.clear();
        Q_EMIT m_touch->touchCanceled(m_touch.get());
        break;
    case SHWC_TOUCH_FRAME:
        Q_EMIT m_touch->touchFrame(m_touch.get());
        break;
    default:
        break;
    }
}

void MojitoHwcInputBackend::releaseAllUnlockedInputs()
{
    const auto ts = resolveTimeUs(0);
    releaseKeySetOrdered(m_unlockedKeysDown, m_muxKeysDown, ts);

    if (!m_unlockedButtonsDown.empty() && m_pointer) {
        const auto buttons = m_unlockedButtonsDown;
        m_unlockedButtonsDown.clear();
        bool emitted = false;
        for (quint32 btn : buttons) {
            if (m_muxButtonsDown.count(btn) == 0) {
                Q_EMIT m_pointer->pointerButtonChanged(btn, KWin::PointerButtonState::Released, ts, m_pointer.get());
                emitted = true;
            }
        }
        if (emitted) {
            Q_EMIT m_pointer->pointerFrame(m_pointer.get());
        }
    }
    if (!m_activeTouchIds.empty() && m_touch) {
        m_activeTouchIds.clear();
        Q_EMIT m_touch->touchCanceled(m_touch.get());
        Q_EMIT m_touch->touchFrame(m_touch.get());
    }
}

void MojitoHwcInputBackend::handleUnlockedKeyMouse(const ShwcUnlockedKeyMouse &ev, KWin::Output *output)
{
    if (m_backend) {
        m_backend->notifyUserActivity();
    }
    const auto ts = resolveTimeUs(0);
    switch (ev.kind) {
    case SHWC_UNLOCKED_KEY: {
        if (ev.code_or_btn <= 0) {
            break;
        }
        const quint32 code = static_cast<quint32>(ev.code_or_btn);
        if (ev.state == 1 || ev.state == 0) {
            handleKeyEventFromSource(m_unlockedKeysDown, m_muxKeysDown, code, ev.state, ts);
        }
        break;
    }
    case SHWC_UNLOCKED_ABS_MOTION: {
        setTouchCursorHidden(false);
        const QPointF pos = normToOutputGlobal(output, ev.x_norm, ev.y_norm);
        Q_EMIT m_pointer->pointerMotionAbsolute(pos, ts, m_pointer.get());
        Q_EMIT m_pointer->pointerFrame(m_pointer.get());
        break;
    }
    case SHWC_UNLOCKED_BTN: {
        if (ev.code_or_btn <= 0) {
            break;
        }
        setTouchCursorHidden(false);
        const quint32 btn = static_cast<quint32>(ev.code_or_btn);
        handleButtonEventFromSource(m_unlockedButtonsDown, m_muxButtonsDown, btn, ev.state != 0, ts);
        break;
    }
    case SHWC_UNLOCKED_SCROLL: {
        if (ev.axis_v != 0.0f || ev.axis_h != 0.0f) {
            setTouchCursorHidden(false);
        }
        if (ev.axis_v != 0.0f) {
            const qint32 v120 = static_cast<qint32>(std::lround((static_cast<double>(ev.axis_v) / 15.0) * 120.0));
            Q_EMIT m_pointer->pointerAxisChanged(KWin::PointerAxis::Vertical, static_cast<qreal>(ev.axis_v), v120, KWin::PointerAxisSource::Wheel, false, ts, m_pointer.get());
        }
        if (ev.axis_h != 0.0f) {
            const qint32 h120 = static_cast<qint32>(std::lround((static_cast<double>(ev.axis_h) / 15.0) * 120.0));
            Q_EMIT m_pointer->pointerAxisChanged(KWin::PointerAxis::Horizontal, static_cast<qreal>(ev.axis_h), h120, KWin::PointerAxisSource::Wheel, false, ts, m_pointer.get());
        }
        if (ev.axis_v != 0.0f || ev.axis_h != 0.0f) {
            Q_EMIT m_pointer->pointerFrame(m_pointer.get());
        }
        break;
    }
    case SHWC_UNLOCKED_REL_MOTION: {
        setTouchCursorHidden(false);
        const QPointF delta(static_cast<qreal>(ev.x_norm), static_cast<qreal>(ev.y_norm));
        Q_EMIT m_pointer->pointerMotion(delta, delta, ts, m_pointer.get());
        Q_EMIT m_pointer->pointerFrame(m_pointer.get());
        break;
    }
    default:
        break;
    }
}

void MojitoHwcInputBackend::emitSyntheticKeyCombo(quint32 evdevCode, bool wantShift, std::chrono::microseconds ts)
{
    if (evdevCode == 0 || !m_keyboard) {
        return;
    }
    const bool leftShiftDown = isKeyDownUnified(KEY_LEFTSHIFT);
    const bool rightShiftDown = isKeyDownUnified(KEY_RIGHTSHIFT);
    const bool anyShiftDown = leftShiftDown || rightShiftDown;
    const bool codeAlreadyDown = isKeyDownUnified(evdevCode);

    bool pressedTempShift = false;
    bool releasedLeftShift = false;
    bool releasedRightShift = false;

    if (wantShift && !anyShiftDown) {
        Q_EMIT m_keyboard->keyChanged(KEY_LEFTSHIFT, KWin::KeyboardKeyState::Pressed, ts, m_keyboard.get());
        pressedTempShift = true;
    } else if (!wantShift && anyShiftDown) {
        // Temporarily unshift held Shift keys so level-0 characters are not mis-mapped to level-1.
        if (leftShiftDown) {
            Q_EMIT m_keyboard->keyChanged(KEY_LEFTSHIFT, KWin::KeyboardKeyState::Released, ts, m_keyboard.get());
            releasedLeftShift = true;
        }
        if (rightShiftDown) {
            Q_EMIT m_keyboard->keyChanged(KEY_RIGHTSHIFT, KWin::KeyboardKeyState::Released, ts, m_keyboard.get());
            releasedRightShift = true;
        }
    }

    if (codeAlreadyDown) {
        Q_EMIT m_keyboard->keyChanged(evdevCode, KWin::KeyboardKeyState::Released, ts, m_keyboard.get());
    }
    Q_EMIT m_keyboard->keyChanged(evdevCode, KWin::KeyboardKeyState::Pressed, ts, m_keyboard.get());
    Q_EMIT m_keyboard->keyChanged(evdevCode, KWin::KeyboardKeyState::Released, ts, m_keyboard.get());
    if (codeAlreadyDown) {
        Q_EMIT m_keyboard->keyChanged(evdevCode, KWin::KeyboardKeyState::Pressed, ts, m_keyboard.get());
    }

    if (pressedTempShift) {
        Q_EMIT m_keyboard->keyChanged(KEY_LEFTSHIFT, KWin::KeyboardKeyState::Released, ts, m_keyboard.get());
    }
    if (releasedLeftShift) {
        Q_EMIT m_keyboard->keyChanged(KEY_LEFTSHIFT, KWin::KeyboardKeyState::Pressed, ts, m_keyboard.get());
    }
    if (releasedRightShift) {
        Q_EMIT m_keyboard->keyChanged(KEY_RIGHTSHIFT, KWin::KeyboardKeyState::Pressed, ts, m_keyboard.get());
    }
}

void MojitoHwcInputBackend::commitText(const QString &text)
{
    if (text.isEmpty()) {
        return;
    }
    if (m_backend) {
        m_backend->notifyUserActivity();
    }

    if (KWin::waylandServer() && KWin::waylandServer()->seat()) {
        KWin::SeatInterface *seat = KWin::waylandServer()->seat();
        KWin::SurfaceInterface *focused = seat->focusedTextInputSurface();
        if (KWin::ClientConnection *client = focused ? focused->client() : nullptr) {
            auto *t3 = seat->textInputV3();
            if (t3 && t3->isEnabled() && t3->clientSupportsTextInput(client)) {
                t3->sendPreEditString(QString(), 0, 0);
                t3->commitString(text);
                t3->done();
                return;
            }
            auto *t2 = seat->textInputV2();
            if (t2 && t2->isEnabled() && t2->clientSupportsTextInput(client)) {
                t2->commitString(text);
                return;
            }
            auto *t1 = seat->textInputV1();
            if (t1 && t1->isEnabled() && t1->clientSupportsTextInput(client)) {
                t1->commitString(text);
                return;
            }
        }
    }

    if (!KWin::input() || !KWin::input()->keyboard() || !KWin::input()->keyboard()->xkb()) {
        qWarning("MojitoHwcInputBackend: commitText fallback dropped (%d chars), no xkb", static_cast<int>(text.size()));
        return;
    }

    KWin::Xkb *xkb = KWin::input()->keyboard()->xkb();
    const bool capsLocked = (xkb->lockedModifiers() & KWin::Xkb::Lock) != KWin::Xkb::NoModifier;
    const auto ts = resolveTimeUs(0);

    const QList<uint> ucs4 = text.toUcs4();
    for (uint cp : ucs4) {
        xkb_keysym_t sym = XKB_KEY_NoSymbol;
        if (cp == '\n' || cp == '\r') {
            sym = XKB_KEY_Return;
        } else if (cp == '\t') {
            sym = XKB_KEY_Tab;
        } else if (cp == '\b') {
            sym = XKB_KEY_BackSpace;
        } else if (cp >= 0x20u && cp <= 0x7Eu) {
            sym = static_cast<xkb_keysym_t>(cp);
        } else {
            sym = static_cast<xkb_keysym_t>(0x01000000u | cp);
        }

        if (const auto kc = xkb->keycodeFromKeysym(sym)) {
            const bool isAsciiLetter = (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z');
            const bool wantShift = isAsciiLetter ? ((kc->second == 1) != capsLocked) : (kc->second == 1);
            emitSyntheticKeyCombo(static_cast<quint32>(kc->first), wantShift, ts);
        } else {
            qWarning("MojitoHwcInputBackend: unmapped UCS-4 codepoint U+%04X for XKB key fallback", cp);
        }
    }
}

} // namespace mojito_hwc
