# Dependencies

本项目第三方依赖与恢复记录。版本信息均来自实际编译运行验证，非文档推断。

## FFmpeg（外部依赖，不进入仓库）

- **构建**：BtbN/FFmpeg-Builds `autobuild-2026-05-31-13-22`
- **包名**：`ffmpeg-N-124714-g49a77d37be-win64-gpl-shared.zip`
- **版本标识**：`N-124714-g49a77d37be-20260531`（FFmpeg master，lavc 62 时期）
- **运行输出**：`ffmpeg version N-124714-g49a77d37be-20260531`

### 版本特征（编译验证）

| 检查项 | 值 |
|--------|-----|
| `LIBAVCODEC_VERSION_MAJOR` | 62 |
| `LIBAVUTIL_VERSION_MAJOR` | 60 |
| `codec.h` 中 `AVCodec.sample_fmts` | 存在 |
| `hwcontext_d3d11va.h` `AVD3D11VADeviceContext.BindFlags` | 存在 |
| `hwcontext_d3d11va.h` `AVD3D11VADeviceContext.MiscFlags` | 存在 |

> 注意：`BindFlags/MiscFlags` 是 2026-01-26（lavu 60.24.100）才加入
> `AVD3D11VADeviceContext` 的 API。因此本项目不能使用 FFmpeg 7.1/6.1 等
> 稳定分支（无该字段），必须使用 2026 年 2 月之后的 master 构建。
> 同时 `sample_fmts` 在 lavc 63（2026 年中之后）已从 `AVCodec` 移除，
> 因此版本被限制在 lavc 62 时期（2026-01 ~ 2026-06）。

### 目录结构（`3rdparty/ffmpeg/`）

```
3rdparty/ffmpeg/
├── bin/       ffmpeg.exe, ffplay.exe, ffprobe.exe, *.dll (avcodec-62.dll 等)
├── include/   libavcodec, libavformat, libavutil, libswscale, libswresample, libavfilter
└── lib/       libavformat.dll.a, libavcodec.dll.a, libavutil.dll.a,
               libswscale.dll.a, libswresample.dll.a, libavfilter.dll.a
```

CMake 通过 `${FFMPEG_LIB_DIR}/libav*.dll.a` 链接（MinGW 风格导入库）。

### 恢复方式（如果 3rdparty/ffmpeg 丢失）

1. 从 BtbN/FFmpeg-Builds 下载 `autobuild-2026-05-31-13-22` 的
   `ffmpeg-N-124714-g49a77d37be-win64-gpl-shared.zip`
2. 解压，将顶层目录重命名为 `3rdparty/ffmpeg`
3. 确认上述版本特征（lavc 62 + BindFlags + sample_fmts）

## SoundTouch（源码依赖，随仓库提交）

- **版本**：2.3.3（`3rdparty/soundtouch/CMakeLists.txt` 中
  `project(SoundTouch VERSION 2.3.3 LANGUAGES CXX)`）
- **来源**：Codeberg `soundtouch/soundtouch` tag `2.3.3`
- **使用**：13 个源文件直接编译进 `apphaha_player`
- **配置适配**：`include/soundtouch_config.h` 定义
  `SOUNDTOUCH_INTEGER_SAMPLES 1`（int16_t 采样）；
  `include/STTypes.h` 的配置 include 条件已放宽至 MSVC
  （原始版本仅 GCC 下 include，MSVC 构建会走 float 分支导致
  `static_assert(sizeof(SAMPLETYPE)==sizeof(int16_t))` 失败）

## SDL2

后续版本已停止使用，不参与构建，无需恢复。

## 构建环境

- Qt 6.10.3 MSVC 2022 64-bit（`D:\Qt\6.10.3\msvc2022_64`）
- MSVC 14.44 + Windows SDK 10.0.26100
- CMake + Ninja（`D:\Qt\Tools\CMake_64`，`D:\Qt\Tools\Ninja`）
