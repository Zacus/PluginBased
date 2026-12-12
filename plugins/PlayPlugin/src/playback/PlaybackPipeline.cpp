#include "playback/PlaybackPipeline.h"

// PlaybackPipeline keeps Qt-specific presentation objects in PlayPlugin and
// delegates playback orchestration, A/V sync, queues, audio output, and EOF
// semantics to media_sdk::session::PlaybackSession through SdkPlaybackAdapter.

#if defined(Q_OS_APPLE) && !defined(PLAYPLUGIN_TEST_QT_AUDIO)
#include "media_sdk/platform/macos/CoreAudioAudioOutput.h"
#else
#include "playback/QtAudioOutput.h"
#endif
#include "media_sdk/audio/ffmpeg/FfmpegAudioTempoProcessor.h"
#include "media_sdk/runtime/PlaybackRate.h"
#include "playback/QtRhiVideoPresenter.h"
#include "Logger.h"

#include <utility>

PlaybackPipeline::PlaybackPipeline(QObject* parent)
    : PlaybackPipeline({}, parent)
{
}

PlaybackPipeline::PlaybackPipeline(SdkPlaybackSessionFactory factory, QObject* parent)
    : QObject(parent)
    , m_sdkVideoPresenter(std::make_unique<QtRhiVideoPresenter>())
    , m_factory(std::move(factory))
{
    connect(m_sdkVideoPresenter.get(), &QtRhiVideoPresenter::surfaceLost,
            this, &PlaybackPipeline::surfaceLost);
    connect(m_sdkVideoPresenter.get(), &QtRhiVideoPresenter::nativeFailure,
            this, &PlaybackPipeline::onSurfaceNativeRenderingFailed);
}

PlaybackPipeline::~PlaybackPipeline()
{
    beginClose();
    destroySdkRuntimeChain();
}

void PlaybackPipeline::beginClose()
{
    m_sdkVideoPresenter->beginClose();
}

bool PlaybackPipeline::attachSurface(FFmpegSurface* surface)
{
    return m_sdkVideoPresenter->attachSurface(surface);
}

bool PlaybackPipeline::detachSurface(FFmpegSurface* surface)
{
    return m_sdkVideoPresenter->detachSurface(surface);
}

FFmpegSurface* PlaybackPipeline::surface() const
{
    return m_sdkVideoPresenter->surface();
}

void PlaybackPipeline::clearSurface()
{
    m_sdkVideoPresenter->clear();
}

bool PlaybackPipeline::hasOpenSession() const
{
    return m_sdkAdapter && m_sdkAdapter->hasOpenSession();
}

bool PlaybackPipeline::openFile(const QUrl& url)
{
    if (!surface()) {
        emit errorOccurred(tr("No video surface is attached"));
        return false;
    }
    createSdkRuntimeChain();
    if (!m_sdkAdapter) {
        emit errorOccurred(tr("No playback backend is available"));
        return false;
    }
    m_sdkVideoPresenter->beginMedia();
    updateNativeVideoRenderingEnabled();
    return m_sdkAdapter->tryOpenFile(url);
}

void PlaybackPipeline::setPaused(bool paused)
{
    if (m_sdkAdapter)
        m_sdkAdapter->setPaused(paused);
}

void PlaybackPipeline::setVolume(float volume)
{
    m_volume = volume;
    if (m_sdkAdapter)
        m_sdkAdapter->setVolume(volume);
}

void PlaybackPipeline::setMuted(bool muted)
{
    m_muted = muted;
    if (m_sdkAdapter)
        m_sdkAdapter->setMuted(muted);
}

void PlaybackPipeline::setPlaybackRate(double playbackRate)
{
    if (m_sdkAdapter) {
        m_sdkAdapter->setPlaybackRate(playbackRate);
    } else if (media_sdk::runtime::isPlaybackRateSupported(playbackRate)) {
        m_playbackRate = playbackRate;
        emit playbackRateChanged(playbackRate);
    }
}

void PlaybackPipeline::stopComponents()
{
    if (m_sdkAdapter)
        m_sdkAdapter->stopDecoding();
}

void PlaybackPipeline::seek(qint64 positionMs, int generation, bool resumeAfterSeek)
{
    if (m_sdkAdapter)
        m_sdkAdapter->seek(positionMs, generation, resumeAfterSeek);
}

void PlaybackPipeline::onDecoderSeekCompleted(int generation, int serial)
{
    emit seekCompleted(generation, serial);
}

