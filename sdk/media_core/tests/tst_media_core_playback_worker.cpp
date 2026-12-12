#include "media_sdk/Player.h"
#include "media_sdk/DecodeFrameSink.h"
#include "VideoBurstMov.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <variant>
#include <vector>

extern "C" {
#include <libavcodec/codec_id.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/pixfmt.h>
}

using namespace std::chrono_literals;

namespace {

// stop() is asynchronous. Declare this guard before the player so FFmpeg
// has closed the input by the time Windows is asked to delete it.
struct SampleCleanup
{
    const std::filesystem::path& path;

    ~SampleCleanup()
    {
        std::error_code error;
        const bool removed = std::filesystem::remove(path, error);
        assert(removed && !error);
    }
};

void writeLe16(std::ofstream& out, std::uint16_t value)
{
    out.put(static_cast<char>(value & 0xff));
    out.put(static_cast<char>((value >> 8) & 0xff));
}

void writeLe32(std::ofstream& out, std::uint32_t value)
{
    writeLe16(out, static_cast<std::uint16_t>(value & 0xffff));
    writeLe16(out, static_cast<std::uint16_t>((value >> 16) & 0xffff));
}

std::filesystem::path writeTinyWav()
{
    const int sampleRate = 8000;
    const int channels = 1;
    const int bitsPerSample = 16;
    const int frameCount = sampleRate / 2;
    const int dataBytes = frameCount * channels * (bitsPerSample / 8);

    const auto path = std::filesystem::temp_directory_path()
        / ("media_sdk_core_stage6_" +
           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".wav");

    std::ofstream out(path, std::ios::binary);
    assert(out);
    out.write("RIFF", 4);
    writeLe32(out, static_cast<std::uint32_t>(36 + dataBytes));
    out.write("WAVE", 4);
    out.write("fmt ", 4);
    writeLe32(out, 16);
    writeLe16(out, 1);
    writeLe16(out, channels);
    writeLe32(out, sampleRate);
    writeLe32(out, sampleRate * channels * (bitsPerSample / 8));
    writeLe16(out, channels * (bitsPerSample / 8));
    writeLe16(out, bitsPerSample);
    out.write("data", 4);
    writeLe32(out, static_cast<std::uint32_t>(dataBytes));

    for (int i = 0; i < frameCount; ++i)
    {
        const double phase = static_cast<double>(i) * 440.0 * 2.0 * 3.14159265358979323846
            / static_cast<double>(sampleRate);
        writeLe16(out, static_cast<std::uint16_t>(
                           static_cast<std::int16_t>(std::sin(phase) * 12000.0)));
    }

    return path;
}

std::filesystem::path writeAudioFirstVideoSample(bool sparseVideo = false, AVSampleFormat format = AV_SAMPLE_FMT_S16)
{
    auto path = std::filesystem::temp_directory_path() / u8"媒体_audio_first_video_";
    path += std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".nut";

    const auto utf8Path = path.u8string();
    const auto* filename = reinterpret_cast<const char*>(utf8Path.c_str());
    AVFormatContext* rawContext = nullptr;
    assert(avformat_alloc_output_context2(&rawContext, nullptr, "nut", filename) >= 0);
    assert(rawContext);

    auto* audio = avformat_new_stream(rawContext, nullptr);
    assert(audio);
    audio->id = 0;
    audio->time_base = AVRational { 1, 8000 };
    audio->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    audio->codecpar->codec_id = format == AV_SAMPLE_FMT_U8 ? AV_CODEC_ID_PCM_U8 : AV_CODEC_ID_PCM_S16LE;
    audio->codecpar->format = format;
    audio->codecpar->sample_rate = 8000;
    audio->codecpar->ch_layout = AV_CHANNEL_LAYOUT_MONO;
    const auto sampleBytes = av_get_bytes_per_sample(format);
    audio->codecpar->bits_per_coded_sample = sampleBytes * 8;
    audio->codecpar->block_align = sampleBytes;
    audio->codecpar->bit_rate = 8000 * sampleBytes * 8;

    auto* video = avformat_new_stream(rawContext, nullptr);
    assert(video);
    video->id = 1;
    video->time_base = AVRational { 1, 25 };
    video->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    video->codecpar->codec_id = AV_CODEC_ID_RAWVIDEO;
    video->codecpar->format = AV_PIX_FMT_YUYV422;
    video->codecpar->width = 16;
    video->codecpar->height = 16;

    assert(avio_open(&rawContext->pb, filename, AVIO_FLAG_WRITE) >= 0);
    assert(avformat_write_header(rawContext, nullptr) >= 0);

    constexpr int audioSamplesPerPacket = 160;
    std::vector<std::byte> audioSamples(audioSamplesPerPacket * sampleBytes);
    const int audioPackets = sparseVideo ? 200 : 8;
    for (int packetIndex = 0; packetIndex < audioPackets; ++packetIndex) {
        AVPacket* packet = av_packet_alloc();
        assert(packet);
        assert(av_new_packet(packet, static_cast<int>(audioSamples.size())) >= 0);
        std::memcpy(packet->data, audioSamples.data(), audioSamples.size());
        packet->stream_index = audio->index;
        packet->pts = packetIndex * audioSamplesPerPacket;
        packet->dts = packet->pts;
        packet->duration = audioSamplesPerPacket;
        assert(av_interleaved_write_frame(rawContext, packet) >= 0);
        av_packet_free(&packet);
    }

    std::vector<std::byte> videoFrame(16 * 16 * 2);
    for (std::size_t i = 0; i < videoFrame.size(); i += 4) {
        videoFrame[i] = std::byte { 0x10 };
        videoFrame[i + 1] = std::byte { 0x80 };
        videoFrame[i + 2] = std::byte { 0x10 };
        videoFrame[i + 3] = std::byte { 0x80 };
    }
    const int videoPackets = sparseVideo ? 2 : 1;
    for (int i = 0; i < videoPackets; ++i) {
        AVPacket* packet = av_packet_alloc();
        assert(packet);
        assert(av_new_packet(packet, static_cast<int>(videoFrame.size())) >= 0);
        std::memcpy(packet->data, videoFrame.data(), videoFrame.size());
        packet->stream_index = video->index;
        packet->pts = packet->dts = av_rescale_q(i * 3, { 1, 1 }, video->time_base);
        packet->duration = 1;
        packet->flags |= AV_PKT_FLAG_KEY;
        assert(av_interleaved_write_frame(rawContext, packet) >= 0);
        av_packet_free(&packet);
    }

    assert(av_write_trailer(rawContext) >= 0);
    avio_closep(&rawContext->pb);
    avformat_free_context(rawContext);
    return path;
}

std::filesystem::path writeLongGopVideoSample()
{
    const auto path = std::filesystem::temp_directory_path()
        / ("media_sdk_core_long_gop_video_" +
           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".nut");

    const auto utf8Path = path.u8string();
    const auto* filename = reinterpret_cast<const char*>(utf8Path.c_str());
    AVFormatContext* rawContext = nullptr;
    assert(avformat_alloc_output_context2(&rawContext, nullptr, "nut", filename) >= 0);
    assert(rawContext);

    auto* video = avformat_new_stream(rawContext, nullptr);
    assert(video);
    video->id = 0;
    video->time_base = AVRational { 1, 25 };
    video->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    video->codecpar->codec_id = AV_CODEC_ID_RAWVIDEO;
    video->codecpar->format = AV_PIX_FMT_YUYV422;
    video->codecpar->width = 16;
    video->codecpar->height = 16;

    assert(avio_open(&rawContext->pb, filename, AVIO_FLAG_WRITE) >= 0);
    assert(avformat_write_header(rawContext, nullptr) >= 0);

    std::vector<std::byte> videoFrame(16 * 16 * 2);
    for (std::size_t i = 0; i < videoFrame.size(); i += 4) {
        videoFrame[i] = std::byte { 0x10 };
        videoFrame[i + 1] = std::byte { 0x80 };
        videoFrame[i + 2] = std::byte { 0x10 };
        videoFrame[i + 3] = std::byte { 0x80 };
    }

    for (int frameIndex = 0; frameIndex < 6; ++frameIndex)
    {
        AVPacket* packet = av_packet_alloc();
        assert(packet);
        assert(av_new_packet(packet, static_cast<int>(videoFrame.size())) >= 0);
        std::memcpy(packet->data, videoFrame.data(), videoFrame.size());
        packet->stream_index = video->index;
        packet->pts = frameIndex;
        packet->dts = frameIndex;
        packet->duration = 1;
        packet->flags |= AV_PKT_FLAG_KEY;
        assert(av_interleaved_write_frame(rawContext, packet) >= 0);
        av_packet_free(&packet);
    }

    assert(av_write_trailer(rawContext) >= 0);
    avio_closep(&rawContext->pb);
    avformat_free_context(rawContext);
    return path;
}

std::filesystem::path writeSparseKeyframeVideoSample()
{
    const auto path = std::filesystem::temp_directory_path()
        / ("media_sdk_core_sparse_keyframe_video_" +
           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".nut");

    const auto utf8Path = path.u8string();
    const auto* filename = reinterpret_cast<const char*>(utf8Path.c_str());
    AVFormatContext* rawContext = nullptr;
    assert(avformat_alloc_output_context2(&rawContext, nullptr, "nut", filename) >= 0);
    assert(rawContext);

    auto* video = avformat_new_stream(rawContext, nullptr);
    assert(video);
    video->id = 0;
    video->time_base = AVRational { 1, 25 };
    video->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    video->codecpar->codec_id = AV_CODEC_ID_RAWVIDEO;
    video->codecpar->format = AV_PIX_FMT_YUYV422;
    video->codecpar->width = 16;
    video->codecpar->height = 16;

    assert(avio_open(&rawContext->pb, filename, AVIO_FLAG_WRITE) >= 0);
    assert(avformat_write_header(rawContext, nullptr) >= 0);

    std::vector<std::byte> videoFrame(16 * 16 * 2);
    for (std::size_t i = 0; i < videoFrame.size(); i += 4) {
        videoFrame[i] = std::byte { 0x10 };
        videoFrame[i + 1] = std::byte { 0x80 };
        videoFrame[i + 2] = std::byte { 0x10 };
        videoFrame[i + 3] = std::byte { 0x80 };
    }

    for (int frameIndex = 0; frameIndex < 310; ++frameIndex)
    {
        AVPacket* packet = av_packet_alloc();
        assert(packet);
        assert(av_new_packet(packet, static_cast<int>(videoFrame.size())) >= 0);
        std::memcpy(packet->data, videoFrame.data(), videoFrame.size());
        packet->stream_index = video->index;
        packet->pts = frameIndex;
        packet->dts = frameIndex;
        packet->duration = 1;
        if (frameIndex == 0)
            packet->flags |= AV_PKT_FLAG_KEY;
        assert(av_interleaved_write_frame(rawContext, packet) >= 0);
        av_packet_free(&packet);
    }

    assert(av_write_trailer(rawContext) >= 0);
    avio_closep(&rawContext->pb);
    avformat_free_context(rawContext);
    return path;
}

class RecordingSink final : public media_sdk::IEventSink
{
public:
    void onEvent(const media_sdk::PlayerEvent& event) override
    {
        {
            std::scoped_lock lock(m_mutex);
            m_events.push_back(event);
        }
        m_cv.notify_all();
    }

