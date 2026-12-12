#include "playback/PlayerEngine.h"
#include "Logger.h"
#include "playback/PlaybackPipeline.h"
#include "playback/PlaybackSeek.h"
#include "media_sdk/runtime/PlaybackRate.h"

#include <QFileInfo>
#include <QPointer>

#include <algorithm>
#include <utility>

// ─────────────────────────────────────────────────────────────────────────────
// 构造 / 析构
// ─────────────────────────────────────────────────────────────────────────────
PlayerEngine::PlayerEngine(QObject* parent)
    : PlayerEngine(std::make_unique<PlaybackPipeline>(), parent)
{
}

PlayerEngine::PlayerEngine(std::unique_ptr<PlaybackPipeline> pipeline, QObject* parent)
    : QObject(parent)
    , m_pipeline(std::move(pipeline))
{
    connect(m_pipeline.get(), &PlaybackPipeline::surfaceLost,
            this, &PlayerEngine::surfaceLost);
    connect(m_pipeline.get(), &PlaybackPipeline::mediaInfoReady,
            this, &PlayerEngine::onMediaInfoReady);
    connect(m_pipeline.get(), &PlaybackPipeline::errorOccurred,
            this, &PlayerEngine::onDecoderError);
    connect(m_pipeline.get(), &PlaybackPipeline::endOfFile,
            this, &PlayerEngine::onEndOfFile);
    connect(m_pipeline.get(), &PlaybackPipeline::decoderPositionChanged,
            this, &PlayerEngine::onDecoderPosition);
    connect(m_pipeline.get(), &PlaybackPipeline::seekCompleted,
            this, &PlayerEngine::onDecoderSeekCompleted);
    connect(m_pipeline.get(), &PlaybackPipeline::playbackRateChanged,
            this, &PlayerEngine::onPlaybackRateChanged);
    connect(m_pipeline.get(), &PlaybackPipeline::audioPositionChanged,
            this, &PlayerEngine::onAudioPosition);
    connect(m_pipeline.get(), &PlaybackPipeline::endOfAudio,
            this, &PlayerEngine::onEndOfAudio);
    connect(m_pipeline.get(), &PlaybackPipeline::videoPositionChanged,
            this, &PlayerEngine::onVideoPosition);
    connect(m_pipeline.get(), &PlaybackPipeline::endOfVideo,
            this, &PlayerEngine::onEndOfVideo);

    LOG_DEBUG("PlayerEngine created");
}

PlayerEngine::~PlayerEngine()
{
    beginClose();
    m_pipeline->stopComponents();
    LOG_DEBUG("PlayerEngine destroyed");
}

// ─────────────────────────────────────────────────────────────────────────────
// QML 侧绑定视频输出组件
// ─────────────────────────────────────────────────────────────────────────────
void PlayerEngine::setSurface(FFmpegSurface* surface)
{
    if (surface)
        attachSurface(surface);
    else
        detachSurface(this->surface());
}

bool PlayerEngine::attachSurface(FFmpegSurface* surface)
{
    return !m_closing && m_pipeline->attachSurface(surface);
}

bool PlayerEngine::detachSurface(FFmpegSurface* surface)
{
    return m_pipeline->detachSurface(surface);
}

FFmpegSurface* PlayerEngine::surface() const
{
    return m_pipeline->surface();
}

bool PlayerEngine::hasOpenSession() const
{
    return m_pipeline->hasOpenSession();
}

bool PlayerEngine::canResumeAfterNavigation() const
{
    // 非零起始时间戳可能让进度条提前到顶。只有明确跳到片尾才在 EOF 前禁止续播。
    return !m_closing && m_state == Paused && hasOpenSession()
        && !m_completion.isMediaFinished() && !m_seekToEndRequested;
}

void PlayerEngine::beginClose()
{
    if (m_closing)
        return;

    m_closing = true;
    ++m_operation;
    m_seekState.reset();
    m_pipeline->beginClose();
}

// ─────────────────────────────────────────────────────────────────────────────
// 属性写方法
// ─────────────────────────────────────────────────────────────────────────────
void PlayerEngine::setVolume(float v)
{
    v = qBound(0.0f, v, 1.0f);
    if (m_closing || qFuzzyCompare(m_volume, v))
        return;
    m_volume = v;
    m_pipeline->setVolume(v);
    emit volumeChanged(m_volume);
}

