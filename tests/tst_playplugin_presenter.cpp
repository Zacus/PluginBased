#include "playback/QtRhiVideoPresenter.h"
#include "video/FFmpegSurface.h"

#include <QCoreApplication>
#include <QSignalSpy>
#include <QTest>

#include <cassert>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace {

using media_sdk::runtime::PresentStatus;
using namespace std::chrono_literals;

media_sdk::VideoFrame videoFrame(qint64 pts, bool native = false,
                                 AVFrameSharedPtr storage = {})
{
    if (!storage)
        storage = AVFrameSharedPtr(av_frame_alloc(), AVFrameDeleter {});
    assert(storage);
    storage->width = 16;
    storage->height = 16;
    storage->format = native ? AV_PIX_FMT_VIDEOTOOLBOX : AV_PIX_FMT_YUV420P;
    storage->pts = pts;
    return media_sdk::VideoFrame({
        .width = 16,
        .height = 16,
        .pixelFormat = native ? media_sdk::PixelFormat::Native : media_sdk::PixelFormat::Yuv420P,
        .nativeHandle = {
            .kind = native ? media_sdk::NativeHandleKind::VideoToolboxPixelBuffer
                           : media_sdk::NativeHandleKind::None,
            .pixelFormat = native ? 42 : 0,
        },
        .storage = std::move(storage),
    });
}

class WakeCounter : public QObject
{
public:
    bool eventFilter(QObject*, QEvent* event) override
    {
        if (event->type() == QEvent::MetaCall)
            ++delivered;
        return false;
    }

    int delivered = 0;
};

} // namespace

class PlayPluginPresenterTest : public QObject
{
    Q_OBJECT

private slots:
    void latestFrameWins();
    void pausedPreviewWhileDetached();
    void clearAndRebind();
    void lateNativeFailure();
    void lateFailureAfterPresenterReplacement();
    void incompatibleReplay();
    void unsupportedSubmission();
    void closeInFlight();
};

void PlayPluginPresenterTest::latestFrameWins()
{
    FFmpegSurface surface;
    surface.nativeSupported = true;
    QtRhiVideoPresenter presenter(&surface);
    WakeCounter wakes;
    presenter.installEventFilter(&wakes);
    std::vector<std::weak_ptr<void>> frames;
    bool accepted = true;

    std::thread worker([&] {
        const auto caps = presenter.capabilities();
        accepted = caps.supportsVideoToolboxPixelBuffer && caps.supportsCpuYuv
            && caps.asyncPresent && caps.maxPendingFrames == 1;
        for (int i = 1; i <= 1000; ++i) {
            auto frame = videoFrame(i);
            frames.emplace_back(frame.storage());
            const auto result = presenter.present(std::move(frame), {});
            accepted &= result.id != 0 && result.status == PresentStatus::Presented;
        }
    });
    worker.join();

    QVERIFY(accepted);
    for (int i = 0; i < 999; ++i)
        QVERIFY(frames[i].expired());
    QVERIFY(!frames.back().expired());
    QCOMPARE(surface.submissions, 0);
    QCoreApplication::processEvents();
    QCOMPARE(wakes.delivered, 1);
    QCOMPARE(surface.submissions, 1);
    QCOMPARE(surface.deliveryThread, QThread::currentThread());
    QCOMPARE(surface.capabilityThread, QThread::currentThread());
    QVERIFY(surface.lastFrame);
    QCOMPARE(surface.lastFrame->frame->pts, 1000);
}

void PlayPluginPresenterTest::pausedPreviewWhileDetached()
{
    FFmpegSurface a;
    FFmpegSurface b;
    QtRhiVideoPresenter presenter(&a);
    QSignalSpy lost(&presenter, &QtRhiVideoPresenter::surfaceLost);
    QCOMPARE(presenter.present(videoFrame(1), {}).status, PresentStatus::Presented);
    QCoreApplication::processEvents();
    QVERIFY(a.lastFrame);
    QCOMPARE(a.lastFrame->frame->pts, 1);
    QVERIFY(presenter.detachSurface(&a));
    QVERIFY(!presenter.detachSurface(&a));
    QVERIFY(!presenter.attachSurface(nullptr));
    QVERIFY(!presenter.detachSurface(nullptr));
    QCOMPARE(presenter.present(videoFrame(2), {}).status, PresentStatus::Skipped);
    QVERIFY(presenter.attachSurface(&b));
    QVERIFY(b.lastFrame);
    QCOMPARE(b.lastFrame->frame->pts, 2);
    QVERIFY(!presenter.detachSurface(&a));
    QVERIFY(presenter.attachSurface(&b));
    QCoreApplication::processEvents();
    QCOMPARE(presenter.surface(), &b);
    QCOMPARE(a.submissions, 1);
    QCOMPARE(b.submissions, 1);
    QCOMPARE(lost.count(), 0);
}

