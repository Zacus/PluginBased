#include "playback/QtAudioOutput.h"

#include <QScopeGuard>
#include <QSemaphore>
#include <QTest>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace {

using media_sdk::Result;
using namespace media_sdk::runtime;
using namespace std::chrono_literals;

constexpr AudioFormat format { 48'000, 2, AudioSampleFormat::Float32 };
constexpr int frameBytes = format.channels * sizeof(float);
constexpr int frames = 480; // 10 ms of device time.

struct DeviceProbe {
    int capacity = frames;
    std::atomic<int> queued { 0 };
    std::atomic<bool> running { false };
    std::atomic<bool> disconnected { false };
    std::atomic<bool> rejectWrites { false };
    std::atomic<int> closes { 0 };
    QSemaphore full;

    // Read only after the output thread has stopped.
    std::vector<std::byte> received;
    std::thread::id deviceThread;
    bool changedThreads = false;
    std::mutex threadMutex;

    bool consume(int count)
    {
        if (!running.load() || count > queued.load())
            return false;
        queued -= count;
        return true;
    }
};

class FakeDevice final : public QtAudioOutput::Device
{
public:
    explicit FakeDevice(DeviceProbe& probe) : m_probe(probe) {}

    Result<void> open(const AudioFormat&) override
    {
        recordThread();
        return Result<void>::success();
    }

    Result<void> resume() override
    {
        recordThread();
        m_probe.running = true;
        return Result<void>::success();
    }

    void pause() override
    {
        recordThread();
        m_probe.running = false;
    }

    void reset() override
    {
        recordThread();
        m_probe.running = false;
        m_probe.queued = 0;
    }

    void close() override
    {
        reset();
        ++m_probe.closes;
    }

    bool failed() const override
    {
        recordThread();
        return m_probe.disconnected.load();
    }

    int queuedFrames() const override
    {
        recordThread();
        return m_probe.queued.load();
    }

    int writeFrames(std::span<const std::byte> samples) override
    {
        recordThread();
        if (!m_probe.running.load() || m_probe.rejectWrites.load() || samples.size() % frameBytes)
            return -1;
        const auto available = m_probe.capacity - m_probe.queued.load();
        if (!available) {
            m_probe.full.release();
            return 0;
        }
        const int count = std::min(available, static_cast<int>(samples.size() / frameBytes));
        const auto accepted = samples.first(count * frameBytes);
        m_probe.received.insert(m_probe.received.end(), accepted.begin(), accepted.end());
        m_probe.queued += count;
        return count;
    }

private:
    void recordThread() const
    {
        std::scoped_lock lock(m_probe.threadMutex);
        const auto current = std::this_thread::get_id();
        if (m_probe.deviceThread == std::thread::id {})
            m_probe.deviceThread = current;
        else if (current != m_probe.deviceThread)
            m_probe.changedThreads = true;
    }

    DeviceProbe& m_probe;
};

} // namespace

class PlayPluginQtAudioOutputTest : public QObject
{
    Q_OBJECT

private slots:
    void pausePreservesQueueAndClock()
    {
        DeviceProbe probe;
        QtAudioOutput output(std::make_unique<FakeDevice>(probe));
        QVERIFY(output.open(format).ok());
        QVERIFY(output.resume().ok());
        std::array<float, frames * format.channels> pcm {};
        const auto bytes = std::as_bytes(std::span(pcm));
        QVERIFY(output.write({ bytes, 250ms, 1 }).ok());
        QVERIFY(output.clock().valid);
        QCOMPARE(output.clock().position, 250000us);
        QCOMPARE(output.clock().queuedDuration, 10000us);
        QVERIFY(probe.consume(240));
        QTRY_COMPARE(output.clock().position, 255000us);

        output.pause();
        QVERIFY(output.clock().paused);
        QVERIFY(!probe.consume(240));
        QCOMPARE(output.clock().queuedDuration, 5000us);
        QCOMPARE(output.clock().position, 255000us);
        QVERIFY(output.resume().ok());
        QVERIFY(!output.clock().paused);
        QVERIFY(probe.consume(240));
        QTRY_COMPARE(output.clock().queuedDuration, 0us);
        QCOMPARE(output.clock().position, 260000us);

        QVERIFY(!output.write({ bytes, 260ms, 1, 1.5 }).ok());
        QVERIFY(output.flush().ok());
        QCOMPARE(output.clock().generation, Generation { 2 });
        QVERIFY(output.write({ bytes, 500ms, 2, 1.5 }).ok());
        QCOMPARE(output.clock().queuedDuration, 10000us);
        QVERIFY(probe.consume(240));
        QTRY_COMPARE(output.clock().position, 507500us);
        QCOMPARE(output.clock().queuedDuration, 5000us);
        QVERIFY(probe.consume(240));
        QTRY_COMPARE(output.clock().queuedDuration, 0us);
        QCOMPARE(output.clock().position, 515000us);
    }

