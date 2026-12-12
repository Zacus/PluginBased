#include "FakePlaybackSession.h"
#include "playback/PlaybackPipeline.h"
#include "playback/PlayerEngine.h"
#include "video/FFmpegSurface.h"

#include <QtTest>

using namespace std::chrono_literals;

class PlayPluginPlaybackTest : public QObject
{
    Q_OBJECT

    const QUrl m_a = QUrl::fromLocalFile("/tmp/a.mp4");
    const QUrl m_b = QUrl::fromLocalFile("/tmp/b.mp4");

private slots:
    void openWithoutSurface()
    {
        PlayerEngine engine;
        QSignalSpy errors(&engine, &PlayerEngine::errorOccurred);
        engine.open(m_a);
        QCOMPARE(engine.playbackState(), PlayerEngine::Stopped);
        QCOMPARE(errors.size(), 1);
    }

    void bindingKeepsSession()
    {
        FakePlaybackCalls calls;
        FFmpegSurface first, second;
        first.nativeSupported = second.nativeSupported = true;
        PlayerEngine engine(std::make_unique<PlaybackPipeline>(calls.factory(), nullptr), nullptr);
        engine.setVolume(0.35f);
        engine.setMuted(true);
        engine.setPlaybackRate(1.5);
        QVERIFY(engine.attachSurface(&first));
        engine.open(m_a);
        QVERIFY(engine.hasOpenSession());
        QCOMPARE(calls.lastAudioControls.volume, 0.35f);
        QVERIFY(calls.lastAudioControls.muted);
        QCOMPARE(calls.currentPlaybackRate, 1.5);
        QVERIFY(calls.preferNativeVideoFrames);
        auto* const presenter = calls.videoPresenter;
        QVERIFY(presenter);
        auto storage = AVFrameSharedPtr(av_frame_alloc(), AVFrameDeleter {});
        storage->format = AV_PIX_FMT_VIDEOTOOLBOX;
        const auto result = presenter->present(media_sdk::VideoFrame({
            .width = 16, .height = 16, .pixelFormat = media_sdk::PixelFormat::Native,
            .nativeHandle = { .kind = media_sdk::NativeHandleKind::VideoToolboxPixelBuffer,
                              .pixelFormat = 42 },
            .storage = std::move(storage),
        }), {});
        QCOMPARE(result.status, media_sdk::runtime::PresentStatus::Presented);
        QTRY_VERIFY(first.lastFrame);
        emit first.nativeFrameFailed(first.bindingId, first.contentId);
        QVERIFY(engine.detachSurface(&first));
        QVERIFY(engine.attachSurface(&second));
        QVERIFY(!engine.detachSurface(&first));
        QCOMPARE(engine.surface(), &second);
        QCOMPARE(calls.videoPresenter, presenter);
        QCOMPARE(calls.created, 1);
        QCOMPARE(calls.open, 1);
        QCOMPARE(calls.stop, 0);
        QCOMPARE(calls.seek, 0);
        QCoreApplication::processEvents();
        QCOMPARE(calls.nativeRenderingFailure, 0);
        QVERIFY(second.lastFrame);
        emit second.nativeFrameFailed(second.bindingId, second.contentId);
        emit second.nativeFrameFailed(second.bindingId, second.contentId);
        QTRY_COMPARE(calls.nativeRenderingFailure, 1);
        engine.open(m_b);
        QCOMPARE(calls.videoPresenter, presenter);
        QVERIFY(calls.preferNativeVideoFrames);
        emit second.nativeFrameFailed(second.bindingId, second.contentId);
        QCoreApplication::processEvents();
        QCOMPARE(calls.nativeRenderingFailure, 1);
        engine.setSurface(nullptr);
        QVERIFY(!engine.surface());
    }

