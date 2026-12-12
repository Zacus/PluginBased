#include "media_sdk/runtime/RuntimePlayer.h"

#include <cassert>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {

class MockAudioOutput final : public media_sdk::runtime::IAudioOutput {
public:
    media_sdk::Result<void> open(const media_sdk::runtime::AudioFormat& format) override
    {
        std::lock_guard lock(mutex);
        lastFormat = format;
        ++openCount;
        return media_sdk::Result<void>::success();
    }

    media_sdk::Result<void> write(media_sdk::runtime::AudioBufferView buffer) override
    {
        std::unique_lock lock(mutex);
        if (blockWrites) {
            writeBlocked = true;
            cv.notify_all();
            cv.wait(lock, [this]() { return !blockWrites; });
        }
        writtenBytes += buffer.bytes.size();
        lastWrittenBytes.assign(buffer.bytes.begin(), buffer.bytes.end());
        lastWritePts = buffer.pts;
        lastWriteGeneration = buffer.generation;
        lastWritePlaybackRate = buffer.playbackRate;
        writePts.push_back(buffer.pts);
        writeSizes.push_back(buffer.bytes.size());
        if (clockFromWrites) {
            if (firstWriteAfterFlush || !snapshot.valid || snapshot.generation != buffer.generation) {
                snapshot.position = buffer.pts;
                firstWriteAfterFlush = false;
            }
            snapshot.generation = buffer.generation;
            snapshot.valid = true;
        }
        // Tests poll the atomic count before inspecting this write's metadata.
        ++writeCount;
        return media_sdk::Result<void>::success();
    }

    media_sdk::runtime::ClockSnapshot clock() const override
    {
        std::lock_guard lock(mutex);
        return snapshot;
    }

    void pause() override
    {
        ++pauseCount;
        if (onPause)
            onPause();
    }
    media_sdk::Result<void> resume() override
    {
        ++resumeCount;
        if (onResume)
            onResume();
        if (failResume) {
            return media_sdk::Result<void>::failure({
                .code = media_sdk::MediaErrorCode::InternalStateError,
                .message = "audio resume failed",
                .detail = {},
            });
        }
        return media_sdk::Result<void>::success();
    }
    media_sdk::Result<void> flush() override
    {
        {
            std::lock_guard lock(mutex);
            ++flushCount;
            if (failFlush) {
                return media_sdk::Result<void>::failure({
                    .code = media_sdk::MediaErrorCode::InternalStateError,
                    .message = "audio flush failed",
                    .detail = {},
                });
            }
            blockWrites = false;
            ++snapshot.generation;
            if (resetClockToZeroOnFlush) {
                snapshot.position = 0us;
                firstWriteAfterFlush = true;
            }
        }
        if (onFlush)
            onFlush();
        cv.notify_all();
        return media_sdk::Result<void>::success();
    }
    void close() override
    {
        {
            std::lock_guard lock(mutex);
            ++closeCount;
            blockWrites = false;
        }
        cv.notify_all();
    }

    void setClock(std::chrono::microseconds position, media_sdk::runtime::Generation generation)
    {
        std::lock_guard lock(mutex);
        snapshot.position = position;
        snapshot.generation = generation;
        snapshot.valid = true;
    }

    void setQueuedDuration(std::chrono::microseconds duration)
    {
        std::lock_guard lock(mutex);
        snapshot.queuedDuration = duration;
    }

    void blockAudioWrites()
    {
        std::lock_guard lock(mutex);
        blockWrites = true;
        writeBlocked = false;
    }

    bool waitForBlockedWrite(std::chrono::milliseconds timeout = 500ms)
    {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, timeout, [this]() { return writeBlocked; });
    }

    void releaseAudioWrites()
    {
        {
            std::lock_guard lock(mutex);
            blockWrites = false;
        }
        cv.notify_all();
    }

    std::chrono::microseconds lastWritePtsSnapshot() const
    {
        std::lock_guard lock(mutex);
        return lastWritePts;
    }

    std::optional<std::chrono::microseconds> firstWritePtsSnapshot() const
    {
        std::lock_guard lock(mutex);
        if (writePts.empty())
            return std::nullopt;
        return writePts.front();
    }

    mutable std::mutex mutex;
    std::condition_variable cv;
    media_sdk::runtime::AudioFormat lastFormat {};
    media_sdk::runtime::ClockSnapshot snapshot {
        .position = 0us,
        .hardwareLatency = 0us,
        .queuedDuration = 0us,
        .generation = 1,
        .valid = true,
        .paused = false,
    };
    std::atomic_int openCount = 0;
    std::atomic_int writeCount = 0;
    std::atomic_int pauseCount = 0;
    std::atomic_int resumeCount = 0;
    std::atomic_int flushCount = 0;
    std::atomic_int closeCount = 0;
    std::size_t writtenBytes = 0;
    std::vector<std::byte> lastWrittenBytes;
    std::vector<std::chrono::microseconds> writePts;
    std::vector<std::size_t> writeSizes;
    double lastWritePlaybackRate = 1.0;
    std::chrono::microseconds lastWritePts { 0 };
    media_sdk::runtime::Generation lastWriteGeneration = 0;
    std::function<void()> onResume;
    std::function<void()> onPause;
    std::function<void()> onFlush;
    bool failResume = false;
    bool failFlush = false;
    bool blockWrites = false;
    bool writeBlocked = false;
    bool clockFromWrites = false;
    bool resetClockToZeroOnFlush = false;
    bool firstWriteAfterFlush = false;
};

class MockAudioTempoProcessor final : public media_sdk::runtime::IAudioTempoProcessor {
public:
    enum class ProcessMode {
        PassThrough,
        NoOutput,
        SplitOutput,
        Fail
    };

    media_sdk::Result<void> configure(
        const media_sdk::runtime::AudioFormat& format,
        double playbackRate) override
    {
        ++configureCount;
        configuredFormat = format;
        configuredRate = playbackRate;
        if (failConfigure)
            return media_sdk::Result<void>::failure(error("tempo configure failed"));
        configured = true;
        return media_sdk::Result<void>::success();
    }

    media_sdk::Result<media_sdk::runtime::AudioTempoOutput> process(
        media_sdk::runtime::AudioBufferView input) override
    {
        const auto processMode = mode;
        lastInputGeneration = input.generation;
        lastInputRate = input.playbackRate;
        ++processCount;
        if (!configured || processMode == ProcessMode::Fail) {
            return media_sdk::Result<media_sdk::runtime::AudioTempoOutput>::failure(
                error("tempo process failed"));
        }
        if (processMode == ProcessMode::NoOutput) {
            return media_sdk::Result<media_sdk::runtime::AudioTempoOutput>::success({});
        }

        media_sdk::runtime::AudioTempoOutput output;
        if (processMode == ProcessMode::SplitOutput) {
            const auto split = input.bytes.size() / 2;
            output.buffers.push_back({
                .bytes = std::vector<std::byte>(input.bytes.begin(), input.bytes.begin() + split),
                .pts = input.pts,
            });
            output.buffers.push_back({
                .bytes = std::vector<std::byte>(input.bytes.begin() + split, input.bytes.end()),
                .pts = input.pts + 1ms,
            });
        } else {
            output.buffers.push_back({
                .bytes = std::vector<std::byte>(input.bytes.begin(), input.bytes.end()),
                .pts = input.pts,
            });
        }
        return media_sdk::Result<media_sdk::runtime::AudioTempoOutput>::success(std::move(output));
    }

    media_sdk::Result<media_sdk::runtime::AudioTempoOutput> drain() override
    {
        ++drainCount;
        if (failDrain) {
            return media_sdk::Result<media_sdk::runtime::AudioTempoOutput>::failure(
                error("tempo drain failed"));
        }
        media_sdk::runtime::AudioTempoOutput output;
        if (!drainBytes.empty()) {
            output.buffers.push_back({
                .bytes = drainBytes,
                .pts = drainPts,
            });
        }
        return media_sdk::Result<media_sdk::runtime::AudioTempoOutput>::success(std::move(output));
    }

    void reset() noexcept override
    {
        ++resetCount;
        configured = false;
    }

    static media_sdk::MediaError error(const char* message)
    {
        return {
            .code = media_sdk::MediaErrorCode::DecodeFailed,
            .message = message,
            .detail = {},
        };
    }

    ProcessMode mode = ProcessMode::PassThrough;
    media_sdk::runtime::AudioFormat configuredFormat {};
    std::vector<std::byte> drainBytes;
    std::chrono::microseconds drainPts { 0 };
    media_sdk::runtime::Generation lastInputGeneration = 0;
    double configuredRate = 1.0;
    double lastInputRate = 1.0;
    std::atomic_int configureCount = 0;
    std::atomic_int processCount = 0;
    std::atomic_int drainCount = 0;
    std::atomic_int resetCount = 0;
    bool configured = false;
    bool failConfigure = false;
    bool failDrain = false;
};

class MockPresenter final : public media_sdk::runtime::IVideoPresenter {
public:
    media_sdk::runtime::VideoPresenterCapabilities capabilities() const override
    {
        return {
            .supportsVideoToolboxPixelBuffer = true,
            .supportsCpuYuv = true,
            .asyncPresent = true,
            .maxPendingFrames = maxPendingFrames,
        };
    }

    void setEvents(media_sdk::runtime::IVideoPresenterEvents* nextEvents) override
    {
        std::lock_guard lock(mutex);
        events = nextEvents;
    }

    media_sdk::runtime::PresentResult present(
        media_sdk::VideoFrame frame,
        media_sdk::runtime::PresentTiming timing) override
    {
        media_sdk::runtime::IVideoPresenterEvents* target = nullptr;
        media_sdk::runtime::PresentId completedId = 0;
        media_sdk::runtime::PresentStatus completedStatus = media_sdk::runtime::PresentStatus::Presented;
        bool shouldCompleteDuringPresent = false;
        {
            std::lock_guard lock(mutex);
            lastFrame = std::move(frame);
            lastTiming = timing;
            lastPresentId = returnZeroPresentId ? 0 : ++nextPresentId;
            target = events;
            completedId = lastPresentId;
            completedStatus = completeDuringPresentStatus;
            shouldCompleteDuringPresent = completeDuringPresent;
            ++presentCount;
        }
        if (shouldCompleteDuringPresent && target) {
            target->onPresentComplete({
                .id = completedId,
                .status = completedStatus,
                .detail = {},
                .diagnostics = {},
            });
        }
        const auto status = nextStatus;
        if (onPresent)
            onPresent();
        return {
            .id = completedId,
            .status = status,
        };
    }

    void clear() override
    {
        std::lock_guard lock(mutex);
        ++clearCount;
        lastFrame = {};
    }

    void complete(
        media_sdk::runtime::PresentId id,
        media_sdk::runtime::PresentStatus status,
        media_sdk::runtime::PresentDiagnostics diagnostics = {})
    {
        media_sdk::runtime::IVideoPresenterEvents* target = nullptr;
        {
            std::lock_guard lock(mutex);
            target = events;
        }
        if (target) {
            target->onPresentComplete({
                .id = id,
                .status = status,
                .detail = {},
                .diagnostics = diagnostics,
            });
        }
    }

