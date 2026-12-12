#include "playback/QtRhiVideoPresenter.h"

#include "playback/SdkVideoFrameBridge.h"
#include "video/FFmpegSurface.h"

#include <QThread>

#include <utility>

using media_sdk::runtime::PresentStatus;

QtRhiVideoPresenter::QtRhiVideoPresenter(FFmpegSurface* surface)
{
    if (surface)
        attachSurface(surface);
}

QtRhiVideoPresenter::~QtRhiVideoPresenter()
{
    beginClose();
}

bool QtRhiVideoPresenter::attachSurface(FFmpegSurface* surface)
{
    Q_ASSERT(QThread::currentThread() == thread());
    if (!surface || m_closing || surface->thread() != thread())
        return false;
    if (m_surface == surface)
        return true;

    setSurface(surface);
    const auto bindingId = m_bindingId;
    QPointer<QtRhiVideoPresenter> self(this);
    deliverLatest(false);
    return self && bindingId == m_bindingId;
}

bool QtRhiVideoPresenter::detachSurface(FFmpegSurface* surface)
{
    Q_ASSERT(QThread::currentThread() == thread());
    if (!surface || m_surface != surface)
        return false;

    setSurface(nullptr);
    return true;
}

FFmpegSurface* QtRhiVideoPresenter::surface() const
{
    Q_ASSERT(QThread::currentThread() == thread());
    return m_surface.data();
}

void QtRhiVideoPresenter::setSurface(FFmpegSurface* surface)
{
    disconnect(m_destroyedConnection);
    disconnect(m_failureConnection);
    m_surface = surface;
    // A surviving page may still render a snapshot from a previous presenter.
    static std::atomic_uint64_t nextBindingId { 0 };
    m_bindingId = nextBindingId.fetch_add(1, std::memory_order_relaxed) + 1;
    if (surface) {
        m_destroyedConnection = connect(surface, &QObject::destroyed, this,
                                        [this, bindingId = m_bindingId] {
            // QPointer can already be null when destroyed() arrives.
            if (bindingId != m_bindingId)
                return;
            setSurface(nullptr);
            emit surfaceLost();
        });
        m_failureConnection = connect(surface, &FFmpegSurface::nativeFrameFailed,
                                      this, &QtRhiVideoPresenter::onNativeFrameFailed,
                                      Qt::QueuedConnection);
    }

    const bool nativeSupported = surface && surface->supportsNativeVideoToolboxRendering();
    std::lock_guard lock(m_mutex);
    m_bound = surface != nullptr;
    m_nativeSupported = nativeSupported;
}

void QtRhiVideoPresenter::beginMedia()
{
    Q_ASSERT(QThread::currentThread() == thread());
    if (m_closing)
        return;

    const bool nativeSupported = m_surface && m_surface->supportsNativeVideoToolboxRendering();
    {
        std::lock_guard lock(m_mutex);
        m_nativeSupported = nativeSupported;
        m_nativeFailed = false;
    }
    clear();
}

void QtRhiVideoPresenter::beginClose()
{
    Q_ASSERT(QThread::currentThread() == thread());
    VideoFrameDataPtr retired;
    {
        std::lock_guard lock(m_mutex);
        if (m_closing)
            return;
        m_closing = true;
        retired = std::move(m_latest);
    }
    setSurface(nullptr);
}

media_sdk::runtime::VideoPresenterCapabilities QtRhiVideoPresenter::capabilities() const
{
    std::lock_guard lock(m_mutex);
    media_sdk::runtime::VideoPresenterCapabilities result;
    result.supportsVideoToolboxPixelBuffer = m_nativeSupported && !m_nativeFailed && !m_closing;
    result.supportsCpuYuv = true;
    result.asyncPresent = true;
    result.maxPendingFrames = 1;
    return result;
}

void QtRhiVideoPresenter::setEvents(media_sdk::runtime::IVideoPresenterEvents* events)
{
    Q_UNUSED(events);
}

