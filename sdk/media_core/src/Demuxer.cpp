#include "Demuxer.h"

#include "HardwareDecoderFactory.h"

#include <chrono>
#include <deque>
#include <string_view>
#include <utility>

namespace media_sdk {
namespace {

Result<OpenedMedia> failure(MediaErrorCode code, std::string message, std::string detail = {})
{
    return Result<OpenedMedia>::failure({ code, std::move(message), std::move(detail) });
}

Result<OpenedMedia> success(OpenedMedia media)
{
    return Result<OpenedMedia>::success(std::move(media));
}

} // namespace

// File order in MOV can place a full second of video ahead of its matching audio.
// The single decode worker must reach the audio before the runtime video queue fills.
struct OpenedMedia::PacketReadAhead {
    static constexpr std::size_t maxPackets = 128;
    static constexpr std::size_t maxBytes = 8 * 1024 * 1024;
    static std::size_t packetBytes(const AVPacket& packet)
    {
        auto size = packet.buf ? packet.buf->size : static_cast<std::size_t>(packet.size);
        for (int i = 0; i < packet.side_data_elems; ++i) {
            if (size > maxBytes || packet.side_data[i].size > maxBytes - size)
                return maxBytes + 1;
            size += packet.side_data[i].size;
        }
        return size;
    }

    int takeInput(AVPacket* packet)
    {
        av_packet_move_ref(packet, input.get());
        input.reset();
        return 0;
    }

