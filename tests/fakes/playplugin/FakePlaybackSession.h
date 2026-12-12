#pragma once

#include "playback/SdkPlaybackAdapter.h"

#include <chrono>
#include <filesystem>
#include <memory>

// Owned by the test and kept alive across stop and reopen. The two borrowed
// dependencies may only be used while the session is alive.
struct FakePlaybackCalls {
    int created = 0;
    int open = 0;
    int play = 0;
    int pause = 0;
    int stop = 0;
    int seek = 0;
    int rateChange = 0;
    int audioControl = 0;
    int nativeRenderingFailure = 0;
    bool nullFactory = false;
    bool failOpen = false;
    bool failSeek = false;
    bool failRateChange = false;
    bool stopOnRateFailure = false;
    bool rateChangesTimeline = true;
    bool emitErrorOnStop = false;
    bool preferNativeVideoFrames = false;
    bool corePreferNativeVideoFrames = false;
    bool coreDecoderBufferPoolEnabled = false;
    bool hasAudioTempoProcessor = false;
    std::filesystem::path openedPath;
    double currentPlaybackRate = 1.0;
    double lastRequestedPlaybackRate = 1.0;
    std::chrono::milliseconds lastSeek { 0 };
    media_sdk::SeekPlaybackMode lastSeekMode = media_sdk::SeekPlaybackMode::PreservePlaybackState;
    media_sdk::runtime::RuntimeAudioControls lastAudioControls {};
    media_sdk::session::ISessionEvents* events = nullptr;
    media_sdk::runtime::IVideoPresenter* videoPresenter = nullptr;

    SdkPlaybackSessionFactory factory();

    void emitError() const
    {
        events->onEvent({ .payload = media_sdk::ErrorEvent {
            .error = { .code = media_sdk::MediaErrorCode::DecodeFailed, .message = "decode failed" },
        } });
    }

    void emitPlaybackRateChanged(double rate)
    {
        currentPlaybackRate = rate;
        events->onEvent({ .payload = media_sdk::PlaybackRateChangedEvent { .playbackRate = rate } });
    }

    void emitSeekCompleted(std::chrono::milliseconds requested,
                           std::chrono::milliseconds actual) const
    {
        events->onEvent({ .payload = media_sdk::SeekCompletedEvent {
            .position = actual,
            .requestedPosition = requested,
        } });
    }

    void emitEof() const
    {
        events->onEvent({ .payload = media_sdk::EndOfFileEvent {} });
    }

    void emitMediaInfo(std::chrono::milliseconds duration = std::chrono::milliseconds(60000)) const
    {
        events->onEvent({ .payload = media_sdk::MediaInfoEvent {
            .info = { .duration = duration, .width = 640, .height = 360, .fps = 30.0 },
        } });
    }

    void emitPosition(std::chrono::milliseconds position) const
    {
        events->onEvent({ .payload = media_sdk::PositionChangedEvent { .position = position } });
    }
};

class FakePlaybackSession final : public ISdkPlaybackSession {
public:
    FakePlaybackSession(FakePlaybackCalls& calls,
                        const media_sdk::session::PlaybackSessionConfig& config,
                        const media_sdk::session::PlaybackSessionDependencies& dependencies)
        : m_calls(calls)
        , m_events(dependencies.events)
    {
        ++m_calls.created;
        m_calls.events = m_events;
        m_calls.videoPresenter = dependencies.videoPresenter;
        m_calls.lastAudioControls = config.runtime.audioControls;
        m_calls.preferNativeVideoFrames = config.preferNativeVideoFrames;
        m_calls.corePreferNativeVideoFrames = config.core.preferNativeVideoFrames;
        m_calls.coreDecoderBufferPoolEnabled = config.core.enableDecoderBufferPool;
        m_calls.currentPlaybackRate = config.runtime.playbackRate;
        m_calls.hasAudioTempoProcessor = dependencies.audioTempoProcessor != nullptr;
    }

    ~FakePlaybackSession() override
    {
        if (m_calls.events == m_events) {
            m_calls.events = nullptr;
            m_calls.videoPresenter = nullptr;
        }
    }

    media_sdk::Result<void> open(const std::filesystem::path& path) override
    {
        ++m_calls.open;
        m_calls.openedPath = path;
        if (m_calls.failOpen) {
            return media_sdk::Result<void>::failure({
                .code = media_sdk::MediaErrorCode::OpenFailed,
                .message = "open failed",
            });
        }
        return media_sdk::Result<void>::success();
    }

    void play() override { ++m_calls.play; }
    void pause() override { ++m_calls.pause; }

    void stop() override
    {
        ++m_calls.stop;
        if (m_calls.emitErrorOnStop)
            m_calls.emitError();
    }

    media_sdk::Result<void> seek(std::chrono::milliseconds position,
                                 media_sdk::SeekPlaybackMode mode) override
    {
        ++m_calls.seek;
        m_calls.lastSeek = position;
        m_calls.lastSeekMode = mode;
        if (m_calls.failSeek) {
            return media_sdk::Result<void>::failure({
                .code = media_sdk::MediaErrorCode::SeekFailed,
                .message = "seek failed",
            });
        }
        return media_sdk::Result<void>::success();
    }

    media_sdk::Result<void> setPlaybackRate(double rate) override
    {
        ++m_calls.rateChange;
        m_calls.lastRequestedPlaybackRate = rate;
        if (m_calls.failRateChange) {
            return media_sdk::Result<void>::failure({
                .code = media_sdk::MediaErrorCode::InternalStateError,
                .message = "rate change failed",
            });
        }
        if (m_calls.rateChangesTimeline)
            ++m_timeline.generation;
        m_calls.currentPlaybackRate = rate;
        return media_sdk::Result<void>::success();
    }

    double playbackRate() const override { return m_calls.currentPlaybackRate; }

    void setAudioControls(media_sdk::runtime::RuntimeAudioControls controls) override
    {
        ++m_calls.audioControl;
        m_calls.lastAudioControls = controls;
    }

    void notifyNativeRenderingFailed() override { ++m_calls.nativeRenderingFailure; }

    media_sdk::runtime::RuntimeTimeline timeline() const override
    {
        if (m_calls.failRateChange && m_calls.stopOnRateFailure)
            return {};
        return m_timeline;
    }

private:
    media_sdk::runtime::RuntimeTimeline m_timeline { .sessionId = 100, .generation = 7 };
    FakePlaybackCalls& m_calls;
    media_sdk::session::ISessionEvents* const m_events;
};

inline SdkPlaybackSessionFactory FakePlaybackCalls::factory()
{
    return [this](const media_sdk::session::PlaybackSessionConfig& config,
                  const media_sdk::session::PlaybackSessionDependencies& dependencies)
        -> std::unique_ptr<ISdkPlaybackSession> {
        if (nullFactory)
            return nullptr;
        return std::make_unique<FakePlaybackSession>(*this, config, dependencies);
    };
}
