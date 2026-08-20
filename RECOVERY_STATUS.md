# Recovery Status

## 事件

`D:\qttt\haha_player` 目录被误删除。核心 C++/QML 源码通过 Claude File
History 恢复，恢复后重新归档至 `D:\qtt\haha_player`，并于
2026-08-20 提交至 GitHub（`wudidaniubi/haha_player2`）。

## 已确认恢复且可编译运行

- VOD 播放链路源码（VodController / VodDecode / VodRender / VodAudioDecode）
- D3D11 / D3D11VA 渲染管线（D3D11Renderer / D3D11DeviceOwner）
- 零拷贝相关源码（NV12 已验收；P010 实现中）
- 直播链路源码（LiveController / LiveSession / SceneBuilder / LivePusher 等）
- SoundTouch 2.3.3（第三方源码，随仓库提交）
- 当前 MSVC 2022 x64 Debug 完整构建成功（72/72），`apphaha_player.exe`
  可生成

## 依赖状态

- FFmpeg：外部依赖，不进入仓库。精确版本与恢复方式见
  [DEPENDENCIES.md](DEPENDENCIES.md)（BtbN master `N-124714`，lavc 62）
- SDL2：后续版本已停止使用

## 未完全恢复项

- **LoginView.qml**：文件存在并已提交，但其原始完整内容未经
  Claude File History 完整确认，不能认定就是误删前最后版本的完整原件。
- `.git` 原始本地仓库未完整恢复，本次提交基于新仓库
  `haha_player2` 的首次 import。

## 里程碑

- Tag：`recovery-2026-08-20` — 恢复成功、可编译运行的固定基线