    void openFailureAndReentry()
    {
        FakePlaybackCalls calls;
        FFmpegSurface surface;
        PlayerEngine engine(std::make_unique<PlaybackPipeline>(calls.factory(), nullptr), nullptr);
        engine.setSurface(&surface);
        calls.failOpen = true;
        QSignalSpy errors(&engine, &PlayerEngine::errorOccurred);
        QSignalSpy states(&engine, &PlayerEngine::playbackStateChanged);
        engine.open(m_a);
        QCOMPARE(errors.size(), 1);
        QCOMPARE(states.size(), 0);
        QVERIFY(!engine.hasOpenSession());
        QVERIFY(!engine.currentMedia());
        connect(&engine, &PlayerEngine::errorOccurred, &engine, [&] {
            calls.failOpen = false;
            engine.open(m_b);
        }, Qt::SingleShotConnection);
        engine.open(m_a);
        QCOMPARE(calls.play, 1);
        QCOMPARE(states.size(), 1);
        QVERIFY(engine.hasOpenSession());
        QCOMPARE(engine.playbackState(), PlayerEngine::Playing);
        calls.emitMediaInfo();
        QTRY_VERIFY(engine.currentMedia());
        QCOMPARE(engine.currentMedia()->url(), m_b);
        QSignalSpy media(&engine, &PlayerEngine::currentMediaChanged);
        connect(&engine, &PlayerEngine::playbackStateChanged, &engine, [&](int state) {
            QCOMPARE(state, int(PlayerEngine::Stopped));
            engine.open(m_b);
        }, Qt::SingleShotConnection);
        engine.open(m_a);
        QCOMPARE(calls.play, 2);
        QCOMPARE(calls.stop, 1);
        calls.emitMediaInfo();
        QTRY_VERIFY(engine.currentMedia());
        QCOMPARE(engine.currentMedia()->url(), m_b);
        QCOMPARE(media.size(), 1);
        connect(&engine, &PlayerEngine::playbackStateChanged, &engine,
                &PlayerEngine::stop, Qt::SingleShotConnection);
        engine.open(m_a);
        QVERIFY(!engine.hasOpenSession());
        QCOMPARE(calls.play, 2);
        QCOMPARE(media.size(), 2);
        QVERIFY(!media.last().at(0).value<MediaInfo*>());
    }

    void queuedEofSurvivesRateWithoutNewTimeline()
    {
        for (bool reject : { false, true }) {
            FakePlaybackCalls calls;
            FFmpegSurface surface;
            PlayerEngine engine(std::make_unique<PlaybackPipeline>(calls.factory(), nullptr), nullptr);
            engine.setSurface(&surface);
            engine.open(m_a);
            QVERIFY(engine.hasOpenSession());
            calls.emitMediaInfo();
            QTRY_VERIFY(engine.canChangeRate());
            QSignalSpy ended(&engine, &PlayerEngine::endOfMedia);
            calls.emitEof();
            // The SDK has already drained. A preference change at EOF cannot
            // produce another drain, even when the new rate is accepted.
            calls.rateChangesTimeline = false;
            calls.failRateChange = reject;
            engine.setPlaybackRate(1.5);
            if (!reject)
                calls.emitPlaybackRateChanged(1.5);
            QCoreApplication::processEvents();
            QCOMPARE(ended.size(), 1);
            QCOMPARE(engine.playbackState(), PlayerEngine::Paused);
            QVERIFY(!engine.canResumeAfterNavigation());
            QVERIFY(!engine.playbackRateChangePending());
        }
    }

