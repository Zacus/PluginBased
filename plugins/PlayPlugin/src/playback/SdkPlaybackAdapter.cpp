#include "playback/SdkPlaybackAdapter.h"

#include "Logger.h"
#include "media_sdk/runtime/PlaybackRate.h"

#include <QMetaObject>
#include <QPointer>
#include <QThread>

extern "C" {
#include <libavutil/samplefmt.h>
}

#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <utility>
#include <variant>

namespace {

std::filesystem::path pathFromUrl(const QUrl& url)
{
    const auto path = url.isLocalFile() ? url.toLocalFile() : url.toString();
#if defined(Q_OS_WIN)
    return std::filesystem::path(path.toStdWString());
#else
    return std::filesystem::path(path.toStdString());
#endif
}

qint64 toMilliseconds(std::chrono::milliseconds value)
{
    return static_cast<qint64>(value.count());
}

bool isObjectThread(const QObject& object)
{
    return QThread::currentThread() == object.thread();
}

} // namespace

class SdkPlaybackAdapter::SessionEventBridge final
    : public media_sdk::session::ISessionEvents
{
public:
    SessionEventBridge(SdkPlaybackAdapter& adapter, std::uint64_t eventSerial)
        : m_adapter(adapter)
        , m_eventSerial(eventSerial)
    {
    }

    void onEvent(const media_sdk::PlayerEvent& event) override
    {
        m_adapter.postSessionEvent(event, m_eventSerial);
    }

    void onRuntimeDiagnostics(media_sdk::runtime::RuntimeDiagnostics diagnostics) override
    {
        m_adapter.postRuntimeDiagnostics(diagnostics, m_eventSerial);
    }

    void onNativeRenderingFailed() override
    {
        m_adapter.postNativeRenderingFailed(m_eventSerial);
    }

private:
    SdkPlaybackAdapter& m_adapter;
    const std::uint64_t m_eventSerial;
};

namespace {

class RealSdkPlaybackSession final : public ISdkPlaybackSession {
public:
    RealSdkPlaybackSession(media_sdk::session::PlaybackSessionConfig config,
                           media_sdk::session::PlaybackSessionDependencies dependencies)
        : m_session(std::move(config), dependencies)
    {
    }

    media_sdk::Result<void> open(const std::filesystem::path& path) override
    {
        return m_session.open(path);
    }

    void play() override
    {
        m_session.play();
    }

    void pause() override
    {
        m_session.pause();
    }

    void stop() override
    {
        m_session.stop();
    }

    media_sdk::Result<void> seek(std::chrono::milliseconds position,
                                 media_sdk::SeekPlaybackMode mode) override
    {
        return m_session.seek(position, mode);
    }

    media_sdk::Result<void> setPlaybackRate(double playbackRate) override
    {
        return m_session.setPlaybackRate(playbackRate);
    }

    double playbackRate() const override
    {
        return m_session.playbackRate();
    }

    void setAudioControls(media_sdk::runtime::RuntimeAudioControls controls) override
    {
        m_session.setAudioControls(controls);
    }

    void notifyNativeRenderingFailed() override
    {
        m_session.notifyNativeRenderingFailed();
    }

    media_sdk::runtime::RuntimeTimeline timeline() const override
    {
        return m_session.timeline();
    }

private:
    media_sdk::session::PlaybackSession m_session;
};

SdkPlaybackSessionFactory defaultSessionFactory()
{
    return [](media_sdk::session::PlaybackSessionConfig config,
              media_sdk::session::PlaybackSessionDependencies dependencies) {
        return std::make_unique<RealSdkPlaybackSession>(std::move(config), dependencies);
    };
}

} // namespace

SdkPlaybackAdapter::SdkPlaybackAdapter(
    media_sdk::runtime::IAudioOutput* audioOutput,
    media_sdk::runtime::IVideoPresenter* videoPresenter,
    media_sdk::runtime::IAudioTempoProcessor* audioTempoProcessor,
    QObject* parent)
    : SdkPlaybackAdapter(
          audioOutput,
          videoPresenter,
          audioTempoProcessor,
          defaultSessionFactory(),
          parent)
{
}