    template<typename Predicate>
    bool waitFor(Predicate predicate, std::chrono::milliseconds timeout = 3s)
    {
        std::unique_lock lock(m_mutex);
        return m_cv.wait_for(lock, timeout, [&]() {
            return std::ranges::any_of(m_events, predicate);
        });
    }

    std::vector<media_sdk::PlayerEvent> snapshot() const
    {
        std::scoped_lock lock(m_mutex);
        return m_events;
    }

private:
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::vector<media_sdk::PlayerEvent> m_events;
};

class RecordingFrameSink final : public media_sdk::IDecodeFrameSink {
public:
    media_sdk::DecodeFramePushResult pushAudio(
        media_sdk::AudioFrame frame,
        media_sdk::DecodeFrameMetadata metadata) override
    {
        bool shouldBlock = false;
        {
            std::scoped_lock lock(m_mutex);
            shouldBlock = m_blockAudioFrames;
            if (shouldBlock)
                m_audioFrameBlocked = true;
        }
        m_cv.notify_all();

        if (shouldBlock)
        {
            std::unique_lock lock(m_mutex);
            m_cv.wait(lock, [&]() { return !m_blockAudioFrames; });
        }

        std::scoped_lock lock(m_mutex);
        if (m_audioStatus != media_sdk::DecodeFramePushStatus::Accepted)
            return { .status = m_audioStatus };
        if (metadata.generation > 0)
            m_seekAudioBytes += frame.samples().size();
        ++m_audioFrames;
        m_lastSessionId = metadata.sessionId;
        m_lastGeneration = metadata.generation;
        m_lastAudioPts = frame.pts();
        m_cv.notify_all();
        return { .status = media_sdk::DecodeFramePushStatus::Accepted };
    }