    void fatalErrorClearsFrameAndTitle()
    {
        FakePlaybackCalls calls;
        FFmpegSurface first, second;
        PlayerEngine engine(std::make_unique<PlaybackPipeline>(calls.factory(), nullptr), nullptr);
        engine.setSurface(&first);
        engine.open(m_a);
        QVERIFY(calls.videoPresenter);
        calls.emitMediaInfo();
        calls.emitPosition(3000ms);
        const auto result = calls.videoPresenter->present(media_sdk::VideoFrame({
            .width = 16, .height = 16, .pixelFormat = media_sdk::PixelFormat::Yuv420P,
            .storage = AVFrameSharedPtr(av_frame_alloc(), AVFrameDeleter {}),
        }), {});
        QCOMPARE(result.status, media_sdk::runtime::PresentStatus::Presented);
        QTRY_VERIFY(first.lastFrame);
        QTRY_VERIFY(engine.currentMedia());
        QCOMPARE(engine.position(), 3000);
        calls.emitError();
        QTRY_COMPARE(engine.playbackState(), PlayerEngine::Stopped);
        QVERIFY(!engine.currentMedia());
        QVERIFY(!engine.hasOpenSession());
        QCOMPARE(engine.duration(), 0);
        QCOMPARE(engine.position(), 0);
        QTRY_VERIFY(!first.lastFrame);
        engine.setSurface(&second);
        QCoreApplication::processEvents();
        QCOMPARE(second.submissions, 0);
        engine.stop();
        QCOMPARE(calls.stop, 1);
    }

    void failedRateSeekStopsSession()
    {
        FakePlaybackCalls calls;
        FFmpegSurface surface;
        PlayerEngine engine(std::make_unique<PlaybackPipeline>(calls.factory(), nullptr), nullptr);
        engine.setSurface(&surface);
        engine.open(m_a);
        QVERIFY(engine.hasOpenSession());
        calls.emitMediaInfo();
        QTRY_VERIFY(engine.canChangeRate());
        calls.failRateChange = true;
        calls.stopOnRateFailure = true;
        engine.setPlaybackRate(1.5);
        QCOMPARE(engine.playbackState(), PlayerEngine::Stopped);
        QVERIFY(!engine.currentMedia());
        QVERIFY(!engine.hasOpenSession());
        QVERIFY(!engine.playbackRateChangePending());
        QCOMPARE(engine.playbackRate(), 1.0);
    }

    void pendingCommandsSurviveRebind()
    {
        FakePlaybackCalls calls;
        FFmpegSurface first, second;
        PlayerEngine engine(std::make_unique<PlaybackPipeline>(calls.factory(), nullptr), nullptr);
        engine.setPlaybackRate(1.5);
        QCOMPARE(engine.playbackRate(), 1.5);
        engine.setSurface(&first);
        engine.open(m_a);
        QVERIFY(engine.hasOpenSession());
        QVERIFY(!engine.canChangeRate());
        engine.setPlaybackRate(2.0);
        QCOMPARE(calls.rateChange, 0);
        calls.emitMediaInfo();
        QTRY_VERIFY(engine.canChangeRate());
        engine.seekBy(3000);
        engine.seekBy(3000);
        QCOMPARE(calls.seek, 2);
        QCOMPARE(calls.lastSeek, 6000ms);
        engine.setSurface(nullptr);
        engine.setSurface(&second);
        QVERIFY(!engine.canChangeRate());
        engine.setPlaybackRate(2.0);
        QCOMPARE(calls.rateChange, 0);
        calls.emitSeekCompleted(6000ms, 5999ms);
        QTRY_VERIFY(engine.canChangeRate());
        engine.setPlaybackRate(2.0);
        engine.setSurface(nullptr);
        engine.setSurface(&first);
        QVERIFY(engine.playbackRateChangePending());
        QVERIFY(!engine.canChangeRate());
        QVERIFY(!engine.canSeekForward());
        engine.seek(12345);
        QCOMPARE(calls.seek, 2);
        QCOMPARE(calls.rateChange, 1);
        calls.emitPlaybackRateChanged(2.0);
        QTRY_VERIFY(engine.canChangeRate());
        QCOMPARE(engine.playbackRate(), 2.0);
        calls.failRateChange = true;
        engine.setPlaybackRate(1.0);
        QVERIFY(engine.canChangeRate());
        QVERIFY(engine.canSeekForward());
        QCOMPARE(engine.playbackRate(), 2.0);
        QVERIFY(engine.hasOpenSession());
    }
};

QTEST_GUILESS_MAIN(PlayPluginPlaybackTest)
#include "tst_playplugin_playback.moc"