    media_sdk::runtime::PresentId lastId() const
    {
        std::lock_guard lock(mutex);
        return lastPresentId;
    }

    media_sdk::runtime::PresentTiming timing() const
    {
        std::lock_guard lock(mutex);
        return lastTiming;
    }

    mutable std::mutex mutex;
    media_sdk::runtime::IVideoPresenterEvents* events = nullptr;
    media_sdk::runtime::PresentStatus nextStatus = media_sdk::runtime::PresentStatus::Queued;
    std::function<void()> onPresent;
    media_sdk::VideoFrame lastFrame {};
    media_sdk::runtime::PresentTiming lastTiming {};
    media_sdk::runtime::PresentId nextPresentId = 0;
    media_sdk::runtime::PresentId lastPresentId = 0;
    bool returnZeroPresentId = false;
    bool completeDuringPresent = false;
    media_sdk::runtime::PresentStatus completeDuringPresentStatus = media_sdk::runtime::PresentStatus::Presented;
    std::atomic_int presentCount = 0;
    std::atomic_int clearCount = 0;
    std::uint32_t maxPendingFrames = 2;
};

class MockRuntimeEvents final : public media_sdk::runtime::IRuntimePlayerEvents {
public:
    void onFallbackToCpuRequested(
        media_sdk::runtime::RuntimeFallbackAction action) override
    {
        std::lock_guard lock(mutex);
        lastAction = action;
        ++fallbackRequestCount;
    }

    void onEndOfStreamPresented(media_sdk::runtime::RuntimeTimeline timeline) override
    {
        std::lock_guard lock(mutex);
        lastEofTimeline = timeline;
        ++eofPresentedCount;
    }

    void onPlaybackClockTick(
        media_sdk::runtime::RuntimeTimeline timeline,
        media_sdk::runtime::ClockSnapshot clock) override
    {
        std::function<void()> callback;
        {
            std::lock_guard lock(mutex);
            lastClockTickTimeline = timeline;
            lastClockTick = clock;
            ++clockTickCount;
            callback = clockTickCallback;
        }
        if (callback)
            callback();
    }

    void onRuntimeError(media_sdk::MediaError error) override
    {
        std::lock_guard lock(mutex);
        lastError = std::move(error);
        ++errorCount;
    }

    mutable std::mutex mutex;
    media_sdk::runtime::RuntimeFallbackAction lastAction {};
    media_sdk::runtime::RuntimeTimeline lastEofTimeline {};
    media_sdk::runtime::RuntimeTimeline lastClockTickTimeline {};
    media_sdk::runtime::ClockSnapshot lastClockTick {};
    media_sdk::MediaError lastError {};
    std::function<void()> clockTickCallback;
    std::atomic_int fallbackRequestCount = 0;
    std::atomic_int eofPresentedCount = 0;
    std::atomic_int clockTickCount = 0;
    std::atomic_int errorCount = 0;
};

bool waitUntil(const std::function<bool()>& predicate,
               std::chrono::milliseconds timeout = 500ms)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate())
            return true;
        std::this_thread::sleep_for(1ms);
    }
    return predicate();
}

media_sdk::AudioFrame makeAudioFrame(
    std::chrono::microseconds pts,
    std::vector<std::byte> samples = std::vector<std::byte>(128))
{
    return media_sdk::AudioFrame(media_sdk::AudioFrameDesc {
        .sampleFormat = media_sdk::AudioSampleFormat::Float32Interleaved,
        .sampleRate = 48000,
        .channels = 2,
        .pts = pts,
        .samples = samples,
    });
}

std::vector<std::byte> bytesFromFloats(std::vector<float> samples)
{
    std::vector<std::byte> bytes(samples.size() * sizeof(float));
    std::memcpy(bytes.data(), samples.data(), bytes.size());
    return bytes;
}

std::vector<std::byte> bytesFromInt16(std::vector<std::int16_t> samples)
{
    std::vector<std::byte> bytes(samples.size() * sizeof(std::int16_t));
    std::memcpy(bytes.data(), samples.data(), bytes.size());
    return bytes;
}

std::vector<std::byte> bytesFromInt32(std::vector<std::int32_t> samples)
{
    std::vector<std::byte> bytes(samples.size() * sizeof(std::int32_t));
    std::memcpy(bytes.data(), samples.data(), bytes.size());
    return bytes;
}

std::vector<std::byte> bytesFromUInt8(std::vector<std::uint8_t> samples)
{
    std::vector<std::byte> bytes(samples.size());
    std::memcpy(bytes.data(), samples.data(), bytes.size());
    return bytes;
}

std::vector<float> floatsFromBytes(const std::vector<std::byte>& bytes)
{
    std::vector<float> samples(bytes.size() / sizeof(float));
    std::memcpy(samples.data(), bytes.data(), samples.size() * sizeof(float));
    return samples;
}

std::vector<std::int16_t> int16FromBytes(const std::vector<std::byte>& bytes)
{
    std::vector<std::int16_t> samples(bytes.size() / sizeof(std::int16_t));
    std::memcpy(samples.data(), bytes.data(), samples.size() * sizeof(std::int16_t));
    return samples;
}

std::vector<std::int32_t> int32FromBytes(const std::vector<std::byte>& bytes)
{
    std::vector<std::int32_t> samples(bytes.size() / sizeof(std::int32_t));
    std::memcpy(samples.data(), bytes.data(), samples.size() * sizeof(std::int32_t));
    return samples;
}

std::vector<std::uint8_t> uint8FromBytes(const std::vector<std::byte>& bytes)
{
    std::vector<std::uint8_t> samples(bytes.size());
    std::memcpy(samples.data(), bytes.data(), samples.size());
    return samples;
}

media_sdk::VideoFrame makeVideoFrame(
    std::chrono::microseconds pts,
    media_sdk::PixelFormat pixelFormat = media_sdk::PixelFormat::Yuv420P)
{
    media_sdk::NativeHandle nativeHandle;
    if (pixelFormat == media_sdk::PixelFormat::Native)
        nativeHandle.kind = media_sdk::NativeHandleKind::VideoToolboxPixelBuffer;

    return media_sdk::VideoFrame(media_sdk::VideoFrameDesc {
        .width = 1280,
        .height = 720,
        .pixelFormat = pixelFormat,
        .colorRange = media_sdk::ColorRange::Limited,
        .colorSpace = media_sdk::ColorSpace::Bt709,
        .pts = pts,
        .planes = {},
        .nativeHandle = nativeHandle,
    });
}

media_sdk::runtime::RuntimeAudioFrame runtimeAudio(
    media_sdk::runtime::SessionId sessionId,
    media_sdk::runtime::Generation generation,
    std::chrono::microseconds pts)
{
    return {
        .frame = makeAudioFrame(pts),
        .sessionId = sessionId,
        .generation = generation,
    };
}

media_sdk::runtime::RuntimeAudioFrame runtimeAudioWithSamples(
    media_sdk::runtime::SessionId sessionId,
    media_sdk::runtime::Generation generation,
    std::chrono::microseconds pts,
    std::vector<float> samples)
{
    return {
        .frame = makeAudioFrame(pts, bytesFromFloats(std::move(samples))),
        .sessionId = sessionId,
        .generation = generation,
    };
}

media_sdk::runtime::RuntimeAudioFrame runtimeAudioWithBytes(
    media_sdk::runtime::SessionId sessionId,
    media_sdk::runtime::Generation generation,
    std::chrono::microseconds pts,
    std::vector<std::byte> samples)
{
    return {
        .frame = makeAudioFrame(pts, std::move(samples)),
        .sessionId = sessionId,
        .generation = generation,
    };
}

std::vector<std::byte> waitForWrittenBytes(MockAudioOutput& audio, int expectedWrites)
{
    assert(waitUntil([&audio, expectedWrites]() { return audio.writeCount == expectedWrites; }));
    std::lock_guard lock(audio.mutex);
    return audio.lastWrittenBytes;
}

media_sdk::runtime::RuntimeVideoFrame runtimeVideo(
    media_sdk::runtime::SessionId sessionId,
    media_sdk::runtime::Generation generation,
    std::chrono::microseconds pts,
    media_sdk::PixelFormat pixelFormat = media_sdk::PixelFormat::Yuv420P)
{
    return {
        .frame = makeVideoFrame(pts, pixelFormat),
        .sessionId = sessionId,
        .generation = generation,
    };
}

media_sdk::runtime::RuntimeVideoFrame trackedRuntimeVideo(
    media_sdk::runtime::SessionId sessionId,
    media_sdk::runtime::Generation generation,
    std::chrono::microseconds pts,
    std::atomic_int& releaseCount)
{
    auto storage = std::shared_ptr<int>(new int(7), [&releaseCount](int* value) {
        delete value;
        releaseCount.fetch_add(1, std::memory_order_relaxed);
    });
    return {
        .frame = media_sdk::VideoFrame({
            .width = 16,
            .height = 16,
            .pixelFormat = media_sdk::PixelFormat::Yuv420P,
            .pts = pts,
            .storage = std::move(storage),
        }),
        .sessionId = sessionId,
        .generation = generation,
    };
}

media_sdk::runtime::RuntimePlayer makePlayer(MockAudioOutput& audio, MockPresenter& presenter)
{
    return media_sdk::runtime::RuntimePlayer(
        {},
        {
            .audioOutput = &audio,
            .videoPresenter = &presenter,
        });
}

media_sdk::runtime::RuntimePlayer makePlayer(
    MockAudioOutput& audio,
    MockPresenter& presenter,
    media_sdk::runtime::RuntimePlayerConfig config,
    MockRuntimeEvents* events = nullptr)
{
    return media_sdk::runtime::RuntimePlayer(
        config,
        {
            .audioOutput = &audio,
            .videoPresenter = &presenter,
            .events = events,
        });
}

media_sdk::runtime::RuntimePlayer makePlayer(
    MockAudioOutput& audio,
    MockPresenter& presenter,
    MockAudioTempoProcessor& tempo,
    media_sdk::runtime::RuntimePlayerConfig config,
    MockRuntimeEvents* events = nullptr)
{
    return media_sdk::runtime::RuntimePlayer(
        config,
        {
            .audioOutput = &audio,
            .videoPresenter = &presenter,
            .events = events,
            .audioTempoProcessor = &tempo,
        });
}

media_sdk::runtime::RuntimePlayer makePlayer(
    MockAudioOutput& audio,
    MockPresenter& presenter,
    MockRuntimeEvents& events)
{
    return media_sdk::runtime::RuntimePlayer(
        {},
        {
            .audioOutput = &audio,
            .videoPresenter = &presenter,
            .events = &events,
        });
}

void discardFramePushResult(media_sdk::runtime::RuntimeFramePushResult result)
{
    (void)result;
}

void runtimePlayerConfigKeepsLegacyPositionalAudioClockField()
{
    media_sdk::runtime::RuntimePlayerConfig config {
        32,
        8,
        media_sdk::runtime::AudioFormat {},
        media_sdk::runtime::RuntimeAudioControls {},
        media_sdk::runtime::VideoOutputPolicy::PreferNative,
        media_sdk::runtime::RuntimeSyncConfig {},
        false,
    };

    assert(!config.audioClockEnabled);
    assert(config.maxSeekAudioGapFill == 2000ms);
}

