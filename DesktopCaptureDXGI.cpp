#include "DesktopCaptureDXGI.h"
#include "Logger.h"
#include <cstdio>
#include <cstring>

DesktopCaptureDXGI::DesktopCaptureDXGI() {}
DesktopCaptureDXGI::~DesktopCaptureDXGI() { close(); }

bool DesktopCaptureDXGI::open(int outputIndex)
{
    // 1. D3D11 device
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
        D3D11_SDK_VERSION, &m_d3dDev, &fl, &m_d3dCtx);
    if (FAILED(hr)) {
        Logger::info("DesktopCapture: D3D11CreateDevice failed 0x%08lx\n", (unsigned long)hr);
        return false;
    }

    // 2. DXGI device → adapter
    IDXGIDevice* dxgiDev = nullptr;
    hr = m_d3dDev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev);
    if (FAILED(hr)) {
        Logger::info("DesktopCapture: QI(IDXGIDevice) failed 0x%08lx\n", (unsigned long)hr);
        close(); return false;
    }

    IDXGIAdapter* adapter = nullptr;
    hr = dxgiDev->GetAdapter(&adapter);
    dxgiDev->Release();
    if (FAILED(hr)) {
        Logger::info("DesktopCapture: GetAdapter failed 0x%08lx\n", (unsigned long)hr);
        close(); return false;
    }

    // 3. Enumerate output
    IDXGIOutput* output = nullptr;
    hr = adapter->EnumOutputs(outputIndex, &output);
    adapter->Release();
    if (FAILED(hr)) {
        Logger::info("DesktopCapture: EnumOutputs(%d) failed 0x%08lx\n",
               outputIndex, (unsigned long)hr);
        close(); return false;
    }

    // 4. Duplicate output
    IDXGIOutput1* output1 = nullptr;
    hr = output->QueryInterface(__uuidof(IDXGIOutput1), (void**)&output1);
    if (FAILED(hr)) {
        Logger::info("DesktopCapture: QI(IDXGIOutput1) failed 0x%08lx\n", (unsigned long)hr);
        output->Release(); close(); return false;
    }

    hr = output1->DuplicateOutput(m_d3dDev, &m_dup);
    if (FAILED(hr)) {
        Logger::info("DesktopCapture: DuplicateOutput failed 0x%08lx\n", (unsigned long)hr);
        output1->Release(); output->Release(); close(); return false;
    }

    // 5. 用 Duplication desc 获取真实纹理尺寸（不用 DesktopCoordinates）
    DXGI_OUTDUPL_DESC dupDesc = {};
    m_dup->GetDesc(&dupDesc);
    m_width  = (int)dupDesc.ModeDesc.Width;
    m_height = (int)dupDesc.ModeDesc.Height;
    Logger::info("DesktopCaptureDXGI: duplication %dx%d format=%d\n",
           m_width, m_height, dupDesc.ModeDesc.Format);

    output1->Release();
    output->Release();

    Logger::info("DesktopCaptureDXGI: %dx%d BGRA\n", m_width, m_height);

    // 6. Create staging texture (CPU readable)
    D3D11_TEXTURE2D_DESC stagingDesc = {};
    stagingDesc.Width          = m_width;
    stagingDesc.Height         = m_height;
    stagingDesc.MipLevels      = 1;
    stagingDesc.ArraySize      = 1;
    stagingDesc.Format         = DXGI_FORMAT_B8G8R8A8_UNORM;
    stagingDesc.SampleDesc.Count = 1;
    stagingDesc.Usage          = D3D11_USAGE_STAGING;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = m_d3dDev->CreateTexture2D(&stagingDesc, nullptr, &m_staging);
    if (FAILED(hr)) {
        Logger::info("DesktopCapture: CreateTexture2D(staging) failed 0x%08lx\n", (unsigned long)hr);
        close(); return false;
    }

    // 7. BGRA buffer
    m_buffer.resize(m_width * m_height * 4);

    m_startTick = GetTickCount64();
    m_open = true;
    return true;
}