    media_sdk::DecodeFramePushResult pushVideo(
        media_sdk::VideoFrame frame,
        media_sdk::DecodeFrameMetadata metadata) override
    {
        bool shouldBlock = false;
        {
            std::scoped_lock lock(m_mutex);
            shouldBlock = m_blockVideoFrames;
            if (shouldBlock)
                m_videoFrameBlocked = true;
        }
        m_cv.notify_all();

        if (shouldBlock)
        {
            std::unique_lock lock(m_mutex);
            m_cv.wait(lock, [&]() { return !m_blockVideoFrames; });
        }

        std::scoped_lock lock(m_mutex);
        ++m_videoFrames;
        m_lastSessionId = metadata.sessionId;
        m_lastGeneration = metadata.generation;
        m_lastVideoPts = frame.pts();
        m_cv.notify_all();
        return { .status = m_videoStatus };
    }

    bool waitForAudioFrame(std::chrono::milliseconds timeout = 3s)
    {
        std::unique_lock lock(m_mutex);
        return m_cv.wait_for(lock, timeout, [&]() {
            return m_audioFrames > 0;
        });
    }

    bool waitForAudioFrames(int count, std::chrono::milliseconds timeout = 3s)
    {
        std::unique_lock lock(m_mutex);
        return m_cv.wait_for(lock, timeout, [&]() {
            return m_audioFrames >= count;
        });
    }

    void blockVideoFrames()
    {
        std::scoped_lock lock(m_mutex);
        m_blockVideoFrames = true;
        m_videoFrameBlocked = false;
    }

    bool waitForBlockedVideoFrame(std::chrono::milliseconds timeout = 3s)
    {
        std::unique_lock lock(m_mutex);
        return m_cv.wait_for(lock, timeout, [&]() {
            return m_videoFrameBlocked;
        });
    }

    void releaseVideoFrames(media_sdk::DecodeFramePushStatus status = media_sdk::DecodeFramePushStatus::Accepted)
    {
        {
            std::scoped_lock lock(m_mutex);
            m_videoStatus = status;
            m_blockVideoFrames = false;
        }
        m_cv.notify_all();
    }

    bool waitForVideoFrame(std::chrono::milliseconds timeout = 3s)
    {
        return waitForVideoFrames(1, timeout);
    }

    bool waitForVideoFrames(int count, std::chrono::milliseconds timeout = 3s)
    {
        std::unique_lock lock(m_mutex);
        return m_cv.wait_for(lock, timeout, [&]() {
            return m_videoFrames >= count;
        });
    }

    void blockAudioFrames()
    {
        std::scoped_lock lock(m_mutex);
        m_blockAudioFrames = true;
        m_audioFrameBlocked = false;
    }

    bool waitForBlockedAudioFrame(std::chrono::milliseconds timeout = 3s)
    {
        std::unique_lock lock(m_mutex);
        return m_cv.wait_for(lock, timeout, [&]() {
            return m_audioFrameBlocked;
        });
    }

    void releaseAudioFrames(media_sdk::DecodeFramePushStatus status = media_sdk::DecodeFramePushStatus::Accepted)
    {
        {
            std::scoped_lock lock(m_mutex);
            m_audioStatus = status;
            m_blockAudioFrames = false;
        }
        m_cv.notify_all();
    }

    std::size_t seekAudioBytes() const
    {
        std::scoped_lock lock(m_mutex);
        return m_seekAudioBytes;
    }

    int audioFrames() const
    {
        std::scoped_lock lock(m_mutex);
        return m_audioFrames;
    }

    int videoFrames() const
    {
        std::scoped_lock lock(m_mutex);
        return m_videoFrames;
    }

    std::chrono::microseconds lastAudioPts() const
    {
        std::scoped_lock lock(m_mutex);
        return m_lastAudioPts;
    }

