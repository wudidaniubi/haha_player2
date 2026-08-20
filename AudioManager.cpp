#include "AudioManager.h"
#include "Logger.h"
#include <QDebug>

AudioManager::AudioManager(QObject* parent) : QObject(parent) {}

void AudioManager::scanTracks(AVFormatContext* fmtCtx)
{
    m_tracks.clear();
    m_streamIdx = -1;
    if (!fmtCtx) return;

    for (unsigned int i = 0; i < fmtCtx->nb_streams; i++) {
        AVStream* st = fmtCtx->streams[i];
        Logger::info(LogCategory::Audio, "AUDIO_DIAG: stream[%d] type=%d codec_id=%d\n",
            i, (int)st->codecpar->codec_type, (int)st->codecpar->codec_id);
        if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
        if (m_streamIdx == -1) m_streamIdx = i;

        AudioTrack trk;
        trk.streamIndex = i;
        AVDictionaryEntry* lang = av_dict_get(st->metadata, "language", nullptr, 0);
        AVDictionaryEntry* title = av_dict_get(st->metadata, "title", nullptr, 0);
        trk.language = lang ? lang->value : "und";
        trk.codecName = avcodec_get_name(st->codecpar->codec_id);
        trk.title = title ? title->value : "";
        m_tracks.push_back(trk);
    }

    QStringList list;
    for (auto& t : m_tracks) {
        QString desc = QString::fromStdString(t.language);
        if (!t.title.empty()) desc += " - " + QString::fromStdString(t.title);
        desc += " [" + QString::fromStdString(t.codecName) + "]";
        list << desc;
    }
    emit tracksReady(list);
}

void AudioManager::switchTrack(int index, AVFormatContext* fmtCtx)
{
    if (index < 0 || index >= (int)m_tracks.size()) return;
    if (index == m_currentTrack) return;
    m_currentTrack = index;
    m_streamIdx = m_tracks[index].streamIndex;
    m_gain = 1.0f;  // 切轨重置增益
    qDebug() << "🎵 [AudioManager] 切轨 →" << QString::fromStdString(m_tracks[index].language);
}

void AudioManager::applyGain(int16_t* samples, int sampleCount)
{
    if (m_gain > 0.999f && m_gain < 1.001f) {
        float rms = 0;
        for (int i = 0; i < sampleCount; i++)  { float s = samples[i] / 32768.0f; rms += s*s; }
        rms = sqrtf(rms / sampleCount);
        m_gain = 0.1f / (rms + 0.001f);
    } else {
        float rms = 0;
        for (int i = 0; i < sampleCount; i++)  { float s = samples[i] / 32768.0f; rms += s*s; }
        rms = sqrtf(rms / sampleCount);
        float targetGain = 0.1f / (rms + 0.001f);
        m_gain = m_gain * 0.995f + targetGain * 0.005f;
    }
    const float appliedGain = 1.0f;

    for (int i = 0; i < sampleCount; i++) {
        int val = (int)(samples[i] * appliedGain);
        if (val < -32768) val = -32768;
        else if (val > 32767) val = 32767;
        samples[i] = (int16_t)val;
    }
}
