import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import QuickUI.Components 1.0

Rectangle {
    id: root

    height: 82
    color: ComponentTheme.surface

    property int playbackState: 0
    property real position: 0
    property real duration: 0
    property real volume: 1.0
    property bool muted: false
    property real playbackRate: 1.0
    property bool playbackRateChangePending: false
    property bool canChangeRate: false
    property bool playlistOpen: false
    readonly property bool showPlaylistButton: true
    property bool canSeekForward: false

    signal playPauseRequested()
    signal stopRequested()
    signal seekRequested(real ms)
    signal volumeRequested(real v)
    signal muteRequested()
    signal openRequested()
    signal previousRequested()
    signal nextRequested()
    signal forwardRequested()
    signal playbackRateRequested(real playbackRate)
    signal playlistRequested()

    Rectangle {
        anchors.top: parent.top
        width: parent.width
        height: 1
        color: ComponentTheme.separator
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.leftMargin: 18
        anchors.rightMargin: 18
        anchors.topMargin: 10
        anchors.bottomMargin: 10
        spacing: 8

        RowLayout {
            Layout.fillWidth: true
            spacing: 10

            Text {
                text: formatTime(root.position)
                color: ComponentTheme.textSecondary
                font.pixelSize: 11
                font.family: "Courier New"
                Layout.preferredWidth: 48
            }

            Slider {
                id: seekBar
                objectName: "seekBar"
                property bool dragging: false
                Layout.fillWidth: true
                from: 0.0
                to: 1.0
                value: seekBar.pressed ? seekBar.value
                                      : (root.duration > 0 ? root.position / root.duration : 0)
                enabled: root.duration > 0 && !root.playbackRateChangePending
                onEnabledChanged: if (!enabled) dragging = false
                onPressedChanged: {
                    if (pressed) {
                        dragging = enabled
                        return
                    }
                    const commit = dragging && enabled && root.duration > 0
                    dragging = false
                    if (commit)
                        root.seekRequested(value * root.duration)
                }

                background: Rectangle {
                    x: seekBar.leftPadding
                    y: seekBar.topPadding + seekBar.availableHeight / 2 - height / 2
                    width: seekBar.availableWidth
                    height: 4
                    radius: 2
                    color: ComponentTheme.trackBg

                    Rectangle {
                        width: seekBar.visualPosition * parent.width
                        height: parent.height
                        radius: parent.radius
                        color: seekBar.enabled ? ComponentTheme.accent : ComponentTheme.accentDisabled
                    }
                }

                handle: Rectangle {
                    x: seekBar.leftPadding + seekBar.visualPosition * (seekBar.availableWidth - width)
                    y: seekBar.topPadding + seekBar.availableHeight / 2 - height / 2
                    width: seekBar.pressed ? 16 : 12
                    height: width
                    radius: width / 2
                    color: seekBar.enabled ? ComponentTheme.textPrimary : ComponentTheme.textDisabled
                    border.color: ComponentTheme.accent
                    visible: seekBar.enabled

                    Behavior on width { NumberAnimation { duration: ComponentTheme.durationFast } }
                }
            }

            Text {
                text: formatTime(root.duration)
                color: ComponentTheme.textSecondary
                font.pixelSize: 11
                font.family: "Courier New"
                horizontalAlignment: Text.AlignRight
                Layout.preferredWidth: 58
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 6

            IconButton { iconText: "＋"; tooltip: qsTr("Open file"); fontSize: 16; onClicked: root.openRequested() }
            Item { width: 8 }
            IconButton { iconText: "⏮"; tooltip: qsTr("Previous"); fontSize: 15; onClicked: root.previousRequested() }

            IconButton {
                iconText: root.playbackState === 1 ? "⏸" : "▶"
                tooltip: root.playbackState === 1 ? qsTr("Pause") : qsTr("Play")
                fontSize: 20
                onClicked: root.playPauseRequested()
            }

            IconButton {
                iconText: "⏩"
                tooltip: qsTr("Forward 3 seconds")
                fontSize: 15
                enabled: root.canSeekForward && !root.playbackRateChangePending
                onClicked: root.forwardRequested()
            }

            IconButton { iconText: "⏹"; tooltip: qsTr("Stop"); fontSize: 15; onClicked: root.stopRequested() }
            IconButton { iconText: "⏭"; tooltip: qsTr("Next"); fontSize: 15; onClicked: root.nextRequested() }

            ComboBox {
                id: rateSelector
                Layout.preferredWidth: 76
                Layout.minimumWidth: 76
                Layout.preferredHeight: 28
                popupMinimumWidth: 112
                model: [
                    { text: "0.5x", value: 0.5 },
                    { text: "0.75x", value: 0.75 },
                    { text: "1.0x", value: 1.0 },
                    { text: "1.25x", value: 1.25 },
                    { text: "1.5x", value: 1.5 },
                    { text: "2.0x", value: 2.0 }
                ]
                textRole: "text"
                valueRole: "value"
                enabled: root.canChangeRate
                opacity: enabled ? 1.0 : 0.55
                onEnabledChanged: if (!enabled && popup.visible) popup.close()
                onActivated: {
                    if (enabled)
                        root.playbackRateRequested(currentValue)
                    currentIndex = root.playbackRateIndex(root.playbackRate)
                }
                Component.onCompleted: currentIndex = root.playbackRateIndex(root.playbackRate)

                contentItem: Text {
                    leftPadding: 0
                    rightPadding: 0
                    text: rateSelector.displayText
                    color: ComponentTheme.textPrimary
                    font.pixelSize: 12
                    verticalAlignment: Text.AlignVCenter
                }

                indicator: Text {
                    x: rateSelector.width - width - 8
                    y: (rateSelector.height - height) / 2
                    text: "▾"
                    color: ComponentTheme.textSecondary
                    font.pixelSize: 11
                }

                background: Rectangle {
                    radius: 4
                    color: rateSelector.hovered
                           ? ComponentTheme.surfaceHover
                           : ComponentTheme.surface
                    border.color: rateSelector.activeFocus
                                  ? ComponentTheme.accent
                                  : ComponentTheme.separator
                }

                ToolTip.visible: hovered
                ToolTip.text: qsTr("Playback speed")
            }

            Item { Layout.fillWidth: true }

            IconButton {
                iconText: root.muted ? "◖" : "◕"
                tooltip: root.muted ? qsTr("Unmute") : qsTr("Mute")
                fontSize: 15
                onClicked: root.muteRequested()
            }

            Slider {
                id: volumeSlider
                objectName: "volumeSlider"
                from: 0.0
                to: 1.0
                value: root.muted ? 0 : root.volume
                Layout.preferredWidth: 96
                Layout.alignment: Qt.AlignVCenter
                // 辅助功能直接设置 value，静音时显示的 0 不能覆盖已保存音量。
                onValueChanged: {
                    if (enabled && !root.muted && Math.abs(value - root.volume) > 0.000001)
                        root.volumeRequested(value)
                }

                background: Rectangle {
                    x: volumeSlider.leftPadding
                    y: volumeSlider.topPadding + volumeSlider.availableHeight / 2 - height / 2
                    width: volumeSlider.availableWidth
                    height: 4
                    radius: 2
                    color: ComponentTheme.trackBg

                    Rectangle {
                        width: volumeSlider.visualPosition * parent.width
                        height: parent.height
                        radius: parent.radius
                        color: ComponentTheme.accent
                    }
                }

                handle: Rectangle {
                    x: volumeSlider.leftPadding + volumeSlider.visualPosition * (volumeSlider.availableWidth - width)
                    y: volumeSlider.topPadding + volumeSlider.availableHeight / 2 - height / 2
                    width: 12
                    height: 12
                    radius: 6
                    color: ComponentTheme.textPrimary
                    border.color: ComponentTheme.accent
                }
            }

            IconButton {
                visible: root.showPlaylistButton
                iconText: root.playlistOpen ? "☰" : "☷"
                tooltip: root.playlistOpen ? qsTr("Hide playlist") : qsTr("Show playlist")
                fontSize: 16
                onClicked: root.playlistRequested()
            }
        }
    }

    onPlaybackRateChanged: rateSelector.currentIndex = playbackRateIndex(playbackRate)

    function playbackRateIndex(rate) {
        for (let i = 0; i < rateSelector.model.length; ++i) {
            if (Math.abs(rateSelector.model[i].value - rate) < 0.0001)
                return i
        }
        return 2
    }

    function formatTime(ms) {
        if (ms <= 0 || isNaN(ms)) return "0:00"
        const s = Math.floor(ms / 1000)
        const h = Math.floor(s / 3600)
        const m = Math.floor((s % 3600) / 60)
        const sec = s % 60
        const mm = m.toString().padStart(2, "0")
        const ss = sec.toString().padStart(2, "0")
        return h > 0 ? (h + ":" + mm + ":" + ss) : (m + ":" + ss)
    }
}
