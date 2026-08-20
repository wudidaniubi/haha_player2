#pragma once
#include <QObject>
#include <QStringList>
#include <vector>
#include <atomic>
#include <cmath>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
}

struct AudioTrack {
    int streamIndex;
    std::string language;
    std::string codecName;
    std::string title;
};

// 音频管理：多音轨切换 + EBU R128 归一化
class AudioManager : public QObject {
    Q_OBJECT
public:
    explicit AudioManager(QObject* parent = nullptr);

    // 音轨
    void scanTracks(AVFormatContext* fmtCtx);
    void switchTrack(int index, AVFormatContext* fmtCtx);
    int  currentTrack() const { return m_currentTrack; }
    int  trackCount() const { return (int)m_tracks.size(); }

    // 增益 (R128)
    void  applyGain(int16_t* samples, int sampleCount);
    float currentGain() const { return m_gain; }

    // 获取当前音频流索引
    int streamIndex() const { return m_streamIdx; }
    void setStreamIdx(int idx) { m_streamIdx = idx; }

    // 查询目标音轨的流索引（不修改当前状态）
    int streamIndexForTrack(int index) const {
        if (index < 0 || index >= (int)m_tracks.size()) return -1;
        return m_tracks[index].streamIndex;
    }

signals:
    void tracksReady(const QStringList& tracks);

private:
    std::vector<AudioTrack> m_tracks;
    int m_currentTrack = 0;
    int m_streamIdx = -1;
    float m_gain = 1.0f;
};