media_sdk::runtime::PresentResult QtRhiVideoPresenter::present(
    media_sdk::VideoFrame frame,
    media_sdk::runtime::PresentTiming timing)
{
    Q_UNUSED(timing);
    const auto id = m_nextPresentId.fetch_add(1, std::memory_order_relaxed) + 1;
    const bool native = frame.pixelFormat() == media_sdk::PixelFormat::Native
        && frame.nativeHandle().kind == media_sdk::NativeHandleKind::VideoToolboxPixelBuffer;
    quint64 contentId;
    {
        std::lock_guard lock(m_mutex);
        if (m_closing || (native && m_nativeFailed))
            return { id, PresentStatus::Skipped };
        contentId = m_contentId;
    }

    auto converted = makeVideoFrameDataFromSdk(frame);
    bool post;
    bool bound;
    {
        std::lock_guard lock(m_mutex);
        if (m_closing || m_contentId != contentId || (native && m_nativeFailed))
            return { id, PresentStatus::Skipped };
        if (native && m_bound && !m_nativeSupported) {
            // The SDK starts fallback from this return value. Do not notify it twice.
            m_nativeFailed = true;
            return { id, PresentStatus::UnsupportedNativeHandle };
        }
        if (!converted)
            return { id, PresentStatus::Failed };

        m_latest.swap(converted);
        ++m_version;
        bound = m_bound;
        post = requestWakeLocked();
    }
    if (post && !postWake())
        return { id, PresentStatus::Failed };

    // The SDK can consume the preview even while detached. A later bind replays it.
    return { id, bound ? PresentStatus::Presented : PresentStatus::Skipped };
}

void QtRhiVideoPresenter::clear()
{
    VideoFrameDataPtr retired;
    bool post;
    {
        std::lock_guard lock(m_mutex);
        if (m_closing)
            return;

        ++m_contentId;
        ++m_version;
        retired = std::move(m_latest);
        post = requestWakeLocked();
    }
    if (post)
        postWake();
}

bool QtRhiVideoPresenter::requestWakeLocked()
{
    if (!m_bound || m_wakePosted)
        return false;
    m_wakePosted = true;
    return true;
}

bool QtRhiVideoPresenter::postWake()
{
    if (QMetaObject::invokeMethod(this, &QtRhiVideoPresenter::drain, Qt::QueuedConnection))
        return true;
    std::lock_guard lock(m_mutex);
    m_wakePosted = false;
    return false;
}

void QtRhiVideoPresenter::drain()
{
    deliverLatest(true);
}

void QtRhiVideoPresenter::deliverLatest(bool consumeWake)
{
    VideoFrameDataPtr frame;
    quint64 contentId;
    bool incompatible = false;
    {
        std::lock_guard lock(m_mutex);
        // Synchronous replay on attach must leave an already queued wake outstanding.
        if (consumeWake)
            m_wakePosted = false;
        if (m_closing || !m_bound || !m_version
            || (m_deliveredBindingId == m_bindingId && m_deliveredVersion == m_version))
            return;

        m_deliveredBindingId = m_bindingId;
        m_deliveredVersion = m_version;
        contentId = m_contentId;
        frame = m_latest;
        if (frame && frame->native.kind == NativeFrameKind::VideoToolbox) {
            if (m_nativeFailed)
                return;
            incompatible = !m_nativeSupported;
        }
    }

    auto* surface = m_surface.data();
    if (!surface)
        return;
    if (incompatible)
        onNativeFrameFailed(m_bindingId, contentId);
    else if (frame)
        surface->submitFrame(frame, m_bindingId, contentId);
    else
        surface->clear();
}

void QtRhiVideoPresenter::onNativeFrameFailed(quint64 bindingId, quint64 contentId)
{
    if (bindingId != m_bindingId || !m_surface)
        return;
    {
        std::lock_guard lock(m_mutex);
        if (m_closing || m_contentId != contentId || m_nativeFailed)
            return;
        m_nativeFailed = true;
    }
    emit nativeFailure();
}