void PlayerEngine::setMuted(bool m)
{
    if (m_closing || m_muted == m)
        return;
    m_muted = m;
    m_pipeline->setMuted(m);
    emit mutedChanged(m_muted);
}

bool PlayerEngine::canChangeRate() const
{
    return !m_closing && m_mediaInfo && m_seekState.acceptsPositionUpdate()
        && !m_playbackRateChangePending;
}

void PlayerEngine::setPlaybackRate(double playbackRate)
{
    if (m_closing)
        return;
    const auto operation = m_operation;
    if (!media_sdk::runtime::isPlaybackRateSupported(playbackRate)) {
        emit playbackRateChanged(m_playbackRate);
        if (operation == m_operation)
            setError(tr("Playback rate must be between 0.5x and 2.0x"));
        return;
    }
    if (m_playbackRateChangePending || (hasOpenSession() && !canChangeRate())) {
        emit playbackRateChanged(m_playbackRate);
        return;
    }
    if (media_sdk::runtime::playbackRatesEqual(m_playbackRate, playbackRate))
        return;

    setPlaybackRateChangePending(true);
    if (operation == m_operation)
        m_pipeline->setPlaybackRate(playbackRate);
}

// ─────────────────────────────────────────────────────────────────────────────
// 播放控制
// ─────────────────────────────────────────────────────────────────────────────
void PlayerEngine::open(const QUrl& url)
{
    if (m_closing)
        return;
    LOG_INFO("PlayerEngine: open({})", url.toString().toStdString());
    const QPointer<PlayerEngine> self(this);
    const auto operation = ++m_operation;
    resetMedia();
    if (!self || operation != m_operation)
        return;

    m_currentUrl = url;
    m_errorString.clear();
    m_completion.resetForOpen();
    if (m_pipeline->openFile(url) && self && operation == m_operation)
        setState(Playing);
}

void PlayerEngine::play()
{
    if (m_closing || !surface() || !hasOpenSession() || m_state == Playing)
        return;

    const auto operation = m_operation;
    m_seekToEndRequested = false;
    m_pipeline->setPaused(false);
    if (operation == m_operation)
        setState(Playing);
    LOG_INFO("PlayerEngine: play");
}

void PlayerEngine::pause()
{
    if (m_closing || m_state != Playing)
        return;

    const auto operation = m_operation;
    m_pipeline->setPaused(true);
    if (operation == m_operation)
        setState(Paused);
    LOG_INFO("PlayerEngine: pause");
}

void PlayerEngine::stop()
{
    ++m_operation;
    if (m_state == Stopped && !hasOpenSession() && !m_playbackRateChangePending)
        return;

    resetMedia();
}

void PlayerEngine::resetMedia()
{
    const bool wasActive = m_state != Stopped;
    const bool ratePending = m_playbackRateChangePending;
    const bool rateAvailable = canChangeRate();
    MediaInfo* const previousMediaInfo = m_mediaInfo;
    const bool hadMedia = previousMediaInfo != nullptr;
    m_state = Stopped;
    m_position = 0;
    m_duration = 0;
    m_seekToEndRequested = false;
    m_mediaInfo = nullptr;
    m_currentUrl.clear();
    m_completion.resetForStop();
    m_seekState.reset();
    const auto reset = m_seekState.resetVersion();
    m_playbackRateChangePending = false;
    const bool canSeekForwardDidChange = updateCanSeekForward();

    m_pipeline->stopComponents();
    m_pipeline->clearSurface();
    delete previousMediaInfo;

    // 重复 stop 会取消外层 open，但仍应完成本次清空通知。
    // 真正的媒体切换会再次 reset，使剩余通知失效。
    const QPointer<PlayerEngine> self(this);
    const auto current = [&] { return self && m_seekState.resetVersion() == reset; };
    if (current() && wasActive)
        emit playbackStateChanged(Stopped);
    if (current() && ratePending)
        emit playbackRateChangePendingChanged(false);
    if (current() && canSeekForwardDidChange)
        emit canSeekForwardChanged(m_canSeekForward);
    if (current() && rateAvailable)
        emit canChangeRateChanged();
    if (current() && wasActive)
        emit positionChanged(m_position);
    if (current() && wasActive)
        emit durationChanged(m_duration);
    if (current() && hadMedia)
        emit currentMediaChanged(nullptr);
}

