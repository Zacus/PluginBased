#include "PlaybackSessionTestHooks.h"

#include "media_sdk/session/PlaybackSession.h"

#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace std::chrono_literals;

namespace {

media_sdk::EventMetadata coreTimeline(std::uint64_t sessionId, std::uint64_t generation)
{
    return {
        .sessionId = sessionId,
        .generation = generation,
    };
}

media_sdk::runtime::RuntimeTimeline runtimeTimeline(std::uint64_t sessionId,
                                                    std::uint64_t generation)
{
    return {
        .sessionId = sessionId,
        .generation = generation,
    };
}

media_sdk::MediaInfo mediaInfoWithAudio()
{
    return {
        .duration = 2000ms,
        .width = 3840,
        .height = 2160,
        .fps = 60.0,
        .sampleRate = 48000,
        .channels = 2,
        .formatName = "mov",
    };
}

media_sdk::PlayerEvent mediaInfoEvent(media_sdk::EventMetadata metadata)
{
    return {
        .metadata = metadata,
        .payload = media_sdk::MediaInfoEvent {
            .info = mediaInfoWithAudio(),
        },
    };
}

media_sdk::PlayerEvent seekCompletedEvent(media_sdk::EventMetadata metadata,
                                          std::chrono::milliseconds position,
                                          media_sdk::SeekRequestId requestId = 0)
{
    return {
        .metadata = metadata,
        .payload = media_sdk::SeekCompletedEvent {
            .position = position,
            .requestId = requestId,
        },
    };
}

media_sdk::PlayerEvent eofEvent(media_sdk::EventMetadata metadata)
{
    return {
        .metadata = metadata,
        .payload = media_sdk::EndOfFileEvent {},
    };
}

media_sdk::VideoFrame makeVideoFrame()
{
    return media_sdk::VideoFrame(media_sdk::VideoFrameDesc {
        .width = 1920,
        .height = 1080,
        .pixelFormat = media_sdk::PixelFormat::Nv12,
        .pts = 42ms,
        .storage = std::make_shared<int>(1),
    });
}

media_sdk::Result<void> success()
{
    return media_sdk::Result<void>::success();
}

media_sdk::Result<void> seekFailure()
{
    return media_sdk::Result<void>::failure({
        .code = media_sdk::MediaErrorCode::SeekFailed,
        .message = "seek failed",
        .detail = {},
    });
}

class DummyAudioOutput final : public media_sdk::runtime::IAudioOutput {
public:
    media_sdk::Result<void> open(const media_sdk::runtime::AudioFormat&) override
    {
        return success();
    }

    media_sdk::Result<void> write(media_sdk::runtime::AudioBufferView) override
    {
        return success();
    }

    media_sdk::runtime::ClockSnapshot clock() const override
    {
        return {};
    }

    void pause() override {}

    media_sdk::Result<void> resume() override
    {
        return success();
    }

    media_sdk::Result<void> flush() override
    {
        return media_sdk::Result<void>::success();
    }
    void close() override {}
};

class DummyVideoPresenter final : public media_sdk::runtime::IVideoPresenter {
public:
    media_sdk::runtime::VideoPresenterCapabilities capabilities() const override
    {
        return {};
    }

    void setEvents(media_sdk::runtime::IVideoPresenterEvents* events) override
    {
        this->events = events;
    }

    media_sdk::runtime::PresentResult present(media_sdk::VideoFrame,
                                              media_sdk::runtime::PresentTiming) override
    {
        return {
            .id = 1,
            .status = media_sdk::runtime::PresentStatus::Presented,
        };
    }

    void clear() override {}

    media_sdk::runtime::IVideoPresenterEvents* events = nullptr;
};

class RecordingSessionEvents final : public media_sdk::session::ISessionEvents {
public:
    void onEvent(const media_sdk::PlayerEvent& event) override
    {
        events.push_back(event);
    }

    void onRuntimeDiagnostics(media_sdk::runtime::RuntimeDiagnostics diagnostics) override
    {
        ++diagnosticsCount;
        lastDiagnostics = diagnostics;
    }

    std::vector<media_sdk::PlayerEvent> events;
    int diagnosticsCount = 0;
    media_sdk::runtime::RuntimeDiagnostics lastDiagnostics {};
};

struct TestContext;

class FakeCorePlayer final : public media_sdk::session::detail::IPlaybackSessionCorePlayer {
public:
    FakeCorePlayer(TestContext& context,
                   media_sdk::IEventSink& events,
                   media_sdk::IDecodeFrameSink& frames)
        : m_context(context)
        , m_events(events)
        , m_frames(frames)
    {
    }

    media_sdk::Result<void> open(const std::filesystem::path& path) override;
    void play() override;
    void pause() override;
    void stop() override;
    media_sdk::Result<void> seek(std::chrono::milliseconds position,
                                  media_sdk::SeekPlaybackMode mode,
                                  media_sdk::SeekRequestId requestId) override;
    media_sdk::PlayerDiagnostics diagnostics() const override;

    void emitMediaInfo(media_sdk::EventMetadata metadata)
    {
        m_events.onEvent(mediaInfoEvent(metadata));
    }

    void emitSeekCompleted(media_sdk::EventMetadata metadata,
                           std::chrono::milliseconds position,
                           media_sdk::SeekRequestId requestId = 0)
    {
        m_events.onEvent(seekCompletedEvent(
            metadata,
            position,
            requestId == 0 ? lastSeekRequestId : requestId));
    }

    void emitEndOfFile(media_sdk::EventMetadata metadata)
    {
        m_events.onEvent(eofEvent(metadata));
    }

    void emitDecodePerformance(media_sdk::EventMetadata metadata)
    {
        m_events.onEvent({
            .metadata = metadata,
            .payload = media_sdk::DecodePerformanceEvent {
                .decoderName = "test-decoder",
                .decodedVideoFrames = 4,
            },
        });
    }

    void emitError(media_sdk::EventMetadata metadata, std::string message)
    {
        m_events.onEvent({
            .metadata = metadata,
            .payload = media_sdk::ErrorEvent {
                .error = {
                    .code = media_sdk::MediaErrorCode::DecodeFailed,
                    .message = std::move(message),
                    .detail = {},
                },
            },
        });
    }

