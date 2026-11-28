import QtQuick
import QtQuick.Layouts
import QtQuick.Controls
import Virela.UI

FocusScope {
    id: root

    required property var controller
    required property var lib
    property bool embedded: false
    property string sectionTitle: qsTr("All Tracks")
    property string sectionKey: "tracks"
    property int activePlaylistId: -1
    property bool selectingTracks: false
    property var selectedTrackMap: ({})
    property int selectedCount: 0
    readonly property var trackModel: root.lib.tracksModel
    readonly property int selectableCount: root.sectionKey === "tracks" && root.trackModel.count > 0
        ? root.trackModel.localTrackIds().length : 0
    readonly property bool allShownSelected: selectedCount > 0 && selectedCount >= selectableCount
    readonly property bool showSelectionBar: sectionKey === "tracks" && selectingTracks && trackModel.count > 0

    function toggleTrackSelection(trackId) {
        if (trackId < 0) return
        const key = String(trackId)
        if (selectedTrackMap[key] === true) {
            delete selectedTrackMap[key]
            --selectedCount
        } else {
            selectedTrackMap[key] = true
            ++selectedCount
        }
        // Notify delegate bindings without copying the whole selection on each click.
        selectedTrackMapChanged()
    }

    function selectAllShown() {
        const ids = trackModel.localTrackIds()
        const next = {}
        for (const id of ids) next[String(id)] = true
        selectedTrackMap = next
        selectedCount = ids.length
    }

    function clearSelection() {
        selectedTrackMap = ({})
        selectedCount = 0
    }

    function selectedTrackIdsList() {
        return Object.keys(selectedTrackMap).map(Number)
    }

    function pruneSelection() {
        if (selectedCount === 0) return
        const next = {}
        let count = 0
        for (const id of trackModel.localTrackIds()) {
            const key = String(id)
            if (selectedTrackMap[key] === true) {
                next[key] = true
                ++count
            }
        }
        selectedTrackMap = next
        selectedCount = count
    }

    function toggleAllShown() {
        if (allShownSelected) clearSelection()
        else selectAllShown()
    }

    function exitSelectionMode() {
        exitSelectionRequested()
        if (!embedded) selectingTracks = false
    }

    onSelectingTracksChanged: {
        if (selectingTracks) forceActiveFocus()
        else clearSelection()
    }

    Keys.onEscapePressed: (event) => {
        event.accepted = root.selectingTracks
        if (root.selectingTracks) root.exitSelectionMode()
    }
    Keys.onShortcutOverride: (event) => {
        if (root.selectingTracks && event.key === Qt.Key_Escape) event.accepted = true
    }

    Connections {
        target: root.trackModel
        function onModelReset() { root.clearSelection() }
        function onRowsInserted() { Qt.callLater(root.pruneSelection) }
        function onRowsRemoved() { Qt.callLater(root.pruneSelection) }
        function onCountChanged() {
            if (!root.embedded && root.selectingTracks && root.trackModel.count === 0)
                root.exitSelectionMode()
        }
    }

    signal addFolderRequested()
    signal openFilesRequested()
    signal exportPlaylistRequested(int playlistId)
    signal deletePlaylistRequested(int playlistId)
    signal inspectTrack(var trackMap)
    signal removeTracksRequested(var trackIds, string singleTrackTitle, bool fromSelectionMode)
    signal clearRecentRequested()
    signal exitSelectionRequested()

    readonly property bool compact: width < 650
    readonly property bool shortWindow: height < 540
    readonly property int artistColumnWidth: Math.min(320, Math.max(112, Math.round(width * 0.18)))
    readonly property int albumColumnWidth: Math.min(400, Math.max(120, Math.round(width * 0.22)))
    readonly property int actionColumnWidth: compact ? 0 : 54

    readonly property string sectionIcon: {
        if (sectionKey === "favorites") return "heart_filled"
        if (sectionKey === "recent") return "clock"
        if (sectionKey === "playlist") return "playlist"
        return "music"
    }

    component SortHeaderCell: Item {
        id: cell
        property string label: ""
        property string sortKey: ""
        property int hAlign: Text.AlignLeft
        readonly property bool isSorted: sortKey.length > 0 && root.lib.sortBy === sortKey

        implicitHeight: 28

        Rectangle {
            anchors.fill: parent
            anchors.leftMargin: -6
            anchors.rightMargin: -6
            radius: 6
            color: cellMa.containsMouse && cell.sortKey.length > 0 ? DesignTokens.surfaceHover : "transparent"
            Behavior on color { ColorAnimation { duration: 110 } }
        }

        Text {
            anchors.fill: parent
            verticalAlignment: Text.AlignVCenter
            horizontalAlignment: cell.hAlign
            elide: Text.ElideRight
            text: cell.label + (cell.isSorted ? (root.lib.sortAscending ? " ↑" : " ↓") : "")
            color: cell.isSorted
                ? DesignTokens.accent
                : (cellMa.containsMouse && cell.sortKey.length > 0 ? DesignTokens.textSecondary : DesignTokens.textTertiary)
            font.family: DesignTokens.fontFamily
            font.pixelSize: 11
            font.weight: Font.DemiBold
            Behavior on color { ColorAnimation { duration: 120 } }
        }

        MouseArea {
            id: cellMa
            anchors.fill: parent
            enabled: cell.sortKey.length > 0
            hoverEnabled: cell.sortKey.length > 0
            cursorShape: cell.sortKey.length > 0 ? Qt.PointingHandCursor : Qt.ArrowCursor
            onClicked: if (cell.sortKey.length > 0) root.lib.sortBy = cell.sortKey
        }
    }

    component StyledMenuItem: MenuItem {
        id: mi
        property bool available: true
        property bool destructive: false
        visible: available
        enabled: available
        implicitHeight: 32
        implicitWidth: 196
        height: available ? implicitHeight : 0

        contentItem: Text {
            leftPadding: 10
            rightPadding: 10
            text: mi.text
            color: mi.destructive ? (DesignTokens.isDark ? "#f25565" : "#dc3545")
                : (mi.highlighted ? DesignTokens.accent : DesignTokens.textPrimary)
            font.family: DesignTokens.fontFamily
            font.pixelSize: 12
            font.weight: mi.highlighted ? Font.DemiBold : Font.Normal
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
        }

        background: Rectangle {
            radius: DesignTokens.radiusSm
            color: {
                if (!mi.highlighted) return "transparent"
                return mi.destructive ? Qt.rgba(0.88, 0.22, 0.30, 0.14) : DesignTokens.surfaceSelected
            }
        }
    }

    component SelectionCheck: Item {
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

    ColumnLayout {
        id: libraryLayout
        anchors.fill: parent
        anchors.margins: root.embedded ? 0 : (root.compact ? 16 : (root.width >= 1560 ? 26 : 22))
        spacing: root.shortWindow ? 8 : 12

        RowLayout {
            visible: !root.embedded
            Layout.fillWidth: true
            spacing: 12

            RowLayout {
                Layout.fillWidth: true
                spacing: 10

                Text {
                    Layout.minimumWidth: 0
                    Layout.maximumWidth: Math.max(140, Math.round(root.width * 0.48))
                    elide: Text.ElideRight
                    text: root.sectionTitle
                    color: DesignTokens.textPrimary
                    font.family: DesignTokens.fontFamily
                    font.pixelSize: 24
                    font.weight: Font.Bold
                    font.letterSpacing: -0.3
                }

                Rectangle {
                    Layout.maximumWidth: 260
                    implicitWidth: Math.min(260, trackCountText.implicitWidth + 18)
                    implicitHeight: 24
                    radius: 12
                    color: root.lib.scanning ? DesignTokens.accentSoft : DesignTokens.surfaceInput
                    border.width: 1
                    border.color: root.lib.scanning
                        ? Qt.rgba(DesignTokens.accent.r, DesignTokens.accent.g, DesignTokens.accent.b, 0.30)
                        : DesignTokens.hairlineBorder

                    Text {
                        id: trackCountText
                        anchors.centerIn: parent
                        width: Math.min(implicitWidth, parent.width - 14)
                        elide: Text.ElideRight
                        text: root.lib.scanning
                            ? qsTr("Scanning library... (%1 / %2)").arg(root.lib.scanProgress).arg(root.lib.scanTotal)
                            : qsTr("%1 track(s)").arg(root.trackModel.count)
                        color: root.lib.scanning ? DesignTokens.accent : DesignTokens.textTertiary
                        font.family: DesignTokens.fontFamily
                        font.pixelSize: 11
                        font.weight: root.lib.scanning ? Font.DemiBold : Font.Medium
                        font.features: ({ "tnum": 1 })
                    }
                }

                Item { Layout.fillWidth: true }
            }

            VirelaButton {
                visible: root.sectionKey !== "tracks" && root.sectionKey !== "recent"
                    && root.trackModel.count > 0
                compact: true
                iconName: "play"
                text: qsTr("Play All")
                onClicked: root.lib.playFromTracksModel(0)
            }

            VirelaButton {
                visible: root.sectionKey === "recent"
                enabled: root.trackModel.count > 0
                compact: true
                danger: true
                iconName: "trash"
                text: qsTr("Clear All")
                onClicked: root.clearRecentRequested()
            }

            VirelaButton {
                visible: !root.embedded && root.sectionKey === "tracks" && root.trackModel.count > 0
                compact: true
                accentTinted: root.selectingTracks
                iconName: root.selectingTracks ? "check" : "list_check"
                text: root.selectingTracks ? qsTr("Done") : qsTr("Select Tracks")
                onClicked: root.selectingTracks = !root.selectingTracks
            }

            VirelaButton {
                visible: root.sectionKey === "playlist" && root.activePlaylistId >= 0
                compact: true
                iconName: "export"
                text: qsTr("Export M3U8")
                onClicked: root.exportPlaylistRequested(root.activePlaylistId)
            }

            Rectangle {
                visible: root.sectionKey === "playlist" && root.activePlaylistId >= 0
                implicitWidth: 34
                implicitHeight: 34
                radius: 17
                color: delPlMa.containsMouse ? Qt.rgba(0.88, 0.22, 0.30, 0.20) : DesignTokens.surfaceCard
                border.width: 1
                border.color: delPlMa.containsMouse ? Qt.rgba(0.88, 0.22, 0.30, 0.45) : DesignTokens.borderOuter
                scale: delPlMa.pressed ? 0.92 : (delPlMa.containsMouse ? 1.05 : 1.0)
                Behavior on scale { NumberAnimation { duration: 140; easing.type: Easing.OutBack } }
                Behavior on color { ColorAnimation { duration: 130 } }

                IconGlyph {
                    anchors.centerIn: parent
                    name: "trash"
                    size: 14
                    color: delPlMa.containsMouse ? "#f25565" : DesignTokens.textSecondary
                }
                MouseArea {
                    id: delPlMa
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: root.deletePlaylistRequested(root.activePlaylistId)
                }
            }
        }

        Item {
            Layout.fillWidth: true
            Layout.preferredHeight: root.showSelectionBar ? 42 : 0
            visible: Layout.preferredHeight > 1 || root.showSelectionBar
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
                enabled: root.showSelectionBar
                opacity: root.showSelectionBar ? 1.0 : 0.0
                Behavior on opacity { NumberAnimation { duration: 170; easing.type: Easing.OutCubic } }
                transform: Translate {
                    y: root.showSelectionBar ? 0 : -6
                    Behavior on y { NumberAnimation { duration: 220; easing.type: Easing.OutCubic } }
                }

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 10
                    anchors.rightMargin: 6
                    spacing: 6

                    SelectionCheck {
                        checked: root.allShownSelected
                        mixed: !checked && root.selectedCount > 0
                        enabled: root.selectableCount > 0
                        Accessible.name: selectAllButton.text
                        onClicked: root.toggleAllShown()
                    }

                    Text {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        elide: Text.ElideRight
                        text: qsTr("Selected %1 / %2").arg(root.selectedCount).arg(root.trackModel.count)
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
                        enabled: root.selectableCount > 0
                        text: root.allShownSelected ? qsTr("Clear Selection") : qsTr("Select All Shown")
                        onClicked: root.toggleAllShown()
                    }

                    VirelaButton {
                        compact: true
                        danger: true
                        primary: root.selectedCount > 0
                        enabled: root.selectedCount > 0
                        iconName: "trash"
                        text: qsTr("Remove Selected (%1)").arg(root.selectedCount)
                        onClicked: root.removeTracksRequested(root.selectedTrackIdsList(), "", true)
                    }

                    VirelaButton {
                        compact: true
                        flat: true
                        text: qsTr("Cancel")
                        onClicked: root.exitSelectionMode()
                    }
                }
            }
        }

        // Column Sort Header Bar
        Item {
            id: sortHeader
            visible: root.trackModel.count > 0
            Layout.fillWidth: true
            Layout.bottomMargin: -6
            implicitHeight: root.compact ? 32 : 38

            Rectangle {
                anchors.bottom: parent.bottom
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.margins: 8
                anchors.bottomMargin: 0
                height: 1
                color: DesignTokens.hairlineBorder
            }

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 17
                anchors.rightMargin: 17
                spacing: 9

                Text {
                    text: "#"
                    Layout.preferredWidth: 27
                    color: DesignTokens.textTertiary
                    font.family: DesignTokens.fontFamily
                    font.pixelSize: 11
                    font.weight: Font.DemiBold
                }

                SortHeaderCell {
                    label: qsTr("Title")
                    sortKey: "title"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 72
                }

                SortHeaderCell {
                    visible: !root.compact
                    label: qsTr("Artist")
                    sortKey: "artist"
                    Layout.preferredWidth: root.artistColumnWidth
                }

                SortHeaderCell {
                    visible: !root.compact
                    label: qsTr("Album")
                    sortKey: "album"
                    Layout.preferredWidth: root.albumColumnWidth
                }

                SortHeaderCell {
                    label: qsTr("Format")
                    Layout.preferredWidth: root.compact ? 64 : 68
                }

                SortHeaderCell {
                    label: qsTr("Time")
                    sortKey: "duration"
                    hAlign: Text.AlignRight
                    Layout.preferredWidth: 44
                }

                Item { visible: !root.compact; Layout.preferredWidth: root.actionColumnWidth }
            }
        }

        // Virtualized Track List (reuseItems: true for minimal RAM on 50k+ libraries)
        ListView {
            id: trackList
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.leftMargin: 8
            Layout.rightMargin: 8
            Layout.bottomMargin: root.shortWindow && root.compact ? 14 : 0
            clip: true
            spacing: 1
            reuseItems: true
            cacheBuffer: 240
            boundsBehavior: Flickable.StopAtBounds
            model: root.trackModel
            displaced: Transition {
                NumberAnimation { properties: "y"; duration: 190; easing.type: Easing.OutCubic }
            }
            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

            delegate: Rectangle {
                id: row
                required property int index
                required property real trackId
                required property string title
                required property string artist
                required property string album
                required property int durationMs
                required property string formatBadge
                required property string coverHash
                required property bool isFavorite
                required property bool isCue
                required property bool isOnline
                required property string coverUrl
                required property string trackKey

                readonly property bool isCurrent: row.isOnline
                    ? (root.controller.trackIsOnline && root.controller.trackKey === row.trackKey)
                    : (root.controller.trackId >= 0 && root.controller.trackId === row.trackId)
                readonly property bool selectable: !row.isOnline && row.trackId >= 0
                readonly property bool rowHovered: rowMa.containsMouse || thumbMa.containsMouse
                    || selectionCheck.hovered || favMa.containsMouse || infoMa.containsMouse
                readonly property bool selected: root.selectingTracks && selectable
                    && root.selectedTrackMap[String(row.trackId)] === true
                width: trackList.width
                height: root.shortWindow ? 38 : 44
                radius: DesignTokens.radiusSm
                color: isCurrent || selected
                    ? DesignTokens.surfaceSelected
                    : (rowHovered ? DesignTokens.surfaceHover : "transparent")
                border.width: isCurrent || selected ? 1 : 0
                border.color: Qt.rgba(DesignTokens.accent.r, DesignTokens.accent.g, DesignTokens.accent.b, DesignTokens.isDark ? 0.28 : 0.18)
                Behavior on color { ColorAnimation { duration: 110 } }

                Rectangle {
                    visible: row.isCurrent || row.selected
                    width: 3
                    height: 18
                    radius: 1.5
                    anchors.left: parent.left
                    anchors.leftMargin: 2
                    anchors.verticalCenter: parent.verticalCenter
                    color: DesignTokens.accent
                }

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 9
                    anchors.rightMargin: 9
                    spacing: 9

                    Item {
                        Layout.preferredWidth: 27
                        implicitHeight: 18

                        Item {
                            anchors.fill: parent
                            opacity: root.selectingTracks ? 0.0 : 1.0
                            scale: root.selectingTracks ? 0.72 : 1.0
                            visible: opacity > 0.01
                            Behavior on opacity { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                            Behavior on scale { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }

                            NowPlayingBars {
                                anchors.verticalCenter: parent.verticalCenter
                                visible: row.isCurrent
                                controller: root.controller
                                size: 14
                            }

                            Text {
                                anchors.verticalCenter: parent.verticalCenter
                                visible: !row.isCurrent
                                text: String(row.index + 1).padStart(2, "0")
                                color: DesignTokens.textTertiary
                                font.family: DesignTokens.fontFamily
                                font.pixelSize: 11
                                font.features: ({ "tnum": 1 })
                            }
                        }

                        SelectionCheck {
                            id: selectionCheck
                            anchors.fill: parent
                            enabled: root.selectingTracks && row.selectable
                            opacity: enabled ? 1.0 : 0.0
                            scale: enabled ? 1.0 : 0.65
                            visible: opacity > 0.01
                            checked: row.selected
                            Accessible.name: row.title
                            Behavior on opacity { NumberAnimation { duration: 170; easing.type: Easing.OutCubic } }
                            Behavior on scale { NumberAnimation { duration: 170; easing.type: Easing.OutCubic } }
                            onClicked: root.toggleTrackSelection(row.trackId)
                        }
                    }

                    // Cover thumbnail and hover transport.
                    Rectangle {
                        Layout.preferredWidth: 32
                        Layout.preferredHeight: 32
                        radius: 8
                        color: DesignTokens.surfaceCard
                        border.width: 1
                        border.color: row.isCurrent ? DesignTokens.accent : DesignTokens.borderSubtle
                        clip: true

                        Image {
                            id: thumbImg
                            anchors.fill: parent
                            source: row.isCurrent ? root.controller.trackCoverUrl
                                : (row.coverHash.length > 0
                                    ? ("image://cover/" + row.coverHash + "?size=96")
                                    : row.coverUrl)
                            sourceSize: Qt.size(80, 80)
                            fillMode: Image.PreserveAspectCrop
                            asynchronous: true
                            cache: false
                            visible: status === Image.Ready
                        }

                        IconGlyph {
                            anchors.centerIn: parent
                            visible: thumbImg.status !== Image.Ready && !thumbMa.containsMouse
                            name: "music"
                            size: 15
                            color: DesignTokens.textTertiary
                        }

                        Rectangle {
                            anchors.fill: parent
                            visible: thumbMa.containsMouse && !root.selectingTracks
                            color: thumbImg.visible ? Qt.rgba(0, 0, 0, 0.46) : "transparent"

                            IconGlyph {
                                anchors.centerIn: parent
                                name: row.isCurrent && root.controller.isPlaying ? "pause" : "play"
                                size: 14
                                color: thumbImg.visible ? "#ffffff" : DesignTokens.accent
                            }
                        }

                        MouseArea {
                            id: thumbMa
                            anchors.fill: parent
                            z: 5
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                if (root.selectingTracks) {
                                    if (row.selectable) root.toggleTrackSelection(row.trackId)
                                }
                                else if (row.isCurrent) root.controller.togglePlayPause()
                                else root.lib.playFromTracksModel(row.index)
                            }
                        }
                    }

                    ColumnLayout {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        spacing: 0

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 5

                            Text {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: row.title
                                elide: Text.ElideRight
                                color: row.isCurrent ? DesignTokens.accentLight : DesignTokens.textPrimary
                                font.family: DesignTokens.fontFamily
                                font.pixelSize: 14
                                font.weight: row.isCurrent ? Font.DemiBold : Font.Medium
                            }

                            FormatBadge {
                                compact: true
                                visible: row.isCue
                                text: "CUE"
                            }

                            IconGlyph {
                                visible: row.isOnline
                                name: "cloud"
                                size: 11
                                color: DesignTokens.accentLight
                            }
                        }

                        Text {
                            visible: root.compact
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: row.artist.length > 0 ? row.artist : qsTr("Unknown Artist")
                            elide: Text.ElideRight
                            color: DesignTokens.textTertiary
                            font.family: DesignTokens.fontFamily
                            font.pixelSize: 11
                        }
                    }

                    Text {
                        visible: !root.compact
                        Layout.preferredWidth: root.artistColumnWidth
                        text: row.artist.length > 0 ? row.artist : qsTr("Unknown Artist")
                        elide: Text.ElideRight
                        color: DesignTokens.textSecondary
                        font.family: DesignTokens.fontFamily
                        font.pixelSize: 12
                    }

                    Text {
                        visible: !root.compact
                        Layout.preferredWidth: root.albumColumnWidth
                        text: row.album
                        elide: Text.ElideRight
                        color: DesignTokens.textTertiary
                        font.family: DesignTokens.fontFamily
                        font.pixelSize: 12
                    }

                    Item {
                        Layout.preferredWidth: root.compact ? 64 : 68
                        implicitHeight: 22
                        FormatBadge {
                            anchors.verticalCenter: parent.verticalCenter
                            compact: true
                            text: row.formatBadge
                        }
                    }

                    Text {
                        Layout.preferredWidth: 44
                        horizontalAlignment: Text.AlignRight
                        text: root.controller.formatTime(row.durationMs)
                        color: DesignTokens.textTertiary
                        font.family: DesignTokens.fontFamily
                        font.pixelSize: 12
                        font.features: ({ "tnum": 1 })
                    }

                    // Quick inline action buttons (Favorite, Info)
                    RowLayout {
                        visible: !root.compact
                        Layout.preferredWidth: root.actionColumnWidth
                        spacing: 2

                        Rectangle {
                            implicitWidth: 26
                            implicitHeight: 26
                            radius: 8
                            color: favMa.containsMouse ? DesignTokens.surfacePressed : "transparent"
                            opacity: root.selectingTracks ? 0.28 : 1.0
                            scale: favMa.pressed ? 0.88 : (favMa.containsMouse ? 1.10 : 1.0)
                            Behavior on opacity { NumberAnimation { duration: 120 } }
                            Behavior on scale { NumberAnimation { duration: 140; easing.type: Easing.OutBack } }

                            IconGlyph {
                                anchors.centerIn: parent
                                name: row.isFavorite ? "heart_filled" : "heart"
                                size: 13
                                color: row.isFavorite
                                    ? DesignTokens.accent
                                    : (row.rowHovered ? DesignTokens.textSecondary : DesignTokens.textTertiary)
                            }
                            MouseArea {
                                id: favMa
                                anchors.fill: parent
                                enabled: !root.selectingTracks
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: root.lib.toggleTrackFavorite(root.trackModel.trackMapAt(row.index))
                            }
                        }

                        Rectangle {
                            implicitWidth: 26
                            implicitHeight: 26
                            radius: 8
                            color: infoMa.containsMouse ? DesignTokens.surfacePressed : "transparent"
                            opacity: root.selectingTracks ? 0.28 : (row.rowHovered ? 1.0 : 0.55)
                            Behavior on opacity { NumberAnimation { duration: 120 } }

                            IconGlyph {
                                anchors.centerIn: parent
                                name: "info"
                                size: 13
                                color: infoMa.containsMouse ? DesignTokens.textPrimary : DesignTokens.textTertiary
                            }
                            MouseArea {
                                id: infoMa
                                anchors.fill: parent
                                enabled: !root.selectingTracks
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: root.inspectTrack(root.trackModel.trackMapAt(row.index))
                            }
                        }
                    }
                }

                MouseArea {
                    id: rowMa
                    anchors.fill: parent
                    anchors.leftMargin: 86
                    anchors.rightMargin: root.actionColumnWidth + 8
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onDoubleClicked: if (!root.selectingTracks) root.lib.playFromTracksModel(row.index)
                    onClicked: if (root.selectingTracks && row.selectable) root.toggleTrackSelection(row.trackId)
                }

                MouseArea {
                    anchors.fill: parent
                    acceptedButtons: Qt.RightButton
                    onClicked: {
                        trackMenu.targetIndex = row.index
                        trackMenu.targetTrackId = row.trackId
                        trackMenu.targetTitle = row.title
                        trackMenu.targetIsFavorite = row.isFavorite
                        trackMenu.targetIsOnline = row.isOnline
                        trackMenu.popup()
                    }
                }
            }

            // Spatial Glass Empty Library Onboarding Card
            GlassPanel {
                id: emptyLibraryCard
                readonly property bool noSearchMatches: root.sectionKey === "tracks"
                    && root.lib.totalTrackCount > 0 && root.lib.searchQuery.length > 0
                anchors.centerIn: parent
                visible: root.trackModel.count === 0
                width: Math.min(parent.width - 64, 460)
                height: emptyCol.implicitHeight + 52
                radius: DesignTokens.radiusXl
                panelColor: DesignTokens.stageSurfaceBg
                borderColor: DesignTokens.hairlineBorder
                shadowEnabled: false

                ColumnLayout {
                    id: emptyCol
                    anchors.centerIn: parent
                    width: parent.width - 56
                    spacing: 12

                    Rectangle {
                        Layout.alignment: Qt.AlignHCenter
                        implicitWidth: 64
                        implicitHeight: 64
                        radius: 20
                        color: DesignTokens.accentSoft
                        border.width: 1
                        border.color: Qt.rgba(DesignTokens.accent.r, DesignTokens.accent.g, DesignTokens.accent.b, 0.28)
                        IconGlyph {
                            anchors.centerIn: parent
                            name: emptyLibraryCard.noSearchMatches ? "search" : root.sectionIcon
                            size: 28
                            color: DesignTokens.accent
                        }
                    }

                    Text {
                        Layout.fillWidth: true
                        horizontalAlignment: Text.AlignHCenter
                        text: emptyLibraryCard.noSearchMatches ? qsTr("No matching tracks")
                            : (root.sectionKey === "tracks" ? qsTr("Your Library is Empty") : qsTr("No Tracks Here Yet"))
                        color: DesignTokens.textPrimary
                        font.family: DesignTokens.fontFamily
                        font.pixelSize: 19
                        font.weight: Font.Bold
                    }

                    Text {
                        Layout.fillWidth: true
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.WordWrap
                        text: {
                            if (root.sectionKey === "recent") return qsTr("Tracks you play will appear here.")
                            if (emptyLibraryCard.noSearchMatches) return qsTr("Try another keyword in the search bar.")
                            return qsTr("Add your local music folders to index FLAC, ALAC, WAV, APE, CUE, DSD, and MP3 files, or drag files straight onto this window.")
                        }
                        color: DesignTokens.textSecondary
                        font.family: DesignTokens.fontFamily
                        font.pixelSize: 13
                        lineHeight: 1.45
                    }

                    RowLayout {
                        visible: !emptyLibraryCard.noSearchMatches && root.sectionKey !== "recent"
                        Layout.alignment: Qt.AlignHCenter
                        Layout.topMargin: 8
                        spacing: 10

                        VirelaButton {
                            primary: true
                            iconName: "folder"
                            text: qsTr("Add Music Folder")
                            onClicked: root.addFolderRequested()
                        }

                        VirelaButton {
                            iconName: "plus"
                            text: qsTr("Open Audio Files")
                            onClicked: root.openFilesRequested()
                        }
                    }
                }
            }
        }
    }

    // Spatial Glass Context Menu
    Menu {
        id: trackMenu
        property int targetIndex: -1
        property real targetTrackId: -1
        property string targetTitle: ""
        property bool targetIsFavorite: false
        property bool targetIsOnline: false
        readonly property bool canRemoveFromLibrary: root.sectionKey === "tracks"
            && !targetIsOnline && targetTrackId >= 0
        padding: 6

        background: GlassPanel {
            implicitWidth: 208
            radius: DesignTokens.radiusMd
            elevated: true
            shadowEnabled: true
        }

        StyledMenuItem {
            text: qsTr("Play Now")
            onTriggered: root.lib.playFromTracksModel(trackMenu.targetIndex)
        }
        StyledMenuItem {
            text: qsTr("Play Next")
            onTriggered: root.lib.playNextFromTracksModel(trackMenu.targetIndex)
        }
        StyledMenuItem {
            text: qsTr("Add to Queue")
            onTriggered: root.lib.enqueueFromTracksModel(trackMenu.targetIndex)
        }

        Menu {
            id: playlistSubMenu
            title: qsTr("Add to Playlist")
            enabled: root.lib.playlists.length > 0
            padding: 6

            background: GlassPanel {
                implicitWidth: 190
                radius: DesignTokens.radiusMd
                elevated: true
                shadowEnabled: true
            }

            Repeater {
                model: root.lib.playlists
                StyledMenuItem {
                    required property var modelData
                    text: modelData.name
                    onTriggered: root.lib.addTrackToPlaylist(modelData.id, trackMenu.targetTrackId)
                }
            }
        }

        StyledMenuItem {
            available: root.sectionKey === "playlist" && root.activePlaylistId >= 0
            text: qsTr("Remove from Playlist")
            onTriggered: root.lib.removeTrackFromPlaylist(root.activePlaylistId, trackMenu.targetIndex)
        }
        StyledMenuItem {
            text: trackMenu.targetIsFavorite ? qsTr("Remove from Favorites") : qsTr("Add to Favorites")
            onTriggered: root.lib.toggleTrackFavorite(root.trackModel.trackMapAt(trackMenu.targetIndex))
        }
        StyledMenuItem {
            text: qsTr("Track Technical Info")
            onTriggered: root.inspectTrack(root.trackModel.trackMapAt(trackMenu.targetIndex))
        }
        MenuItem {
            visible: trackMenu.canRemoveFromLibrary
            enabled: false
            padding: 0
            implicitHeight: trackMenu.canRemoveFromLibrary ? 9 : 0
            height: implicitHeight
            contentItem: Item {
                Rectangle {
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.leftMargin: 10
                    anchors.rightMargin: 10
                    height: 1
                    color: DesignTokens.hairlineBorder
                }
            }
            background: Item {}
        }
        StyledMenuItem {
            available: trackMenu.canRemoveFromLibrary
            destructive: true
            text: qsTr("Remove from Library")
            onTriggered: root.removeTracksRequested([trackMenu.targetTrackId], trackMenu.targetTitle, false)
        }
    }
}
