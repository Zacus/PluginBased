#include "DecodePerformance.h"
#include "Demuxer.h"
#include "FFmpegUtils.h"
#include "StreamDecoder.h"
#include "media_sdk/PlayerConfig.h"

#include <cassert>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

using namespace std::chrono_literals;

namespace {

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
    const int frameCount = sampleRate / 4;
    const int dataBytes = frameCount * channels * (bitsPerSample / 8);

    const auto path = std::filesystem::temp_directory_path()
        / ("media_sdk_core_stage4_" +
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
        const auto sample = static_cast<std::int16_t>(std::sin(phase) * 12000.0);
        writeLe16(out, static_cast<std::uint16_t>(sample));
    }

    return path;
}

void testDemuxerOpensFileAndStreamDecoderReadsFrame()
{
    const auto samplePath = writeTinyWav();

    media_sdk::Demuxer demuxer;
    auto opened = demuxer.open(samplePath);
    assert(opened.ok());

    auto& media = opened.value();
    assert(media.audioStreamIndex >= 0);
    assert(media.videoStreamIndex < 0);
    assert(media.info.sampleRate == 8000);
    assert(media.info.channels == 1);
    assert(media.info.duration >= 200ms);
    assert(!media.info.formatName.empty());
    assert(media.audioCodecContext);
    assert(media.formatContext);

    media_sdk::StreamDecoder decoder;
    auto packet = media_sdk::makePacket();
    int decodedFrames = 0;
    std::int64_t firstPts = AV_NOPTS_VALUE;

    while (av_read_frame(media.formatContext.get(), packet.get()) >= 0)
    {
        if (packet->stream_index == media.audioStreamIndex)
        {
            const auto result = decoder.sendPacket(
                media.audioCodecContext.get(),
                packet.get(),
                media.formatContext->streams[media.audioStreamIndex]->time_base,
                [&](media_sdk::AVFramePtr frame) {
                    ++decodedFrames;
                    if (firstPts == AV_NOPTS_VALUE)
                        firstPts = frame->pts;
                    return media_sdk::StreamDecoder::FrameHandlerStatus::Continue;
                });
            assert(result.ok());
        }

        av_packet_unref(packet.get());
        if (decodedFrames > 0)
            break;
    }

    const auto flushed = decoder.flush(
        media.audioCodecContext.get(),
        media.formatContext->streams[media.audioStreamIndex]->time_base,
        [&](media_sdk::AVFramePtr frame) {
            ++decodedFrames;
            if (firstPts == AV_NOPTS_VALUE)
                firstPts = frame->pts;
            return media_sdk::StreamDecoder::FrameHandlerStatus::Continue;
        });
    assert(flushed.ok());
    assert(decodedFrames > 0);
    assert(firstPts != AV_NOPTS_VALUE);

    media = {};
    std::filesystem::remove(samplePath);
}

