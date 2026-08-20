# 工具脚本 & 常用命令

---

## 多音轨合并

```bash
ffmpeg -i chinese.mp4 -i japanese.mp4 \
  -map 0:v -map 0:a -map 1:a \
  -c copy \
  -metadata:s:a:0 language=chi -metadata:s:a:1 language=jpn \
  output.mp4
```
保留第一个文件的视频，保留两个文件的音频流，加语言标签。remux 不重编码，秒完成。

---

## 多字幕嵌入

```bash
ffmpeg -i video.mp4 -i subtitles.ass \
  -c copy -c:s mov_text \
  output.mp4
```

---

## HDR10 元数据注入

如果视频缺少 MaxCLL 元数据：

```bash
ffmpeg -i input.mp4 \
  -bsf:v hevc_metadata=content_light_level=1000:400 \
  -c copy output.mp4
```

---

## 提取片段

```bash
# 从 1分30秒 开始截 60 秒
ffmpeg -ss 00:01:30 -i input.mp4 -t 60 -c copy output.mp4
```

---

## 查看视频信息

```bash
ffprobe -v quiet -print_format json -show_format -show_streams video.mp4
```
关注字段： `pix_fmt`, `color_space`, `color_trc`, `color_primaries`, `codec_name`

---

## Python 后端 API 快捷启动

```bash
cd server && python app.py --host 0.0.0.0 --port 5000
```

---

## 编译

```bash
# MSVC (DComp HDR)
Qt Creator → Desktop (x86-windows-msvc2022-pe-64bit)

# MinGW (OpenGL SDR)
Qt Creator → Desktop Qt 6.10.2 MinGW 64-bit
```

---

## D3D11 诊断

```bash
# 开启 D3D11 Debug Layer (编译时自动)
# 查看 DXGI 诊断
dxdiag

# 检查 HDR 支持
Settings → Display → HDR → On
```
