#include "AudioCaptureWASAPI.h"
#include "Logger.h"
#include <cstdio>
#include <cstring>
#include <initguid.h>
#include <functiondiscoverykeys_devpkey.h>

// {00000001-0000-0010-8000-00AA00389B71} — KSDATAFORMAT_SUBTYPE_PCM
static const GUID SUBTYPE_PCM = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

AudioCaptureWASAPI::AudioCaptureWASAPI() {}
AudioCaptureWASAPI::~AudioCaptureWASAPI() { close(); }

void AudioCaptureWASAPI::printMixFormat(const WAVEFORMATEX* pwfx)
{
    if (!pwfx) return;

    Logger::info(LogCategory::Audio, "AudioCapture: format tag=0x%04x", pwfx->wFormatTag);

    if (pwfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        auto* wfext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(pwfx);
        if (wfext->SubFormat == SUBTYPE_PCM)
            Logger::info(LogCategory::Audio, " (WAVE_FORMAT_EXTENSIBLE / PCM)\n");
        else if (wfext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)
            Logger::info(LogCategory::Audio, " (WAVE_FORMAT_EXTENSIBLE / IEEE_FLOAT)\n");
        else
            Logger::info(LogCategory::Audio, " (WAVE_FORMAT_EXTENSIBLE / unknown SubFormat)\n");
    } else if (pwfx->wFormatTag == WAVE_FORMAT_PCM) {
        Logger::info(LogCategory::Audio, " (PCM)\n");
    } else if (pwfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        Logger::info(LogCategory::Audio, " (IEEE_FLOAT)\n");
    } else {
        Logger::info(LogCategory::Audio, " (unknown)\n");
    }
}

bool AudioCaptureWASAPI::open()
{
    // 1. COM 初始化
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (hr == S_OK)
        Logger::info(LogCategory::Audio, "AudioCapture: CoInitializeEx S_OK (first init)\n");
    else if (hr == S_FALSE)
        Logger::info(LogCategory::Audio, "AudioCapture: CoInitializeEx S_FALSE (already initialized, different concurrency)\n");
    else if (hr == RPC_E_CHANGED_MODE)
        Logger::info(LogCategory::Audio, "AudioCapture: CoInitializeEx RPC_E_CHANGED_MODE (was single-threaded, now multi)\n");
    else {
        Logger::info(LogCategory::Audio, "AudioCapture: CoInitializeEx failed hr=0x%08lx\n", (unsigned long)hr);
        return false;
    }
    m_coInit = (hr == S_OK || hr == S_FALSE);

    // 2. Device enumerator
    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                          IID_PPV_ARGS(&m_enumerator));
    if (FAILED(hr)) {
        Logger::info(LogCategory::Audio, "AudioCapture: CoCreateInstance(MMDeviceEnumerator) failed hr=0x%08lx\n",
               (unsigned long)hr);
        close(); return false;
    }

    // 3. Default capture endpoint (microphone)
    hr = m_enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &m_device);
    if (FAILED(hr)) {
        Logger::info(LogCategory::Audio, "AudioCapture: GetDefaultAudioEndpoint(eCapture) failed hr=0x%08lx\n",
               (unsigned long)hr);
        close(); return false;
    }

    // 4. Activate audio client
    hr = m_device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                            (void**)&m_audioClient);
    if (FAILED(hr)) {
        Logger::info(LogCategory::Audio, "AudioCapture: Activate(IAudioClient) failed hr=0x%08lx\n",
               (unsigned long)hr);
        close(); return false;
    }

    // 5. Get mix format & print
    WAVEFORMATEX* pwfx = nullptr;
    hr = m_audioClient->GetMixFormat(&pwfx);
    if (FAILED(hr)) {
        Logger::info(LogCategory::Audio, "AudioCapture: GetMixFormat failed hr=0x%08lx\n", (unsigned long)hr);
        close(); return false;
    }
    printMixFormat(pwfx);

    m_sampleRate    = (int)pwfx->nSamplesPerSec;
    m_channels      = (int)pwfx->nChannels;
    m_bitsPerSample = (int)pwfx->wBitsPerSample;
    m_frameSize     = (int)pwfx->nBlockAlign;

    Logger::info(LogCategory::Audio, "AudioCapture: %d Hz, %d ch, %d bits, frameSize=%d\n",
           m_sampleRate, m_channels, m_bitsPerSample, m_frameSize);

    // 6. Get device period
    REFERENCE_TIME defaultPeriod = 0, minimumPeriod = 0;
    hr = m_audioClient->GetDevicePeriod(&defaultPeriod, &minimumPeriod);
    if (SUCCEEDED(hr)) {
        Logger::info(LogCategory::Audio, "AudioCapture: device period: default=%.1f ms, minimum=%.1f ms\n",
               defaultPeriod / 10000.0, minimumPeriod / 10000.0);
    } else {
        Logger::info(LogCategory::Audio, "AudioCapture: GetDevicePeriod failed hr=0x%08lx\n", (unsigned long)hr);
    }

    // Initialize audio client (shared mode, 100ms buffer)
    const REFERENCE_TIME hnsBufferDuration = 1000000;  // 100ms
    Logger::info(LogCategory::Audio, "AudioCapture: hnsBufferDuration = %.1f ms\n", hnsBufferDuration / 10000.0);
    hr = m_audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                   0,                   // no event callback
                                   hnsBufferDuration,
                                   0,                   // periodicity = 0
                                   pwfx,
                                   nullptr);
    CoTaskMemFree(pwfx);

    if (FAILED(hr)) {
        Logger::info(LogCategory::Audio, "AudioCapture: Initialize failed hr=0x%08lx\n", (unsigned long)hr);
        close(); return false;
    }

    // 7. Get buffer size
    UINT32 bufferFrames = 0;
    hr = m_audioClient->GetBufferSize(&bufferFrames);
    if (FAILED(hr)) {
        Logger::info(LogCategory::Audio, "AudioCapture: GetBufferSize failed hr=0x%08lx\n", (unsigned long)hr);
        close(); return false;
    }
    m_bufferFrames = bufferFrames;
    Logger::info(LogCategory::Audio, "AudioCapture: buffer %u frames (%.1f ms), frameSize=%d, maxPacketBytes=%d\n",
           m_bufferFrames,
           m_bufferFrames * 1000.0 / m_sampleRate,
           m_frameSize,
           (int)(m_bufferFrames * m_frameSize));

    // 8. Get capture client
    hr = m_audioClient->GetService(IID_PPV_ARGS(&m_captureClient));
    if (FAILED(hr)) {
        Logger::info(LogCategory::Audio, "AudioCapture: GetService(IAudioCaptureClient) failed hr=0x%08lx\n",
               (unsigned long)hr);
        close(); return false;
    }

    // 9. Start
    hr = m_audioClient->Start();
    if (FAILED(hr)) {
        Logger::info(LogCategory::Audio, "AudioCapture: Start failed hr=0x%08lx\n", (unsigned long)hr);
        close(); return false;
    }

    m_open = true;
    Logger::info(LogCategory::Audio, "AudioCapture: started\n");
    return true;
}

