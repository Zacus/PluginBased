#include "playback/SdkPlaybackAdapter.h"
#include "fakes/playplugin/FakePlaybackSession.h"

#include <QCoreApplication>
#include <QSignalSpy>
#include <QUrl>

#include <cassert>
#include <chrono>
#include <thread>

using namespace std::chrono_literals;

namespace {

class FakeTempoProcessor final : public media_sdk::runtime::IAudioTempoProcessor {
public:
    media_sdk::Result<void> configure(
        const media_sdk::runtime::AudioFormat&,
        double) override
    {
        return media_sdk::Result<void>::success();
    }

    media_sdk::Result<media_sdk::runtime::AudioTempoOutput> process(
        media_sdk::runtime::AudioBufferView) override
    {
        return media_sdk::Result<media_sdk::runtime::AudioTempoOutput>::success({});
    }

    media_sdk::Result<media_sdk::runtime::AudioTempoOutput> drain() override
    {
        return media_sdk::Result<media_sdk::runtime::AudioTempoOutput>::success({});
    }

    void reset() noexcept override {}
};

struct AdapterHarness {
    FakeTempoProcessor tempoProcessor;
    FakePlaybackCalls calls;
    SdkPlaybackAdapter adapter { nullptr, nullptr, &tempoProcessor, calls.factory() };
};

void openFailureNeverPlays()
{
    const auto url = QUrl::fromLocalFile("/tmp/a.mov");
    for (bool nullFactory : { true, false }) {
        AdapterHarness harness;
        QSignalSpy errors(&harness.adapter, &SdkPlaybackAdapter::errorOccurred);
        harness.calls.nullFactory = nullFactory;
        harness.calls.failOpen = !nullFactory;

        const bool accepted = harness.adapter.tryOpenFile(url);
        QCoreApplication::processEvents();
        assert(!accepted && errors.count() == 1 && harness.calls.play == 0);
        assert(!harness.adapter.hasOpenSession());
        assert(harness.calls.open == (nullFactory ? 0 : 1));
    }

    AdapterHarness harness;
    const bool accepted = harness.adapter.tryOpenFile(url);
    assert(accepted && harness.calls.open == 1 && harness.calls.play == 1);
    assert(harness.adapter.hasOpenSession());
    harness.adapter.stopDecoding();
    assert(!harness.adapter.hasOpenSession() && harness.calls.stop == 1);
}

void synchronousOpenFailureCanReopen()
{
    AdapterHarness harness;
    harness.calls.failOpen = true;
    const auto replacement = QUrl::fromLocalFile("/tmp/b.mov");
    QObject::connect(&harness.adapter, &SdkPlaybackAdapter::errorOccurred,
                     &harness.adapter, [&] {
                         assert(!harness.adapter.hasOpenSession());
                         harness.calls.failOpen = false;
                         const bool accepted = harness.adapter.tryOpenFile(replacement);
                         assert(accepted);
                     });

    const bool accepted = harness.adapter.tryOpenFile(QUrl::fromLocalFile("/tmp/a.mov"));
    assert(!accepted && harness.adapter.hasOpenSession());
    assert(harness.calls.open == 2 && harness.calls.play == 1);
    assert(harness.calls.openedPath == "/tmp/b.mov");
}

void crossThreadCommandsAreQueued()
{
    AdapterHarness harness;
    const auto url = QUrl::fromLocalFile("/tmp/a.mov");
    std::thread worker([&] {
        const bool accepted = harness.adapter.tryOpenFile(url);
        assert(!accepted);
        harness.adapter.openFile(url);
    });
    worker.join();
    assert(harness.calls.open == 0);
    QCoreApplication::processEvents();
    assert(harness.calls.open == 1 && harness.calls.play == 1);

    std::thread stopper([&] { harness.adapter.stopDecoding(); });
    stopper.join();
    assert(harness.calls.stop == 0);
    QCoreApplication::processEvents();
    assert(harness.calls.stop == 1 && !harness.adapter.hasOpenSession());
}

void queuedEofBeforeSeekIsStale()
{
    AdapterHarness harness;
    QSignalSpy eof(&harness.adapter, &SdkPlaybackAdapter::endOfFile);
    QSignalSpy audio(&harness.adapter, &SdkPlaybackAdapter::endOfAudio);
    QSignalSpy video(&harness.adapter, &SdkPlaybackAdapter::endOfVideo);
    QSignalSpy positions(&harness.adapter, &SdkPlaybackAdapter::positionChanged);
    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));

    std::thread producer([&] {
        harness.calls.emitPosition(4500ms);
        harness.calls.emitEof();
    });
    producer.join();
    harness.adapter.seek(5000, 1);
    QCoreApplication::processEvents();
    assert(eof.count() == 0 && audio.count() == 0 && video.count() == 0);
    assert(positions.count() == 0);
}