    media_sdk::DecodeFramePushResult pushVideo(media_sdk::VideoFrame frame,
                                               media_sdk::DecodeFrameMetadata metadata)
    {
        return m_frames.pushVideo(std::move(frame), metadata);
    }

    int openCount = 0;
    int playCount = 0;
    int pauseCount = 0;
    int stopCount = 0;
    int seekCount = 0;
    bool paused = false;
    std::filesystem::path lastOpenedPath;
    std::chrono::milliseconds lastSeekPosition { 0 };
    media_sdk::SeekPlaybackMode lastSeekMode = media_sdk::SeekPlaybackMode::PreservePlaybackState;
    media_sdk::SeekRequestId lastSeekRequestId = 0;

private:
    TestContext& m_context;
    media_sdk::IEventSink& m_events;
    media_sdk::IDecodeFrameSink& m_frames;
};

class FakeRuntimePlayer final : public media_sdk::session::detail::IPlaybackSessionRuntimePlayer {
public:
    explicit FakeRuntimePlayer(TestContext& context)
        : m_context(context)
    {
    }

    media_sdk::Result<void> open() override;
    media_sdk::runtime::RuntimeFramePushResult enqueueAudio(
        media_sdk::runtime::RuntimeAudioFrame frame) override;
    media_sdk::runtime::RuntimeFramePushResult enqueueVideo(
        media_sdk::runtime::RuntimeVideoFrame frame) override;
    void enqueueEndOfStream(media_sdk::runtime::SessionId sessionId,
                            media_sdk::runtime::Generation generation) override;
    void pause() override;
    void resume() override;
    void setAudioControls(media_sdk::runtime::RuntimeAudioControls controls) override;
    void seek(std::chrono::microseconds position) override;
    media_sdk::Result<void> setPlaybackRate(
        double playbackRate,
        std::chrono::microseconds position) override;
    double playbackRate() const override;
    void completeSeek(media_sdk::runtime::SessionId sessionId,
                      media_sdk::runtime::Generation generation) override;
    void notifyPresenterFailure(media_sdk::runtime::PresentStatus reason) override;
    void stop() override;
    media_sdk::runtime::RuntimeDiagnostics diagnostics() const override;
    media_sdk::runtime::ClockSnapshot clock() const override;
    media_sdk::runtime::RuntimeTimeline timeline() const override;

    void triggerEndOfStreamPresented()
    {
        m_events->onEndOfStreamPresented(currentTimeline);
    }

    void triggerPlaybackClockTick(std::chrono::microseconds position)
    {
        m_events->onPlaybackClockTick(currentTimeline, {
            .position = position,
            .generation = currentTimeline.generation,
            .valid = true,
            .paused = paused,
        });
    }

    void triggerRuntimeError(media_sdk::MediaError error)
    {
        m_events->onRuntimeError(std::move(error));
    }

