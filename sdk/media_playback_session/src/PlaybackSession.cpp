#include "media_sdk/session/PlaybackSession.h"

#include "PlaybackSessionTestHooks.h"
#include "SessionEventRouter.h"
#include "SessionFrameRouter.h"
#include "SessionTimeline.h"

#include "media_sdk/Error.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace media_sdk::session {
namespace {

MediaError makeSessionError(MediaErrorCode code, std::string message)
{
    return {
        .code = code,
        .message = std::move(message),
        .detail = {},
    };
}

Result<void> sessionFailure(MediaErrorCode code, std::string message)
{
    return Result<void>::failure(makeSessionError(code, std::move(message)));
}

Result<runtime::RuntimeTimeline> runtimeFailure(MediaErrorCode code, std::string message)
{
    return Result<runtime::RuntimeTimeline>::failure(makeSessionError(code, std::move(message)));
}

bool sameTimeline(runtime::RuntimeTimeline lhs, runtime::RuntimeTimeline rhs)
{
    return lhs.sessionId == rhs.sessionId && lhs.generation == rhs.generation;
}

bool hasAudio(const MediaInfo& info)
{
    return info.sampleRate > 0 && info.channels > 0;
}

runtime::RuntimePlayerConfig runtimeConfigForMedia(PlaybackSessionConfig sessionConfig,
                                                   const MediaInfo& info)
{
    auto config = sessionConfig.runtime;
    const bool mediaHasAudio = hasAudio(info);
    config.audioFormat = {
        .sampleRate = mediaHasAudio ? info.sampleRate : sessionConfig.runtime.audioFormat.sampleRate,
        .channels = mediaHasAudio ? info.channels : sessionConfig.runtime.audioFormat.channels,
        .sampleFormat = runtime::AudioSampleFormat::Float32,
    };
    config.outputPolicy = sessionConfig.preferNativeVideoFrames
        ? runtime::VideoOutputPolicy::PreferNative
        : runtime::VideoOutputPolicy::CpuOnly;
    config.audioClockEnabled = mediaHasAudio;
    return config;
}

class CorePlayerAdapter final : public detail::IPlaybackSessionCorePlayer {
public:
    CorePlayerAdapter(PlayerConfig config, IEventSink& events, IDecodeFrameSink& frames)
        : m_player(std::move(config), events, frames)
    {
    }

    Result<void> open(const std::filesystem::path& path) override
    {
        return m_player.open(path);
    }

    void play() override
    {
        m_player.play();
    }

    void pause() override
    {
        m_player.pause();
    }

    void stop() override
    {
        m_player.stop();
    }

    Result<void> seek(std::chrono::milliseconds position,
                      SeekPlaybackMode mode,
                      SeekRequestId requestId) override
    {
        return m_player.seek(position, mode, requestId);
    }

    PlayerDiagnostics diagnostics() const override
    {
        return m_player.diagnostics();
    }

private:
    Player m_player;
};

class RuntimePlayerAdapter final : public detail::IPlaybackSessionRuntimePlayer {
public:
    RuntimePlayerAdapter(runtime::RuntimePlayerConfig config,
                         runtime::RuntimePlayerDependencies dependencies)
        : m_player(std::move(config), dependencies)
    {
    }

    Result<void> open() override
    {
        return m_player.open();
    }

    runtime::RuntimeFramePushResult enqueueAudio(runtime::RuntimeAudioFrame frame) override
    {
        return m_player.enqueueAudio(std::move(frame));
    }

    runtime::RuntimeFramePushResult enqueueVideo(runtime::RuntimeVideoFrame frame) override
    {
        return m_player.enqueueVideo(std::move(frame));
    }

    void enqueueEndOfStream(runtime::SessionId sessionId, runtime::Generation generation) override
    {
        m_player.enqueueEndOfStream(sessionId, generation);
    }

    void pause() override
    {
        m_player.pause();
    }

    void resume() override
    {
        m_player.resume();
    }

    void setAudioControls(runtime::RuntimeAudioControls controls) override
    {
        m_player.setAudioControls(controls);
    }

    void seek(std::chrono::microseconds position) override
    {
        m_player.seek(position);
    }

    Result<void> setPlaybackRate(
        double playbackRate,
        std::chrono::microseconds position) override
    {
        return m_player.setPlaybackRate(playbackRate, position);
    }

    double playbackRate() const override
    {
        return m_player.playbackRate();
    }

    void completeSeek(runtime::SessionId sessionId, runtime::Generation generation) override
    {
        m_player.completeSeek(sessionId, generation);
    }

    void notifyPresenterFailure(runtime::PresentStatus reason) override
    {
        m_player.notifyPresenterFailure(reason);
    }

    void stop() override
    {
        m_player.stop();
    }

    runtime::RuntimeDiagnostics diagnostics() const override
    {
        return m_player.diagnostics();
    }

    runtime::ClockSnapshot clock() const override
    {
        return m_player.clock();
    }