void PlaybackPipeline::onSurfaceNativeRenderingFailed()
{
    disableNativeVideoRenderingAfterFailure(true);
}

void PlaybackPipeline::onSdkNativeRenderingFailed()
{
    disableNativeVideoRenderingAfterFailure(false);
}

void PlaybackPipeline::onSdkPlaybackRateChanged(double playbackRate)
{
    m_playbackRate = playbackRate;
    emit playbackRateChanged(playbackRate);
}

void PlaybackPipeline::disableNativeVideoRenderingAfterFailure(bool notifySdkSession)
{
    if (!m_nativeVideoRenderingEnabled)
        return;

    m_nativeVideoRenderingEnabled = false;
    if (notifySdkSession && m_sdkAdapter)
        m_sdkAdapter->notifyNativeRenderingFailed();
    LOG_WARN("PlaybackPipeline: disabled VideoToolbox native rendering after native render failure");
    emit nativeRenderingFailed();
}

void PlaybackPipeline::createSdkRuntimeChain()
{
    if (m_sdkAdapter)
        return;

    if (m_factory) {
        m_sdkAdapter = std::make_unique<SdkPlaybackAdapter>(
            nullptr, m_sdkVideoPresenter.get(), nullptr, m_factory);
    } else {
        m_audioTempoProcessor =
            std::make_unique<media_sdk::audio::ffmpeg::FfmpegAudioTempoProcessor>();
#if defined(Q_OS_APPLE) && !defined(PLAYPLUGIN_TEST_QT_AUDIO)
        m_sdkAudioOutput = std::make_unique<media_sdk::platform::macos::CoreAudioAudioOutput>();
#else
        m_sdkAudioOutput = std::make_unique<QtAudioOutput>();
#endif
        m_sdkAdapter = std::make_unique<SdkPlaybackAdapter>(
            m_sdkAudioOutput.get(), m_sdkVideoPresenter.get(), m_audioTempoProcessor.get());
    }

    m_sdkAdapter->setVolume(m_volume);
    m_sdkAdapter->setMuted(m_muted);
    m_sdkAdapter->setPlaybackRate(m_playbackRate);
    connect(m_sdkAdapter.get(), &SdkPlaybackAdapter::mediaInfoReady,
            this, &PlaybackPipeline::mediaInfoReady);
    connect(m_sdkAdapter.get(), &SdkPlaybackAdapter::errorOccurred,
            this, &PlaybackPipeline::errorOccurred);
    connect(m_sdkAdapter.get(), &SdkPlaybackAdapter::endOfFile,
            this, &PlaybackPipeline::endOfFile);
    connect(m_sdkAdapter.get(), &SdkPlaybackAdapter::positionChanged,
            this, &PlaybackPipeline::decoderPositionChanged);
    connect(m_sdkAdapter.get(), &SdkPlaybackAdapter::seekCompleted,
            this, &PlaybackPipeline::onDecoderSeekCompleted);
    connect(m_sdkAdapter.get(), &SdkPlaybackAdapter::endOfAudio,
            this, &PlaybackPipeline::endOfAudio);
    connect(m_sdkAdapter.get(), &SdkPlaybackAdapter::endOfVideo,
            this, &PlaybackPipeline::endOfVideo);
    connect(m_sdkAdapter.get(), &SdkPlaybackAdapter::nativeRenderingFailed,
            this, &PlaybackPipeline::onSdkNativeRenderingFailed);
    connect(m_sdkAdapter.get(), &SdkPlaybackAdapter::playbackRateChanged,
            this, &PlaybackPipeline::onSdkPlaybackRateChanged);
}

void PlaybackPipeline::destroySdkRuntimeChain()
{
    if (m_sdkAdapter)
        m_sdkAdapter->stopDecoding();
    m_sdkAdapter.reset();
    m_sdkVideoPresenter.reset();
    m_sdkAudioOutput.reset();
    m_audioTempoProcessor.reset();
}

void PlaybackPipeline::updateNativeVideoRenderingEnabled()
{
    const bool enabled = m_sdkVideoPresenter->capabilities().supportsVideoToolboxPixelBuffer;
    m_nativeVideoRenderingEnabled = enabled;
    m_sdkAdapter->setVideoToolboxDirectRenderingEnabled(enabled);
    LOG_INFO("PlaybackPipeline: SDK VideoToolbox native rendering {}",
             enabled ? "enabled" : "disabled");
}
