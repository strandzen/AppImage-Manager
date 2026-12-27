// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2024 AppImage Manager Contributors
import QtQuick
import QtQuick.Controls as Controls
import QtQuick.Layouts
import Qt.labs.platform as Platform
import org.kde.kirigami as Kirigami
import appimagemanager

Kirigami.Page {
    id: pageRoot

    property alias searchField: searchField
    // Whether the drop box is on screen (false on other pages, too); DashboardWindow shows
    // its window-wide drop highlight otherwise.
    readonly property bool dropBoxShown: dropBox.visible

    padding: 0

    // UpdateState (src/core/checkresults.h)
    readonly property int stateNotChecked: 0
    readonly property int stateUpToDate: 1
    readonly property int stateUpdateAvailable: 2
    readonly property int stateNoSource: 3
    readonly property int stateFailed: 4
    readonly property int statePinned: 6
    readonly property int stateReleaseOnly: 7

    // The summary on the right while nothing is selected (Settings → General → Overview).
    readonly property bool overviewShown: AppSettings.showOverview && listView.currentIndex < 0

    // A row's second line: the version and what is known about updates.
    function rowStatus(version, state, newVersion, olderCopyOf) {
        const withVersion = text => version ? i18nc("version · status", "%1 · %2", version, text) : text
        if (olderCopyOf)
            return withVersion(i18n("Older copy of %1", olderCopyOf))
        switch (state) {
        case stateUpdateAvailable:
            return version ? i18nc("old → new version", "%1 → %2", version, newVersion) : newVersion
        case stateReleaseOnly: return i18n("GitHub %1 · Release alerts only", newVersion)
        case stateUpToDate: return withVersion(i18n("Up to date"))
        case stateNoSource: return withVersion(i18n("No update source"))
        case statePinned:   return withVersion(i18nc("app is never updated", "Pinned"))
        case stateFailed:   return withVersion(i18n("Check failed"))
        default:            return version
        }
    }

    // The overview's status lines, also used to name the active status filter.
    function statusLabel(state, count) {
        switch (state) {
        case stateUpdateAvailable: return i18np("1 update available", "%1 updates available", count)
        case stateFailed:          return i18np("1 check failed", "%1 checks failed", count)
        case stateUpToDate:        return i18np("1 up to date", "%1 up to date", count)
        case stateNoSource:        return i18np("1 without an update source", "%1 without an update source", count)
        case stateReleaseOnly:     return i18np("1 release alert subscription", "%1 release alert subscriptions", count)
        case statePinned:          return i18np("1 pinned (never updated)", "%1 pinned (never updated)", count)
        default:                   return i18np("1 not checked yet", "%1 not checked yet", count)
        }
    }
    function statusFilterName(state) {
        switch (state) {
        case stateUpdateAvailable: return i18n("Updates available")
        case stateFailed:          return i18n("Check failed")
        case stateUpToDate:        return i18n("Up to date")
        case stateNoSource:        return i18n("No update source")
        case stateReleaseOnly:     return i18n("Release alerts only")
        case statePinned:          return i18nc("app is never updated", "Pinned")
        default:                   return i18n("Not checked yet")
        }
    }

    // Section headers follow the sort; updates get their own section on top.
    Binding {
        target: listModel
        property: "sectionMode"
        value: proxyModel.sortField === AppImageSortFilterModel.SortByCategory ? 1
             : proxyModel.sortField === AppImageSortFilterModel.SortByDate ? 2
             : proxyModel.sortField === AppImageSortFilterModel.SortByStatus ? 3 : 0
    }

    // ── Selected item snapshots ───────────────────────────────────────────────
    property var currentItem: ({})
    // Trails currentItem with a fade; drives all detail pane rendering
    property var displayedItem: ({})

    // Selects the AppImage at `path`, clearing the search; waits for the scan when it is not listed yet.
    property string pendingSelectPath: ""
    function selectPath(path) {
        searchField.text = ""
        const row = proxyModel.rowForPath(path)
        pendingSelectPath = row < 0 ? path : ""
        if (row >= 0) {
            listView.currentIndex = row
            listView.positionViewAtIndex(row, ListView.Contain)
        }
    }
    Connections {
        target: proxyModel
        enabled: pageRoot.pendingSelectPath !== ""
        function onRowsInserted() { pageRoot.selectPath(pageRoot.pendingSelectPath) }
        function onLayoutChanged() { pageRoot.selectPath(pageRoot.pendingSelectPath) }
    }

    function refreshCurrentItemAt(idx) {
        if (idx < 0) { currentItem = {}; return }
        currentItem = proxyModel.itemData(idx)
    }

    // Starts every available update. Uses the source model so rows hidden by the
    // search filter are updated too.
    function updateAll() {
        for (let row = 0; row < listModel.rowCount(); ++row) {
            const item = listModel.itemData(row)
            if (item.updateAvailable && !item.isUpdating)
                listModel.downloadUpdate(row)
        }
    }

    // Failed update checks: an inline message with Retry. Progress and the result are
    // the toast at the bottom of the window (UpdateCheckToast).
    Connections {
        target: listModel
        function onUpdateCheckFinished(updatesFound, networkFailures) {
            if (updatesFound < 0) {
                updateErrorMessage.text = i18n("The update check timed out. Check your network connection and try again.")
                updateErrorMessage.visible = true
            } else if (networkFailures > 0 && updatesFound === 0) {
                updateErrorMessage.text = i18n("Could not check for updates. Check your network connection and try again.")
                updateErrorMessage.visible = true
            }
        }
        function onCheckingUpdatesChanged() {
            if (listModel.checkingUpdates)
                updateErrorMessage.visible = false
        }
    }

    Connections {
        target: proxyModel
        function onDataChanged(topLeft, bottomRight, roles) {
            if (listView.currentIndex >= topLeft.row && listView.currentIndex <= bottomRight.row) {
                // Progress updates do not change source, sandbox or backup settings.
                if (roles.length === 1 && roles[0] === AppImageListModel.UpdateProgressRole) {
                    const index = proxyModel.index(listView.currentIndex, 0)
                    pageRoot.currentItem = Object.assign({}, pageRoot.currentItem,
                        { updateProgress: proxyModel.data(index, roles[0]) })
                } else {
                    pageRoot.refreshCurrentItemAt(listView.currentIndex)
                }
                // Data update (metadata loaded, update check etc.) — sync immediately, no animation
                pageRoot.displayedItem = pageRoot.currentItem
            }
        }
    }

    // Detail pane fade: fade out → swap content → fade in
    SequentialAnimation {
        id: detailTransition
        NumberAnimation {
            target: detailInner; property: "opacity"
            to: 0; duration: 80; easing.type: Easing.OutQuad
        }
        ScriptAction { script: { pageRoot.displayedItem = pageRoot.currentItem } }
        NumberAnimation {
            target: detailInner; property: "opacity"
            to: 1; duration: 150; easing.type: Easing.InQuad
        }
    }

    // ── BusyIndicator: scanning, no items yet ─────────────────────────
    Controls.BusyIndicator {
        anchors.centerIn: parent
        running: listModel.scanning && listView.count === 0 && proxyModel.filterText === ""
        visible: running
        z: 1
    }

    // ── Empty state: no apps installed ────────────────────────────────
    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Kirigami.Units.gridUnit * 2
        spacing: Kirigami.Units.largeSpacing
        visible: !listModel.scanning && listView.count === 0 && proxyModel.filterText === ""

        Kirigami.PlaceholderMessage {
            Layout.fillWidth: true
            Layout.fillHeight: true
            icon.name: "appimagemanager"
            text: i18n("No AppImages yet")
            explanation: i18n("Drop an AppImage here, or put one in %1.", AppSettings.applicationsPath)
            helpfulAction: Kirigami.Action {
                icon.name: "list-add"
                text: i18n("Install from File…")
                onTriggered: installFileDialog.open()
            }
        }

        Kirigami.InlineMessage {
            Layout.fillWidth: true
            visible: AppSettings.showDisclaimer
            type: Kirigami.MessageType.Warning
            text: i18n("AppImages are unverified executables. Only install from sources you trust.")
            showCloseButton: false
        }
    }

    // Drag handle for the list's width (leftPane.dragWidth / AppSettings.libraryListWidth).
    MouseArea {
        id: resizeHandle
        // Over the separator, not the list's scrollbar.
        x: leftPane.width - 1
        y: masterDetailRow.y
        height: masterDetailRow.height
        width: Kirigami.Units.smallSpacing + 2
        z: 10
        visible: masterDetailRow.visible && !leftPane.Layout.fillWidth
        cursorShape: Qt.SplitHCursor
        hoverEnabled: true
        property real startX: 0
        property real startWidth: 0
        onPressed: (mouse) => {
            startX = mapToItem(masterDetailRow, mouse.x, 0).x
            startWidth = leftPane.width
            leftPane.dragWidth = startWidth
        }
        onPositionChanged: (mouse) => {
            if (pressed)
                leftPane.dragWidth = startWidth + mapToItem(masterDetailRow, mouse.x, 0).x - startX
        }
        onReleased: {
            AppSettings.libraryListWidth = Math.round(leftPane.listWidth)
            leftPane.dragWidth = -1
        }
        onDoubleClicked: AppSettings.libraryListWidth = 0
        Controls.ToolTip.text: i18n("Drag to resize; double-click for the default width")
        Controls.ToolTip.visible: containsMouse && !pressed
        Controls.ToolTip.delay: Kirigami.Units.toolTipDelay * 3
    }

    // ── Populated state: master-detail ────────────────────────────────
    RowLayout {
        id: masterDetailRow
        anchors.fill: parent
        spacing: 0
        visible: listView.count > 0 || proxyModel.filterText !== ""

        // ── Left pane: master list ────────────────────────────────────
        // List pane: the View color set sets it apart from the details, like a sidebar.
        Rectangle {
            id: leftPane
            Layout.fillHeight: true
            // Fills the row while nothing is selected, unless the overview takes the right side.
            Layout.fillWidth: listView.currentIndex < 0 && !AppSettings.showOverview
            Layout.preferredWidth: listWidth
            Kirigami.Theme.colorSet: Kirigami.Theme.View
            Kirigami.Theme.inherit: false
            color: Kirigami.Theme.backgroundColor

            // Draggable width (the handle on the right edge); 0 in the settings = the default.
            readonly property real defaultWidth: Kirigami.Units.gridUnit * 16
            readonly property real minWidth: Kirigami.Units.gridUnit * 11
            readonly property real maxWidth: Math.max(minWidth, masterDetailRow.width - Kirigami.Units.gridUnit * 20)
            property real dragWidth: -1
            readonly property real listWidth: Math.min(maxWidth, Math.max(minWidth,
                dragWidth >= 0 ? dragWidth
                               : AppSettings.libraryListWidth > 0 ? AppSettings.libraryListWidth : defaultWidth))


            ColumnLayout {
                anchors.fill: parent
                spacing: 0

                RowLayout {
                    Layout.fillWidth: true
                    Layout.margins: Kirigami.Units.smallSpacing
                    spacing: Kirigami.Units.smallSpacing

                    Kirigami.SearchField {
                        id: searchField
                        Layout.fillWidth: true
                        placeholderText: i18n("Search")
                        onTextChanged: proxyModel.filterText = text
                    }

                    Controls.ToolButton {
                        id: sortButton
                        icon.name: "view-sort"
                        text: i18n("Sort")
                        display: Controls.AbstractButton.IconOnly
                        down: sortMenu.visible
                        onPressed: sortMenu.visible ? sortMenu.close() : sortMenu.popup(sortButton, 0, sortButton.height)
                        Controls.ToolTip.visible: hovered && !sortMenu.visible
                        Controls.ToolTip.text: text
                        Controls.ToolTip.delay: Kirigami.Units.toolTipDelay

                        Controls.Menu {
                            id: sortMenu
                            Controls.MenuItem {
                                text: i18n("By Name")
                                checkable: true; autoExclusive: true
                                checked: proxyModel.sortField === AppImageSortFilterModel.SortByName
                                onTriggered: proxyModel.sortField = AppImageSortFilterModel.SortByName
                            }
                            Controls.MenuItem {
                                text: i18n("By Size")
                                checkable: true; autoExclusive: true
                                checked: proxyModel.sortField === AppImageSortFilterModel.SortBySize
                                onTriggered: proxyModel.sortField = AppImageSortFilterModel.SortBySize
                            }
                            Controls.MenuItem {
                                text: i18n("By Category")
                                checkable: true; autoExclusive: true
                                checked: proxyModel.sortField === AppImageSortFilterModel.SortByCategory
                                onTriggered: proxyModel.sortField = AppImageSortFilterModel.SortByCategory
                            }
                            Controls.MenuItem {
                                text: i18n("By Date Added")
                                checkable: true; autoExclusive: true
                                checked: proxyModel.sortField === AppImageSortFilterModel.SortByDate
                                onTriggered: proxyModel.sortField = AppImageSortFilterModel.SortByDate
                            }
                            Controls.MenuItem {
                                text: i18n("By Status")
                                checkable: true; autoExclusive: true
                                checked: proxyModel.sortField === AppImageSortFilterModel.SortByStatus
                                onTriggered: proxyModel.sortField = AppImageSortFilterModel.SortByStatus
                            }
                        }
                    }
                }

                // Active status filter (from the overview), dimmed, with a clear button
                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.smallSpacing
                    visible: proxyModel.statusFilter >= 0
                    spacing: Kirigami.Units.smallSpacing

                    Controls.Label {
                        Layout.fillWidth: true
                        text: pageRoot.statusFilterName(proxyModel.statusFilter)
                        color: Kirigami.Theme.disabledTextColor
                        elide: Text.ElideRight
                    }
                    Controls.ToolButton {
                        icon.name: "dialog-close"
                        text: i18n("Show All")
                        display: Controls.AbstractButton.IconOnly
                        onClicked: proxyModel.statusFilter = -1
                        Controls.ToolTip.visible: hovered
                        Controls.ToolTip.text: text
                        Controls.ToolTip.delay: Kirigami.Units.toolTipDelay
                    }
                }

                Controls.ProgressBar {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 2
                    indeterminate: true
                    visible: listModel.scanning || listModel.checkingUpdates
                    padding: 0
                }

                Kirigami.InlineMessage {
                    Layout.fillWidth: true
                    Layout.margins: Kirigami.Units.smallSpacing
                    id: updateErrorMessage
                    visible: false
                    type: Kirigami.MessageType.Error
                    showCloseButton: true
                    actions: Kirigami.Action {
                        icon.name: "view-refresh"
                        text: i18n("Retry")
                        onTriggered: listModel.checkForUpdates()
                    }
                }

                Item {
                    Layout.fillWidth: true
                    Layout.fillHeight: true

                    // The desktop ScrollView reserves room for the scrollbar beside the rows (no overlap)
                    // and adds Kirigami.WheelHandler for desktop-speed wheel scrolling.
                    Controls.ScrollView {
                        anchors.fill: parent

                        ListView {
                            id: listView
                            model: proxyModel
                            clip: true
                            currentIndex: -1

                            onCurrentIndexChanged: {
                                pageRoot.refreshCurrentItemAt(currentIndex)
                                if (currentIndex >= 0)
                                    proxyModel.checkSignature(currentIndex)
                                if (currentIndex >= 0) {
                                    detailTransition.restart()
                                } else {
                                    detailTransition.stop()
                                    detailInner.opacity = 1.0
                                    pageRoot.displayedItem = {}
                                }
                            }

                            // listSection follows listModel.sectionMode; empty = no header.
                            section.property: "listSection"
                            section.delegate: Kirigami.ListSectionHeader {
                                required property string section
                                width: ListView.view.width
                                text: section
                                visible: section !== ""
                                height: visible ? implicitHeight : 0
                            }

                            TapHandler {
                                onTapped: (eventPoint) => {
                                    const hit = listView.itemAt(
                                        eventPoint.position.x,
                                        eventPoint.position.y + listView.contentY)
                                    if (!hit)
                                        listView.currentIndex = -1
                                }
                            }

                            delegate: Controls.ItemDelegate {
                                id: delegateRoot
                                width: listView.width
                                highlighted: ListView.isCurrentItem
                                // Same geometry for every row (the style gives the last row a larger bottom inset).
                                topInset: 0
                                bottomInset: 0
                                leftInset: Kirigami.Units.smallSpacing
                                rightInset: Kirigami.Units.smallSpacing
                                verticalPadding: Kirigami.Units.smallSpacing
                                horizontalPadding: Kirigami.Units.largeSpacing

                                // Why a check failed, on hover.
                                Controls.ToolTip {
                                    visible: parent.hovered && model.updateState === pageRoot.stateFailed
                                             && model.updateReason !== ""
                                    delay: Kirigami.Units.toolTipDelay
                                    text: model.updateReason
                                    contentItem: Controls.Label {
                                        text: model.updateReason
                                        textFormat: Text.PlainText
                                        wrapMode: Text.Wrap
                                    }
                                }

                                contentItem: RowLayout {
                                    spacing: Kirigami.Units.largeSpacing

                                    Kirigami.Icon {
                                        source: model.iconSource
                                        fallback: "application-x-executable"
                                        selected: delegateRoot.highlighted
                                        implicitWidth: Kirigami.Units.iconSizes.medium
                                        implicitHeight: Kirigami.Units.iconSizes.medium
                                    }

                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        spacing: 0

                                        Controls.Label {
                                            Layout.fillWidth: true
                                            text: model.displayName
                                            elide: Text.ElideRight
                                            color: delegateRoot.highlighted ? Kirigami.Theme.highlightedTextColor
                                                                            : Kirigami.Theme.textColor
                                        }

                                        // Version and update state. An update is in the positive color
                                        // (and spelled out, not only colored); the rest is dimmed.
                                        RowLayout {
                                            Layout.fillWidth: true
                                            spacing: Kirigami.Units.smallSpacing
                                            visible: !model.isUpdating

                                            readonly property bool hasUpdate: model.updateState === pageRoot.stateUpdateAvailable
                                                                              && model.olderCopyOf === ""

                                            Kirigami.Icon {
                                                visible: model.updateState === pageRoot.stateFailed && model.olderCopyOf === ""
                                                source: "dialog-warning"
                                                implicitWidth: Kirigami.Units.iconSizes.small
                                                implicitHeight: Kirigami.Units.iconSizes.small
                                            }
                                            Controls.Label {
                                                Layout.fillWidth: true
                                                textFormat: Text.PlainText
                                                text: pageRoot.rowStatus(model.version, model.updateState,
                                                                         model.updateVersion, model.olderCopyOf)
                                                elide: Text.ElideRight
                                                font: Kirigami.Theme.smallFont
                                                color: delegateRoot.highlighted ? Kirigami.Theme.highlightedTextColor
                                                     : parent.hasUpdate ? Kirigami.Theme.positiveTextColor
                                                     : Kirigami.Theme.disabledTextColor
                                                opacity: !delegateRoot.highlighted && (model.updateState === pageRoot.stateNoSource
                                                                                         || model.updateState === pageRoot.statePinned)
                                                         ? 0.7 : 1
                                            }
                                        }

                                        // Download progress while updating
                                        Controls.ProgressBar {
                                            Layout.fillWidth: true
                                            Layout.topMargin: Kirigami.Units.smallSpacing
                                            visible: model.isUpdating
                                            from: 0; to: 100
                                            value: model.updateProgress
                                        }
                                    }

                                    Controls.BusyIndicator {
                                        implicitWidth:  Kirigami.Units.iconSizes.small
                                        implicitHeight: Kirigami.Units.iconSizes.small
                                        running: !model.metadataLoaded
                                        visible: running
                                    }
                                }
                                onClicked: listView.currentIndex = index
                            }
                        }
                    }

                    Kirigami.PlaceholderMessage {
                        anchors.centerIn: parent
                        width: parent.width - Kirigami.Units.gridUnit * 2
                        visible: listView.count === 0 && !listModel.scanning && proxyModel.filterText !== ""
                        icon.name: "edit-find"
                        text: i18n("No results for \"%1\"", proxyModel.filterText)
                    }
                }

            }
        }

        Kirigami.Separator {
            Layout.fillHeight: true
            visible: rightPane.visible || overviewPane.visible
        }

        // ── Right pane while nothing is selected: the overview ────────
        Controls.ScrollView {
            id: overviewPane
            visible: pageRoot.overviewShown
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            Controls.ScrollBar.horizontal.policy: Controls.ScrollBar.AlwaysOff

            ColumnLayout {
                id: overview
                // Centered in the pane; the margin stays when the pane is narrow.
                x: Math.max(Kirigami.Units.gridUnit * 1.5, (overviewPane.availableWidth - width) / 2)
                width: Math.min(overviewPane.availableWidth - Kirigami.Units.gridUnit * 3, Kirigami.Units.gridUnit * 30)
                spacing: Kirigami.Units.largeSpacing

                readonly property int total: listModel.updateCount + listModel.upToDateCount + listModel.failedCount
                                             + listModel.notCheckedCount + listModel.noSourceCount
                                             + listModel.releaseOnlyCount + listModel.pinnedCount

                Item { implicitHeight: Kirigami.Units.largeSpacing }

                ColumnLayout {
                    spacing: 0
                    Kirigami.Heading {
                        level: 1
                        text: i18np("1 AppImage", "%1 AppImages", overview.total)
                    }
                    Controls.Label {
                        text: i18nc("total size of all AppImages", "%1 in total", listModel.totalSizeText)
                        color: Kirigami.Theme.disabledTextColor
                    }
                }

                Kirigami.ListSectionHeader {
                    Layout.fillWidth: true
                    Layout.topMargin: Kirigami.Units.largeSpacing
                    text: i18n("Updates")
                    leftPadding: 0
                }

                // One line per state that occurs; a click shows only those AppImages.
                Repeater {
                    model: [
                        { state: pageRoot.stateUpdateAvailable, count: listModel.updateCount,     icon: "system-software-update" },
                        { state: pageRoot.stateFailed,          count: listModel.failedCount,     icon: "dialog-warning" },
                        { state: pageRoot.stateUpToDate,        count: listModel.upToDateCount,   icon: "checkmark" },
                        { state: pageRoot.stateNotChecked,      count: listModel.notCheckedCount, icon: "dialog-question" },
                        { state: pageRoot.stateNoSource,        count: listModel.noSourceCount,   icon: "action-unavailable-symbolic" },
                        { state: pageRoot.stateReleaseOnly,     count: listModel.releaseOnlyCount, icon: "notifications" },
                        { state: pageRoot.statePinned,          count: listModel.pinnedCount,     icon: "pin" },
                    ].filter(entry => entry.count > 0)

                    delegate: Controls.ItemDelegate {
                        required property var modelData
                        Layout.fillWidth: true
                        icon.name: modelData.icon
                        text: pageRoot.statusLabel(modelData.state, modelData.count)
                        highlighted: proxyModel.statusFilter === modelData.state
                        onClicked: proxyModel.statusFilter = highlighted ? -1 : modelData.state
                        Controls.ToolTip.text: i18n("Show only these in the list")
                        Controls.ToolTip.visible: hovered
                        Controls.ToolTip.delay: Kirigami.Units.toolTipDelay
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    spacing: Kirigami.Units.smallSpacing

                    Controls.Label {
                        Layout.fillWidth: true
                        text: listModel.lastCheckTime !== "" ? i18n("Last checked %1", listModel.lastCheckTime)
                                                             : i18n("Not checked yet")
                        color: Kirigami.Theme.disabledTextColor
                        elide: Text.ElideRight
                    }
                    Controls.Button {
                        icon.name: "view-refresh"
                        text: i18n("Check Now")
                        enabled: !listModel.checkingUpdates
                        onClicked: listModel.checkForUpdates()
                    }
                    Controls.Button {
                        icon.name: "system-software-update"
                        text: i18n("Update All")
                        visible: listModel.updateCount > 0
                        onClicked: pageRoot.updateAll()
                    }
                }

                Controls.Label {
                    Layout.fillWidth: true
                    Layout.topMargin: Kirigami.Units.largeSpacing
                    text: i18n("Select an AppImage to see its details.")
                    color: Kirigami.Theme.disabledTextColor
                    font: Kirigami.Theme.smallFont
                    wrapMode: Text.WordWrap
                }

                // Drop box: as wide as the overview, three quarters as tall (never under 6 rows).
                Rectangle {
                    id: dropBox
                    Layout.fillWidth: true
                    Layout.topMargin: Kirigami.Units.largeSpacing
                    // From the pane's full width, not the box's own: that one shrinks when the
                    // overview's scrollbar appears, the box gets shorter, the scrollbar goes, the box
                    // grows again... an endless layout loop that froze the app at launch (Union style).
                    Layout.preferredHeight: Math.max(Kirigami.Units.gridUnit * 6,
                        Math.min(overviewPane.width - Kirigami.Units.gridUnit * 3, Kirigami.Units.gridUnit * 30) * 0.75)
                    visible: AppSettings.showInstallBox
                    radius: Kirigami.Units.cornerRadius
                    color: "transparent"
                    border.width: 1
                    border.color: globalDropArea.containsDrag
                        ? Kirigami.Theme.highlightColor
                        : Kirigami.ColorUtils.linearInterpolation(Kirigami.Theme.backgroundColor,
                                                                  Kirigami.Theme.textColor, 0.2)

                    // Tint while an AppImage is dragged over the window (the window's DropArea
                    // takes the drop).
                    Rectangle {
                        anchors.fill: parent
                        radius: parent.radius
                        color: Kirigami.Theme.highlightColor
                        opacity: globalDropArea.containsDrag ? 0.1 : 0
                        Behavior on opacity { NumberAnimation { duration: Kirigami.Units.shortDuration } }
                    }

                    ColumnLayout {
                        anchors.centerIn: parent
                        spacing: Kirigami.Units.smallSpacing
                        opacity: globalDropArea.containsDrag ? 1.0 : 0.6
                        Behavior on opacity { NumberAnimation { duration: Kirigami.Units.shortDuration } }

                        Kirigami.Icon {
                            source: "list-add"
                            implicitWidth:  Kirigami.Units.iconSizes.medium
                            implicitHeight: Kirigami.Units.iconSizes.medium
                            Layout.alignment: Qt.AlignHCenter
                        }
                        Controls.Label {
                            text: i18n("Drop an AppImage to install it")
                            Layout.alignment: Qt.AlignHCenter
                            font: Kirigami.Theme.smallFont
                        }
                    }
                }

                Kirigami.InlineMessage {
                    Layout.fillWidth: true
                    visible: AppSettings.showInstallBox && AppSettings.showDisclaimer
                    type: Kirigami.MessageType.Warning
                    text: i18n("AppImages are unverified executables. Only install from sources you trust.")
                    showCloseButton: false
                }
            }
        }

        // ── Right pane: detail view ───────────────────────────────────
        Controls.ScrollView {
            id: rightPane
            visible: listView.currentIndex >= 0
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            Controls.ScrollBar.horizontal.policy: Controls.ScrollBar.AlwaysOff

            ColumnLayout {
                id: detailInner
                // Centered in the pane; the margin stays when the pane is narrow.
                x: Math.max(Kirigami.Units.gridUnit * 1.5, (rightPane.availableWidth - width) / 2)
                // Capped so description lines stay readable on wide windows.
                width: Math.min(rightPane.availableWidth - Kirigami.Units.gridUnit * 3, Kirigami.Units.gridUnit * 38)
                spacing: Kirigami.Units.largeSpacing

                readonly property var item: pageRoot.displayedItem
                readonly property bool loaded: item.metadataLoaded ?? false

                Item { implicitHeight: Kirigami.Units.largeSpacing }

                Controls.BusyIndicator {
                    Layout.alignment: Qt.AlignHCenter
                    Layout.topMargin: Kirigami.Units.gridUnit * 3
                    running: !detailInner.loaded
                    visible: running
                }

                // Icon, name, developer · website
                RowLayout {
                    Layout.fillWidth: true
                    spacing: Kirigami.Units.largeSpacing
                    visible: detailInner.loaded

                    Kirigami.Icon {
                        source: detailInner.item.iconSource ?? "application-x-executable"
                        fallback: "application-x-executable"
                        implicitWidth: Kirigami.Units.iconSizes.huge
                        implicitHeight: Kirigami.Units.iconSizes.huge
                    }

                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: Kirigami.Units.smallSpacing

                        Kirigami.Heading {
                            Layout.fillWidth: true
                            text: detailInner.item.displayName ?? ""
                            level: 1
                            elide: Text.ElideRight
                        }

                        Controls.Label {
                            readonly property string developer: detailInner.item.developerName ?? ""
                            readonly property string homepage: detailInner.item.homepage ?? ""
                            readonly property string host: {
                                const m = homepage.match(/^https?:\/\/([^/]+)/)
                                return m ? m[1] : homepage
                            }
                            Layout.fillWidth: true
                            visible: developer !== "" || host !== ""
                            text: {
                                const link = host !== "" ? "<a href=\"" + homepage + "\">" + host + "</a>" : ""
                                return [developer, link].filter(s => s !== "").join(" · ")
                            }
                            textFormat: Text.StyledText
                            color: Kirigami.Theme.disabledTextColor
                            elide: Text.ElideRight
                            onLinkActivated: (link) => Qt.openUrlExternally(link)
                            HoverHandler { cursorShape: parent.hoveredLink ? Qt.PointingHandCursor : Qt.ArrowCursor }
                        }
                    }
                }

                // Actions: Launch, Update to X (or progress), overflow menu
                RowLayout {
                    Layout.fillWidth: true
                    spacing: Kirigami.Units.smallSpacing
                    visible: detailInner.loaded

                    readonly property bool updating: detailInner.item.isUpdating ?? false

                    Controls.Button {
                        text: i18n("Launch")
                        icon.name: "media-playback-start"
                        onClicked: proxyModel.requestLaunch(listView.currentIndex)
                    }

                    Controls.Button {
                        visible: (detailInner.item.updateAvailable ?? false) && !parent.updating
                        text: i18n("Update to %1", detailInner.item.updateVersion ?? "")
                        icon.name: "system-software-update"
                        onClicked: proxyModel.downloadUpdate(listView.currentIndex)
                    }

                    Controls.ProgressBar {
                        visible: parent.updating
                        Layout.preferredWidth: Kirigami.Units.gridUnit * 8
                        from: 0; to: 100
                        value: detailInner.item.updateProgress ?? 0
                        Controls.ToolTip.text: i18n("Updating to %1…", detailInner.item.updateVersion ?? "")
                        Controls.ToolTip.visible: updateProgressHover.hovered
                        HoverHandler { id: updateProgressHover }
                    }

                    Item { Layout.fillWidth: true }

                    Controls.ToolButton {
                        id: moreButton
                        icon.name: "overflow-menu"
                        text: i18n("More")
                        display: Controls.AbstractButton.IconOnly
                        down: moreMenu.visible
                        onPressed: moreMenu.visible ? moreMenu.close() : moreMenu.popup(moreButton, 0, moreButton.height)
                        Controls.ToolTip.visible: hovered && !moreMenu.visible
                        Controls.ToolTip.text: text
                        Controls.ToolTip.delay: Kirigami.Units.toolTipDelay

                        Controls.Menu {
                            id: moreMenu

                            Controls.MenuItem {
                                icon.name: "quickview"
                                text: i18n("Show in App Menu")
                                checkable: true
                                checked: detailInner.item.hasDesktopLink ?? false
                                onTriggered: {
                                    proxyModel.toggleDesktopLink(listView.currentIndex, checked)
                                    showPassiveNotification(checked
                                        ? i18n("Added %1 to the app menu", detailInner.item.displayName ?? "")
                                        : i18n("Removed %1 from the app menu", detailInner.item.displayName ?? ""))
                                }
                            }
                            Controls.MenuItem {
                                icon.name: "documentation"
                                text: i18n("Release Notes…")
                                // GitHub, Codeberg, Forgejo and Gitea sources have them.
                                visible: (detailInner.item.updateSourceUrl ?? "") !== ""
                                height: visible ? implicitHeight : 0
                                onTriggered: releaseNotesDialog.openFor(listView.currentIndex, detailInner.item)
                            }
                            Controls.MenuItem {
                                icon.name: "pin"
                                text: i18n("Don't Update")
                                checkable: true
                                checked: detailInner.item.pinned ?? false
                                enabled: !(detailInner.item.isUpdating ?? false)
                                onTriggered: {
                                    proxyModel.setPinned(listView.currentIndex, checked)
                                    showPassiveNotification(checked
                                        ? i18n("%1 won't be checked for updates.", detailInner.item.displayName ?? "")
                                        : i18n("%1 is checked for updates again.", detailInner.item.displayName ?? ""))
                                }
                            }
                            Controls.MenuItem {
                                icon.name: "configure"
                                text: i18n("Update Source…")
                                onTriggered: updateSourceDialog.openFor(listView.currentIndex,
                                                                        detailInner.item.displayName ?? "")
                            }
                            Controls.MenuItem {
                                icon.name: "folder-stash-symbolic"
                                text: i18n("Keep Settings in “Applications”")
                                checkable: true
                                // A sandboxed app always keeps its settings there.
                                enabled: !(detailInner.item.sandboxed ?? false)
                                checked: (detailInner.item.configFolder ?? "") !== ""
                                // The dialog decides; the check follows the saved state.
                                onTriggered: {
                                    checked = Qt.binding(() => (detailInner.item.configFolder ?? "") !== "")
                                    configFolderDialog.openFor(listView.currentIndex, detailInner.item.displayName ?? "")
                                }
                            }
                            Controls.MenuItem {
                                icon.name: "security-high"
                                text: i18n("Sandbox…")
                                onTriggered: sandboxDialog.openFor(listView.currentIndex,
                                                                   detailInner.item.displayName ?? "")
                            }
                            Controls.MenuItem {
                                icon.name: "code-context"
                                text: i18n("Environment Variables…")
                                onTriggered: environmentDialog.openFor(listView.currentIndex,
                                                                       detailInner.item.displayName ?? "")
                            }
                            Controls.MenuItem {
                                icon.name: "edit-undo"
                                visible: detailInner.item.hasPrevious ?? false
                                height: visible ? implicitHeight : 0
                                text: (detailInner.item.previousVersion ?? "") !== ""
                                      ? i18n("Restore Previous Version (%1)", detailInner.item.previousVersion)
                                      : i18n("Restore Previous Version")
                                onTriggered: {
                                    const name = detailInner.item.displayName ?? ""
                                    if (proxyModel.restorePrevious(listView.currentIndex))
                                        showPassiveNotification(i18n("Restored the previous version of %1.", name))
                                }
                            }
                            Controls.MenuSeparator {}
                            Controls.MenuItem {
                                icon.name: "edit-delete"
                                text: i18n("Remove…")
                                onTriggered: proxyModel.requestRemoveAt(listView.currentIndex)
                            }
                        }
                    }
                }

                // ── About ─────────────────────────────────────────────
                Kirigami.ListSectionHeader {
                    Layout.fillWidth: true
                    Layout.topMargin: Kirigami.Units.largeSpacing
                    visible: description.visible
                    text: i18n("About")
                    leftPadding: 0
                }

                Controls.Label {
                    id: description
                    Layout.fillWidth: true
                    visible: detailInner.loaded && text !== ""
                    text: detailInner.item.description ?? ""
                    wrapMode: Text.WordWrap
                    textFormat: Text.StyledText
                    lineHeight: 1.15
                }

                // ── Details ───────────────────────────────────────────
                Kirigami.ListSectionHeader {
                    Layout.fillWidth: true
                    Layout.topMargin: Kirigami.Units.largeSpacing
                    visible: detailInner.loaded
                    text: i18n("Details")
                    leftPadding: 0
                }

                GridLayout {
                    id: detailsGrid
                    Layout.fillWidth: true
                    visible: detailInner.loaded
                    columns: 2
                    columnSpacing: Kirigami.Units.largeSpacing
                    rowSpacing: Kirigami.Units.smallSpacing

                    readonly property var item: detailInner.item
                    readonly property var topRows: [
                        [i18n("Version"), item.version || i18n("Unknown")],
                        [i18n("Size"), item.formattedSize ?? ""],
                        [i18n("Category"), item.categoryLabel ?? ""],
                        [i18n("Added"), item.addedDate ? Qt.formatDate(item.addedDate, "d MMM yyyy") : ""],
                    ]
                    readonly property var bottomRows: {
                        const env = item.environment ?? []
                        const home = Platform.StandardPaths.writableLocation(Platform.StandardPaths.HomeLocation).toString().replace("file://", "")
                        const path = item.filePath ?? ""
                        const settings = item.configFolder ?? ""
                        return [
                            [i18n("Environment"), env.length > 0 ? env.join("\n") : i18n("Default")],
                            [i18n("Sandbox"), !item.sandboxed ? i18n("Off")
                                              : item.sandboxNetwork === false ? i18nc("sandbox state", "On · no network") : i18n("On")],
                            [i18n("Settings"), settings !== "" ? (settings.startsWith(home) ? "~" + settings.slice(home.length) : settings)
                                                               : i18n("In ~/.config")],
                            [i18n("File"), path.startsWith(home) ? "~" + path.slice(home.length) : path],
                        ]
                    }
                    // The Updates row's second line: what the last check said.
                    readonly property string updateStatus: {
                        const checked = listModel.lastCheckTime
                        if (item.isUpdating)
                            return i18n("Updating to %1…", item.updateVersion ?? "")
                        switch (item.updateState) {
                        case pageRoot.stateUpdateAvailable: return i18n("Version %1 is available", item.updateVersion ?? "")
                        case pageRoot.stateReleaseOnly:
                            return i18n("GitHub %1 · Release alerts only", item.updateVersion ?? "")
                        case pageRoot.stateUpToDate:
                            return checked !== "" ? i18n("Up to date · checked %1", checked) : i18n("Up to date")
                        case pageRoot.stateFailed:
                            return item.updateReason ? i18n("Check failed: %1", item.updateReason) : i18n("Check failed")
                        case pageRoot.stateNoSource:
                            return i18n("The AppImage does not say where its updates come from.")
                        case pageRoot.statePinned:
                            return i18n("Pinned: never checked or updated (⋯ → Don't Update)")
                        default: return i18n("Not checked yet")
                        }
                    }

                    component DetailKey: Controls.Label {
                        Layout.alignment: Qt.AlignTop | Qt.AlignRight
                        color: Kirigami.Theme.disabledTextColor
                    }

                    Repeater {
                        model: detailsGrid.topRows.length * 2
                        Controls.Label {
                            required property int index
                            readonly property var row: detailsGrid.topRows[Math.floor(index / 2)]
                            readonly property bool isKey: index % 2 === 0
                            Layout.alignment: Qt.AlignTop | (isKey ? Qt.AlignRight : Qt.AlignLeft)
                            Layout.fillWidth: !isKey
                            textFormat: Text.PlainText
                            text: isKey ? row[0] : row[1]
                            color: isKey ? Kirigami.Theme.disabledTextColor : Kirigami.Theme.textColor
                            wrapMode: isKey ? Text.NoWrap : Text.Wrap
                        }
                    }

                    DetailKey { text: i18n("Updates") }
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 0
                        // GitHub / Codeberg / Forgejo: the label links to the repository.
                        Controls.Label {
                            Layout.fillWidth: true
                            visible: text !== "" && (detailsGrid.item.updateSourceUrl ?? "") === ""
                            text: detailsGrid.item.updateSourceLabel ?? ""
                            wrapMode: Text.Wrap
                        }
                        Kirigami.UrlButton {
                            visible: (detailsGrid.item.updateSourceUrl ?? "") !== ""
                            url: detailsGrid.item.updateSourceUrl ?? ""
                            text: detailsGrid.item.updateSourceLabel ?? ""
                            horizontalAlignment: Text.AlignLeft
                        }
                        Controls.Label {
                            Layout.fillWidth: true
                            textFormat: Text.PlainText
                            text: detailsGrid.updateStatus
                            wrapMode: Text.Wrap
                            color: detailsGrid.item.updateState === pageRoot.stateUpdateAvailable
                                   ? Kirigami.Theme.positiveTextColor
                                   : detailsGrid.item.updateState === pageRoot.stateFailed
                                   ? Kirigami.Theme.neutralTextColor
                                   : (detailsGrid.item.updateSourceLabel ?? "") !== "" ? Kirigami.Theme.disabledTextColor
                                                                                      : Kirigami.Theme.textColor
                        }
                        Kirigami.UrlButton {
                            visible: (detailsGrid.item.releasePage ?? "") !== ""
                            url: detailsGrid.item.releasePage ?? ""
                            text: i18n("View Release")
                        }
                        Kirigami.LinkButton {
                            visible: detailsGrid.item.updateState === pageRoot.stateNoSource
                            text: i18n("Set Update Source…")
                            onClicked: updateSourceDialog.openFor(listView.currentIndex, detailsGrid.item.displayName ?? "")
                        }
                    }

                    DetailKey { text: i18n("App menu") }
                    Controls.Label {
                        Layout.fillWidth: true
                        text: detailsGrid.item.hasDesktopLink ? i18n("Shown") : i18n("Not shown")
                    }

                    // The embedded signature, checked in the background when the app is selected.
                    DetailKey { text: i18n("Signature") }
                    Controls.Label {
                        readonly property int sigState: detailsGrid.item.signatureState ?? -1
                        readonly property string key: detailsGrid.item.signatureKey ?? ""
                        Layout.fillWidth: true
                        wrapMode: Text.Wrap
                        text: {
                            switch (sigState) {
                            case 1: return i18n("Signed · key %1", key.slice(-16).replace(/(.{4})(?!$)/g, "$1 "))
                            case 2: return i18n("Does not match its signature: the file was changed after it was signed")
                            case 3: return i18n("Not signed")
                            case 4: return i18n("Signed, not checked (gpg is not installed)")
                            case 0: return i18n("Signed, but it could not be checked")
                            default: return i18n("Checking…")
                            }
                        }
                        color: sigState === 2 ? Kirigami.Theme.negativeTextColor
                             : sigState === 1 ? Kirigami.Theme.positiveTextColor
                             : Kirigami.Theme.disabledTextColor
                        Controls.ToolTip.visible: sigState === 1 && sigHover.hovered
                        Controls.ToolTip.text: i18n("Key fingerprint: %1", key)
                        HoverHandler { id: sigHover }
                    }

                    Repeater {
                        model: detailsGrid.bottomRows.length * 2
                        Controls.Label {
                            required property int index
                            readonly property var row: detailsGrid.bottomRows[Math.floor(index / 2)]
                            readonly property bool isKey: index % 2 === 0
                            Layout.alignment: Qt.AlignTop | (isKey ? Qt.AlignRight : Qt.AlignLeft)
                            Layout.fillWidth: !isKey
                            text: isKey ? row[0] : row[1]
                            color: isKey ? Kirigami.Theme.disabledTextColor : Kirigami.Theme.textColor
                            wrapMode: isKey ? Text.NoWrap : Text.Wrap
                            font.family: !isKey && index === 1 && (detailsGrid.item.environment ?? []).length > 0
                                         ? "monospace" : Kirigami.Theme.defaultFont.family
                        }
                    }
                }

                Item { implicitHeight: Kirigami.Units.gridUnit }
            }
        }
    }

    ReleaseNotesDialog {
        id: releaseNotesDialog
    }

    SandboxDialog {
        id: sandboxDialog
        onSaved: (enabled) => showPassiveNotification(enabled
            ? i18n("Sandbox on. It applies the next time the app starts.")
            : i18n("Sandbox off. It applies the next time the app starts."))
    }

    ConfigFolderDialog {
        id: configFolderDialog
        onSaved: (enabled) => showPassiveNotification(enabled
            ? i18n("Settings are kept in Applications from the next start.")
            : i18n("Settings are kept in ~/.config from the next start."))
    }

    EnvironmentDialog {
        id: environmentDialog
        onSaved: showPassiveNotification(i18n("Environment saved. It applies the next time the app starts."))
    }

    UpdateSourceDialog {
        id: updateSourceDialog
        onSaved: (cleared) => showPassiveNotification(cleared
            ? i18n("Using the built-in update source. Check for updates to look for a new version.")
            : i18n("Update source saved. Check for updates to look for a new version."))
    }

    // ── Keyboard shortcuts (only while this page is shown) ────────────────
    Shortcut {
        sequence: "Return"
        enabled: pageRoot.visible && listView.currentIndex >= 0
        onActivated: proxyModel.requestLaunch(listView.currentIndex)
    }
    Shortcut {
        sequence: "Delete"
        enabled: pageRoot.visible && listView.currentIndex >= 0
        onActivated: proxyModel.requestRemoveAt(listView.currentIndex)
    }
    Shortcut {
        sequence: "Escape"
        enabled: pageRoot.visible && searchField.text !== ""
        onActivated: { searchField.text = ""; proxyModel.filterText = "" }
    }
    Shortcut {
        sequence: "Escape"
        enabled: pageRoot.visible && searchField.text === "" && listView.currentIndex >= 0
        onActivated: listView.currentIndex = -1
    }
}