    int openCount = 0;
    int audioPushCount = 0;
    int videoPushCount = 0;
    int eofCount = 0;
    int pauseCount = 0;
    int resumeCount = 0;
    int seekCount = 0;
    int rateChangeCount = 0;
    int completeSeekCount = 0;
    int presenterFailureCount = 0;
    int stopCount = 0;
    bool paused = false;
    media_sdk::runtime::RuntimeAudioControls lastAudioControls {};
    media_sdk::runtime::RuntimeVideoFrame lastVideo {};
    media_sdk::runtime::RuntimeTimeline currentTimeline = runtimeTimeline(100, 1);
    std::chrono::microseconds lastSeekPosition { 0 };
    std::chrono::microseconds lastRateChangePosition { 0 };
    double currentPlaybackRate = 1.0;
    media_sdk::runtime::IRuntimePlayerEvents* m_events = nullptr;

private:
    TestContext& m_context;
    bool m_stopped = false;
};

struct TestContext {
    std::vector<std::string> operations;
    std::shared_ptr<FakeCorePlayer> core;
    std::shared_ptr<FakeRuntimePlayer> runtime;
    std::vector<media_sdk::runtime::RuntimePlayerConfig> runtimeConfigs;
    media_sdk::runtime::RuntimeDiagnostics diagnostics {};
    media_sdk::PlayerDiagnostics coreDiagnostics {};
    std::mutex mutex;
    std::condition_variable cv;
    bool blockRuntimeOpen = false;
    bool runtimeOpenEntered = false;
    bool releaseRuntimeOpen = false;
    bool failResume = false;
    bool failSeekFlush = false;
    bool lateWorkerErrorDuringSeek = false;
    bool blockResume = false;
    bool resumeEntered = false;
    bool failNextSeek = false;
};

media_sdk::Result<void> FakeCorePlayer::open(const std::filesystem::path& path)
{
    ++openCount;
    lastOpenedPath = path;
    m_context.operations.push_back("core.open");
    return success();
}

void FakeCorePlayer::play()
{
    ++playCount;
    paused = false;
    m_context.operations.push_back("core.play");
}

void FakeCorePlayer::pause()
{
    ++pauseCount;
    paused = true;
    m_context.operations.push_back("core.pause");
}

void FakeCorePlayer::stop()
{
    ++stopCount;
    m_context.operations.push_back("core.stop");
}

media_sdk::Result<void> FakeCorePlayer::seek(std::chrono::milliseconds position,
                                             media_sdk::SeekPlaybackMode mode,
                                             media_sdk::SeekRequestId requestId)
{
    ++seekCount;
    lastSeekPosition = position;
    lastSeekMode = mode;
    lastSeekRequestId = requestId;
    m_context.operations.push_back("core.seek");
    if (m_context.failNextSeek) {
        m_context.failNextSeek = false;
        return seekFailure();
    }
    return success();
}

media_sdk::PlayerDiagnostics FakeCorePlayer::diagnostics() const
{
    return m_context.coreDiagnostics;
}

media_sdk::Result<void> FakeRuntimePlayer::open()
{
    ++openCount;
    m_context.operations.push_back("runtime.open");
    std::unique_lock lock(m_context.mutex);
    if (m_context.blockRuntimeOpen) {
        m_context.runtimeOpenEntered = true;
        m_context.cv.notify_all();
        m_context.cv.wait(lock, [this]() { return m_context.releaseRuntimeOpen; });
    }
    return success();
}

media_sdk::runtime::RuntimeFramePushResult FakeRuntimePlayer::enqueueAudio(
    media_sdk::runtime::RuntimeAudioFrame)
{
    ++audioPushCount;
    return { .status = media_sdk::runtime::RuntimeFramePushStatus::Accepted };
}

media_sdk::runtime::RuntimeFramePushResult FakeRuntimePlayer::enqueueVideo(
    media_sdk::runtime::RuntimeVideoFrame frame)
{
    ++videoPushCount;
    lastVideo = std::move(frame);
    return { .status = media_sdk::runtime::RuntimeFramePushStatus::Accepted };
}

void FakeRuntimePlayer::enqueueEndOfStream(media_sdk::runtime::SessionId,
                                           media_sdk::runtime::Generation)
{
    ++eofCount;
}

void FakeRuntimePlayer::pause()
{
    ++pauseCount;
    paused = true;
    m_context.operations.push_back("runtime.pause");
}

void FakeRuntimePlayer::resume()
{
    ++resumeCount;
    m_context.operations.push_back("runtime.resume");
    if (m_context.failResume) {
        triggerRuntimeError({
            .code = media_sdk::MediaErrorCode::InternalStateError,
            .message = "audio resume failed",
        });
        return;
    }
    std::unique_lock lock(m_context.mutex);
    if (m_context.blockResume) {
        m_context.resumeEntered = true;
        m_context.cv.notify_all();
        assert(m_context.cv.wait_for(lock, 2s, [this]() {
            return !m_context.blockResume || m_stopped;
        }));
    }
    if (!m_stopped)
        paused = false;
}

void FakeRuntimePlayer::setAudioControls(media_sdk::runtime::RuntimeAudioControls controls)
{
    lastAudioControls = controls;
}

void FakeRuntimePlayer::seek(std::chrono::microseconds position)
{
    ++seekCount;
    lastSeekPosition = position;
    ++currentTimeline.generation;
    m_context.operations.push_back("runtime.seek");
    if (m_context.lateWorkerErrorDuringSeek) {
        std::async(std::launch::async, [this] {
            triggerRuntimeError({
                .code = media_sdk::MediaErrorCode::InternalStateError,
                .message = "late worker error",
            });
        }).get();
    }
    if (m_context.failSeekFlush) {
        triggerRuntimeError({
            .code = media_sdk::MediaErrorCode::InternalStateError,
            .message = "audio flush failed during seek",
        });
    }
}

media_sdk::Result<void> FakeRuntimePlayer::setPlaybackRate(
    double playbackRate,
    std::chrono::microseconds position)
{
    ++rateChangeCount;
    currentPlaybackRate = playbackRate;
    lastRateChangePosition = position;
    ++currentTimeline.generation;
    m_context.operations.push_back("runtime.setPlaybackRate");
    return success();
}

double FakeRuntimePlayer::playbackRate() const
{
    return currentPlaybackRate;
}

void FakeRuntimePlayer::completeSeek(media_sdk::runtime::SessionId,
                                     media_sdk::runtime::Generation)
{
    ++completeSeekCount;
    m_context.operations.push_back("runtime.completeSeek");
}

void FakeRuntimePlayer::notifyPresenterFailure(media_sdk::runtime::PresentStatus)
{
    ++presenterFailureCount;
    m_context.operations.push_back("runtime.notifyPresenterFailure");
}

void FakeRuntimePlayer::stop()
{
    ++stopCount;
    m_context.operations.push_back("runtime.stop");
    {
        std::lock_guard lock(m_context.mutex);
        m_stopped = true;
    }
    m_context.cv.notify_all();
}

media_sdk::runtime::RuntimeDiagnostics FakeRuntimePlayer::diagnostics() const
{
    return m_context.diagnostics;
}

media_sdk::runtime::ClockSnapshot FakeRuntimePlayer::clock() const
{
    return {
        .position = lastSeekPosition,
        .generation = currentTimeline.generation,
        .valid = true,
        .paused = paused,
    };
}

media_sdk::runtime::RuntimeTimeline FakeRuntimePlayer::timeline() const
{
    return currentTimeline;
}

media_sdk::session::detail::PlaybackSessionFactories factoriesFor(TestContext& context)
{
    return {
        .createCore =
            [&context](media_sdk::PlayerConfig,
                       media_sdk::IEventSink& events,
                       media_sdk::IDecodeFrameSink& frames) {
                context.core = std::make_shared<FakeCorePlayer>(context, events, frames);
                return context.core;
            },
        .createRuntime =
            [&context](media_sdk::runtime::RuntimePlayerConfig config,
                       media_sdk::runtime::RuntimePlayerDependencies dependencies) {
                context.runtimeConfigs.push_back(config);
                context.runtime = std::make_shared<FakeRuntimePlayer>(context);
                context.runtime->m_events = dependencies.events;
                return context.runtime;
            },
    };
}

std::unique_ptr<media_sdk::session::PlaybackSession> makeSession(
    TestContext& context,
    media_sdk::runtime::IAudioOutput* audioOutput,
    media_sdk::runtime::IVideoPresenter* videoPresenter,
    media_sdk::session::ISessionEvents* events = nullptr)
{
    return media_sdk::session::detail::PlaybackSessionTestHooks::create(
        {},
        {
            .audioOutput = audioOutput,
            .videoPresenter = videoPresenter,
            .events = events,
        },
        factoriesFor(context));
}

void missingAudioOutputReturnsOpenFailure()
{
    TestContext context;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, nullptr, &presenter, &events);

    const auto result = session->open("sample.mov");

    assert(!result.ok());
    assert(result.error().code == media_sdk::MediaErrorCode::InternalStateError);
    assert(!context.core);
    assert(!context.runtime);
    assert(events.events.empty());
}

void missingVideoPresenterReturnsOpenFailure()
{
    TestContext context;
    DummyAudioOutput audio;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, nullptr, &events);

    const auto result = session->open("sample.mov");

    assert(!result.ok());
    assert(result.error().code == media_sdk::MediaErrorCode::InternalStateError);
    assert(!context.core);
    assert(!context.runtime);
    assert(events.events.empty());
}

