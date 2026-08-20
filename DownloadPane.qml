import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Dialogs

Rectangle {
    id: root
    color: "#1a1028"
    radius: 12
    border.color: "#5a3f7a"
    border.width: 1
    width: 420
    height: 280

    property bool isDownloading: false

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 20
        spacing: 12

        // 标题栏
        RowLayout {
            Layout.fillWidth: true
            Text { text: "📥 视频下载"; color: "#ffb6d3"; font.pixelSize: 16; font.bold: true; Layout.fillWidth: true }
            Button {
                text: "✕"
                flat: true
                font.pixelSize: 16
                contentItem: Text { text: parent.text; color: "#aaaaaa"; font: parent.font; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                onClicked: root.visible = false
            }
        }

        // URL 输入
        TextField {
            id: urlInput
            Layout.fillWidth: true
            placeholderText: "粘贴视频链接（B站/抖音/YouTube...）"
            placeholderTextColor: "#888888"
            color: "white"
            font.pixelSize: 13
            enabled: !isDownloading
            background: Rectangle {
                radius: 8
                color: "#2a1c40"
                border.color: urlInput.activeFocus ? "#ff4081" : "#5a3f7a"
                border.width: 1
            }
        }

        // 保存路径
        RowLayout {
            Layout.fillWidth: true
            TextField {
                id: saveDirInput
                Layout.fillWidth: true
                text: "D:/downloads"
                color: "#cccccc"
                font.pixelSize: 12
                enabled: !isDownloading
                background: Rectangle { radius: 6; color: "#2a1c40"; border.color: "#5a3f7a"; border.width: 0.5 }
            }
            Button {
                text: "📂"
                font.pixelSize: 14
                flat: true
                enabled: !isDownloading
                onClicked: dirDialog.open()
            }
        }

        // Cookies 文件
        RowLayout {
            Layout.fillWidth: true
            TextField {
                id: cookiesInput
                Layout.fillWidth: true
                text: "C:/Users/25786/Desktop/BilibiliDownloader/cookies.txt"
                color: "#cccccc"
                font.pixelSize: 11
                enabled: !isDownloading
                background: Rectangle { radius: 6; color: "#2a1c40"; border.color: "#5a3f7a"; border.width: 0.5 }
            }
            Button {
                text: "📝"
                font.pixelSize: 14
                flat: true
                onClicked: Qt.openUrlExternally("file:///" + cookiesInput.text)
            }
            Button {
                text: "📂"
                font.pixelSize: 14
                flat: true
                enabled: !isDownloading
                onClicked: cookiesDialog.open()
            }
        }

        // 下载按钮 / 进度
        Button {
            id: dlBtn
            Layout.fillWidth: true
            Layout.preferredHeight: 40
            enabled: urlInput.text.length > 0 && !isDownloading
            text: isDownloading ? "下载中..." : "开始下载"
            font.pixelSize: 14; font.bold: true
            contentItem: Text {
                text: parent.text
                color: parent.enabled ? "white" : "#888888"
                font: parent.font
                horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter
            }
            background: Rectangle {
                radius: 10
                color: dlBtn.enabled ? (dlBtn.hovered ? "#ff4081" : "#e04060fb") : "#333333"
            }
            onClicked: {
                isDownloading = true;
                progBar.value = 0;
                statusText.text = "正在连接...";
                DownloadManager.startDownload(urlInput.text, saveDirInput.text, cookiesInput.text);
            }
        }

        // 进度条
        ProgressBar {
            id: progBar
            Layout.fillWidth: true
            from: 0; to: 100
            value: 0
            visible: isDownloading || progBar.value > 0
            background: Rectangle { radius: 4; color: "#2a1c40"; implicitHeight: 8 }
            contentItem: Item {
                implicitHeight: 8
                Rectangle { width: progBar.visualPosition * parent.width; height: parent.height; radius: 4; color: "#ff4081" }
            }
        }

        // 状态文本
        Text {
            id: statusText
            Layout.fillWidth: true
            text: isDownloading ? "准备下载..." : (progBar.value >= 100 ? "✅ 下载完成！" : "")
            color: progBar.value >= 100 ? "#4cff8d" : "#aaaaaa"
            font.pixelSize: 12
            elide: Text.ElideRight
        }

        Button {
            text: "▶ 播放下载的视频"
            Layout.fillWidth: true
            Layout.preferredHeight: 32
            visible: progBar.value >= 100
            font.pixelSize: 12
            flat: true
            contentItem: Text { text: parent.text; color: "#4cff8d"; font: parent.font; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
            background: Rectangle { radius: 6; color: parent.hovered ? "#224428" : "transparent" }
            onClicked: {
                if (lastFile.length > 0) {
                    console.log("【下载播放】路径:", lastFile);
                    root.visible = false;
                    stackView.push("VodPlayerView.qml", { "videoUrl": lastFile, "videoTitle": "下载的视频" });
                }
            }
        }
    }

    // Cookies 文件选择
    FileDialog {
        id: cookiesDialog
        title: "选择 Cookies 文件"
        nameFilters: ["Cookies (*.txt)", "所有文件 (*)"]
        currentFile: "file:///C:/Users/25786/Desktop/BilibiliDownloader/cookies.txt"
        onAccepted: {
            let path = selectedFile.toString().replace("file:///", "");
            if (path.length > 0) cookiesInput.text = path;
        }
    }

    // 保存目录选择
    FolderDialog {
        id: dirDialog
        title: "选择下载目录"
        onAccepted: {
            let path = selectedFolder.toString().replace("file:///", "");
            if (path.length > 0) saveDirInput.text = path;
        }
    }

    property string lastFile: ""

    onVisibleChanged: {
        if (visible) {
            // 下次打开清空上次下载状态
            urlInput.text = "";
            progBar.value = 0;
            statusText.text = "";
            isDownloading = false;
            lastFile = "";
        }
    }

    // 监听下载进度
    Connections {
        target: DownloadManager
        function onProgressChanged(percent, speed) {
            progBar.value = percent;
            statusText.text = percent + "%  ·  " + speed;
        }
        function onDownloadFinished(filePath) {
            isDownloading = false;
            progBar.value = 100;
            lastFile = filePath.replace(/\\/g, "/");  // Windows 路径转前向斜杠
            statusText.text = "✅ 下载完成: " + lastFile;
        }
        function onDownloadFailed(error) {
            isDownloading = false;
            progBar.value = 0;
            statusText.text = "❌ " + error;
        }
    }
}
