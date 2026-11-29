import QtQuick
import QtQuick.Controls
import Virela.UI

MenuItem {
    id: mi
    property bool available: true
    property bool destructive: false
    visible: available
    enabled: available
    implicitHeight: 32
    implicitWidth: 196
    height: available ? implicitHeight : 0

    readonly property color labelColor: destructive ? (DesignTokens.isDark ? "#f25565" : "#dc3545")
        : (highlighted ? DesignTokens.accent : DesignTokens.textPrimary)

    contentItem: Text {
        leftPadding: mi.subMenu && mi.mirrored ? 28 : 10
        rightPadding: mi.subMenu && !mi.mirrored ? 28 : 10
        text: mi.text
        color: mi.labelColor
        opacity: mi.enabled ? 1.0 : 0.5
        font.family: DesignTokens.fontFamily
        font.pixelSize: 12
        font.weight: mi.highlighted ? Font.DemiBold : Font.Normal
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
    }

    arrow: Loader {
        x: mi.mirrored ? mi.leftPadding : mi.width - width - mi.rightPadding
        y: (mi.height - height) / 2
        width: 16
        height: 16
        active: mi.subMenu !== null
        opacity: mi.enabled ? 1.0 : 0.5
        sourceComponent: IconGlyph {
            name: mi.mirrored ? "chevron_left" : "chevron_right"
            size: 16
            color: mi.labelColor
        }
    }

    background: Rectangle {
        radius: DesignTokens.radiusSm
        color: {
            if (!mi.highlighted) return "transparent"
            return mi.destructive ? Qt.rgba(0.88, 0.22, 0.30, 0.14) : DesignTokens.surfaceSelected
        }
    }
}
