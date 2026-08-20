# haha_player

Qt6/QML 视频播放器：点播（VOD）+ 直播（Live）双链路。

## 功能

- VOD 播放：D3D11VA 硬件解码、NV12/P010 零拷贝渲染（`VOD_D3D11_ZERO_COPY=1` 开启）、Seek/AV 同步
- 直播：桌面 + 摄像头采集 → H264/AAC 编码 → RTMP 推流，本地预览
- 倍速播放（SoundTouch 变速不变调）

## 构建

- Qt 6.10.3 MSVC 2022 64-bit
- 详见 [DEPENDENCIES.md](DEPENDENCIES.md)

## 恢复状态

项目曾因目录误删，核心源码由 Claude File History 恢复后重新归档。
详见 [RECOVERY_STATUS.md](RECOVERY_STATUS.md)。
