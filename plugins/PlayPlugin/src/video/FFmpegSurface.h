/*
 * @Author: zs
 * @Date: 2026-04-07 15:41:46
 * @LastEditors: zs
 * @LastEditTime: 2026-05-07 16:35:19
 * @FilePath: /PluginBased/plugins/PlayPlugin/src/video/FFmpegSurface.h
 * @Description:
 *
 * Copyright (c) 2026 by zs, All Rights Reserved.
 */
#pragma once

#include "common/FFmpegUtils.h"

#include <atomic>
#include <cstdint>
#include <QMutex>
#include <QQmlEngine>
#include <QQuickItem>

struct FFmpegSurfaceDiagnostics
{
    std::uint64_t nativeTextureCreated = 0;
    std::uint64_t nativeTextureDrawn = 0;
    std::uint64_t cpuTransferred = 0;
    std::uint64_t cpuMemcpy = 0;
};

/**
 * @brief FFmpegSurface — QML 视频渲染组件
 *
 * 继承 QQuickItem，重写 updatePaintNode，在 Scene Graph 中把 YUV plane
 * 作为纹理交给 shader 采样上屏，避免 CPU 侧 swscale + QImage 转换。
 *
 * 使用方式（QML）：
 *   FFmpegSurface {
 *       id: videoSurface
 *       anchors.fill: parent
 *   }
 * 主线程通过 submitFrame 提交画面。渲染线程在 updatePaintNode 中
 * 同时取出画面和来源编号，以便过滤旧页面和旧媒体的故障。
 */
class FFmpegSurface : public QQuickItem
{
    Q_OBJECT
    QML_ELEMENT

    Q_PROPERTY(Qt::AspectRatioMode aspectRatioMode READ aspectRatioMode WRITE setAspectRatioMode
                   NOTIFY aspectRatioModeChanged)

  public:
    explicit FFmpegSurface(QQuickItem* parent = nullptr);

    Qt::AspectRatioMode aspectRatioMode() const
    {
        return m_aspectRatioMode;
    }
    void setAspectRatioMode(Qt::AspectRatioMode mode);
    Q_INVOKABLE bool supportsNativeVideoToolboxRendering() const;
    void submitFrame(const VideoFrameDataPtr& frame, quint64 bindingId, quint64 contentId);
    FFmpegSurfaceDiagnostics diagnosticsSnapshot() const;
    void resetDiagnostics();

  public slots:
    /** 兼容未提供来源编号的调用者 */
    void onFrameReady(const VideoFrameDataPtr& frame);
    void clear();

  signals:
    void aspectRatioModeChanged();
    void nativeRenderingFailed();
    void nativeFrameFailed(quint64 bindingId, quint64 contentId);

  protected:
    QSGNode* updatePaintNode(QSGNode* old, UpdatePaintNodeData*) override;

  private:
    struct Submission {
        VideoFrameDataPtr frame;
        quint64 bindingId = 0;
        quint64 contentId = 0;
    };

    void requestUpdate();

    QMutex m_mutex;
    Submission m_pendingFrame;
    bool m_clearPending = false;
    int m_nativeRenderingFailureLogs = 0;
    std::atomic_uint64_t m_nativeTextureCreated { 0 };
    std::atomic_uint64_t m_nativeTextureDrawn { 0 };
    std::atomic_uint64_t m_cpuTransferred { 0 };
    std::atomic_uint64_t m_cpuMemcpy { 0 };

    Qt::AspectRatioMode m_aspectRatioMode = Qt::KeepAspectRatio;
};