void openCreatesCoreAndWaitsForMediaInfoBeforeFrameAcceptance()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);

    const auto result = session->open("sample.mov");

    assert(result.ok());
    assert(context.core);
    assert(context.core->openCount == 1);
    assert(context.core->lastOpenedPath == std::filesystem::path("sample.mov"));
    assert(!context.runtime);

    const auto stalePush = context.core->pushVideo(makeVideoFrame(), {
        .sessionId = 10,
        .generation = 3,
    });
    assert(stalePush.status == media_sdk::DecodeFramePushStatus::StaleGeneration);

    context.core->emitMediaInfo(coreTimeline(10, 3));

    assert(context.runtime);
    assert(context.runtime->openCount == 1);
    assert(events.events.size() == 1);
    assert(std::holds_alternative<media_sdk::MediaInfoEvent>(events.events.back().payload));

    const auto acceptedPush = context.core->pushVideo(makeVideoFrame(), {
        .sessionId = 10,
        .generation = 3,
    });
    assert(acceptedPush.status == media_sdk::DecodeFramePushStatus::Accepted);
    assert(context.runtime->videoPushCount == 1);
    assert(context.runtime->lastVideo.sessionId == 100);
    assert(context.runtime->lastVideo.generation == 1);
}

void playCallsCorePlayAndRuntimeResume()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    auto session = makeSession(context, &audio, &presenter);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    context.operations.clear();

    session->play();

    assert(context.runtime->resumeCount == 1);
    assert(context.core->playCount == 1);
    assert((context.operations == std::vector<std::string> { "runtime.resume", "core.play" }));
}

void synchronousResumeErrorPreventsCorePlay(bool pendingSeek)
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    session->pause();
    if (pendingSeek)
        assert(session->seek(1500ms).ok());
    events.events.clear();
    context.failResume = true;

    session->play();
    assert(events.events.size() == 1);
    assert(std::get<media_sdk::ErrorEvent>(events.events.front().payload).error.message
           == "audio resume failed");
    assert(context.core->playCount == 0);
    assert(context.core->paused);
    assert(context.runtime->paused);
    if (pendingSeek) {
        context.core->emitSeekCompleted(coreTimeline(10, 4), 1500ms);
        assert(events.events.size() == 1);
    }
}

void resumeFailureDuringMediaInfoCancelsFrameAcceptance()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    session->play();
    context.failResume = true;

    context.core->emitMediaInfo(coreTimeline(10, 3));
    assert(events.events.size() == 1);
    assert(std::holds_alternative<media_sdk::ErrorEvent>(events.events.front().payload));
    assert(context.runtime->paused);
    assert(context.core->paused);
    assert(context.core->pushVideo(makeVideoFrame(), { .sessionId = 10, .generation = 3 }).status
           == media_sdk::DecodeFramePushStatus::StaleGeneration);
}

void pauseDuringRuntimeSynchronizationWins(bool duringSeek)
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    auto session = makeSession(context, &audio, &presenter);
    assert(session->open("sample.mov").ok());
    session->play();
    if (duringSeek) {
        context.core->emitMediaInfo(coreTimeline(10, 3));
        assert(session->seek(1500ms).ok());
    }
    context.blockResume = true;
    auto worker = std::async(std::launch::async, [&context, duringSeek]() {
        if (duringSeek)
            context.core->emitSeekCompleted(coreTimeline(10, 4), 1500ms);
        else
            context.core->emitMediaInfo(coreTimeline(10, 3));
    });
    {
        std::unique_lock lock(context.mutex);
        assert(context.cv.wait_for(lock, 1s, [&context]() { return context.resumeEntered; }));
    }
    session->pause();
    {
        std::lock_guard lock(context.mutex);
        context.blockResume = false;
    }
    context.cv.notify_all();
    assert(worker.wait_for(1s) == std::future_status::ready);
    worker.get();
    assert(context.core->paused);
    assert(context.runtime->paused);
}

void stopWakesInFlightRuntimeSynchronization()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    session->play();
    context.blockResume = true;
    auto worker = std::async(std::launch::async, [&context]() {
        context.core->emitMediaInfo(coreTimeline(10, 3));
    });
    {
        std::unique_lock lock(context.mutex);
        assert(context.cv.wait_for(lock, 1s, [&context]() { return context.resumeEntered; }));
    }
    session->stop();
    assert(worker.wait_for(1s) == std::future_status::ready);
    worker.get();
    assert(context.core->stopCount == 1);
    assert(context.runtime->stopCount == 1);
    assert(session->timeline().sessionId == 0);
    assert(events.events.empty());
}

void pauseCallsCorePauseAndRuntimePause()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    auto session = makeSession(context, &audio, &presenter);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    context.operations.clear();

    session->pause();

    assert(context.runtime->pauseCount == 1);
    assert(context.core->pauseCount == 1);
    assert((context.operations == std::vector<std::string> { "runtime.pause", "core.pause" }));
}

void seekCallsRuntimeSeekBeforeCoreSeek()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    context.operations.clear();

    const auto result = session->seek(750ms);

    assert(result.ok());
    assert(context.runtime->seekCount == 1);
    assert(context.core->seekCount == 1);
    assert((context.operations == std::vector<std::string> { "runtime.seek", "core.seek" }));
    assert(context.runtime->lastSeekPosition == 750ms);
    assert(context.core->lastSeekPosition == 750ms);

    context.core->emitSeekCompleted(coreTimeline(10, 4), 750ms);
    assert(context.runtime->completeSeekCount == 1);
    assert((context.operations == std::vector<std::string> {
        "runtime.seek",
        "core.seek",
        "runtime.completeSeek",
    }));
    assert(events.events.size() == 2);
    assert(std::holds_alternative<media_sdk::SeekCompletedEvent>(events.events.back().payload));
}