void runtimeSyncConfigKeepsLegacyPositionalMaxDropField()
{
    media_sdk::runtime::RuntimeSyncConfig config {
        2ms,
        100ms,
        40ms,
        5,
    };

    assert(config.maxConsecutiveDropsBeforeForceRender == 5);
    assert(config.positionTickInterval == 100ms);
}

void openStartsNewSessionAndResetsQueues()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);

    assert(player.open().ok());
    assert(audio.openCount == 1);
    assert(audio.resumeCount == 1);
    assert(player.timeline().sessionId == 1);
    assert(player.timeline().generation == 1);
    const auto staleBeforeSession = player.enqueueAudio(runtimeAudio(0, 0, 0ms));
    assert(staleBeforeSession.status == media_sdk::runtime::RuntimeFramePushStatus::RejectedGeneration);
    std::this_thread::sleep_for(10ms);
    assert(audio.writeCount == 0);

    const auto firstAudio = player.enqueueAudio(runtimeAudio(1, 1, 10ms));
    assert(firstAudio.status == media_sdk::runtime::RuntimeFramePushStatus::Accepted);
    assert(waitUntil([&audio]() { return audio.writeCount == 1; }));

    assert(player.open().ok());
    assert(audio.resumeCount == 2);
    assert(player.timeline().sessionId == 2);
    assert(player.timeline().generation == 1);
    const auto staleAfterReopen = player.enqueueAudio(runtimeAudio(1, 1, 20ms));
    assert(staleAfterReopen.status == media_sdk::runtime::RuntimeFramePushStatus::RejectedGeneration);
    std::this_thread::sleep_for(10ms);
    assert(audio.writeCount == 1);
    const auto secondAudio = player.enqueueAudio(runtimeAudio(2, 1, 20ms));
    assert(secondAudio.status == media_sdk::runtime::RuntimeFramePushStatus::Accepted);
    assert(waitUntil([&audio]() { return audio.writeCount == 2; }));
}

void openFailsAndClosesAudioWhenResumeFails()
{
    MockAudioOutput audio;
    audio.failResume = true;
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);

    const auto openResult = player.open();

    assert(!openResult.ok());
    assert(audio.openCount == 1);
    assert(audio.resumeCount == 1);
    assert(audio.closeCount == 1);
    assert(player.timeline().sessionId == 0);
    assert(player.timeline().generation == 0);
    assert(presenter.events == nullptr);
}

void audioClockRequiresOutput()
{
    MockPresenter presenter;
    media_sdk::runtime::RuntimePlayer player({}, { .videoPresenter = &presenter });
    const auto result = player.open();
    assert(!result.ok());
    assert(result.error().code == media_sdk::MediaErrorCode::InternalStateError);
    assert(presenter.events == nullptr);
}

void openRejectsInvalidPlaybackRateBeforeOpeningOutputs()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.playbackRate = 3.0;
    auto player = makePlayer(audio, presenter, config);

    const auto result = player.open();
    assert(!result.ok());
    assert(result.error().code == media_sdk::MediaErrorCode::InvalidArgument);
    assert(audio.openCount == 0);
    assert(presenter.clearCount == 0);
}

void openRejectsNonOneAudioRateWithoutTempoProcessor()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.playbackRate = 1.5;
    auto player = makePlayer(audio, presenter, config);

    const auto result = player.open();
    assert(!result.ok());
    assert(result.error().code == media_sdk::MediaErrorCode::UnsupportedFormat);
    assert(audio.openCount == 0);
}

void videoOnlyRateDoesNotRequireTempoProcessor()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.audioClockEnabled = false;
    config.playbackRate = 2.0;
    auto player = makePlayer(audio, presenter, config);

    assert(player.open().ok());
    assert(player.setPlaybackRate(0.75, 100ms).ok());
    assert(player.playbackRate() == 0.75);
    assert(player.timeline().generation == 2);
}

void videoOnlyPlaybackSkipsUnavailableAudioDevice()
{
    MockAudioOutput audio;
    audio.failResume = true;
    audio.failFlush = true;
    MockPresenter presenter;
    MockRuntimeEvents events;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.audioClockEnabled = false;
    auto player = makePlayer(audio, presenter, config, &events);

    assert(player.open().ok());
    assert(player.enqueueAudio(runtimeAudio(1, 1, 0ms)).status
           == media_sdk::runtime::RuntimeFramePushStatus::Closed);
    player.pause();
    player.seek(100ms);
    player.resume();
    assert(player.setPlaybackRate(1.5, 100ms).ok());
    player.notifyPresenterFailure(media_sdk::runtime::PresentStatus::DeviceLost);
    assert(events.fallbackRequestCount == 1);
    const auto timeline = player.timeline();
    player.completeSeek(timeline.sessionId, timeline.generation);
    assert(player.enqueueVideo(runtimeVideo(timeline.sessionId, timeline.generation, 100ms)).status
           == media_sdk::runtime::RuntimeFramePushStatus::Accepted);
    player.enqueueEndOfStream(timeline.sessionId, timeline.generation);
    assert(waitUntil([&events] { return events.eofPresentedCount == 1; }));
    assert(player.diagnostics().videoPresented == 1);
    assert(player.diagnostics().audioQueueHighWatermark == 0);
    const auto ended = player.clock();
    assert(ended.valid && ended.paused);
    assert(player.clock().position == ended.position);
    player.seek(200ms);
    const auto next = player.timeline();
    discardFramePushResult(player.enqueueVideo(runtimeVideo(next.sessionId, next.generation, 200ms)));
    assert(waitUntil([&player] { return player.clock().position > 200ms; }));
    player.stop();

    assert(events.errorCount == 0);
    assert(audio.openCount == 0 && audio.resumeCount == 0 && audio.writeCount == 0);
    assert(audio.pauseCount == 0 && audio.flushCount == 0 && audio.closeCount == 0);
}

void timelineTracksSeekGeneration()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    player.seek(500ms);
    const auto timeline = player.timeline();
    assert(timeline.sessionId == 1);
    assert(timeline.generation == 2);
}

void playbackRateChangeRebuildsRuntimeGeneration()
{
    MockAudioOutput audio;
    audio.setClock(250ms, 1);
    MockPresenter presenter;
    MockAudioTempoProcessor tempo;
    auto player = makePlayer(audio, presenter, tempo, {});
    assert(player.open().ok());

    const auto result = player.setPlaybackRate(1.5, 250ms);

    assert(result.ok());
    assert(player.playbackRate() == 1.5);
    assert(player.timeline().generation == 2);
    assert(audio.flushCount == 1);
    assert(player.diagnostics().playbackRate == 1.5);
    assert(player.diagnostics().playbackRateChangeCount == 1);
    assert(player.enqueueAudio(runtimeAudio(1, 1, 250ms)).status
           == media_sdk::runtime::RuntimeFramePushStatus::RejectedGeneration);
    assert(player.enqueueAudio(runtimeAudio(1, 2, 250ms)).status
           == media_sdk::runtime::RuntimeFramePushStatus::Accepted);
    assert(waitUntil([&audio]() { return audio.writeCount == 1; }));
    assert(tempo.configureCount == 1);
    assert(tempo.configuredRate == 1.5);
    assert(tempo.lastInputGeneration == 2);
    assert(audio.lastWritePlaybackRate == 1.5);
}

void playbackRateChangeValidationLeavesRuntimeTimelineUntouched()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    const auto invalid = player.setPlaybackRate(3.0, 100ms);
    assert(!invalid.ok());
    assert(invalid.error().code == media_sdk::MediaErrorCode::InvalidArgument);
    assert(player.timeline().generation == 1);
    assert(audio.flushCount == 0);

    const auto invalidPosition = player.setPlaybackRate(1.5, -1ms);
    assert(!invalidPosition.ok());
    assert(invalidPosition.error().code == media_sdk::MediaErrorCode::InvalidArgument);
    assert(player.timeline().generation == 1);

    const auto unsupported = player.setPlaybackRate(1.5, 100ms);
    assert(!unsupported.ok());
    assert(unsupported.error().code == media_sdk::MediaErrorCode::UnsupportedFormat);
    assert(player.timeline().generation == 1);
    assert(player.playbackRate() == 1.0);
    assert(audio.flushCount == 0);
}

void pausedPlaybackRateChangeKeepsRuntimePaused()
{
    MockAudioOutput audio;
    audio.setClock(400ms, 1);
    MockPresenter presenter;
    MockAudioTempoProcessor tempo;
    auto player = makePlayer(audio, presenter, tempo, {});
    assert(player.open().ok());
    player.pause();

    assert(player.setPlaybackRate(0.75, 400ms).ok());

    const auto clock = player.clock();
    assert(clock.valid);
    assert(clock.generation == 2);
    assert(clock.position == 400ms);
    assert(clock.paused);
    assert(audio.resumeCount == 1);
}

void seekKeepsLastPresentedFrameUntilTargetFrameArrives()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));

    player.seek(500ms);
    assert(presenter.clearCount == 0);
    assert(presenter.presentCount == 1);

    audio.setClock(500ms, 2);
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 500ms)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 2; }));
    assert(presenter.clearCount == 0);
}

void seekClockIsAnchoredBeforeFirstAudioArrives()
{
    MockAudioOutput audio;
    audio.clockFromWrites = true;
    audio.resetClockToZeroOnFlush = true;
    audio.setClock(1500ms, 1);
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    player.seek(4763ms);

    const auto clock = player.clock();
    assert(clock.valid);
    assert(clock.generation == 2);
    assert(clock.position == 4763ms);
    assert(audio.writeCount == 0);
}

void seekAudioGapDoesNotExposeFirstAudioPtsAsImmediateClock()
{
    MockAudioOutput audio;
    audio.clockFromWrites = true;
    audio.resetClockToZeroOnFlush = true;
    audio.setClock(1500ms, 1);
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    player.seek(4763ms);
    assert(player.timeline().generation == 2);

    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 2, 6035ms)));
    assert(waitUntil([&audio]() { return audio.writeCount >= 1; }));

    const auto clock = player.clock();
    assert(clock.valid);
    assert(clock.generation == 2);
    assert(clock.position < 6035ms);
    assert(clock.position >= 4763ms);
    assert(waitUntil([&audio]() { return audio.lastWritePtsSnapshot() == 6035ms; }));
    assert(audio.writeCount > 1);
    assert(audio.firstWritePtsSnapshot() == 4763ms);
}

void pausedSeekAudioGapPreservesTargetAudioUntilResume()
{
    MockAudioOutput audio;
    audio.clockFromWrites = true;
    audio.resetClockToZeroOnFlush = true;
    audio.setClock(1500ms, 1);
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    player.pause();
    player.seek(4763ms);
    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 2, 6035ms)));
    std::this_thread::sleep_for(20ms);
    assert(audio.writeCount == 0);

    player.resume();

    assert(waitUntil([&audio]() { return audio.lastWritePtsSnapshot() == 6035ms; }));
    assert(audio.writeCount > 1);
    assert(audio.firstWritePtsSnapshot() == 4763ms);
}

