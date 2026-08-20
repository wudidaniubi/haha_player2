import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtMultimedia
import AppPlayer 1.0
Item {
    id: root
    // StackView manages size — use explicit fallback to avoid conflicting anchors
    width: parent ? parent.width : 1280
    height: parent ? parent.height : 720

    Rectangle {
        anchors.fill: parent
        color: "#020617"
    }

    property bool exitGuard: false

    function safeReleaseDComp(item) {
        if (!item) return
        if (item.releaseDComp) item.releaseDComp()
        item.visible = false
    }

    function safeExit() {
        if (exitGuard) return
        exitGuard = true
        liveController.clearPreviewRenderer()       // 1. 断 C++ 引用
        safeReleaseDComp(previewItem)               // 2. 释放 DComp native layer
        liveController.stopLive()                   // 3. 停止推流
        stackView.pop()
    }

    Component.onDestruction: {
        safeReleaseDComp(previewItem)
        liveController.clearPreviewRenderer()
    }

    // 返回按钮
    Button {
        anchors.top: parent.top; anchors.left: parent.left
        anchors.margins: 12
        z: 100
        text: "← 返回"
        flat: true
        contentItem: Text { text: parent.text; color: "#f8fafc"; font.pixelSize: 14 }
        background: Rectangle { radius: 8; color: "#1e293b"; border.color: "#334155"; border.width: 1 }
        onClicked: safeExit()
    }

    RowLayout {
        anchors.fill: parent
        anchors.margins: 20
        spacing: 20
        anchors.topMargin: 50

        // ==========================================
        // 📺 左侧：预览占位区
        // ==========================================
        Rectangle {
            Layout.fillWidth: true
            Layout.fillHeight: true
            color: "#000000"
            radius: 16
            border.color: "#1e293b"
            border.width: 2

            VideoRenderer {
                id: previewItem
                anchors.fill: parent
                Component.onCompleted: liveController.setPreviewRenderer(previewItem)
                Component.onDestruction: liveController.setPreviewRenderer(null)
            }

            // PIP 拖动层
            MouseArea {
                id: pipDragArea
                anchors.fill: parent
                property bool dragging: false
                property real dragOffX: 0; property real dragOffY: 0

                function toVideo(mx, my) {
                    var sx = liveController.outW / previewItem.width
                    var sy = liveController.outH / previewItem.height
                    return { x: mx * sx, y: my * sy }
                }

                onPressed: {
                    if (!liveController.pipEnabled) return
                    var v = toVideo(mouseX, mouseY)
                    if (v.x >= liveController.pipX && v.x <= liveController.pipX + liveController.pipW
                        && v.y >= liveController.pipY && v.y <= liveController.pipY + liveController.pipH) {
                        dragging = true
                        dragOffX = v.x - liveController.pipX
                        dragOffY = v.y - liveController.pipY
                    }
                }
                onReleased: { dragging = false }
                onPositionChanged: {
                    if (!dragging) return
                    var v = toVideo(mouseX, mouseY)
                    var nx = Math.round(v.x - dragOffX)
                    var ny = Math.round(v.y - dragOffY)
                    var ow = liveController.outW; var oh = liveController.outH
                    var pw = liveController.pipW; var ph = liveController.pipH
                    nx = Math.max(0, Math.min(ow - pw, nx))
                    ny = Math.max(0, Math.min(oh - ph, ny))
                    liveController.setRuntimePipRect(nx, ny, pw, ph)
                }
            }

            // LIVE 指示灯
            Rectangle {
                anchors.top: parent.top; anchors.left: parent.left
                anchors.margins: 20
                width: 180; height: 40
                color: "#1e293b"; opacity: 0.8; radius: 20; z: 20
                RowLayout {
                    anchors.fill: parent; anchors.margins: 10; spacing: 8
                    Rectangle {
                        width: 12; height: 12; radius: 6; color: "#ef4444"
                        SequentialAnimation on opacity {
                            loops: Animation.Infinite
                            NumberAnimation { to: 0.2; duration: 1000 }
                            NumberAnimation { to: 1.0; duration: 1000 }
                        }
                    }
                    Text { text: "LIVE"; color: "#f8fafc"; font.bold: true }
                    Text { text: "|"; color: "#475569" }
                    Text { text: liveController.outW + "×" + liveController.outH; color: "#94a3b8"; font.pixelSize: 12 }
                }
            }
        }

        // ==========================================
        // 🎥 右侧：直播推流控制台
        // ==========================================
        Rectangle {
            Layout.preferredWidth: 350
            Layout.fillHeight: true
            color: "#0f172a"
            radius: 16
            border.color: "#1e293b"
            border.width: 2

            ScrollView {
                anchors.fill: parent
                anchors.margins: 12
                ScrollBar.vertical.policy: ScrollBar.AsNeeded
                contentWidth: availableWidth

                ColumnLayout {
                    width: parent.width
                    spacing: 8

                    // ── 标题 ──
                    Text { text: "🎥 直播推流控制台"; color: "#f8fafc"; font.pixelSize: 18; font.bold: true }
                    Rectangle { Layout.fillWidth: true; height: 1; color: "#1e293b" }

                    // ── 📡 推流参数 ──
                    Text { text: "📡 推流参数"; color: "#deff9a"; font.pixelSize: 13; font.bold: true }
                    GridLayout { columns: 2; columnSpacing: 6; rowSpacing: 4
                        Text { text: "URL:"; color: "#94a3b8"; font.pixelSize: 11 }
                        TextField {
                            text: liveController.url; color: liveController.running ? "#64748b" : "#f8fafc"; font.pixelSize: 12
                            Layout.fillWidth: true; padding: 6
                            background: Rectangle { color: liveController.running ? "#334155" : "#1e293b"; radius: 6 }
                            onEditingFinished: liveController.url = text
                            enabled: !liveController.running
                        }
                        Text { text: "分辨率:"; color: "#94a3b8"; font.pixelSize: 11 }
                        RowLayout { spacing: 4
                            TextField {
                                text: liveController.outW; color: liveController.running ? "#64748b" : "#111827"; font.pixelSize: 12
                                horizontalAlignment: Text.AlignHCenter; Layout.preferredWidth: 70; padding: 4
                                background: Rectangle { color: liveController.running ? "#334155" : "#e2e8f0"; radius: 4 }
                                validator: IntValidator { bottom: 320; top: 3840 }
                                enabled: !liveController.running
                                onEditingFinished: { var v = parseInt(text); liveController.outW = (v >= 320 && v <= 3840) ? (v & ~1) : 1280 }
                            }
                            Text { text: "×"; color: "#94a3b8"; font.pixelSize: 12 }
                            TextField {
                                text: liveController.outH; color: liveController.running ? "#64748b" : "#111827"; font.pixelSize: 12
                                horizontalAlignment: Text.AlignHCenter; Layout.preferredWidth: 70; padding: 4
                                background: Rectangle { color: liveController.running ? "#334155" : "#e2e8f0"; radius: 4 }
                                validator: IntValidator { bottom: 200; top: 2160 }
                                enabled: !liveController.running
                                onEditingFinished: { var v = parseInt(text); liveController.outH = (v >= 200 && v <= 2160) ? (v & ~1) : 800 }
                            }
                        }
                        Text { text: "FPS:"; color: "#94a3b8"; font.pixelSize: 11 }
                        TextField {
                            text: liveController.fps; color: liveController.running ? "#64748b" : "#111827"; font.pixelSize: 12
                            horizontalAlignment: Text.AlignHCenter; Layout.preferredWidth: 60; padding: 4
                            background: Rectangle { color: liveController.running ? "#334155" : "#e2e8f0"; radius: 4 }
                            validator: IntValidator { bottom: 5; top: 60 }
                            enabled: !liveController.running
                            onEditingFinished: { var v = parseInt(text); liveController.fps = (v >= 5 && v <= 60) ? v : 30 }
                        }
                        Text { text: "码率:"; color: "#94a3b8"; font.pixelSize: 11 }
                        RowLayout { spacing: 4
                            TextField {
                                text: liveController.bitrateKbps; color: liveController.running ? "#64748b" : "#111827"; font.pixelSize: 12
                                horizontalAlignment: Text.AlignHCenter; Layout.preferredWidth: 75; padding: 4
                                background: Rectangle { color: liveController.running ? "#334155" : "#e2e8f0"; radius: 4 }
                                validator: IntValidator { bottom: 100; top: 20000 }
                                enabled: !liveController.running
                                onEditingFinished: { var v = parseInt(text); liveController.bitrateKbps = (v >= 100 && v <= 20000) ? v : 4000 }
                            }
                            Text { text: "kbps"; color: "#94a3b8"; font.pixelSize: 11 }
                        }
                        Text { text: "GOP:"; color: "#94a3b8"; font.pixelSize: 11 }
                        TextField {
                            text: liveController.gop; color: liveController.running ? "#64748b" : "#111827"; font.pixelSize: 12
                            horizontalAlignment: Text.AlignHCenter; Layout.preferredWidth: 60; padding: 4
                            background: Rectangle { color: liveController.running ? "#334155" : "#e2e8f0"; radius: 4 }
                            validator: IntValidator { bottom: 5; top: 120 }
                            enabled: !liveController.running
                            onEditingFinished: { var v = parseInt(text); liveController.gop = (v >= 5 && v <= 120) ? v : 15 }
                        }
                    }

                    // ── 🎙️ 音视频设置 ──
                    Rectangle { Layout.fillWidth: true; height: 1; color: "#334155" }
                    Text { text: "🎙️ 音视频设置"; color: "#deff9a"; font.pixelSize: 13; font.bold: true }
                    GridLayout { columns: 2; columnSpacing: 8; rowSpacing: 4
                        Text { text: "PIP:"; color: "#94a3b8"; font.pixelSize: 11 }
                        Switch {
                            id: pipSwitch
                            checked: pipLocal
                            onCheckedChanged: { pipLocal = checked; liveController.setRuntimePipEnabled(checked) }
                            property bool pipLocal: liveController.pipEnabled
                        }
                        Text { text: "Mic:"; color: "#94a3b8"; font.pixelSize: 11 }
                        Switch {
                            id: micSwitch
                            checked: micLocal
                            onCheckedChanged: { micLocal = checked; liveController.setRuntimeMicEnabled(checked) }
                            property bool micLocal: liveController.micEnabled
                        }
                        Text { text: "Gain:"; color: "#94a3b8"; font.pixelSize: 11 }
                        TextField {
                            text: liveController.micGain.toFixed(1); color: "#111827"; font.pixelSize: 11
                            horizontalAlignment: Text.AlignHCenter; Layout.preferredWidth: 50; padding: 4
                            background: Rectangle { color: "#e2e8f0"; radius: 4 }
                            onEditingFinished: { var v = parseFloat(text); liveController.micGain = (v >= 0 && v <= 5) ? v : 1.0 }
                        }
                        Text { text: "Gate:"; color: "#94a3b8"; font.pixelSize: 11 }
                        TextField {
                            text: liveController.noiseGate.toFixed(4); color: "#111827"; font.pixelSize: 11
                            horizontalAlignment: Text.AlignHCenter; Layout.preferredWidth: 55; padding: 4
                            background: Rectangle { color: "#e2e8f0"; radius: 4 }
                            onEditingFinished: { var v = parseFloat(text); liveController.noiseGate = (v >= 0 && v <= 0.1) ? v : 0.001 }
                        }
                        Text { text: "Pos X/Y:"; color: "#94a3b8"; font.pixelSize: 11 }
                        RowLayout { spacing: 4
                            TextField {
                                text: liveController.pipX; color: "#111827"; font.pixelSize: 11
                                horizontalAlignment: Text.AlignHCenter; Layout.preferredWidth: 55; padding: 4
                                background: Rectangle { color: "#e2e8f0"; radius: 4 }
                                validator: IntValidator { bottom: 0; top: 9999 }
                                onEditingFinished: { var v = parseInt(text) || 0; liveController.setRuntimePipRect(v, liveController.pipY, liveController.pipW, liveController.pipH) }
                            }
                            Text { text: "×"; color: "#94a3b8"; font.pixelSize: 11 }
                            TextField {
                                text: liveController.pipY; color: "#111827"; font.pixelSize: 11
                                horizontalAlignment: Text.AlignHCenter; Layout.preferredWidth: 55; padding: 4
                                background: Rectangle { color: "#e2e8f0"; radius: 4 }
                                validator: IntValidator { bottom: 0; top: 9999 }
                                onEditingFinished: { var v = parseInt(text) || 0; liveController.setRuntimePipRect(liveController.pipX, v, liveController.pipW, liveController.pipH) }
                            }
                        }
                        Text { text: "Size W/H:"; color: "#94a3b8"; font.pixelSize: 11 }
                        RowLayout { spacing: 4
                            TextField {
                                text: liveController.pipW; color: "#111827"; font.pixelSize: 11
                                horizontalAlignment: Text.AlignHCenter; Layout.preferredWidth: 55; padding: 4
                                background: Rectangle { color: "#e2e8f0"; radius: 4 }
                                validator: IntValidator { bottom: 80; top: 3840 }
                                onEditingFinished: { var v = parseInt(text) || 320; liveController.setRuntimePipRect(liveController.pipX, liveController.pipY, v, liveController.pipH) }
                            }
                            Text { text: "×"; color: "#94a3b8"; font.pixelSize: 11 }
                            TextField {
                                text: liveController.pipH; color: "#111827"; font.pixelSize: 11
                                horizontalAlignment: Text.AlignHCenter; Layout.preferredWidth: 55; padding: 4
                                background: Rectangle { color: "#e2e8f0"; radius: 4 }
                                validator: IntValidator { bottom: 60; top: 2160 }
                                onEditingFinished: { var v = parseInt(text) || 180; liveController.setRuntimePipRect(liveController.pipX, liveController.pipY, liveController.pipW, v) }
                            }
                        }
                    }

                    // ── 🎯 低码率预设 ──
                    Rectangle { Layout.fillWidth: true; height: 1; color: "#334155" }
                    Text { text: "🎯 低码率预设"; color: "#deff9a"; font.pixelSize: 13; font.bold: true }
                    Flow { spacing: 6; Layout.fillWidth: true
                        Button {
                            text: "流畅 854×480"; enabled: !liveController.running
                            contentItem: Text { text: parent.text; color: "#0f172a"; font.pixelSize: 10; font.bold: true; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                            background: Rectangle { implicitWidth: 100; implicitHeight: 28; color: "#93c5fd"; radius: 6 }
                            onClicked: liveController.applyPreset("smooth")
                        }
                        Button {
                            text: "标清 960×540"; enabled: !liveController.running
                            contentItem: Text { text: parent.text; color: "#0f172a"; font.pixelSize: 10; font.bold: true; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                            background: Rectangle { implicitWidth: 100; implicitHeight: 28; color: "#a5b4fc"; radius: 6 }
                            onClicked: liveController.applyPreset("sd")
                        }
                        Button {
                            text: "局域网 1280×720"; enabled: !liveController.running
                            contentItem: Text { text: parent.text; color: "#0f172a"; font.pixelSize: 10; font.bold: true; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                            background: Rectangle { implicitWidth: 110; implicitHeight: 28; color: "#c4b5fd"; radius: 6 }
                            onClicked: liveController.applyPreset("lan")
                        }
                    }

                    // ── 控制按钮 ──
                    Rectangle { Layout.fillWidth: true; height: 1; color: "#334155" }
                    RowLayout { spacing: 10
                        Button {
                            text: "▶ Start Live"; enabled: !liveController.running
                            contentItem: Text { text: parent.text; color: "#0f172a"; font.bold: true; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                            background: Rectangle { implicitWidth: 140; implicitHeight: 42; color: "#deff9a"; radius: 8; opacity: parent.enabled ? 1 : 0.4 }
                            onClicked: {
                            liveController.startLive()
                            danmakuServer.startServer(8081)  // 主播端自动启动弹幕服务器
                        }
                        }
                        Button {
                            text: "⏹ Stop Live"; enabled: liveController.running
                            contentItem: Text { text: parent.text; color: "#f8fafc"; font.bold: true; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                            background: Rectangle { implicitWidth: 140; implicitHeight: 42; color: "#ef4444"; radius: 8; opacity: parent.enabled ? 1 : 0.4 }
                            onClicked: liveController.stopLive()
                        }
                    }

                    // ── 📊 运行状态 ──
                    Rectangle { Layout.fillWidth: true; height: 1; color: "#334155" }
                    Text { text: "📊 运行状态"; color: "#deff9a"; font.pixelSize: 13; font.bold: true }
                    Text {
                        text: liveController.stateText
                        color: liveController.running ? "#4ade80" : "#f8fafc"
                        font.pixelSize: 14; font.bold: true
                    }
                    Text {
                        text: liveController.lastError || "—"
                        color: "#ef4444"; font.pixelSize: 11; wrapMode: Text.Wrap
                        Layout.fillWidth: true
                    }
                    GridLayout { columns: 2; columnSpacing: 8; rowSpacing: 4
                        Text { text: "encFps:"; color: "#94a3b8"; font.pixelSize: 11 }
                        Text { text: liveController.encFps; color: "#f8fafc"; font.pixelSize: 11 }
                        Text { text: "audioWr:"; color: "#94a3b8"; font.pixelSize: 11 }
                        Text { text: liveController.audioWr + "/s"; color: "#f8fafc"; font.pixelSize: 11 }
                        Text { text: "A-V:"; color: "#94a3b8"; font.pixelSize: 11 }
                        Text { text: liveController.avDiff + "ms"; color: "#f8fafc"; font.pixelSize: 11 }
                        Text { text: "Queue:"; color: "#94a3b8"; font.pixelSize: 11 }
                        Text { text: liveController.queueSize; color: "#f8fafc"; font.pixelSize: 11 }
                    }

                }
            }
        }
    }
}