    std::chrono::microseconds lastVideoPts() const
    {
        std::scoped_lock lock(m_mutex);
        return m_lastVideoPts;
    }

private:
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    int m_audioFrames = 0;
    int m_videoFrames = 0;
    std::uint64_t m_lastSessionId = 0;
    std::uint64_t m_lastGeneration = 0;
    std::chrono::microseconds m_lastAudioPts { 0 };
    std::chrono::microseconds m_lastVideoPts { 0 };
    bool m_blockAudioFrames = false;
    bool m_audioFrameBlocked = false;
    std::size_t m_seekAudioBytes = 0;
    media_sdk::DecodeFramePushStatus m_audioStatus = media_sdk::DecodeFramePushStatus::Accepted;
    media_sdk::DecodeFramePushStatus m_videoStatus = media_sdk::DecodeFramePushStatus::Accepted;
    bool m_blockVideoFrames = false;
    bool m_videoFrameBlocked = false;
};

bool hasState(const media_sdk::PlayerEvent& event, media_sdk::PlayerState state)
{
    if (const auto* payload = std::get_if<media_sdk::StateChangedEvent>(&event.payload))
        return payload->state == state;
    return false;
}

bool hasMediaInfo(const media_sdk::PlayerEvent& event)
{
    return std::holds_alternative<media_sdk::MediaInfoEvent>(event.payload);
}

bool hasEof(const media_sdk::PlayerEvent& event)
{
    return std::holds_alternative<media_sdk::EndOfFileEvent>(event.payload);
}

bool hasError(const media_sdk::PlayerEvent& event)
{
    return std::holds_alternative<media_sdk::ErrorEvent>(event.payload);
}

bool hasDecodePerformance(const media_sdk::PlayerEvent& event)
{
    return std::holds_alternative<media_sdk::DecodePerformanceEvent>(event.payload);
}

bool hasPositionAtOrAfter(const media_sdk::PlayerEvent& event,
                          std::chrono::milliseconds position)
{
    if (const auto* payload = std::get_if<media_sdk::PositionChangedEvent>(&event.payload))
        return payload->position >= position;
    return false;
}

bool hasPositionChanged(const media_sdk::PlayerEvent& event)
{
    return std::holds_alternative<media_sdk::PositionChangedEvent>(event.payload);
}

bool hasSeekCompletedAtOrAfter(const media_sdk::PlayerEvent& event,
                               std::chrono::milliseconds position)
{
    if (const auto* payload = std::get_if<media_sdk::SeekCompletedEvent>(&event.payload))
        return payload->position >= position;
    return false;
}

const media_sdk::PlayerEvent* firstEventMatching(
    const std::vector<media_sdk::PlayerEvent>& events,
    bool (*predicate)(const media_sdk::PlayerEvent&))
{
    const auto it = std::ranges::find_if(events, predicate);
    return it == events.end() ? nullptr : &(*it);
}

void assertSingleSession(const std::vector<media_sdk::PlayerEvent>& events,
                         std::uint64_t expectedSessionId)
{
    assert(expectedSessionId > 0);
    for (const auto& event : events)
        assert(event.metadata.sessionId == expectedSessionId);
}

void testOpenPlayReachesEof()
{
    const auto samplePath = writeTinyWav();
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);

    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));
    player.play();

    assert(frames.waitForAudioFrame());
    assert(sink.waitFor(hasEof));
    assert(sink.waitFor([](const media_sdk::PlayerEvent& event) {
        return hasState(event, media_sdk::PlayerState::Finished);
    }));

    const auto events = sink.snapshot();
    const auto* mediaInfo = firstEventMatching(events, hasMediaInfo);
    assert(mediaInfo);
    assert(mediaInfo->metadata.sessionId > 0);
    assert(mediaInfo->metadata.generation == 0);
    assertSingleSession(events, mediaInfo->metadata.sessionId);

    const auto* eof = firstEventMatching(events, hasEof);
    assert(eof);
    assert(eof->metadata.sessionId == mediaInfo->metadata.sessionId);
    assert(eof->metadata.generation == mediaInfo->metadata.generation);
}

void testSeekEmitsPositionAndContinuesPlayback()
{
    const auto samplePath = writeTinyWav();
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);

    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));
    player.play();
    const auto beforeSeekEvents = sink.snapshot();
    const auto* mediaInfoBeforeSeek = firstEventMatching(beforeSeekEvents, hasMediaInfo);
    assert(mediaInfoBeforeSeek);
    const std::uint64_t openGeneration = mediaInfoBeforeSeek->metadata.generation;

    assert(player.seek(100ms).ok());

    assert(sink.waitFor([](const media_sdk::PlayerEvent& event) {
        return hasSeekCompletedAtOrAfter(event, 100ms);
    }));
    assert(sink.waitFor([](const media_sdk::PlayerEvent& event) {
        return hasPositionAtOrAfter(event, 100ms);
    }));
    assert(frames.waitForAudioFrame());

    const auto events = sink.snapshot();
    const auto* mediaInfo = firstEventMatching(events, hasMediaInfo);
    assert(mediaInfo);
    assert(mediaInfo->metadata.sessionId > 0);
    assert(mediaInfo->metadata.generation == 0);
    assertSingleSession(events, mediaInfo->metadata.sessionId);

    const auto positionAfterSeek = std::ranges::find_if(events, [](const media_sdk::PlayerEvent& event) {
        return hasPositionAtOrAfter(event, 100ms);
    });
    assert(positionAfterSeek != events.end());
    assert(positionAfterSeek->metadata.sessionId == mediaInfo->metadata.sessionId);
    assert(positionAfterSeek->metadata.generation > mediaInfo->metadata.generation);

    const auto seekCompleted = std::ranges::find_if(events, [](const media_sdk::PlayerEvent& event) {
        return hasSeekCompletedAtOrAfter(event, 100ms);
    });
    assert(seekCompleted != events.end());
    assert(seekCompleted->metadata.sessionId == mediaInfo->metadata.sessionId);
    assert(seekCompleted->metadata.generation > openGeneration);
    const auto* seekCompletedPayload =
        std::get_if<media_sdk::SeekCompletedEvent>(&seekCompleted->payload);
    assert(seekCompletedPayload);
    assert(seekCompletedPayload->requestedPosition == seekCompletedPayload->position);

    player.stop();
}

