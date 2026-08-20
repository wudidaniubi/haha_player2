import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import AppPlayer 1.0

Rectangle {
    id: root
    color: "#020617"

    property string lvState: "idle"
    function btnPlayEnabled() { return lvState === "idle" || lvState === "error" }
    function btnStopEnabled() { return lvState === "opening" || lvState === "playing" }
    function doPlay() {
        if (!btnPlayEnabled()) return
        lvState = "opening"; liveError = ""
        VodController.setRenderItem(glVideoItem); VodController.startPlayVod(urlInput.text)
    }
    function doStop() {
        if (!btnStopEnabled()) return
        lvState = "stopping"; VodController.stopPlayVod(); stopDoneTimer.start()
    }
    function safeExit() {
        if (exitGuard) return
        exitGuard = true
        VodController.clearVideoRenderer()
        if (typeof glVideoItem !== "undefined" && glVideoItem.releaseDComp) glVideoItem.releaseDComp()
        glVideoItem.visible = false
        if (lvState === "opening" || lvState === "playing") VodController.stopPlayVod()
        danmakuClient.disconnectFromServer()
        stackView.pop()
    }
    function autoConnectDanmaku() {
        var rt = urlInput.text  // rtmp://host:port/app/stream
        var host = "localhost"
        var m = rt.match(/rtmp:\/\/([^:\/]+)/)
        if (m && m[1]) host = m[1]
        danmakuClient.connectToServer(host, 8081)
    }

    property string liveError: ""
    property bool exitGuard: false

    Timer { id: stopDoneTimer; interval: 500; onTriggered: { if (lvState === "stopping") lvState = "idle" } }
    Component.onCompleted: autoConnectDanmaku()
    Component.onDestruction: { if (exitGuard) return; VodController.clearVideoRenderer(); if (typeof glVideoItem !== "undefined" && glVideoItem.releaseDComp) glVideoItem.releaseDComp(); if (lvState === "opening" || lvState === "playing") VodController.stopPlayVod(); danmakuClient.disconnectFromServer() }

    Connections {
        target: VodController
        function onFetchFailed(msg) {
            var m = msg || ""; if (m.indexOf("分类") >= 0) return
            if (lvState !== "opening" && lvState !== "playing") return
            lvState = "error"; liveError = msg || "Connection failed"
        }
        function onPositionChanged() { if (lvState === "opening") lvState = "playing" }
    }

    // 返回
    Button {
        anchors.top: parent.top; anchors.left: parent.left; anchors.margins: 12; z: 100
        text: "← 返回"; flat: true
        contentItem: Text { text: parent.text; color: "#f8fafc"; font.pixelSize: 14 }
        background: Rectangle { radius: 8; color: "#1e293b"; border.color: "#334155"; border.width: 1 }
        onClicked: safeExit()
    }

    // 顶部栏
    Rectangle {
        id: topBar
        anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right
        anchors.topMargin: 50; anchors.leftMargin: 20; anchors.rightMargin: 20
        height: 56; radius: 12; color: "#0f172a"; border.color: "#1e293b"; border.width: 1
        RowLayout {
            anchors.fill: parent; anchors.margins: 10; spacing: 10
            Text { text: "RTMP URL:"; color: "#94a3b8"; font.pixelSize: 13 }
            TextField {
                id: urlInput; text: "rtmp://localhost/live/test"
                color: "#f8fafc"; font.pixelSize: 13; Layout.fillWidth: true; padding: 8
                background: Rectangle { color: "#1e293b"; radius: 6 }
                enabled: lvState === "idle" || lvState === "error"
            }
            Button {
                text: lvState === "opening" ? "..." : "▶ Play Live"
                enabled: btnPlayEnabled()
                contentItem: Text { text: parent.text; color: "#0f172a"; font.pixelSize: 12; font.bold: true; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                background: Rectangle { implicitWidth: 110; implicitHeight: 38; color: "#deff9a"; radius: 8; opacity: parent.enabled ? 1 : 0.4 }
                onClicked: doPlay()
            }
            Button {
                text: lvState === "stopping" ? "..." : "⏹ Stop"
                enabled: btnStopEnabled()
                contentItem: Text { text: parent.text; color: "#f8fafc"; font.pixelSize: 12; font.bold: true; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                background: Rectangle { implicitWidth: 80; implicitHeight: 38; color: "#ef4444"; radius: 8; opacity: parent.enabled ? 1 : 0.4 }
                onClicked: doStop()
            }
        }
    }

    // 主体
    RowLayout {
        anchors.top: topBar.bottom; anchors.left: parent.left; anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: 20; anchors.topMargin: 12; anchors.bottomMargin: 12
        spacing: 12

        // 视频区
        Rectangle {
            Layout.fillWidth: true; Layout.fillHeight: true
            color: "#000000"; radius: 12
            border.color: "#1e293b"; border.width: 1
            clip: true

            GlVideoRenderer { id: glVideoItem; anchors.fill: parent }

            // 漂浮弹幕层（必须在 VideoRenderer 之后声明）
            Item {
                id: danmakuOverlay
                anchors.fill: parent; anchors.margins: 10
                z: 10
                property int laneH: 32; property int lanes: Math.floor(height / laneH)
                property var laneFree: []

                Component.onCompleted: { for (var i = 0; i < lanes; i++) laneFree[i] = 0 }

                function shoot(user, text) {
                    var lane = -1
                    var now = Date.now()
                    for (var i = 0; i < lanes; i++) { if (now > laneFree[i]) { lane = i; break } }
                    if (lane < 0) return
                    laneFree[lane] = now + 5000  // 5s 后该轨道可用
                    var txt = (user ? "<" + user + "> " : "") + text
                    var obj = danmakuFloater.createObject(danmakuOverlay, {
                        "text": txt, "y": lane * laneH + 4, "laneIdx": lane
                    })
                    if (obj) obj.start()
                }
            }

            Component {
                id: danmakuFloater
                Text {
                    property int laneIdx: 0
                    color: "#ffffff"; font.pixelSize: 18; font.bold: true
                    style: Text.Outline; styleColor: "#000000"
                    x: danmakuOverlay.width
                    function start() {
                        var dur = 5000 + Math.random() * 2000
                        anim.to = -width - 10; anim.duration = dur; anim.start()
                    }
                    NumberAnimation on x {
                        id: anim; running: false
                        onStopped: {
                            danmakuOverlay.laneFree[laneIdx] = Date.now()
                            destroy()
                        }
                    }
                }
            }
        }

        // 右侧面板
        Rectangle {
            Layout.preferredWidth: 320; Layout.fillHeight: true
            color: "#0f172a"; radius: 12; border.color: "#1e293b"; border.width: 1
            ColumnLayout {
                anchors.fill: parent; anchors.margins: 12; spacing: 8

                Text {
                    text: { if (lvState==="idle") "State: Idle"
                            else if (lvState==="opening") "State: Opening..."
                            else if (lvState==="playing") "State: Playing"
                            else if (lvState==="stopping") "State: Stopping..."
                            else "State: Error" }
                    color: lvState === "playing" ? "#4ade80" : lvState === "error" ? "#ef4444" : "#f8fafc"
                    font.pixelSize: 13
                }
                Text { text: liveError || "—"; color: "#ef4444"; font.pixelSize: 11; Layout.fillWidth: true; elide: Text.ElideRight }

                Rectangle { Layout.fillWidth: true; height: 1; color: "#334155" }

                Text {
                    text: danmakuClient.connected ? "💬 弹幕 ✅" : "💬 弹幕 ⚫"
                    color: danmakuClient.connected ? "#4ade80" : "#64748b"; font.pixelSize: 12; font.bold: true
                }
                Button {
                    text: "Reconnect"; Layout.preferredHeight: 24
                    contentItem: Text { text: parent.text; color: "#f8fafc"; font.pixelSize: 10; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                    background: Rectangle { color: "#334155"; radius: 4 }
                    onClicked: autoConnectDanmaku()
                }

                ListView {
                    id: danmakuList; Layout.fillWidth: true; Layout.fillHeight: true; clip: true; spacing: 6
                    model: ListModel { id: danmakuModel }
                    delegate: Row {
                        spacing: 4
                        Text { text: user; color: "#deff9a"; font.pixelSize: 11; font.bold: true }
                        Text { text: msg; color: "#f8fafc"; font.pixelSize: 11; width: danmakuList.width - 70; wrapMode: Text.WordWrap }
                    }
                    onCountChanged: positionViewAtEnd()
                }

                RowLayout { spacing: 6
                    TextField {
                        id: danmakuInput; Layout.fillWidth: true; placeholderText: "输入弹幕..."
                        color: "#f8fafc"; font.pixelSize: 12; padding: 6
                        background: Rectangle { color: "#1e293b"; radius: 6; border.color: danmakuInput.activeFocus ? "#deff9a" : "transparent" }
                        Keys.onReturnPressed: sendDanmaku()
                    }
                    Button {
                        text: "发送"; enabled: danmakuInput.text.trim() !== "" && danmakuClient.connected
                        contentItem: Text { text: parent.text; color: "#0f172a"; font.pixelSize: 12; font.bold: true; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                        background: Rectangle { implicitWidth: 50; implicitHeight: 34; color: "#deff9a"; radius: 6; opacity: parent.enabled ? 1 : 0.4 }
                        onClicked: sendDanmaku()
                    }
                }
            }
        }
    }

    function sendDanmaku() {
        var txt = danmakuInput.text.trim()
        if (txt === "") return
        if (danmakuClient.connected) {
            danmakuClient.sendDanmaku("", txt)
        }
        danmakuInput.text = ""
    }

    Connections {
        target: danmakuClient
        function onDanmakuReceived(user, text, timeStr) {
            danmakuModel.append({ user: user, msg: text })
            danmakuOverlay.shoot(user, text)
        }
    }
}