    runtime::RuntimeTimeline timeline() const override
    {
        return m_player.timeline();
    }

private:
    runtime::RuntimePlayer m_player;
};

std::shared_ptr<detail::PlaybackSessionFactories> makeDefaultFactories()
{
    auto factories = std::make_shared<detail::PlaybackSessionFactories>();
    factories->createCore =
        [](PlayerConfig config, IEventSink& events, IDecodeFrameSink& frames) {
            return std::make_shared<CorePlayerAdapter>(std::move(config), events, frames);
        };
    factories->createRuntime =
        [](runtime::RuntimePlayerConfig config, runtime::RuntimePlayerDependencies dependencies) {
            return std::make_shared<RuntimePlayerAdapter>(std::move(config), dependencies);
        };
    return factories;
}

} // namespace

class PlaybackSessionRuntimeControl {
public:
    [[nodiscard("runtime open result controls frame acceptance")]]
    Result<runtime::RuntimeTimeline> openRuntimeForMedia(const MediaInfo& info)
    {
        if (openRuntimeForMediaHandler)
            return openRuntimeForMediaHandler(info);
        return runtimeFailure(MediaErrorCode::InternalStateError,
                              "PlaybackSession runtime open handler is not configured");
    }

    void completeSeek(runtime::RuntimeTimeline runtimeTimeline)
    {
        if (completeSeekHandler)
            completeSeekHandler(runtimeTimeline);
    }

    void enqueueEndOfStream(runtime::RuntimeTimeline runtimeTimeline)
    {
        if (enqueueEndOfStreamHandler)
            enqueueEndOfStreamHandler(runtimeTimeline);
    }

    [[nodiscard("empty means no current runtime clock is available for this timeline")]]
    std::optional<runtime::ClockSnapshot> playbackClock(runtime::RuntimeTimeline runtimeTimeline)
    {
        if (playbackClockHandler)
            return playbackClockHandler(runtimeTimeline);
        return std::nullopt;
    }

    std::function<Result<runtime::RuntimeTimeline>(const MediaInfo&)> openRuntimeForMediaHandler;
    std::function<void(runtime::RuntimeTimeline)> completeSeekHandler;
    std::function<void(runtime::RuntimeTimeline)> enqueueEndOfStreamHandler;
    std::function<std::optional<runtime::ClockSnapshot>(runtime::RuntimeTimeline)> playbackClockHandler;
};