void synchronousFlushFailureRejectsSeekWithoutResuming()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    session->play();
    const int resumes = context.runtime->resumeCount;
    events.events.clear();
    context.failSeekFlush = true;
    const auto result = session->seek(750ms);
    assert(!result.ok());
    assert(result.error().message == "audio flush failed during seek");
    assert(context.core->seekCount == 0);
    assert(context.runtime->resumeCount == resumes);
    assert(context.runtime->stopCount == 1 && context.core->stopCount == 1);
    assert(session->timeline().sessionId == 0);
    assert(events.events.empty());
}

void lateWorkerErrorCannotBecomeSynchronousSeekFailure()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    events.events.clear();
    context.lateWorkerErrorDuringSeek = true;
    assert(session->seek(750ms).ok());
    assert(events.events.empty());
    assert(context.core->seekCount == 1);
    context.core->emitSeekCompleted(coreTimeline(10, 4), 750ms);
    assert(events.events.size() == 1);
    assert(std::holds_alternative<media_sdk::SeekCompletedEvent>(events.events.front().payload));
}

void playbackRateCanBeConfiguredBeforeRuntimeOpen()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    auto session = makeSession(context, &audio, &presenter);
    assert(session->open("sample.mov").ok());

    assert(session->setPlaybackRate(1.5).ok());
    assert(session->playbackRate() == 1.5);
    assert(!context.runtime);

    context.core->emitMediaInfo(coreTimeline(10, 3));
    assert(context.runtimeConfigs.back().playbackRate == 1.5);
}

void playbackRateChangeRebuildsTimelineAndEmitsDedicatedEvent()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    session->play();
    context.runtime->lastSeekPosition = 750ms;
    context.operations.clear();
    events.events.clear();

    const auto result = session->setPlaybackRate(1.5);

    assert(result.ok());
    assert(session->playbackRate() == 1.5);
    assert(context.runtime->rateChangeCount == 1);
    assert(context.runtime->lastRateChangePosition == 750ms);
    assert(context.core->lastSeekPosition == 750ms);
    assert(context.core->lastSeekMode == media_sdk::SeekPlaybackMode::ResumePlayback);
    assert((context.operations == std::vector<std::string> {
        "runtime.setPlaybackRate",
        "core.seek",
    }));
    assert(events.events.empty());

    context.core->emitSeekCompleted(coreTimeline(10, 4), 750ms);
    assert(context.runtime->completeSeekCount == 1);
    assert(events.events.size() == 1);
    const auto* rate = std::get_if<media_sdk::PlaybackRateChangedEvent>(
        &events.events.back().payload);
    assert(rate);
    assert(rate->playbackRate == 1.5);
    assert(rate->position == 750ms);
}

void playbackRateChangeWhilePausedPreservesPauseState()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    auto session = makeSession(context, &audio, &presenter);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    session->pause();
    context.runtime->lastSeekPosition = 500ms;
    context.operations.clear();

    assert(session->setPlaybackRate(0.75).ok());
    assert(context.core->lastSeekMode == media_sdk::SeekPlaybackMode::PreservePlaybackState);
    assert((context.operations == std::vector<std::string> {
        "runtime.setPlaybackRate",
        "core.seek",
    }));
    context.core->emitSeekCompleted(coreTimeline(10, 4), 500ms);
    assert(context.runtime->paused);
}

void playbackRateChangeAfterCompletionOnlyUpdatesConfiguration()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    session->play();
    context.core->emitEndOfFile(coreTimeline(10, 3));
    context.runtime->triggerEndOfStreamPresented();
    context.operations.clear();
    events.events.clear();

    assert(session->setPlaybackRate(1.5).ok());
    assert(session->playbackRate() == 1.5);
    assert(context.runtime->rateChangeCount == 0);
    assert(context.core->seekCount == 0);
    assert(context.operations.empty());
    assert(events.events.size() == 1);
    const auto* configuredRate = std::get_if<media_sdk::PlaybackRateChangedEvent>(
        &events.events.back().payload);
    assert(configuredRate && configuredRate->playbackRate == 1.5);

    assert(session->seek(0ms, media_sdk::SeekPlaybackMode::ResumePlayback).ok());
    assert(context.runtime->rateChangeCount == 1);
    assert(context.runtime->lastRateChangePosition == 0ms);
    assert(context.core->seekCount == 1);
    assert(context.core->lastSeekMode == media_sdk::SeekPlaybackMode::ResumePlayback);
    context.core->emitSeekCompleted(coreTimeline(10, 4), 0ms);
}

void playbackRateValidationAndIdempotenceDoNotChangeTimeline()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    auto session = makeSession(context, &audio, &presenter);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));

    assert(!session->setPlaybackRate(3.0).ok());
    assert(session->setPlaybackRate(1.0).ok());
    assert(context.runtime->rateChangeCount == 0);
    assert(context.core->seekCount == 0);
}

void failedRateChangeSeekStopsInconsistentSession()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    auto session = makeSession(context, &audio, &presenter);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    context.runtime->lastSeekPosition = 300ms;
    context.failNextSeek = true;

    const auto result = session->setPlaybackRate(1.25);

    assert(!result.ok());
    assert(context.runtime->stopCount == 1);
    assert(context.core->stopCount == 1);
    assert(session->timeline().sessionId == 0);
}

void latestRateChangeIgnoresSupersededSeekCompletion()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    events.events.clear();

    context.runtime->lastSeekPosition = 100ms;
    assert(session->setPlaybackRate(1.25).ok());
    const auto firstRequestId = context.core->lastSeekRequestId;
    context.runtime->lastSeekPosition = 100ms;
    assert(session->setPlaybackRate(1.5).ok());
    const auto secondRequestId = context.core->lastSeekRequestId;

    context.core->emitSeekCompleted(coreTimeline(10, 4), 100ms, firstRequestId);
    assert(events.events.empty());
    assert(context.runtime->completeSeekCount == 0);

    context.core->emitSeekCompleted(coreTimeline(10, 5), 100ms, secondRequestId);
    assert(context.runtime->completeSeekCount == 1);
    assert(events.events.size() == 1);
    const auto* rate = std::get_if<media_sdk::PlaybackRateChangedEvent>(
        &events.events.back().payload);
    assert(rate && rate->playbackRate == 1.5);
}