void PlayPluginPresenterTest::clearAndRebind()
{
    auto a = std::make_unique<FFmpegSurface>();
    FFmpegSurface b;
    QtRhiVideoPresenter presenter(a.get());
    QSignalSpy lost(&presenter, &QtRhiVideoPresenter::surfaceLost);
    QCOMPARE(presenter.present(videoFrame(1), {}).status, PresentStatus::Presented);
    presenter.clear();
    a.reset();
    QCOMPARE(lost.count(), 1);
    QVERIFY(!presenter.surface());
    QVERIFY(presenter.attachSurface(&b));
    QCoreApplication::processEvents();
    QCOMPARE(b.submissions, 0);

    QCOMPARE(presenter.present(videoFrame(2), {}).status, PresentStatus::Presented);
    QCoreApplication::processEvents();
    QVERIFY(b.lastFrame);
    presenter.clear();
    QCOMPARE(presenter.present(videoFrame(3), {}).status, PresentStatus::Presented);
    QCoreApplication::processEvents();
    QVERIFY(b.lastFrame);
    QCOMPARE(b.lastFrame->frame->pts, 3);

    std::thread worker([&] { presenter.clear(); });
    worker.join();
    QCoreApplication::processEvents();
    QVERIFY(!b.lastFrame);
    QCOMPARE(b.deliveryThread, QThread::currentThread());
}

void PlayPluginPresenterTest::lateNativeFailure()
{
    auto a = std::make_unique<FFmpegSurface>();
    a->nativeSupported = true;
    FFmpegSurface b;
    b.nativeSupported = true;
    QtRhiVideoPresenter presenter(a.get());
    QSignalSpy failures(&presenter, &QtRhiVideoPresenter::nativeFailure);
    QSignalSpy lost(&presenter, &QtRhiVideoPresenter::surfaceLost);

    QCOMPARE(presenter.present(videoFrame(1, true), {}).status, PresentStatus::Presented);
    QCoreApplication::processEvents();
    QVERIFY(a->lastFrame);
    std::thread renderer([&] { emit a->nativeFrameFailed(a->bindingId, a->contentId); });
    renderer.join();
    QVERIFY(presenter.attachSurface(&b));
    QVERIFY(b.lastFrame);
    QVERIFY(b.bindingId != a->bindingId);
    QCOMPARE(b.contentId, a->contentId);
    a.reset();
    QCoreApplication::processEvents();
    QCOMPARE(lost.count(), 0);
    QCOMPARE(failures.count(), 0);

    const auto oldContent = b.contentId;
    emit b.nativeFrameFailed(b.bindingId, oldContent);
    presenter.beginMedia();
    QCOMPARE(presenter.present(videoFrame(2, true), {}).status, PresentStatus::Presented);
    QCoreApplication::processEvents();
    QVERIFY(b.contentId != oldContent);
    QCOMPARE(failures.count(), 0);

    emit b.nativeFrameFailed(b.bindingId, b.contentId);
    emit b.nativeFrameFailed(b.bindingId, b.contentId);
    QCoreApplication::processEvents();
    QCOMPARE(failures.count(), 1);
    QVERIFY(!presenter.capabilities().supportsVideoToolboxPixelBuffer);
    presenter.clear();
    QCOMPARE(presenter.present(videoFrame(3), {}).status, PresentStatus::Presented);
    FFmpegSurface c;
    c.nativeSupported = true;
    QVERIFY(presenter.attachSurface(&c));
    emit c.nativeFrameFailed(c.bindingId, c.contentId);
    QCOMPARE(presenter.present(videoFrame(4, true), {}).status, PresentStatus::Skipped);
    QCoreApplication::processEvents();
    QCOMPARE(failures.count(), 1);
    QVERIFY(c.lastFrame);
    QCOMPARE(c.lastFrame->frame->pts, 3);
    QCOMPARE(c.submissions, 1);

    presenter.beginMedia();
    QVERIFY(presenter.capabilities().supportsVideoToolboxPixelBuffer);
    QCOMPARE(presenter.present(videoFrame(5, true), {}).status, PresentStatus::Presented);
    QCoreApplication::processEvents();
    emit c.nativeFrameFailed(c.bindingId, c.contentId);
    QCoreApplication::processEvents();
    QCOMPARE(failures.count(), 2);
}

void PlayPluginPresenterTest::lateFailureAfterPresenterReplacement()
{
    FFmpegSurface surface;
    surface.nativeSupported = true;
    {
        QtRhiVideoPresenter presenter(&surface);
        QCOMPARE(presenter.present(videoFrame(1, true), {}).status, PresentStatus::Presented);
        QCoreApplication::processEvents();
    }
    const auto oldBinding = surface.bindingId;
    const auto oldContent = surface.contentId;

    // The page can outlive a plugin shutdown and reinitialization.
    QtRhiVideoPresenter replacement(&surface);
    QSignalSpy failures(&replacement, &QtRhiVideoPresenter::nativeFailure);
    QCOMPARE(replacement.present(videoFrame(2, true), {}).status, PresentStatus::Presented);
    emit surface.nativeFrameFailed(oldBinding, oldContent);
    QCoreApplication::processEvents();
    QCOMPARE(failures.count(), 0);
    QVERIFY(replacement.capabilities().supportsVideoToolboxPixelBuffer);
}