void PlayerEngine::seek(qint64 positionMs)
{
    if (m_closing || !surface() || !m_mediaInfo || m_duration <= 0 || m_playbackRateChangePending)
        return;

    const qint64 targetPositionMs = std::clamp(positionMs, qint64 { 0 }, m_duration);
    LOG_INFO("PlayerEngine: seek to {}ms", targetPositionMs);

    const bool resumeAfterSeek = m_completion.resumeAfterFinishedSeek(m_state == Playing);

    const bool rateAvailable = canChangeRate();
    const int seekGeneration = m_seekState.begin(targetPositionMs);
    if (seekGeneration == 0)
        return;
    const quint64 seekResetVersion = m_seekState.resetVersion();

    // 通知各组件 seek
    m_pipeline->seek(targetPositionMs, seekGeneration, resumeAfterSeek);
    if (!m_seekState.isPending(seekGeneration))
        return;

    // 立即更新 UI 进度条（不等音频时钟重建）
    m_seekToEndRequested = targetPositionMs == m_duration;
    m_position = targetPositionMs;
    refreshCanSeekForward();
    if (rateAvailable && m_seekState.isPending(seekGeneration))
        emit canChangeRateChanged();
    if (m_seekState.isPending(seekGeneration))
        emit positionChanged(m_position);

    if (resumeAfterSeek && m_seekState.resetVersion() == seekResetVersion) {
        if (surface())
            setState(Playing);
        else
            m_pipeline->setPaused(true);
    }
}

void PlayerEngine::seekBy(qint64 deltaMs)
{
    if (!m_mediaInfo || (deltaMs > 0 && !m_canSeekForward))
        return;

    const qint64 basePosition = m_seekState.basePosition(m_position);
    const auto target = calculateRelativeSeekTarget(basePosition, m_duration, deltaMs);
    if (target)
        seek(*target);
}

void PlayerEngine::togglePlayPause()
{
    if (m_state == Playing)
        pause();
    else if (m_state == Paused)
        play();
}

// ─────────────────────────────────────────────────────────────────────────────
// 来自播放管线的媒体核心信号处理
// ─────────────────────────────────────────────────────────────────────────────
void PlayerEngine::onMediaInfoReady(qint64 durationMs, int width, int height, double fps,
                                    int sampleRate, int channels, quint64 channelLayoutMask,
                                    int sampleFmt, const QString& format)
{
    const auto operation = m_operation;
    LOG_INFO("PlayerEngine: mediaInfoReady dur={}ms {}x{} @{:.1f}fps {}Hz {}ch fmt={}", durationMs,
             width, height, fps, sampleRate, channels, sampleFmt);

    Q_UNUSED(channelLayoutMask);
    Q_UNUSED(sampleFmt);
    m_duration = durationMs;
    m_completion.setStreams(sampleRate > 0 && channels > 0,
                            width > 0 && height > 0);

    // 更新 MediaInfo（QML 侧显示文件信息）
    // onMediaInfoReady 通过 Qt::AutoConnection 在主线程执行，安全
    MediaInfo* const previousMediaInfo = m_mediaInfo;
    m_mediaInfo = new MediaInfo(m_currentUrl, QFileInfo(m_currentUrl.toLocalFile()).baseName(),
                                durationMs, width, height, format, this);
    const bool canSeekForwardDidChange = updateCanSeekForward();

    delete previousMediaInfo;
    if (operation == m_operation && canSeekForwardDidChange)
        emit canSeekForwardChanged(m_canSeekForward);
    if (operation == m_operation)
        emit durationChanged(m_duration);
    if (operation == m_operation)
        emit currentMediaChanged(m_mediaInfo);
    if (operation == m_operation)
        emit canChangeRateChanged();
}

void PlayerEngine::onDecoderError(const QString& msg, bool fatal)
{
    if (m_closing)
        return;
    if (fatal) {
        const QPointer<PlayerEngine> self(this);
        const auto operation = ++m_operation;
        resetMedia();
        if (!self || operation != m_operation)
            return;
    }
    setError(msg);
}

void PlayerEngine::onEndOfFile()
{
    LOG_INFO("PlayerEngine: end of file");
    // 不立即 stop，等 SDK runtime 完成音频/视频 drain 后再收尾。
    m_completion.markDecoderFinished();
    maybeFinishMedia();
}