void stopDuringRateChangeSuppressesLateCompletion()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    const auto core = context.core;
    events.events.clear();
    context.runtime->lastSeekPosition = 100ms;
    assert(session->setPlaybackRate(1.5).ok());
    const auto requestId = core->lastSeekRequestId;

    session->stop();
    core->emitSeekCompleted(coreTimeline(10, 4), 100ms, requestId);

    assert(events.events.empty());
    assert(context.runtime->completeSeekCount == 0);
}

void runtimeErrorIsForwardedAsSessionErrorEvent()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    assert(events.events.size() == 1);

    context.runtime->triggerRuntimeError({
        .code = media_sdk::MediaErrorCode::InternalStateError,
        .message = "audio flush failed",
        .detail = {},
    });

    assert(events.events.size() == 2);
    const auto* error = std::get_if<media_sdk::ErrorEvent>(&events.events.back().payload);
    assert(error);
    assert(error->error.message == "audio flush failed");
    assert(events.events.back().metadata.sessionId == 10);
    assert(events.events.back().metadata.generation == 3);

    assert(session->setPlaybackRate(1.5).ok());
    assert(session->playbackRate() == 1.5);
    assert(context.runtime->rateChangeCount == 0);
    assert(context.core->seekCount == 0);
    assert(context.runtime->paused);
}

void asynchronousRateChangeSeekFailureDoesNotPublishSuccess()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    events.events.clear();
    context.runtime->lastSeekPosition = 250ms;
    assert(session->setPlaybackRate(1.5).ok());

    context.core->emitError(coreTimeline(10, 3), "seek failed asynchronously");

    assert(events.events.size() == 1);
    assert(std::holds_alternative<media_sdk::ErrorEvent>(events.events.back().payload));
    assert(context.runtime->completeSeekCount == 0);
    assert(context.runtime->paused);
    assert(session->setPlaybackRate(0.75).ok());
    assert(context.runtime->rateChangeCount == 1);
    context.core->emitSeekCompleted(coreTimeline(10, 4), 250ms);
    assert(events.events.size() == 1);
}

void seekWhilePlayingReappliesPlaybackAfterSeekCommand()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    auto session = makeSession(context, &audio, &presenter);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    session->play();
    context.operations.clear();

    const auto result = session->seek(800ms);

    assert(result.ok());
    assert(context.core->lastSeekMode == media_sdk::SeekPlaybackMode::ResumePlayback);
    assert((context.operations == std::vector<std::string> {
        "runtime.seek",
        "core.seek",
        "runtime.resume",
    }));
}

void resumeSeekUsesAtomicCoreSeekWithoutQueuedPlay()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    auto session = makeSession(context, &audio, &presenter);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    session->pause();
    context.operations.clear();

    const auto result = session->seek(23678ms, media_sdk::SeekPlaybackMode::ResumePlayback);

    assert(result.ok());
    assert(context.core->lastSeekMode == media_sdk::SeekPlaybackMode::ResumePlayback);
    assert((context.operations == std::vector<std::string> {
        "runtime.seek",
        "core.seek",
        "runtime.resume",
    }));
    assert(context.core->playCount == 0);
    assert(!context.runtime->paused);
}

void failedResumeSeekDoesNotPromotePausedSessionToPlaying()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    auto session = makeSession(context, &audio, &presenter);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    session->pause();
    context.operations.clear();

    context.failNextSeek = true;
    const auto failed = session->seek(23678ms, media_sdk::SeekPlaybackMode::ResumePlayback);

    assert(!failed.ok());
    assert(context.runtime->resumeCount == 0);
    assert(context.runtime->paused);
    assert(context.core->lastSeekMode == media_sdk::SeekPlaybackMode::ResumePlayback);

    const auto retry = session->seek(1200ms);

    assert(retry.ok());
    assert(context.core->lastSeekMode == media_sdk::SeekPlaybackMode::PreservePlaybackState);
}

void pauseBeforeMediaInfoPausesRuntimeAfterItOpens()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());

    session->pause();
    assert(context.core->pauseCount == 1);
    context.operations.clear();

    context.core->emitMediaInfo(coreTimeline(10, 3));

    assert(context.runtime);
    assert(context.runtime->pauseCount == 1);
    assert(context.runtime->resumeCount == 0);
    assert(context.runtime->paused);
}

void playBeforeMediaInfoResumesRuntimeAfterItOpens()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());

    session->play();
    assert(context.core->playCount == 1);
    context.operations.clear();

    context.core->emitMediaInfo(coreTimeline(10, 3));

    assert(context.runtime);
    assert(context.runtime->resumeCount == 1);
    assert(context.runtime->pauseCount == 0);
    assert(!context.runtime->paused);
}

void seekWhilePlayingCancelsOldFramePushUntilSeekCompletes()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));

    const auto acceptedBeforeSeek = context.core->pushVideo(makeVideoFrame(), {
        .sessionId = 10,
        .generation = 3,
    });
    assert(acceptedBeforeSeek.status == media_sdk::DecodeFramePushStatus::Accepted);

    assert(session->seek(900ms).ok());

    const auto staleOldGeneration = context.core->pushVideo(makeVideoFrame(), {
        .sessionId = 10,
        .generation = 3,
    });
    assert(staleOldGeneration.status == media_sdk::DecodeFramePushStatus::StaleGeneration);

    const auto staleBeforeCompletion = context.core->pushVideo(makeVideoFrame(), {
        .sessionId = 10,
        .generation = 4,
    });
    assert(staleBeforeCompletion.status == media_sdk::DecodeFramePushStatus::StaleGeneration);

    context.core->emitSeekCompleted(coreTimeline(10, 4), 900ms);

    const auto acceptedAfterCompletion = context.core->pushVideo(makeVideoFrame(), {
        .sessionId = 10,
        .generation = 4,
    });
    assert(acceptedAfterCompletion.status == media_sdk::DecodeFramePushStatus::Accepted);
}

void seekWhilePausedDoesNotResumeAfterSeekCompletion()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    session->pause();
    context.operations.clear();

    assert(session->seek(1200ms).ok());
    context.core->emitSeekCompleted(coreTimeline(10, 4), 1200ms);

    for (const auto& operation : context.operations) {
        assert(operation != "runtime.resume");
        assert(operation != "core.play");
    }
    assert(context.core->lastSeekMode == media_sdk::SeekPlaybackMode::PreservePlaybackState);
    assert(context.runtime->paused);
}