void largeSeekAudioGapUsesSyntheticClockUntilAudioStarts()
{
    MockAudioOutput audio;
    audio.clockFromWrites = true;
    audio.resetClockToZeroOnFlush = true;
    audio.setClock(1500ms, 1);
    MockPresenter presenter;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.maxSeekAudioGapFill = 10ms;
    auto player = makePlayer(audio, presenter, config);
    assert(player.open().ok());

    player.seek(100ms);
    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 2, 300ms)));

    assert(waitUntil([&player]() {
        const auto clock = player.clock();
        return clock.valid && clock.generation == 2 && clock.position >= 100ms && clock.position < 300ms;
    }, 100ms));
    std::this_thread::sleep_for(40ms);
    assert(audio.writeCount == 0);

    assert(waitUntil([&audio]() { return audio.lastWritePtsSnapshot() == 300ms; }));
    assert(audio.writeCount == 1);
}

void failedResumeKeepsSeekGapClockPaused()
{
    MockAudioOutput audio;
    audio.clockFromWrites = true;
    audio.resetClockToZeroOnFlush = true;
    audio.setClock(1500ms, 1);
    MockPresenter presenter;
    MockRuntimeEvents events;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.maxSeekAudioGapFill = 10ms;
    auto player = makePlayer(audio, presenter, config, &events);
    assert(player.open().ok());

    player.pause();
    player.seek(100ms);
    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 2, 300ms)));
    assert(waitUntil([&player]() {
        const auto clock = player.clock();
        return clock.valid && clock.generation == 2 && clock.position == 100ms;
    }));

    audio.failResume = true;
    player.resume();
    std::this_thread::sleep_for(40ms);

    const auto clock = player.clock();
    assert(clock.valid);
    assert(clock.generation == 2);
    assert(clock.position == 100ms);
    assert(clock.paused);
    assert(audio.writeCount == 0);
    assert(events.errorCount == 1);
    assert(events.lastError.message == "audio resume failed");
}

void supersededResumeDoesNotAffectTheNextGeneration()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());
    player.pause();

    audio.onResume = [&player]() { player.seek(500ms); };
    player.resume();
    assert(player.timeline().generation == 2);
    assert(player.clock().paused);

    audio.failResume = true;
    player.resume();
    assert(player.timeline().generation == 3);
    assert(player.clock().paused);
    assert(events.errorCount == 0);

    audio.onResume = {};
    audio.failResume = false;
    player.notifyPresenterFailure(media_sdk::runtime::PresentStatus::DeviceLost);
    player.completeSeek(1, 4);
    assert(player.clock().paused);
    assert(audio.resumeCount == 3);
}

void audioFramesAreWrittenToInjectedAudioOutput()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    const auto audioResult = player.enqueueAudio(runtimeAudio(1, 1, 42ms));
    assert(audioResult.status == media_sdk::runtime::RuntimeFramePushStatus::Accepted);
    assert(waitUntil([&audio]() { return audio.writeCount == 1; }));
    assert(audio.writtenBytes == 128);
    assert(audio.lastWritePtsSnapshot() == 42ms);
    assert(audio.lastWriteGeneration == 1);
    assert(player.diagnostics().audioQueued == 1);
    assert(player.diagnostics().audioQueueHighWatermark >= 1);
    assert(player.diagnostics().audioBackpressureCount == 0);
    assert(waitUntil([&player]() { return player.diagnostics().audioWritten == 1; }));
}

void audioWritesCarryConfiguredPlaybackRate()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    MockAudioTempoProcessor tempo;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.playbackRate = 1.25;
    auto player = makePlayer(audio, presenter, tempo, config);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 1, 42ms)));
    assert(waitUntil([&audio]() { return audio.writeCount == 1; }));
    assert(audio.lastWritePlaybackRate == 1.25);
    assert(tempo.configureCount == 1);
    assert(tempo.processCount == 1);
    assert(player.diagnostics().playbackRate == 1.25);
}

void tempoProcessorSupportsZeroAndMultipleOutputBuffers()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    MockAudioTempoProcessor tempo;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.playbackRate = 1.5;
    auto player = makePlayer(audio, presenter, tempo, config);
    assert(player.open().ok());

    tempo.mode = MockAudioTempoProcessor::ProcessMode::NoOutput;
    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 1, 10ms)));
    assert(waitUntil([&tempo]() { return tempo.processCount == 1; }));
    assert(audio.writeCount == 0);

    tempo.mode = MockAudioTempoProcessor::ProcessMode::SplitOutput;
    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 1, 20ms)));
    assert(waitUntil([&audio]() { return audio.writeCount == 2; }));
    assert(waitUntil([&player]() { return player.diagnostics().audioWritten == 2; }));
    const auto diagnostics = player.diagnostics();
    assert(diagnostics.audioTempoInputSamples == 32);
    assert(diagnostics.audioTempoOutputSamples == 16);
    assert(diagnostics.audioWritten == 2);
}

void emptyTempoOutputKeepsSeekClockThroughEof()
{
    MockAudioOutput audio;
    audio.resetClockToZeroOnFlush = true;
    MockPresenter presenter;
    MockAudioTempoProcessor tempo;
    tempo.mode = MockAudioTempoProcessor::ProcessMode::NoOutput;
    MockRuntimeEvents events;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.playbackRate = 1.5;
    auto player = makePlayer(audio, presenter, tempo, config, &events);
    assert(player.open().ok());

    player.seek(20000ms);
    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 2, 20000ms)));
    assert(waitUntil([&tempo] { return tempo.processCount == 1; }));
    assert(player.clock().position == 20000ms);
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 19960ms)));
    player.enqueueEndOfStream(1, 2);
    assert(waitUntil([&events] { return events.eofPresentedCount == 1; }));
    assert(presenter.presentCount == 1 && presenter.timing().pts == 19960ms);
    assert(audio.writeCount == 0 && tempo.drainCount == 1);
    assert(player.clock().position == 20000ms);
}

void stalledAudioDoesNotBlockDecoder(double rate)
{
    MockAudioOutput audio;
    MockPresenter presenter;
    presenter.nextStatus = media_sdk::runtime::PresentStatus::Presented;
    MockAudioTempoProcessor tempo;
    tempo.mode = MockAudioTempoProcessor::ProcessMode::NoOutput;
    MockRuntimeEvents events;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.playbackRate = rate;
    config.videoQueueCapacity = 1;
    auto player = makePlayer(audio, presenter, tempo, config, &events);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 1, 0ms)));
    assert(waitUntil([&] { return rate == 1.0 ? audio.writeCount == 1 : tempo.processCount == 1; }));
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 10ms)));
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 180ms)));
    // A full queue alone must not make the scheduler present a future frame.
    assert(waitUntil([&player] { return player.diagnostics().videoWaited >= 2; }));
    assert(presenter.presentCount == 0);

    auto producer = std::async(std::launch::async, [&player] {
        return player.enqueueVideo(runtimeVideo(1, 1, 210ms)).status;
    });
    assert(producer.wait_for(500ms) == std::future_status::ready);
    assert(producer.get() == media_sdk::runtime::RuntimeFramePushStatus::Backpressured);
    assert(presenter.presentCount == 1 && presenter.timing().pts == 10ms);
    // The remaining video must advance at the selected rate until audio resumes.
    assert(waitUntil([&player] { return player.clock().position >= 30ms; }));

    tempo.mode = MockAudioTempoProcessor::ProcessMode::PassThrough;
    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 1, 0ms)));
    assert(waitUntil([&player] { return player.diagnostics().audioWritten > 0
                                      && player.clock().position == 0ms; }));
    audio.setClock(180ms, 1);
    player.enqueueEndOfStream(1, 1);
    assert(waitUntil([&events] { return events.eofPresentedCount == 1; }));
    assert(presenter.presentCount == 3 && presenter.timing().pts == 210ms);
}

void videoPastDrainedAudioStillReachesEof()
{
    MockAudioOutput audio;
    audio.resetClockToZeroOnFlush = true;
    MockPresenter presenter;
    presenter.nextStatus = media_sdk::runtime::PresentStatus::Presented;
    MockAudioTempoProcessor tempo;
    tempo.mode = MockAudioTempoProcessor::ProcessMode::NoOutput;
    MockRuntimeEvents events;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.playbackRate = 1.5;
    auto player = makePlayer(audio, presenter, tempo, config, &events);
    assert(player.open().ok());

    player.seek(306ms);
    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 2, 306ms)));
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 310ms)));
    assert(waitUntil([&player] { return player.diagnostics().videoWaited > 0; }));
    assert(presenter.presentCount == 0);
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 430ms)));
    player.enqueueEndOfStream(1, 2);
    assert(waitUntil([&events] { return events.eofPresentedCount == 1; }));
    assert(presenter.presentCount == 2 && presenter.timing().pts == 430ms);
    assert(player.clock().position >= 425ms);
    assert(audio.writeCount == 0 && tempo.drainCount == 1);
}

void stalePreviewFailureCannotReplaceNewSeek()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());
    player.seek(1280ms);
    player.pause();
    presenter.nextStatus = media_sdk::runtime::PresentStatus::DeviceLost;
    presenter.onPresent = [&] {
        if (presenter.presentCount != 1)
            return;
        // A new seek overtakes the old present() call before it reports failure.
        player.seek(500ms);
        presenter.nextStatus = media_sdk::runtime::PresentStatus::Presented;
        discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 3, 510ms)));
    };
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 1240ms)));
    assert(waitUntil([&] { return events.fallbackRequestCount || presenter.presentCount == 2; }));
    assert(events.fallbackRequestCount == 0 && player.timeline().generation == 3);
    assert(presenter.timing().pts == 510ms && player.clock().paused);
}

void pausedPreviewFallbackRetainsSeekPositionWithoutTempoOutput()
{
    MockAudioOutput audio;
    audio.resetClockToZeroOnFlush = true;
    MockPresenter presenter;
    presenter.nextStatus = media_sdk::runtime::PresentStatus::DeviceLost;
    MockAudioTempoProcessor tempo;
    tempo.mode = MockAudioTempoProcessor::ProcessMode::NoOutput;
    MockRuntimeEvents events;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.playbackRate = 1.5;
    auto player = makePlayer(audio, presenter, tempo, config, &events);
    assert(player.open().ok());
    player.seek(1280ms);
    player.pause();
    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 2, 1280ms)));
    assert(waitUntil([&tempo] { return tempo.processCount == 1; }));
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 1240ms)));
    assert(waitUntil([&events] { return events.fallbackRequestCount == 1; }));
    assert(events.lastAction.resumePosition == 1280ms);
    player.completeSeek(1, 3);
    assert(player.clock().paused && player.clock().position == 1280ms);
}

void slowVideoSeekTailIsNotDroppedAsLate()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());
    player.seek(6400ms);
    audio.setClock(6400ms, 2);
    // At 5 fps the only remaining frame covers [6200, 6400) ms.
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 6200ms)));
    player.enqueueEndOfStream(1, 2);
    assert(waitUntil([&events] { return events.eofPresentedCount == 1; }));
    assert(presenter.presentCount == 1 && presenter.timing().pts == 6200ms);
    assert(player.diagnostics().videoDroppedLate == 0);
}