void sameTargetQueuedCompletion()
{
    AdapterHarness harness;
    QSignalSpy completed(&harness.adapter, &SdkPlaybackAdapter::seekCompleted);
    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));
    harness.adapter.seek(5000, 1);
    harness.calls.emitSeekCompleted(5000ms, 5000ms);
    harness.adapter.seek(5000, 2);
    QCoreApplication::processEvents();
    assert(completed.count() == 0);

    harness.calls.emitSeekCompleted(4000ms, 5000ms);
    QCoreApplication::processEvents();
    assert(completed.count() == 0);
    harness.calls.emitSeekCompleted(5000ms, 5010ms);
    harness.calls.emitSeekCompleted(5000ms, 5010ms);
    QCoreApplication::processEvents();
    assert(completed.count() == 1);
    assert(completed.at(0).at(0).toInt() == 2);
    assert(completed.at(0).at(1).toInt() == 7);
}

void eofReopenStopsRemainingNotifications()
{
    AdapterHarness harness;
    QSignalSpy eof(&harness.adapter, &SdkPlaybackAdapter::endOfFile);
    QSignalSpy audio(&harness.adapter, &SdkPlaybackAdapter::endOfAudio);
    QSignalSpy video(&harness.adapter, &SdkPlaybackAdapter::endOfVideo);
    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));
    QObject::connect(&harness.adapter, &SdkPlaybackAdapter::endOfFile,
                     &harness.adapter, [&] {
                         harness.adapter.openFile(QUrl::fromLocalFile("/tmp/b.mov"));
                     });
    harness.calls.emitEof();
    QCoreApplication::processEvents();
    assert(harness.calls.open == 2 && eof.count() == 1);
    assert(audio.count() == 0 && video.count() == 0);
}

void eofSeekInAudioHandlerSkipsVideo()
{
    AdapterHarness harness;
    QSignalSpy video(&harness.adapter, &SdkPlaybackAdapter::endOfVideo);
    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));
    QObject::connect(&harness.adapter, &SdkPlaybackAdapter::endOfAudio,
                     &harness.adapter, [&] { harness.adapter.seek(2000, 3); });
    harness.calls.emitEof();
    QCoreApplication::processEvents();
    assert(harness.calls.seek == 1 && video.count() == 0);
}

void rateChangeInvalidatesOnlyCommandEvents()
{
    AdapterHarness harness;
    QSignalSpy info(&harness.adapter, &SdkPlaybackAdapter::mediaInfoReady);
    QSignalSpy rates(&harness.adapter, &SdkPlaybackAdapter::playbackRateChanged);
    QSignalSpy positions(&harness.adapter, &SdkPlaybackAdapter::positionChanged);
    QSignalSpy eof(&harness.adapter, &SdkPlaybackAdapter::endOfFile);
    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));
    harness.calls.emitMediaInfo();
    harness.calls.emitPosition(300ms);
    harness.calls.emitEof();
    harness.calls.emitPlaybackRateChanged(1.25);
    harness.adapter.setPlaybackRate(1.5);
    QCoreApplication::processEvents();
    assert(info.count() == 1 && rates.count() == 0);
    assert(positions.count() == 0 && eof.count() == 0);
    harness.calls.emitPlaybackRateChanged(1.5);
    QCoreApplication::processEvents();
    assert(rates.count() == 1 && harness.adapter.playbackRate() == 1.5);
}