int AudioCaptureWASAPI::readPCM(uint8_t* pcmData, int maxBytes)
{
    if (!m_open || !pcmData || maxBytes <= 0) return -1;

    UINT32 packetLength = 0;
    HRESULT hr = m_captureClient->GetNextPacketSize(&packetLength);
    if (FAILED(hr)) return -1;
    if (packetLength == 0) return 0;

    // 先检查 buffer 大小，避免 GetBuffer 后再丢弃数据
    int bytesNeeded = (int)packetLength * m_frameSize;
    if (bytesNeeded > maxBytes) {
        Logger::info(LogCategory::Audio, "AudioCapture: buffer too small before GetBuffer, need=%d max=%d packetFrames=%u\n",
               bytesNeeded, maxBytes, packetLength);
        return -2;
    }

    BYTE* data = nullptr;
    UINT32 framesAvailable = 0;
    DWORD flags = 0;

    hr = m_captureClient->GetBuffer(&data, &framesAvailable, &flags, nullptr, nullptr);
    if (FAILED(hr)) return -1;

    int needed = (int)framesAvailable * m_frameSize;

    if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) {
        m_discontinuityCount++;
    }
    if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
        memset(pcmData, 0, needed);
    } else {
        memcpy(pcmData, data, needed);
    }

    m_captureClient->ReleaseBuffer(framesAvailable);
    return needed;
}

void AudioCaptureWASAPI::close()
{
    if (!m_open && !m_audioClient && !m_captureClient) return;  // 已关闭

    if (m_audioClient && m_open) {
        m_audioClient->Stop();
    }

    if (m_captureClient) {
        m_captureClient->Release();
        m_captureClient = nullptr;
    }
    if (m_audioClient) {
        m_audioClient->Release();
        m_audioClient = nullptr;
    }
    if (m_device) {
        m_device->Release();
        m_device = nullptr;
    }
    if (m_enumerator) {
        m_enumerator->Release();
        m_enumerator = nullptr;
    }
    if (m_coInit) {
        CoUninitialize();
        m_coInit = false;
    }
    m_open = false;
    Logger::info(LogCategory::Audio, "AudioCapture: closed\n");
}

// ─── 测试入口 ──────────────────────────────────────
#ifdef AUDIO_CAPTURE_TEST
#include <windows.h>
#include <vector>

int main()
{
    printf("=== AudioCapture WASAPI Test ===\n");

    AudioCaptureWASAPI mic;
    if (!mic.open()) {
        printf("Mic open failed\n");
        return 1;
    }

    printf("Mic: %d Hz %d ch %d bits\n",
           mic.sampleRate(), mic.channels(), mic.bitsPerSample());

    // 1 秒缓冲
    std::vector<uint8_t> buf(mic.sampleRate() * mic.channels() * (mic.bitsPerSample() / 8));

    printf("Recording 5 seconds...\n");
    auto t0 = GetTickCount64();
    int total = 0;
    while (GetTickCount64() - t0 < 5000) {
        int n = mic.readPCM(buf.data(), (int)buf.size());
        if (n > 0) total += n;
        if (n < 0) break;
        Sleep(1);
    }
    printf("Read %d bytes in 5s (%.1f KB/s)\n", total, total / 5.0 / 1000.0);

    mic.close();
    printf("=== AudioCapture WASAPI Test: done ===\n");
    return 0;
}
#endif
