#pragma once

// =====================================================================
// 🌟 第一步：先引入官方内置头文件，让系统把“正牌”的 __cpuidex 锁死在它的底盘里
// =====================================================================
#include <intrin.h>

// =====================================================================
// 🌟 第二步：这时候再改名！这样只有接下来的 SDL2 里的“山寨版”会被改名
// =====================================================================
#define __cpuidex My_Custom_CpuIdEx
#include <SDL2/SDL.h>
#undef __cpuidex // 完美的局部手术，加载完 SDL 立即撤销宏，不污染后续代码

// =====================================================================
// 🌐 第三步：Windows 原生网络库 (现在天下太平，绝对不会再和任何人打架)
// =====================================================================
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <sys/socket.h>
#include <arpa/inet.h>
#include <unistd.h>
#define SOCKET int
#define INVALID_SOCKET -1
#define SOCKET_ERROR -1
#endif

// =====================================================================
// 📚 第四步：标准库与第三方库
// =====================================================================
#include <string>
#include <thread>
#include <atomic>
#include <iostream>
class livecontroller;
extern "C" {
#include <libavcodec/avcodec.h>
}

#include "MediaProtocol.h"
#include "SafeQueue.h"

class AudioPlayer;

// ==============================================================
// 🖥️ 媒体接收与视频渲染核心主类 (纯 C++11 + 原生 Socket 版)
// ==============================================================
class MediaClient {
public:
    // 🌟 重构：干掉 EventLoop，客户端只需要知道服务器的 IP 和端口就能连接
   MediaClient(const std::string& server_ip, int server_port, livecontroller* qt_controller = nullptr);
    ~MediaClient();

    void connect(const std::string& ip, int port);

private:
    // 🌟 重构：用独立的原生接收线程，替代 Muduo 的 onMessage 回调
    void recvLoop();

    void decodeLoop();

    bool initDecoder();
    void closeDecoder();

    bool initSDL(int width, int height);
    void closeSDL();
    void renderFrame();

    // 网络通信核心成员
    std::string server_ip_;
    int server_port_;
    SOCKET sock_;

    // 线程控制
    std::atomic<bool> is_running_;
    std::thread recv_thread_;    // 新增：专门负责从网络抽水（收包）的线程
    std::thread decode_thread_;  // 专门负责解码和渲染视频的线程

    SafeQueue<MediaPackage> packet_queue_; // 视频包队列

    AVCodecContext* dec_ctx_;
    AVFrame* frame_;
    AVPacket* pkt_;
    livecontroller* m_qtController = nullptr;
    // 注意：把原来的 sdl_window_, sdl_renderer_, sdl_texture_ 等变量删掉
   /* SDL_Window* sdl_window_;
    SDL_Renderer* sdl_renderer_;
    SDL_Texture* sdl_texture_*/;
    int screen_w_;
    int screen_h_;

    // 音视频双引擎架构：独立的音频播放引擎指针
    AudioPlayer* audio_player_;
};
