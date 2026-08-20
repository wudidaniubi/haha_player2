// Phase 5A: DXGI Desktop Duplication 采集测试
#include "DesktopCaptureDXGI.h"
#include <cstdio>
#include <windows.h>

int main()
{
    printf("=== DesktopCaptureTest ===\n");

    DesktopCaptureDXGI cap;
    if (!cap.open(0)) {
        printf("DesktopCapture open failed\n");
        return 1;
    }

    printf("Desktop: %dx%d BGRA\n", cap.width(), cap.height());

    uint64_t t0 = GetTickCount64();
    int framesThisSec = 0;
    uint64_t lastPrint = t0;

    printf("Capturing 10s... (move mouse or windows to see checksum change)\n");

    while (GetTickCount64() - t0 < 10000) {
        uint8_t* data; int w, h, stride; int64_t ptsMs;
        if (cap.getFrame(data, w, h, stride, ptsMs)) {
            framesThisSec++;

            // 简单 checksum：每隔 4096 字节抽样求和
            int totalBytes = h * stride;
            uint32_t checksum = 0;
            for (int i = 0; i < totalBytes; i += 4096)
                checksum += data[i];
            (void)checksum;  // used below
        } else {
            Sleep(1);
        }

        uint64_t now = GetTickCount64();
        if (now - lastPrint >= 1000) {
            // recalc checksum from last frame for display
            uint32_t cs = 0;
            int totalBytes = cap.height() * cap.width() * 4;
            if (data) {
                for (int i = 0; i < totalBytes; i += 4096)
                    cs += data[i];
            }
            printf("[Desktop] fps=%d width=%d height=%d stride=%d checksum=%u\n",
                   framesThisSec, cap.width(), cap.height(),
                   cap.width() * 4, cs);
            framesThisSec = 0;
            lastPrint = now;
        }
    }

    cap.close();
    printf("=== DesktopCaptureTest: done ===\n");
    return 0;
}