void testPausedSeekPrerollsFrameWithoutResumingPlayback()
{
    const auto samplePath = writeTinyWav();
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);

    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));

    assert(player.seek(100ms).ok());

    assert(sink.waitFor([](const media_sdk::PlayerEvent& event) {
        return hasSeekCompletedAtOrAfter(event, 100ms);
    }));
    assert(frames.waitForAudioFrame());

    const auto events = sink.snapshot();
    assert(std::ranges::none_of(events, [](const media_sdk::PlayerEvent& event) {
        return hasState(event, media_sdk::PlayerState::Playing);
    }));
    assert(!sink.waitFor(hasEof, 100ms));

    player.stop();
}

void testSeekCompletionEmitsWhenTargetFrameReachesDeliveryBoundary()
{
    const auto samplePath = writeTinyWav();
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);

    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));

    frames.blockAudioFrames();
    assert(player.seek(100ms).ok());
    assert(frames.waitForBlockedAudioFrame());

    assert(sink.waitFor([](const media_sdk::PlayerEvent& event) {
        return hasSeekCompletedAtOrAfter(event, 100ms);
    }, 100ms));

    frames.releaseAudioFrames();
    assert(frames.waitForAudioFrame());

    player.stop();
}

void testPausedSeekDoesNotPrerollVideoBeforeTarget()
{
    const auto samplePath = writeLongGopVideoSample();
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);

    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));

    assert(player.seek(100ms).ok());
    assert(!frames.waitForVideoFrame(200ms));
    assert(sink.waitFor([](const media_sdk::PlayerEvent& event) {
        return hasSeekCompletedAtOrAfter(event, 100ms);
    }, 500ms));

    player.stop();
}

void checkPausedSeekPastLastPts(std::chrono::milliseconds target, int expectedFrames)
{
    // Two bursts of 16 frames at 25 fps. The last frame spans [1240, 1280) ms.
    const auto samplePath = media_sdk::test::writeVideoBurstMov(16, 25, 16);
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);
    assert(player.open(samplePath).ok());
    assert(sink.waitFor([](const auto& event) {
        const auto* info = std::get_if<media_sdk::MediaInfoEvent>(&event.payload);
        return info && info->info.duration == 1280ms;
    }));

    assert(player.seek(target, media_sdk::SeekPlaybackMode::PreservePlaybackState, 42).ok());
    assert(sink.waitFor([target](const auto& event) {
        const auto* seek = std::get_if<media_sdk::SeekCompletedEvent>(&event.payload);
        return seek && seek->requestId == 42 && seek->requestedPosition == target
            && seek->position == target && !seek->exact && !seek->firstVideoPts;
    }));
    // Completion precedes frame delivery. Wait for the worker to finish the command.
    player.stop();
    assert(sink.waitFor([](const auto& event) {
        return hasState(event, media_sdk::PlayerState::Stopped);
    }));
    assert(frames.videoFrames() == expectedFrames);
    if (expectedFrames > 0)
        assert(frames.lastVideoPts() == 1240ms);
    assert(std::ranges::none_of(sink.snapshot(), [](const auto& event) {
        return hasEof(event) || hasError(event) || hasState(event, media_sdk::PlayerState::Playing);
    }));
}

void testPausedSeekPreviewsLastFrameOnlyAtDuration()
{
    checkPausedSeekPastLastPts(1279ms, 0);
    checkPausedSeekPastLastPts(1280ms, 1);
    checkPausedSeekPastLastPts(1281ms, 0);
}

void testPauseDuringSeekToDurationPreviewsLastFrameDespiteAudioPadding(bool pauseDuringAudio)
{
    const auto samplePath = media_sdk::test::writeVideoBurstMov(16, 25, 16, true);
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);
    assert(player.open(samplePath).ok());
    assert(sink.waitFor([](const auto& event) {
        const auto* info = std::get_if<media_sdk::MediaInfoEvent>(&event.payload);
        return info && info->info.duration == 1280ms;
    }));

    frames.blockVideoFrames();
    player.play();
    assert(frames.waitForBlockedVideoFrame());
    assert(player.seek(1280ms, media_sdk::SeekPlaybackMode::ResumePlayback, 42).ok());
    if (pauseDuringAudio) {
        frames.blockAudioFrames();
        frames.releaseVideoFrames();
        assert(frames.waitForBlockedAudioFrame());
        player.pause();
        frames.releaseAudioFrames();
    } else {
        player.pause();
        frames.releaseVideoFrames();
    }

    assert(sink.waitFor([](const auto& event) {
        const auto* seek = std::get_if<media_sdk::SeekCompletedEvent>(&event.payload);
        return seek && seek->requestId == 42 && seek->firstAudioPts == 1280ms;
    }));
    // The first push predates the seek. Its replacement must arrive without resuming.
    const bool receivedPreview = frames.waitForVideoFrames(2);
    player.stop();
    assert(sink.waitFor([](const auto& event) {
        return hasState(event, media_sdk::PlayerState::Stopped);
    }));
    assert(receivedPreview && frames.videoFrames() == 2);
    assert(frames.lastVideoPts() == 1240ms);
    const auto events = sink.snapshot();
    assert(std::ranges::count_if(events, [](const auto& event) {
        return std::holds_alternative<media_sdk::SeekCompletedEvent>(event.payload);
    }) == 1);
    assert(std::ranges::none_of(events, [](const auto& event) {
        return hasEof(event) || hasError(event)
            || (event.metadata.generation == 1 && hasState(event, media_sdk::PlayerState::Playing));
    }));
}

enum class PauseTiming { BeforeSeek, BeforeAudio, DuringAudio };

