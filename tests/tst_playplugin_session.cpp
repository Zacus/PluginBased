#include "../plugins/PlayPlugin/PlayPlugin.h"
#include "FakePlaybackSession.h"
#include "model/PlaylistModel.h"
#include "playback/PlayPluginSession.h"
#include "playback/PlaybackContext.h"
#include "playback/PlaybackPipeline.h"
#include "playback/PlayerEngine.h"
#include "video/FFmpegSurface.h"

#include <QCoreApplication>
#include <QPointer>
#include <QSignalSpy>
#include <QTest>

#include <chrono>
#include <memory>

namespace {

using namespace std::chrono_literals;

const QUrl first = QUrl::fromLocalFile("/tmp/first.mp4");
const QUrl second = QUrl::fromLocalFile("/tmp/second.mp4");

struct SessionHarness {
    FakePlaybackCalls calls;
    FFmpegSurface a;
    FFmpegSurface b;
    PlayPluginSession session { std::make_unique<PlayerEngine>(
        std::make_unique<PlaybackPipeline>(calls.factory(), nullptr), nullptr) };
    PlayerEngine* engine = session.engine();
    PlaylistModel* playlist = session.playlist();

    bool start(bool withInfo = true)
    {
        if (!session.activateSurface(&a))
            return false;
        engine->open(first);
        if (!calls.events)
            return false;
        if (withInfo) {
            calls.emitMediaInfo();
            QCoreApplication::processEvents();
        }
        return true;
    }
};

media_sdk::VideoFrame preview(qint64 pts)
{
    AVFrameSharedPtr storage(av_frame_alloc(), AVFrameDeleter {});
    storage->width = 16;
    storage->height = 16;
    storage->format = AV_PIX_FMT_YUV420P;
    storage->pts = pts;
    return media_sdk::VideoFrame({
        .width = 16,
        .height = 16,
        .pixelFormat = media_sdk::PixelFormat::Yuv420P,
        .storage = storage,
    });
}

} // namespace

class PlayPluginSessionTest : public QObject
{
    Q_OBJECT

private slots:
    void playingRoundTrip()
    {
        SessionHarness h;
        QSignalSpy active(&h.session, &PlayPluginSession::activeSurfaceChanged);
        QSignalSpy drawer(&h.session, &PlayPluginSession::playlistOpenChanged);
        QVERIFY(!h.session.activateSurface(nullptr));
        QVERIFY(!h.session.deactivateSurface(nullptr));
        QVERIFY(h.session.activateSurface(&h.a));
        h.playlist->append(first);
        h.playlist->append(second);
        h.playlist->setCurrentIndex(1);
        QCOMPARE(h.calls.open, 1);
        QVERIFY(h.calls.events);
        h.calls.emitMediaInfo();
        h.calls.emitPosition(12000ms);
        QCoreApplication::processEvents();
        h.engine->setPlaybackRate(1.5);
        h.calls.emitPlaybackRateChanged(1.5);
        QCoreApplication::processEvents();
        h.engine->setVolume(0.35f);
        h.engine->setMuted(true);
        h.session.setPlaylistOpen(true);
        h.session.setPlaylistOpen(true);

        QVERIFY(h.session.deactivateSurface(&h.a));
        QVERIFY(!h.session.deactivateSurface(&h.a));
        QVERIFY(!h.session.activeSurface());
        QCOMPARE(h.engine->playbackState(), PlayerEngine::Paused);
        QVERIFY(h.session.activateSurface(&h.b));
        QVERIFY(h.session.activateSurface(&h.b));
        QVERIFY(!h.session.deactivateSurface(&h.a));
        QCOMPARE(h.session.activeSurface(), &h.b);
        QCOMPARE(h.engine->playbackState(), PlayerEngine::Playing);
        QCOMPARE(active.size(), 3);
        QCOMPARE(drawer.size(), 1);
        QVERIFY(h.session.playlistOpen());
        QCOMPARE(h.playlist->rowCount(), 2);
        QCOMPARE(h.playlist->currentIndex(), 1);
        QVERIFY(h.engine->currentMedia());
        QCOMPARE(h.engine->currentMedia()->url(), second);
        QCOMPARE(h.engine->position(), 12000);
        QCOMPARE(h.engine->volume(), 0.35f);
        QCOMPARE(h.engine->playbackRate(), 1.5);
        QVERIFY(h.engine->muted());
        QCOMPARE(h.calls.rateChange, 1);
        QCOMPARE(h.calls.open, 1);
        QCOMPARE(h.calls.play, 2);
        QCOMPARE(h.calls.pause, 1);
        QCOMPARE(h.calls.stop, 0);
        QCOMPARE(h.calls.seek, 0);
    }