void PlayerEngine::onDecoderPosition(qint64 posMs)
{
    // 尾帧 PTS 通常早于片长，预览期间保留用户指定的片尾位置。
    if (!m_seekState.acceptsPositionUpdate() || m_seekToEndRequested)
        return;
    // 音频最后一个缓冲区的时钟可能略超出容器时长。
    if (m_duration > 0)
        posMs = std::clamp(posMs, qint64 { 0 }, m_duration);
    const auto operation = m_operation;
    m_position = posMs;
    refreshCanSeekForward();
    if (operation == m_operation)
        emit positionChanged(m_position);
}

void PlayerEngine::onDecoderSeekCompleted(int generation, int serial)
{
    Q_UNUSED(serial);
    if (m_seekState.complete(generation))
        emit canChangeRateChanged();
}

void PlayerEngine::onPlaybackRateChanged(double playbackRate)
{
    if (!media_sdk::runtime::isPlaybackRateSupported(playbackRate))
        return;

    const auto operation = m_operation;
    m_playbackRate = playbackRate;
    emit playbackRateChanged(m_playbackRate);
    if (operation == m_operation)
        setPlaybackRateChangePending(false);
}

// ─────────────────────────────────────────────────────────────────────────────
// 来自 SDK runtime 音频 drain/position 信号处理
// ─────────────────────────────────────────────────────────────────────────────
void PlayerEngine::onAudioPosition(qint64 posMs)
{
    const auto operation = m_operation;
    m_position = posMs;
    refreshCanSeekForward();
    if (operation == m_operation)
        emit positionChanged(m_position);
}

void PlayerEngine::onEndOfAudio()
{
    LOG_INFO("PlayerEngine: end of audio");
    m_completion.markAudioFinished();
    maybeFinishMedia();
}

// ─────────────────────────────────────────────────────────────────────────────
// 来自 SDK runtime 视频 drain/position 信号处理
// ─────────────────────────────────────────────────────────────────────────────
void PlayerEngine::onVideoPosition(qint64 posMs)
{
    if (m_completion.hasAudio())
        return;

    const auto operation = m_operation;
    m_position = posMs;
    refreshCanSeekForward();
    if (operation == m_operation)
        emit positionChanged(m_position);
}

void PlayerEngine::onEndOfVideo()
{
    LOG_INFO("PlayerEngine: end of video");
    m_completion.markVideoFinished();
    maybeFinishMedia();
}

// ─────────────────────────────────────────────────────────────────────────────
// 内部状态管理
// ─────────────────────────────────────────────────────────────────────────────
void PlayerEngine::setState(PlaybackState s)
{
    if (m_state == s)
        return;
    m_state = s;
    emit playbackStateChanged(static_cast<int>(m_state));
}

void PlayerEngine::setPlaybackRateChangePending(bool pending)
{
    if (m_playbackRateChangePending == pending)
        return;
    const auto operation = m_operation;
    m_playbackRateChangePending = pending;
    const bool seekChanged = updateCanSeekForward();
    emit playbackRateChangePendingChanged(pending);
    if (operation == m_operation && seekChanged)
        emit canSeekForwardChanged(m_canSeekForward);
    if (operation == m_operation)
        emit canChangeRateChanged();
}

bool PlayerEngine::updateCanSeekForward()
{
    const bool available = !m_playbackRateChangePending && isForwardSeekAvailable(
        m_mediaInfo != nullptr,
        m_position,
        m_duration,
        m_completion.isMediaFinished());
    if (m_canSeekForward == available)
        return false;

    m_canSeekForward = available;
    return true;
}

void PlayerEngine::refreshCanSeekForward()
{
    const bool changed = updateCanSeekForward();
    if (!changed)
        return;

    emit canSeekForwardChanged(m_canSeekForward);
}

void PlayerEngine::setError(const QString& msg)
{
    m_errorString = msg;
    LOG_ERROR("PlayerEngine error: {}", msg.toStdString());
    emit errorOccurred(msg);
}

void PlayerEngine::maybeFinishMedia()
{
    if (!m_completion.shouldFinish())
        return;

    finishMedia();
}

void PlayerEngine::finishMedia()
{
    if (!m_completion.finish())
        return;

    const auto operation = m_operation;
    const bool canSeekForwardDidChange = updateCanSeekForward();
    m_pipeline->setPaused(true);
    if (operation == m_operation)
        setState(Paused);
    if (operation == m_operation && canSeekForwardDidChange)
        emit canSeekForwardChanged(m_canSeekForward);
    if (operation == m_operation && m_completion.isMediaFinished())
        emit endOfMedia();
}
