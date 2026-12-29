#pragma once

#include "mojito_hwc_protocol.h"

#include "core/inputbackend.h"
#include "core/inputdevice.h"

#include <QByteArray>
#include <QPointF>
#include <QString>
#include <QTimer>

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <set>

class QSocketNotifier;

namespace KWin
{

class Output;

} // namespace KWin

namespace mojito_hwc
{

class MojitoHwcBackend;
class MojitoInputDeviceManagerDbus;
class ShengInputDevice;
class ShengTabletTool;

class MojitoHwcInputBackend : public KWin::InputBackend
{
    Q_OBJECT

public:
    explicit MojitoHwcInputBackend(MojitoHwcBackend *backend, QObject *parent = nullptr);
    ~MojitoHwcInputBackend() override;

    void initialize() override;

    void handleTouchEvent(const ShwcTouchEvent &ev, KWin::Output *output);
    void handleUnlockedKeyMouse(const ShwcUnlockedKeyMouse &ev, KWin::Output *output);
    void releaseAllUnlockedInputs();
    void commitText(const QString &text);
    void onDisplayTopologyChanged();

private:
    void tryConnectInputMux();
    void disconnectInputMux();
    void onInputMuxReadable();
    void dispatchInputPacket(const ShwcInputPacket &pkt,
                             bool deferPointerFrame = false,
                             ShengInputDevice **dirtyPointerFrameDev = nullptr);
    bool sendKmuxPacket(const ShwcKmuxPacket &pkt);
    void sendCurrentLedsToMux();
    void sendInputConfigToMux();
    void onInputDbusConfigChanged();

    QPointF normToOutputGlobal(KWin::Output *output, float xNorm, float yNorm) const;
    std::chrono::microseconds resolveTimeUs(uint64_t timeUsec) const;
    static bool isModifierKeyCode(quint32 code);
    bool isKeyDownUnified(quint32 code) const;
    bool isButtonDownUnified(quint32 btn) const;
    void handleKeyEventFromSource(std::set<quint32> &sourceSet, std::set<quint32> &otherSet, quint32 code, int32_t value, std::chrono::microseconds ts);
    void handleButtonEventFromSource(std::set<quint32> &sourceSet, std::set<quint32> &otherSet, quint32 btn, bool pressed, std::chrono::microseconds ts, ShengInputDevice *pointerDev = nullptr);
    void releaseKeySetOrdered(std::set<quint32> &sourceSet, const std::set<quint32> &otherSet, std::chrono::microseconds ts);
    void releaseAllMuxInputs();
    void releaseTablet(std::chrono::microseconds ts);
    void resyncClearedXkbModifiersIfIdle();
    void emitSyntheticKeyCombo(quint32 evdevCode, bool wantShift, std::chrono::microseconds ts);
    void setTouchCursorHidden(bool hidden);

    MojitoHwcBackend *const m_backend;

    std::unique_ptr<ShengInputDevice> m_keyboard;
    std::unique_ptr<ShengInputDevice> m_pointer;
    std::unique_ptr<ShengInputDevice> m_touchpad;
    std::unique_ptr<ShengInputDevice> m_touch;
    std::unique_ptr<ShengInputDevice> m_tablet;
    std::unique_ptr<ShengTabletTool> m_tabletTool;
    std::unique_ptr<MojitoInputDeviceManagerDbus> m_inputDbus;

    int m_inputFd = -1;
    std::unique_ptr<QSocketNotifier> m_inputNotifier;
    QTimer m_reconnectTimer;
    QByteArray m_rxBuffer;

    bool m_tabletInProximity = false;
    QPointF m_lastTabletPosition;
    QPointF m_lastTabletTilt;
    bool m_tabletTipDown = false;
    bool m_tabletBtn1 = false;
    bool m_tabletBtn2 = false;
    bool m_cursorHiddenByTouch = false;
    std::set<quint32> m_muxKeysDown;
    std::set<quint32> m_muxButtonsDown;
    std::map<quint32, ShengInputDevice *> m_muxButtonDevs;
    std::set<quint32> m_unlockedKeysDown;
    std::set<quint32> m_unlockedButtonsDown;
    std::set<int32_t> m_activeTouchIds;
    mutable uint64_t m_lastInputTimeUs = 0;
    uint64_t m_lastInputBoostPingUs = 0;
};

} // namespace mojito_hwc
