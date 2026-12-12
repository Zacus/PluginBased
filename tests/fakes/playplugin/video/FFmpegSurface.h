#pragma once

#include "common/FFmpegUtils.h"

#include <QObject>
#include <QThread>

class FFmpegSurface : public QObject
{
    Q_OBJECT

public:
    using QObject::QObject;

    bool supportsNativeVideoToolboxRendering() const
    {
        capabilityThread = QThread::currentThread();
        return nativeSupported;
    }

    void submitFrame(const VideoFrameDataPtr& frame, quint64 binding, quint64 content)
    {
        deliveryThread = QThread::currentThread();
        ++submissions;
        lastFrame = frame;
        bindingId = binding;
        contentId = content;
        emit frameSubmitted();
    }

    bool nativeSupported = false;
    mutable QThread* capabilityThread = nullptr;
    QThread* deliveryThread = nullptr;
    int submissions = 0;
    int clears = 0;
    VideoFrameDataPtr lastFrame;
    quint64 bindingId = 0;
    quint64 contentId = 0;

public slots:
    void onFrameReady(const VideoFrameDataPtr& frame)
    {
        submitFrame(frame, 0, 0);
    }

    void clear()
    {
        deliveryThread = QThread::currentThread();
        ++clears;
        lastFrame.reset();
    }

signals:
    void frameSubmitted();
    void nativeRenderingFailed();
    void nativeFrameFailed(quint64 bindingId, quint64 contentId);
};