bool DesktopCaptureDXGI::getFrame(uint8_t*& bgraData, int& width, int& height,
                                   int& stride, int64_t& ptsMs, int timeoutMs)
{
    if (!m_open) return false;

    IDXGIResource* desktopRes = nullptr;
    DXGI_OUTDUPL_FRAME_INFO frameInfo;
    HRESULT hr = m_dup->AcquireNextFrame((UINT)timeoutMs, &frameInfo, &desktopRes);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return false;
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        Logger::info("DesktopCapture: ACCESS_LOST, set closed\n");
        m_open = false;
        return false;
    }
    if (FAILED(hr)) {
        Logger::info("DesktopCapture: AcquireNextFrame failed 0x%08lx\n", (unsigned long)hr);
        return false;
    }

    // QI to texture
    ID3D11Texture2D* srcTex = nullptr;
    hr = desktopRes->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&srcTex);
    desktopRes->Release();
    if (FAILED(hr)) {
        Logger::info("DesktopCapture: QI(ID3D11Texture2D) failed 0x%08lx\n", (unsigned long)hr);
        m_dup->ReleaseFrame();
        return false;
    }

    // 检查源纹理尺寸，与 staging 不匹配则重建
    D3D11_TEXTURE2D_DESC srcDesc = {};
    srcTex->GetDesc(&srcDesc);
    if ((int)srcDesc.Width != m_width || (int)srcDesc.Height != m_height) {
        Logger::debug(LogCategory::Video, "srcTex %ux%u (format=%d) ≠ staging %dx%d, rebuilding\n",
               srcDesc.Width, srcDesc.Height, srcDesc.Format, m_width, m_height);
        m_width  = (int)srcDesc.Width;
        m_height = (int)srcDesc.Height;

        if (m_staging) { m_staging->Release(); m_staging = nullptr; }

        D3D11_TEXTURE2D_DESC sd = {};
        sd.Width          = m_width;
        sd.Height         = m_height;
        sd.MipLevels      = 1;
        sd.ArraySize      = 1;
        sd.Format         = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.Usage          = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = m_d3dDev->CreateTexture2D(&sd, nullptr, &m_staging);
        if (FAILED(hr)) {
            Logger::info("DesktopCapture: rebuild staging failed 0x%08lx\n", (unsigned long)hr);
            srcTex->Release(); m_dup->ReleaseFrame(); return false;
        }
        m_buffer.resize(m_width * m_height * 4);
    } else if (m_srcTexLogCount < 5) {
        Logger::debug(LogCategory::Video, "srcTex %ux%u format=%d staging=%dx%d OK\n",
               srcDesc.Width, srcDesc.Height, srcDesc.Format, m_width, m_height);
        m_srcTexLogCount++;
    }

    // Copy to staging
    m_d3dCtx->CopyResource(m_staging, srcTex);
    srcTex->Release();

    // Map staging
    D3D11_MAPPED_SUBRESOURCE mapped;
    hr = m_d3dCtx->Map(m_staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        Logger::info("DesktopCapture: Map failed 0x%08lx\n", (unsigned long)hr);
        m_dup->ReleaseFrame();
        return false;
    }

    // 逐行拷贝（兼容 RowPitch ≠ width*4）
    int rowBytes = m_width * 4;
    for (int y = 0; y < m_height; y++)
        memcpy(m_buffer.data() + y * rowBytes,
               (uint8_t*)mapped.pData + y * mapped.RowPitch,
               rowBytes);

    m_d3dCtx->Unmap(m_staging, 0);
    m_dup->ReleaseFrame();

    bgraData = m_buffer.data();
    width    = m_width;
    height   = m_height;
    stride   = rowBytes;
    ptsMs    = (int64_t)(GetTickCount64() - m_startTick);
    return true;
}

void DesktopCaptureDXGI::close()
{
    if (!m_open && !m_staging && !m_dup && !m_d3dCtx && !m_d3dDev) return;

    m_open = false;
    if (m_staging) { m_staging->Release(); m_staging = nullptr; }
    if (m_dup)     { m_dup->Release();     m_dup     = nullptr; }
    if (m_d3dCtx)  { m_d3dCtx->Release();  m_d3dCtx  = nullptr; }
    if (m_d3dDev)  { m_d3dDev->Release();  m_d3dDev  = nullptr; }
    Logger::info("DesktopCapture: closed\n");
}
