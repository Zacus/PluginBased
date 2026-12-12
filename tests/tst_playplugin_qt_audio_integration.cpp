#include "playback/PlayPluginSession.h"
#include "playback/PlayerEngine.h"
#include "playback/QtAudioOutput.h"
#include "video/FFmpegSurface.h"
#include "../sdk/media_core/tests/VideoBurstMov.h"

#include <QAudioDevice>
#include <QByteArray>
#include <QCoreApplication>
#include <QDataStream>
#include <QFile>
#include <QMediaDevices>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>

#include <array>
#include <memory>

namespace {

constexpr int mediaSeconds = 6;
constexpr int framesPerSecond = 25;

QByteArray silentPcmWav(quint32 sampleRate)
{
    constexpr quint16 channels = 2;
    constexpr quint16 frameBytes = channels * sizeof(qint16);
    const quint32 dataBytes = mediaSeconds * sampleRate * frameBytes;

    QByteArray bytes;
    QDataStream out(&bytes, QIODevice::WriteOnly);
    out.setByteOrder(QDataStream::LittleEndian);
    out.writeRawData("RIFF", 4);
    out << quint32(36 + dataBytes);
    out.writeRawData("WAVEfmt ", 8);
    out << quint32(16) << quint16(1) << channels << sampleRate
        << quint32(sampleRate * frameBytes) << frameBytes << quint16(16);
    out.writeRawData("data", 4);
    out << dataBytes;
    out.writeRawData(QByteArray(dataBytes, '\0').constData(), dataBytes);
    return bytes;
}

QByteArray videoOnlyY4m()
{
    // Encode the frame number in luma so a cached preview cannot satisfy a seek.
    constexpr int pixels = 32 * 24;
    QByteArray bytes("YUV4MPEG2 W32 H24 F25:1 Ip A1:1 C420jpeg\n");
    for (int frame = 0; frame < mediaSeconds * framesPerSecond; ++frame) {
        bytes.append("FRAME\n");
        bytes.append(pixels, static_cast<char>(16 + frame));
        bytes.append(pixels / 2, static_cast<char>(128));
    }
    return bytes;
}

} // namespace