SdkPlaybackAdapter::SdkPlaybackAdapter(
    media_sdk::runtime::IAudioOutput* audioOutput,
    media_sdk::runtime::IVideoPresenter* videoPresenter,
    media_sdk::runtime::IAudioTempoProcessor* audioTempoProcessor,
    SdkPlaybackSessionFactory sessionFactory,
    QObject* parent)
    : QObject(parent)
    , m_audioOutput(audioOutput)
    , m_videoPresenter(videoPresenter)
    , m_audioTempoProcessor(audioTempoProcessor)
    , m_sessionFactory(std::move(sessionFactory))
{
}

SdkPlaybackAdapter::~SdkPlaybackAdapter()
{
    stopDecoding();
}

void SdkPlaybackAdapter::openFile(const QUrl& url)
{
    if (!isObjectThread(*this)) {
        QMetaObject::invokeMethod(this,
                                  [this, url]() {
                                      openFile(url);
                                  },
                                  Qt::QueuedConnection);
        return;
    }

    (void)tryOpenFile(url);
}

bool SdkPlaybackAdapter::tryOpenFile(const QUrl& url)
{
    if (!isObjectThread(*this))
        return false;

    stopDecoding();
    std::uint64_t eventSerial = 0;
    {
        std::lock_guard lock(m_mutex);
        m_paused = false;
        eventSerial = ++m_eventSerial;
    }

    auto eventBridge = std::make_unique<SessionEventBridge>(*this, eventSerial);
    const auto dependencies = media_sdk::session::PlaybackSessionDependencies {
        .audioOutput = m_audioOutput,
        .videoPresenter = m_videoPresenter,
        .events = eventBridge.get(),
        .audioTempoProcessor = m_audioTempoProcessor,
    };
    auto session = m_sessionFactory
        ? m_sessionFactory(sessionConfig(), dependencies)
        : nullptr;
    if (!session) {
        emit errorOccurred(QStringLiteral("SdkPlaybackAdapter session factory returned null"));
        return false;
    }

    const auto path = pathFromUrl(url);
    const auto result = session->open(path);
    if (!result.ok()) {
        session.reset();
        emit errorOccurred(QString::fromStdString(result.error().message));
        return false;
    }

    {
        std::lock_guard lock(m_mutex);
        if (eventSerial != m_eventSerial)
            return false;
        m_session = std::move(session);
        m_sessionEventBridge = std::move(eventBridge);
    }

    m_session->play();
    return true;
}

bool SdkPlaybackAdapter::hasOpenSession() const
{
    return isObjectThread(*this) && m_session != nullptr;
}

void SdkPlaybackAdapter::setPaused(bool paused)
{
    if (!isObjectThread(*this)) {
        QMetaObject::invokeMethod(this,
                                  [this, paused]() {
                                      setPaused(paused);
                                  },
                                  Qt::QueuedConnection);
        return;
    }

    m_paused = paused;

    ISdkPlaybackSession* session = nullptr;
    {
        std::lock_guard lock(m_mutex);
        session = m_session.get();
    }
    if (!session)
        return;

    paused ? session->pause() : session->play();
}

void SdkPlaybackAdapter::seek(qint64 positionMs, int generation, bool resumeAfterSeek)
{
    if (!isObjectThread(*this)) {
        QMetaObject::invokeMethod(this,
                                  [this, positionMs, generation, resumeAfterSeek]() {
                                      seek(positionMs, generation, resumeAfterSeek);
                                  },
                                  Qt::QueuedConnection);
        return;
    }

    const auto position = std::chrono::milliseconds(positionMs);
    {
        std::lock_guard lock(m_mutex);
        if (!m_session || m_rateChangePending)
            return;
        m_lastDiscontinuity = ++m_commandSerial;
        m_pendingSeek = PendingSeek { position, generation };
    }

    // The SDK may already have drained while its EOF is still queued in Qt.
    // A seek supersedes that EOF, so carry the current play intent with it.
    const auto mode = (resumeAfterSeek || !m_paused)
        ? media_sdk::SeekPlaybackMode::ResumePlayback
        : media_sdk::SeekPlaybackMode::PreservePlaybackState;
    const auto result = m_session->seek(position, mode);
    if (!result.ok()) {
        {
            std::lock_guard lock(m_mutex);
            m_pendingSeek.reset();
        }
        emit errorOccurred(QString::fromStdString(result.error().message));
        return;
    }

    if (resumeAfterSeek) {
        std::lock_guard lock(m_mutex);
        m_paused = false;
    }
}

