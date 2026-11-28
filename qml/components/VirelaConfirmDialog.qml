import QtQuick
import QtQuick.Layouts
import Virela.UI

FocusScope {
    id: root

    anchors.fill: parent
    focus: true

    property bool open: true
    property real animProgress: 0.0
    property string title: ""
    property string subtitle: ""
    property string message: ""
    property string iconName: "trash"
    property bool destructive: true
    property string confirmText: qsTr("Confirm")
    property string confirmIconName: ""
    property string cancelText: qsTr("Cancel")
    property string optionLabel: ""
    property string optionHint: ""
    property bool optionChecked: false

    signal confirmRequested(bool optionChecked)
    signal closeRequested()
    signal closed()

    Keys.onEscapePressed: if (root.open) root.closeRequested()
    Keys.onReturnPressed: if (root.open) root.confirmRequested(root.optionChecked)
    Keys.onEnterPressed: if (root.open) root.confirmRequested(root.optionChecked)

    Component.onCompleted: {
        if (root.open) {
            openAnim.restart()
            Qt.callLater(() => { if (root.open) root.forceActiveFocus() })
        }
    }

    onOpenChanged: {
        if (open) {
            closeAnim.stop()
            root.forceActiveFocus()
            openAnim.restart()
        } else {
            openAnim.stop()
            closeAnim.restart()
        }
    }

    NumberAnimation {
        id: openAnim
        target: root
        property: "animProgress"
        to: 1.0
        duration: 210
        easing.type: Easing.OutCubic
    }

    NumberAnimation {
        id: closeAnim
        target: root
        property: "animProgress"
        to: 0.0
        duration: 150
        easing.type: Easing.InQuad
        onFinished: if (!root.open) root.closed()
    }

    Rectangle {
        anchors.fill: parent
        color: DesignTokens.surfaceScrim
        opacity: root.animProgress

        MouseArea {
            anchors.fill: parent
            onClicked: if (root.open) root.closeRequested()
            onWheel: (wheel) => wheel.accepted = true
        }
    }

    GlassPanel {
        anchors.centerIn: parent
        width: Math.min(parent.width - 48, 436)
        height: contentCol.implicitHeight + 44
        radius: DesignTokens.radiusXl
        panelColor: DesignTokens.dockFloatingBg
        borderColor: DesignTokens.borderHighlight
        elevated: true
        shadowEnabled: true
        specularEnabled: true
        opacity: root.animProgress
        scale: 0.95 + 0.05 * root.animProgress
        transform: Translate { y: (1.0 - root.animProgress) * 12 }

        Behavior on height {
            NumberAnimation { duration: 180; easing.type: Easing.OutCubic }
        }

        MouseArea {
            anchors.fill: parent
            onWheel: (wheel) => wheel.accepted = true
        }

        ColumnLayout {
            id: contentCol
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.margins: 22
            enabled: root.open
            spacing: 14

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Rectangle {
                    implicitWidth: 36
                    implicitHeight: 36
                    radius: 11
                    color: root.destructive
                        ? Qt.rgba(0.88, 0.22, 0.30, DesignTokens.isDark ? 0.18 : 0.11)
                        : DesignTokens.accentSoft
                    border.width: 1
                    border.color: root.destructive
                        ? Qt.rgba(0.88, 0.22, 0.30, DesignTokens.isDark ? 0.34 : 0.24)
                        : DesignTokens.borderHighlight

                    IconGlyph {
                        anchors.centerIn: parent
                        name: root.iconName
                        size: 16
                        color: root.destructive ? (DesignTokens.isDark ? "#f25565" : "#dc3545") : DesignTokens.accent
                    }
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 2

                    Text {
                        Layout.fillWidth: true
                        elide: Text.ElideRight
                        text: root.title
                        color: DesignTokens.textPrimary
                        font.family: DesignTokens.fontFamily
                        font.pixelSize: 16
                        font.weight: Font.Bold
                    }

                    Text {
                        Layout.fillWidth: true
                        visible: root.subtitle.length > 0
                        elide: Text.ElideRight
                        text: root.subtitle
                        color: DesignTokens.textTertiary
                        font.family: DesignTokens.fontFamily
                        font.pointSize: 8.625
                        font.weight: Font.Medium
                    }
                }

                Rectangle {
                    implicitWidth: 28
                    implicitHeight: 28
                    radius: 8
                    color: closeMouse.containsMouse ? DesignTokens.surfaceHover : "transparent"

                    IconGlyph {
                        anchors.centerIn: parent
                        name: "close"
                        size: 13
                        color: closeMouse.containsMouse ? DesignTokens.textPrimary : DesignTokens.textSecondary
                    }

                    MouseArea {
                        id: closeMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: root.closeRequested()
                    }
                }
            }

            Text {
                Layout.fillWidth: true
                text: root.message
                textFormat: Text.PlainText
                wrapMode: Text.WordWrap
                lineHeight: 1.45
                color: DesignTokens.textSecondary
                font.family: DesignTokens.fontFamily
                font.pixelSize: 13
            }

            Rectangle {
                Layout.fillWidth: true
                visible: root.optionLabel.length > 0
                implicitHeight: optionCol.implicitHeight + 20
                radius: DesignTokens.radiusMd
                color: DesignTokens.surfaceInput
                border.width: 1
                border.color: root.optionChecked && root.destructive
                    ? Qt.rgba(0.88, 0.22, 0.30, 0.36)
                    : DesignTokens.hairlineBorder
                Behavior on border.color { ColorAnimation { duration: 150 } }

                MouseArea {
                    anchors.fill: parent
                    cursorShape: Qt.PointingHandCursor
                    onClicked: root.optionChecked = !root.optionChecked
                }

                ColumnLayout {
                    id: optionCol
                    anchors.top: parent.top
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.topMargin: 10
                    anchors.leftMargin: 12
                    anchors.rightMargin: 12
                    spacing: 0

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        Text {
                            Layout.fillWidth: true
                            text: root.optionLabel
                            wrapMode: Text.WordWrap
                            color: DesignTokens.textPrimary
                            font.family: DesignTokens.fontFamily
                            font.pixelSize: 13
                            font.weight: Font.Medium
                        }

                        VirelaSwitch {
                            checked: root.optionChecked
                            onToggled: (v) => root.optionChecked = v
                        }
                    }

                    Item {
                        visible: root.optionHint.length > 0
                        clip: true
                        Layout.fillWidth: true
                        Layout.preferredHeight: root.optionChecked ? hintText.implicitHeight + 6 : 0
                        opacity: root.optionChecked ? 1.0 : 0.0

                        Behavior on Layout.preferredHeight {
                            NumberAnimation { duration: 180; easing.type: Easing.OutCubic }
                        }
                        Behavior on opacity { NumberAnimation { duration: 150 } }

                        Text {
                            id: hintText
                            anchors.top: parent.top
                            anchors.topMargin: 6
                            width: parent.width
                            text: root.optionHint
                            wrapMode: Text.WordWrap
                            color: DesignTokens.textTertiary
                            font.family: DesignTokens.fontFamily
                            font.pointSize: 8.625
                        }
                    }
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 8

                Item { Layout.fillWidth: true }

                VirelaButton {
                    compact: true
                    text: root.cancelText
                    onClicked: root.closeRequested()
                }

                VirelaButton {
                    compact: true
                    primary: true
                    danger: root.destructive
                    iconName: root.confirmIconName
                    text: root.confirmText
                    onClicked: root.confirmRequested(root.optionChecked)
                }
            }
        }
    }
}