void testPausedSeekPreviewsAndResumesWithoutLosingSamples(PauseTiming pause)
{
    // At 5 fps several PCM packets can precede the target video frame.
    const auto samplePath = media_sdk::test::writeVideoBurstMov(16, 5, 16);
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);
    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));
    if (pause == PauseTiming::BeforeSeek) {
        frames.blockAudioFrames();
        // A superseded preview must not leak its deferred samples on resume.
        assert(player.seek(2001ms, media_sdk::SeekPlaybackMode::PreservePlaybackState, 41).ok());
        assert(frames.waitForVideoFrame());
        assert(frames.lastVideoPts() == 2200ms);
        assert(player.seek(3001ms, media_sdk::SeekPlaybackMode::PreservePlaybackState, 42).ok());
        assert(frames.waitForVideoFrames(2));
        assert(frames.audioFrames() == 0);
        frames.releaseAudioFrames();
    } else {
        frames.blockVideoFrames();
        player.play();
        assert(frames.waitForBlockedVideoFrame());
        assert(player.seek(3001ms, media_sdk::SeekPlaybackMode::ResumePlayback, 42).ok());
        if (pause == PauseTiming::DuringAudio) {
            frames.blockAudioFrames();
            frames.releaseVideoFrames();
            assert(frames.waitForBlockedAudioFrame());
            player.pause();
            frames.releaseAudioFrames();
        } else {
            player.pause();
            frames.releaseVideoFrames();
        }
        assert(frames.waitForVideoFrames(2));
        assert(frames.audioFrames() == 1);
    }

    assert(sink.waitFor([pause](const auto& event) {
        const auto* seek = std::get_if<media_sdk::SeekCompletedEvent>(&event.payload);
        if (!seek || seek->requestId != 42)
            return false;
        if (pause == PauseTiming::BeforeSeek)
            return seek->firstVideoPts == 3200ms && !seek->firstAudioPts;
        return seek->firstAudioPts == 3001ms && !seek->firstVideoPts;
    }));
    assert(frames.lastVideoPts() == 3200ms);
    assert(std::ranges::none_of(sink.snapshot(), hasEof));

    player.play();
    assert(sink.waitFor(hasEof));
    // The mono 8 kHz, 16-bit stream ends at 6400 ms.
    assert(frames.seekAudioBytes() == (6400 - 3001) * 8 * 2);
    assert(std::ranges::count_if(sink.snapshot(), [](const auto& event) {
        const auto* seek = std::get_if<media_sdk::SeekCompletedEvent>(&event.payload);
        return seek && seek->requestId == 42;
    }) == 1);
    player.stop();
    assert(sink.waitFor([](const auto& event) {
        return hasState(event, media_sdk::PlayerState::Stopped);
    }));
}

void testPausedSeekWithManySmallAudioPacketsStillPreviewsSparseVideo()
{
    // Audio has 20 ms packets, video has frames only at 0 and 3000 ms.
    const auto samplePath = writeAudioFirstVideoSample(true);
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);
    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));
    assert(player.seek(21ms).ok());
    assert(frames.waitForVideoFrame());
    assert(frames.lastVideoPts() == 3000ms);
    assert(frames.audioFrames() == 0);
    player.play();
    assert(sink.waitFor(hasEof));
    assert(frames.seekAudioBytes() == (4000 - 21) * 8 * 2);
    player.stop();
    assert(sink.waitFor([](const auto& event) {
        return hasState(event, media_sdk::PlayerState::Stopped);
    }));
}

void testUnsupportedAudioDoesNotPreventPausedVideoPreview()
{
    const auto samplePath = writeAudioFirstVideoSample(true, AV_SAMPLE_FMT_U8);
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);
    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));
    assert(player.seek(21ms).ok());
    assert(frames.waitForVideoFrame());
    assert(frames.lastVideoPts() == 3000ms);
    assert(std::ranges::none_of(sink.snapshot(), hasError));
    player.play();
    assert(sink.waitFor([](const auto& event) {
        return hasState(event, media_sdk::PlayerState::Error);
    }));
    const auto events = sink.snapshot();
    assert(std::ranges::count_if(events, hasError) == 1);
    const auto& error = std::get<media_sdk::ErrorEvent>(firstEventMatching(events, hasError)->payload);
    assert(error.error.message == "Failed to trim audio for accurate seek");
    player.stop();
    assert(sink.waitFor([](const auto& event) {
        return hasState(event, media_sdk::PlayerState::Stopped);
    }));
}

void testStaleVideoStopsPausedPrerollButDoesNotStopPlayback()
{
    const auto samplePath = media_sdk::test::writeVideoBurstMov(16, 5, 16);
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);
    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));
    frames.releaseVideoFrames(media_sdk::DecodeFramePushStatus::StaleGeneration);
    assert(player.seek(3001ms).ok());
    assert(frames.waitForVideoFrame());
    assert(!frames.waitForVideoFrames(2, 100ms));
    assert(frames.audioFrames() == 0);

    // The next playing command must still skip stale frames and reach EOF.
    assert(player.seek(3001ms, media_sdk::SeekPlaybackMode::ResumePlayback).ok());
    assert(sink.waitFor(hasEof));
    assert(frames.videoFrames() > 2);
    assert(std::ranges::none_of(sink.snapshot(), hasError));
    player.stop();
    assert(sink.waitFor([](const auto& event) {
        return hasState(event, media_sdk::PlayerState::Stopped);
    }));
}

