import QtQuick
import QtQuick.Controls

Window {
    width: 1000
    height: 700
    visible: true
    title: qsTr("Haha_Player")

    StackView {
        id: stackView
        anchors.fill: parent

        // 🌟 将初始页面指向新的“瀑布流大厅页”，正式开启多页面路由架构！
        //initialItem: Qt.resolvedUrl("VodPlayerView.qml")
        initialItem: VodHomeView {}
    }

// StackView
//  {
//            id: stackView
//           anchors.fill: parent

// // 刚打开软件时，默认显示登录页

//        initialItem: LoginView {
//               // 当捕获到 LoginView 发出的 loginSuccess 信号时...
//              onLoginSuccess: {
//                    // 丝滑地把主直播间页面“推”进来，替换掉登录页！
//                     stackView.replace(Qt.resolvedUrl("MainRoomView.qml"))
//              }
//              }
//              }
}
