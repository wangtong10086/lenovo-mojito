#pragma once

#include "mojito_hwc_protocol.h"

#include <QObject>
#include <QRectF>
#include <QSizeF>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <functional>
#include <memory>
#include <vector>

namespace mojito_hwc
{

class MojitoInputDeviceDbus : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.KWin.InputDevice")

    Q_PROPERTY(bool keyboard READ isKeyboard CONSTANT)
    Q_PROPERTY(bool alphaNumericKeyboard READ isAlphaNumericKeyboard CONSTANT)
    Q_PROPERTY(bool pointer READ isPointer CONSTANT)
    Q_PROPERTY(bool touchpad READ isTouchpad CONSTANT)
    Q_PROPERTY(bool touch READ isTouch CONSTANT)
    Q_PROPERTY(bool tabletTool READ isTabletTool CONSTANT)
    Q_PROPERTY(bool tabletPad READ isTabletPad CONSTANT)
    Q_PROPERTY(bool gestureSupport READ supportsGesture CONSTANT)
    Q_PROPERTY(QString name READ name CONSTANT)
    Q_PROPERTY(QString sysName READ sysName CONSTANT)
    Q_PROPERTY(QString outputName READ outputName WRITE setOutputName NOTIFY outputNameChanged)
    Q_PROPERTY(QSizeF size READ size CONSTANT)
    Q_PROPERTY(quint32 product READ product CONSTANT)
    Q_PROPERTY(quint32 vendor READ vendor CONSTANT)
    Q_PROPERTY(bool supportsDisableEvents READ supportsDisableEvents CONSTANT)
    Q_PROPERTY(bool enabled READ isEnabled WRITE setEnabled NOTIFY enabledChanged)
    Q_PROPERTY(bool enabledByDefault READ isEnabledByDefault CONSTANT)
    Q_PROPERTY(int supportedButtons READ supportedButtons CONSTANT)
    Q_PROPERTY(bool supportsCalibrationMatrix READ supportsCalibrationMatrix CONSTANT)
    Q_PROPERTY(QString defaultCalibrationMatrix READ defaultCalibrationMatrix CONSTANT)
    Q_PROPERTY(QString calibrationMatrix READ calibrationMatrix WRITE setCalibrationMatrix NOTIFY calibrationMatrixChanged)
    Q_PROPERTY(int orientationDBus READ orientationDBus WRITE setOrientationDBus NOTIFY orientationChanged)
    Q_PROPERTY(bool supportsLeftHanded READ supportsLeftHanded CONSTANT)
    Q_PROPERTY(bool leftHandedEnabledByDefault READ leftHandedEnabledByDefault CONSTANT)
    Q_PROPERTY(bool leftHanded READ isLeftHanded WRITE setLeftHanded NOTIFY leftHandedChanged)
    Q_PROPERTY(bool supportsDisableEventsOnExternalMouse READ supportsDisableEventsOnExternalMouse CONSTANT)
    Q_PROPERTY(bool disableEventsOnExternalMouseEnabledByDefault READ disableEventsOnExternalMouseEnabledByDefault CONSTANT)
    Q_PROPERTY(bool disableEventsOnExternalMouse READ isDisableEventsOnExternalMouse WRITE setDisableEventsOnExternalMouse NOTIFY disableEventsOnExternalMouseChanged)
    Q_PROPERTY(bool supportsDisableWhileTyping READ supportsDisableWhileTyping CONSTANT)
    Q_PROPERTY(bool disableWhileTypingEnabledByDefault READ disableWhileTypingEnabledByDefault CONSTANT)
    Q_PROPERTY(bool disableWhileTyping READ isDisableWhileTyping WRITE setDisableWhileTyping NOTIFY disableWhileTypingChanged)
    Q_PROPERTY(bool supportsPointerAcceleration READ supportsPointerAcceleration CONSTANT)
    Q_PROPERTY(qreal defaultPointerAcceleration READ defaultPointerAcceleration CONSTANT)
    Q_PROPERTY(qreal pointerAcceleration READ pointerAcceleration WRITE setPointerAcceleration NOTIFY pointerAccelerationChanged)
    Q_PROPERTY(bool supportsPointerAccelerationProfileFlat READ supportsPointerAccelerationProfileFlat CONSTANT)
    Q_PROPERTY(bool defaultPointerAccelerationProfileFlat READ defaultPointerAccelerationProfileFlat CONSTANT)
    Q_PROPERTY(bool pointerAccelerationProfileFlat READ pointerAccelerationProfileFlat WRITE setPointerAccelerationProfileFlat NOTIFY pointerAccelerationProfileChanged)
    Q_PROPERTY(bool supportsPointerAccelerationProfileAdaptive READ supportsPointerAccelerationProfileAdaptive CONSTANT)
    Q_PROPERTY(bool defaultPointerAccelerationProfileAdaptive READ defaultPointerAccelerationProfileAdaptive CONSTANT)
    Q_PROPERTY(bool pointerAccelerationProfileAdaptive READ pointerAccelerationProfileAdaptive WRITE setPointerAccelerationProfileAdaptive NOTIFY pointerAccelerationProfileChanged)
    Q_PROPERTY(int tapFingerCount READ tapFingerCount CONSTANT)
    Q_PROPERTY(bool tapToClickEnabledByDefault READ tapToClickEnabledByDefault CONSTANT)
    Q_PROPERTY(bool tapToClick READ isTapToClick WRITE setTapToClick NOTIFY tapToClickChanged)
    Q_PROPERTY(bool supportsLmrTapButtonMap READ supportsLmrTapButtonMap CONSTANT)
    Q_PROPERTY(bool lmrTapButtonMapEnabledByDefault READ lmrTapButtonMapEnabledByDefault CONSTANT)
    Q_PROPERTY(bool lmrTapButtonMap READ lmrTapButtonMap WRITE setLmrTapButtonMap NOTIFY tapButtonMapChanged)
    Q_PROPERTY(bool tapAndDragEnabledByDefault READ tapAndDragEnabledByDefault CONSTANT)
    Q_PROPERTY(bool tapAndDrag READ isTapAndDrag WRITE setTapAndDrag NOTIFY tapAndDragChanged)
    Q_PROPERTY(bool tapDragLockEnabledByDefault READ tapDragLockEnabledByDefault CONSTANT)
    Q_PROPERTY(bool tapDragLock READ isTapDragLock WRITE setTapDragLock NOTIFY tapDragLockChanged)
    Q_PROPERTY(bool supportsMiddleEmulation READ supportsMiddleEmulation CONSTANT)
    Q_PROPERTY(bool middleEmulationEnabledByDefault READ middleEmulationEnabledByDefault CONSTANT)
    Q_PROPERTY(bool middleEmulation READ isMiddleEmulation WRITE setMiddleEmulation NOTIFY middleEmulationChanged)
    Q_PROPERTY(bool supportsNaturalScroll READ supportsNaturalScroll CONSTANT)
    Q_PROPERTY(bool naturalScrollEnabledByDefault READ naturalScrollEnabledByDefault CONSTANT)
    Q_PROPERTY(bool naturalScroll READ isNaturalScroll WRITE setNaturalScroll NOTIFY naturalScrollChanged)
    Q_PROPERTY(bool supportsScrollTwoFinger READ supportsScrollTwoFinger CONSTANT)
    Q_PROPERTY(bool scrollTwoFingerEnabledByDefault READ scrollTwoFingerEnabledByDefault CONSTANT)
    Q_PROPERTY(bool scrollTwoFinger READ isScrollTwoFinger WRITE setScrollTwoFinger NOTIFY scrollMethodChanged)
    Q_PROPERTY(bool supportsScrollEdge READ supportsScrollEdge CONSTANT)
    Q_PROPERTY(bool scrollEdgeEnabledByDefault READ scrollEdgeEnabledByDefault CONSTANT)
    Q_PROPERTY(bool scrollEdge READ isScrollEdge WRITE setScrollEdge NOTIFY scrollMethodChanged)
    Q_PROPERTY(bool supportsScrollOnButtonDown READ supportsScrollOnButtonDown CONSTANT)
    Q_PROPERTY(bool scrollOnButtonDownEnabledByDefault READ scrollOnButtonDownEnabledByDefault CONSTANT)
    Q_PROPERTY(quint32 defaultScrollButton READ defaultScrollButton CONSTANT)
    Q_PROPERTY(bool scrollOnButtonDown READ isScrollOnButtonDown WRITE setScrollOnButtonDown NOTIFY scrollMethodChanged)
    Q_PROPERTY(quint32 scrollButton READ scrollButton WRITE setScrollButton NOTIFY scrollButtonChanged)
    Q_PROPERTY(qreal scrollFactor READ scrollFactor WRITE setScrollFactor NOTIFY scrollFactorChanged)
    Q_PROPERTY(bool switchDevice READ isSwitch CONSTANT)
    Q_PROPERTY(bool lidSwitch READ isLidSwitch CONSTANT)
    Q_PROPERTY(bool tabletModeSwitch READ isTabletModeSwitch CONSTANT)
    Q_PROPERTY(bool supportsClickMethodAreas READ supportsClickMethodAreas CONSTANT)
    Q_PROPERTY(bool defaultClickMethodAreas READ defaultClickMethodAreas CONSTANT)
    Q_PROPERTY(bool clickMethodAreas READ isClickMethodAreas WRITE setClickMethodAreas NOTIFY clickMethodChanged)
    Q_PROPERTY(bool supportsClickMethodClickfinger READ supportsClickMethodClickfinger CONSTANT)
    Q_PROPERTY(bool defaultClickMethodClickfinger READ defaultClickMethodClickfinger CONSTANT)
    Q_PROPERTY(bool clickMethodClickfinger READ isClickMethodClickfinger WRITE setClickMethodClickfinger NOTIFY clickMethodChanged)
    Q_PROPERTY(bool supportsOutputArea READ supportsOutputArea CONSTANT)
    Q_PROPERTY(QRectF defaultOutputArea READ defaultOutputArea CONSTANT)
    Q_PROPERTY(QRectF outputArea READ outputArea WRITE setOutputArea NOTIFY outputAreaChanged)
    Q_PROPERTY(bool defaultMapToWorkspace READ defaultMapToWorkspace CONSTANT)
    Q_PROPERTY(bool mapToWorkspace READ isMapToWorkspace WRITE setMapToWorkspace NOTIFY mapToWorkspaceChanged)
    Q_PROPERTY(QString deviceGroupId READ deviceGroupId CONSTANT)
    Q_PROPERTY(QString defaultPressureCurve READ defaultPressureCurve CONSTANT)
    Q_PROPERTY(QString pressureCurve READ pressureCurve WRITE setPressureCurve NOTIFY pressureCurveChanged)
    Q_PROPERTY(quint32 tabletPadButtonCount READ tabletPadButtonCount CONSTANT)
    Q_PROPERTY(bool supportsInputArea READ supportsInputArea CONSTANT)
    Q_PROPERTY(QRectF defaultInputArea READ defaultInputArea CONSTANT)
    Q_PROPERTY(QRectF inputArea READ inputArea WRITE setInputArea NOTIFY inputAreaChanged)
    Q_PROPERTY(bool supportsPressureRange READ supportsPressureRange CONSTANT)
    Q_PROPERTY(double pressureRangeMin READ pressureRangeMin WRITE setPressureRangeMin NOTIFY pressureRangeMinChanged)
    Q_PROPERTY(double pressureRangeMax READ pressureRangeMax WRITE setPressureRangeMax NOTIFY pressureRangeMaxChanged)
    Q_PROPERTY(double defaultPressureRangeMin READ defaultPressureRangeMin CONSTANT)
    Q_PROPERTY(double defaultPressureRangeMax READ defaultPressureRangeMax CONSTANT)

public:
    enum class Kind {
        Mouse,
        Touchpad,
        Touchscreen,
        Keyboard,
    };

