// SPDX-License-Identifier: GPL-2.0-or-later
import QtQuick
import QtQuick.Layouts
import org.kde.plasma.plasmoid
import org.kde.plasma.core as PlasmaCore
import org.kde.plasma.components as PC
import org.kde.plasma.private.battery
import org.kde.plasma.workspace.components as Workspace
import org.kde.kirigami as Kirigami

PlasmoidItem {
    id: root
    BatteryControlModel { id: battery }
    readonly property bool zh: Qt.locale().name.startsWith("zh")
    readonly property bool valid: battery.hasInternalBatteries && battery.percent >= 0 && battery.percent <= 100
    readonly property string level: valid ? battery.percent + "%" : "—"
    // PowerDevil is absent on the tablet. Solid still provides the actual
    // charge state from UPower, even when pluggedIn is unavailable.
    readonly property bool charging: battery.state === BatteryControlModel.Charging
    readonly property string sourceName: !valid ? (zh ? "正在获取电量" : "Waiting for battery data")
        : charging ? (zh ? "正在充电" : "Charging")
        : battery.state === BatteryControlModel.FullyCharged ? (zh ? "已充满" : "Fully charged")
        : battery.state === BatteryControlModel.Discharging ? (zh ? "正在放电" : "Discharging")
        : (zh ? "未充电" : "Not charging")
    Plasmoid.status: valid ? PlasmaCore.Types.ActiveStatus : PlasmaCore.Types.PassiveStatus
    Plasmoid.icon: "battery"
    toolTipMainText: (zh ? "电池 " : "Battery ") + level
    toolTipSubText: sourceName
    compactRepresentation: MouseArea {
        implicitWidth: Kirigami.Units.iconSizes.medium
        implicitHeight: implicitWidth
        onClicked: root.expanded = !root.expanded
        PC.Label {
            anchors.fill: parent
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            text: root.level
            font.bold: true
            font.pixelSize: Math.round(parent.height * 0.53)
            fontSizeMode: Text.Fit
            minimumPixelSize: 7
            color: root.charging ? Kirigami.Theme.positiveTextColor
                : battery.percent <= 15 ? Kirigami.Theme.negativeTextColor : Kirigami.Theme.textColor
        }
    }
    fullRepresentation: ColumnLayout {
        Layout.preferredWidth: Kirigami.Units.gridUnit * 14
        Layout.preferredHeight: Kirigami.Units.gridUnit * 10
        Item { Layout.fillHeight: true }
        Workspace.BatteryIcon {
            Layout.alignment: Qt.AlignHCenter
            Layout.preferredWidth: Kirigami.Units.iconSizes.huge
            Layout.preferredHeight: Layout.preferredWidth
            hasBattery: root.valid
            pluggedIn: root.charging
            percent: battery.percent
            batteryType: "Battery"
        }
        Kirigami.Heading { Layout.alignment: Qt.AlignHCenter; text: root.level }
        PC.Label { Layout.alignment: Qt.AlignHCenter; text: root.sourceName }
        Item { Layout.fillHeight: true }
    }
}
