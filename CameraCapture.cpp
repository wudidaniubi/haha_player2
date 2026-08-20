#include "CameraCapture.h"
#include "Logger.h"
#include <cstdio>
#include <cstring>
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

static bool mfStarted = false;

CameraCapture::CameraCapture() { if (!mfStarted) { MFStartup(MF_VERSION); mfStarted = true; } }
CameraCapture::~CameraCapture() { close(); }

bool CameraCapture::open(const wchar_t* deviceName)
{
    IMFAttributes* attrs = nullptr;
    MFCreateAttributes(&attrs, 1);
    attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    MFEnumDeviceSources(attrs, &devices, &count);
    attrs->Release();

    Logger::info("Camera: found %u device(s)\n", count);
    for (UINT32 i = 0; i < count; i++) {
        WCHAR* name = nullptr;
        UINT32 nameLen = 0;
        devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &nameLen);
        if (name) Logger::info("  [%u] %S\n", i, name);
        if (!m_source && (!deviceName || wcsstr(name, L"Camera"))) {
            devices[i]->ActivateObject(IID_PPV_ARGS(&m_source));
        }
        CoTaskMemFree(name);
    }
    for (UINT32 i = 0; i < count; i++) devices[i]->Release();
    CoTaskMemFree(devices);

    if (!m_source) { Logger::info("Camera: device not found\n"); return false; }

    MFCreateSourceReaderFromMediaSource(m_source, nullptr, &m_reader);

    // 设置 NV12 格式
    IMFMediaType* mt = nullptr;
    MFCreateMediaType(&mt);
    mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(mt, MF_MT_FRAME_SIZE, 0, 0);
    m_reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt);
    mt->Release();

    // 读实际分辨率
    IMFMediaType* actual = nullptr;
    m_reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &actual);
    if (actual) {
        UINT32 w = 0, h = 0;
        MFGetAttributeSize(actual, MF_MT_FRAME_SIZE, &w, &h);
        if (w > 0 && h > 0) { m_width = w; m_height = h; }
        actual->Release();
    }

    Logger::info("Camera: %dx%d NV12 OK\n", m_width, m_height);
    m_open = true;
    return true;
}

bool CameraCapture::getFrame(uint8_t*& yData, uint8_t*& uvData,
                              int& yStride, int& uvStride, int64_t& pts)
{
    if (!m_reader) return false;

    IMFSample* sample = nullptr;
    DWORD flags = 0;
    LONGLONG ts = 0;
    if (FAILED(m_reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
            nullptr, &flags, &ts, &sample)) || !sample) return false;

    IMFMediaBuffer* buf = nullptr;
    sample->ConvertToContiguousBuffer(&buf);
    BYTE* data = nullptr;
    DWORD maxLen = 0, curLen = 0;
    buf->Lock(&data, &maxLen, &curLen);

    int ySize = m_width * m_height;
    yData = data;
    yStride = m_width;
    uvData = data + ySize;
    uvStride = m_width;
    pts = ts;
    pts = pts / 10000LL;  // 100ns → ms

    // Copy buffer (valid until Unlock)
    size_t total = (size_t)curLen;
    if (m_buffer.size() < total) m_buffer.resize(total);
    memcpy(m_buffer.data(), data, total);
    buf->Unlock();
    buf->Release();
    sample->Release();

    // Point to the copied buffer
    yData = m_buffer.data();
    uvData = m_buffer.data() + ySize;
    return true;
}

void CameraCapture::close()
{
    if (m_reader) { m_reader->Release(); m_reader = nullptr; }
    if (m_source) { m_source->Release(); m_source = nullptr; }
    m_open = false;
}