    MojitoInputDeviceDbus(Kind kind, QString sysName, QString name,
                          quint32 vendor, quint32 product, QSizeF sizeMm,
                          QString outputName,
                          std::function<void()> onConfigChanged,
                          QObject *parent = nullptr);
    ~MojitoInputDeviceDbus() override;

    void loadConfig();
    void saveConfig() const;

    bool isKeyboard() const { return m_kind == Kind::Keyboard; }
    bool isAlphaNumericKeyboard() const { return m_kind == Kind::Keyboard; }
    bool isPointer() const { return m_kind == Kind::Mouse || m_kind == Kind::Touchpad; }
    bool isTouchpad() const { return m_kind == Kind::Touchpad; }
    bool isTouch() const { return m_kind == Kind::Touchscreen; }
    bool isTabletTool() const { return false; }
    bool isTabletPad() const { return false; }
    bool supportsGesture() const { return m_kind == Kind::Touchpad; }
    QString name() const { return m_name; }
    QString sysName() const { return m_sysName; }
    QString outputName() const { return m_outputName; }
    void setOutputName(const QString &name);
    QSizeF size() const { return m_size; }
    quint32 product() const { return m_product; }
    quint32 vendor() const { return m_vendor; }
    bool supportsDisableEvents() const { return m_kind != Kind::Keyboard; }
    bool isEnabled() const { return m_enabled; }
    void setEnabled(bool enabled);
    bool isEnabledByDefault() const { return true; }
    int supportedButtons() const { return isPointer() ? (1 | 2 | 4) : 0; }
    bool supportsCalibrationMatrix() const { return false; }
    QString defaultCalibrationMatrix() const { return QStringLiteral("1,0,0,0,1,0"); }
    QString calibrationMatrix() const { return defaultCalibrationMatrix(); }
    void setCalibrationMatrix(const QString &) {}
    int orientationDBus() const { return 0; }
    void setOrientationDBus(int) {}
    bool supportsLeftHanded() const { return isPointer(); }
    bool leftHandedEnabledByDefault() const { return false; }
    bool isLeftHanded() const { return m_leftHanded; }
    void setLeftHanded(bool leftHanded);
    bool supportsDisableEventsOnExternalMouse() const { return false; }
    bool disableEventsOnExternalMouseEnabledByDefault() const { return false; }
    bool isDisableEventsOnExternalMouse() const { return false; }
    void setDisableEventsOnExternalMouse(bool) {}
    bool supportsDisableWhileTyping() const { return m_kind == Kind::Touchpad; }
    bool disableWhileTypingEnabledByDefault() const { return false; }
    bool isDisableWhileTyping() const { return m_disableWhileTyping; }
    void setDisableWhileTyping(bool set);
    bool supportsPointerAcceleration() const { return isPointer(); }
    qreal defaultPointerAcceleration() const { return 0.0; }
    qreal pointerAcceleration() const { return m_pointerAcceleration; }
    void setPointerAcceleration(qreal accel);
    bool supportsPointerAccelerationProfileFlat() const { return isPointer(); }
    bool defaultPointerAccelerationProfileFlat() const { return false; }
    bool pointerAccelerationProfileFlat() const { return m_accelFlat; }
    void setPointerAccelerationProfileFlat(bool set);
    bool supportsPointerAccelerationProfileAdaptive() const { return isPointer(); }
    bool defaultPointerAccelerationProfileAdaptive() const { return true; }
    bool pointerAccelerationProfileAdaptive() const { return m_accelAdaptive; }
    void setPointerAccelerationProfileAdaptive(bool set);
    int tapFingerCount() const { return m_kind == Kind::Touchpad ? 3 : 0; }
    bool tapToClickEnabledByDefault() const { return true; }
    bool isTapToClick() const { return m_tapToClick; }
    void setTapToClick(bool set);
    bool supportsLmrTapButtonMap() const { return m_kind == Kind::Touchpad; }
    bool lmrTapButtonMapEnabledByDefault() const { return false; }
    bool lmrTapButtonMap() const { return m_lmrTapButtonMap; }
    void setLmrTapButtonMap(bool set);
    bool tapAndDragEnabledByDefault() const { return true; }
    bool isTapAndDrag() const { return m_tapAndDrag; }
    void setTapAndDrag(bool set);
    bool tapDragLockEnabledByDefault() const { return false; }
    bool isTapDragLock() const { return m_tapDragLock; }
    void setTapDragLock(bool set);
    bool supportsMiddleEmulation() const { return false; }
    bool middleEmulationEnabledByDefault() const { return false; }
    bool isMiddleEmulation() const { return false; }
    void setMiddleEmulation(bool) {}
    bool supportsNaturalScroll() const { return isPointer(); }
    bool naturalScrollEnabledByDefault() const { return m_kind == Kind::Touchpad; }
    bool isNaturalScroll() const { return m_naturalScroll; }
    void setNaturalScroll(bool set);
    bool supportsScrollTwoFinger() const { return m_kind == Kind::Touchpad; }
    bool scrollTwoFingerEnabledByDefault() const { return m_kind == Kind::Touchpad; }
    bool isScrollTwoFinger() const { return m_scrollTwoFinger; }
    void setScrollTwoFinger(bool set);
    bool supportsScrollEdge() const { return false; }
    bool scrollEdgeEnabledByDefault() const { return false; }
    bool isScrollEdge() const { return false; }
    void setScrollEdge(bool) {}
    bool supportsScrollOnButtonDown() const { return false; }
    bool scrollOnButtonDownEnabledByDefault() const { return false; }
    quint32 defaultScrollButton() const { return 0; }
    bool isScrollOnButtonDown() const { return false; }
    void setScrollOnButtonDown(bool) {}
    quint32 scrollButton() const { return 0; }
    void setScrollButton(quint32) {}
    qreal scrollFactor() const { return m_scrollFactor; }
    void setScrollFactor(qreal factor);
    bool isSwitch() const { return false; }
    bool isLidSwitch() const { return false; }
    bool isTabletModeSwitch() const { return false; }
    bool supportsClickMethodAreas() const { return m_kind == Kind::Touchpad; }
    bool defaultClickMethodAreas() const { return m_kind == Kind::Touchpad; }
    bool isClickMethodAreas() const { return m_clickMethodAreas; }
    void setClickMethodAreas(bool set);
    bool supportsClickMethodClickfinger() const { return m_kind == Kind::Touchpad; }
    bool defaultClickMethodClickfinger() const { return false; }
    bool isClickMethodClickfinger() const { return m_clickMethodClickfinger; }
    void setClickMethodClickfinger(bool set);
    bool supportsOutputArea() const { return false; }
    QRectF defaultOutputArea() const { return QRectF(0, 0, 1, 1); }
    QRectF outputArea() const { return QRectF(0, 0, 1, 1); }
    void setOutputArea(const QRectF &) {}
    bool defaultMapToWorkspace() const { return false; }
    bool isMapToWorkspace() const { return false; }
    void setMapToWorkspace(bool) {}
    QString deviceGroupId() const { return m_groupId; }
    QString defaultPressureCurve() const { return QStringLiteral("0,0,1,1"); }
    QString pressureCurve() const { return defaultPressureCurve(); }
    void setPressureCurve(const QString &) {}
    quint32 tabletPadButtonCount() const { return 0; }
    bool supportsInputArea() const { return false; }
    QRectF defaultInputArea() const { return QRectF(0, 0, 1, 1); }
    QRectF inputArea() const { return QRectF(0, 0, 1, 1); }
    void setInputArea(const QRectF &) {}
    bool supportsPressureRange() const { return false; }
    double pressureRangeMin() const { return 0.0; }
    void setPressureRangeMin(double) {}
    double pressureRangeMax() const { return 1.0; }
    void setPressureRangeMax(double) {}
    double defaultPressureRangeMin() const { return 0.0; }
    double defaultPressureRangeMax() const { return 1.0; }

Q_SIGNALS:
    void outputNameChanged();
    void enabledChanged();
    void calibrationMatrixChanged();
    void orientationChanged();
    void leftHandedChanged();
    void disableEventsOnExternalMouseChanged();
    void disableWhileTypingChanged();
    void pointerAccelerationChanged();
    void pointerAccelerationProfileChanged();
    void tapToClickChanged();
    void tapButtonMapChanged();
    void tapAndDragChanged();
    void tapDragLockChanged();
    void middleEmulationChanged();
    void naturalScrollChanged();
    void scrollMethodChanged();
    void scrollButtonChanged();
    void scrollFactorChanged();
    void clickMethodChanged();
    void outputAreaChanged();
    void mapToWorkspaceChanged();
    void pressureCurveChanged();
    void inputAreaChanged();
    void pressureRangeMinChanged();
    void pressureRangeMaxChanged();

private:
    void emitDbusPropertiesChanged(const QVariantMap &changed);
    QString dbusObjectPath() const;