void SdkPlaybackAdapter::stopDecoding()
{
    if (!isObjectThread(*this)) {
        QMetaObject::invokeMethod(this,
                                  [this]() {
                                      stopDecoding();
                                  },
                                  Qt::QueuedConnection);
        return;
    }

    std::unique_ptr<SessionEventBridge> eventBridge;
    std::unique_ptr<ISdkPlaybackSession> session;
    {
        std::lock_guard lock(m_mutex);
        ++m_eventSerial;
        m_pendingSeek.reset();
        m_rateChangePending = false;
        session = std::move(m_session);
        eventBridge = std::move(m_sessionEventBridge);
    }

    if (session) {
        session->stop();
        session.reset();
    }
    eventBridge.reset();
}

void SdkPlaybackAdapter::setVideoToolboxDirectRenderingEnabled(bool enabled)
{
    if (!isObjectThread(*this)) {
        QMetaObject::invokeMethod(this,
                                  [this, enabled]() {
                                      setVideoToolboxDirectRenderingEnabled(enabled);
                                  },
                                  Qt::QueuedConnection);
        return;
    }

    std::lock_guard lock(m_mutex);
    m_directNativeVideoEnabled = enabled;
}

void SdkPlaybackAdapter::notifyNativeRenderingFailed()
{
    if (!isObjectThread(*this)) {
        QMetaObject::invokeMethod(this,
                                  [this]() {
                                      notifyNativeRenderingFailed();
                                  },
                                  Qt::QueuedConnection);
        return;
    }

    ISdkPlaybackSession* session = nullptr;
    {
        std::lock_guard lock(m_mutex);
        m_directNativeVideoEnabled = false;
        session = m_session.get();
    }

    if (session)
        session->notifyNativeRenderingFailed();
}

void SdkPlaybackAdapter::setVolume(float volume)
{
    if (!isObjectThread(*this)) {
        QMetaObject::invokeMethod(this,
                                  [this, volume]() {
                                      setVolume(volume);
                                  },
                                  Qt::QueuedConnection);
        return;
    }

    ISdkPlaybackSession* session = nullptr;
    media_sdk::runtime::RuntimeAudioControls controls;
    {
        std::lock_guard lock(m_mutex);
        m_volume = std::clamp(volume, 0.0f, 1.0f);
        controls = {
            .volume = m_volume,
            .muted = m_muted,
        };
        session = m_session.get();
    }
    if (session)
        session->setAudioControls(controls);
}

void SdkPlaybackAdapter::setMuted(bool muted)
{
    if (!isObjectThread(*this)) {
        QMetaObject::invokeMethod(this,
                                  [this, muted]() {
                                      setMuted(muted);
                                  },
                                  Qt::QueuedConnection);
        return;
    }

    ISdkPlaybackSession* session = nullptr;
    media_sdk::runtime::RuntimeAudioControls controls;
    {
        std::lock_guard lock(m_mutex);
        m_muted = muted;
        controls = {
            .volume = m_volume,
            .muted = m_muted,
        };
        session = m_session.get();
    }
    if (session)
        session->setAudioControls(controls);
}