struct PlaybackSession::Impl final
    : private IEventSink
    , private IDecodeFrameSink
    , private runtime::IRuntimePlayerEvents
{
    enum class PlaybackCommandState {
        Idle,
        Playing,
        Paused,
        Completed,
        Error,
    };

    Impl(PlaybackSessionConfig sessionConfig,
         PlaybackSessionDependencies sessionDependencies,
         std::shared_ptr<detail::PlaybackSessionFactories> sessionFactories)
        : config(std::move(sessionConfig))
        , dependencies(sessionDependencies)
        , factories(std::move(sessionFactories))
        , eventRouter(runtimeControl, timelineState, dependencies.events)
    {
        runtimeControl.openRuntimeForMediaHandler =
            [this](const MediaInfo& info) { return openRuntimeForMedia(info); };
        runtimeControl.completeSeekHandler =
            [this](runtime::RuntimeTimeline runtimeTimeline) { completeSeek(runtimeTimeline); };
        runtimeControl.enqueueEndOfStreamHandler =
            [this](runtime::RuntimeTimeline runtimeTimeline) { enqueueEndOfStream(runtimeTimeline); };
        runtimeControl.playbackClockHandler =
            [this](runtime::RuntimeTimeline runtimeTimeline) { return playbackClock(runtimeTimeline); };
    }

    ~Impl() override
    {
        stop();
    }

    Result<void> open(const std::filesystem::path& path)
    {
        std::lock_guard discontinuityLock(m_discontinuityMutex);
        if (path.empty())
            return sessionFailure(MediaErrorCode::OpenFailed, "Cannot open an empty media path");
        if (!dependencies.audioOutput) {
            return sessionFailure(MediaErrorCode::InternalStateError,
                                  "PlaybackSession requires audio output");
        }
        if (!dependencies.videoPresenter) {
            return sessionFailure(MediaErrorCode::InternalStateError,
                                  "PlaybackSession requires video presenter");
        }
        if (!factories || !factories->createCore || !factories->createRuntime) {
            return sessionFailure(MediaErrorCode::InternalStateError,
                                  "PlaybackSession factories are not configured");
        }

        stopLocked();

        auto newCore = factories->createCore(config.core,
                                             static_cast<IEventSink&>(*this),
                                             static_cast<IDecodeFrameSink&>(*this));
        if (!newCore) {
            return sessionFailure(MediaErrorCode::InternalStateError,
                                  "PlaybackSession core factory returned null");
        }

        {
            std::lock_guard lock(m_mutex);
            currentPath = path;
            core = newCore;
            ++lifecycleEpoch;
        }

        eventRouter.beginOpen();
        const auto result = newCore->open(path);
        if (!result.ok())
            stopLocked();
        return result;
    }

    void play()
    {
        std::lock_guard discontinuityLock(m_discontinuityMutex);
        {
            std::lock_guard lock(m_mutex);
            commandState = PlaybackCommandState::Playing;
        }

        auto handles = currentHandles();
        if (handles.runtimePlayer) {
            handles.runtimePlayer->resume();
            // A failed device resume can synchronously deliver onRuntimeError().
            std::lock_guard lock(m_mutex);
            if (runtimePlayer != handles.runtimePlayer || core != handles.corePlayer
                || commandState != PlaybackCommandState::Playing) {
                return;
            }
        }
        if (handles.corePlayer)
            handles.corePlayer->play();
    }

    void pause()
    {
        std::lock_guard discontinuityLock(m_discontinuityMutex);
        {
            std::lock_guard lock(m_mutex);
            commandState = PlaybackCommandState::Paused;
        }

        auto handles = currentHandles();
        if (handles.runtimePlayer)
            handles.runtimePlayer->pause();
        if (handles.corePlayer)
            handles.corePlayer->pause();
    }

    void setAudioControls(runtime::RuntimeAudioControls controls)
    {
        std::shared_ptr<detail::IPlaybackSessionRuntimePlayer> currentRuntime;
        {
            std::lock_guard lock(m_mutex);
            config.runtime.audioControls = controls;
            currentRuntime = runtimePlayer;
        }
        if (currentRuntime)
            currentRuntime->setAudioControls(controls);
    }

    void stop()
    {
        std::lock_guard discontinuityLock(m_discontinuityMutex);
        stopLocked();
    }

    void stopLocked()
    {
        std::shared_ptr<detail::IPlaybackSessionCorePlayer> coreToStop;
        std::shared_ptr<detail::IPlaybackSessionRuntimePlayer> runtimeToStop;

        eventRouter.cancelFrameAcceptance();

        {
            std::lock_guard lock(m_mutex);
            coreToStop = std::move(core);
            runtimeToStop = std::move(runtimePlayer);
            currentPath.clear();
            handledFallbackTimeline.reset();
            commandState = PlaybackCommandState::Idle;
            ++lifecycleEpoch;
        }

        if (runtimeToStop)
            runtimeToStop->stop();
        if (coreToStop)
            coreToStop->stop();
    }

    Result<void> seek(std::chrono::milliseconds position)
    {
        return seek(position, SeekPlaybackMode::PreservePlaybackState);
    }

    Result<void> seek(std::chrono::milliseconds position, SeekPlaybackMode mode)
    {
        std::lock_guard discontinuityLock(m_discontinuityMutex);
        if (position < std::chrono::milliseconds { 0 })
            return sessionFailure(MediaErrorCode::SeekFailed, "Cannot seek to a negative position");

        Handles handles;
        SeekRequestId requestId = 0;
        PlaybackCommandState stateBeforeSeek;
        {
            std::lock_guard lock(m_mutex);
            handles = { core, runtimePlayer };
            stateBeforeSeek = commandState;
            requestId = ++lastSeekRequestId;
        }
        if (!handles.corePlayer)
            return sessionFailure(MediaErrorCode::InternalStateError, "PlaybackSession is not open");

        const bool resumeAfterSeek = mode == SeekPlaybackMode::ResumePlayback
            || stateBeforeSeek == PlaybackCommandState::Playing;
        if (handles.runtimePlayer) {
            const auto runtimeTimelineBeforeSeek = handles.runtimePlayer->timeline();
            const auto targetPosition =
                std::chrono::duration_cast<std::chrono::microseconds>(position);
            const auto configuredRate = playbackRate();
            if (!runtime::playbackRatesEqual(
                    configuredRate,
                    handles.runtimePlayer->playbackRate())) {
                const auto rateResult = handles.runtimePlayer->setPlaybackRate(
                    configuredRate,
                    targetPosition);
                if (!rateResult.ok()) {
                    if (!sameTimeline(
                            handles.runtimePlayer->timeline(),
                            runtimeTimelineBeforeSeek)) {
                        stopLocked();
                    }
                    return rateResult;
                }
            } else {
                // RuntimePlayer::seek is void. A failed device flush reports
                // synchronously, after advancing the timeline but before
                // beginSeek can install that timeline in the router.
                {
                    std::lock_guard lock(m_mutex);
                    submittingSeek = { std::this_thread::get_id(), requestId, runtimeTimelineBeforeSeek };
                }
                handles.runtimePlayer->seek(targetPosition);
                std::optional<MediaError> failure;
                {
                    std::lock_guard lock(m_mutex);
                    failure = std::move(submittingSeek.failure);
                    submittingSeek = {};
                }
                if (failure) {
                    stopLocked();
                    return Result<void>::failure(std::move(*failure));
                }
            }
            eventRouter.beginSeek(handles.runtimePlayer->timeline(), position, requestId);
        } else {
            eventRouter.cancelFrameAcceptance();
        }

        const auto coreSeekMode = resumeAfterSeek
            ? SeekPlaybackMode::ResumePlayback
            : SeekPlaybackMode::PreservePlaybackState;
        const auto seekResult = handles.corePlayer->seek(position, coreSeekMode, requestId);
        if (!seekResult.ok())
            return seekResult;

        if (resumeAfterSeek) {
            // EOF 后恢复播放必须和 seek 组成一个语义，不能再靠 seek 后补发 core.play()。
            {
                std::lock_guard lock(m_mutex);
                if (core == handles.corePlayer)
                    commandState = PlaybackCommandState::Playing;
            }
            if (handles.runtimePlayer)
                handles.runtimePlayer->resume();
        } else if (stateBeforeSeek == PlaybackCommandState::Completed
                   || stateBeforeSeek == PlaybackCommandState::Error) {
            std::lock_guard lock(m_mutex);
            if (core == handles.corePlayer)
                commandState = PlaybackCommandState::Paused;
        }
        return seekResult;
    }

    Result<void> setPlaybackRate(double playbackRate)
    {
        std::lock_guard discontinuityLock(m_discontinuityMutex);
        if (!runtime::isPlaybackRateSupported(playbackRate)) {
            return sessionFailure(
                MediaErrorCode::InvalidArgument,
                "PlaybackSession requires a playback rate between 0.5 and 2.0");
        }

        Handles handles;
        PlaybackCommandState state = PlaybackCommandState::Idle;
        {
            std::lock_guard lock(m_mutex);
            if (runtime::playbackRatesEqual(config.runtime.playbackRate, playbackRate))
                return Result<void>::success();
            handles = {
                .corePlayer = core,
                .runtimePlayer = runtimePlayer,
            };
            state = commandState;
            if (state == PlaybackCommandState::Completed) {
                config.runtime.playbackRate = playbackRate;
            } else if (state == PlaybackCommandState::Error
                       || !handles.corePlayer
                       || !handles.runtimePlayer) {
                config.runtime.playbackRate = playbackRate;
                return Result<void>::success();
            }
        }

        if (state == PlaybackCommandState::Completed) {
            const auto completedTimeline = handles.runtimePlayer->timeline();
            const auto coreMetadata = timelineState.coreForRuntimeTimeline(completedTimeline);
            const auto clock = handles.runtimePlayer->clock();
            if (dependencies.events && coreMetadata.has_value()) {
                dependencies.events->onEvent({
                    .metadata = *coreMetadata,
                    .payload = PlaybackRateChangedEvent {
                        .playbackRate = playbackRate,
                        .position = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::max(clock.position, std::chrono::microseconds { 0 })),
                    },
                });
            }
            return Result<void>::success();
        }

        const auto clock = handles.runtimePlayer->clock();
        const auto runtimeTimelineBeforeChange = handles.runtimePlayer->timeline();
        if (!clock.valid || clock.generation != runtimeTimelineBeforeChange.generation) {
            return sessionFailure(
                MediaErrorCode::InternalStateError,
                "PlaybackSession cannot change rate without an authoritative runtime clock");
        }

        const auto mediaPosition = std::max(
            clock.position,
            std::chrono::microseconds { 0 });
        const auto rateResult = handles.runtimePlayer->setPlaybackRate(
            playbackRate,
            mediaPosition);
        if (!rateResult.ok()) {
            if (!sameTimeline(
                    handles.runtimePlayer->timeline(),
                    runtimeTimelineBeforeChange)) {
                stopLocked();
            }
            return rateResult;
        }

        const auto targetPosition =
            std::chrono::duration_cast<std::chrono::milliseconds>(mediaPosition);
        const auto rateTimeline = handles.runtimePlayer->timeline();
        const auto requestId = nextSeekRequestId();
        eventRouter.beginRateChange(
            rateTimeline,
            targetPosition,
            playbackRate,
            requestId);
        {
            std::lock_guard lock(m_mutex);
            if (core != handles.corePlayer || runtimePlayer != handles.runtimePlayer) {
                eventRouter.cancelFrameAcceptance();
                return sessionFailure(
                    MediaErrorCode::InternalStateError,
                    "PlaybackSession rate change was superseded");
            }
            config.runtime.playbackRate = playbackRate;
        }

        const auto seekMode = state == PlaybackCommandState::Playing
            ? SeekPlaybackMode::ResumePlayback
            : SeekPlaybackMode::PreservePlaybackState;
        const auto seekResult = handles.corePlayer->seek(targetPosition, seekMode, requestId);
        if (!seekResult.ok()) {
            stopLocked();
            return seekResult;
        }
        return Result<void>::success();
    }

    double playbackRate() const
    {
        std::lock_guard lock(m_mutex);
        return config.runtime.playbackRate;
    }

    void notifyNativeRenderingFailed()
    {
        const auto runtime = currentRuntimePlayer();
        if (!runtime)
            return;

        // 外部 Surface 只能报告失败原因；代际切换、队列中止和 CPU fallback 统一交给 RuntimePlayer 状态机处理。
        runtime->notifyPresenterFailure(runtime::PresentStatus::UnsupportedNativeHandle);
    }

    runtime::RuntimeTimeline timeline() const
    {
        std::lock_guard lock(m_mutex);
        if (runtimePlayer)
            return runtimePlayer->timeline();
        return {};
    }

    runtime::RuntimeDiagnostics diagnostics() const
    {
        const auto handles = currentHandles();
        auto snapshot = handles.runtimePlayer
            ? handles.runtimePlayer->diagnostics()
            : runtime::RuntimeDiagnostics {};
        if (!handles.corePlayer)
            return snapshot;

        const auto coreDiagnostics = handles.corePlayer->diagnostics();
        const auto& picturePool = coreDiagnostics.videoPicturePool;
        snapshot.videoPicturePoolAcquireCount = picturePool.acquireCount;
        snapshot.videoPicturePoolReuseCount = picturePool.reuseCount;
        snapshot.videoPicturePoolAllocationCount = picturePool.allocationCount;
        snapshot.videoPicturePoolTransientAllocationCount = picturePool.transientAllocationCount;
        snapshot.videoPicturePoolHighWatermark = picturePool.highWatermark;
        snapshot.videoPicturePoolRetainedCount = picturePool.retainedCount;
        snapshot.videoPicturePoolInFlightCount = picturePool.inFlightCount;
        const auto& decoderPool = coreDiagnostics.decoderBufferPool;
        snapshot.decoderBufferPoolCallbackCount = decoderPool.callbackCount;
        snapshot.decoderBufferPoolPooledFrameCount = decoderPool.pooledFrameCount;
        snapshot.decoderBufferPoolFallbackCount = decoderPool.fallbackCount;
        snapshot.decoderBufferPoolRebuildCount = decoderPool.poolRebuildCount;
        snapshot.decoderBufferPoolPlaneAcquireCount = decoderPool.planeAcquireCount;
        snapshot.decoderBufferPoolPlaneAllocationCount = decoderPool.planeAllocationCount;
        return snapshot;
    }

    Result<runtime::RuntimeTimeline> openRuntimeForMedia(const MediaInfo& info)
    {
        if (hasAudio(info) && !dependencies.audioOutput) {
            return runtimeFailure(MediaErrorCode::InternalStateError,
                                  "PlaybackSession requires audio output for media with audio");
        }
        if (!dependencies.videoPresenter) {
            return runtimeFailure(MediaErrorCode::InternalStateError,
                                  "PlaybackSession requires video presenter");
        }

        std::uint64_t expectedLifecycleEpoch = 0;
        PlaybackSessionConfig runtimeSessionConfig;
        {
            std::lock_guard lock(m_mutex);
            if (!core || currentPath.empty()) {
                return runtimeFailure(MediaErrorCode::InternalStateError,
                                      "PlaybackSession runtime open was superseded");
            }
            expectedLifecycleEpoch = lifecycleEpoch;
            runtimeSessionConfig = config;
        }

        auto newRuntime = factories->createRuntime(
            runtimeConfigForMedia(runtimeSessionConfig, info),
            runtime::RuntimePlayerDependencies {
                .audioOutput = dependencies.audioOutput,
                .videoPresenter = dependencies.videoPresenter,
                .events = static_cast<runtime::IRuntimePlayerEvents*>(this),
                .audioTempoProcessor = dependencies.audioTempoProcessor,
            });
        if (!newRuntime) {
            return runtimeFailure(MediaErrorCode::InternalStateError,
                                  "PlaybackSession runtime factory returned null");
        }

        const auto openResult = newRuntime->open();
        if (!openResult.ok())
            return Result<runtime::RuntimeTimeline>::failure(openResult.error());

        const auto runtimeTimeline = newRuntime->timeline();
        std::shared_ptr<detail::IPlaybackSessionRuntimePlayer> previousRuntime;
        std::shared_ptr<detail::IPlaybackSessionRuntimePlayer> runtimeToSynchronize;
        bool superseded = false;
        {
            std::lock_guard lock(m_mutex);
            superseded = expectedLifecycleEpoch != lifecycleEpoch || !core || currentPath.empty();
            if (!superseded) {
                runtimeToSynchronize = newRuntime;
                previousRuntime = std::move(runtimePlayer);
                runtimePlayer = std::move(newRuntime);
                handledFallbackTimeline.reset();
            }
        }
        if (superseded) {
            newRuntime->stop();
            return runtimeFailure(MediaErrorCode::InternalStateError,
                                  "PlaybackSession runtime open was superseded");
        }
        if (previousRuntime)
            previousRuntime->stop();
        synchronizeRuntimePlaybackState(runtimeToSynchronize);
        notifyRuntimeDiagnostics();
        return Result<runtime::RuntimeTimeline>::success(runtimeTimeline);
    }

    void completeSeek(runtime::RuntimeTimeline runtimeTimeline)
    {
        std::shared_ptr<detail::IPlaybackSessionRuntimePlayer> currentRuntime;
        {
            std::lock_guard lock(m_mutex);
            currentRuntime = runtimePlayer;
        }
        if (currentRuntime) {
            currentRuntime->completeSeek(runtimeTimeline.sessionId, runtimeTimeline.generation);
            synchronizeRuntimePlaybackState(currentRuntime);
            notifyRuntimeDiagnostics();
        }
    }

    void enqueueEndOfStream(runtime::RuntimeTimeline runtimeTimeline)
    {
        std::shared_ptr<detail::IPlaybackSessionRuntimePlayer> currentRuntime;
        {
            std::lock_guard lock(m_mutex);
            currentRuntime = runtimePlayer;
        }
        if (currentRuntime) {
            currentRuntime->enqueueEndOfStream(runtimeTimeline.sessionId, runtimeTimeline.generation);
            notifyRuntimeDiagnostics();
        }
    }

    std::optional<runtime::ClockSnapshot> playbackClock(runtime::RuntimeTimeline runtimeTimeline) const
    {
        auto currentRuntime = currentRuntimePlayer();
        if (!currentRuntime)
            return std::nullopt;
        if (!timelineState.acceptsRuntimeTimeline(runtimeTimeline))
            return std::nullopt;

        auto snapshot = currentRuntime->clock();
        if (!snapshot.valid || snapshot.generation != runtimeTimeline.generation)
            return std::nullopt;
        return snapshot;
    }

