#include "AudioPlayer.h"
#include "Logger.h"

AudioPlayer::AudioPlayer()
    : is_running_(false), dec_ctx_(nullptr), frame_(nullptr), pkt_(nullptr),
    swr_ctx_(nullptr), audio_dev_(0), audio_buf_(nullptr), audio_buf_size_(0) {
    SDL_zero(obtained_spec_);
}

AudioPlayer::~AudioPlayer() { stop(); }

bool AudioPlayer::init() {
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        Logger::error(LogCategory::Audio, "SDL audio init failed: %s\n", SDL_GetError());
        return false;
    }

    SDL_AudioSpec desired_spec;
    SDL_zero(desired_spec);

    desired_spec.freq = 44100;
    desired_spec.format = AUDIO_S16SYS;
    desired_spec.channels = 2;
    desired_spec.samples = 1024;

    // 🌟 核心改变：启用古典 Callback 模式，彻底绕过 QueueAudio 的报错 Bug！
    desired_spec.callback = audioCallback;
    desired_spec.userdata = this;

    // 允许频率和声道妥协，坚决锁定 S16 格式
    audio_dev_ = SDL_OpenAudioDevice(nullptr, 0, &desired_spec, &obtained_spec_,
                                     SDL_AUDIO_ALLOW_FREQUENCY_CHANGE | SDL_AUDIO_ALLOW_CHANNELS_CHANGE);
    if (audio_dev_ == 0) {
        Logger::error(LogCategory::Audio, "Cannot open audio device: %s\n", SDL_GetError());
        return false;
    }

    SDL_PauseAudioDevice(audio_dev_, 0);

    // 🌟 重构：FFmpeg 新版要求使用 const 接收解码器
    const AVCodec* dec = avcodec_find_decoder(AV_CODEC_ID_AAC);
    if (!dec) return false;

    dec_ctx_ = avcodec_alloc_context3(dec);
    if (avcodec_open2(dec_ctx_, dec, nullptr) < 0) return false;

    frame_ = av_frame_alloc();
    pkt_ = av_packet_alloc();

    is_running_ = true;
    decode_thread_ = std::thread(&AudioPlayer::decodeLoop, this);

    Logger::info(LogCategory::Audio, "AudioPlayer opened: %dHz %dch\n",
                 obtained_spec_.freq, (int)obtained_spec_.channels);
    return true;
}

void AudioPlayer::stop() {
    if (!is_running_) return;
    is_running_ = false;

    audio_queue_.abort();
    if (decode_thread_.joinable()) decode_thread_.join();
    audio_queue_.clear([](MediaPackage& pkg) {});

    if (audio_dev_ > 0) {
        SDL_CloseAudioDevice(audio_dev_);
        audio_dev_ = 0;
    }
    if (dec_ctx_) avcodec_free_context(&dec_ctx_);
    if (frame_) av_frame_free(&frame_);
    if (pkt_) av_packet_free(&pkt_);
    if (swr_ctx_) swr_free(&swr_ctx_);
    if (audio_buf_) av_freep(&audio_buf_);

    SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

void AudioPlayer::pushAudioPacket(const MediaPackage& pkg) {
    audio_queue_.push(pkg);
}

void AudioPlayer::decodeLoop() {
    while (is_running_) {
        MediaPackage pkg;
        if (!audio_queue_.pop(pkg)) break;

        pkt_->data = (uint8_t*)pkg.payload.data();
        pkt_->size = pkg.payload.size();

        if (avcodec_send_packet(dec_ctx_, pkt_) < 0) continue;

        while (avcodec_receive_frame(dec_ctx_, frame_) == 0) {
            if (!swr_ctx_) {
                // 🌟 重构：使用新版 AVChannelLayout 处理音频声道
                AVChannelLayout out_ch_layout;
                // 根据 SDL 实际打开的声道数设置目标声道布局 (单声道或双声道)
                if (obtained_spec_.channels == 1) {
                    av_channel_layout_default(&out_ch_layout, 1);
                } else {
                    av_channel_layout_default(&out_ch_layout, 2);
                }

                // 获取输入（解码后）的声道布局，如果解码器没提供，默认给个立体声
                AVChannelLayout in_ch_layout = frame_->ch_layout;
                if (in_ch_layout.nb_channels == 0) {
                    av_channel_layout_default(&in_ch_layout, 2);
                }

                // 🌟 重构：使用 swr_alloc_set_opts2 替换被废弃的 swr_alloc_set_opts
                int ret = swr_alloc_set_opts2(&swr_ctx_,
                                              &out_ch_layout,           // 输出声道布局
                                              AV_SAMPLE_FMT_S16,        // 输出采样格式 (SDL 锁定的格式)
                                              obtained_spec_.freq,      // 输出采样率 (SDL 锁定的频率)
                                              &in_ch_layout,            // 输入声道布局
                                              (AVSampleFormat)frame_->format, // 输入采样格式
                                              frame_->sample_rate,      // 输入采样率
                                              0, nullptr);

                if (ret < 0 || swr_init(swr_ctx_) < 0) {
                    Logger::error(LogCategory::Audio, "SwrContext init failed\n");
                    break;
                }

                audio_buf_size_ = av_samples_get_buffer_size(nullptr, obtained_spec_.channels, frame_->nb_samples, AV_SAMPLE_FMT_S16, 1);
                audio_buf_ = (uint8_t*)av_malloc(audio_buf_size_);
            }

            int out_samples = swr_convert(swr_ctx_, &audio_buf_, frame_->nb_samples,
                                          (const uint8_t**)frame_->data, frame_->nb_samples);

            if (out_samples > 0) {
                int data_size = av_samples_get_buffer_size(nullptr, obtained_spec_.channels, out_samples, AV_SAMPLE_FMT_S16, 1);

                // 🌟 把解码后的音频数据安全塞进缓冲池，等待声卡来取
                {
                    std::lock_guard<std::mutex> lock(pcm_mutex_);
                    pcm_buffer_.insert(pcm_buffer_.end(), audio_buf_, audio_buf_ + data_size);
                }
            }
        }
    }
}

// 🌟 核心魔法：声卡硬件会高频调用这个函数，主动找我们要声音！
void AudioPlayer::audioCallback(void* userdata, Uint8* stream, int len) {
    AudioPlayer* player = (AudioPlayer*)userdata;

    // 默认填满静音，防止滋滋声的电音
    SDL_memset(stream, 0, len);

    std::lock_guard<std::mutex> lock(player->pcm_mutex_);

    // 如果缓冲池里的声音足够，就交出去
    if (player->pcm_buffer_.size() >= (size_t)len) {
        SDL_memcpy(stream, player->pcm_buffer_.data(), len);
        player->pcm_buffer_.erase(player->pcm_buffer_.begin(), player->pcm_buffer_.begin() + len);
    } else {
        // 如果数据不够，有多少交多少，剩下的保持静音
        int available = player->pcm_buffer_.size();
        if (available > 0) {
            SDL_memcpy(stream, player->pcm_buffer_.data(), available);
            player->pcm_buffer_.clear();
        }
    }
}