    void partialWritesPreserveSamplesAndThreadAffinity()
    {
        DeviceProbe probe;
        probe.capacity = 240;
        std::array<float, frames * format.channels> pcm {};
        for (std::size_t i = 0; i < pcm.size(); ++i)
            pcm[i] = static_cast<float>(i) / pcm.size();
        const auto bytes = std::as_bytes(std::span(pcm));
        {
            QtAudioOutput output(std::make_unique<FakeDevice>(probe));
            QVERIFY(output.open(format).ok());
            QVERIFY(output.resume().ok());
            auto writer = std::async(std::launch::async, [&] {
                return output.write({ bytes, 1s, 1 });
            });
            const auto cleanup = qScopeGuard([&] { output.close(); });
            QVERIFY(probe.full.tryAcquire(1, 5000));
            QVERIFY(writer.wait_for(0ms) == std::future_status::timeout);
            output.pause();
            QVERIFY(!probe.consume(240));
            QVERIFY(output.resume().ok());
            QVERIFY(probe.consume(240));
            QVERIFY(writer.wait_for(5s) == std::future_status::ready);
            QVERIFY(writer.get().ok());
            QCOMPARE(output.clock().position, 1005000us);
            QCOMPARE(output.clock().queuedDuration, 5000us);
            QVERIFY(output.flush().ok());
        }
        QVERIFY(std::ranges::equal(probe.received, bytes));
        QVERIFY(probe.deviceThread != std::this_thread::get_id());
        QVERIFY(!probe.changedThreads);
        QCOMPARE(probe.closes.load(), 1);
    }

    void blockedWriter_data()
    {
        QTest::addColumn<QString>("action");
        QTest::newRow("flush") << QStringLiteral("flush");
        QTest::newRow("close") << QStringLiteral("close");
        QTest::newRow("device lost") << QStringLiteral("disconnect");
    }

    void blockedWriter()
    {
        QFETCH(QString, action);
        DeviceProbe probe;
        probe.capacity = 240;
        QtAudioOutput output(std::make_unique<FakeDevice>(probe));
        QVERIFY(output.open(format).ok());
        QVERIFY(output.resume().ok());
        std::array<float, frames * format.channels> pcm {};
        const auto bytes = std::as_bytes(std::span(pcm));
        auto writer = std::async(std::launch::async, [&] {
            return output.write({ bytes, 200ms, 1 });
        });
        const auto cleanup = qScopeGuard([&] { output.close(); });
        // Wait for actual backpressure, independent of the worker's pump interval.
        QVERIFY(probe.full.tryAcquire(1, 5000));
        QVERIFY(writer.wait_for(0ms) == std::future_status::timeout);
        if (action == "flush") {
            QVERIFY(output.flush().ok());
        } else if (action == "close") {
            output.close();
        } else {
            probe.disconnected = true;
        }
        QVERIFY(writer.wait_for(5s) == std::future_status::ready);
        QVERIFY(!writer.get().ok());
        // A device failure can resolve the writer before publishing the stopped clock.
        const Generation expectedGeneration = action == "flush" ? 2 : 0;
        QTRY_COMPARE(output.clock().generation, expectedGeneration);
        QCOMPARE(probe.queued.load(), 0);
        QCOMPARE(output.clock().queuedDuration, 0us);
        const auto next = bytes.first(120 * frameBytes);
        QVERIFY(!output.write({ next, 200ms, 1 }).ok());
        if (action == "flush") {
            QVERIFY(output.write({ next, 800ms, 2, 2.0 }).ok());
            QCOMPARE(output.clock().position, 800000us);
            QCOMPARE(output.clock().queuedDuration, 2500us);
        } else {
            QVERIFY(!output.clock().valid);
            QCOMPARE(probe.closes.load(), 1);
        }
    }

    void unavailableDeviceAndWriteFailure()
    {
        QtAudioOutput absent(nullptr);
        QVERIFY(!absent.open(format).ok());
        QVERIFY(!absent.clock().valid);
        absent.close();

        DeviceProbe probe;
        QtAudioOutput output(std::make_unique<FakeDevice>(probe));
        QVERIFY(!output.open({ 48000, 2, AudioSampleFormat::Float32Planar }).ok());
        QVERIFY(output.open(format).ok());
        QVERIFY(output.resume().ok());
        std::array<float, 2> pcm {};
        const auto bytes = std::as_bytes(std::span(pcm));
        QVERIFY(!output.write({ bytes.first(1), 0ms, 1 }).ok());
        QVERIFY(!output.write({ bytes, 0ms, 1, 0.0 }).ok());
        probe.rejectWrites = true;
        QVERIFY(!output.write({ bytes, 0ms, 1 }).ok());
        QTRY_COMPARE(output.clock().generation, Generation { 0 });
        QCOMPARE(probe.closes.load(), 1);
        QVERIFY(!output.clock().valid);
        QVERIFY(!output.write({ bytes, 0ms, 1 }).ok());
        probe.rejectWrites = false;
        QVERIFY(output.open(format).ok());
        QVERIFY(output.resume().ok());
        QVERIFY(output.write({ bytes, 100ms, 1 }).ok());
        output.close();
        QVERIFY(!output.clock().valid);
        QCOMPARE(probe.closes.load(), 2);
    }
};

QTEST_GUILESS_MAIN(PlayPluginQtAudioOutputTest)
#include "tst_playplugin_qt_audio_output.moc"
