// Phase 4B: WASAPI PCM → AAC 编码测试
#include "AudioCaptureWASAPI.h"
#include "AudioEncoderAAC.h"
#include <cstdio>
#include <vector>
#include <windows.h>

int main()
{
    printf("=== AudioEncode Test ===\n");

    // 1. 打开麦克风
    AudioCaptureWASAPI mic;
    if (!mic.open()) { printf("Mic open failed\n"); return 1; }
    printf("Mic: %d Hz %d ch %d bits\n",
           mic.sampleRate(), mic.channels(), mic.bitsPerSample());

    // 2. 打开 AAC 编码器
    AudioEncoderAAC aac;
    if (!aac.open(mic.sampleRate(), mic.channels())) {
        mic.close(); return 1;
    }
    printf("AAC frame size: %d\n", aac.frameSize());

    // 50ms PCM 缓冲
    int bufBytes = mic.sampleRate() * mic.channels()
                 * (mic.bitsPerSample() / 8) * 50 / 1000;
    std::vector<uint8_t> buf(bufBytes);

    printf("Recording 5 seconds...\n");
    auto t0 = GetTickCount64();
    int totalPackets = 0;

    while (GetTickCount64() - t0 < 5000) {
        int n = mic.readPCM(buf.data(), bufBytes);
        if (n > 0) {
            std::vector<AVPacket*> pkts;
            aac.encodePCM(buf.data(), n, pkts);
            for (auto* pkt : pkts) {
                printf("AAC pkt pts=%lld size=%d\n", pkt->pts, pkt->size);
                av_packet_free(&pkt);
                totalPackets++;
            }
        }
        if (n < 0) break;
        Sleep(1);
    }

    // 3. Flush
    printf("Flushing...\n");
    std::vector<AVPacket*> remaining;
    int flushed = aac.flush(remaining);
    for (auto* pkt : remaining) {
        printf("AAC pkt pts=%lld size=%d (flush)\n", pkt->pts, pkt->size);
        av_packet_free(&pkt);
    }
    totalPackets += flushed;
    printf("Flush done: %d packets, total: %d\n", flushed, totalPackets);

    aac.close();
    mic.close();
    printf("=== AudioEncode Test: done ===\n");
    return 0;
}