void tempoFailureCancelsPendingSeekPreview()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    MockAudioTempoProcessor tempo;
    tempo.mode = MockAudioTempoProcessor::ProcessMode::Fail;
    MockRuntimeEvents events;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.playbackRate = 1.5;
    auto player = makePlayer(audio, presenter, tempo, config, &events);
    assert(player.open().ok());
    player.seek(500ms);
    audio.setClock(500ms, 2);
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 900ms)));
    assert(waitUntil([&player] { return player.diagnostics().videoWaited > 0; }));

    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 2, 500ms)));
    assert(waitUntil([&events] { return events.errorCount == 1; }));
    assert(player.clock().paused);
    assert(!waitUntil([&presenter] { return presenter.presentCount > 0; }, 50ms));
    assert(player.enqueueVideo(runtimeVideo(1, 2, 940ms)).status
           == media_sdk::runtime::RuntimeFramePushStatus::Cancelled);
}

void tempoFailurePausesUntilSeekRebuildsGeneration()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    MockAudioTempoProcessor tempo;
    MockRuntimeEvents events;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.playbackRate = 1.5;
    auto player = makePlayer(audio, presenter, tempo, config, &events);
    assert(player.open().ok());

    tempo.mode = MockAudioTempoProcessor::ProcessMode::Fail;
    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 1, 10ms)));
    assert(waitUntil([&events]() { return events.errorCount == 1; }));
    assert(audio.pauseCount == 1);
    assert(player.diagnostics().audioTempoFailureCount == 1);

    const auto resumeCount = audio.resumeCount.load();
    player.resume();
    assert(audio.resumeCount == resumeCount);

    tempo.mode = MockAudioTempoProcessor::ProcessMode::PassThrough;
    player.seek(100ms);
    player.resume();
    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 2, 100ms)));
    assert(waitUntil([&audio]() { return audio.writeCount == 1; }));
    assert(tempo.lastInputGeneration == 2);
    assert(tempo.configureCount == 2);
    assert(player.diagnostics().audioTempoResetCount == 1);
}

void seekGapSilenceUsesPlaybackDuration()
{
    MockAudioOutput audio;
    audio.clockFromWrites = true;
    audio.resetClockToZeroOnFlush = true;
    MockPresenter presenter;
    MockAudioTempoProcessor tempo;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.playbackRate = 2.0;
    auto player = makePlayer(audio, presenter, tempo, config);
    assert(player.open().ok());

    player.seek(100ms);
    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 2, 120ms)));
    assert(waitUntil([&audio]() { return audio.writeCount == 2; }));

    std::lock_guard lock(audio.mutex);
    assert(audio.writePts.size() == 2);
    assert(audio.writePts.front() == 100ms);
    assert(audio.writeSizes.front() == 480 * 2 * sizeof(float));
    assert(audio.writePts.back() == 120ms);
}

void audioControlsApplyGainAndMuteBeforeAudioWrite()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    player.setAudioControls({
        .volume = 0.5f,
        .muted = false,
    });
    const auto gainResult = player.enqueueAudio(
        runtimeAudioWithSamples(1, 1, 42ms, { 1.0f, -0.5f, 0.25f, -1.0f }));
    assert(gainResult.status == media_sdk::runtime::RuntimeFramePushStatus::Accepted);
    assert(waitUntil([&audio]() { return audio.writeCount == 1; }));
    const auto gained = floatsFromBytes(audio.lastWrittenBytes);
    assert(gained.size() == 4);
    assert(gained[0] == 0.5f);
    assert(gained[1] == -0.25f);
    assert(gained[2] == 0.125f);
    assert(gained[3] == -0.5f);

    player.setAudioControls({
        .volume = 1.0f,
        .muted = true,
    });
    const auto muteResult = player.enqueueAudio(
        runtimeAudioWithSamples(1, 1, 84ms, { 1.0f, -0.5f, 0.25f, -1.0f }));
    assert(muteResult.status == media_sdk::runtime::RuntimeFramePushStatus::Accepted);
    assert(waitUntil([&audio]() { return audio.writeCount == 2; }));
    const auto muted = floatsFromBytes(audio.lastWrittenBytes);
    assert(muted.size() == 4);
    for (float sample : muted)
        assert(sample == 0.0f);
}

void audioControlsApplyGainForInt16Audio()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.audioFormat.sampleFormat = media_sdk::runtime::AudioSampleFormat::Int16;
    auto player = makePlayer(audio, presenter, config);
    assert(player.open().ok());

    player.setAudioControls({
        .volume = 0.5f,
        .muted = false,
    });
    const auto result = player.enqueueAudio(
        runtimeAudioWithBytes(1, 1, 42ms, bytesFromInt16({ 12000, -12000, 3000, -3000 })));
    assert(result.status == media_sdk::runtime::RuntimeFramePushStatus::Accepted);

    const auto samples = int16FromBytes(waitForWrittenBytes(audio, 1));
    assert(samples.size() == 4);
    assert(samples[0] == 6000);
    assert(samples[1] == -6000);
    assert(samples[2] == 1500);
    assert(samples[3] == -1500);
}

void audioControlsApplyGainForInt32Audio()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.audioFormat.sampleFormat = media_sdk::runtime::AudioSampleFormat::Int32;
    auto player = makePlayer(audio, presenter, config);
    assert(player.open().ok());

    player.setAudioControls({
        .volume = 0.5f,
        .muted = false,
    });
    const auto result = player.enqueueAudio(
        runtimeAudioWithBytes(1, 1, 42ms, bytesFromInt32({ 120000, -120000, 3000, -3000 })));
    assert(result.status == media_sdk::runtime::RuntimeFramePushStatus::Accepted);

    const auto samples = int32FromBytes(waitForWrittenBytes(audio, 1));
    assert(samples.size() == 4);
    assert(samples[0] == 60000);
    assert(samples[1] == -60000);
    assert(samples[2] == 1500);
    assert(samples[3] == -1500);
}

void audioControlsApplyGainForUInt8Audio()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.audioFormat.sampleFormat = media_sdk::runtime::AudioSampleFormat::UInt8;
    auto player = makePlayer(audio, presenter, config);
    assert(player.open().ok());

    player.setAudioControls({
        .volume = 0.5f,
        .muted = false,
    });
    const auto result = player.enqueueAudio(
        runtimeAudioWithBytes(1, 1, 42ms, bytesFromUInt8({ 228, 28, 128 })));
    assert(result.status == media_sdk::runtime::RuntimeFramePushStatus::Accepted);

    const auto samples = uint8FromBytes(waitForWrittenBytes(audio, 1));
    assert(samples.size() == 3);
    assert(samples[0] == 178);
    assert(samples[1] == 78);
    assert(samples[2] == 128);
}

void audioControlsMuteUsesFormatSilence()
{
    {
        MockAudioOutput audio;
        MockPresenter presenter;
        media_sdk::runtime::RuntimePlayerConfig config;
        config.audioFormat.sampleFormat = media_sdk::runtime::AudioSampleFormat::Int16;
        auto player = makePlayer(audio, presenter, config);
        assert(player.open().ok());

        player.setAudioControls({
            .volume = 1.0f,
            .muted = true,
        });
        const auto result = player.enqueueAudio(
            runtimeAudioWithBytes(1, 1, 42ms, bytesFromInt16({ 12000, -12000 })));
        assert(result.status == media_sdk::runtime::RuntimeFramePushStatus::Accepted);

        const auto samples = int16FromBytes(waitForWrittenBytes(audio, 1));
        assert(samples.size() == 2);
        assert(samples[0] == 0);
        assert(samples[1] == 0);
    }

    {
        MockAudioOutput audio;
        MockPresenter presenter;
        media_sdk::runtime::RuntimePlayerConfig config;
        config.audioFormat.sampleFormat = media_sdk::runtime::AudioSampleFormat::UInt8;
        auto player = makePlayer(audio, presenter, config);
        assert(player.open().ok());

        player.setAudioControls({
            .volume = 1.0f,
            .muted = true,
        });
        const auto result = player.enqueueAudio(
            runtimeAudioWithBytes(1, 1, 42ms, bytesFromUInt8({ 228, 28, 128 })));
        assert(result.status == media_sdk::runtime::RuntimeFramePushStatus::Accepted);

        const auto samples = uint8FromBytes(waitForWrittenBytes(audio, 1));
        assert(samples.size() == 3);
        for (auto sample : samples)
            assert(sample == 128);
    }
}

void audioQueueBackpressureIsReportedInDiagnostics()
{
    MockAudioOutput audio;
    audio.blockAudioWrites();
    MockPresenter presenter;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.audioQueueCapacity = 1;
    auto player = makePlayer(audio, presenter, config);
    assert(player.open().ok());

    const auto first = player.enqueueAudio(runtimeAudio(1, 1, 10ms));
    assert(first.status == media_sdk::runtime::RuntimeFramePushStatus::Accepted);
    assert(audio.waitForBlockedWrite());

    const auto second = player.enqueueAudio(runtimeAudio(1, 1, 20ms));
    assert(second.status == media_sdk::runtime::RuntimeFramePushStatus::Accepted);

    auto future = std::async(std::launch::async, [&player]() {
        return player.enqueueAudio(runtimeAudio(1, 1, 30ms));
    });
    std::this_thread::sleep_for(20ms);
    assert(future.wait_for(0ms) == std::future_status::timeout);

    audio.releaseAudioWrites();
    assert(future.wait_for(500ms) == std::future_status::ready);
    const auto third = future.get();
    assert(third.status == media_sdk::runtime::RuntimeFramePushStatus::Backpressured);
    assert(third.waitTime > 0us);
    assert(waitUntil([&audio]() { return audio.writeCount >= 3; }));

    const auto diagnostics = player.diagnostics();
    assert(diagnostics.audioBackpressureCount >= 1);
    assert(diagnostics.decodeFramePushWaitUs > 0);
    assert(diagnostics.audioQueueHighWatermark >= 1);
}

void videoFramesAreScheduledAgainstAudioClock()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    const auto staleVideoResult = player.enqueueVideo(runtimeVideo(1, 99, 101ms));
    assert(staleVideoResult.status == media_sdk::runtime::RuntimeFramePushStatus::RejectedGeneration);
    std::this_thread::sleep_for(10ms);
    assert(presenter.presentCount == 0);

    const auto videoResult = player.enqueueVideo(runtimeVideo(1, 1, 101ms));
    assert(videoResult.status == media_sdk::runtime::RuntimeFramePushStatus::Accepted);
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));
    assert(presenter.timing().clock == 100ms);

    audio.setClock(250ms, 1);
    const auto lateVideoResult = player.enqueueVideo(runtimeVideo(1, 1, 1ms));
    assert(lateVideoResult.status == media_sdk::runtime::RuntimeFramePushStatus::Accepted);
    std::this_thread::sleep_for(10ms);
    assert(presenter.presentCount == 1);
    assert(player.diagnostics().videoQueued == 2);
    assert(player.diagnostics().videoQueueHighWatermark >= 1);
    assert(player.diagnostics().videoBackpressureCount == 0);
    assert(player.diagnostics().videoDroppedLate == 1);
}

