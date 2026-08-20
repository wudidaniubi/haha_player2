import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window

Window {
    id: logWindow
    visible: false
    title: "日志窗口"
    width: 900
    height: 620
    minimumWidth: 720
    minimumHeight: 480
    flags: Qt.Tool | Qt.WindowTitleHint | Qt.WindowCloseButtonHint

    color: "#0f172a"

    property string selectedMessage: ""

    // Close only hides, never destroys
    onClosing: {
        close.accepted = false
        visible = false
    }

    // ── content ──
    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 12
        spacing: 6

        // ── 第1行：标题 + 操作按钮 ──
        RowLayout {
            Text {
                text: "📋 日志窗口"
                color: "#deff9a"
                font.pixelSize: 15
                font.bold: true
            }
            Text {
                text: "(" + logController.logs.length + ")"
                color: "#64748b"
                font.pixelSize: 11
            }
            Item { Layout.fillWidth: true }
            Button {
                text: logController.paused ? "▶ 继续" : "⏸ 暂停"
                contentItem: Text { text: parent.text; color: "#f8fafc"; font.pixelSize: 10 }
                background: Rectangle {
                    implicitWidth: 56; implicitHeight: 24
                    color: logController.paused ? "#4ade80" : "#334155"; radius: 4
                }
                onClicked: logController.paused = !logController.paused
            }
            Button {
                text: "🗑 清空"
                contentItem: Text { text: parent.text; color: "#f8fafc"; font.pixelSize: 10 }
                background: Rectangle { implicitWidth: 50; implicitHeight: 24; color: "#334155"; radius: 4 }
                onClicked: {
                    logController.clear()
                    selectedMessage = ""
                }
            }
            Button {
                text: "✕ 关闭"
                contentItem: Text { text: parent.text; color: "#fca5a5"; font.pixelSize: 10 }
                background: Rectangle { implicitWidth: 50; implicitHeight: 24; color: "#334155"; radius: 4 }
                onClicked: logWindow.visible = false
            }
        }

        // ── 第2行：等级过滤 ──
        RowLayout {
            Text { text: "Level:"; color: "#64748b"; font.pixelSize: 11 }
            ComboBox {
                id: levelCombo
                model: ["debug", "info", "warn", "error"]
                currentIndex: 1
                Layout.preferredWidth: 90
                Layout.preferredHeight: 24
                onCurrentTextChanged: logController.minLevel = currentText
            }
            Item { Layout.fillWidth: true }
        }

        // ── 第3行：分类过滤 ──
        Flow {
            Layout.preferredHeight: 52
            Layout.fillWidth: true
            spacing: 4
            Repeater {
                model: logController.categories
                delegate: Rectangle {
                    width: catChipText.implicitWidth + 12
                    height: 22
                    radius: 4
                    color: logController.enabledCategories.indexOf(modelData) >= 0
                           ? "#334155" : "#1e293b"
                    border.color: logController.enabledCategories.indexOf(modelData) >= 0
                                  ? "#4ade80" : "#475569"
                    Text {
                        id: catChipText
                        anchors.centerIn: parent
                        text: modelData
                        color: "#94a3b8"
                        font.pixelSize: 10
                    }
                    MouseArea {
                        anchors.fill: parent
                        onClicked: {
                            var enabled = logController.enabledCategories.indexOf(modelData) >= 0
                            logController.setCategoryEnabled(modelData, !enabled)
                        }
                    }
                }
            }
        }

        // ── 第4行：ListView ──
        ListView {
            id: logListView
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            spacing: 1
            model: logController.logs

            delegate: Rectangle {
                width: logListView.width
                height: 24
                color: mouseArea.containsMouse ? "#1e293b" : "transparent"
                radius: 2

                RowLayout {
                    anchors.fill: parent
                    Text {
                        text: modelData.time
                        font.family: "Consolas"
                        font.pixelSize: 10
                        color: "#475569"
                        Layout.preferredWidth: 60
                    }
                    Text {
                        text: modelData.levelShort
                        font.pixelSize: 10
                        font.bold: modelData.levelShort === "ERR"
                        color: modelData.levelShort === "ERR" ? "#ef4444" :
                               modelData.levelShort === "WRN" ? "#eab308" :
                               modelData.levelShort === "DBG" ? "#475569" : "#94a3b8"
                        Layout.preferredWidth: 38
                    }
                    Text {
                        text: modelData.category
                        font.pixelSize: 10
                        color: "#64748b"
                        Layout.preferredWidth: 74
                    }
                    Text {
                        text: modelData.message
                        font.pixelSize: 10
                        color: modelData.levelShort === "ERR" ? "#fca5a5" :
                               modelData.levelShort === "WRN" ? "#fde68a" : "#cbd5e1"
                        Layout.fillWidth: true
                        elide: Text.ElideRight
                    }
                }

                MouseArea {
                    id: mouseArea
                    anchors.fill: parent
                    hoverEnabled: true
                    onClicked: selectedMessage = modelData.message
                }
            }

            onCountChanged: {
                if (!logController.paused) positionViewAtEnd()
            }
        }

        // ── 第5行：底部详情 ──
        Rectangle {
            Layout.fillWidth: true
            height: 28
            color: "#1e293b"
            radius: 4
            Text {
                anchors.fill: parent
                anchors.margins: 6
                text: selectedMessage || "点击日志行查看详情"
                color: selectedMessage ? "#cbd5e1" : "#475569"
                font.pixelSize: 10
                elide: Text.ElideRight
            }
        }
    }
}
