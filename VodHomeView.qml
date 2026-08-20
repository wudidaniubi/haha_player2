import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Dialogs

Rectangle {
    id: homeRoot
    gradient: Gradient {
        GradientStop { position: 0.0; color: "#E8EEF8" }
        GradientStop { position: 0.55; color: "#DEE5F2" }
        GradientStop { position: 1.0; color: "#D5DEEB" }
    }

    // Log popup
    LogWindow { id: logWindow }

    // 视频列表数据
    property var videoListModel: []
    property string currentCategory: "全部"
    property bool compactHeader: homeRoot.width < 1050

    // ── 背景装饰光斑 ──
    Rectangle {
        width: 330; height: 330; radius: 165
        color: "#C4B8E8"; opacity: 0.35
        anchors.right: parent.right; anchors.top: parent.top
        anchors.rightMargin: -105; anchors.topMargin: -95
    }
    Rectangle {
        width: 300; height: 300; radius: 150
        color: "#A8C4E8"; opacity: 0.40
        anchors.left: parent.left; anchors.bottom: parent.bottom
        anchors.leftMargin: -110; anchors.bottomMargin: -110
    }
    Rectangle {
        width: 360; height: 360; radius: 180
        color: "#D8C4E0"; opacity: 0.18
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.verticalCenter: parent.verticalCenter
        anchors.horizontalCenterOffset: 120
        anchors.verticalCenterOffset: -50
        visible: homeRoot.width >= 1000
    }

    // 页面加载
    Component.onCompleted: {
        VodController.fetchCategories();
        VodController.fetchVideoUrl("");
    }

    // 分类
    Connections {
        target: VodController
        function onCategoriesReady(categories) {
            catModel.clear();
            catModel.append({ name: "全部" });
            for (var i = 0; i < categories.length; i++) {
                catModel.append({ name: categories[i] });
            }
        }
    }

    // 视频列表
    Connections {
        target: VodController
        function onVideoListReady(list) {
            videoListModel = list;
        }
    }

    // ── 轻量工具按钮组件 ──
    component HomeToolButton: Rectangle {
        id: buttonRoot
        required property string title
        property string iconText: ""
        signal clicked()

        implicitHeight: 38
        implicitWidth: contentRow.implicitWidth + 26

        radius: 9
        color: mouseArea.pressed ? "#D4DBE8"
             : mouseArea.containsMouse ? "#DEE4F0"
             : "#E8ECF4"
        border.width: 1
        border.color: mouseArea.containsMouse ? "#BCC5D6" : "#CFD6E3"

        Behavior on color { ColorAnimation { duration: 100 } }

        RowLayout {
            id: contentRow
            anchors.centerIn: parent
            spacing: 7
            Item {
                Layout.preferredWidth: 18; Layout.preferredHeight: 18
                Text {
                    anchors.centerIn: parent
                    text: buttonRoot.iconText
                    font.pixelSize: 15
                }
            }
            Text {
                text: buttonRoot.title
                font.pixelSize: 14; font.weight: Font.Medium
                color: "#5E6C84"
                verticalAlignment: Text.AlignVCenter
            }
        }

        MouseArea {
            id: mouseArea
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: buttonRoot.clicked()
        }
    }

    // ━━━━━━━━━━━━━━━━━━━━━━━━━━
    // Header
    // ━━━━━━━━━━━━━━━━━━━━━━━━━━
    Rectangle {
        id: header
        width: parent.width
        height: compactHeader ? 80 : 86
        z: 2
        color: "#EDF0F7"
        border.width: 1; border.color: "#D3DAE6"

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: compactHeader ? 18 : 32
            anchors.rightMargin: compactHeader ? 18 : 32
            spacing: compactHeader ? 14 : 24

            // 品牌区
            RowLayout {
                spacing: 10
                Layout.alignment: Qt.AlignVCenter
                Layout.minimumWidth: compactHeader ? 160 : 220
                Layout.preferredWidth: compactHeader ? 180 : 250

                Text {
                    text: "✨"; font.pixelSize: 24
                    visible: !compactHeader
                }
                Text {
                    text: "haha视频"
                    font.pixelSize: 28; font.weight: Font.Bold
                    color: "#1F2A44"
                }
                Text {
                    text: "✨"; font.pixelSize: 24
                    visible: !compactHeader
                }
            }

            // 主导航
            RowLayout {
                spacing: 12
                Layout.alignment: Qt.AlignVCenter

                Rectangle {
                    id: navPusher
                    implicitHeight: 44
                    implicitWidth: pusherRow.implicitWidth + 32
                    radius: 10
                    color: pusherMouse.pressed ? "#E3DEF5"
                         : pusherMouse.containsMouse ? "#F0ECFA"
                         : "#F6F4FB"
                    border.width: 1
                    border.color: pusherMouse.containsMouse ? "#B7A8E7" : "#D8DFEB"

                    RowLayout {
                        id: pusherRow
                        anchors.centerIn: parent; spacing: 8
                        Text { text: "🎥"; font.pixelSize: 18 }
                        Text {
                            text: "直播推流"; font.pixelSize: compactHeader ? 14 : 15
                            font.weight: Font.DemiBold
                            color: pusherMouse.containsMouse ? "#6551B5" : "#3E4860"
                        }
                    }
                    MouseArea {
                        id: pusherMouse
                        anchors.fill: parent; hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: stackView.push("MainRoomView.qml")
                    }
                }

                Rectangle {
                    implicitHeight: 44
                    implicitWidth: watcherRow.implicitWidth + 32
                    radius: 10
                    color: watcherMouse.pressed ? "#E3DEF5"
                         : watcherMouse.containsMouse ? "#F0ECFA"
                         : "#F6F4FB"
                    border.width: 1
                    border.color: watcherMouse.containsMouse ? "#B7A8E7" : "#D8DFEB"

                    RowLayout {
                        id: watcherRow
                        anchors.centerIn: parent; spacing: 8
                        Text { text: "👀"; font.pixelSize: 18 }
                        Text {
                            text: "观看直播"; font.pixelSize: compactHeader ? 14 : 15
                            font.weight: Font.DemiBold
                            color: watcherMouse.containsMouse ? "#6551B5" : "#3E4860"
                        }
                    }
                    MouseArea {
                        id: watcherMouse
                        anchors.fill: parent; hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: stackView.push("LiveWatchRoomView.qml")
                    }
                }
            }

            // 弹性空间
            Item { Layout.fillWidth: true }

            // 工具入口
            RowLayout {
                spacing: 8
                Layout.alignment: Qt.AlignVCenter | Qt.AlignRight

                HomeToolButton {
                    title: "日志"; iconText: "📋"
                    onClicked: {
                        logWindow.visible = true
                        logWindow.showNormal()
                        logWindow.raise()
                        logWindow.requestActivate()
                    }
                }

                HomeToolButton {
                    title: "下载"; iconText: "⬇"
                    onClicked: downloadPane.visible = !downloadPane.visible
                }

                HomeToolButton {
                    title: "本地文件"; iconText: "🎞"
                    onClicked: fileDialog.open()
                }
            }
        }

        // 底部分隔线
        Rectangle {
            anchors.left: parent.left; anchors.right: parent.right
            anchors.bottom: parent.bottom
            height: 1; color: "#D3DAE6"
        }
    }

    // ━━━━━━━━━━━━━━━━━━━━━━━━━━
    // 分类导航
    // ━━━━━━━━━━━━━━━━━━━━━━━━━━
    Rectangle {
        id: categoryBar
        width: parent.width; height: 48
        anchors.top: header.bottom
        color: "#DEE4EF"

        ListView {
            id: categoryNav
            anchors.fill: parent; anchors.leftMargin: 20
            orientation: ListView.Horizontal; spacing: 12
            model: ListModel { id: catModel }

            delegate: Button {
                id: btn
                text: name; flat: true
                font.pixelSize: 13; font.bold: true
                topPadding: 7; bottomPadding: 7
                leftPadding: 18; rightPadding: 18

                property bool isActive: homeRoot.currentCategory === name

                contentItem: Text {
                    text: btn.text; font: btn.font
                    color: btn.isActive ? "#ffffff" : (btn.hovered ? "#6551B5" : "#5A6A88")
                    horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter
                }
                background: Rectangle {
                    radius: 16
                    color: btn.isActive ? "#8067D8" : (btn.hovered ? "#EBF1F8" : "#DFE6F0")
                    border.width: btn.isActive ? 1.5 : 0.5
                    border.color: btn.isActive ? "#9B86E6" : "#C7D3E2"
                }
                onClicked: {
                    homeRoot.currentCategory = name;
                    VodController.fetchVideoUrl(name === "全部" ? "" : name);
                }
            }
        }
    }

    // ━━━━━━━━━━━━━━━━━━━━━━━━━━
    // 视频网格
    // ━━━━━━━━━━━━━━━━━━━━━━━━━━
    GridView {
        id: videoGrid
        anchors.top: categoryBar.bottom
        anchors.left: parent.left; anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: 16; anchors.topMargin: 12
        cellWidth: 264; cellHeight: 210; clip: true
        model: videoListModel

        delegate: Rectangle {
            id: card
            width: 248; height: 190
            color: "#FFFFFF"; radius: 12
            border.color: "#E1E7F0"; border.width: 0.5

            MouseArea {
                id: cardMouse
                anchors.fill: parent; hoverEnabled: true
                onClicked: {
                    stackView.push("VodPlayerView.qml", {
                        "videoUrl": modelData.play_url,
                        "videoTitle": modelData.title
                    });
                }
            }

            Rectangle {
                id: cover
                width: parent.width - 8; height: 135
                anchors.top: parent.top; anchors.topMargin: 4
                anchors.horizontalCenter: parent.horizontalCenter
                radius: 10
                gradient: Gradient {
                    GradientStop { position: 0.0; color: "#E8E0F2" }
                    GradientStop { position: 1.0; color: "#D8DDE8" }
                }

                Rectangle {
                    width: 48; height: 48; radius: 24
                    color: "#D08067D8"
                    border.color: "#B7A8E7"; border.width: 2
                    anchors.centerIn: parent
                    Text {
                        text: "▶"; color: "#FFFFFF"; font.pixelSize: 20
                        anchors.centerIn: parent; anchors.leftMargin: 3
                    }
                }
                Rectangle {
                    width: parent.width; height: 36
                    anchors.bottom: parent.bottom; radius: 10
                    gradient: Gradient {
                        GradientStop { position: 0.0; color: "transparent" }
                        GradientStop { position: 1.0; color: "#88D8DFEC" }
                    }
                }
            }

            Text {
                text: (cardMouse.containsMouse ? "🎬 " : "") + modelData.title
                color: cardMouse.containsMouse ? "#6551B5" : "#253047"
                font.pixelSize: 13; font.bold: cardMouse.containsMouse
                anchors.top: cover.bottom; anchors.topMargin: 8
                anchors.left: parent.left; anchors.right: parent.right
                anchors.leftMargin: 10; anchors.rightMargin: 10
                elide: Text.ElideRight; maximumLineCount: 1
            }

            Behavior on scale { NumberAnimation { duration: 180; easing.type: Easing.OutBack } }
            scale: cardMouse.containsMouse ? 1.04 : 1.0
        }
    }

    // ── 对话框 ──
    FileDialog {
        id: fileDialog
        title: "选择视频文件"
        nameFilters: ["视频文件 (*.mp4 *.mkv *.avi *.mov *.flv *.wmv *.webm)", "所有文件 (*)"]
        onAccepted: {
            let filePath = selectedFile.toString().replace("file:///", "");
            stackView.push("VodPlayerView.qml", {
                "videoUrl": filePath,
                "videoTitle": selectedFile.fileName || "本地视频"
            });
        }
    }

    DownloadPane {
        id: downloadPane
        visible: false
        anchors.centerIn: parent
        z: 10
    }
}