    void manualPauseDoesNotResume()
    {
        SessionHarness h;
        h.playlist->append(first);
        h.playlist->setCurrentIndex(0);
        QCOMPARE(h.calls.open, 0);
        QVERIFY(h.start());
        h.engine->pause();
        QVERIFY(h.session.deactivateSurface(&h.a));
        h.playlist->setCurrentIndex(0);
        QVERIFY(h.session.activateSurface(&h.b));
        QCOMPARE(h.calls.open, 1);
        QCOMPARE(h.calls.play, 1);
        QCOMPARE(h.calls.pause, 1);
        QCOMPARE(h.engine->playbackState(), PlayerEngine::Paused);
    }

    void terminalEventsCancelResume_data()
    {
        QTest::addColumn<QString>("event");
        for (const char* name : { "stop", "eof", "error", "shutdown" })
            QTest::newRow(name) << QString::fromLatin1(name);
    }

    void terminalEventsCancelResume()
    {
        QFETCH(QString, event);
        SessionHarness h;
        QVERIFY(h.start());
        QVERIFY(h.session.deactivateSurface(&h.a));
        QSignalSpy ended(h.engine, &PlayerEngine::endOfMedia);
        if (event == "stop")
            h.engine->stop();
        else if (event == "eof")
            h.calls.emitEof();
        else if (event == "error")
            h.calls.emitError();
        else
            h.session.shutdown();
        QCoreApplication::processEvents();
        QCOMPARE(ended.size(), event == "eof" ? 1 : 0);
        QCOMPARE(h.session.activateSurface(&h.b), event != "shutdown");
        QCOMPARE(h.calls.play, 1);
        QCOMPARE(h.engine->playbackState(),
                 event == "eof" ? PlayerEngine::Paused : PlayerEngine::Stopped);
    }

    void lostSurfacePausesOnce()
    {
        SessionHarness h;
        auto target = std::make_unique<FFmpegSurface>();
        QVERIFY(h.session.activateSurface(target.get()));
        h.engine->open(first);
        QCOMPARE(h.calls.play, 1);
        target.reset();
        QVERIFY(!h.session.activeSurface());
        QCOMPARE(h.calls.pause, 1);
        QVERIFY(h.session.activateSurface(&h.b));
        QCOMPARE(h.calls.play, 2);
        QVERIFY(h.session.activateSurface(&h.a));
        QCOMPARE(h.calls.pause, 2);
        QCOMPARE(h.calls.play, 3);
        QVERIFY(!h.session.deactivateSurface(&h.b));
        QCOMPARE(h.calls.stop, 0);
    }

    void lateMediaAndPreview()
    {
        SessionHarness h;
        QVERIFY(h.start(false));
        QVERIFY(h.session.deactivateSurface(&h.a));
        QVERIFY(h.session.activateSurface(&h.b));
        QCOMPARE(h.calls.play, 2);
        QVERIFY(!h.engine->currentMedia());
        h.calls.emitMediaInfo();
        QCoreApplication::processEvents();
        QVERIFY(h.engine->currentMedia());
        h.engine->pause();
        h.engine->seek(4000);
        QVERIFY(h.session.deactivateSurface(&h.b));
        QVERIFY(h.calls.videoPresenter);
        const auto result = h.calls.videoPresenter->present(preview(4000), {});
        QCOMPARE(result.status, media_sdk::runtime::PresentStatus::Skipped);
        h.calls.emitSeekCompleted(4000ms, 4000ms);
        QVERIFY(h.session.activateSurface(&h.a));
        QCoreApplication::processEvents();
        QCOMPARE(h.a.submissions, 1);
        QVERIFY(h.a.lastFrame);
        QCOMPARE(h.a.lastFrame->frame->pts, 4000);
        QCOMPARE(h.calls.seek, 1);
        QCOMPARE(h.calls.play, 2);
        QCOMPARE(h.engine->playbackState(), PlayerEngine::Paused);
    }

    void staleEofAcrossNavigation()
    {
        SessionHarness h;
        QVERIFY(h.start());
        h.calls.emitEof();
        h.engine->seek(5000);
        h.calls.emitSeekCompleted(5000ms, 5000ms);
        h.engine->seek(5000);
        QVERIFY(h.session.deactivateSurface(&h.a));
        QCoreApplication::processEvents();
        QVERIFY(!h.engine->canChangeRate());
        QVERIFY(h.session.activateSurface(&h.b));
        QCOMPARE(h.calls.play, 2);
        QCOMPARE(h.calls.seek, 2);
        QCOMPARE(h.engine->position(), 5000);
        h.calls.emitSeekCompleted(5000ms, 5010ms);
        QCoreApplication::processEvents();
        QVERIFY(h.engine->canChangeRate());
        QCOMPARE(h.engine->playbackState(), PlayerEngine::Playing);
    }