    Kind m_kind;
    QString m_sysName;
    QString m_name;
    quint32 m_vendor = 0x17ef;
    quint32 m_product = 0x62da;
    QSizeF m_size;
    QString m_outputName;
    QString m_groupId;
    std::function<void()> m_onConfigChanged;

    bool m_enabled = true;
    bool m_leftHanded = false;
    bool m_disableWhileTyping = false;
    qreal m_pointerAcceleration = 0.0;
    bool m_accelFlat = false;
    bool m_accelAdaptive = true;
    bool m_tapToClick = true;
    bool m_lmrTapButtonMap = false;
    bool m_tapAndDrag = true;
    bool m_tapDragLock = false;
    bool m_naturalScroll = false;
    bool m_scrollTwoFinger = true;
    qreal m_scrollFactor = 1.0;
    bool m_clickMethodAreas = true;
    bool m_clickMethodClickfinger = false;
};

class MojitoInputDeviceManagerDbus : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.KWin.InputDeviceManager")
    Q_PROPERTY(QStringList devicesSysNames READ devicesSysNames CONSTANT)

public:
    MojitoInputDeviceManagerDbus(const QString &outputName,
                                 std::function<void()> onConfigChanged,
                                 QObject *parent = nullptr);
    ~MojitoInputDeviceManagerDbus() override;

    QStringList devicesSysNames() const;
    ShwcKmuxPacket buildKmuxConfigPacket() const;
    bool isTouchscreenEnabled() const;
    void setOutputName(const QString &outputName);

Q_SIGNALS:
    void deviceAdded(QString sysName);
    void deviceRemoved(QString sysName);

private:
    std::unique_ptr<MojitoInputDeviceDbus> m_mouse;
    std::unique_ptr<MojitoInputDeviceDbus> m_touchpad;
    std::unique_ptr<MojitoInputDeviceDbus> m_touchscreen;
    std::unique_ptr<MojitoInputDeviceDbus> m_keyboard;
};

} // namespace mojito_hwc