void videoWaitDecisionDelaysAndEventuallyPresentsSameFrame()
{
    MockAudioOutput audio;
    audio.setClock(0ms, 1);
    MockPresenter presenter;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.syncConfig.submitLeadTime = 0us;
    config.syncConfig.maxScheduledWait = 5ms;
    auto player = makePlayer(audio, presenter, config);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 5ms)));
    std::this_thread::sleep_for(2ms);
    assert(presenter.presentCount == 0);

    audio.setClock(5ms, 1);
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));
    assert(player.diagnostics().videoWaited >= 1);
    assert(waitUntil([&player]() { return player.diagnostics().videoPresented == 1; }));
}

void videoOnlyPlaybackUsesMonotonicClockWhenAudioClockIsDisabled()
{
    MockAudioOutput audio;
    audio.setClock(0ms, 1);
    MockPresenter presenter;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.audioClockEnabled = false;
    config.syncConfig.submitLeadTime = 0us;
    config.syncConfig.maxScheduledWait = 2ms;
    auto player = makePlayer(audio, presenter, config);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 5ms)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }, 100ms));
}

void pausedVideoOnlySeekAnchorsClockAtPreview()
{
    MockPresenter presenter;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.audioClockEnabled = false;
    media_sdk::runtime::RuntimePlayer player(config, { .videoPresenter = &presenter });
    assert(player.open().ok());
    player.pause();
    player.seek(510ms);
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 520ms)));
    assert(waitUntil([&player] { return player.diagnostics().videoPresented == 1; }));
    const auto clock = player.clock();
    assert(clock.valid && clock.paused && clock.generation == 2);
    assert(clock.position == 520ms);
    player.resume();
    assert(waitUntil([&player] { return player.clock().position > 520ms; }));
}

void runtimeClockTickerEmitsEffectivePlaybackClock()
{
    MockAudioOutput audio;
    audio.setClock(22766ms, 1);
    MockPresenter presenter;
    MockRuntimeEvents events;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.syncConfig.positionTickInterval = 10ms;
    media_sdk::runtime::RuntimePlayer player(
        config,
        {
            .audioOutput = &audio,
            .videoPresenter = &presenter,
            .events = &events,
        });
    assert(player.open().ok());

    assert(waitUntil([&events]() { return events.clockTickCount > 0; }, 200ms));
    std::lock_guard lock(events.mutex);
    assert(events.lastClockTickTimeline.sessionId == 1);
    assert(events.lastClockTickTimeline.generation == 1);
    assert(events.lastClockTick.valid);
    assert(events.lastClockTick.generation == 1);
    assert(events.lastClockTick.position == 22766ms);
}

void runtimeClockTickerPublishesVideoOnlyClockWithoutReusingAudioClock()
{
    MockAudioOutput audio;
    audio.setClock(22766ms, 1);
    MockPresenter presenter;
    MockRuntimeEvents events;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.audioClockEnabled = false;
    config.syncConfig.positionTickInterval = 5ms;
    media_sdk::runtime::RuntimePlayer player(
        config,
        {
            .audioOutput = &audio,
            .videoPresenter = &presenter,
            .events = &events,
        });
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));
    assert(waitUntil([&events]() { return events.clockTickCount > 0; }, 200ms));

    std::lock_guard lock(events.mutex);
    assert(events.lastClockTick.valid);
    assert(events.lastClockTick.generation == 1);
    assert(events.lastClockTick.position >= 100ms);
    assert(events.lastClockTick.position < 1s);
}

void runtimeClockTickerAllowsStopFromClockCallback()
{
    MockAudioOutput audio;
    audio.setClock(22766ms, 1);
    MockPresenter presenter;
    MockRuntimeEvents events;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.syncConfig.positionTickInterval = 5ms;
    std::promise<void> stopped;
    auto stoppedFuture = stopped.get_future();
    media_sdk::runtime::RuntimePlayer* playerPtr = nullptr;
    events.clockTickCallback = [&playerPtr, &stopped]() {
        playerPtr->stop();
        stopped.set_value();
    };
    media_sdk::runtime::RuntimePlayer player(
        config,
        {
            .audioOutput = &audio,
            .videoPresenter = &presenter,
            .events = &events,
        });
    playerPtr = &player;
    assert(player.open().ok());

    assert(stoppedFuture.wait_for(500ms) == std::future_status::ready);
    assert(player.timeline().sessionId == 0);
    assert(audio.closeCount == 1);
}

void presenterBackpressureWaitsForCompletionBeforeSubmittingNextFrame()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    presenter.maxPendingFrames = 1;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));
    const auto firstPresentId = presenter.lastId();

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 101ms)));
    std::this_thread::sleep_for(20ms);
    assert(presenter.presentCount == 1);

    presenter.complete(firstPresentId, media_sdk::runtime::PresentStatus::Presented);
    assert(waitUntil([&presenter]() { return presenter.presentCount == 2; }));
}

void skippedPresentConsumesFrameWithoutBackpressuringNextFrame()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    presenter.maxPendingFrames = 1;
    presenter.nextStatus = media_sdk::runtime::PresentStatus::Skipped;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 101ms)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 2; }));

    // The runtime records the result only after present() returns.
    assert(waitUntil([&player]() { return player.diagnostics().videoPresented == 2; }));
    assert(player.diagnostics().nativeFallbacks == 0);
}

void pauseWhileWaitingForPresenterKeepsSecondFrameQueued()
{
    MockAudioOutput audio;
    audio.setClock(500ms, 1);
    MockPresenter presenter;
    presenter.maxPendingFrames = 1;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.videoQueueCapacity = 1;
    auto player = makePlayer(audio, presenter, config);
    assert(player.open().ok());
    player.seek(500ms);
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 500ms)));
    assert(waitUntil([&player] { return player.diagnostics().videoPresented == 1; }));
    const auto firstId = presenter.lastId();
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 501ms)));
    // A one-frame queue cannot accept the third frame until the worker takes the second.
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 502ms)));
    player.pause();
    presenter.complete(firstId, media_sdk::runtime::PresentStatus::Presented);
    assert(!waitUntil([&presenter] { return presenter.presentCount > 1; }, 30ms));
    player.resume();
    assert(waitUntil([&presenter] { return presenter.presentCount == 2; }));
    assert(presenter.timing().pts == 501ms);
}

void earlyPresenterCompletionBeforeTrackDoesNotDeadlockBackpressure()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    presenter.maxPendingFrames = 1;
    presenter.completeDuringPresent = true;
    presenter.completeDuringPresentStatus = media_sdk::runtime::PresentStatus::Skipped;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 101ms)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 2; }));

    // The runtime records the result only after present() returns.
    assert(waitUntil([&player]() { return player.diagnostics().videoPresented == 2; }));
    assert(player.diagnostics().nativeFallbacks == 0);
}

void earlyPresenterFailureBeforeTrackStillRequestsFallback()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    presenter.completeDuringPresent = true;
    presenter.completeDuringPresentStatus = media_sdk::runtime::PresentStatus::DeviceLost;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms, media_sdk::PixelFormat::Native)));

    assert(waitUntil([&events]() { return events.fallbackRequestCount == 1; }));
    assert(player.diagnostics().nativeFallbacks == 1);
}

void presenterBackpressureSeekCancelsWaitingOldGenerationFrame()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    presenter.maxPendingFrames = 1;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));
    const auto firstPresentId = presenter.lastId();

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 101ms)));
    std::this_thread::sleep_for(20ms);
    assert(presenter.presentCount == 1);

    player.seek(500ms);
    presenter.complete(firstPresentId, media_sdk::runtime::PresentStatus::Presented);
    std::this_thread::sleep_for(20ms);
    assert(presenter.presentCount == 1);

    audio.setClock(500ms, 2);
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 500ms)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 2; }));
}

void eofCompletesOnlyAfterAudioAndVideoDrain()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 1, 10ms)));
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms)));
    assert(waitUntil([&audio]() { return audio.writeCount == 1; }));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));
    player.enqueueEndOfStream(1, 1);
    assert(waitUntil([&player]() { return player.diagnostics().eofPresented == 1; }));
    player.enqueueEndOfStream(1, 1);
    std::this_thread::sleep_for(10ms);

    const auto diagnostics = player.diagnostics();
    assert(diagnostics.audioWritten == 1);
    assert(diagnostics.videoPresented == 1);
    assert(diagnostics.eofAccepted == 2);
    assert(diagnostics.eofPresented == 1);
    assert(events.eofPresentedCount == 1);
    {
        std::lock_guard lock(events.mutex);
        assert(events.lastEofTimeline.sessionId == 1);
        assert(events.lastEofTimeline.generation == 1);
    }
}

void lostDeviceDuringDrainDoesNotCompleteEof()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());
    audio.setQueuedDuration(20ms);
    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 1, 10ms)));
    player.enqueueEndOfStream(1, 1);
    assert(waitUntil([&audio] { return audio.writeCount == 1; }));
    {
        std::lock_guard lock(audio.mutex);
        audio.snapshot = {};
    }
    assert(waitUntil([&events] { return events.errorCount == 1; }));
    assert(player.diagnostics().audioTempoFailureCount == 0);
    player.stop();
    assert(events.eofPresentedCount == 0);
}

void tempoEofDrainsFilterAndWaitsForAudioDeviceQueue()
{
    MockAudioOutput audio;
    audio.setClock(10ms, 1);
    MockPresenter presenter;
    MockAudioTempoProcessor tempo;
    MockRuntimeEvents events;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.playbackRate = 1.5;
    tempo.mode = MockAudioTempoProcessor::ProcessMode::NoOutput;
    tempo.drainBytes = std::vector<std::byte>(128);
    tempo.drainPts = 10ms;
    auto player = makePlayer(audio, presenter, tempo, config, &events);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 1, 10ms)));
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 10ms)));
    assert(waitUntil([&tempo]() { return tempo.processCount == 1; }));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));

    audio.setQueuedDuration(20ms);
    player.enqueueEndOfStream(1, 1);
    assert(waitUntil([&tempo]() { return tempo.drainCount == 1; }));
    assert(waitUntil([&audio]() { return audio.writeCount == 1; }));
    std::this_thread::sleep_for(10ms);
    assert(events.eofPresentedCount == 0);

    audio.setQueuedDuration(0ms);
    assert(waitUntil([&events]() { return events.eofPresentedCount == 1; }));
    const auto diagnostics = player.diagnostics();
    assert(diagnostics.audioTempoDrainCount == 1);
    assert(diagnostics.audioTempoOutputSamples == 16);
}

void tempoDrainFailureReportsErrorWithoutCompletingEof()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    MockAudioTempoProcessor tempo;
    MockRuntimeEvents events;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.playbackRate = 1.5;
    tempo.failDrain = true;
    auto player = makePlayer(audio, presenter, tempo, config, &events);
    assert(player.open().ok());

    player.enqueueEndOfStream(1, 1);
    assert(waitUntil([&events]() { return events.errorCount == 1; }));
    assert(events.eofPresentedCount == 0);
    assert(player.diagnostics().audioTempoFailureCount == 1);
}

