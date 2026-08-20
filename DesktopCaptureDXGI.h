#pragma once
#include <cstdint>
#include <vector>
#include <d3d11.h>
#include <dxgi1_2.h>

// DXGI Desktop Duplication 桌面采集：输出 BGRA CPU 帧
class DesktopCaptureDXGI {
public:
    DesktopCaptureDXGI();
    ~DesktopCaptureDXGI();

    bool open(int outputIndex = 0);
    void close();

    // 返回 true 有新帧；false 无新帧（超时或错误）
    bool getFrame(uint8_t*& bgraData, int& width, int& height,
                  int& stride, int64_t& ptsMs, int timeoutMs = 16);

    int  width()  const { return m_width; }
    int  height() const { return m_height; }
    bool isOpen() const { return m_open; }

private:
    ID3D11Device*           m_d3dDev  = nullptr;
    ID3D11DeviceContext*    m_d3dCtx  = nullptr;
    IDXGIOutputDuplication* m_dup     = nullptr;
    ID3D11Texture2D*        m_staging = nullptr;   // CPU 可读

    std::vector<uint8_t> m_buffer;
    int      m_width         = 0;
    int      m_height        = 0;
    int      m_srcTexLogCount = 0;
    uint64_t m_startTick     = 0;
    bool     m_open          = false;
};