void fallbackResolvesOnlyMatchingCommands()
{
    AdapterHarness harness;
    QSignalSpy seeks(&harness.adapter, &SdkPlaybackAdapter::seekCompleted);
    QSignalSpy rates(&harness.adapter, &SdkPlaybackAdapter::playbackRateChanged);
    QSignalSpy failures(&harness.adapter, &SdkPlaybackAdapter::nativeRenderingFailed);
    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));
    harness.adapter.seek(5000, 1);
    harness.calls.events->onNativeRenderingFailed();
    harness.adapter.seek(5000, 2);
    QCoreApplication::processEvents();
    assert(failures.count() == 1 && seeks.count() == 0);
    harness.calls.events->onNativeRenderingFailed();
    harness.calls.emitSeekCompleted(5000ms, 5000ms);
    QCoreApplication::processEvents();
    assert(seeks.count() == 1 && seeks.at(0).at(0).toInt() == 2);
    assert(rates.count() == 0);

    harness.calls.events->onNativeRenderingFailed();
    harness.adapter.setPlaybackRate(1.5);
    QCoreApplication::processEvents();
    assert(rates.count() == 0 && harness.adapter.playbackRate() == 1.0);
    harness.calls.currentPlaybackRate = 1.25;
    harness.calls.events->onNativeRenderingFailed();
    QCoreApplication::processEvents();
    assert(rates.count() == 1 && rates.at(0).at(0).toDouble() == 1.25);
    assert(harness.adapter.playbackRate() == 1.25);
    harness.calls.emitPlaybackRateChanged(1.5);
    QCoreApplication::processEvents();
    assert(rates.count() == 1 && harness.adapter.playbackRate() == 1.25);
    harness.adapter.setPlaybackRate(1.75);
    assert(harness.calls.rateChange == 2);
}

void fallbackReentryLeavesNewSeekPending()
{
    AdapterHarness harness;
    QSignalSpy seeks(&harness.adapter, &SdkPlaybackAdapter::seekCompleted);
    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));
    harness.adapter.seek(5000, 1);
    QObject::connect(&harness.adapter, &SdkPlaybackAdapter::nativeRenderingFailed,
                     &harness.adapter, [&] { harness.adapter.seek(5000, 2); });
    harness.calls.events->onNativeRenderingFailed();
    QCoreApplication::processEvents();
    assert(harness.calls.seek == 2 && seeks.count() == 0);
    harness.calls.emitSeekCompleted(5000ms, 5010ms);
    QCoreApplication::processEvents();
    assert(seeks.count() == 1 && seeks.at(0).at(0).toInt() == 2);
}

void rateRollbackReopenSkipsOldError()
{
    AdapterHarness harness;
    QSignalSpy errors(&harness.adapter, &SdkPlaybackAdapter::errorOccurred);
    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));
    QObject::connect(&harness.adapter, &SdkPlaybackAdapter::playbackRateChanged,
                     &harness.adapter, [&] {
                         harness.adapter.openFile(QUrl::fromLocalFile("/tmp/b.mov"));
                     });
    harness.adapter.setPlaybackRate(1.5);
    harness.calls.emitError();
    QCoreApplication::processEvents();
    assert(harness.calls.open == 2 && errors.count() == 0);
}

void openAfterPauseStartsNewSessionPlaying()
{
    AdapterHarness harness;

    harness.adapter.setPaused(true);
    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));

    assert(harness.calls.created == 1);
    assert(harness.calls.play == 1);
    assert(harness.calls.pause == 0);
}

void stopTimeEventsFromOldSessionAreIgnoredAfterReopen()
{
    AdapterHarness harness;
    QSignalSpy errors(&harness.adapter, &SdkPlaybackAdapter::errorOccurred);

    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));
    assert(harness.calls.created == 1);
    harness.calls.emitErrorOnStop = true;

    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/b.mov"));
    QCoreApplication::processEvents();

    assert(harness.calls.created == 2);
    assert(errors.count() == 0);
}

void audioControlsApplyToFutureAndCurrentSession()
{
    AdapterHarness harness;

    harness.adapter.setVolume(0.25f);
    harness.adapter.setMuted(true);
    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));

    assert(harness.calls.created == 1);
    assert(harness.calls.lastAudioControls.volume == 0.25f);
    assert(harness.calls.lastAudioControls.muted);

    harness.adapter.setVolume(0.75f);
    harness.adapter.setMuted(false);

    assert(harness.calls.audioControl == 2);
    assert(harness.calls.lastAudioControls.volume == 0.75f);
    assert(!harness.calls.lastAudioControls.muted);
}

void resumeSeekPassesPlaybackIntentToSession()
{
    AdapterHarness harness;

    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));
    harness.adapter.seek(23678, 1, true);

    assert(harness.calls.created == 1);
    assert(harness.calls.lastSeek == 23678ms);
    assert(harness.calls.lastSeekMode == media_sdk::SeekPlaybackMode::ResumePlayback);
}

