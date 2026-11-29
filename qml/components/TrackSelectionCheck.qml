import QtQuick
import Virela.UI

Item {
    id: box

    property bool checked: false
    property bool mixed: false
    readonly property bool hovered: checkMa.containsMouse
    signal clicked()

    implicitWidth: 18
    implicitHeight: 18
    Accessible.role: Accessible.CheckBox
    Accessible.checkable: true
    Accessible.checked: checked
    Accessible.onPressAction: if (box.enabled) box.clicked()

    Rectangle {
        anchors.centerIn: parent
        width: 18
        height: 18
        radius: 6
        color: box.checked || box.mixed ? DesignTokens.accent
            : (checkMa.containsMouse ? DesignTokens.surfacePressed : DesignTokens.surfaceInput)
        border.width: 1
        border.color: box.checked || box.mixed ? Qt.lighter(DesignTokens.accent, 1.15)
            : (checkMa.containsMouse ? DesignTokens.borderHover : DesignTokens.borderHighlight)
        Behavior on color { ColorAnimation { duration: 140 } }
        Behavior on border.color { ColorAnimation { duration: 140 } }

        IconGlyph {
            anchors.centerIn: parent
            name: box.mixed ? "minimize" : "check"
            size: 11
            strokeWidth: 2.4
            color: DesignTokens.playbackInk
            opacity: box.checked || box.mixed ? 1.0 : 0.0
            scale: box.checked || box.mixed ? 1.0 : 0.5
            Behavior on scale { NumberAnimation { duration: 140; easing.type: Easing.OutBack } }
            Behavior on opacity { NumberAnimation { duration: 120 } }
        }
    }

    MouseArea {
        id: checkMa
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: box.clicked()
    }
}
