#include "MediaClient.h"
#include "AudioPlayer.h"
#include "livecontroller.h" // 🌟 引入 Qt 管家头文件
#include "Logger.h"
#include <iostream>
#include <cstring>
#include <vector>

// ==============================================================
// 🛠️ 构造函数：接入 Qt 渲染管家
// ==============================================================
MediaClient::MediaClient(const std::string& server_ip, int server_port, livecontroller* qt_controller)
    : server_ip_(server_ip), server_port_(server_port), m_qtController(qt_controller),
    sock_(INVALID_SOCKET), is_running_(false),
    dec_ctx_(nullptr), frame_(nullptr), pkt_(nullptr),
    audio_player_(nullptr) {

#ifdef _WIN32
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        Logger::error(LogCategory::Network, "WSAStartup failed\n");
        exit(-1);
    }
#endif

    if (!initDecoder()) {
        Logger::error(LogCategory::Video, "Video decoder init failed\n");
        exit(-1);
    }

    audio_player_ = new AudioPlayer();
    if (!audio_player_->init()) {
        Logger::error(LogCategory::Audio, "Audio engine init failed\n");
        exit(-1);
    }

    is_running_ = true;
    decode_thread_ = std::thread(&MediaClient::decodeLoop, this);
}

MediaClient::~MediaClient() {
    is_running_ = false;

    if (audio_player_) {
        audio_player_->stop();
        delete audio_player_;
        audio_player_ = nullptr;
    }

    if (sock_ != INVALID_SOCKET) {
#ifdef _WIN32
        closesocket(sock_);
        WSACleanup();
#else
        close(sock_);
#endif
    }
    if (recv_thread_.joinable()) recv_thread_.join();

    packet_queue_.abort();
    if (decode_thread_.joinable()) decode_thread_.join();
    packet_queue_.clear([](MediaPackage& pkg) {});

    closeDecoder();
}

void MediaClient::connect(const std::string& ip, int port) {
    // 1. 更新前端传进来的真实 IP 和端口
    server_ip_ = ip;
    server_port_ = port;

    // 2. 🌟 极其核心：必须先向系统申请创建一个合法的 Socket（10038 错误就是因为这里没拿到合法句柄）
    sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock_ == INVALID_SOCKET) {
        int errCode = WSAGetLastError();
        Logger::error(LogCategory::Network, "Socket create failed, err=%d\n", errCode);
        return;
    }

    // 3. 组装服务端的地址结构体
    sockaddr_in server_addr;
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(server_port_);
    inet_pton(AF_INET, server_ip_.c_str(), &server_addr.sin_addr);

    Logger::info(LogCategory::Network, "Connecting to %s:%d...\n", server_ip_.c_str(), server_port_);

    // 4. 发起连接尝试
    if (::connect(sock_, (sockaddr*)&server_addr, sizeof(server_addr)) == SOCKET_ERROR) {
        int errCode = WSAGetLastError();
        Logger::error(LogCategory::Network, "Connect failed, err=%d\n", errCode);

        // 连接失败后，记得把废弃的 socket 关掉，防止资源泄漏
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
        return;
    }

    Logger::info(LogCategory::Network, "Connected to server, receiving streams...\n");

    // 5. 连接成功，启动独立的网络收包线程
    recv_thread_ = std::thread(&MediaClient::recvLoop, this);
}
// 📦 生产者：极速网络拆包 (保持你原本极其稳定的逻辑不动)
void MediaClient::recvLoop() {
    std::vector<uint8_t> recv_buf;
    char temp_buf[8192];

    while (is_running_) {
        int n = recv(sock_, temp_buf, sizeof(temp_buf), 0);
        if (n > 0) {
            recv_buf.insert(recv_buf.end(), temp_buf, temp_buf + n);
            while (recv_buf.size() >= sizeof(MediaHeader)) {
                MediaHeader header;
                memcpy(&header, recv_buf.data(), sizeof(MediaHeader));

                if (header.magic != 0x8899AABB) {
                    is_running_ = false;
                    break;
                }

                if (recv_buf.size() < sizeof(MediaHeader) + header.frame_size) break;

                std::string payload((char*)recv_buf.data() + sizeof(MediaHeader), header.frame_size);
                recv_buf.erase(recv_buf.begin(), recv_buf.begin() + sizeof(MediaHeader) + header.frame_size);

                MediaPackage pkg;
                pkg.header = header;
                pkg.payload = std::move(payload);

                if (header.stream_type == 0) {
                    packet_queue_.push(std::move(pkg));
                }
                else if (header.stream_type == 1) {
                    if (audio_player_) audio_player_->pushAudioPacket(std::move(pkg));
                }
            }
        }
        else break;
    }
}

// 🎬 消费者：抛弃 SDL 弹窗，直连 Qt 渲染引擎！
void MediaClient::decodeLoop() {
    Logger::info(LogCategory::Network, "Video decode thread started\n");

    while (is_running_) {
        // 🌟 移除了原来的 SDL_PollEvent 死循环，Qt 有自己的事件循环

        MediaPackage pkg;
        if (!packet_queue_.pop(pkg)) break;

        pkt_->data = (uint8_t*)pkg.payload.data();
        pkt_->size = pkg.payload.size();

        int ret = avcodec_send_packet(dec_ctx_, pkt_);
        if (ret < 0) continue;

        while (ret >= 0) {
            ret = avcodec_receive_frame(dec_ctx_, frame_);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
            else if (ret < 0) break;

            // 🌟 终极水管对接：解码出一帧，直接扔给 Qt 管家！
            if (m_qtController) {
                m_qtController->pushFrame(frame_);
            }
        }
    }
}

// 🛠️ FFmpeg 视频解码器初始化与关闭 (保持不变)
bool MediaClient::initDecoder() {
    const AVCodec* dec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!dec) return false;

    dec_ctx_ = avcodec_alloc_context3(dec);
    dec_ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;

    if (avcodec_open2(dec_ctx_, dec, nullptr) < 0) return false;

    frame_ = av_frame_alloc();
    pkt_ = av_packet_alloc();
    return true;
}

void MediaClient::closeDecoder() {
    if (dec_ctx_) avcodec_free_context(&dec_ctx_);
    if (frame_) av_frame_free(&frame_);
    if (pkt_) av_packet_free(&pkt_);
}