    void clockPastDurationStillResumesBeforeEof()
    {
        SessionHarness h;
        QVERIFY(h.start());
        // A non-zero stream start can put the clock past the duration while frames remain.
        h.calls.emitPosition(60320ms);
        QCoreApplication::processEvents();
        QCOMPARE(h.engine->position(), h.engine->duration());
        QVERIFY(!h.engine->canSeekForward());
        QVERIFY(h.session.deactivateSurface(&h.a));
        QVERIFY(h.session.activateSurface(&h.b));
        QCOMPARE(h.calls.play, 2);
        QCOMPARE(h.engine->playbackState(), PlayerEngine::Playing);
    }

    void forwardAtEndSupersedesQueuedEof()
    {
        SessionHarness h;
        QVERIFY(h.start());
        h.calls.emitPosition(59000ms);
        QCoreApplication::processEvents();
        QSignalSpy ended(h.engine, &PlayerEngine::endOfMedia);
        h.calls.emitEof();
        h.engine->seekBy(3000);
        QCOMPARE(h.calls.lastSeek, 60000ms);
        QCOMPARE(h.calls.lastSeekMode, media_sdk::SeekPlaybackMode::ResumePlayback);
        QCoreApplication::processEvents();
        QCOMPARE(ended.size(), 0);
        h.calls.emitSeekCompleted(60000ms, 59960ms);
        h.calls.emitPosition(60010ms);
        h.calls.emitEof();
        QCoreApplication::processEvents();
        QCOMPARE(ended.size(), 1);
        QCOMPARE(h.engine->position(), h.engine->duration());
        QCOMPARE(h.engine->playbackState(), PlayerEngine::Paused);
        QVERIFY(!h.engine->canSeekForward());
        QVERIFY(h.session.deactivateSurface(&h.a));
        QVERIFY(h.session.activateSurface(&h.b));
        QCOMPARE(h.calls.play, 1);
    }

    void leaveDuringForwardToEnd()
    {
        SessionHarness h;
        QVERIFY(h.start());
        h.calls.emitPosition(58750ms);
        QCoreApplication::processEvents();
        h.engine->seekBy(3000);
        QVERIFY(!h.engine->canSeekForward());
        QVERIFY(h.session.deactivateSurface(&h.a));
        h.calls.emitSeekCompleted(60000ms, 59960ms);
        h.calls.emitPosition(59960ms);
        QCoreApplication::processEvents();
        QVERIFY(h.session.activateSurface(&h.b));
        QCOMPARE(h.calls.play, 1);
        QCOMPARE(h.engine->playbackState(), PlayerEngine::Paused);
        QVERIFY(!h.engine->canSeekForward());
        QCOMPARE(h.engine->position(), h.engine->duration());
        h.engine->seek(5000);
        QCOMPARE(h.calls.lastSeekMode, media_sdk::SeekPlaybackMode::PreservePlaybackState);
    }

    void newIntentSupersedesSeekToEnd()
    {
        SessionHarness h;
        QVERIFY(h.start());
        connect(h.engine, &PlayerEngine::canSeekForwardChanged, &h.session, [&](bool available) {
            if (!available)
                h.engine->seek(5000);
        }, Qt::SingleShotConnection);
        h.engine->seek(h.engine->duration());
        QCOMPARE(h.calls.lastSeek, 5000ms);
        QVERIFY(h.session.deactivateSurface(&h.a));
        QVERIFY(h.session.activateSurface(&h.b));
        QCOMPARE(h.calls.play, 2);

        h.engine->pause();
        h.engine->seek(h.engine->duration());
        h.calls.emitSeekCompleted(60000ms, 59960ms);
        QCoreApplication::processEvents();
        h.engine->play();
        QVERIFY(h.session.deactivateSurface(&h.b));
        QVERIFY(h.session.activateSurface(&h.a));
        QCOMPARE(h.calls.play, 4);

        h.engine->seek(h.engine->duration());
        h.engine->open(second);
        QVERIFY(h.session.deactivateSurface(&h.a));
        QVERIFY(h.session.activateSurface(&h.b));
        QCOMPARE(h.calls.play, 6);
    }

    void reentrantDeactivationDuringReplay()
    {
        SessionHarness h;
        QVERIFY(h.start());
        QVERIFY(h.session.deactivateSurface(&h.a));
        const auto result = h.calls.videoPresenter->present(preview(2000), {});
        QCOMPARE(result.status, media_sdk::runtime::PresentStatus::Skipped);
        connect(&h.b, &FFmpegSurface::frameSubmitted, &h.session, [&] {
            QCOMPARE(h.calls.play, 1);
            QVERIFY(h.session.deactivateSurface(&h.b));
        });
        QVERIFY(!h.session.activateSurface(&h.b));
        QVERIFY(!h.session.activeSurface());
        QCOMPARE(h.calls.play, 1);
        QVERIFY(h.session.activateSurface(&h.a));
        QCOMPARE(h.calls.play, 2);
    }