void nativeRenderingFailureNotifiesCurrentSessionAndDisablesFutureNative()
{
    AdapterHarness harness;

    harness.adapter.setVideoToolboxDirectRenderingEnabled(true);
    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));
    assert(harness.calls.created == 1);
    assert(harness.calls.preferNativeVideoFrames);
    assert(harness.calls.corePreferNativeVideoFrames);
    assert(harness.calls.coreDecoderBufferPoolEnabled);

    harness.adapter.notifyNativeRenderingFailed();
    assert(harness.calls.nativeRenderingFailure == 1);

    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/b.mov"));
    assert(harness.calls.created == 2);
    assert(!harness.calls.preferNativeVideoFrames);
    assert(!harness.calls.corePreferNativeVideoFrames);
    assert(harness.calls.coreDecoderBufferPoolEnabled);
}

void playbackRateAppliesToFutureSession()
{
    AdapterHarness harness;
    QSignalSpy rates(&harness.adapter, &SdkPlaybackAdapter::playbackRateChanged);

    harness.adapter.setPlaybackRate(1.5);
    assert(rates.count() == 1);
    assert(harness.adapter.playbackRate() == 1.5);

    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));
    assert(harness.calls.currentPlaybackRate == 1.5);
    assert(harness.calls.hasAudioTempoProcessor);
}

void playbackRateWaitsForSdkConfirmationAndPersistsAcrossReopen()
{
    AdapterHarness harness;
    QSignalSpy rates(&harness.adapter, &SdkPlaybackAdapter::playbackRateChanged);
    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));

    harness.adapter.setPlaybackRate(1.25);
    harness.adapter.setPlaybackRate(1.5);
    assert(harness.calls.rateChange == 1);
    assert(harness.calls.lastRequestedPlaybackRate == 1.25);
    assert(rates.count() == 0);
    assert(harness.adapter.playbackRate() == 1.0);

    harness.calls.emitPlaybackRateChanged(1.25);
    QCoreApplication::processEvents();
    assert(rates.count() == 1);
    assert(harness.adapter.playbackRate() == 1.25);

    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/b.mov"));
    assert(harness.calls.currentPlaybackRate == 1.25);
}

void playbackRateFailureRollsBackToConfirmedValue()
{
    AdapterHarness harness;
    QSignalSpy rates(&harness.adapter, &SdkPlaybackAdapter::playbackRateChanged);
    QSignalSpy errors(&harness.adapter, &SdkPlaybackAdapter::errorOccurred);
    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));
    harness.calls.failRateChange = true;

    harness.adapter.setPlaybackRate(1.5);

    assert(rates.count() == 1);
    assert(errors.count() == 1);
    assert(harness.adapter.playbackRate() == 1.0);
}

void asynchronousRateErrorRollsBackPendingSelection()
{
    AdapterHarness harness;
    QSignalSpy rates(&harness.adapter, &SdkPlaybackAdapter::playbackRateChanged);
    harness.adapter.openFile(QUrl::fromLocalFile("/tmp/a.mov"));
    harness.adapter.setPlaybackRate(1.5);

    harness.calls.emitError();
    QCoreApplication::processEvents();

    assert(rates.count() == 1);
    assert(harness.adapter.playbackRate() == 1.0);
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);

    queuedEofBeforeSeekIsStale();
    sameTargetQueuedCompletion();
    eofReopenStopsRemainingNotifications();
    openFailureNeverPlays();
    synchronousOpenFailureCanReopen();
    crossThreadCommandsAreQueued();
    eofSeekInAudioHandlerSkipsVideo();
    rateChangeInvalidatesOnlyCommandEvents();
    fallbackResolvesOnlyMatchingCommands();
    fallbackReentryLeavesNewSeekPending();
    rateRollbackReopenSkipsOldError();
    openAfterPauseStartsNewSessionPlaying();
    stopTimeEventsFromOldSessionAreIgnoredAfterReopen();
    audioControlsApplyToFutureAndCurrentSession();
    resumeSeekPassesPlaybackIntentToSession();
    nativeRenderingFailureNotifiesCurrentSessionAndDisablesFutureNative();
    playbackRateAppliesToFutureSession();
    playbackRateWaitsForSdkConfirmationAndPersistsAcrossReopen();
    playbackRateFailureRollsBackToConfirmedValue();
    asynchronousRateErrorRollsBackPendingSelection();
    return 0;
}