void SdkPlaybackAdapter::setPlaybackRate(double playbackRate)
{
    if (!isObjectThread(*this)) {
        QMetaObject::invokeMethod(this,
                                  [this, playbackRate]() {
                                      setPlaybackRate(playbackRate);
                                  },
                                  Qt::QueuedConnection);
        return;
    }

    if (!media_sdk::runtime::isPlaybackRateSupported(playbackRate)) {
        reportRateFailure(QStringLiteral("Playback rate must be between 0.5x and 2.0x"));
        return;
    }

    ISdkPlaybackSession* session = nullptr;
    {
        std::lock_guard lock(m_mutex);
        if (m_rateChangePending || m_pendingSeek)
            return;
        if (media_sdk::runtime::playbackRatesEqual(
                playbackRate,
                m_confirmedPlaybackRate)) {
            return;
        }
        session = m_session.get();
        if (session) {
            ++m_commandSerial;
            m_rateChangePending = true;
        } else {
            m_confirmedPlaybackRate = playbackRate;
        }
    }

    if (!session) {
        emit playbackRateChanged(playbackRate);
        return;
    }

    const auto before = session->timeline();
    const auto result = session->setPlaybackRate(playbackRate);
    const auto after = session->timeline();
    if (before.sessionId != after.sessionId || before.generation != after.generation) {
        std::lock_guard lock(m_mutex);
        m_lastDiscontinuity = m_commandSerial;
    }
    if (!result.ok()) {
        // A rejected rate keeps the old clock. A failed seek after a timeline
        // change stops PlaybackSession and invalidates its runtime instead.
        const bool stopped = after.sessionId == 0;
        reportRateFailure(QString::fromStdString(result.error().message), stopped);
    }
}

double SdkPlaybackAdapter::playbackRate() const
{
    std::lock_guard lock(m_mutex);
    return m_confirmedPlaybackRate;
}

SdkPlaybackAdapter::CommandSnapshot SdkPlaybackAdapter::snapshotCommand(
    std::uint64_t eventSerial,
    const media_sdk::SeekCompletedEvent* completion) const
{
    std::lock_guard lock(m_mutex);
    std::optional<int> generation;
    if (m_pendingSeek && (!completion || completion->requestedPosition == m_pendingSeek->requestedPosition))
        generation = m_pendingSeek->generation;
    return { eventSerial, m_commandSerial, generation, m_rateChangePending };
}

bool SdkPlaybackAdapter::acceptsCommand(const CommandSnapshot& command) const
{
    std::lock_guard lock(m_mutex);
    return m_session && command.eventSerial == m_eventSerial
        && command.commandSerial == m_commandSerial;
}

bool SdkPlaybackAdapter::acceptsEof(const CommandSnapshot& command) const
{
    std::lock_guard lock(m_mutex);
    return m_session && command.eventSerial == m_eventSerial
        && command.commandSerial >= m_lastDiscontinuity;
}

void SdkPlaybackAdapter::finishSeek(const CommandSnapshot& command)
{
    {
        std::lock_guard lock(m_mutex);
        if (!m_pendingSeek || command.seekGeneration != m_pendingSeek->generation)
            return;
        m_pendingSeek.reset();
    }
    const auto serial = static_cast<int>(m_session->timeline().generation);
    emit seekCompleted(*command.seekGeneration, serial);
}

void SdkPlaybackAdapter::finishRateChange(double playbackRate)
{
    if (!media_sdk::runtime::isPlaybackRateSupported(playbackRate)) {
        reportRateFailure(QStringLiteral("SDK returned an invalid playback rate"));
        return;
    }
    {
        std::lock_guard lock(m_mutex);
        m_rateChangePending = false;
        m_confirmedPlaybackRate = playbackRate;
    }
    emit playbackRateChanged(playbackRate);
}

void SdkPlaybackAdapter::reportRateFailure(const QString& message, bool fatal)
{
    std::uint64_t eventSerial = 0;
    double confirmedRate = 0.0;
    {
        std::lock_guard lock(m_mutex);
        m_rateChangePending = false;
        confirmedRate = m_confirmedPlaybackRate;
        eventSerial = m_eventSerial;
    }
    QPointer<SdkPlaybackAdapter> guard(this);
    emit playbackRateChanged(confirmedRate);
    if (guard && eventSerial == m_eventSerial)
        emit errorOccurred(message, fatal);
}

void SdkPlaybackAdapter::postSessionEvent(const media_sdk::PlayerEvent& event,
                                          std::uint64_t eventSerial)
{
    const auto* completion = std::get_if<media_sdk::SeekCompletedEvent>(&event.payload);
    const auto command = snapshotCommand(eventSerial, completion);
    QMetaObject::invokeMethod(this, [this, event, command] {
        handleSessionEvent(event, command);
    }, Qt::QueuedConnection);
}