class PlayPluginQtAudioIntegrationTest : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
        // Exercise the production startup order before querying Qt on the GUI thread.
        QtAudioOutput initial;
        const auto result = initial.open({ 48000, 2, media_sdk::runtime::AudioSampleFormat::Float32 });
        const bool available = !QMediaDevices::defaultAudioOutput().isNull();
        QCOMPARE(result.ok(), available);
        if (qEnvironmentVariableIntValue("PLUGINBASED_REQUIRE_AUDIO_DEVICE"))
            QVERIFY2(available, "Expected an audio device");
    }

    void shortAudioTail()
    {
        if (QMediaDevices::defaultAudioOutput().isNull()) {
            QVERIFY2(!qEnvironmentVariableIntValue("PLUGINBASED_REQUIRE_AUDIO_DEVICE"),
                     "Required audio output disappeared before the short audio tail test");
            QSKIP("No default audio output for the short audio tail test");
        }

        using namespace std::chrono_literals;
        QtAudioOutput output;
        QVERIFY(output.open({ 48000, 2, media_sdk::runtime::AudioSampleFormat::Float32 }).ok());
        QVERIFY(output.resume().ok());
        output.pause();
        QVERIFY(output.flush().ok());
        QVERIFY(output.resume().ok());
        std::array<float, 240 * 2> pcm {};
        QVERIFY(output.write({ std::as_bytes(std::span(pcm)), 2s, 2, 1.5 }).ok());
        QTRY_COMPARE_WITH_TIMEOUT(output.clock().queuedDuration, 0us, 5000);
        const auto drained = output.clock();
        QVERIFY(drained.valid);
        QCOMPARE(drained.position, 2007500us);
    }

    void playback_data()
    {
        QTest::addColumn<bool>("hasVideo");
        QTest::addColumn<bool>("hasAudio");
        QTest::addColumn<int>("sampleRate");
        QTest::newRow("video-without-audio-track") << true << false << 0;
        QTest::newRow("silent-stereo-pcm") << false << true << 48000;
        QTest::newRow("silent-stereo-44100") << false << true << 44100;
        QTest::newRow("video-and-mono-pcm") << true << true << 48000;
    }

    void playback()
    {
        QFETCH(bool, hasVideo);
        QFETCH(bool, hasAudio);
        QFETCH(int, sampleRate);
        if (hasAudio && QMediaDevices::defaultAudioOutput().isNull()) {
            QVERIFY2(!qEnvironmentVariableIntValue("PLUGINBASED_REQUIRE_AUDIO_DEVICE"),
                     "Required audio output disappeared before the PCM playback test");
            QSKIP("No default audio output for the PCM playback test");
        }

        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto name = hasAudio ? (hasVideo ? "音视频.mov" : "静音.wav") : "画面.y4m";
        const auto path = directory.filePath(QString::fromUtf8(name));
        if (hasVideo && hasAudio) {
            const auto mov = media_sdk::test::writeVideoBurstMov(
                mediaSeconds * framesPerSecond / 2, framesPerSecond, 32, false, sampleRate);
            QVERIFY(QFile::rename(QString::fromStdU16String(mov.u16string()), path));
        } else {
            QFile media(path);
            QVERIFY2(media.open(QIODevice::WriteOnly), qPrintable(media.errorString()));
            const auto bytes = hasVideo ? videoOnlyY4m() : silentPcmWav(sampleRate);
            QCOMPARE(media.write(bytes), bytes.size());
        }
        const auto url = QUrl::fromLocalFile(path);

        FFmpegSurface first, second;
        PlayPluginSession session(std::make_unique<PlayerEngine>());
        auto* const engine = session.engine();
        QSignalSpy errors(engine, &PlayerEngine::errorOccurred);
        QSignalSpy ended(engine, &PlayerEngine::endOfMedia);
        QSignalSpy mediaChanges(engine, &PlayerEngine::currentMediaChanged);
        engine->setMuted(true);
        QVERIFY(session.activateSurface(&first));
        engine->open(url);
        QTRY_VERIFY(!errors.isEmpty() || (engine->canChangeRate() && engine->position() > 0
                                          && (!hasVideo || first.lastFrame)));
        QVERIFY2(errors.isEmpty(), qPrintable(engine->errorString()));
        QCOMPARE(engine->duration(), mediaSeconds * 1000);
        QCOMPARE(engine->playbackState(), PlayerEngine::Playing);
        QCOMPARE(engine->currentMedia()->width(), hasVideo ? 32 : 0);

        engine->pause();
        QCOMPARE(engine->playbackState(), PlayerEngine::Paused);
        QVERIFY(session.deactivateSurface(&first));
        QVERIFY(session.activateSurface(&second));
        QCOMPARE(engine->playbackState(), PlayerEngine::Paused);
        const auto pausedAt = engine->position();
        engine->play();
        QTRY_VERIFY(!errors.isEmpty() || engine->position() > pausedAt);
        QVERIFY2(errors.isEmpty(), qPrintable(engine->errorString()));

        engine->setPlaybackRate(1.5);
        QTRY_VERIFY(!errors.isEmpty() || !engine->playbackRateChangePending());
        QVERIFY2(errors.isEmpty(), qPrintable(engine->errorString()));
        QCOMPARE(engine->playbackRate(), 1.5);
        QVERIFY(session.deactivateSurface(&second));
        QCOMPARE(engine->playbackState(), PlayerEngine::Paused);
        QVERIFY(engine->hasOpenSession());
        const auto leftAt = engine->position();
        QVERIFY(session.activateSurface(&first));
        QCOMPARE(engine->playbackState(), PlayerEngine::Playing);
        QCOMPARE(engine->playbackRate(), 1.5);
        QVERIFY(engine->muted());
        QTRY_VERIFY(!errors.isEmpty() || engine->position() > leftAt);
        QVERIFY2(errors.isEmpty(), qPrintable(engine->errorString()));
        QCOMPARE(mediaChanges.size(), 1);
        QCOMPARE(ended.size(), 0);

        // The position property changes optimistically. Wait for SDK confirmation
        // and subsequent clock progress before checking the final drain.
        constexpr qint64 targetMs = (mediaSeconds - 1) * 1000;
        QVERIFY(engine->canChangeRate());
        engine->seek(targetMs);
        QTRY_VERIFY(!errors.isEmpty() || (engine->canChangeRate() && engine->position() > targetMs));
        QVERIFY2(errors.isEmpty(), qPrintable(engine->errorString()));
        QTRY_VERIFY(!errors.isEmpty() || !ended.isEmpty());
        QVERIFY2(errors.isEmpty(), qPrintable(engine->errorString()));
        QCOMPARE(engine->playbackState(), PlayerEngine::Paused);
        QVERIFY(!engine->canResumeAfterNavigation());
        if (hasVideo) {
            QVERIFY(first.lastFrame && first.lastFrame->frame);
            const auto& frame = first.lastFrame->frame;
            QVERIFY(frame->data[0]);
            // RGB to limited-range YUV conversion in the MOV changes the luma.
            QVERIFY(frame->data[0][0] >= (mediaSeconds - 1) * framesPerSecond);
        } else {
            QCOMPARE(first.submissions + second.submissions, 0);
        }

        QVERIFY(session.deactivateSurface(&first));
        QVERIFY(session.activateSurface(&second));
        QCOMPARE(engine->playbackState(), PlayerEngine::Paused);
        QCOMPARE(ended.size(), 1);

        // Close with active work, then drain any queued callbacks from either open.
        engine->open(url);
        QTRY_VERIFY(!errors.isEmpty() || engine->position() > 0);
        QVERIFY2(errors.isEmpty(), qPrintable(engine->errorString()));
        QCOMPARE(engine->playbackState(), PlayerEngine::Playing);
        session.shutdown();
        QCoreApplication::processEvents();
        QCOMPARE(engine->playbackState(), PlayerEngine::Stopped);
        QVERIFY(!engine->hasOpenSession());
        QVERIFY(!session.activeSurface());
        QVERIFY(!session.activateSurface(&first));
        QVERIFY2(errors.isEmpty(), qPrintable(engine->errorString()));
        QCOMPARE(ended.size(), 1);
    }
};

QTEST_GUILESS_MAIN(PlayPluginQtAudioIntegrationTest)
#include "tst_playplugin_qt_audio_integration.moc"