void stopDuringPendingSeekSuppressesStaleSeekCompletionAndFrames()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    events.events.clear();

    assert(session->seek(1500ms).ok());
    session->stop();

    context.core->emitSeekCompleted(coreTimeline(10, 4), 1500ms);
    assert(events.events.empty());

    const auto stalePush = context.core->pushVideo(makeVideoFrame(), {
        .sessionId = 10,
        .generation = 4,
    });
    assert(stalePush.status == media_sdk::DecodeFramePushStatus::StaleGeneration);
}

void stopDuringRuntimeOpenDoesNotRepublishStoppedTimeline()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    auto core = context.core;

    {
        std::lock_guard lock(context.mutex);
        context.blockRuntimeOpen = true;
    }

    auto mediaInfoFuture = std::async(std::launch::async, [&core]() {
        core->emitMediaInfo(coreTimeline(10, 3));
    });

    {
        std::unique_lock lock(context.mutex);
        assert(context.cv.wait_for(lock, 500ms, [&context]() {
            return context.runtimeOpenEntered;
        }));
    }

    session->stop();

    {
        std::lock_guard lock(context.mutex);
        context.releaseRuntimeOpen = true;
    }
    context.cv.notify_all();
    mediaInfoFuture.wait();

    assert(session->timeline().sessionId == 0);
    assert(events.events.empty());
    const auto stalePush = core->pushVideo(makeVideoFrame(), {
        .sessionId = 10,
        .generation = 3,
    });
    assert(stalePush.status == media_sdk::DecodeFramePushStatus::StaleGeneration);
}

void stopSuppressesLateCoreError()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    auto core = context.core;
    context.core->emitMediaInfo(coreTimeline(10, 3));
    events.events.clear();

    session->stop();
    core->emitError(coreTimeline(10, 3), "late decode failure");

    assert(events.events.empty());
}

void openAnotherFileRejectsPreviousFileFramesAndEof()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("first.mov").ok());
    auto firstCore = context.core;
    context.core->emitMediaInfo(coreTimeline(10, 3));
    events.events.clear();

    assert(session->open("second.mov").ok());
    auto secondCore = context.core;
    assert(secondCore != firstCore);
    secondCore->emitMediaInfo(coreTimeline(11, 1));
    events.events.clear();

    const auto stalePush = firstCore->pushVideo(makeVideoFrame(), {
        .sessionId = 10,
        .generation = 3,
    });
    assert(stalePush.status == media_sdk::DecodeFramePushStatus::StaleGeneration);

    firstCore->emitEndOfFile(coreTimeline(10, 3));
    context.runtime->triggerEndOfStreamPresented();
    assert(events.events.empty());

    const auto acceptedPush = secondCore->pushVideo(makeVideoFrame(), {
        .sessionId = 11,
        .generation = 1,
    });
    assert(acceptedPush.status == media_sdk::DecodeFramePushStatus::Accepted);
}

void coreEofWaitsForRuntimeEndOfStreamBeforeExternalEof()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    events.events.clear();

    context.core->emitEndOfFile(coreTimeline(10, 3));
    assert(events.events.empty());

    context.runtime->triggerEndOfStreamPresented();
    assert(events.events.size() == 2);
    assert(std::holds_alternative<media_sdk::PositionChangedEvent>(events.events[0].payload));
    assert(std::holds_alternative<media_sdk::EndOfFileEvent>(events.events[1].payload));
}

void runtimeClockTickForwardsExternalPosition()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    events.events.clear();

    context.runtime->triggerPlaybackClockTick(23001ms);

    assert(events.events.size() == 1);
    const auto* position =
        std::get_if<media_sdk::PositionChangedEvent>(&events.events[0].payload);
    assert(position);
    assert(position->position == 23001ms);
    assert(events.events[0].metadata.sessionId == 10);
    assert(events.events[0].metadata.generation == 3);
}

void stopStopsCoreAndRuntimeExactlyOnce()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    auto session = makeSession(context, &audio, &presenter);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    context.operations.clear();

    session->stop();

    assert(context.core->stopCount == 1);
    assert(context.runtime->stopCount == 1);
    assert((context.operations == std::vector<std::string> {
        "runtime.stop",
        "core.stop",
    }));

    session.reset();
    assert(context.core->stopCount == 1);
    assert(context.runtime->stopCount == 1);
}

void diagnosticsAndTimelineForwardRuntimeValues()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    auto session = makeSession(context, &audio, &presenter);
    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));
    context.diagnostics.videoPresented = 42;

    assert(session->timeline().sessionId == 100);
    assert(session->timeline().generation == 1);
    assert(session->diagnostics().videoPresented == 42);
}

void audioControlsAreAppliedBeforeAndAfterRuntimeOpen()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    auto session = makeSession(context, &audio, &presenter);
    session->setAudioControls({
        .volume = 0.25f,
        .muted = true,
    });

    assert(session->open("sample.mov").ok());
    context.core->emitMediaInfo(coreTimeline(10, 3));

    assert(context.runtimeConfigs.size() == 1);
    assert(context.runtimeConfigs.back().audioControls.volume == 0.25f);
    assert(context.runtimeConfigs.back().audioControls.muted);

    session->setAudioControls({
        .volume = 0.75f,
        .muted = false,
    });
    assert(context.runtime->lastAudioControls.volume == 0.75f);
    assert(!context.runtime->lastAudioControls.muted);
}