void SdkPlaybackAdapter::postRuntimeDiagnostics(
    media_sdk::runtime::RuntimeDiagnostics diagnostics,
    std::uint64_t eventSerial)
{
    QMetaObject::invokeMethod(this,
                              [this, diagnostics, eventSerial]() {
                                  handleRuntimeDiagnostics(diagnostics, eventSerial);
                              },
                              Qt::QueuedConnection);
}

void SdkPlaybackAdapter::postNativeRenderingFailed(std::uint64_t eventSerial)
{
    const auto command = snapshotCommand(eventSerial);
    QMetaObject::invokeMethod(this, [this, command] {
        handleNativeRenderingFailed(command);
    }, Qt::QueuedConnection);
}

void SdkPlaybackAdapter::handleSessionEvent(
    const media_sdk::PlayerEvent& event,
    const CommandSnapshot& command)
{
    if (!acceptsEventSerial(command.eventSerial))
        return;

    if (const auto* payload = std::get_if<media_sdk::MediaInfoEvent>(&event.payload)) {
        emit mediaInfoReady(toMilliseconds(payload->info.duration),
                            payload->info.width,
                            payload->info.height,
                            payload->info.fps,
                            payload->info.sampleRate,
                            payload->info.channels,
                            static_cast<quint64>(payload->info.channelLayoutMask),
                            static_cast<int>(AV_SAMPLE_FMT_FLT),
                            QString::fromStdString(payload->info.formatName));
        return;
    }

    if (const auto* payload = std::get_if<media_sdk::ErrorEvent>(&event.payload)) {
        const auto message = QString::fromStdString(payload->error.message);
        if (m_rateChangePending)
            reportRateFailure(message, true);
        else
            emit errorOccurred(message);
        return;
    }

    if (const auto* payload = std::get_if<media_sdk::DecodePerformanceEvent>(&event.payload)) {
        const auto& pool = payload->videoPicturePool;
        const auto& decoderPool = payload->decoderBufferPool;
        LOG_INFO("PlayPerf: decoder={} decoded={} transfer_avg={}us transfer_max={}us "
                 "normalize_avg={}us normalize_max={}us push_wait_avg={}us push_wait_max={}us",
                 payload->decoderName,
                 payload->decodedVideoFrames,
                 payload->transferAverageUs,
                 payload->transferMaxUs,
                 payload->normalizeAverageUs,
                 payload->normalizeMaxUs,
                 payload->framePushAverageWaitUs,
                 payload->framePushMaxWaitUs);
        if (pool.acquireCount > 0) {
            LOG_INFO("PlayPerf: pool acquire={} reuse={} alloc={} transient={} "
                     "high={} retained={} inflight={}",
                     pool.acquireCount,
                     pool.reuseCount,
                     pool.allocationCount,
                     pool.transientAllocationCount,
                     pool.highWatermark,
                     pool.retainedCount,
                     pool.inFlightCount);
        }
        if (decoderPool.callbackCount > 0) {
            LOG_INFO("PlayPerf: decoder_pool callback={} pooled={} fallback={} rebuild={} "
                     "plane_acquire={} plane_alloc={}",
                     decoderPool.callbackCount,
                     decoderPool.pooledFrameCount,
                     decoderPool.fallbackCount,
                     decoderPool.poolRebuildCount,
                     decoderPool.planeAcquireCount,
                     decoderPool.planeAllocationCount);
        }
        return;
    }

    if (std::holds_alternative<media_sdk::EndOfFileEvent>(event.payload)) {
        if (!acceptsEof(command))
            return;
        QPointer<SdkPlaybackAdapter> guard(this);
        emit endOfFile();
        if (!guard || !acceptsEof(command))
            return;
        emit endOfAudio();
        if (guard && acceptsEof(command))
            emit endOfVideo();
        return;
    }

    if (!acceptsCommand(command))
        return;

    if (const auto* payload = std::get_if<media_sdk::PlaybackRateChangedEvent>(&event.payload)) {
        if (command.rateChangePending && m_rateChangePending)
            finishRateChange(payload->playbackRate);
        return;
    }

    if (std::holds_alternative<media_sdk::SeekCompletedEvent>(event.payload)) {
        finishSeek(command);
        return;
    }

    if (const auto* payload = std::get_if<media_sdk::PositionChangedEvent>(&event.payload)) {
        emit positionChanged(toMilliseconds(payload->position));
    }
}