void eofBackpressureIsReportedInDiagnostics()
{
    MockAudioOutput audio;
    audio.blockAudioWrites();
    MockPresenter presenter;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.audioQueueCapacity = 1;
    auto player = makePlayer(audio, presenter, config);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 1, 10ms)));
    assert(audio.waitForBlockedWrite());
    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 1, 20ms)));

    auto future = std::async(std::launch::async, [&player]() {
        player.enqueueEndOfStream(1, 1);
    });
    std::this_thread::sleep_for(20ms);
    assert(future.wait_for(0ms) == std::future_status::timeout);

    audio.releaseAudioWrites();
    assert(future.wait_for(500ms) == std::future_status::ready);

    const auto diagnostics = player.diagnostics();
    assert(diagnostics.eofAccepted == 1);
    assert(diagnostics.audioBackpressureCount >= 1);
    assert(diagnostics.decodeFramePushWaitUs > 0);
}

void seekInvalidatesOldGenerationFramesAndCompletions()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms, media_sdk::PixelFormat::Native)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));
    const auto oldPresentId = presenter.lastId();

    player.seek(500ms);
    presenter.complete(oldPresentId, media_sdk::runtime::PresentStatus::DeviceLost);
    assert(player.diagnostics().nativeFallbacks == 0);

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 500ms)));
    assert(presenter.presentCount == 1);

    audio.setClock(500ms, 2);
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 500ms)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 2; }));
}

void seekReportsAudioFlushFailure()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());

    audio.failFlush = true;
    player.seek(500ms);

    assert(events.errorCount == 1);
    assert(events.lastError.message == "audio flush failed");
}

void pausedSeekPresentsOnePrerollFrameWithoutResumingAudio()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    player.pause();
    assert(audio.pauseCount == 1);

    player.seek(500ms);
    audio.setClock(500ms, 2);
    const auto result = player.enqueueVideo(runtimeVideo(1, 2, 500ms));

    assert(result.status == media_sdk::runtime::RuntimeFramePushStatus::Accepted);
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));
    assert(audio.resumeCount == 1);
    assert(presenter.timing().clock == 500ms);
}

void pausedPlaybackCancelsLateVideoPushWithoutDecodeError()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    player.pause();
    const auto result = player.enqueueVideo(runtimeVideo(1, 1, 100ms));

    assert(result.status == media_sdk::runtime::RuntimeFramePushStatus::Cancelled);
    std::this_thread::sleep_for(10ms);
    assert(presenter.presentCount == 0);
}

void pauseDuringPlayingSeekStillPresentsOnePreview(bool alreadyQueued)
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());
    player.seek(500ms);
    audio.setClock(500ms, 2);

    if (alreadyQueued) {
        assert(player.enqueueVideo(runtimeVideo(1, 2, 900ms)).status
               == media_sdk::runtime::RuntimeFramePushStatus::Accepted);
        assert(waitUntil([&player] { return player.diagnostics().videoWaited > 0; }));
    }
    player.pause();
    if (!alreadyQueued) {
        assert(player.enqueueVideo(runtimeVideo(1, 2, 460ms)).status
               == media_sdk::runtime::RuntimeFramePushStatus::Accepted);
    }
    assert(player.enqueueVideo(runtimeVideo(1, 2, 940ms)).status
           == media_sdk::runtime::RuntimeFramePushStatus::Cancelled);
    assert(waitUntil([&player] { return player.diagnostics().videoPresented == 1; }));
    assert(presenter.timing().pts == (alreadyQueued ? 900ms : 460ms));
    assert(player.clock().paused && audio.resumeCount == 1);
    assert(player.enqueueVideo(runtimeVideo(1, 2, 980ms)).status
           == media_sdk::runtime::RuntimeFramePushStatus::Cancelled);
}

void stopAbortsQueuesPausesAudioClearsPresenterAndReturnsIdle()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    player.stop();
    assert(audio.pauseCount == 1);
    assert(audio.flushCount == 1);
    assert(audio.closeCount == 1);
    assert(presenter.clearCount == 1);
    assert(player.diagnostics().queueAbortCount == 2);

    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 1, 10ms)));
    assert(audio.writeCount == 0);
}

void stopUnblocksPausedAudioWriteBeforeJoiningWorkers()
{
    MockAudioOutput audio;
    audio.blockAudioWrites();
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 1, 10ms)));
    assert(audio.waitForBlockedWrite());
    player.pause();

    auto future = std::async(std::launch::async, [&player]() {
        player.stop();
    });

    assert(future.wait_for(500ms) == std::future_status::ready);
    assert(audio.pauseCount >= 1);
    assert(audio.flushCount == 1);
    assert(audio.closeCount == 1);
}

void nativePresenterFailureRunsFullFallbackTransition()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms, media_sdk::PixelFormat::Native)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));

    presenter.complete(presenter.lastId(), media_sdk::runtime::PresentStatus::DeviceLost);
    assert(waitUntil([&player]() { return player.diagnostics().nativeFallbacks == 1; }));
    const auto diagnostics = player.diagnostics();
    assert(diagnostics.nativeFallbacks == 1);
    assert(diagnostics.queueAbortCount == 2);
    assert(audio.pauseCount == 1);
    assert(audio.flushCount == 1);
    assert(presenter.clearCount == 1);

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms)));
    std::this_thread::sleep_for(10ms);
    assert(presenter.presentCount == 1);

    audio.setClock(100ms, 2);
    player.completeSeek(1, 2);
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 100ms)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 2; }));
}

void nativeDiagnosticsTrackZeroCopySuccessWithoutCpuCopy()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms, media_sdk::PixelFormat::Native)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));
    presenter.complete(
        presenter.lastId(),
        media_sdk::runtime::PresentStatus::Presented,
        {
            .nativeTextureCreated = 1,
            .nativeTextureDrawn = 1,
            .cpuTransferred = 0,
            .cpuMemcpy = 0,
        });

    assert(waitUntil([&player]() {
        return player.diagnostics().nativeTextureCreated == 1 &&
            player.diagnostics().nativeTextureDrawn == 1;
    }));

    const auto diagnostics = player.diagnostics();
    assert(diagnostics.nativeAccepted == 1);
    assert(diagnostics.nativePresented == 1);
    assert(diagnostics.nativeTextureCreated == 1);
    assert(diagnostics.nativeTextureDrawn == 1);
    assert(diagnostics.cpuCopied == 0);
    assert(diagnostics.cpuTransferred == 0);
    assert(diagnostics.cpuMemcpy == 0);
    assert(diagnostics.nativeFallbacks == 0);
}

void seekKeepsOldFrameStorageUntilReplacementArrives()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());
    std::atomic_int releaseCount { 0 };

    discardFramePushResult(player.enqueueVideo(trackedRuntimeVideo(1, 1, 100ms, releaseCount)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));

    player.seek(200ms);
    assert(releaseCount.load(std::memory_order_relaxed) == 0);

    audio.setClock(200ms, 2);
    player.completeSeek(1, 2);
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 200ms)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 2; }));
    assert(waitUntil([&releaseCount]() {
        return releaseCount.load(std::memory_order_relaxed) == 1;
    }));
}

void eofDrainKeepsLastFrameUntilStopThenReleasesIt()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());
    std::atomic_int releaseCount { 0 };

    discardFramePushResult(player.enqueueVideo(trackedRuntimeVideo(1, 1, 100ms, releaseCount)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));
    player.enqueueEndOfStream(1, 1);
    presenter.complete(presenter.lastId(), media_sdk::runtime::PresentStatus::Presented);
    assert(waitUntil([&events]() { return events.eofPresentedCount == 1; }));
    assert(releaseCount.load(std::memory_order_relaxed) == 0);

    player.stop();
    assert(releaseCount.load(std::memory_order_relaxed) == 1);
}

void currentGenerationDeviceLostPausesAudioFlushesQueuesClearsPresenterAndRequestsCpuOnlyDecode()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms, media_sdk::PixelFormat::Native)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));
    presenter.complete(presenter.lastId(), media_sdk::runtime::PresentStatus::DeviceLost);

    assert(waitUntil([&player]() { return player.diagnostics().nativeFallbacks == 1; }));
    assert(waitUntil([&events]() { return events.fallbackRequestCount == 1; }));
    assert(audio.pauseCount == 1);
    assert(audio.flushCount == 1);
    assert(presenter.clearCount == 1);
    assert(player.diagnostics().queueAbortCount == 2);

    std::lock_guard lock(events.mutex);
    assert(events.lastAction.sessionId == 1);
    assert(events.lastAction.generation == 2);
    assert(events.lastAction.resumePosition == 100ms);
    assert(events.lastAction.outputPolicy == media_sdk::runtime::VideoOutputPolicy::CpuOnly);
    assert(!events.lastAction.preferNativeVideoFrames);
}

void fallbackDuringSeekGapUsesEffectiveClockResumePosition()
{
    MockAudioOutput audio;
    audio.clockFromWrites = true;
    audio.resetClockToZeroOnFlush = true;
    audio.setClock(1500ms, 1);
    MockPresenter presenter;
    MockRuntimeEvents events;
    media_sdk::runtime::RuntimePlayerConfig config;
    config.maxSeekAudioGapFill = 10ms;
    media_sdk::runtime::RuntimePlayer player(
        config,
        {
            .audioOutput = &audio,
            .videoPresenter = &presenter,
            .events = &events,
        });
    assert(player.open().ok());

    player.seek(100ms);
    discardFramePushResult(player.enqueueAudio(runtimeAudio(1, 2, 500ms)));
    assert(waitUntil([&player]() {
        const auto clock = player.clock();
        return clock.valid && clock.generation == 2 && clock.position >= 120ms && clock.position < 200ms;
    }));

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 260ms, media_sdk::PixelFormat::Native)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));
    presenter.complete(presenter.lastId(), media_sdk::runtime::PresentStatus::DeviceLost);

    assert(waitUntil([&events]() { return events.fallbackRequestCount == 1; }));
    std::lock_guard lock(events.mutex);
    assert(events.lastAction.resumePosition >= 100ms);
    assert(events.lastAction.resumePosition < 500ms);
}

void fallbackPendingRejectsOldGenerationFramesAsStale()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms, media_sdk::PixelFormat::Native)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));
    presenter.complete(presenter.lastId(), media_sdk::runtime::PresentStatus::DeviceLost);
    assert(waitUntil([&events]() { return events.fallbackRequestCount == 1; }));

    const auto staleResult = player.enqueueVideo(runtimeVideo(1, 1, 100ms));
    assert(staleResult.status == media_sdk::runtime::RuntimeFramePushStatus::RejectedGeneration);
}

void queuedPresenterResultWithZeroIdTriggersFallback()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    presenter.returnZeroPresentId = true;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms, media_sdk::PixelFormat::Native)));

    assert(waitUntil([&player]() { return player.diagnostics().nativeFallbacks == 1; }));
    assert(waitUntil([&events]() { return events.fallbackRequestCount == 1; }));
    const auto diagnostics = player.diagnostics();
    assert(diagnostics.videoPresented == 0);
    assert(diagnostics.nativePresented == 0);
    assert(diagnostics.queueAbortCount == 2);
    assert(audio.pauseCount == 1);
    assert(audio.flushCount == 1);
    assert(presenter.clearCount == 1);
}