void diagnosticsExposePerformanceGuardrailsAndForwardSnapshots()
{
    TestContext context;
    DummyAudioOutput audio;
    DummyVideoPresenter presenter;
    RecordingSessionEvents events;
    auto session = makeSession(context, &audio, &presenter, &events);
    assert(session->open("sample.mov").ok());

    context.diagnostics.nativeFallbacks = 2;
    context.diagnostics.decodeFramePushWaitUs = 12'345;
    context.diagnostics.audioBackpressureCount = 3;
    context.diagnostics.videoBackpressureCount = 4;
    context.diagnostics.nativePresented = 5;
    context.diagnostics.cpuPresented = 6;
    context.diagnostics.videoPresented = 11;
    context.coreDiagnostics.videoPicturePool = {
        .acquireCount = 12,
        .reuseCount = 9,
        .allocationCount = 3,
        .highWatermark = 2,
        .retainedCount = 3,
        .inFlightCount = 2,
    };
    context.coreDiagnostics.decoderBufferPool = {
        .callbackCount = 20,
        .pooledFrameCount = 19,
        .fallbackCount = 1,
        .poolRebuildCount = 2,
        .planeAcquireCount = 57,
        .planeAllocationCount = 9,
    };
    context.core->emitMediaInfo(coreTimeline(10, 3));

    assert(events.diagnosticsCount == 1);
    assert(events.lastDiagnostics.nativeFallbacks == 2);
    assert(events.lastDiagnostics.decodeFramePushWaitUs == 12'345);
    assert(events.lastDiagnostics.audioBackpressureCount == 3);
    assert(events.lastDiagnostics.videoBackpressureCount == 4);
    assert(events.lastDiagnostics.nativePresented == 5);
    assert(events.lastDiagnostics.cpuPresented == 6);
    assert(events.lastDiagnostics.videoPresented == 11);
    assert(events.lastDiagnostics.videoPicturePoolAcquireCount == 12);
    assert(events.lastDiagnostics.videoPicturePoolInFlightCount == 2);
    assert(events.lastDiagnostics.decoderBufferPoolCallbackCount == 20);
    assert(events.lastDiagnostics.decoderBufferPoolPooledFrameCount == 19);
    assert(events.lastDiagnostics.decoderBufferPoolFallbackCount == 1);
    assert(events.lastDiagnostics.decoderBufferPoolRebuildCount == 2);
    assert(events.lastDiagnostics.decoderBufferPoolPlaneAcquireCount == 57);
    assert(events.lastDiagnostics.decoderBufferPoolPlaneAllocationCount == 9);

    context.core->emitDecodePerformance(coreTimeline(10, 3));
    assert(std::holds_alternative<media_sdk::DecodePerformanceEvent>(
        events.events.back().payload));

    const auto diagnostics = session->diagnostics();
    assert(diagnostics.nativeFallbacks == 2);
    assert(diagnostics.decodeFramePushWaitUs == 12'345);
    assert(diagnostics.nativePresented == 5);
    assert(diagnostics.cpuPresented == 6);
    assert(diagnostics.videoPicturePoolReuseCount == 9);
    assert(diagnostics.videoPicturePoolRetainedCount == 3);
    assert(diagnostics.decoderBufferPoolPooledFrameCount == 19);
    assert(diagnostics.decoderBufferPoolPlaneAllocationCount == 9);

    context.coreDiagnostics.videoPicturePool.inFlightCount = 0;
    context.coreDiagnostics.videoPicturePool.retainedCount = 2;
    const auto recycledDiagnostics = session->diagnostics();
    assert(recycledDiagnostics.videoPicturePoolInFlightCount == 0);
    assert(recycledDiagnostics.videoPicturePoolRetainedCount == 2);

    context.diagnostics.eofPresented = 1;
    context.core->emitEndOfFile(coreTimeline(10, 3));
    context.runtime->triggerEndOfStreamPresented();

    assert(events.diagnosticsCount == 3);
    assert(events.lastDiagnostics.eofPresented == 1);
}

} // namespace

int main()
{
    missingAudioOutputReturnsOpenFailure();
    missingVideoPresenterReturnsOpenFailure();
    openCreatesCoreAndWaitsForMediaInfoBeforeFrameAcceptance();
    playCallsCorePlayAndRuntimeResume();
    stopWakesInFlightRuntimeSynchronization();
    resumeFailureDuringMediaInfoCancelsFrameAcceptance();
    synchronousResumeErrorPreventsCorePlay(false);
    synchronousResumeErrorPreventsCorePlay(true);
    pauseDuringRuntimeSynchronizationWins(false);
    pauseDuringRuntimeSynchronizationWins(true);
    pauseCallsCorePauseAndRuntimePause();
    seekCallsRuntimeSeekBeforeCoreSeek();
    lateWorkerErrorCannotBecomeSynchronousSeekFailure();
    synchronousFlushFailureRejectsSeekWithoutResuming();
    playbackRateCanBeConfiguredBeforeRuntimeOpen();
    playbackRateChangeRebuildsTimelineAndEmitsDedicatedEvent();
    playbackRateChangeWhilePausedPreservesPauseState();
    playbackRateChangeAfterCompletionOnlyUpdatesConfiguration();
    playbackRateValidationAndIdempotenceDoNotChangeTimeline();
    failedRateChangeSeekStopsInconsistentSession();
    latestRateChangeIgnoresSupersededSeekCompletion();
    stopDuringRateChangeSuppressesLateCompletion();
    runtimeErrorIsForwardedAsSessionErrorEvent();
    asynchronousRateChangeSeekFailureDoesNotPublishSuccess();
    seekWhilePlayingReappliesPlaybackAfterSeekCommand();
    resumeSeekUsesAtomicCoreSeekWithoutQueuedPlay();
    failedResumeSeekDoesNotPromotePausedSessionToPlaying();
    pauseBeforeMediaInfoPausesRuntimeAfterItOpens();
    playBeforeMediaInfoResumesRuntimeAfterItOpens();
    seekWhilePlayingCancelsOldFramePushUntilSeekCompletes();
    seekWhilePausedDoesNotResumeAfterSeekCompletion();
    stopDuringPendingSeekSuppressesStaleSeekCompletionAndFrames();
    stopDuringRuntimeOpenDoesNotRepublishStoppedTimeline();
    stopSuppressesLateCoreError();
    openAnotherFileRejectsPreviousFileFramesAndEof();
    coreEofWaitsForRuntimeEndOfStreamBeforeExternalEof();
    runtimeClockTickForwardsExternalPosition();
    stopStopsCoreAndRuntimeExactlyOnce();
    diagnosticsAndTimelineForwardRuntimeValues();
    audioControlsAreAppliedBeforeAndAfterRuntimeOpen();
    diagnosticsExposePerformanceGuardrailsAndForwardSnapshots();
}
