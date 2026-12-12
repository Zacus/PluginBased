#pragma once

#include <QObject>
#include <QUrl>
#include <QString>
#include <QQmlEngine>
#include <memory>

#include "model/MediaInfo.h"
#include "playback/PlaybackCompletionTracker.h"
#include "playback/PlaybackSeek.h"

class FFmpegSurface;
class PlaybackPipeline;

Q_MOC_INCLUDE("video/FFmpegSurface.h")

/**
 * @brief PlayerEngine — PlayPlugin 的核心播放引擎
 *
 * 持有并协调以下组件：
 *   PlaybackPipeline 播放管线，桥接 SDK PlaybackSession 与 Qt RHI presenter
 *   FFmpegSurface    QML 视频输出组件（由 QML 侧创建，Engine 只持有弱引用）
 *
 * QML 接口：
 *   - 暴露播放状态、倍率和前进 seek 可用性
 *   - position() 由 SDK session 的进度事件驱动，不再轮询
 */
class PlayerEngine : public QObject
{
    Q_OBJECT
    QML_ELEMENT

    Q_PROPERTY(int        playbackState READ playbackStateInt NOTIFY playbackStateChanged)
    Q_PROPERTY(qint64     position      READ position         NOTIFY positionChanged)
    Q_PROPERTY(qint64     duration      READ duration         NOTIFY durationChanged)
    Q_PROPERTY(float      volume        READ volume  WRITE setVolume NOTIFY volumeChanged)
    Q_PROPERTY(bool       muted         READ muted   WRITE setMuted  NOTIFY mutedChanged)
    Q_PROPERTY(double     playbackRate  READ playbackRate WRITE setPlaybackRate NOTIFY playbackRateChanged)
    Q_PROPERTY(bool       playbackRateChangePending READ playbackRateChangePending
                   NOTIFY playbackRateChangePendingChanged)
    Q_PROPERTY(bool       canChangeRate READ canChangeRate NOTIFY canChangeRateChanged)
    Q_PROPERTY(bool       canSeekForward READ canSeekForward NOTIFY canSeekForwardChanged)
    Q_PROPERTY(MediaInfo* currentMedia  READ currentMedia     NOTIFY currentMediaChanged)
    Q_PROPERTY(QString    errorString   READ errorString      NOTIFY errorOccurred)

public:
    enum PlaybackState { Stopped = 0, Playing = 1, Paused = 2 };
    Q_ENUM(PlaybackState)

    explicit PlayerEngine(QObject* parent = nullptr);
    PlayerEngine(std::unique_ptr<PlaybackPipeline> pipeline, QObject* parent);
    ~PlayerEngine() override;

    PlaybackState playbackState()    const { return m_state; }
    int           playbackStateInt() const { return static_cast<int>(m_state); }
    qint64        position()         const { return m_position; }
    qint64        duration()         const { return m_duration; }
    float         volume()           const { return m_volume; }
    bool          muted()            const { return m_muted; }
    double        playbackRate()      const { return m_playbackRate; }
    bool          playbackRateChangePending() const { return m_playbackRateChangePending; }
    bool          canChangeRate() const;
    bool          canSeekForward() const { return m_canSeekForward; }
    MediaInfo*    currentMedia()     const { return m_mediaInfo; }
    QString       errorString()      const { return m_errorString; }

    void setVolume(float v);
    void setMuted(bool m);
    void setPlaybackRate(double playbackRate);

    bool attachSurface(FFmpegSurface* surface);
    bool detachSurface(FFmpegSurface* surface);
    FFmpegSurface* surface() const;
    bool hasOpenSession() const;
    bool canResumeAfterNavigation() const;
    void beginClose();

    /** QML 侧把 FFmpegSurface 对象传入，Engine 连接管线输出到 surface */
    Q_INVOKABLE void setSurface(FFmpegSurface* surface);

public slots:
    Q_INVOKABLE void open(const QUrl& url);
    Q_INVOKABLE void play();
    Q_INVOKABLE void pause();
    Q_INVOKABLE void stop();
    Q_INVOKABLE void seek(qint64 positionMs);
    Q_INVOKABLE void seekBy(qint64 deltaMs);
    Q_INVOKABLE void togglePlayPause();

signals:
    void surfaceLost();
    void canChangeRateChanged();
    void playbackStateChanged(int state);
    void positionChanged(qint64 posMs);
    void durationChanged(qint64 durMs);
    void volumeChanged(float volume);
    void mutedChanged(bool muted);
    void playbackRateChanged(double playbackRate);
    void playbackRateChangePendingChanged(bool pending);
    void canSeekForwardChanged(bool canSeekForward);
    void currentMediaChanged(MediaInfo* info);
    void errorOccurred(const QString& msg);
    void endOfMedia();

private slots:
    // 来自播放管线的媒体核心信号
    void onMediaInfoReady(qint64 durationMs, int width, int height,
                          double fps, int sampleRate, int channels,
                          quint64 channelLayoutMask, int sampleFmt,
                          const QString& format);
    void onDecoderError(const QString& msg, bool fatal);
    void onEndOfFile();
    void onDecoderPosition(qint64 posMs);
    void onDecoderSeekCompleted(int generation, int serial);
    void onPlaybackRateChanged(double playbackRate);

    void onAudioPosition(qint64 posMs);
    void onEndOfAudio();

    void onVideoPosition(qint64 posMs);
    void onEndOfVideo();

private:
    void setState(PlaybackState s);
    void setPlaybackRateChangePending(bool pending);
    bool updateCanSeekForward();
    void refreshCanSeekForward();
    void setError(const QString& msg);
    void resetMedia();
    void maybeFinishMedia();
    void finishMedia();

    std::unique_ptr<PlaybackPipeline> m_pipeline;

    // 直接连接的通知可以同步打开另一媒体或关闭插件。
    quint64 m_operation = 0;
    bool m_closing = false;

    // ── 播放状态 ─────────────────────────────────────────────────────────────
    MediaInfo*    m_mediaInfo  = nullptr;
    PlaybackState m_state      = Stopped;
    qint64        m_position   = 0;
    qint64        m_duration   = 0;
    float         m_volume     = 1.0f;
    bool          m_muted      = false;
    double        m_playbackRate = 1.0;
    bool          m_playbackRateChangePending = false;
    bool          m_canSeekForward = false;
    bool          m_seekToEndRequested = false;
    PlaybackCompletionTracker m_completion;
    PlaybackSeekState m_seekState;
    QString       m_errorString;
    QUrl          m_currentUrl; // open() 时记录，onMediaInfoReady 时写入 MediaInfo
};