void SdkPlaybackAdapter::handleRuntimeDiagnostics(
    media_sdk::runtime::RuntimeDiagnostics diagnostics,
    std::uint64_t eventSerial)
{
    if (!acceptsEventSerial(eventSerial))
        return;

    LOG_INFO("PlayPerf: sdk video={} native={} cpu={} fallback={} wait_us={} "
             "audio_bp={} video_bp={} audio_hw={} video_hw={} eof={}/{} abort={}",
             diagnostics.videoPresented,
             diagnostics.nativePresented,
             diagnostics.cpuPresented,
             diagnostics.nativeFallbacks,
             diagnostics.decodeFramePushWaitUs,
             diagnostics.audioBackpressureCount,
             diagnostics.videoBackpressureCount,
             diagnostics.audioQueueHighWatermark,
             diagnostics.videoQueueHighWatermark,
             diagnostics.eofAccepted,
             diagnostics.eofPresented,
             diagnostics.queueAbortCount);

    const bool hasPicturePoolActivity = diagnostics.videoPicturePoolAcquireCount > 0
        || diagnostics.videoPicturePoolReuseCount > 0
        || diagnostics.videoPicturePoolAllocationCount > 0
        || diagnostics.videoPicturePoolTransientAllocationCount > 0;
    if (hasPicturePoolActivity) {
        LOG_INFO("PlayPerf: pool acquire={} reuse={} alloc={} transient={} "
                 "high={} retained={} inflight={}",
                 diagnostics.videoPicturePoolAcquireCount,
                 diagnostics.videoPicturePoolReuseCount,
                 diagnostics.videoPicturePoolAllocationCount,
                 diagnostics.videoPicturePoolTransientAllocationCount,
                 diagnostics.videoPicturePoolHighWatermark,
                 diagnostics.videoPicturePoolRetainedCount,
                 diagnostics.videoPicturePoolInFlightCount);
    }
    if (diagnostics.decoderBufferPoolCallbackCount > 0) {
        LOG_INFO("PlayPerf: decoder_pool callback={} pooled={} fallback={} rebuild={} "
                 "plane_acquire={} plane_alloc={}",
                 diagnostics.decoderBufferPoolCallbackCount,
                 diagnostics.decoderBufferPoolPooledFrameCount,
                 diagnostics.decoderBufferPoolFallbackCount,
                 diagnostics.decoderBufferPoolRebuildCount,
                 diagnostics.decoderBufferPoolPlaneAcquireCount,
                 diagnostics.decoderBufferPoolPlaneAllocationCount);
    }
}

void SdkPlaybackAdapter::handleNativeRenderingFailed(const CommandSnapshot& command)
{
    if (!acceptsEventSerial(command.eventSerial))
        return;

    // CPU fallback belongs to the media. Only the command it superseded may
    // be released, including when a direct signal handler issues a new seek.
    QPointer<SdkPlaybackAdapter> guard(this);
    emit nativeRenderingFailed();
    if (!guard || !acceptsCommand(command))
        return;
    if (command.seekGeneration)
        finishSeek(command);
    else if (command.rateChangePending && m_rateChangePending)
        finishRateChange(m_session->playbackRate());
}

media_sdk::session::PlaybackSessionConfig SdkPlaybackAdapter::sessionConfig() const
{
    std::lock_guard lock(m_mutex);
    media_sdk::session::PlaybackSessionConfig config;
    config.core.enableDecoderBufferPool = true;
    config.core.preferNativeVideoFrames = m_directNativeVideoEnabled;
    config.preferNativeVideoFrames = m_directNativeVideoEnabled;
    config.runtime.audioControls = {
        .volume = m_volume,
        .muted = m_muted,
    };
    config.runtime.playbackRate = m_confirmedPlaybackRate;
    return config;
}

bool SdkPlaybackAdapter::acceptsEventSerial(std::uint64_t eventSerial) const
{
    std::lock_guard lock(m_mutex);
    return eventSerial == m_eventSerial && m_session;
}
