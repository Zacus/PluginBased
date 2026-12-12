#pragma once

#include "FFmpegUtils.h"

#include <cassert>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <string>

namespace media_sdk::test {

inline std::filesystem::path writeVideoBurstMov(int frames, int fps, int width, bool padAudio = false,
                                               int sampleRate = 8000)
{
    const auto path = std::filesystem::temp_directory_path()
        / ("media_sdk_burst_" +
           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".mov");
    const auto utf8Path = path.u8string();
    const auto* filename = reinterpret_cast<const char*>(utf8Path.c_str());
    AVFormatContext* out = nullptr;
    assert(avformat_alloc_output_context2(&out, nullptr, "mov", filename) >= 0);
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
    audio->time_base = { 1, sampleRate };
    audio->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    audio->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
    audio->codecpar->sample_rate = sampleRate;
    audio->codecpar->ch_layout = AV_CHANNEL_LAYOUT_MONO;
    audio->codecpar->bits_per_coded_sample = 16;
    audio->codecpar->block_align = 2;
    assert(avio_open(&out->pb, filename, AVIO_FLAG_WRITE) >= 0);
    // Keep the extra sample in the movie timeline (125 µs at the default 8 kHz).
    AVDictionary* options = nullptr;
    if (padAudio)
        assert(av_dict_set_int(&options, "movie_timescale", sampleRate, 0) >= 0);
    assert(avformat_write_header(out, &options) >= 0);
    av_dict_free(&options);
    // Deliberately retain file order V...V A...A for two bursts.
    for (int burst = 0; burst < 2; ++burst) {
        for (auto* stream : { video, audio }) {
            for (int i = 0; i < frames; ++i) {
                auto packet = media_sdk::makePacket();
                const int samples = sampleRate / fps + (padAudio && burst == 1 && i == frames - 1 ? 1 : 0);
                const int bytes = stream == video ? width * width * 3 : samples * 2;
                assert(av_new_packet(packet.get(), bytes) >= 0);
                const int sequence = burst * frames + i;
                std::memset(packet->data, sequence, packet->size);
                packet->stream_index = stream->index;
                packet->pts = packet->dts = av_rescale_q(sequence, { 1, fps }, stream->time_base);
                packet->duration = stream == video
                    ? av_rescale_q(1, { 1, fps }, stream->time_base)
                    : samples;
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

} // namespace media_sdk::test