void testFailedSeekPushStopsDelivery(media_sdk::DecodeFramePushStatus status, bool failAudio)
{
    const auto samplePath = media_sdk::test::writeVideoBurstMov(16, 25, 16, true);
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);
    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));
    frames.blockVideoFrames();
    if (failAudio) {
        player.play();
        assert(frames.waitForBlockedVideoFrame());
        frames.blockAudioFrames();
    }
    assert(player.seek(1280ms, media_sdk::SeekPlaybackMode::ResumePlayback, 42).ok());
    if (failAudio) {
        player.pause();
        frames.releaseVideoFrames();
        assert(frames.waitForBlockedAudioFrame());
        frames.releaseAudioFrames(status);
        // A failed audio push must not be followed by a tail video push.
        assert(!frames.waitForVideoFrames(2, 100ms));
    } else {
        assert(frames.waitForBlockedVideoFrame());
        frames.releaseVideoFrames(status);
    }
    player.stop();
    assert(sink.waitFor([](const auto& event) {
        return hasState(event, media_sdk::PlayerState::Stopped);
    }));
    const auto events = sink.snapshot();
    assert(frames.videoFrames() == 1);
    assert(std::ranges::none_of(events, hasEof));
    assert(std::ranges::any_of(events, hasError) == (status == media_sdk::DecodeFramePushStatus::Closed));
}

void testSeekDoesNotPushAudioBeforeTarget()
{
    const auto samplePath = writeTinyWav();
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);

    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));

    assert(player.seek(100ms).ok());
    assert(frames.waitForAudioFrame());

    assert(frames.lastAudioPts() >= 100ms);

    player.stop();
}

void testSeekEmitsAudioPositionWhenTargetFrameReachesDeliveryBoundary()
{
    const auto samplePath = writeTinyWav();
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);

    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));

    frames.blockAudioFrames();
    assert(player.seek(100ms).ok());
    assert(frames.waitForBlockedAudioFrame());
    assert(sink.waitFor(hasPositionChanged, 100ms));

    frames.releaseAudioFrames();
    assert(sink.waitFor([](const media_sdk::PlayerEvent& event) {
        return hasSeekCompletedAtOrAfter(event, 100ms);
    }));

    player.stop();
}

void testPausedVideoSeekPrerollSkipsAudioBackpressure()
{
    const auto samplePath = writeAudioFirstVideoSample();
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);

    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));

    frames.blockAudioFrames();
    assert(player.seek(0ms).ok());

    assert(sink.waitFor([](const media_sdk::PlayerEvent& event) {
        return hasSeekCompletedAtOrAfter(event, 0ms);
    }));
    assert(frames.waitForVideoFrame(500ms));
    assert(!frames.waitForBlockedAudioFrame(100ms));

    frames.releaseAudioFrames();
    player.stop();
}

void testPlayingSeekDiscardLimitKeepsFilteringUntilTargetAudio()
{
    const auto samplePath = writeTinyWav();
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::PlayerConfig config;
    config.accurateSeekMaxDiscardedAudioFrames = 1;
    media_sdk::Player player(config, sink, frames);

    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));

    frames.blockAudioFrames();
    player.play();
    assert(frames.waitForBlockedAudioFrame());

    assert(player.seek(300ms).ok());
    frames.releaseAudioFrames();

    assert(sink.waitFor([](const media_sdk::PlayerEvent& event) {
        return hasSeekCompletedAtOrAfter(event, 300ms);
    }));
    assert(frames.waitForAudioFrames(2));
    assert(frames.lastAudioPts() >= 300ms);

    player.stop();
}

void testBurstSeekCoalescesQueuedRequestsBeforeDecodeResumes()
{
    const auto samplePath = writeTinyWav();
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);

    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));

    frames.blockAudioFrames();
    player.play();
    assert(frames.waitForBlockedAudioFrame());

    assert(player.seek(100ms, media_sdk::SeekPlaybackMode::PreservePlaybackState, 101).ok());
    assert(player.seek(150ms, media_sdk::SeekPlaybackMode::PreservePlaybackState, 102).ok());
    assert(player.seek(200ms, media_sdk::SeekPlaybackMode::PreservePlaybackState, 103).ok());

    frames.releaseAudioFrames();

    assert(sink.waitFor([](const media_sdk::PlayerEvent& event) {
        return hasSeekCompletedAtOrAfter(event, 200ms);
    }));
    // Completion precedes the new push. Wait for the unblocked frame and its replacement.
    assert(frames.waitForAudioFrames(2));

    player.stop();

    const auto events = sink.snapshot();
    int seekCompletedCount = 0;
    std::chrono::milliseconds lastSeekPosition { 0 };
    for (const auto& event : events)
    {
        if (const auto* payload = std::get_if<media_sdk::SeekCompletedEvent>(&event.payload))
        {
            ++seekCompletedCount;
            lastSeekPosition = payload->position;
        }
    }

    assert(seekCompletedCount == 1);
    assert(lastSeekPosition == 200ms);
    assert(frames.lastAudioPts() >= 200ms);
    const auto* seekCompleted = firstEventMatching(events, [](const media_sdk::PlayerEvent& event) {
        return std::holds_alternative<media_sdk::SeekCompletedEvent>(event.payload);
    });
    assert(seekCompleted);
    const auto* payload = std::get_if<media_sdk::SeekCompletedEvent>(&seekCompleted->payload);
    assert(payload);
    assert(payload->requestedPosition == payload->position);
    assert(payload->requestId == 103);
}

