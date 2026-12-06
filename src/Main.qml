import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

ApplicationWindow {
    id: win
    width: 1080
    height: 720
    minimumWidth: 760
    minimumHeight: 520
    visible: true
    title: "Omadrive"
    color: theme.background

    Material.theme: theme.light ? Material.Light : Material.Dark
    Material.accent: theme.accent
    Material.background: theme.background
    Material.foreground: theme.foreground

    onActiveChanged: backend.windowActive = win.active

    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    readonly property color surfaceColor: theme.colors.lighter_background || (theme.light ? Qt.darker(theme.background, 1.04) : Qt.lighter(theme.background, 1.35))
    readonly property color borderColor: theme.colors.selection || (theme.light ? Qt.darker(theme.background, 1.18) : Qt.lighter(theme.background, 1.8))
    readonly property color mutedColor: theme.colors.muted || theme.colors.dark_foreground || Qt.alpha(theme.foreground, 0.62)
    readonly property color okColor: theme.colors.green || "#9ece6a"
    readonly property color warnColor: theme.colors.yellow || "#e0af68"
    readonly property color errColor: theme.colors.red || "#f7768e"
    readonly property color cloudColor: theme.colors.cyan || theme.colors.blue || "#7aa2f7"

    // 0: Welcome (not configured and no tasks), 1: No task selected, 2: Task detail
    readonly property int detailMode: (!backend.configured && backend.tasks.length === 0) ? 0
                                    : (backend.selectedTaskIndex < 0 ? 1 : 2)
    // 0: Files tab, 1: Activity tab
    property int detailTab: 0

    readonly property bool typing: connectDialog.opened || taskDialog.opened || removeDialog.opened

    function statusColor(status) {
        if (status === "synced") return win.okColor
        if (status === "syncing") return theme.accent
        if (status === "conflict") return win.warnColor
        if (status === "error") return win.errColor
        return win.mutedColor
    }

    function statusLabel(status) {
        if (status === "synced") return qsTr("Synced")
        if (status === "syncing") return qsTr("Syncing")
        if (status === "paused") return qsTr("Paused")
        if (status === "conflict") return qsTr("Conflict")
        if (status === "error") return qsTr("Error")
        return qsTr("Idle")
    }

    function directionArrow(dir) {
        if (dir === "download-only") return "↓"
        if (dir === "upload-only") return "↑"
        return "↔"
    }

    function directionLabel(dir) {
        if (dir === "download-only") return qsTr("Download only")
        if (dir === "upload-only") return qsTr("Upload only")
        return qsTr("Two-way sync")
    }

    function actionLabel(act) {
        if (act === "upload") return qsTr("Uploaded")
        if (act === "download") return qsTr("Downloaded")
        if (act === "hydrate") return qsTr("Hydrated")
        if (act === "offload") return qsTr("Offloaded")
        if (act === "online") return qsTr("Indexed")
        if (act === "delete-remote") return qsTr("Deleted on NAS")
        if (act === "delete-local") return qsTr("Deleted locally")
        if (act === "conflict") return qsTr("Conflict")
        return qsTr("Error")
    }

    function actionColor(act) {
        if (act === "error") return win.errColor
        if (act === "conflict") return win.warnColor
        if (act === "offload" || act === "online") return win.cloudColor
        return win.okColor
    }

    function formatIsoTime(iso) {
        // Read translator.language so formatted dates update live on language switch.
        const _lang = translator.language
        void(_lang)
        if (!iso || iso.length === 0)
            return qsTr("Never")
        const d = new Date(iso)
        if (isNaN(d.getTime()))
            return iso
        return d.toLocaleString(Qt.locale(), Locale.ShortFormat)
    }

    function openNewTaskDialog() {
        taskDialog.editingId = ""
        taskNameField.text = ""
        taskLocalField.text = ""
        taskRemoteField.text = "/home/Drive"
        taskDirectionCombo.currentIndex = 0
        taskConflictCombo.currentIndex = 0
        taskSmartSyncCheck.checked = true
        taskMountCheck.checked = false
        taskOffloadSpin.value = 30
        taskQuotaSpin.value = 0
        taskIgnoreField.text = ".DS_Store, Thumbs.db, *.tmp, *.part, .~*, @eaDir, #recycle"
        taskDialog.showRemoteBrowser = false
        taskDialog.open()
    }

    function openEditTaskDialog() {
        const t = backend.selectedTask
        if (!t || !t.id)
            return
        taskDialog.editingId = t.id
        taskNameField.text = t.name || ""
        taskLocalField.text = t.localPath || ""
        taskRemoteField.text = t.remotePath || "/home/Drive"
        taskDirectionCombo.currentIndex = t.direction === "download-only" ? 1 : (t.direction === "upload-only" ? 2 : 0)
        taskConflictCombo.currentIndex = t.conflictPolicy === "prefer-local" ? 1 : (t.conflictPolicy === "prefer-remote" ? 2 : 0)
        taskSmartSyncCheck.checked = !!t.smartSync
        taskMountCheck.checked = !!t.mountOnDemand
        taskOffloadSpin.value = t.offloadAfterDays !== undefined ? t.offloadAfterDays : 30
        taskQuotaSpin.value = t.cacheQuotaMB !== undefined ? t.cacheQuotaMB : 0
        taskIgnoreField.text = t.ignorePatterns || ""
        taskDialog.showRemoteBrowser = false
        taskDialog.open()
    }

    Connections {
        target: backend
        function onLocalFolderPicked(path) {
            if (taskDialog.opened) {
                taskLocalField.text = path
                if (taskNameField.text.trim().length === 0) {
                    const parts = path.split("/")
                    taskNameField.text = parts[parts.length - 1] || ""
                }
            }
        }
        function onConnectFinished(ok) {
            if (ok) {
                passField.text = ""
                otpField.text = ""
                if (connectDialog.opened)
                    connectDialog.close()
            }
        }
    }

    Shortcut { sequence: "?"; enabled: !win.typing; onActivated: help.opened ? help.close() : help.open() }
    Shortcut { sequence: "Q"; enabled: !win.typing; onActivated: Qt.quit() }
    Shortcut { sequence: "Space"; enabled: !win.typing && !help.opened; onActivated: backend.syncNow() }
    Shortcut { sequence: "C"; enabled: !win.typing && !help.opened; onActivated: connectDialog.open() }
    Shortcut { sequence: "N"; enabled: !win.typing && !help.opened; onActivated: win.openNewTaskDialog() }
    Shortcut { sequence: "E"; enabled: !win.typing && !help.opened && backend.selectedTaskIndex >= 0; onActivated: win.openEditTaskDialog() }
    Shortcut { sequence: "P"; enabled: !win.typing && !help.opened && backend.selectedTaskIndex >= 0; onActivated: backend.togglePauseTask(backend.selectedTask.id) }
    Shortcut { sequence: "O"; enabled: !win.typing && !help.opened && backend.selectedTaskIndex >= 0; onActivated: backend.openLocalFolder(backend.selectedTask.id) }
    Shortcut { sequence: "F"; enabled: !win.typing && !help.opened && backend.selectedTaskIndex >= 0 && !!backend.selectedTask.smartSync; onActivated: backend.offloadUnusedNow(backend.selectedTask.id) }
    Shortcut { sequence: "B"; enabled: !win.typing && !help.opened && backend.serviceAvailable; onActivated: backend.toggleBackgroundService() }
    Shortcut { sequence: "1"; enabled: !win.typing && !help.opened; onActivated: win.detailTab = 0 }
    Shortcut { sequence: "2"; enabled: !win.typing && !help.opened; onActivated: win.detailTab = 1 }
    Shortcut { sequence: "Up"; enabled: !win.typing && !help.opened && backend.tasks.length > 0; onActivated: backend.selectedTaskIndex = Math.max(0, backend.selectedTaskIndex - 1) }
    Shortcut { sequence: "Down"; enabled: !win.typing && !help.opened && backend.tasks.length > 0; onActivated: backend.selectedTaskIndex = Math.min(backend.tasks.length - 1, backend.selectedTaskIndex + 1) }
    Shortcut { sequence: "Delete"; enabled: !win.typing && !help.opened && backend.selectedTaskIndex >= 0; onActivated: removeDialog.open() }

    Item {
        anchors.fill: parent
        LayoutMirroring.enabled: win.rightToLeft
        LayoutMirroring.childrenInherit: true

        RowLayout {
            anchors.fill: parent
            spacing: 0

            // Left sidebar: NAS connection, sync folders list, service status
            Rectangle {
                Layout.preferredWidth: 310
                Layout.fillHeight: true
                color: win.surfaceColor

                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 16
                    spacing: 12

                    // Header & Connection status
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        Rectangle {
                            Layout.preferredWidth: 10
                            Layout.preferredHeight: 10
                            radius: 5
                            color: backend.connected ? win.okColor : (backend.connecting ? theme.accent : win.mutedColor)
                        }

                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 2

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 6

                                Label {
                                    text: "Omadrive"
                                    font.pixelSize: 18
                                    font.bold: true
                                    elide: Text.ElideRight
                                }

                                Rectangle {
                                    radius: Math.min(4, theme.radius)
                                    color: Qt.alpha(theme.foreground, 0.1)
                                    implicitWidth: archLabel.implicitWidth + 10
                                    implicitHeight: archLabel.implicitHeight + 4

                                    Label {
                                        id: archLabel
                                        anchors.centerIn: parent
                                        text: backend.architecture
                                        font.pixelSize: 10
                                        color: win.mutedColor
                                    }
                                }
                            }

                            Label {
                                Layout.fillWidth: true
                                textFormat: Text.PlainText
                                text: backend.configured ? backend.serverHost : qsTr("Not connected")
                                font.pixelSize: 12
                                color: win.mutedColor
                                elide: Text.ElideMiddle
                            }
                        }

                        Button {
                            objectName: "connectHeaderButton"
                            text: backend.connected ? qsTr("Account") : qsTr("Connect")
                            flat: true
                            Material.roundedScale: theme.radius
                            focusPolicy: Qt.NoFocus
                            onClicked: connectDialog.open()
                        }
                    }

                    // Primary Sync button
                    Button {
                        id: syncNowButton
                        objectName: "syncNowButton"
                        Layout.fillWidth: true
                        highlighted: true
                        enabled: backend.connected && !backend.syncing && backend.tasks.length > 0
                        text: backend.syncing ? qsTr("Syncing…") : qsTr("Sync now")
                        Material.roundedScale: theme.radius
                        focusPolicy: Qt.NoFocus
                        onClicked: backend.syncNow()
                        contentItem: Label {
                            text: syncNowButton.text
                            font: syncNowButton.font
                            color: syncNowButton.enabled ? theme.accentForeground : win.mutedColor
                            horizontalAlignment: Text.AlignHCenter
                            verticalAlignment: Text.AlignVCenter
                        }
                    }

                    Rectangle {
                        Layout.fillWidth: true
                        Layout.preferredHeight: 1
                        color: win.borderColor
                    }

                    // Sync Folders header
                    RowLayout {
                        Layout.fillWidth: true

                        Label {
                            Layout.fillWidth: true
                            text: qsTr("Sync folders")
                            font.pixelSize: 12
                            font.bold: true
                            color: win.mutedColor
                        }

                        Button {
                            objectName: "addTaskButton"
                            text: qsTr("Add")
                            flat: true
                            Material.roundedScale: theme.radius
                            focusPolicy: Qt.NoFocus
                            onClicked: win.openNewTaskDialog()
                        }
                    }

                    // Task list
                    Item {
                        Layout.fillWidth: true
                        Layout.fillHeight: true

                        ListView {
                            id: taskList
                            objectName: "taskList"
                            anchors.fill: parent
                            clip: true
                            spacing: 4
                            model: backend.tasks
                            currentIndex: backend.selectedTaskIndex

                            delegate: Rectangle {
                                required property int index
                                required property var modelData
                                width: ListView.view.width
                                height: 68
                                radius: Math.min(4, theme.radius)
                                color: index === backend.selectedTaskIndex
                                    ? (theme.colors.selection || Qt.alpha(theme.accent, 0.22))
                                    : "transparent"

                                ColumnLayout {
                                    anchors.fill: parent
                                    anchors.leftMargin: 10
                                    anchors.rightMargin: 10
                                    anchors.topMargin: 8
                                    anchors.bottomMargin: 8
                                    spacing: 3

                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: 8

                                        Rectangle {
                                            Layout.preferredWidth: 8
                                            Layout.preferredHeight: 8
                                            radius: 4
                                            color: win.statusColor(modelData.lastStatus)
                                        }

                                        Label {
                                            Layout.fillWidth: true
                                            textFormat: Text.PlainText
                                            text: modelData.name
                                            font.bold: true
                                            elide: Text.ElideRight
                                        }

                                        Rectangle {
                                            visible: !!modelData.smartSync
                                            radius: Math.min(4, theme.radius)
                                            color: Qt.alpha(win.cloudColor, 0.2)
                                            implicitWidth: smartBadge.implicitWidth + 8
                                            implicitHeight: smartBadge.implicitHeight + 2

                                            Label {
                                                id: smartBadge
                                                anchors.centerIn: parent
                                                text: qsTr("Smart")
                                                font.pixelSize: 10
                                                color: win.cloudColor
                                            }
                                        }
                                    }

                                    Label {
                                        Layout.fillWidth: true
                                        textFormat: Text.PlainText
                                        text: win.directionArrow(modelData.direction) + " " + modelData.remotePath
                                        font.pixelSize: 11
                                        color: win.mutedColor
                                        elide: Text.ElideMiddle
                                    }

                                    Label {
                                        Layout.fillWidth: true
                                        text: modelData.paused
                                            ? qsTr("Paused")
                                            : qsTr("%Ln files", "", modelData.totalFiles) + " · " + modelData.cachedSizeText
                                        font.pixelSize: 11
                                        color: win.mutedColor
                                        elide: Text.ElideRight
                                    }
                                }

                                MouseArea {
                                    anchors.fill: parent
                                    onClicked: backend.selectedTaskIndex = index
                                }
                            }
                        }

                        Label {
                            anchors.centerIn: parent
                            width: parent.width - 24
                            visible: backend.tasks.length === 0
                            horizontalAlignment: Text.AlignHCenter
                            wrapMode: Text.Wrap
                            text: qsTr("Press N to add a sync folder")
                            color: win.mutedColor
                        }
                    }

                    Rectangle {
                        Layout.fillWidth: true
                        Layout.preferredHeight: 1
                        color: win.borderColor
                    }

                    // Bottom background service & pause bar
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 8

                        Rectangle {
                            Layout.preferredWidth: 8
                            Layout.preferredHeight: 8
                            radius: 4
                            color: backend.serviceActive ? win.okColor : (backend.serviceEnabled ? win.warnColor : win.mutedColor)
                        }

                        Label {
                            Layout.fillWidth: true
                            text: backend.serviceActive ? qsTr("Background sync on") : qsTr("Background sync off")
                            font.pixelSize: 12
                            color: win.mutedColor
                            elide: Text.ElideRight
                        }

                        Button {
                            objectName: "serviceToggleButton"
                            enabled: backend.serviceAvailable && !backend.serviceBusy
                            text: backend.serviceEnabled ? qsTr("Disable") : qsTr("Enable")
                            flat: true
                            Material.roundedScale: theme.radius
                            focusPolicy: Qt.NoFocus
                            onClicked: backend.toggleBackgroundService()
                        }
                    }
                }
            }

            // Divider
            Rectangle {
                Layout.preferredWidth: 1
                Layout.fillHeight: true
                color: win.borderColor
            }

            // Right main workspace
            ColumnLayout {
                Layout.fillWidth: true
                Layout.fillHeight: true
                spacing: 0

                // Error / Notice Banner
                Rectangle {
                    Layout.fillWidth: true
                    visible: backend.errorMessage.length > 0 || backend.notice.length > 0
                    implicitHeight: bannerRow.implicitHeight + 16
                    color: backend.errorMessage.length > 0 ? Qt.alpha(win.errColor, 0.16) : Qt.alpha(theme.accent, 0.16)

                    RowLayout {
                        id: bannerRow
                        anchors.fill: parent
                        anchors.leftMargin: 20
                        anchors.rightMargin: 16
                        spacing: 12

                        Label {
                            Layout.fillWidth: true
                            textFormat: Text.PlainText
                            text: backend.errorMessage.length > 0 ? backend.errorMessage : backend.notice
                            color: backend.errorMessage.length > 0 ? win.errColor : theme.foreground
                            wrapMode: Text.Wrap
                        }

                        Button {
                            text: qsTr("Dismiss")
                            flat: true
                            Material.roundedScale: theme.radius
                            focusPolicy: Qt.NoFocus
                            onClicked: {
                                backend.clearError()
                                backend.clearNotice()
                            }
                        }
                    }
                }

                StackLayout {
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    currentIndex: win.detailMode

                    // Mode 0: Welcome onboarding
                    Item {
                        ColumnLayout {
                            anchors.centerIn: parent
                            width: Math.min(parent.width - 80, 480)
                            spacing: 16

                            Image {
                                Layout.alignment: Qt.AlignHCenter
                                source: "qrc:/omadrive.svg"
                                sourceSize.width: 72
                                sourceSize.height: 72
                            }

                            Label {
                                objectName: "welcomeTitle"
                                Layout.fillWidth: true
                                horizontalAlignment: Text.AlignHCenter
                                text: qsTr("Synology Drive for Omarchy")
                                font.pixelSize: 26
                                font.bold: true
                                wrapMode: Text.Wrap
                            }

                            Label {
                                Layout.fillWidth: true
                                horizontalAlignment: Text.AlignHCenter
                                text: qsTr("Two-way folder sync with Smart Sync on-demand downloads and automatic offloading for x86_64 and ARM64.")
                                color: win.mutedColor
                                wrapMode: Text.Wrap
                            }

                            Button {
                                id: welcomeConnectButton
                                objectName: "welcomeConnectButton"
                                Layout.alignment: Qt.AlignHCenter
                                highlighted: true
                                text: qsTr("Connect Synology NAS")
                                Material.roundedScale: theme.radius
                                focusPolicy: Qt.NoFocus
                                onClicked: connectDialog.open()
                                contentItem: Label {
                                    text: welcomeConnectButton.text
                                    font: welcomeConnectButton.font
                                    color: theme.accentForeground
                                    horizontalAlignment: Text.AlignHCenter
                                    verticalAlignment: Text.AlignVCenter
                                }
                            }
                        }
                    }

                    // Mode 1: Configured but no sync folders
                    Item {
                        ColumnLayout {
                            anchors.centerIn: parent
                            width: Math.min(parent.width - 80, 440)
                            spacing: 14

                            Label {
                                Layout.fillWidth: true
                                horizontalAlignment: Text.AlignHCenter
                                text: qsTr("No sync folders yet")
                                font.pixelSize: 22
                                font.bold: true
                                wrapMode: Text.Wrap
                            }

                            Label {
                                Layout.fillWidth: true
                                horizontalAlignment: Text.AlignHCenter
                                text: qsTr("Pair a local directory with My Drive or a Team Folder on your Synology NAS.")
                                color: win.mutedColor
                                wrapMode: Text.Wrap
                            }

                            Button {
                                id: emptyAddButton
                                Layout.alignment: Qt.AlignHCenter
                                highlighted: true
                                text: qsTr("Add sync folder")
                                Material.roundedScale: theme.radius
                                focusPolicy: Qt.NoFocus
                                onClicked: win.openNewTaskDialog()
                                contentItem: Label {
                                    text: emptyAddButton.text
                                    font: emptyAddButton.font
                                    color: theme.accentForeground
                                    horizontalAlignment: Text.AlignHCenter
                                    verticalAlignment: Text.AlignVCenter
                                }
                            }
                        }
                    }

                    // Mode 2: Selected task detail
                    Item {
                        readonly property var task: backend.selectedTask

                        ColumnLayout {
                            anchors.fill: parent
                            anchors.margins: 24
                            spacing: 16

                            // Task Header Row
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 12

                                ColumnLayout {
                                    Layout.fillWidth: true
                                    spacing: 4

                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: 10

                                        Label {
                                            objectName: "detailTaskName"
                                            textFormat: Text.PlainText
                                            text: backend.selectedTask.name || ""
                                            font.pixelSize: 24
                                            font.bold: true
                                            elide: Text.ElideRight
                                        }

                                        Rectangle {
                                            readonly property string st: backend.selectedTask.lastStatus || "idle"
                                            radius: Math.min(4, theme.radius)
                                            color: Qt.alpha(win.statusColor(st), 0.18)
                                            implicitWidth: statusPillLabel.implicitWidth + 14
                                            implicitHeight: statusPillLabel.implicitHeight + 6

                                            Label {
                                                id: statusPillLabel
                                                anchors.centerIn: parent
                                                text: win.statusLabel(parent.st)
                                                font.pixelSize: 11
                                                font.bold: true
                                                color: win.statusColor(parent.st)
                                            }
                                        }
                                    }

                                    Label {
                                        Layout.fillWidth: true
                                        textFormat: Text.PlainText
                                        text: (backend.selectedTask.localPath || "") + "  " + win.directionArrow(backend.selectedTask.direction) + "  " + (backend.selectedTask.remotePath || "")
                                        font.pixelSize: 12
                                        color: win.mutedColor
                                        elide: Text.ElideMiddle
                                    }
                                }

                                Button {
                                    text: backend.selectedTask.paused ? qsTr("Resume") : qsTr("Pause")
                                    Material.roundedScale: theme.radius
                                    focusPolicy: Qt.NoFocus
                                    onClicked: backend.togglePauseTask(backend.selectedTask.id)
                                }

                                Button {
                                    text: qsTr("Open")
                                    Material.roundedScale: theme.radius
                                    focusPolicy: Qt.NoFocus
                                    onClicked: backend.openLocalFolder(backend.selectedTask.id)
                                }

                                Button {
                                    text: qsTr("Edit")
                                    Material.roundedScale: theme.radius
                                    focusPolicy: Qt.NoFocus
                                    onClicked: win.openEditTaskDialog()
                                }

                                Button {
                                    text: qsTr("Remove")
                                    flat: true
                                    Material.roundedScale: theme.radius
                                    focusPolicy: Qt.NoFocus
                                    onClicked: removeDialog.open()
                                }
                            }

                            // Summary & Smart Sync Stats Strip
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 12

                                Rectangle {
                                    Layout.fillWidth: true
                                    Layout.preferredWidth: 220
                                    Layout.preferredHeight: 84
                                    radius: theme.radius
                                    color: win.surfaceColor
                                    border.color: win.borderColor

                                    ColumnLayout {
                                        id: modeTile
                                        anchors.fill: parent
                                        anchors.margins: 10
                                        spacing: 4

                                        Label {
                                            text: qsTr("Sync mode")
                                            font.pixelSize: 11
                                            color: win.mutedColor
                                        }
                                        Label {
                                            Layout.fillWidth: true
                                            text: backend.selectedTask.smartSync
                                                ? (backend.selectedTask.mounted ? qsTr("Smart Sync · Mounted") : qsTr("Smart Sync"))
                                                : win.directionLabel(backend.selectedTask.direction)
                                            font.bold: true
                                            elide: Text.ElideRight
                                        }
                                        Label {
                                            Layout.fillWidth: true
                                            text: backend.selectedTask.smartSync
                                                ? (backend.selectedTask.offloadAfterDays > 0
                                                    ? qsTr("Auto-offload after %Ln days", "", backend.selectedTask.offloadAfterDays)
                                                    : qsTr("Manual offload only"))
                                                : qsTr("Last sync: %1").arg(win.formatIsoTime(backend.selectedTask.lastSyncAt))
                                            font.pixelSize: 11
                                            color: win.mutedColor
                                            elide: Text.ElideRight
                                        }
                                    }
                                }

                                Rectangle {
                                    Layout.fillWidth: true
                                    Layout.preferredWidth: 180
                                    Layout.preferredHeight: 84
                                    radius: theme.radius
                                    color: win.surfaceColor
                                    border.color: win.borderColor

                                    ColumnLayout {
                                        id: filesTile
                                        anchors.fill: parent
                                        anchors.margins: 10
                                        spacing: 4

                                        Label {
                                            text: qsTr("Files")
                                            font.pixelSize: 11
                                            color: win.mutedColor
                                        }
                                        Label {
                                            Layout.fillWidth: true
                                            text: qsTr("%Ln files", "", backend.selectedTask.totalFiles || 0)
                                            font.bold: true
                                            elide: Text.ElideRight
                                        }
                                        Label {
                                            Layout.fillWidth: true
                                            text: qsTr("%1 cloud · %2 local").arg(backend.selectedTask.onlineFiles || 0).arg((backend.selectedTask.hydratedFiles || 0) + (backend.selectedTask.pinnedFiles || 0))
                                            font.pixelSize: 11
                                            color: win.mutedColor
                                            elide: Text.ElideRight
                                        }
                                    }
                                }

                                Rectangle {
                                    Layout.fillWidth: true
                                    Layout.preferredWidth: 260
                                    Layout.preferredHeight: 84
                                    radius: theme.radius
                                    color: win.surfaceColor
                                    border.color: win.borderColor

                                    ColumnLayout {
                                        id: spaceTile
                                        anchors.fill: parent
                                        anchors.margins: 10
                                        spacing: 4

                                        RowLayout {
                                            Layout.fillWidth: true
                                            spacing: 6

                                            Label {
                                                Layout.fillWidth: true
                                                text: qsTr("Local cache")
                                                font.pixelSize: 11
                                                color: win.mutedColor
                                                elide: Text.ElideRight
                                            }

                                            Button {
                                                objectName: "offloadUnusedButton"
                                                visible: !!backend.selectedTask.smartSync
                                                text: qsTr("Free unused")
                                                flat: true
                                                font.pixelSize: 11
                                                topInset: 0
                                                bottomInset: 0
                                                topPadding: 2
                                                bottomPadding: 2
                                                leftPadding: 6
                                                rightPadding: 6
                                                implicitHeight: 22
                                                Material.roundedScale: theme.radius
                                                focusPolicy: Qt.NoFocus
                                                onClicked: backend.offloadUnusedNow(backend.selectedTask.id)
                                            }
                                        }

                                        Label {
                                            Layout.fillWidth: true
                                            text: (backend.selectedTask.cachedSizeText || "0 B") + " / " + (backend.selectedTask.totalSizeText || "0 B")
                                            font.bold: true
                                            elide: Text.ElideRight
                                        }
                                        Label {
                                            Layout.fillWidth: true
                                            text: qsTr("Saved %1").arg(backend.selectedTask.savedSizeText || "0 B")
                                            font.pixelSize: 11
                                            color: win.cloudColor
                                            elide: Text.ElideRight
                                        }
                                    }
                                }
                            }

                            // Active Sync Progress
                            ColumnLayout {
                                Layout.fillWidth: true
                                visible: backend.syncing
                                spacing: 4

                                ProgressBar {
                                    Layout.fillWidth: true
                                    indeterminate: backend.totalSteps <= 0
                                    from: 0
                                    to: Math.max(1, backend.totalSteps)
                                    value: backend.completedSteps
                                }

                                Label {
                                    Layout.fillWidth: true
                                    textFormat: Text.PlainText
                                    text: backend.currentFile.length > 0 ? backend.currentFile : qsTr("Checking changes on NAS…")
                                    font.pixelSize: 11
                                    color: win.mutedColor
                                    elide: Text.ElideMiddle
                                }
                            }

                            // Tab switcher (Files | Activity)
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 8

                                Button {
                                    text: qsTr("Files")
                                    flat: win.detailTab !== 0
                                    Material.roundedScale: theme.radius
                                    focusPolicy: Qt.NoFocus
                                    onClicked: win.detailTab = 0
                                }

                                Button {
                                    text: qsTr("Activity")
                                    flat: win.detailTab !== 1
                                    Material.roundedScale: theme.radius
                                    focusPolicy: Qt.NoFocus
                                    onClicked: win.detailTab = 1
                                }

                                Item { Layout.fillWidth: true }

                                Label {
                                    text: qsTr("Last sync: %1").arg(win.formatIsoTime(backend.selectedTask.lastSyncAt))
                                    font.pixelSize: 11
                                    color: win.mutedColor
                                }
                            }

                            // Tab content
                            StackLayout {
                                Layout.fillWidth: true
                                Layout.fillHeight: true
                                currentIndex: win.detailTab

                                // Tab 0: Smart Sync File List
                                Item {
                                    ListView {
                                        id: filesList
                                        objectName: "filesList"
                                        anchors.fill: parent
                                        clip: true
                                        spacing: 4
                                        model: backend.selectedFiles

                                        delegate: Rectangle {
                                            required property var modelData
                                            width: ListView.view.width
                                            height: 52
                                            radius: Math.min(4, theme.radius)
                                            color: win.surfaceColor

                                            RowLayout {
                                                anchors.fill: parent
                                                anchors.leftMargin: 12
                                                anchors.rightMargin: 10
                                                spacing: 10

                                                Rectangle {
                                                    radius: Math.min(4, theme.radius)
                                                    color: modelData.state === "online"
                                                        ? Qt.alpha(win.cloudColor, 0.2)
                                                        : (modelData.state === "pinned" ? Qt.alpha(theme.accent, 0.24) : Qt.alpha(win.okColor, 0.2))
                                                    implicitWidth: 68
                                                    implicitHeight: 24

                                                    Label {
                                                        anchors.centerIn: parent
                                                        font.pixelSize: 11
                                                        font.bold: true
                                                        text: modelData.state === "online"
                                                            ? qsTr("Cloud")
                                                            : (modelData.state === "pinned" ? qsTr("Pinned") : qsTr("Local"))
                                                        color: modelData.state === "online"
                                                            ? win.cloudColor
                                                            : (modelData.state === "pinned" ? theme.accent : win.okColor)
                                                    }
                                                }

                                                ColumnLayout {
                                                    Layout.fillWidth: true
                                                    spacing: 1

                                                    Label {
                                                        Layout.fillWidth: true
                                                        textFormat: Text.PlainText
                                                        text: modelData.name
                                                        font.bold: true
                                                        elide: Text.ElideRight
                                                    }
                                                    Label {
                                                        Layout.fillWidth: true
                                                        visible: modelData.folder.length > 0
                                                        textFormat: Text.PlainText
                                                        text: modelData.folder
                                                        font.pixelSize: 11
                                                        color: win.mutedColor
                                                        elide: Text.ElideMiddle
                                                    }
                                                }

                                                Label {
                                                    text: modelData.sizeText
                                                    font.pixelSize: 12
                                                    color: win.mutedColor
                                                }

                                                Button {
                                                    visible: modelData.state === "online"
                                                    text: qsTr("Download")
                                                    flat: true
                                                    Material.roundedScale: theme.radius
                                                    focusPolicy: Qt.NoFocus
                                                    onClicked: backend.hydrateFile(backend.selectedTask.id, modelData.relativePath)
                                                }

                                                Button {
                                                    visible: modelData.state === "hydrated" && !!backend.selectedTask.smartSync
                                                    text: qsTr("Free space")
                                                    flat: true
                                                    Material.roundedScale: theme.radius
                                                    focusPolicy: Qt.NoFocus
                                                    onClicked: backend.offloadFile(backend.selectedTask.id, modelData.relativePath)
                                                }

                                                Button {
                                                    text: modelData.state === "pinned" ? qsTr("Unpin") : qsTr("Pin")
                                                    flat: true
                                                    Material.roundedScale: theme.radius
                                                    focusPolicy: Qt.NoFocus
                                                    onClicked: backend.togglePinFile(backend.selectedTask.id, modelData.relativePath)
                                                }

                                                Button {
                                                    text: qsTr("Open")
                                                    flat: true
                                                    Material.roundedScale: theme.radius
                                                    focusPolicy: Qt.NoFocus
                                                    onClicked: backend.openSyncedFile(backend.selectedTask.id, modelData.relativePath)
                                                }
                                            }
                                        }
                                    }

                                    Label {
                                        anchors.centerIn: parent
                                        visible: backend.selectedFiles.length === 0
                                        text: qsTr("Press Space to sync this folder")
                                        color: win.mutedColor
                                    }
                                }

                                // Tab 1: Activity Log
                                Item {
                                    ListView {
                                        id: activityList
                                        objectName: "activityList"
                                        anchors.fill: parent
                                        clip: true
                                        spacing: 4
                                        model: backend.activity

                                        delegate: Rectangle {
                                            required property var modelData
                                            width: ListView.view.width
                                            height: 52
                                            radius: Math.min(4, theme.radius)
                                            color: win.surfaceColor

                                            RowLayout {
                                                anchors.fill: parent
                                                anchors.leftMargin: 12
                                                anchors.rightMargin: 12
                                                spacing: 10

                                                Rectangle {
                                                    radius: Math.min(4, theme.radius)
                                                    color: Qt.alpha(win.actionColor(modelData.action), 0.18)
                                                    implicitWidth: 92
                                                    implicitHeight: 24

                                                    Label {
                                                        anchors.centerIn: parent
                                                        text: win.actionLabel(modelData.action)
                                                        font.pixelSize: 11
                                                        font.bold: true
                                                        color: win.actionColor(modelData.action)
                                                    }
                                                }

                                                ColumnLayout {
                                                    Layout.fillWidth: true
                                                    spacing: 1

                                                    Label {
                                                        Layout.fillWidth: true
                                                        textFormat: Text.PlainText
                                                        text: modelData.relativePath
                                                        elide: Text.ElideMiddle
                                                    }
                                                    Label {
                                                        Layout.fillWidth: true
                                                        visible: modelData.detail.length > 0
                                                        textFormat: Text.PlainText
                                                        text: modelData.detail
                                                        font.pixelSize: 11
                                                        color: modelData.isError ? win.errColor : win.mutedColor
                                                        elide: Text.ElideRight
                                                    }
                                                }

                                                Label {
                                                    visible: modelData.sizeText.length > 0
                                                    text: modelData.sizeText
                                                    font.pixelSize: 11
                                                    color: win.mutedColor
                                                }

                                                Label {
                                                    text: win.formatIsoTime(modelData.timestamp)
                                                    font.pixelSize: 11
                                                    color: win.mutedColor
                                                }
                                            }
                                        }
                                    }

                                    Label {
                                        anchors.centerIn: parent
                                        visible: backend.activity.length === 0
                                        text: qsTr("No sync activity yet")
                                        color: win.mutedColor
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Connect Synology NAS Dialog
    Dialog {
        id: connectDialog
        objectName: "connectDialog"
        anchors.centerIn: Overlay.overlay
        width: 460
        modal: true
        title: qsTr("Connect to Synology NAS")
        Material.roundedScale: theme.radius
        background: Rectangle {
            color: theme.background
            border.color: win.borderColor
            radius: theme.radius
        }
        onOpened: {
            hostField.text = backend.serverHost || "https://nas.local:5001"
            userField.text = backend.serverUsername || ""
            passField.text = ""
            otpField.text = ""
            tlsCheck.checked = backend.verifyTls
            backend.clearPendingCert()
            hostField.forceActiveFocus()
        }
        onClosed: {
            passField.text = ""
            otpField.text = ""
            backend.clearPendingCert()
        }

        ColumnLayout {
            width: parent.width
            spacing: 12
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            TextField {
                id: hostField
                objectName: "hostField"
                Layout.fillWidth: true
                placeholderText: qsTr("NAS address (e.g. https://nas.local:5001)")
                onAccepted: userField.forceActiveFocus()
            }

            TextField {
                id: userField
                objectName: "userField"
                Layout.fillWidth: true
                placeholderText: qsTr("DSM username")
                onAccepted: passField.forceActiveFocus()
            }

            TextField {
                id: passField
                objectName: "passField"
                Layout.fillWidth: true
                placeholderText: backend.configured ? qsTr("Password (leave blank to reuse saved)") : qsTr("DSM password")
                echoMode: TextInput.Password
                onAccepted: if (!backend.connecting) backend.connectNas(hostField.text, userField.text, passField.text, otpField.text, tlsCheck.checked)
            }

            TextField {
                id: otpField
                objectName: "otpField"
                Layout.fillWidth: true
                placeholderText: qsTr("2FA / OTP code (optional)")
                onAccepted: if (!backend.connecting) backend.connectNas(hostField.text, userField.text, passField.text, otpField.text, tlsCheck.checked)
            }

            CheckBox {
                id: tlsCheck
                text: qsTr("Verify TLS certificate")
            }

            Label {
                Layout.fillWidth: true
                visible: !tlsCheck.checked && backend.pendingCertFingerprint.length === 0
                textFormat: Text.PlainText
                text: backend.pinnedCertFingerprint.length > 0
                    ? qsTr("Pinned SHA-256: %1").arg(backend.pinnedCertFingerprint)
                    : qsTr("Self-signed certificates require SHA-256 fingerprint confirmation before sending your password.")
                font.pixelSize: 11
                color: win.mutedColor
                wrapMode: Text.Wrap
            }

            Rectangle {
                Layout.fillWidth: true
                visible: backend.pendingCertFingerprint.length > 0
                implicitHeight: pendingCertCol.implicitHeight + 16
                radius: Math.min(4, theme.radius)
                color: Qt.alpha(win.warnColor, 0.14)
                border.color: win.warnColor

                ColumnLayout {
                    id: pendingCertCol
                    anchors.fill: parent
                    anchors.margins: 8
                    spacing: 4

                    Label {
                        Layout.fillWidth: true
                        text: qsTr("Verify NAS certificate SHA-256 fingerprint:")
                        font.pixelSize: 12
                        font.bold: true
                        color: win.warnColor
                        wrapMode: Text.Wrap
                    }

                    Label {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        text: backend.pendingCertFingerprint
                        font.pixelSize: 11
                        font.family: "monospace"
                        wrapMode: Text.WrapAnywhere
                    }
                }
            }

            Label {
                Layout.fillWidth: true
                visible: hostField.text.trim().toLowerCase().startsWith("http://")
                text: qsTr("Warning: http:// sends your NAS password unencrypted. Prefer https://.")
                font.pixelSize: 12
                color: win.warnColor
                wrapMode: Text.Wrap
            }

            Label {
                Layout.fillWidth: true
                visible: backend.connectionError.length > 0
                textFormat: Text.PlainText
                text: backend.connectionError
                color: win.errColor
                wrapMode: Text.Wrap
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 8

                Button {
                    visible: backend.connected
                    text: qsTr("Disconnect")
                    flat: true
                    Material.roundedScale: theme.radius
                    onClicked: {
                        backend.disconnectNas()
                        connectDialog.close()
                    }
                }

                Item { Layout.fillWidth: true }

                Button {
                    text: qsTr("Cancel")
                    flat: true
                    Material.roundedScale: theme.radius
                    onClicked: connectDialog.close()
                }

                Button {
                    id: connectSubmitButton
                    objectName: "connectSubmitButton"
                    highlighted: true
                    enabled: !backend.connecting
                    text: backend.connecting
                        ? qsTr("Connecting…")
                        : (backend.pendingCertFingerprint.length > 0 ? qsTr("Trust & Connect") : qsTr("Connect"))
                    Material.roundedScale: theme.radius
                    onClicked: backend.connectNas(hostField.text, userField.text, passField.text, otpField.text,
                                                  tlsCheck.checked, backend.pendingCertFingerprint.length > 0)
                    contentItem: Label {
                        text: connectSubmitButton.text
                        font: connectSubmitButton.font
                        color: theme.accentForeground
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                }
            }
        }
    }

    // Add / Edit Sync Folder Dialog
    Dialog {
        id: taskDialog
        objectName: "taskDialog"
        property string editingId: ""
        property bool showRemoteBrowser: false
        anchors.centerIn: Overlay.overlay
        width: 580
        modal: true
        title: editingId.length > 0 ? qsTr("Edit sync folder") : qsTr("Add sync folder")
        Material.roundedScale: theme.radius
        background: Rectangle {
            color: theme.background
            border.color: win.borderColor
            radius: theme.radius
        }
        onOpened: taskNameField.forceActiveFocus()

        ColumnLayout {
            width: parent.width
            spacing: 10
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            TextField {
                id: taskNameField
                objectName: "taskNameField"
                Layout.fillWidth: true
                placeholderText: qsTr("Folder name (e.g. My Drive)")
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 8

                TextField {
                    id: taskLocalField
                    objectName: "taskLocalField"
                    Layout.fillWidth: true
                    placeholderText: qsTr("Local folder path")
                }

                Button {
                    text: qsTr("Browse…")
                    Material.roundedScale: theme.radius
                    onClicked: backend.pickLocalFolder(taskLocalField.text)
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 8

                TextField {
                    id: taskRemoteField
                    objectName: "taskRemoteField"
                    Layout.fillWidth: true
                    placeholderText: qsTr("Remote NAS folder (e.g. /home/Drive)")
                }

                Button {
                    enabled: backend.connected
                    text: qsTr("Browse NAS")
                    Material.roundedScale: theme.radius
                    onClicked: {
                        taskDialog.showRemoteBrowser = !taskDialog.showRemoteBrowser
                        if (taskDialog.showRemoteBrowser)
                            backend.browseRemote(taskRemoteField.text || "/")
                    }
                }
            }

            // Inline Remote NAS Folder Browser
            Rectangle {
                Layout.fillWidth: true
                visible: taskDialog.showRemoteBrowser
                implicitHeight: 150
                radius: Math.min(4, theme.radius)
                color: win.surfaceColor
                border.color: win.borderColor

                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 8
                    spacing: 6

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 6

                        Button {
                            text: ".."
                            flat: true
                            enabled: backend.remoteBrowsePath !== "/"
                            Material.roundedScale: theme.radius
                            onClicked: backend.browseRemoteUp()
                        }

                        Label {
                            Layout.fillWidth: true
                            textFormat: Text.PlainText
                            text: backend.remoteBrowsePath
                            font.pixelSize: 12
                            elide: Text.ElideMiddle
                        }

                        Button {
                            text: qsTr("Use this folder")
                            flat: true
                            Material.roundedScale: theme.radius
                            onClicked: {
                                taskRemoteField.text = backend.remoteBrowsePath
                                taskDialog.showRemoteBrowser = false
                            }
                        }
                    }

                    ListView {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        clip: true
                        model: backend.remoteBrowseItems
                        delegate: Rectangle {
                            required property var modelData
                            width: ListView.view.width
                            height: 30
                            color: "transparent"

                            Label {
                                anchors.fill: parent
                                anchors.leftMargin: 8
                                verticalAlignment: Text.AlignVCenter
                                textFormat: Text.PlainText
                                text: modelData.name
                                elide: Text.ElideRight
                            }

                            MouseArea {
                                anchors.fill: parent
                                onClicked: {
                                    taskRemoteField.text = modelData.path
                                    backend.browseRemote(modelData.path)
                                }
                            }
                        }
                    }
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                ComboBox {
                    id: taskDirectionCombo
                    Layout.fillWidth: true
                    Material.roundedScale: theme.radius
                    model: [qsTr("Two-way sync"), qsTr("Download only"), qsTr("Upload only")]
                }

                ComboBox {
                    id: taskConflictCombo
                    Layout.fillWidth: true
                    Material.roundedScale: theme.radius
                    model: [qsTr("Keep both on conflict"), qsTr("Prefer local"), qsTr("Prefer NAS")]
                }
            }

            // Smart Sync Section
            Rectangle {
                Layout.fillWidth: true
                implicitHeight: smartBox.implicitHeight + 16
                radius: Math.min(4, theme.radius)
                color: win.surfaceColor
                border.color: win.borderColor

                ColumnLayout {
                    id: smartBox
                    anchors.fill: parent
                    anchors.margins: 8
                    spacing: 6

                    CheckBox {
                        id: taskSmartSyncCheck
                        objectName: "taskSmartSyncCheck"
                        Layout.fillWidth: true
                        checked: true
                        text: qsTr("Smart Sync (download on demand and offload unused files)")
                    }

                    CheckBox {
                        id: taskMountCheck
                        Layout.fillWidth: true
                        enabled: taskSmartSyncCheck.checked && backend.fuseAvailable
                        text: backend.fuseAvailable
                            ? qsTr("Mount on-demand virtual folder (FUSE3)")
                            : qsTr("Mount on-demand virtual folder (requires fuse3)")
                    }

                    GridLayout {
                        Layout.fillWidth: true
                        enabled: taskSmartSyncCheck.checked
                        columns: 2
                        columnSpacing: 12
                        rowSpacing: 6

                        Label {
                            Layout.fillWidth: true
                            text: qsTr("Offload after (days):")
                            font.pixelSize: 12
                            color: win.mutedColor
                        }

                        SpinBox {
                            id: taskOffloadSpin
                            from: 0
                            to: 365
                            value: 30
                            editable: true
                        }

                        Label {
                            Layout.fillWidth: true
                            text: qsTr("Cache limit (MB):")
                            font.pixelSize: 12
                            color: win.mutedColor
                        }

                        SpinBox {
                            id: taskQuotaSpin
                            from: 0
                            to: 1000000
                            stepSize: 256
                            value: 0
                            editable: true
                        }
                    }
                }
            }

            TextField {
                id: taskIgnoreField
                Layout.fillWidth: true
                placeholderText: qsTr("Ignore patterns (comma-separated)")
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 8

                Item { Layout.fillWidth: true }

                Button {
                    text: qsTr("Cancel")
                    flat: true
                    Material.roundedScale: theme.radius
                    onClicked: taskDialog.close()
                }

                Button {
                    id: saveTaskButton
                    objectName: "saveTaskButton"
                    highlighted: true
                    text: qsTr("Save")
                    Material.roundedScale: theme.radius
                    onClicked: {
                        const dirMap = ["two-way", "download-only", "upload-only"]
                        const confMap = ["keep-both", "prefer-local", "prefer-remote"]
                        backend.addOrUpdateTask(
                            taskDialog.editingId,
                            taskNameField.text,
                            taskLocalField.text,
                            taskRemoteField.text,
                            dirMap[taskDirectionCombo.currentIndex],
                            confMap[taskConflictCombo.currentIndex],
                            taskSmartSyncCheck.checked,
                            taskMountCheck.checked,
                            taskOffloadSpin.value,
                            taskQuotaSpin.value,
                            taskIgnoreField.text
                        )
                        taskDialog.close()
                    }
                    contentItem: Label {
                        text: saveTaskButton.text
                        font: saveTaskButton.font
                        color: theme.accentForeground
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                }
            }
        }
    }

    // Confirm Remove Dialog
    Dialog {
        id: removeDialog
        objectName: "removeDialog"
        anchors.centerIn: Overlay.overlay
        width: 420
        modal: true
        title: qsTr("Remove sync folder?")
        Material.roundedScale: theme.radius
        background: Rectangle {
            color: theme.background
            border.color: win.borderColor
            radius: theme.radius
        }

        ColumnLayout {
            width: parent.width
            spacing: 16
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Label {
                Layout.fillWidth: true
                textFormat: Text.PlainText
                text: qsTr("Stop syncing \"%1\"? Files on your computer and Synology NAS will not be deleted.").arg(backend.selectedTask.name || "")
                wrapMode: Text.Wrap
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 8

                Item { Layout.fillWidth: true }

                Button {
                    text: qsTr("Cancel")
                    flat: true
                    Material.roundedScale: theme.radius
                    onClicked: removeDialog.close()
                }

                Button {
                    id: confirmRemoveButton
                    highlighted: true
                    text: qsTr("Remove")
                    Material.roundedScale: theme.radius
                    onClicked: {
                        backend.removeTask(backend.selectedTask.id)
                        removeDialog.close()
                    }
                    contentItem: Label {
                        text: confirmRemoveButton.text
                        font: confirmRemoveButton.font
                        color: theme.accentForeground
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                }
            }
        }
    }

    // Keyboard Shortcuts Overlay
    Popup {
        id: help
        objectName: "help"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 24
        background: Rectangle {
            color: theme.background
            border.color: win.borderColor
            radius: theme.radius
        }

        ColumnLayout {
            spacing: 8
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Label {
                text: qsTr("Keyboard shortcuts")
                font.pixelSize: 16
                font.bold: true
            }

            Repeater {
                model: [
                    { keys: "Space", action: qsTr("Sync selected folder now") },
                    { keys: "C", action: qsTr("Connect or edit Synology NAS") },
                    { keys: "N", action: qsTr("Add sync folder") },
                    { keys: "E", action: qsTr("Edit selected folder") },
                    { keys: "P", action: qsTr("Pause or resume selected folder") },
                    { keys: "O", action: qsTr("Open local folder") },
                    { keys: "F", action: qsTr("Free unused Smart Sync files now") },
                    { keys: "B", action: qsTr("Toggle background sync service") },
                    { keys: "1 / 2", action: qsTr("Switch between Files and Activity") },
                    { keys: "Up / Down", action: qsTr("Select sync folder") },
                    { keys: "?", action: qsTr("Show or hide the shortcuts") },
                    { keys: "Q", action: qsTr("Quit") }
                ]
                delegate: RowLayout {
                    required property var modelData
                    spacing: 24

                    Label {
                        Layout.preferredWidth: 88
                        text: modelData.keys
                        color: theme.accent
                        font.bold: true
                    }
                    Label { text: modelData.action }
                }
            }
        }
    }
}