void oldGenerationDeviceLostDoesNotInterruptCurrentPlayback()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms, media_sdk::PixelFormat::Native)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));
    const auto oldPresentId = presenter.lastId();

    player.seek(500ms);
    presenter.complete(oldPresentId, media_sdk::runtime::PresentStatus::DeviceLost);
    std::this_thread::sleep_for(10ms);

    assert(player.diagnostics().nativeFallbacks == 0);
    assert(events.fallbackRequestCount == 0);
    assert(audio.pauseCount == 0);
    assert(presenter.clearCount == 0);
}

void lateFallbackPreservesNewSeekQueues(bool blockPause)
{
    MockAudioOutput audio;
    MockPresenter presenter;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());
    std::promise<void> entered;
    std::promise<void> release;
    auto released = release.get_future();
    auto& hook = blockPause ? audio.onPause : audio.onFlush;
    hook = [&] {
        if ((blockPause ? audio.pauseCount.load() : audio.flushCount.load()) == 1) {
            entered.set_value();
            assert(released.wait_for(2s) == std::future_status::ready);
        }
    };
    auto worker = std::async(std::launch::async, [&] {
        player.notifyPresenterFailure(media_sdk::runtime::PresentStatus::DeviceLost);
    });
    assert(entered.get_future().wait_for(1s) == std::future_status::ready);
    auto seek = std::async(std::launch::async, [&] {
        player.seek(500ms);
        return audio.clock().generation;
    });
    // The newer timeline supersedes the callback immediately, but must not
    // accept audio until the delayed device operation is finished.
    assert(waitUntil([&player] { return player.timeline().generation == 3; }));
    assert(seek.wait_for(10ms) == std::future_status::timeout);
    release.set_value();
    assert(seek.get() == 3);
    worker.get();
    hook = {};
    assert(player.timeline().generation == 3);
    assert(audio.clock().generation == player.timeline().generation);
    assert(player.enqueueVideo(runtimeVideo(1, 3, 500ms)).status
           == media_sdk::runtime::RuntimeFramePushStatus::Accepted);
    assert(player.enqueueAudio(runtimeAudio(1, 3, 500ms)).status
           == media_sdk::runtime::RuntimeFramePushStatus::Accepted);
    assert(presenter.clearCount == 0);
    assert(events.fallbackRequestCount == 0);
}

void pausedFallbackDoesNotStartAudio(bool pauseBeforeFallback)
{
    MockAudioOutput audio;
    MockPresenter presenter;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());
    if (pauseBeforeFallback)
        player.pause();
    player.notifyPresenterFailure(media_sdk::runtime::PresentStatus::DeviceLost);
    assert(events.fallbackRequestCount == 1);
    if (!pauseBeforeFallback)
        player.pause();
    const auto resumes = audio.resumeCount.load();

    player.completeSeek(1, 2);
    assert(audio.resumeCount == resumes);
    assert(player.clock().paused);
    assert(player.enqueueVideo(runtimeVideo(1, 2, 100ms)).status
           == media_sdk::runtime::RuntimeFramePushStatus::Accepted);
    assert(waitUntil([&player]() { return player.diagnostics().cpuPresented == 1; }));
    assert(player.enqueueVideo(runtimeVideo(1, 2, 140ms)).status
           == media_sdk::runtime::RuntimeFramePushStatus::Cancelled);
    assert(audio.resumeCount == resumes);

    player.resume();
    assert(audio.resumeCount == resumes + 1);
    assert(!player.clock().paused);
}

void resumeDuringFallbackWaitsForCurrentSeek()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());
    player.pause();
    player.notifyPresenterFailure(media_sdk::runtime::PresentStatus::DeviceLost);
    player.resume();
    player.completeSeek(1, 1);
    assert(audio.resumeCount == 1);
    player.completeSeek(1, 2);
    assert(audio.resumeCount == 2);
    assert(!player.clock().paused);
}

void pauseDuringFallbackResumeWins()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    auto player = makePlayer(audio, presenter);
    assert(player.open().ok());
    player.notifyPresenterFailure(media_sdk::runtime::PresentStatus::DeviceLost);
    const auto pauses = audio.pauseCount.load();
    audio.onResume = [&player]() { player.pause(); };
    player.completeSeek(1, 2);
    assert(player.clock().paused);
    assert(audio.pauseCount > pauses);
}

void failedFallbackResumeIsReportedOnce()
{
    MockAudioOutput audio;
    MockPresenter presenter;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());
    player.notifyPresenterFailure(media_sdk::runtime::PresentStatus::DeviceLost);
    audio.failResume = true;
    player.completeSeek(1, 2);
    player.completeSeek(1, 2);
    assert(player.clock().paused);
    assert(events.errorCount == 1);
    assert(events.lastError.message == "audio resume failed");
}

void fallbackSeekCompletionResumesAudioAndVideoScheduling()
{
    MockAudioOutput audio;
    audio.setClock(100ms, 1);
    MockPresenter presenter;
    MockRuntimeEvents events;
    auto player = makePlayer(audio, presenter, events);
    assert(player.open().ok());

    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 1, 100ms, media_sdk::PixelFormat::Native)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 1; }));
    presenter.complete(presenter.lastId(), media_sdk::runtime::PresentStatus::DeviceLost);
    assert(waitUntil([&events]() { return events.fallbackRequestCount == 1; }));

    audio.setClock(100ms, 2);
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 100ms)));
    std::this_thread::sleep_for(10ms);
    assert(presenter.presentCount == 1);

    player.completeSeek(1, 2);
    assert(audio.resumeCount == 2);
    discardFramePushResult(player.enqueueVideo(runtimeVideo(1, 2, 100ms)));
    assert(waitUntil([&presenter]() { return presenter.presentCount == 2; }));

    assert(waitUntil([&player]() { return player.diagnostics().cpuPresented == 1; }));
    assert(player.diagnostics().nativeFallbacks == 1);
}

} // namespace

int main()
{
    lateFallbackPreservesNewSeekQueues(false);
    lateFallbackPreservesNewSeekQueues(true);
    runtimePlayerConfigKeepsLegacyPositionalAudioClockField();
    runtimeSyncConfigKeepsLegacyPositionalMaxDropField();
    openStartsNewSessionAndResetsQueues();
    openFailsAndClosesAudioWhenResumeFails();
    audioClockRequiresOutput();
    openRejectsInvalidPlaybackRateBeforeOpeningOutputs();
    openRejectsNonOneAudioRateWithoutTempoProcessor();
    videoOnlyRateDoesNotRequireTempoProcessor();
    videoOnlyPlaybackSkipsUnavailableAudioDevice();
    timelineTracksSeekGeneration();
    playbackRateChangeRebuildsRuntimeGeneration();
    playbackRateChangeValidationLeavesRuntimeTimelineUntouched();
    pausedPlaybackRateChangeKeepsRuntimePaused();
    seekKeepsLastPresentedFrameUntilTargetFrameArrives();
    seekClockIsAnchoredBeforeFirstAudioArrives();
    seekAudioGapDoesNotExposeFirstAudioPtsAsImmediateClock();
    pausedSeekAudioGapPreservesTargetAudioUntilResume();
    largeSeekAudioGapUsesSyntheticClockUntilAudioStarts();
    failedResumeKeepsSeekGapClockPaused();
    supersededResumeDoesNotAffectTheNextGeneration();
    audioFramesAreWrittenToInjectedAudioOutput();
    audioWritesCarryConfiguredPlaybackRate();
    tempoProcessorSupportsZeroAndMultipleOutputBuffers();
    emptyTempoOutputKeepsSeekClockThroughEof();
    stalledAudioDoesNotBlockDecoder(1.0);
    stalledAudioDoesNotBlockDecoder(1.5);
    videoPastDrainedAudioStillReachesEof();
    stalePreviewFailureCannotReplaceNewSeek();
    pausedPreviewFallbackRetainsSeekPositionWithoutTempoOutput();
    slowVideoSeekTailIsNotDroppedAsLate();
    tempoFailureCancelsPendingSeekPreview();
    tempoFailurePausesUntilSeekRebuildsGeneration();
    seekGapSilenceUsesPlaybackDuration();
    audioControlsApplyGainAndMuteBeforeAudioWrite();
    audioControlsApplyGainForInt16Audio();
    audioControlsApplyGainForInt32Audio();
    audioControlsApplyGainForUInt8Audio();
    audioControlsMuteUsesFormatSilence();
    audioQueueBackpressureIsReportedInDiagnostics();
    videoFramesAreScheduledAgainstAudioClock();
    videoWaitDecisionDelaysAndEventuallyPresentsSameFrame();
    videoOnlyPlaybackUsesMonotonicClockWhenAudioClockIsDisabled();
    pausedVideoOnlySeekAnchorsClockAtPreview();
    runtimeClockTickerEmitsEffectivePlaybackClock();
    runtimeClockTickerPublishesVideoOnlyClockWithoutReusingAudioClock();
    runtimeClockTickerAllowsStopFromClockCallback();
    presenterBackpressureWaitsForCompletionBeforeSubmittingNextFrame();
    pauseWhileWaitingForPresenterKeepsSecondFrameQueued();
    skippedPresentConsumesFrameWithoutBackpressuringNextFrame();
    earlyPresenterCompletionBeforeTrackDoesNotDeadlockBackpressure();
    earlyPresenterFailureBeforeTrackStillRequestsFallback();
    presenterBackpressureSeekCancelsWaitingOldGenerationFrame();
    eofCompletesOnlyAfterAudioAndVideoDrain();
    lostDeviceDuringDrainDoesNotCompleteEof();
    tempoEofDrainsFilterAndWaitsForAudioDeviceQueue();
    tempoDrainFailureReportsErrorWithoutCompletingEof();
    eofBackpressureIsReportedInDiagnostics();
    seekInvalidatesOldGenerationFramesAndCompletions();
    seekReportsAudioFlushFailure();
    pausedSeekPresentsOnePrerollFrameWithoutResumingAudio();
    pauseDuringPlayingSeekStillPresentsOnePreview(false);
    pauseDuringPlayingSeekStillPresentsOnePreview(true);
    pausedPlaybackCancelsLateVideoPushWithoutDecodeError();
    stopAbortsQueuesPausesAudioClearsPresenterAndReturnsIdle();
    stopUnblocksPausedAudioWriteBeforeJoiningWorkers();
    nativePresenterFailureRunsFullFallbackTransition();
    nativeDiagnosticsTrackZeroCopySuccessWithoutCpuCopy();
    seekKeepsOldFrameStorageUntilReplacementArrives();
    eofDrainKeepsLastFrameUntilStopThenReleasesIt();
    currentGenerationDeviceLostPausesAudioFlushesQueuesClearsPresenterAndRequestsCpuOnlyDecode();
    fallbackDuringSeekGapUsesEffectiveClockResumePosition();
    queuedPresenterResultWithZeroIdTriggersFallback();
    oldGenerationDeviceLostDoesNotInterruptCurrentPlayback();
    fallbackSeekCompletionResumesAudioAndVideoScheduling();
    pausedFallbackDoesNotStartAudio(true);
    pausedFallbackDoesNotStartAudio(false);
    resumeDuringFallbackWaitsForCurrentSeek();
    pauseDuringFallbackResumeWins();
    failedFallbackResumeIsReportedOnce();
    fallbackPendingRejectsOldGenerationFramesAsStale();
}
