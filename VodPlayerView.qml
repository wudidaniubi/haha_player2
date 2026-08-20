import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import AppPlayer 1.0

Rectangle {
    id: playerRoot
    color: "#000000"

    property string videoUrl: ""
    property string videoTitle: "正在播放"
    property int totalDuration: 0
    property int currentPos: 0
    property bool isPlaying: false
    property bool isPaused: false
    property bool controlsVisible: true
    property double currentSpeed: 1.0
    property var speedValues: [0.5, 0.75, 1.0, 1.25, 1.5, 2.0]

    // Seek gesture: commit on release only
    property bool seekGestureActive: false
    property bool seekGestureMoved: false
    property int  seekGestureTargetSec: 0
    property int  seekGestureStartSec: 0

    function formatTime(seconds) {
        if (seconds < 0) seconds = 0;
        let m = Math.floor(seconds / 60);
        let s = Math.floor(seconds % 60);
        return (m < 10 ? "0" + m : m) + ":" + (s < 10 ? "0" + s : s);
    }

    Timer {
        id: hideControlsTimer
        interval: 3000
        onTriggered: controlsVisible = false
    }

    Component.onCompleted: {
        console.log("【播放页】准备就绪，绑定画布并开始拉流: " + videoUrl);
        VodController.setRenderItem(glVideoItem);
        VodController.startPlayVod(videoUrl);
    }

    Component.onDestruction: {
        VodController.clearVideoRenderer()
        if (typeof glVideoItem !== "undefined" && glVideoItem.releaseDComp) glVideoItem.releaseDComp()
        VodController.suspendPlay()
    }

    focus: true
    Keys.onPressed: function(event) {
        if (event.key === Qt.Key_Space) {
            VodController.togglePause();
            controlsVisible = true; hideControlsTimer.restart();
            event.accepted = true;
        } else if (event.key === Qt.Key_Left && isPlaying) {
            VodController.seekRelativeTagged(-5, "keyLeft");
            controlsVisible = true; hideControlsTimer.restart();
            event.accepted = true;
        } else if (event.key === Qt.Key_Right && isPlaying) {
            VodController.seekRelativeTagged(5, "keyRight");
            controlsVisible = true; hideControlsTimer.restart();
            event.accepted = true;
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // 1. 顶部返回导航栏
        Rectangle {
            id: topBar
            Layout.fillWidth: true
            Layout.preferredHeight: 50
            color: "#1a1a1a"
            opacity: controlsVisible ? 1.0 : 0.0
            Behavior on opacity { NumberAnimation { duration: 300 } }

            Button {
                text: "← 返回主页"
                width: 100; height: 36
                anchors.verticalCenter: parent.verticalCenter
                anchors.left: parent.left; anchors.leftMargin: 15
                onClicked: { VodController.clearVideoRenderer(); if (typeof glVideoItem !== "undefined" && glVideoItem.releaseDComp) glVideoItem.releaseDComp(); glVideoItem.visible = false; VodController.suspendPlay(); stackView.pop(); }
            }
            Text {
                text: videoTitle; color: "white"; font.pixelSize: 16
                anchors.centerIn: parent
            }
        }

        // 2. 视频渲染区 (透明让 DComp 穿透)
        Rectangle {
            id: videoRenderArea
            Layout.fillWidth: true
            Layout.fillHeight: true
            color: "transparent"

            VideoRenderer {
                id: glVideoItem
                objectName: "glVideoItem"
                anchors.fill: parent
            }

            MouseArea {
                anchors.fill: parent
                hoverEnabled: true
                onClicked: { controlsVisible = !controlsVisible; if (controlsVisible) hideControlsTimer.restart(); }
                onPositionChanged: { controlsVisible = true; hideControlsTimer.restart(); }
            }

            // 暂停图标
            Rectangle {
                width: 90; height: 90; radius: 45
                color: "#88000000"
                anchors.centerIn: parent
                visible: isPaused
                Row {
                    anchors.centerIn: parent; spacing: 12
                    Rectangle { width: 10; height: 38; color: "white"; radius: 2 }
                    Rectangle { width: 10; height: 38; color: "white"; radius: 2 }
                }
            }
        }

        // 3. 底部控制栏
        Rectangle {
            id: bottomControlBar
            Layout.fillWidth: true
            Layout.preferredHeight: 60
            color: "#1a1a1a"
            opacity: controlsVisible ? 1.0 : 0.0
            Behavior on opacity { NumberAnimation { duration: 300 } }

            RowLayout {
                anchors.fill: parent; anchors.margins: 15; spacing: 15

                Button {
                    text: isPaused ? "▶ 继续" : "|| 暂停"
                    Layout.preferredWidth: 80; Layout.preferredHeight: 30
                    onClicked: { VodController.togglePause(); }
                }

                Text { text: formatTime(currentPos); color: "white"; font.pixelSize: 14 }

                Slider {
                    id: progressSlider
                    Layout.fillWidth: true
                    from: 0; to: totalDuration > 0 ? totalDuration : 100; value: currentPos
                    background: Rectangle {
                        x: progressSlider.leftPadding; y: progressSlider.topPadding + (progressSlider.availableHeight - height) / 2
                        width: progressSlider.availableWidth; height: 4; radius: 2; color: "#555555"
                        Rectangle { width: progressSlider.visualPosition * parent.width; height: parent.height; color: "white"; radius: 2 }
                    }
                    handle: Rectangle {
                        x: progressSlider.leftPadding + progressSlider.visualPosition * (progressSlider.availableWidth - width)
                        y: progressSlider.topPadding + (progressSlider.availableHeight - height) / 2
                        implicitWidth: 14; implicitHeight: 14; radius: 7
                        color: progressSlider.pressed ? "#cccccc" : "white"
                    }
                    onPressedChanged: {
                        if (pressed) {
                            seekGestureActive = true
                            seekGestureMoved = false
                            seekGestureStartSec = Math.floor(value)
                            seekGestureTargetSec = seekGestureStartSec
                            VodController.diagSeekGestureBegin("sliderCommit")
                        } else if (seekGestureActive) {
                            const targetSec = Math.floor(value)
                            seekGestureTargetSec = targetSec
                            if (seekGestureMoved && seekGestureTargetSec !== seekGestureStartSec) {
                                VodController.seekToTagged(seekGestureTargetSec, "sliderCommit")
                            }
                            VodController.diagSeekGestureEnd("sliderCommit")
                            seekGestureActive = false
                            seekGestureMoved = false
                        }
                    }
                    onMoved: {
                        seekGestureMoved = true
                        seekGestureTargetSec = Math.floor(value)
                        currentPos = seekGestureTargetSec
                    }
                }

                Text { text: formatTime(totalDuration); color: "white"; font.pixelSize: 14 }

                // 音量控制
                Text { text: "🔊"; color: "white"; font.pixelSize: 14 }
                Slider {
                    id: volumeSlider; Layout.preferredWidth: 100; from: 0.0; to: 1.0; value: 1.0
                    background: Rectangle {
                        x: volumeSlider.leftPadding; y: volumeSlider.topPadding + (volumeSlider.availableHeight - height) / 2
                        width: volumeSlider.availableWidth; height: 4; radius: 2; color: "#555555"
                        Rectangle { width: volumeSlider.visualPosition * parent.width; height: parent.height; color: "white"; radius: 2 }
                    }
                    handle: Rectangle {
                        x: volumeSlider.leftPadding + volumeSlider.visualPosition * (volumeSlider.availableWidth - width)
                        y: volumeSlider.topPadding + (volumeSlider.availableHeight - height) / 2
                        implicitWidth: 14; implicitHeight: 14; radius: 7; color: volumeSlider.pressed ? "#cccccc" : "white"
                    }
                    onMoved: { VodController.setVolume(value); }
                }

                // 倍速按钮
                RowLayout {
                    spacing: 2
                    Repeater {
                        model: playerRoot.speedValues
                        Button {
                            text: modelData + "×"
                            implicitWidth: 38; implicitHeight: 26
                            background: Rectangle {
                                color: playerRoot.currentSpeed === modelData ? "#0078d4" : "#3a3a3a"
                                radius: 4
                            }
                            contentItem: Text {
                                text: modelData + "×"
                                color: "white"
                                font.pixelSize: 12
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                            }
                            onClicked: {
                                VodController.setSpeed(modelData);
                                playerRoot.currentSpeed = modelData;
                            }
                        }
                    }
                }

                // 音轨切换
                ComboBox {
                    id: audioTrackCombo
                    Layout.preferredWidth: 120
                    model: []
                    visible: true  // >1 轨时出切换选项，单轨时灰色禁用
                    enabled: model.length > 1
                    onActivated: VodController.switchAudioTrack(index)
                }
            }
        }
    }

    Connections {
        target: VodController
        function onAudioTracksReady(tracks) { audioTrackCombo.model = tracks; }
    }

    // 4. 音量滑条已移至底部控制栏（避免被子窗口覆盖）

    Connections {
        target: VodController
        function onFetchFailed(errorMsg) { /* ignore */ }
        function onDurationReady(totalSecs) { totalDuration = totalSecs; isPlaying = true; }
        function onPositionChanged(currentSec) { if (!progressSlider.pressed) currentPos = currentSec; }
        function onPausedStateChanged(pausedState) { isPaused = pausedState; }
    }
}
