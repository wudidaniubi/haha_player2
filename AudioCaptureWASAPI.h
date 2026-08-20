#pragma once
#include <cstdint>
#include <Audioclient.h>
#include <mmdeviceapi.h>

// WASAPI 共享模式麦克风采集。不做编码，只读 PCM。
class AudioCaptureWASAPI {
public:
    AudioCaptureWASAPI();
    ~AudioCaptureWASAPI();

    bool open();   // 默认麦克风，共享模式，使用 mix format
    void close();

    // 读取 PCM 数据，返回实际拷贝字节数；0 表示暂无数据；<0 表示错误
    int readPCM(uint8_t* pcmData, int maxBytes);

    int  sampleRate()    const { return m_sampleRate; }
    int  channels()      const { return m_channels; }
    int  bitsPerSample() const { return m_bitsPerSample; }
    bool isOpen()        const { return m_open; }

    int     frameSizeBytes()       const { return m_frameSize; }
    UINT32  bufferFrames()         const { return m_bufferFrames; }
    int     maxPacketBytes()       const { return (int)(m_bufferFrames * m_frameSize); }
    int     discontinuityCount()   const { return m_discontinuityCount; }
    int     resetDiscontinuityCount()     { int c = m_discontinuityCount; m_discontinuityCount = 0; return c; }

private:
    IMMDeviceEnumerator* m_enumerator    = nullptr;
    IMMDevice*           m_device        = nullptr;
    IAudioClient*        m_audioClient   = nullptr;
    IAudioCaptureClient* m_captureClient = nullptr;

    int    m_sampleRate    = 0;
    int    m_channels      = 0;
    int    m_bitsPerSample = 0;
    int    m_frameSize     = 0;   // = nBlockAlign
    UINT32 m_bufferFrames        = 0;
    int    m_discontinuityCount   = 0;
    bool   m_coInit               = false;
    bool m_open         = false;

    static void printMixFormat(const WAVEFORMATEX* pwfx);
};