    void shutdownIsReentrant()
    {
        SessionHarness h;
        SessionHarness other;
        auto& context = PlaybackContext::instance();
        QVERIFY(h.start());
        h.playlist->append(first);
        QVERIFY(context.install(&h.session));
        bool seenEmpty = false;
        connect(&context, &PlaybackContext::sessionChanged, &h.session, [&] {
            seenEmpty = !context.session();
            QVERIFY(!context.install(&other.session));
            h.session.shutdown();
        });
        h.session.beginClose();
        QVERIFY(!h.session.activeSurface());
        h.playlist->setCurrentIndex(0);
        h.engine->open(second);
        QCOMPARE(h.calls.open, 1);
        context.clear(&h.session);
        h.session.shutdown();
        QVERIFY(seenEmpty);
        QCOMPARE(h.calls.stop, 1);
        QVERIFY(!h.session.activateSurface(&h.b));
        QVERIFY(!context.install(&h.session));
    }

    void nestedActivationWins()
    {
        FFmpegSurface replacement;
        SessionHarness h;
        QVERIFY(h.start());
        connect(h.engine, &PlayerEngine::playbackStateChanged, &h.session, [&](int state) {
            if (state == PlayerEngine::Paused)
                QVERIFY(h.session.activateSurface(&replacement));
        });
        QVERIFY(!h.session.activateSurface(&h.b));
        QCOMPARE(h.session.activeSurface(), &replacement);
        QCOMPARE(h.calls.pause, 1);
        QCOMPARE(h.calls.play, 2);
        QCOMPARE(h.calls.open, 1);
    }

    void replacementMediaCannotInheritResume()
    {
        SessionHarness h;
        QVERIFY(h.start());
        QVERIFY(h.session.deactivateSurface(&h.a));
        connect(&h.session, &PlayPluginSession::activeSurfaceChanged, &h.session, [&] {
            if (h.session.activeSurface() == &h.b) {
                h.engine->open(second);
                h.engine->pause();
            }
        });
        QVERIFY(h.session.activateSurface(&h.b));
        QCOMPARE(h.calls.open, 2);
        QCOMPARE(h.calls.play, 2);
        QCOMPARE(h.engine->playbackState(), PlayerEngine::Paused);
    }

    void installationConflicts()
    {
        SessionHarness owner;
        SessionHarness other;
        auto& context = PlaybackContext::instance();
        QSignalSpy changed(&context, &PlaybackContext::sessionChanged);
        QVERIFY(!context.install(nullptr));
        QVERIFY(context.install(&owner.session));
        QVERIFY(context.install(&owner.session));
        QVERIFY(!context.install(&other.session));
        PlayPlugin plugin;
        QVERIFY(!plugin.initialize());
        plugin.shutdown();
        context.clear(&other.session);
        QCOMPARE(context.session(), &owner.session);
        QCOMPARE(changed.size(), 1);
        context.clear(&owner.session);
        QVERIFY(context.install(&other.session));
        context.clear(&owner.session);
        QCOMPARE(context.session(), &other.session);
        context.clear(&other.session);
        QCOMPARE(changed.size(), 4);
    }

    void shutdownDuringInstall()
    {
        PlayPlugin plugin;
        auto& context = PlaybackContext::instance();
        QSignalSpy changed(&context, &PlaybackContext::sessionChanged);
        QPointer<PlayPluginSession> published;
        const auto connection = connect(&context, &PlaybackContext::sessionChanged,
                                        &plugin, [&] {
            if (context.session()) {
                published = context.session();
                plugin.shutdown();
                QVERIFY(published);
                QVERIFY(!plugin.initialize());
            } else {
                plugin.shutdown();
                QVERIFY(!plugin.initialize());
            }
        });
        QVERIFY(!plugin.initialize());
        disconnect(connection);
        QCOMPARE(changed.size(), 2);
        QVERIFY(!context.session());
        QVERIFY(!published);
        QVERIFY(plugin.initialize());
        published = context.session();
        QVERIFY(published);
        QVERIFY(plugin.initialize());
        QCOMPARE(context.session(), published.data());
        plugin.shutdown();
        plugin.shutdown();
        QVERIFY(!published);
        QVERIFY(!context.session());
    }
};

QTEST_GUILESS_MAIN(PlayPluginSessionTest)
#include "tst_playplugin_session.moc"