void testPauseDuringPlayingSeekCompletesWithoutPlay(const std::filesystem::path& samplePath,
                                                    bool blockVideo)
{
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);

    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));
    if (blockVideo)
        frames.blockVideoFrames();
    else
        frames.blockAudioFrames();
    player.play();
    assert(blockVideo ? frames.waitForBlockedVideoFrame() : frames.waitForBlockedAudioFrame());
    const int beforeAudio = frames.audioFrames();
    const int beforeVideo = frames.videoFrames();

    // Queue the seek and subsequent pause together, before the worker can preroll.
    const auto target = blockVideo ? 0ms : 100ms;
    assert(player.seek(target, media_sdk::SeekPlaybackMode::ResumePlayback, 42).ok());
    player.pause();
    player.pause();
    if (blockVideo)
        frames.releaseVideoFrames();
    else
        frames.releaseAudioFrames();
    assert(sink.waitFor([](const auto& event) {
        return event.metadata.generation == 1 && hasState(event, media_sdk::PlayerState::Paused);
    }));
    assert(sink.waitFor([target](const auto& event) {
        const auto* completion = std::get_if<media_sdk::SeekCompletedEvent>(&event.payload);
        return completion && completion->requestId == 42 && completion->requestedPosition == target;
    }));
    if (blockVideo)
        assert(frames.waitForVideoFrames(beforeVideo + 2));
    player.stop();
    assert(sink.waitFor([](const auto& event) {
        return hasState(event, media_sdk::PlayerState::Stopped);
    }));
    // The unblocked frame, one target preview and at most one confirming audio frame.
    if (blockVideo) {
        assert(frames.videoFrames() == beforeVideo + 2);
        assert(frames.audioFrames() <= beforeAudio + 1);
    } else {
        assert(frames.audioFrames() == beforeAudio + 2);
        assert(frames.videoFrames() == beforeVideo);
    }
    const auto events = sink.snapshot();
    assert(std::ranges::none_of(events, hasEof));
    assert(std::ranges::none_of(events, [](const auto& event) {
        return event.metadata.generation == 1 && hasState(event, media_sdk::PlayerState::Playing);
    }));
}

void testStopEmitsStoppedState()
{
    const auto samplePath = writeTinyWav();
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);

    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));
    player.play();
    player.stop();

    assert(sink.waitFor([](const media_sdk::PlayerEvent& event) {
        return hasState(event, media_sdk::PlayerState::Stopped);
    }));
}

void testDecodeWorkerPublishesPerformanceReportsWithoutPerFramePoolMetadata()
{
    const auto samplePath = writeTinyWav();
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::PlayerConfig config;
    config.decodePerformanceReportInterval = 0ms;
    media_sdk::Player player(config, sink, frames);

    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));
    player.play();
    assert(sink.waitFor(hasDecodePerformance));

    const auto events = sink.snapshot();
    const auto* event = firstEventMatching(events, hasDecodePerformance);
    assert(event);
    const auto* report = std::get_if<media_sdk::DecodePerformanceEvent>(&event->payload);
    assert(report);
    assert(report->videoPicturePool.acquireCount == 0);
    assert(report->videoPicturePool.inFlightCount == 0);

    player.stop();
}

void testCancelledFramePushDuringStopDoesNotEmitDecodeError()
{
    const auto samplePath = writeTinyWav();
    const SampleCleanup cleanup { samplePath };
    RecordingSink sink;
    RecordingFrameSink frames;
    media_sdk::Player player({}, sink, frames);

    assert(player.open(samplePath).ok());
    assert(sink.waitFor(hasMediaInfo));

    frames.blockAudioFrames();
    player.play();
    assert(frames.waitForBlockedAudioFrame());

    frames.releaseAudioFrames(media_sdk::DecodeFramePushStatus::Cancelled);
    player.stop();

    assert(sink.waitFor([](const media_sdk::PlayerEvent& event) {
        return hasState(event, media_sdk::PlayerState::Stopped);
    }));

    const auto events = sink.snapshot();
    assert(std::ranges::none_of(events, hasError));
}

} // namespace

int main()
{
    testOpenPlayReachesEof();
    testSeekEmitsPositionAndContinuesPlayback();
    testPausedSeekPrerollsFrameWithoutResumingPlayback();
    testSeekCompletionEmitsWhenTargetFrameReachesDeliveryBoundary();
    testPausedSeekDoesNotPrerollVideoBeforeTarget();
    testPausedSeekPreviewsLastFrameOnlyAtDuration();
    testPauseDuringSeekToDurationPreviewsLastFrameDespiteAudioPadding(false);
    testPauseDuringSeekToDurationPreviewsLastFrameDespiteAudioPadding(true);
    testPausedSeekPreviewsAndResumesWithoutLosingSamples(PauseTiming::BeforeSeek);
    testPausedSeekPreviewsAndResumesWithoutLosingSamples(PauseTiming::BeforeAudio);
    testPausedSeekPreviewsAndResumesWithoutLosingSamples(PauseTiming::DuringAudio);
    testPausedSeekWithManySmallAudioPacketsStillPreviewsSparseVideo();
    testUnsupportedAudioDoesNotPreventPausedVideoPreview();
    testStaleVideoStopsPausedPrerollButDoesNotStopPlayback();
    testFailedSeekPushStopsDelivery(media_sdk::DecodeFramePushStatus::StaleGeneration, true);
    for (auto status : { media_sdk::DecodeFramePushStatus::Cancelled, media_sdk::DecodeFramePushStatus::Closed }) {
        testFailedSeekPushStopsDelivery(status, true);
        testFailedSeekPushStopsDelivery(status, false);
    }
    testSeekDoesNotPushAudioBeforeTarget();
    testSeekEmitsAudioPositionWhenTargetFrameReachesDeliveryBoundary();
    testPausedVideoSeekPrerollSkipsAudioBackpressure();
    testPlayingSeekDiscardLimitKeepsFilteringUntilTargetAudio();
    testBurstSeekCoalescesQueuedRequestsBeforeDecodeResumes();
    testPauseDuringPlayingSeekCompletesWithoutPlay(writeTinyWav(), false);
    testPauseDuringPlayingSeekCompletesWithoutPlay(writeLongGopVideoSample(), true);
    testPauseDuringPlayingSeekCompletesWithoutPlay(writeAudioFirstVideoSample(), true);
    testStopEmitsStoppedState();
    testDecodeWorkerPublishesPerformanceReportsWithoutPerFramePoolMetadata();
    testCancelledFramePushDuringStopDoesNotEmitDecodeError();
    return 0;
}
