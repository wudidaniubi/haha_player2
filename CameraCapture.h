#pragma once
#include <cstdint>
#include <vector>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

// Phase 2: Media Foundation 摄像头采集
class CameraCapture {
public:
    CameraCapture();
    ~CameraCapture();

    bool open(const wchar_t* deviceName = L"Integrated Camera");
    void close();
    bool getFrame(uint8_t*& yData, uint8_t*& uvData,
                  int& yStride, int& uvStride, int64_t& pts);
    int width() const { return m_width; }
    int height() const { return m_height; }
    bool isOpen() const { return m_open; }

private:
    IMFMediaSource* m_source = nullptr;
    IMFSourceReader* m_reader = nullptr;
    std::vector<uint8_t> m_buffer;
    int m_width = 640, m_height = 480;
    bool m_open = false;
};
