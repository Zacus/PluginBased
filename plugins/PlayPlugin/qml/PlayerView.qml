// PlayerView.qml —— PlayPlugin 模块内部组件
// 依赖 PlayPlugin 1.0、AppLog 1.0、Qt 标准模块，以及子组件使用的 QuickUI.Components。

import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import QtQuick.Dialogs
import AppLog    1.0          // Log 单例（基础设施层，所有插件共用）
import PlayPlugin 1.0          // PlayerEngine、PlaylistModel、MediaInfo、PlaybackContext
import QuickUI.Components 1.0

Item {
    id: root

    required property bool hostActive
    required property PlayPluginSession session
    readonly property PlayerEngine engine: session ? session.engine : null
    readonly property PlaylistModel playlistModel: session ? session.playlist : null
    readonly property QtObject outputWindow: videoSurface.Window.window
    property bool complete: false
    property PlayPluginSession boundSession: null
    property QtObject boundWindow: null
    readonly property bool interactive: complete && hostActive && session !== null
                                        && engine !== null && playlistModel !== null
                                        && outputWindow !== null && boundWindow === outputWindow
                                        && boundSession === session && session.activeSurface === videoSurface
    signal playlistToggleRequested()

    function syncSurface() {
        if (boundSession) {
            if (complete && hostActive && boundSession === session && outputWindow
                    && boundWindow === outputWindow)
                return
            const previous = boundSession
            boundSession = null
            boundWindow = null
            previous.deactivateSurface(videoSurface)
        }
        if (boundSession || !complete || !hostActive || !session || !outputWindow)
            return

        const candidate = session
        const window = outputWindow
        // A synchronous navigation during activation must be able to detach
        // immediately. Keep input disabled until the window is committed.
        boundSession = candidate
        if (!candidate.activateSurface(videoSurface)) {
            if (boundSession === candidate && !boundWindow)
                boundSession = null
            return
        }
        if (boundSession === candidate && complete && hostActive
                && candidate === session && window === outputWindow)
            boundWindow = window
    }

    onHostActiveChanged: syncSurface()
    onSessionChanged: syncSurface()
    onOutputWindowChanged: syncSurface()
    Component.onCompleted: {
        complete = true
        syncSurface()
    }
    Component.onDestruction: {
        complete = false
        syncSurface()
    }
    onInteractiveChanged: {
        if (!interactive) {
            fileDlg.issuingSession = null
            if (fileDlg.visible)
                fileDlg.close()
        }
    }

    Connections {
        target: root.engine
        function onErrorOccurred(msg) {
            errorBar.show(msg)
            Log.error("[PlayPlugin] PlayerEngine: " + msg)
        }
        function onPlaybackStateChanged(state) {
            Log.info("[PlayPlugin] State → " + state)
        }
    }

    FileDialog {
        id: fileDlg
        objectName: "fileDialog"
        property PlayPluginSession issuingSession: null
        title: qsTr("Open Media File")
        nameFilters: [qsTr("Video files (*.mp4 *.mkv *.avi *.mov *.flv *.webm)"),
                      qsTr("Audio files (*.mp3 *.flac *.aac *.ogg *.wav)"),
                      qsTr("All files (*)")]
        onAccepted: {
            const owner = issuingSession
            issuingSession = null
            if (!root.interactive || !owner || owner !== root.session)
                return
            owner.playlist.append(selectedFile)
            if (root.interactive && owner === root.session)
                owner.playlist.currentIndex = owner.playlist.count - 1
        }
        onRejected: issuingSession = null
    }

    Rectangle {
        anchors.fill: parent
        color: "#0b0c10"
    }

    // ── 视频输出 ──────────────────────────────────────────────────────────
    FFmpegSurface {
        id: videoSurface
        objectName: "videoSurface"
        anchors { top: parent.top; left: parent.left; right: parent.right; bottom: controlBar.top }
        aspectRatioMode: Qt.KeepAspectRatio

        // 无媒体时的占位提示
        Rectangle {
            anchors.fill: parent
            color: "#0b0c10"
            visible: !root.engine || (root.engine.playbackState === 0 && !root.engine.currentMedia)

            Column {
                anchors.centerIn: parent
                spacing: 12
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: "▶"
                    font.pixelSize: 52
                    color: ComponentTheme.textDisabled
                }
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: qsTr("Open a media file to start playback")
                    color: ComponentTheme.textSecondary
                    font.pixelSize: 14
                }
            }
        }

        // 标题（暂停时显示）
        Text {
            anchors { top: parent.top; left: parent.left; margins: 24 }
            text: root.engine && root.engine.currentMedia ? root.engine.currentMedia.title : ""
            color: ComponentTheme.textPrimary
            font.pixelSize: 15
            font.bold: true
            opacity: root.engine && root.engine.playbackState === 1 ? 0 : 1
            Behavior on opacity { NumberAnimation { duration: ComponentTheme.durationNormal } }
        }

        MouseArea {
            anchors.fill: parent
            enabled: root.interactive
            onDoubleClicked: Log.info("[PlayPlugin] Fullscreen toggle (TODO)")
        }
    }

    // ── 错误通知栏 ────────────────────────────────────────────────────────
    Rectangle {
        id: errorBar
        anchors { left: parent.left; right: parent.right; bottom: controlBar.top }
        height: 0; clip: true; color: "#7a1020"
        property string message: ""
        function show(msg) { message = msg; height = 36; hideTimer.restart() }
        Timer { id: hideTimer; interval: 4000; onTriggered: errorBar.height = 0 }
        Behavior on height { NumberAnimation { duration: ComponentTheme.durationNormal; easing.type: Easing.OutQuad } }
        Text {
            anchors { verticalCenter: parent.verticalCenter; left: parent.left; leftMargin: 16 }
            text: "⚠  " + errorBar.message; color: "#ffd0d0"; font.pixelSize: 13
        }
    }

    // ── 控制栏 ────────────────────────────────────────────────────────────
    ControlBar {
        id: controlBar
        objectName: "controlBar"
        anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
        enabled: root.interactive
        playbackState: root.engine ? root.engine.playbackState : 0
        position: root.engine ? root.engine.position : 0
        duration: root.engine ? root.engine.duration : 0
        volume: root.engine ? root.engine.volume : 1
        muted: root.engine ? root.engine.muted : false
        playbackRate: root.engine ? root.engine.playbackRate : 1
        playbackRateChangePending: root.engine ? root.engine.playbackRateChangePending : false
        canChangeRate: root.interactive && root.engine !== null && root.engine.canChangeRate
        canSeekForward: root.interactive && root.engine !== null && root.engine.canSeekForward
        playlistOpen: root.session ? root.session.playlistOpen : false
        onPlayPauseRequested: if (root.interactive) root.engine.togglePlayPause()
        onStopRequested: if (root.interactive) root.engine.stop()
        onSeekRequested: (ms) => {
            if (root.interactive && !root.engine.playbackRateChangePending)
                root.engine.seek(ms)
        }
        onForwardRequested: {
            if (root.interactive && root.engine.canSeekForward && !root.engine.playbackRateChangePending)
                root.engine.seekBy(3000)
        }
        onPlaybackRateRequested: (rate) => {
            if (root.interactive && root.engine.canChangeRate)
                root.engine.playbackRate = rate
        }
        onVolumeRequested: (v) => { if (root.interactive) root.engine.volume = v }
        onMuteRequested: if (root.interactive) root.engine.muted = !root.engine.muted
        onOpenRequested: {
            if (root.interactive) {
                fileDlg.issuingSession = root.session
                fileDlg.open()
            }
        }
        onPreviousRequested: if (root.interactive) root.playlistModel.previous()
        onNextRequested: if (root.interactive) root.playlistModel.next()
        onPlaylistRequested: if (root.interactive) root.playlistToggleRequested()
    }
}
