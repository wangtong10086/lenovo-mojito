#include "mojito_input_dbus.h"

#include <KConfigGroup>
#include <KSharedConfig>

#include <QDBusConnection>
#include <QDBusMessage>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mojito_hwc
{

MojitoInputDeviceDbus::MojitoInputDeviceDbus(Kind kind, QString sysName, QString name,
                                             quint32 vendor, quint32 product, QSizeF sizeMm,
                                             QString outputName,
                                             std::function<void()> onConfigChanged,
                                             QObject *parent)
    : QObject(parent)
    , m_kind(kind)
    , m_sysName(std::move(sysName))
    , m_name(std::move(name))
    , m_vendor(vendor)
    , m_product(product)
    , m_size(sizeMm)
    , m_outputName(std::move(outputName))
    , m_groupId(QStringLiteral("mojito_group_") + m_sysName)
    , m_onConfigChanged(std::move(onConfigChanged))
{
    m_naturalScroll = (m_kind == Kind::Touchpad);
    m_scrollTwoFinger = (m_kind == Kind::Touchpad);
    m_clickMethodAreas = (m_kind == Kind::Touchpad);
    m_clickMethodClickfinger = false;
    loadConfig();

    const bool ok = QDBusConnection::sessionBus().registerObject(
        dbusObjectPath(),
        QStringLiteral("org.kde.KWin.InputDevice"),
        this,
        QDBusConnection::ExportAllProperties);
    if (!ok) {
        qWarning("MojitoInputDeviceDbus: failed to register D-Bus object at %s",
                 qPrintable(dbusObjectPath()));
    }
}

MojitoInputDeviceDbus::~MojitoInputDeviceDbus()
{
    QDBusConnection::sessionBus().unregisterObject(dbusObjectPath());
}

QString MojitoInputDeviceDbus::dbusObjectPath() const
{
    return QStringLiteral("/org/kde/KWin/InputDevice/") + m_sysName;
}

void MojitoInputDeviceDbus::emitDbusPropertiesChanged(const QVariantMap &changed)
{
    if (changed.isEmpty()) {
        return;
    }
    QDBusMessage sig = QDBusMessage::createSignal(
        dbusObjectPath(),
        QStringLiteral("org.freedesktop.DBus.Properties"),
        QStringLiteral("PropertiesChanged"));
    sig << QStringLiteral("org.kde.KWin.InputDevice") << changed << QStringList{};
    QDBusConnection::sessionBus().send(sig);
}

void MojitoInputDeviceDbus::loadConfig()
{
    KSharedConfig::Ptr cfg = KSharedConfig::openConfig(QStringLiteral("kcminputrc"));
    KConfigGroup grp = cfg->group(QStringLiteral("Libinput"))
                           .group(QString::number(m_vendor))
                           .group(QString::number(m_product))
                           .group(m_name);
    if (!grp.exists()) {
        return;
    }
    m_enabled = grp.readEntry(QStringLiteral("Enabled"), m_enabled);
    m_leftHanded = grp.readEntry(QStringLiteral("LeftHanded"), m_leftHanded);
    m_disableWhileTyping = grp.readEntry(QStringLiteral("DisableWhileTyping"), m_disableWhileTyping);
    const qreal accel = grp.readEntry(QStringLiteral("PointerAcceleration"), m_pointerAcceleration);
    if (std::isfinite(accel)) {
        m_pointerAcceleration = std::clamp<qreal>(accel, -1.0, 1.0);
    }
    const int profile = grp.readEntry(QStringLiteral("PointerAccelerationProfile"), 2);
    m_accelFlat = (profile == 1);
    m_accelAdaptive = !m_accelFlat;
    m_tapToClick = grp.readEntry(QStringLiteral("TapToClick"), m_tapToClick);
    m_lmrTapButtonMap = grp.readEntry(QStringLiteral("LmrTapButtonMap"), m_lmrTapButtonMap);
    m_tapAndDrag = grp.readEntry(QStringLiteral("TapAndDrag"), m_tapAndDrag);
    m_tapDragLock = grp.readEntry(QStringLiteral("TapDragLock"), m_tapDragLock);
    m_naturalScroll = grp.readEntry(QStringLiteral("NaturalScroll"), m_naturalScroll);
    m_scrollTwoFinger = grp.readEntry(QStringLiteral("ScrollTwoFinger"), m_scrollTwoFinger);
    const qreal sf = grp.readEntry(QStringLiteral("ScrollFactor"), m_scrollFactor);
    if (std::isfinite(sf) && sf > 0.05) {
        m_scrollFactor = std::clamp<qreal>(sf, 0.1, 10.0);
    }
    if (m_kind == Kind::Touchpad) {
        m_clickMethodAreas = grp.readEntry(QStringLiteral("ClickMethodAreas"), m_clickMethodAreas);
        m_clickMethodClickfinger = grp.readEntry(QStringLiteral("ClickMethodClickfinger"), !m_clickMethodAreas);
        if (m_clickMethodAreas == m_clickMethodClickfinger) {
            m_clickMethodClickfinger = !m_clickMethodAreas;
        }
    }
    if (m_kind == Kind::Touchscreen) {
        const QString savedOut = grp.readEntry(QStringLiteral("OutputName"), m_outputName);
        if (!savedOut.isEmpty()) {
            m_outputName = savedOut;
        }
    }
}

void MojitoInputDeviceDbus::saveConfig() const
{
    KSharedConfig::Ptr cfg = KSharedConfig::openConfig(QStringLiteral("kcminputrc"));
    KConfigGroup grp = cfg->group(QStringLiteral("Libinput"))
                           .group(QString::number(m_vendor))
                           .group(QString::number(m_product))
                           .group(m_name);
    grp.writeEntry(QStringLiteral("Enabled"), m_enabled);
    if (isPointer()) {
        grp.writeEntry(QStringLiteral("LeftHanded"), m_leftHanded);
        grp.writeEntry(QStringLiteral("PointerAcceleration"), m_pointerAcceleration);
        grp.writeEntry(QStringLiteral("PointerAccelerationProfile"), m_accelFlat ? 1 : 2);
        grp.writeEntry(QStringLiteral("NaturalScroll"), m_naturalScroll);
        grp.writeEntry(QStringLiteral("ScrollFactor"), m_scrollFactor);
    }
    if (m_kind == Kind::Touchpad) {
        grp.writeEntry(QStringLiteral("DisableWhileTyping"), m_disableWhileTyping);
        grp.writeEntry(QStringLiteral("TapToClick"), m_tapToClick);
        grp.writeEntry(QStringLiteral("LmrTapButtonMap"), m_lmrTapButtonMap);
        grp.writeEntry(QStringLiteral("TapAndDrag"), m_tapAndDrag);
        grp.writeEntry(QStringLiteral("TapDragLock"), m_tapDragLock);
        grp.writeEntry(QStringLiteral("ScrollTwoFinger"), m_scrollTwoFinger);
        grp.writeEntry(QStringLiteral("ClickMethodAreas"), m_clickMethodAreas);
        grp.writeEntry(QStringLiteral("ClickMethodClickfinger"), m_clickMethodClickfinger);
    }
    if (m_kind == Kind::Touchscreen && !m_outputName.isEmpty()) {
        grp.writeEntry(QStringLiteral("OutputName"), m_outputName);
    }
    cfg->sync();
}

void MojitoInputDeviceDbus::setOutputName(const QString &name)
{
    if (m_outputName == name) {
        return;
    }
    m_outputName = name;
    saveConfig();
    Q_EMIT outputNameChanged();
    emitDbusPropertiesChanged({{QStringLiteral("outputName"), m_outputName}});
}

void MojitoInputDeviceDbus::setEnabled(bool enabled)
{
    if (!supportsDisableEvents() || m_enabled == enabled) {
        return;
    }
    m_enabled = enabled;
    saveConfig();
    Q_EMIT enabledChanged();
    emitDbusPropertiesChanged({{QStringLiteral("enabled"), m_enabled}});
    if (m_onConfigChanged) {
        m_onConfigChanged();
    }
}

void MojitoInputDeviceDbus::setLeftHanded(bool leftHanded)
{
    if (!supportsLeftHanded() || m_leftHanded == leftHanded) {
        return;
    }
    m_leftHanded = leftHanded;
    saveConfig();
    Q_EMIT leftHandedChanged();
    emitDbusPropertiesChanged({{QStringLiteral("leftHanded"), m_leftHanded}});
    if (m_onConfigChanged) {
        m_onConfigChanged();
    }
}

void MojitoInputDeviceDbus::setDisableWhileTyping(bool set)
{
    if (!supportsDisableWhileTyping() || m_disableWhileTyping == set) {
        return;
    }
    m_disableWhileTyping = set;
    saveConfig();
    Q_EMIT disableWhileTypingChanged();
    emitDbusPropertiesChanged({{QStringLiteral("disableWhileTyping"), m_disableWhileTyping}});
}

void MojitoInputDeviceDbus::setPointerAcceleration(qreal accel)
{
    if (!supportsPointerAcceleration() || !std::isfinite(accel)) {
        return;
    }
    const qreal clamped = std::clamp<qreal>(accel, -1.0, 1.0);
    if (std::abs(m_pointerAcceleration - clamped) < 1e-4) {
        return;
    }
    m_pointerAcceleration = clamped;
    saveConfig();
    Q_EMIT pointerAccelerationChanged();
    emitDbusPropertiesChanged({{QStringLiteral("pointerAcceleration"), m_pointerAcceleration}});
    if (m_onConfigChanged) {
        m_onConfigChanged();
    }
}

void MojitoInputDeviceDbus::setPointerAccelerationProfileFlat(bool set)
{
    if (!isPointer()) {
        return;
    }
    const bool newFlat = set;
    const bool newAdaptive = !set;
    if (m_accelFlat == newFlat && m_accelAdaptive == newAdaptive) {
        return;
    }
    m_accelFlat = newFlat;
    m_accelAdaptive = newAdaptive;
    saveConfig();
    Q_EMIT pointerAccelerationProfileChanged();
    emitDbusPropertiesChanged({
        {QStringLiteral("pointerAccelerationProfileFlat"), m_accelFlat},
        {QStringLiteral("pointerAccelerationProfileAdaptive"), m_accelAdaptive},
    });
    if (m_onConfigChanged) {
        m_onConfigChanged();
    }
}

void MojitoInputDeviceDbus::setPointerAccelerationProfileAdaptive(bool set)
{
    setPointerAccelerationProfileFlat(!set);
}

void MojitoInputDeviceDbus::setTapToClick(bool set)
{
    if (m_kind != Kind::Touchpad || m_tapToClick == set) {
        return;
    }
    m_tapToClick = set;
    saveConfig();
    Q_EMIT tapToClickChanged();
    emitDbusPropertiesChanged({{QStringLiteral("tapToClick"), m_tapToClick}});
    if (m_onConfigChanged) {
        m_onConfigChanged();
    }
}

void MojitoInputDeviceDbus::setLmrTapButtonMap(bool set)
{
    if (m_kind != Kind::Touchpad || m_lmrTapButtonMap == set) {
        return;
    }
    m_lmrTapButtonMap = set;
    saveConfig();
    Q_EMIT tapButtonMapChanged();
    emitDbusPropertiesChanged({{QStringLiteral("lmrTapButtonMap"), m_lmrTapButtonMap}});
}

void MojitoInputDeviceDbus::setTapAndDrag(bool set)
{
    if (m_kind != Kind::Touchpad || m_tapAndDrag == set) {
        return;
    }
    m_tapAndDrag = set;
    saveConfig();
    Q_EMIT tapAndDragChanged();
    emitDbusPropertiesChanged({{QStringLiteral("tapAndDrag"), m_tapAndDrag}});
    if (m_onConfigChanged) {
        m_onConfigChanged();
    }
}

void MojitoInputDeviceDbus::setTapDragLock(bool set)
{
    if (m_kind != Kind::Touchpad || m_tapDragLock == set) {
        return;
    }
    m_tapDragLock = set;
    saveConfig();
    Q_EMIT tapDragLockChanged();
    emitDbusPropertiesChanged({{QStringLiteral("tapDragLock"), m_tapDragLock}});
}

void MojitoInputDeviceDbus::setNaturalScroll(bool set)
{
    if (!supportsNaturalScroll() || m_naturalScroll == set) {
        return;
    }
    m_naturalScroll = set;
    saveConfig();
    Q_EMIT naturalScrollChanged();
    emitDbusPropertiesChanged({{QStringLiteral("naturalScroll"), m_naturalScroll}});
    if (m_onConfigChanged) {
        m_onConfigChanged();
    }
}

void MojitoInputDeviceDbus::setScrollTwoFinger(bool set)
{
    if (m_kind != Kind::Touchpad || m_scrollTwoFinger == set) {
        return;
    }
    m_scrollTwoFinger = set;
    saveConfig();
    Q_EMIT scrollMethodChanged();
    emitDbusPropertiesChanged({{QStringLiteral("scrollTwoFinger"), m_scrollTwoFinger}});
    if (m_onConfigChanged) {
        m_onConfigChanged();
    }
}

void MojitoInputDeviceDbus::setScrollFactor(qreal factor)
{
    if (!isPointer() || !std::isfinite(factor) || factor <= 0.05) {
        return;
    }
    const qreal clamped = std::clamp<qreal>(factor, 0.1, 10.0);
    if (std::abs(m_scrollFactor - clamped) < 1e-4) {
        return;
    }
    m_scrollFactor = clamped;
    saveConfig();
    Q_EMIT scrollFactorChanged();
    emitDbusPropertiesChanged({{QStringLiteral("scrollFactor"), m_scrollFactor}});
    if (m_onConfigChanged) {
        m_onConfigChanged();
    }
}

void MojitoInputDeviceDbus::setClickMethodAreas(bool set)
{
    if (m_kind != Kind::Touchpad) {
        return;
    }
    const bool newAreas = set;
    const bool newClickfinger = !set;
    if (m_clickMethodAreas == newAreas && m_clickMethodClickfinger == newClickfinger) {
        return;
    }
    m_clickMethodAreas = newAreas;
    m_clickMethodClickfinger = newClickfinger;
    saveConfig();
    Q_EMIT clickMethodChanged();
    emitDbusPropertiesChanged({
        {QStringLiteral("clickMethodAreas"), m_clickMethodAreas},
        {QStringLiteral("clickMethodClickfinger"), m_clickMethodClickfinger},
    });
    if (m_onConfigChanged) {
        m_onConfigChanged();
    }
}

void MojitoInputDeviceDbus::setClickMethodClickfinger(bool set)
{
    setClickMethodAreas(!set);
}

MojitoInputDeviceManagerDbus::MojitoInputDeviceManagerDbus(const QString &outputName,
                                                           std::function<void()> onConfigChanged,
                                                           QObject *parent)
    : QObject(parent)
{
    m_mouse = std::make_unique<MojitoInputDeviceDbus>(
        MojitoInputDeviceDbus::Kind::Mouse,
        QStringLiteral("mojito_mouse"),
        QStringLiteral("Mojito Virtual Mouse"),
        0x17ef, 0x62da, QSizeF(), QString(),
        onConfigChanged, this);
    m_touchpad = std::make_unique<MojitoInputDeviceDbus>(
        MojitoInputDeviceDbus::Kind::Touchpad,
        QStringLiteral("mojito_touchpad"),
        QStringLiteral("Lenovo Keyboard Pack For Yoga Tab Touchpad"),
        0x17ef, 0x62da, QSizeF(119.8, 70.1), QString(),
        onConfigChanged, this);
    m_touchscreen = std::make_unique<MojitoInputDeviceDbus>(
        MojitoInputDeviceDbus::Kind::Touchscreen,
        QStringLiteral("mojito_touchscreen"),
        QStringLiteral("Mojito Virtual Touchscreen"),
        0x17ef, 0x0001, QSizeF(276.0, 184.0),
        outputName.isEmpty() ? QStringLiteral("MOJITO-0") : outputName,
        onConfigChanged, this);
    m_keyboard = std::make_unique<MojitoInputDeviceDbus>(
        MojitoInputDeviceDbus::Kind::Keyboard,
        QStringLiteral("mojito_keyboard"),
        QStringLiteral("Lenovo Keyboard Pack For Yoga Tab Keyboard"),
        0x17ef, 0x62da, QSizeF(), QString(),
        nullptr, this);

    const bool ok = QDBusConnection::sessionBus().registerObject(
        QStringLiteral("/org/kde/KWin/InputDevice"),
        QStringLiteral("org.kde.KWin.InputDeviceManager"),
        this,
        QDBusConnection::ExportAllProperties | QDBusConnection::ExportAllSignals);
    if (!ok) {
        qWarning("MojitoInputDeviceManagerDbus: failed to register /org/kde/KWin/InputDevice");
    }
}

MojitoInputDeviceManagerDbus::~MojitoInputDeviceManagerDbus()
{
    QDBusConnection::sessionBus().unregisterObject(QStringLiteral("/org/kde/KWin/InputDevice"));
}

QStringList MojitoInputDeviceManagerDbus::devicesSysNames() const
{
    return {
        QStringLiteral("mojito_mouse"),
        QStringLiteral("mojito_touchpad"),
        QStringLiteral("mojito_touchscreen"),
        QStringLiteral("mojito_keyboard"),
    };
}

ShwcKmuxPacket MojitoInputDeviceManagerDbus::buildKmuxConfigPacket() const
{
    ShwcKmuxPacket pkt{};
    pkt.magic = kKmuxMagic;
    pkt.type = SHWC_KMUX_SET_INPUT_CONFIG;
    if (m_mouse) {
        pkt.mouse_speed = static_cast<float>(m_mouse->pointerAcceleration());
        pkt.mouse_scroll_factor = static_cast<float>(m_mouse->scrollFactor());
        pkt.mouse_accel_adaptive = m_mouse->pointerAccelerationProfileAdaptive() ? 1 : 0;
        pkt.mouse_natural_scroll = m_mouse->isNaturalScroll() ? 1 : 0;
        pkt.mouse_left_handed = m_mouse->isLeftHanded() ? 1 : 0;
        pkt.mouse_enabled = m_mouse->isEnabled() ? 1 : 0;
    } else {
        pkt.mouse_scroll_factor = 1.0f;
        pkt.mouse_accel_adaptive = 1;
        pkt.mouse_enabled = 1;
    }
    if (m_touchpad) {
        pkt.flags |= kKmuxFlagHasTapAndDrag;
        pkt.touchpad_speed = static_cast<float>(m_touchpad->pointerAcceleration());
        pkt.touchpad_scroll_factor = static_cast<float>(m_touchpad->scrollFactor());
        pkt.touchpad_enabled = m_touchpad->isEnabled() ? 1 : 0;
        pkt.touchpad_accel_adaptive = m_touchpad->pointerAccelerationProfileAdaptive() ? 1 : 0;
        pkt.touchpad_natural_scroll = m_touchpad->isNaturalScroll() ? 1 : 0;
        pkt.touchpad_tap_to_click = m_touchpad->isTapToClick() ? 1 : 0;
        pkt.touchpad_right_click_zone = m_touchpad->isClickMethodAreas() ? 1 : 0;
        pkt.touchpad_two_finger_scroll = m_touchpad->isScrollTwoFinger() ? 1 : 0;
        pkt.touchpad_left_handed = m_touchpad->isLeftHanded() ? 1 : 0;
        pkt.touchpad_tap_and_drag = m_touchpad->isTapAndDrag() ? 1 : 0;
    } else {
        pkt.flags |= kKmuxFlagHasTapAndDrag;
        pkt.touchpad_scroll_factor = 1.0f;
        pkt.touchpad_enabled = 1;
        pkt.touchpad_accel_adaptive = 1;
        pkt.touchpad_tap_to_click = 1;
        pkt.touchpad_right_click_zone = 1;
        pkt.touchpad_two_finger_scroll = 1;
        pkt.touchpad_tap_and_drag = 1;
    }
    return pkt;
}

bool MojitoInputDeviceManagerDbus::isTouchscreenEnabled() const
{
    return !m_touchscreen || m_touchscreen->isEnabled();
}

void MojitoInputDeviceManagerDbus::setOutputName(const QString &outputName)
{
    if (m_touchscreen && !outputName.isEmpty()) {
        m_touchscreen->setOutputName(outputName);
    }
}

} // namespace mojito_hwc
