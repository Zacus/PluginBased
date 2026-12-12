#pragma once

#include "media_sdk/Result.h"
#include "media_sdk/runtime/AudioOutput.h"
#include "media_sdk/runtime/AudioTempoProcessor.h"
#include "media_sdk/runtime/PlaybackRate.h"
#include "media_sdk/runtime/RuntimeTypes.h"
#include "media_sdk/runtime/VideoPresenter.h"

#include <chrono>
#include <cstddef>
#include <memory>

namespace media_sdk::runtime {

class IRuntimePlayerEvents;

struct RuntimeSyncConfig {
    std::chrono::microseconds submitLeadTime { std::chrono::milliseconds(2) };
    std::chrono::microseconds lateDropThreshold { std::chrono::milliseconds(100) };
    std::chrono::microseconds maxScheduledWait { std::chrono::milliseconds(40) };
    int maxConsecutiveDropsBeforeForceRender = 8;
    std::chrono::microseconds positionTickInterval { std::chrono::milliseconds(100) };
};

struct RuntimePlayerConfig {
    std::size_t audioQueueCapacity = 32;
    std::size_t videoQueueCapacity = 8;
    AudioFormat audioFormat {
        .sampleRate = 48000,
        .channels = 2,
        .sampleFormat = AudioSampleFormat::Float32,
    };
    RuntimeAudioControls audioControls {};
    VideoOutputPolicy outputPolicy = VideoOutputPolicy::PreferNative;
    RuntimeSyncConfig syncConfig {};
    // False for video-only media. No audio device or audio worker is needed.
    bool audioClockEnabled = true;
    std::chrono::microseconds maxSeekAudioGapFill { std::chrono::milliseconds(2000) };
    double playbackRate = kDefaultPlaybackRate;
};

struct RuntimePlayerDependencies {
    IAudioOutput* audioOutput = nullptr;
    IVideoPresenter* videoPresenter = nullptr;
    IRuntimePlayerEvents* events = nullptr;
    IAudioTempoProcessor* audioTempoProcessor = nullptr;
};

class IRuntimePlayerEvents {
public:
    virtual ~IRuntimePlayerEvents() = default;
    virtual void onFallbackToCpuRequested(RuntimeFallbackAction action) = 0;
    virtual void onEndOfStreamPresented(RuntimeTimeline) {}
    virtual void onPlaybackClockTick(RuntimeTimeline, ClockSnapshot) {}
    virtual void onRuntimeError(MediaError) {}
};

class RuntimePlayer final : private IVideoPresenterEvents
{
public:
    RuntimePlayer(RuntimePlayerConfig config, RuntimePlayerDependencies dependencies);
    ~RuntimePlayer() override;

    RuntimePlayer(const RuntimePlayer&) = delete;
    RuntimePlayer& operator=(const RuntimePlayer&) = delete;

    Result<void> open();
    [[nodiscard("frame enqueue result tells producers whether runtime accepted, rejected, or cancelled the frame")]]
    RuntimeFramePushResult enqueueAudio(RuntimeAudioFrame frame);
    [[nodiscard("frame enqueue result tells producers whether runtime accepted, rejected, or cancelled the frame")]]
    RuntimeFramePushResult enqueueVideo(RuntimeVideoFrame frame);
    void enqueueEndOfStream(SessionId sessionId, Generation generation);
    void pause();
    void resume();
    void setAudioControls(RuntimeAudioControls controls);
    void seek(std::chrono::microseconds position);
    [[nodiscard("rate changes can fail validation or audio tempo capability checks")]]
    Result<void> setPlaybackRate(double playbackRate, std::chrono::microseconds position);
    [[nodiscard]] double playbackRate() const;
    void completeSeek(SessionId sessionId, Generation generation);
    void notifyPresenterFailure(PresentStatus reason);
    void stop();
    RuntimeDiagnostics diagnostics() const;
    [[nodiscard("clock snapshots are the authoritative playback position source")]]
    ClockSnapshot clock() const;
    RuntimeTimeline timeline() const;

private:
    void onPresentComplete(PresentCompletion completion) override;

    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace media_sdk::runtime
