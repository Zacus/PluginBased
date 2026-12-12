#pragma once

#include "media_sdk/runtime/VideoPresenter.h"

#include <QObject>
#include <QPointer>

#include <atomic>
#include <memory>
#include <mutex>

class FFmpegSurface;
struct VideoFrameData;
using VideoFrameDataPtr = std::shared_ptr<VideoFrameData>;

class QtRhiVideoPresenter final : public QObject, public media_sdk::runtime::IVideoPresenter
{
    Q_OBJECT

public:
    explicit QtRhiVideoPresenter(FFmpegSurface* surface = nullptr);
    ~QtRhiVideoPresenter() override;

    // GUI thread only. Stop the old producer before beginning a new media session.
    bool attachSurface(FFmpegSurface* surface);
    bool detachSurface(FFmpegSurface* surface);
    FFmpegSurface* surface() const;
    void beginMedia();
    void beginClose();

    media_sdk::runtime::VideoPresenterCapabilities capabilities() const override;
    void setEvents(media_sdk::runtime::IVideoPresenterEvents* events) override;
    media_sdk::runtime::PresentResult present(
        media_sdk::VideoFrame frame,
        media_sdk::runtime::PresentTiming timing) override;
    void clear() override;

signals:
    void surfaceLost();
    void nativeFailure();

private:
    void setSurface(FFmpegSurface* surface);
    void onNativeFrameFailed(quint64 bindingId, quint64 contentId);
    bool requestWakeLocked();
    bool postWake();
    void drain();
    void deliverLatest(bool consumeWake);

    // Only the GUI thread observes the target, its connections and delivery history.
    QPointer<FFmpegSurface> m_surface;
    QMetaObject::Connection m_destroyedConnection;
    QMetaObject::Connection m_failureConnection;
    quint64 m_bindingId = 0;
    quint64 m_deliveredBindingId = 0;
    quint64 m_deliveredVersion = 0;

    std::atomic_uint64_t m_nextPresentId { 0 };
    // Shared with SDK workers. Never call the surface or release storage under this lock.
    mutable std::mutex m_mutex;
    VideoFrameDataPtr m_latest;
    quint64 m_contentId = 1;
    quint64 m_version = 0;
    bool m_bound = false;
    bool m_nativeSupported = false;
    bool m_nativeFailed = false;
    bool m_wakePosted = false;
    bool m_closing = false;
};