private:
    struct Handles {
        std::shared_ptr<detail::IPlaybackSessionCorePlayer> corePlayer;
        std::shared_ptr<detail::IPlaybackSessionRuntimePlayer> runtimePlayer;
    };

    Handles currentHandles() const
    {
        std::lock_guard lock(m_mutex);
        return {
            .corePlayer = core,
            .runtimePlayer = runtimePlayer,
        };
    }

    void onEvent(const PlayerEvent& event) override
    {
        const bool acceptedError = std::holds_alternative<ErrorEvent>(event.payload)
            && eventRouter.acceptsError(event.metadata);
        eventRouter.onEvent(event);
        if (!acceptedError)
            return;

        std::shared_ptr<detail::IPlaybackSessionRuntimePlayer> runtimeToPause;
        {
            std::lock_guard lock(m_mutex);
            if (!core)
                return;
            commandState = PlaybackCommandState::Error;
            runtimeToPause = runtimePlayer;
        }
        if (runtimeToPause)
            runtimeToPause->pause();
    }

    DecodeFramePushResult pushAudio(AudioFrame frame, DecodeFrameMetadata metadata) override
    {
        std::shared_ptr<detail::IPlaybackSessionRuntimePlayer> currentRuntime;
        {
            std::lock_guard lock(m_mutex);
            currentRuntime = runtimePlayer;
        }
        if (!currentRuntime)
            return { .status = DecodeFramePushStatus::StaleGeneration };

        BasicSessionFrameRouter<detail::IPlaybackSessionRuntimePlayer> router(
            *currentRuntime,
            timelineState);
        return router.pushAudio(std::move(frame), metadata);
    }

    DecodeFramePushResult pushVideo(VideoFrame frame, DecodeFrameMetadata metadata) override
    {
        std::shared_ptr<detail::IPlaybackSessionRuntimePlayer> currentRuntime;
        {
            std::lock_guard lock(m_mutex);
            currentRuntime = runtimePlayer;
        }
        if (!currentRuntime)
            return { .status = DecodeFramePushStatus::StaleGeneration };

        BasicSessionFrameRouter<detail::IPlaybackSessionRuntimePlayer> router(
            *currentRuntime,
            timelineState);
        return router.pushVideo(std::move(frame), metadata);
    }

    void onFallbackToCpuRequested(runtime::RuntimeFallbackAction action) override
    {
        handleFallbackToCpu(action);
    }

    void onEndOfStreamPresented(runtime::RuntimeTimeline runtimeTimeline) override
    {
        if (!timelineState.acceptsRuntimeTimeline(runtimeTimeline))
            return;
        {
            std::lock_guard lock(m_mutex);
            if (runtimePlayer
                && sameTimeline(runtimePlayer->timeline(), runtimeTimeline)) {
                commandState = PlaybackCommandState::Completed;
            }
        }
        eventRouter.onEndOfStreamPresented(runtimeTimeline);
        notifyRuntimeDiagnostics();
    }

    void onPlaybackClockTick(runtime::RuntimeTimeline runtimeTimeline,
                             runtime::ClockSnapshot clock) override
    {
        if (!timelineState.acceptsRuntimeTimeline(runtimeTimeline))
            return;
        eventRouter.onPlaybackClockTick(runtimeTimeline, clock);
    }

    void onRuntimeError(MediaError error) override
    {
        const auto handles = currentHandles();
        if (!handles.runtimePlayer)
            return;
        const auto timeline = handles.runtimePlayer->timeline();
        {
            std::lock_guard lock(m_mutex);
            if (runtimePlayer == handles.runtimePlayer
                && submittingSeek.caller == std::this_thread::get_id()
                && submittingSeek.requestId == lastSeekRequestId
                && timeline.sessionId == submittingSeek.previous.sessionId
                && timeline.generation > submittingSeek.previous.generation) {
                submittingSeek.failure = std::move(error);
                return;
            }
        }
        const auto coreMetadata = eventRouter.runtimeErrorSource(timeline);
        if (!coreMetadata.has_value())
            return;
        {
            std::lock_guard lock(m_mutex);
            if (runtimePlayer != handles.runtimePlayer)
                return;
            commandState = PlaybackCommandState::Error;
        }
        eventRouter.cancelFrameAcceptance();
        handles.runtimePlayer->pause();
        if (handles.corePlayer)
            handles.corePlayer->pause();
        emitError(*coreMetadata, std::move(error));
    }

    void handleFallbackToCpu(runtime::RuntimeFallbackAction action)
    {
        const runtime::RuntimeTimeline fallbackTimeline {
            .sessionId = action.sessionId,
            .generation = action.generation,
        };
        const auto currentRuntime = currentRuntimePlayer();
        if (!currentRuntime || !sameTimeline(currentRuntime->timeline(), fallbackTimeline))
            return;
        const auto coreMetadata = eventRouter.fallbackSource(fallbackTimeline.sessionId);
        if (!coreMetadata.has_value())
            return;

        std::filesystem::path path;
        PlayerConfig fallbackCoreConfig;
        std::shared_ptr<detail::PlaybackSessionFactories> currentFactories;
        const auto fallbackPosition =
            std::chrono::duration_cast<std::chrono::milliseconds>(action.resumePosition);
        SeekRequestId requestId = 0;
        {
            std::lock_guard lock(m_mutex);
            if (handledFallbackTimeline.has_value()
                && sameTimeline(*handledFallbackTimeline, fallbackTimeline)) {
                return;
            }
            if (runtimePlayer != currentRuntime || currentPath.empty() || !factories || !factories->createCore)
                return;

            handledFallbackTimeline = fallbackTimeline;
            config.core.preferNativeVideoFrames = false;
            config.preferNativeVideoFrames = false;
            path = currentPath;
            fallbackCoreConfig = config.core;
            currentFactories = factories;
            requestId = ++lastSeekRequestId;
            eventRouter.beginFallbackSeek(fallbackTimeline, fallbackPosition, requestId);
        }

        auto fallbackCore = currentFactories->createCore(
            fallbackCoreConfig,
            static_cast<IEventSink&>(*this),
            static_cast<IDecodeFrameSink&>(*this));
        // A stop or a newer seek can overtake both factory creation and open.
        // Never take m_discontinuityMutex here: stop may be joining this worker.
        const auto currentLocked = [&] {
            return runtimePlayer == currentRuntime && core && lastSeekRequestId == requestId
                && commandState != PlaybackCommandState::Error;
        };
        const auto stillCurrent = [&] {
            std::lock_guard lock(m_mutex);
            return currentLocked();
        };
        if (!sameTimeline(currentRuntime->timeline(), fallbackTimeline) || !stillCurrent())
            return;
        if (!fallbackCore) {
            emitError(*coreMetadata,
                      makeSessionError(MediaErrorCode::InternalStateError,
                                       "PlaybackSession fallback core factory returned null"));
            return;
        }

        // Publish only after open is queued. A concurrent seek must never be
        // submitted to a core that has no media or pending open command.
        const auto openResult = fallbackCore->open(path);
        if (!openResult.ok()) {
            if (stillCurrent())
                emitError(*coreMetadata, openResult.error());
            return;
        }
        std::shared_ptr<detail::IPlaybackSessionCorePlayer> previousCore;
        {
            std::lock_guard lock(m_mutex);
            if (currentLocked())
                previousCore = std::exchange(core, fallbackCore);
        }
        if (!previousCore) {
            fallbackCore->stop();
            return;
        }
        previousCore->stop();
        if (!stillCurrent())
            return;
        // A newly opened core is paused. Preserve that state for video preroll:
        // a playing seek followed by pause may finish on audio alone.
        const bool pausedAtSeek = playbackCommandState() == PlaybackCommandState::Paused;
        if (!pausedAtSeek) {
            fallbackCore->play();
            if (!stillCurrent())
                return;
        }
        const auto seekResult = fallbackCore->seek(
            fallbackPosition,
            pausedAtSeek ? SeekPlaybackMode::PreservePlaybackState : SeekPlaybackMode::ResumePlayback,
            requestId);
        if (!stillCurrent())
            return;
        if (!seekResult.ok()) {
            emitError(*coreMetadata, seekResult.error());
            return;
        }
        if (!pausedAtSeek && playbackCommandState() == PlaybackCommandState::Paused)
            fallbackCore->pause();

        if (dependencies.events && stillCurrent())
            dependencies.events->onNativeRenderingFailed();
        notifyRuntimeDiagnostics();
    }

    void synchronizeRuntimePlaybackState(
        const std::shared_ptr<detail::IPlaybackSessionRuntimePlayer>& runtime) const
    {
        // stop() can be joining this worker while holding m_discontinuityMutex.
        // Reconcile changes after each unlocked device call instead of taking that lock.
        std::unique_lock lock(m_mutex);
        while (runtimePlayer == runtime) {
            const auto state = commandState;
            lock.unlock();
            if (state == PlaybackCommandState::Paused)
                runtime->pause();
            else if (state == PlaybackCommandState::Playing)
                runtime->resume();
            else
                return;

            lock.lock();
            if (state == commandState)
                return;
        }
    }

    PlaybackCommandState playbackCommandState() const
    {
        std::lock_guard lock(m_mutex);
        return commandState;
    }

    SeekRequestId nextSeekRequestId()
    {
        std::lock_guard lock(m_mutex);
        return ++lastSeekRequestId;
    }

    std::shared_ptr<detail::IPlaybackSessionRuntimePlayer> currentRuntimePlayer() const
    {
        std::lock_guard lock(m_mutex);
        return runtimePlayer;
    }

    void notifyRuntimeDiagnostics() const
    {
        if (!dependencies.events)
            return;
        dependencies.events->onRuntimeDiagnostics(diagnostics());
    }

    void emitError(EventMetadata metadata, MediaError error)
    {
        if (!dependencies.events)
            return;

        dependencies.events->onEvent({
            .metadata = metadata,
            .payload = ErrorEvent {
                .error = std::move(error),
            },
        });
    }

    PlaybackSessionConfig config;
    PlaybackSessionDependencies dependencies;
    std::shared_ptr<detail::PlaybackSessionFactories> factories;
    mutable std::mutex m_mutex;
    std::mutex m_discontinuityMutex;
    SessionTimeline timelineState;
    PlaybackSessionRuntimeControl runtimeControl;
    SessionEventRouter<PlaybackSessionRuntimeControl> eventRouter;
    std::shared_ptr<detail::IPlaybackSessionCorePlayer> core;
    std::shared_ptr<detail::IPlaybackSessionRuntimePlayer> runtimePlayer;
    std::filesystem::path currentPath;
    std::optional<runtime::RuntimeTimeline> handledFallbackTimeline;
    std::uint64_t lifecycleEpoch = 0;
    SeekRequestId lastSeekRequestId = 0;
    struct RuntimeSeekCall {
        std::thread::id caller;
        SeekRequestId requestId = 0;
        runtime::RuntimeTimeline previous {};
        std::optional<MediaError> failure;
    } submittingSeek;
    PlaybackCommandState commandState = PlaybackCommandState::Idle;
};