std::filesystem::path writeVideoBurstMov(int frames, int fps, int width)
{
    const auto path = std::filesystem::temp_directory_path()
        / ("media_sdk_burst_" +
           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".mov");
    AVFormatContext* out = nullptr;
    assert(avformat_alloc_output_context2(&out, nullptr, "mov", path.string().c_str()) >= 0);
    auto* video = avformat_new_stream(out, nullptr);
    assert(video);
    video->time_base = { 1, fps };
    video->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    video->codecpar->codec_id = AV_CODEC_ID_RAWVIDEO;
    video->codecpar->format = AV_PIX_FMT_RGB24;
    video->codecpar->width = width;
    video->codecpar->height = width;
    auto* audio = avformat_new_stream(out, nullptr);
    assert(audio);
    audio->time_base = { 1, 8000 };
    audio->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    audio->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
    audio->codecpar->sample_rate = 8000;
    audio->codecpar->ch_layout = AV_CHANNEL_LAYOUT_MONO;
    audio->codecpar->bits_per_coded_sample = 16;
    audio->codecpar->block_align = 2;
    assert(avio_open(&out->pb, path.string().c_str(), AVIO_FLAG_WRITE) >= 0);
    assert(avformat_write_header(out, nullptr) >= 0);
    // Deliberately retain file order V...V A...A for two bursts.
    for (int burst = 0; burst < 2; ++burst) {
        for (auto* stream : { video, audio }) {
            for (int i = 0; i < frames; ++i) {
                auto packet = media_sdk::makePacket();
                const int bytes = stream == video ? width * width * 3 : 8000 / fps * 2;
                assert(av_new_packet(packet.get(), bytes) >= 0);
                const int sequence = burst * frames + i;
                std::memset(packet->data, sequence, packet->size);
                packet->stream_index = stream->index;
                packet->pts = packet->dts = av_rescale_q(sequence, { 1, fps }, stream->time_base);
                packet->duration = av_rescale_q(1, { 1, fps }, stream->time_base);
                packet->flags = AV_PKT_FLAG_KEY;
                assert(av_write_frame(out, packet.get()) >= 0);
            }
        }
    }
    assert(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    return path;
}

void checkVideoBurst(int frames, int fps, int width, bool expectInterleaving)
{
    const auto path = writeVideoBurstMov(frames, fps, width);
    media_sdk::Demuxer demuxer;
    auto opened = demuxer.open(path);
    assert(opened.ok());
    auto& media = opened.value();
    assert(media.audioStreamIndex >= 0 && media.videoStreamIndex >= 0);
    auto packet = media_sdk::makePacket();
    int videoCount = 0;
    int audioSamples = 0;
    int result = 0;
    while ((result = media.readPacket(packet.get())) >= 0) {
        if (packet->stream_index == media.videoStreamIndex) {
            assert(packet->data[0] == static_cast<std::uint8_t>(videoCount));
            // Eight video slots cannot absorb a 16-frame burst before the audio clock advances.
            if (expectInterleaving)
                assert(videoCount * 8000 / fps <= audioSamples);
            ++videoCount;
        } else {
            assert(packet->stream_index == media.audioStreamIndex);
            assert(packet->dts == audioSamples);
            audioSamples += packet->size / 2;
        }
        av_packet_unref(packet.get());
    }
    assert(result == AVERROR_EOF && videoCount == 2 * frames);
    assert(audioSamples == videoCount * 8000 / fps);

    for (int i = 0; i < 2; ++i) {
        assert(av_seek_frame(media.formatContext.get(), media.videoStreamIndex, 0,
                             AVSEEK_FLAG_BACKWARD) >= 0);
        media.clearReadAhead();
        assert(media.readPacket(packet.get()) >= 0);
        assert(packet->dts == 0);
        av_packet_unref(packet.get());
        assert(media.readPacket(packet.get()) >= 0);
        if (expectInterleaving)
            assert(packet->dts == 0);
        av_packet_unref(packet.get());
    }
    media = {};
    std::filesystem::remove(path);
}

void testInterleavingPreservesPacketOrder()
{
    checkVideoBurst(16, 25, 16, true);
    // When the packet count or byte budget runs out, still deliver all packets in stream order.
    checkVideoBurst(160, 200, 16, false);
    checkVideoBurst(16, 25, 512, false);
}

void testDemuxerReportsMissingFile()
{
    media_sdk::Demuxer demuxer;
    const auto opened = demuxer.open(std::filesystem::path("/definitely/not/a/media/file.wav"));
    assert(!opened.ok());
    assert(opened.error().code == media_sdk::MediaErrorCode::OpenFailed);
    assert(!opened.error().message.empty());
}

void testOpenedMediaMovesAndClosesCodecBeforeDecoderPool()
{
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    assert(codec);
    media_sdk::OpenedMedia media;
    media.videoCodecContext.reset(avcodec_alloc_context3(codec));
    assert(media.videoCodecContext);
    media.videoCodecContext->codec_type = AVMEDIA_TYPE_VIDEO;
    media.videoCodecContext->codec_id = AV_CODEC_ID_H264;
    media.videoCodecContext->pix_fmt = AV_PIX_FMT_YUV420P;
    media.videoCodecContext->width = 64;
    media.videoCodecContext->height = 48;
    media.videoCodecContext->thread_count = 4;
    media.videoCodecContext->thread_type = FF_THREAD_FRAME;
    media.decoderBufferPool = std::make_shared<media_sdk::DecoderBufferPool>();
    assert(media.decoderBufferPool->attach(media.videoCodecContext.get()));
    assert(avcodec_open2(
        media.videoCodecContext.get(),
        media.videoCodecContext->codec,
        nullptr) == 0);

    auto frame = media_sdk::makeFrame();
    assert(frame);
    frame->format = AV_PIX_FMT_YUV420P;
    frame->width = 64;
    frame->height = 48;
    assert(media.videoCodecContext->get_buffer2(
        media.videoCodecContext.get(), frame.get(), AV_GET_BUFFER_FLAG_REF) == 0);
    frame->data[0][0] = 0x4a;

    auto diagnosticsLease = media.decoderBufferPool;
    media_sdk::OpenedMedia moved(std::move(media));
    assert(moved.decoderBufferPool == diagnosticsLease);
    media_sdk::OpenedMedia assigned;
    assigned = std::move(moved);
    assert(assigned.decoderBufferPool == diagnosticsLease);
    assigned = {};

    assert(frame->data[0][0] == 0x4a);
    assert(diagnosticsLease->stats().pooledFrameCount == 1);
}

void testDecoderBufferPoolPolicyDefaultsToEnabled()
{
    assert(media_sdk::PlayerConfig {}.enableDecoderBufferPool);
    assert(media_sdk::DemuxerOptions {}.enableDecoderBufferPool);

    media_sdk::PlayerConfig disabled;
    disabled.enableDecoderBufferPool = false;
    assert(!disabled.enableDecoderBufferPool);
}

void testDecodePerformanceCreatesThrottledReportWithoutQt()
{
    media_sdk::DecodePerformanceLogger logger(2s);
    const auto start = std::chrono::steady_clock::time_point {};
    logger.reset(start);
    auto& stats = logger.stats();
    stats.decodedVideoFrames = 4;
    stats.transferredVideoFrames = 2;
    stats.transferTotalUs = 300;
    stats.transferMaxUs = 200;
    stats.normalizedVideoFrames = 3;
    stats.videoPicturePoolAcquireCount = 8;
    stats.videoPicturePoolReuseCount = 5;
    stats.videoPicturePoolAllocationCount = 3;
    stats.videoPicturePoolHighWatermark = 2;
    stats.videoPicturePoolRetainedCount = 3;
    stats.videoPicturePoolInFlightCount = 1;
    stats.normalizeTotalUs = 600;
    stats.normalizeMaxUs = 250;
    stats.framePushAccepted = 5;
    stats.framePushBackpressured = 2;
    stats.framePushWaitCount = 2;
    stats.framePushWaitUs = 90;
    stats.framePushMaxWaitUs = 60;
    stats.sourcePixelFormat = AV_PIX_FMT_YUV420P;
    stats.cpuPixelFormat = AV_PIX_FMT_RGB24;

    const auto early = logger.maybeCreateReport("software", start + 1500ms);
    assert(!early.has_value());

    const auto report = logger.maybeCreateReport("software", start + 2500ms);
    assert(report.has_value());
    assert(report->decoderName == "software");
    assert(report->stats.decodedVideoFrames == 4);
    assert(report->stats.framePushAccepted == 5);
    assert(report->stats.framePushBackpressured == 2);
    assert(report->stats.framePushWaitCount == 2);
    assert(report->framePushAverageWaitUs == 45);
    assert(report->stats.framePushMaxWaitUs == 60);
    assert(report->transferAverageUs == 150);
    assert(report->normalizeAverageUs == 200);
    assert(report->stats.videoPicturePoolAcquireCount == 8);
    assert(report->stats.videoPicturePoolReuseCount == 5);
    assert(report->stats.videoPicturePoolAllocationCount == 3);
    assert(report->stats.videoPicturePoolHighWatermark == 2);
    assert(report->stats.videoPicturePoolRetainedCount == 3);
    assert(report->stats.videoPicturePoolInFlightCount == 1);
    assert(report->sourcePixelFormatName == "yuv420p");
    assert(report->cpuPixelFormatName == "rgb24");
    assert(logger.stats().decodedVideoFrames == 0);
    assert(logger.stats().framePushAccepted == 0);
    assert(logger.stats().videoPicturePoolAcquireCount == 0);
}

void testDecodePerformanceReportsFramePushOnlyActivity()
{
    media_sdk::DecodePerformanceLogger logger(2s);
    const auto start = std::chrono::steady_clock::time_point {};
    logger.reset(start);
    auto& stats = logger.stats();
    stats.framePushAccepted = 2;
    stats.framePushStale = 1;

    const auto report = logger.maybeCreateReport("audio-only", start + 2500ms);
    assert(report.has_value());
    assert(report->decoderName == "audio-only");
    assert(report->stats.decodedVideoFrames == 0);
    assert(report->stats.framePushAccepted == 2);
    assert(report->stats.framePushStale == 1);
}

} // namespace

int main()
{
    testDemuxerOpensFileAndStreamDecoderReadsFrame();
    testInterleavingPreservesPacketOrder();
    testDemuxerReportsMissingFile();
    testOpenedMediaMovesAndClosesCodecBeforeDecoderPool();
    testDecoderBufferPoolPolicyDefaultsToEnabled();
    testDecodePerformanceCreatesThrottledReportWithoutQt();
    testDecodePerformanceReportsFramePushOnlyActivity();
    return 0;
}
