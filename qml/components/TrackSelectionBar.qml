import QtQuick
import QtQuick.Layouts
import Virela.UI

Item {
    id: selectionBar
    required property bool shown
    required property int totalCount
    required property int selectableCount
    required property var selectableIds
    required property string actionText
    required property string actionIcon
    property bool danger: false
    signal actionRequested(var ids)
    signal cancelRequested()

    property var selectedKeys: ({})
    property int selectedCount: 0
    readonly property bool allShownSelected: selectedCount > 0 && selectedCount === selectableCount

    function contains(key) {
        return selectedKeys[String(key)] === true
    }

    function toggle(key) {
        if (key < 0) return
        const entry = String(key)
        if (contains(key)) {
            delete selectedKeys[entry]
            --selectedCount
        } else {
            selectedKeys[entry] = true
            ++selectedCount
        }
        // Refresh delegate bindings without copying the entire selection for a single click.
        selectedKeysChanged()
    }

    function clear() {
        selectedKeys = ({})
        selectedCount = 0
    }

    function selectedIds() {
        return Object.keys(selectedKeys).map(Number)
    }

    function retain(ids) {
        if (selectedCount === 0) return
        const next = {}
        let count = 0
        for (const id of ids) {
            if (contains(id)) {
                next[String(id)] = true
                ++count
            }
        }
        selectedKeys = next
        selectedCount = count
    }

    function toggleAllShown() {
        if (allShownSelected) {
            clear()
            return
        }
        const ids = selectableIds()
        const next = {}
        for (const id of ids) next[String(id)] = true
        selectedKeys = next
        selectedCount = ids.length
    }

    onShownChanged: if (!shown) clear()

    Layout.fillWidth: true
    Layout.preferredHeight: selectionBar.shown ? 42 : 0
    visible: Layout.preferredHeight > 1 || selectionBar.shown
    clip: true

    Behavior on Layout.preferredHeight {
        NumberAnimation { duration: 220; easing.type: Easing.OutCubic }
    }

    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.leftMargin: 8
        anchors.rightMargin: 8
        y: 2
        height: 38
        radius: DesignTokens.radiusMd
        color: DesignTokens.accentSoft
        border.width: 1
        border.color: Qt.rgba(DesignTokens.accent.r, DesignTokens.accent.g, DesignTokens.accent.b,
                              DesignTokens.isDark ? 0.28 : 0.20)
        enabled: selectionBar.shown
        opacity: selectionBar.shown ? 1.0 : 0.0
        Behavior on opacity { NumberAnimation { duration: 170; easing.type: Easing.OutCubic } }
        transform: Translate {
            y: selectionBar.shown ? 0 : -6
            Behavior on y { NumberAnimation { duration: 220; easing.type: Easing.OutCubic } }
        }

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 10
            anchors.rightMargin: 6
            spacing: 6

            TrackSelectionCheck {
                checked: selectionBar.allShownSelected
                mixed: !checked && selectionBar.selectedCount > 0
                enabled: selectionBar.selectableCount > 0
                Accessible.name: selectAllButton.text
                onClicked: selectionBar.toggleAllShown()
            }

            Text {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                elide: Text.ElideRight
                text: qsTranslate("TracksView", "Selected %1 / %2").arg(selectionBar.selectedCount).arg(selectionBar.totalCount)
                color: DesignTokens.textPrimary
                font.family: DesignTokens.fontFamily
                font.pixelSize: 12
                font.weight: Font.DemiBold
                font.features: ({ "tnum": 1 })
            }

            VirelaButton {
                id: selectAllButton
                compact: true
                flat: true
                enabled: selectionBar.selectableCount > 0
                text: selectionBar.allShownSelected ? qsTranslate("TracksView", "Clear Selection") : qsTranslate("TracksView", "Select All Shown")
                onClicked: selectionBar.toggleAllShown()
            }

            VirelaButton {
                compact: true
                danger: selectionBar.danger
                primary: selectionBar.selectedCount > 0
                enabled: selectionBar.selectedCount > 0
                iconName: selectionBar.actionIcon
                text: selectionBar.actionText
                onClicked: selectionBar.actionRequested(selectionBar.selectedIds())
            }

            VirelaButton {
                compact: true
                flat: true
                text: qsTranslate("TracksView", "Cancel")
                onClicked: selectionBar.cancelRequested()
            }
        }
    }
}