void PlayPluginPresenterTest::incompatibleReplay()
{
    QtRhiVideoPresenter presenter;
    FFmpegSurface cpu;
    FFmpegSurface metal;
    metal.nativeSupported = true;
    QSignalSpy failures(&presenter, &QtRhiVideoPresenter::nativeFailure);
    QCOMPARE(presenter.present(videoFrame(1, true), {}).status, PresentStatus::Skipped);
    QVERIFY(presenter.attachSurface(&cpu));
    QCoreApplication::processEvents();
    QCOMPARE(cpu.submissions, 0);
    QCOMPARE(failures.count(), 1);
    QVERIFY(presenter.attachSurface(&metal));
    QCOMPARE(metal.submissions, 0);
    QCOMPARE(presenter.present(videoFrame(2, true), {}).status, PresentStatus::Skipped);
    QCOMPARE(failures.count(), 1);
}

void PlayPluginPresenterTest::unsupportedSubmission()
{
    FFmpegSurface cpu;
    QtRhiVideoPresenter presenter(&cpu);
    QSignalSpy failures(&presenter, &QtRhiVideoPresenter::nativeFailure);
    QCOMPARE(presenter.present({}, {}).status, PresentStatus::Failed);
    QCOMPARE(presenter.present(videoFrame(1, true), {}).status,
             PresentStatus::UnsupportedNativeHandle);
    presenter.clear();
    QCOMPARE(presenter.present(videoFrame(2), {}).status, PresentStatus::Presented);
    QCoreApplication::processEvents();
    emit cpu.nativeFrameFailed(cpu.bindingId, cpu.contentId);
    QCoreApplication::processEvents();
    QCOMPARE(failures.count(), 0);
    QCOMPARE(presenter.present(videoFrame(3, true), {}).status, PresentStatus::Skipped);
    cpu.nativeSupported = true;
    presenter.beginMedia();
    QVERIFY(presenter.capabilities().supportsVideoToolboxPixelBuffer);
    QCOMPARE(presenter.present(videoFrame(4, true), {}).status, PresentStatus::Presented);
}

void PlayPluginPresenterTest::closeInFlight()
{
    std::mutex mutex;
    std::condition_variable changed;
    bool releasing = false;
    bool closed = false;
    bool resumed = false;
    auto surface = std::make_unique<FFmpegSurface>();
    FFmpegSurface replacement;
    QtRhiVideoPresenter presenter(surface.get());
    QSignalSpy lost(&presenter, &QtRhiVideoPresenter::surfaceLost);

    // Keep the worker inside present() while the last reference to the old frame is released.
    AVFrameSharedPtr storage(av_frame_alloc(), [&](AVFrame* frame) {
        av_frame_free(&frame);
        std::unique_lock lock(mutex);
        releasing = true;
        changed.notify_one();
        resumed = changed.wait_for(lock, 5s, [&] { return closed; });
    });
    QCOMPARE(presenter.present(videoFrame(1, false, std::move(storage)), {}).status,
             PresentStatus::Presented);
    PresentStatus afterClose = PresentStatus::Failed;
    std::thread worker([&] {
        (void)presenter.present(videoFrame(2), {});
        afterClose = presenter.present(videoFrame(3), {}).status;
    });
    std::unique_lock lock(mutex);
    const bool inFlight = changed.wait_for(lock, 5s, [&] { return releasing; });
    lock.unlock();

    surface.reset();
    const bool attached = presenter.attachSurface(&replacement);
    const bool detached = presenter.detachSurface(&replacement);
    const bool repeated = presenter.detachSurface(&replacement);
    presenter.beginClose();
    presenter.beginClose();
    lock.lock();
    closed = true;
    lock.unlock();
    changed.notify_one();
    worker.join();

    QVERIFY(inFlight);
    QVERIFY(resumed);
    QVERIFY(attached && detached && !repeated);
    QCOMPARE(lost.count(), 1);
    QCOMPARE(afterClose, PresentStatus::Skipped);
    QVERIFY(!presenter.attachSurface(&replacement));
    QVERIFY(!presenter.surface());
    const auto count = replacement.submissions;
    QCoreApplication::processEvents();
    QCOMPARE(replacement.submissions, count);
}

QTEST_GUILESS_MAIN(PlayPluginPresenterTest)
#include "tst_playplugin_presenter.moc"