PlaybackSession::PlaybackSession(PlaybackSessionConfig config,
                                 PlaybackSessionDependencies dependencies)
    : PlaybackSession(std::move(config), dependencies, makeDefaultFactories())
{
}

PlaybackSession::PlaybackSession(PlaybackSessionConfig config,
                                 PlaybackSessionDependencies dependencies,
                                 std::shared_ptr<detail::PlaybackSessionFactories> factories)
    : m_impl(std::make_unique<Impl>(std::move(config), dependencies, std::move(factories)))
{
}

PlaybackSession::~PlaybackSession() = default;

Result<void> PlaybackSession::open(const std::filesystem::path& path)
{
    return m_impl->open(path);
}

void PlaybackSession::play()
{
    m_impl->play();
}

void PlaybackSession::pause()
{
    m_impl->pause();
}

void PlaybackSession::setAudioControls(runtime::RuntimeAudioControls controls)
{
    m_impl->setAudioControls(controls);
}

void PlaybackSession::stop()
{
    m_impl->stop();
}

Result<void> PlaybackSession::seek(std::chrono::milliseconds position)
{
    return m_impl->seek(position);
}

Result<void> PlaybackSession::seek(std::chrono::milliseconds position, SeekPlaybackMode mode)
{
    return m_impl->seek(position, mode);
}

Result<void> PlaybackSession::setPlaybackRate(double playbackRate)
{
    return m_impl->setPlaybackRate(playbackRate);
}

double PlaybackSession::playbackRate() const
{
    return m_impl->playbackRate();
}

void PlaybackSession::notifyNativeRenderingFailed()
{
    m_impl->notifyNativeRenderingFailed();
}

runtime::RuntimeTimeline PlaybackSession::timeline() const
{
    return m_impl->timeline();
}

runtime::RuntimeDiagnostics PlaybackSession::diagnostics() const
{
    return m_impl->diagnostics();
}

std::unique_ptr<PlaybackSession> detail::PlaybackSessionTestHooks::create(
    PlaybackSessionConfig config,
    PlaybackSessionDependencies dependencies,
    PlaybackSessionFactories factories)
{
    return std::unique_ptr<PlaybackSession>(new PlaybackSession(
        std::move(config),
        dependencies,
        std::make_shared<PlaybackSessionFactories>(std::move(factories))));
}

} // namespace media_sdk::session