    std::deque<AVPacketPtr> pending;
    std::size_t bytes = 0;
    AVPacketPtr input;
    int status = 0;
};

OpenedMedia::OpenedMedia() = default;

OpenedMedia::~OpenedMedia()
{
    resetVideoDecoder();
}

OpenedMedia::OpenedMedia(OpenedMedia&& other) noexcept
    : formatContext(std::move(other.formatContext))
    , videoCodecContext(std::move(other.videoCodecContext))
    , audioCodecContext(std::move(other.audioCodecContext))
    , hardwareDecoder(std::move(other.hardwareDecoder))
    , decoderBufferPool(std::move(other.decoderBufferPool))
    , videoStreamIndex(other.videoStreamIndex)
    , audioStreamIndex(other.audioStreamIndex)
    , info(std::move(other.info))
    , audioChannelLayoutMask(other.audioChannelLayoutMask)
    , audioSampleFormat(other.audioSampleFormat)
    , activeVideoDecoderName(std::move(other.activeVideoDecoderName))
    , m_readAhead(std::move(other.m_readAhead))
{
    other.videoStreamIndex = -1;
    other.audioStreamIndex = -1;
}

OpenedMedia& OpenedMedia::operator=(OpenedMedia&& other) noexcept
{
    if (this == &other)
        return *this;

    resetVideoDecoder();
    formatContext = std::move(other.formatContext);
    videoCodecContext = std::move(other.videoCodecContext);
    audioCodecContext = std::move(other.audioCodecContext);
    hardwareDecoder = std::move(other.hardwareDecoder);
    decoderBufferPool = std::move(other.decoderBufferPool);
    videoStreamIndex = other.videoStreamIndex;
    audioStreamIndex = other.audioStreamIndex;
    info = std::move(other.info);
    audioChannelLayoutMask = other.audioChannelLayoutMask;
    audioSampleFormat = other.audioSampleFormat;
    activeVideoDecoderName = std::move(other.activeVideoDecoderName);
    m_readAhead = std::move(other.m_readAhead);
    other.videoStreamIndex = -1;
    other.audioStreamIndex = -1;
    return *this;
}

void OpenedMedia::resetVideoDecoder() noexcept
{
    if (decoderBufferPool) {
        AVCodecContext* context = videoCodecContext.release();
        decoderBufferPool->freeAttachedContext(context);
    } else {
        videoCodecContext.reset();
    }
    decoderBufferPool.reset();
    hardwareDecoder.reset();
}

int OpenedMedia::readPacket(AVPacket* packet)
{
    if (!m_readAhead)
        return av_read_frame(formatContext.get(), packet);

    auto& buffer = *m_readAhead;
    auto* context = formatContext.get();
    // The FIFO contains one stream only. Compare its head to the next packet of
    // the other stream, never changing decode order within either stream.
    while (buffer.status >= 0 && buffer.pending.size() < PacketReadAhead::maxPackets) {
        if (!buffer.input) {
            buffer.input = makePacket();
            if (!buffer.input)
                return AVERROR(ENOMEM);
            buffer.status = av_read_frame(context, buffer.input.get());
            if (buffer.status < 0) {
                buffer.input.reset();
                break;
            }
        }

        const auto& next = *buffer.input;
        if (next.stream_index != videoStreamIndex && next.stream_index != audioStreamIndex)
            return buffer.takeInput(packet);
        if (!buffer.pending.empty()) {
            const auto& head = *buffer.pending.front();
            if (head.stream_index != next.stream_index) {
                if (head.dts == AV_NOPTS_VALUE || next.dts == AV_NOPTS_VALUE ||
                    av_compare_ts(head.dts, context->streams[head.stream_index]->time_base,
                                  next.dts, context->streams[next.stream_index]->time_base) <= 0) {
                    break;
                }
                return buffer.takeInput(packet);
            }
        }
        // An oversized input stays outside the FIFO until prior packets drain.
        const auto size = PacketReadAhead::packetBytes(next);
        if (size > PacketReadAhead::maxBytes - buffer.bytes)
            break;
        buffer.bytes += size;
        buffer.pending.push_back(std::move(buffer.input));
    }

    if (!buffer.pending.empty()) {
        buffer.bytes -= PacketReadAhead::packetBytes(*buffer.pending.front());
        av_packet_move_ref(packet, buffer.pending.front().get());
        buffer.pending.pop_front();
        return 0;
    }
    return buffer.input ? buffer.takeInput(packet) : buffer.status;
}

void OpenedMedia::clearReadAhead()
{
    if (m_readAhead)
        *m_readAhead = {};
}

Result<OpenedMedia> Demuxer::open(const std::filesystem::path& path,
                                  DemuxerOptions options) const
{
    OpenedMedia media;
    AVFormatContext* rawFormatContext = nullptr;
    // FFmpeg takes UTF-8 even when the native filesystem uses UTF-16.
    const auto utf8Path = path.u8string();
    const auto* pathString = reinterpret_cast<const char*>(utf8Path.c_str());
    int ret = avformat_open_input(&rawFormatContext, pathString, nullptr, nullptr);
    if (ret < 0)
    {
        return failure(MediaErrorCode::OpenFailed,
                       "Failed to open media input",
                       avErrorString(ret));
    }
    media.formatContext.reset(rawFormatContext);

    ret = avformat_find_stream_info(media.formatContext.get(), nullptr);
    if (ret < 0)
    {
        return failure(MediaErrorCode::StreamInfoFailed,
                       "Failed to read media stream information",
                       avErrorString(ret));
    }

    media.info.duration = media.formatContext->duration != AV_NOPTS_VALUE
        ? std::chrono::milliseconds(media.formatContext->duration / 1000)
        : std::chrono::milliseconds { 0 };
    media.info.formatName = media.formatContext->iformat && media.formatContext->iformat->long_name
        ? media.formatContext->iformat->long_name
        : "unknown";

    openVideoStream(media, options);
    openAudioStream(media);

    if (media.videoStreamIndex < 0 && media.audioStreamIndex < 0)
    {
        return failure(MediaErrorCode::UnsupportedFormat,
                       "No decodable audio or video stream found");
    }

    const auto* context = media.formatContext.get();
    const auto* protocol = avio_find_protocol_name(pathString);
    if (media.videoStreamIndex >= 0 && media.audioStreamIndex >= 0
        && context->pb && (context->pb->seekable & AVIO_SEEKABLE_NORMAL)
        && protocol && std::string_view(protocol) == "file"
        && context->iformat && std::string_view(context->iformat->name).starts_with("mov,")) {
        media.m_readAhead = std::make_unique<OpenedMedia::PacketReadAhead>();
    }
    return success(std::move(media));
}

bool Demuxer::openVideoStream(OpenedMedia& media, const DemuxerOptions& options) const
{
    media.videoStreamIndex =
        av_find_best_stream(media.formatContext.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (media.videoStreamIndex < 0)
        return false;

    AVStream* stream = media.formatContext->streams[media.videoStreamIndex];
    const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!codec)
    {
        media.videoStreamIndex = -1;
        return false;
    }

    AVCodecContext* context = createCodecContext(stream, codec);
    if (!context)
    {
        media.videoStreamIndex = -1;
        return false;
    }

    auto hardwareDecoder = options.enableHardwareDecode
        ? createHardwareDecoderBackend(codec, stream->codecpar->codec_id)
        : nullptr;
    if (hardwareDecoder && !hardwareDecoder->configureContext(context))
        hardwareDecoder.reset();

    std::shared_ptr<DecoderBufferPool> decoderBufferPool;
    const auto attachDecoderBufferPool = [&] {
        if (!options.enableDecoderBufferPool || hardwareDecoder)
            return;
        auto candidate = std::make_shared<DecoderBufferPool>();
        if (candidate->attach(context))
            decoderBufferPool = std::move(candidate);
    };
    const auto releaseContext = [&] {
        if (decoderBufferPool) {
            decoderBufferPool->freeAttachedContext(context);
        } else {
            avcodec_free_context(&context);
        }
        decoderBufferPool.reset();
    };

    attachDecoderBufferPool();

    int ret = avcodec_open2(context, codec, nullptr);
    if (ret < 0 && hardwareDecoder)
    {
        releaseContext();
        hardwareDecoder.reset();

        context = createCodecContext(stream, codec);
        if (!context)
        {
            media.videoStreamIndex = -1;
            return false;
        }
        attachDecoderBufferPool();
        ret = avcodec_open2(context, codec, nullptr);
    }
    if (ret < 0)
    {
        releaseContext();
        media.videoStreamIndex = -1;
        return false;
    }

    media.videoCodecContext.reset(context);
    media.hardwareDecoder = std::move(hardwareDecoder);
    media.decoderBufferPool = std::move(decoderBufferPool);
    media.info.width = context->width;
    media.info.height = context->height;
    const AVRational frameRate = stream->avg_frame_rate;
    media.info.fps = frameRate.den > 0 ? av_q2d(frameRate) : 0.0;
    media.activeVideoDecoderName = media.hardwareDecoder
        ? std::string(media.hardwareDecoder->name())
        : "software";
    return true;
}

bool Demuxer::openAudioStream(OpenedMedia& media) const
{
    media.audioStreamIndex =
        av_find_best_stream(media.formatContext.get(), AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (media.audioStreamIndex < 0)
        return false;

    AVStream* stream = media.formatContext->streams[media.audioStreamIndex];
    const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!codec)
    {
        media.audioStreamIndex = -1;
        return false;
    }

    AVCodecContext* context = createCodecContext(stream, codec);
    if (!context)
    {
        media.audioStreamIndex = -1;
        return false;
    }

    const int ret = avcodec_open2(context, codec, nullptr);
    if (ret < 0)
    {
        avcodec_free_context(&context);
        media.audioStreamIndex = -1;
        return false;
    }

    media.audioCodecContext.reset(context);
    media.info.channels = context->ch_layout.nb_channels;
    media.info.sampleRate = context->sample_rate;
    media.audioChannelLayoutMask =
        context->ch_layout.order == AV_CHANNEL_ORDER_NATIVE
            ? static_cast<std::uint64_t>(context->ch_layout.u.mask)
            : 0;
    media.info.channelLayoutMask = media.audioChannelLayoutMask;
    media.audioSampleFormat = static_cast<int>(context->sample_fmt);
    return true;
}

AVCodecContext* Demuxer::createCodecContext(AVStream* stream, const AVCodec* codec) const
{
    AVCodecContext* context = avcodec_alloc_context3(codec);
    if (!context)
        return nullptr;

    const int ret = avcodec_parameters_to_context(context, stream->codecpar);
    if (ret < 0)
    {
        avcodec_free_context(&context);
        return nullptr;
    }

    context->thread_count = 0;
    return context;
}

} // namespace media_sdk
