#include "playback/QtAudioOutput.h"

#include <QAudioDevice>
#include <QAudioSink>
#include <QElapsedTimer>
#include <QMediaDevices>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <future>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

using media_sdk::MediaErrorCode;
using media_sdk::Result;
using media_sdk::runtime::AudioBufferView;
using media_sdk::runtime::AudioFormat;
using media_sdk::runtime::AudioSampleFormat;
using media_sdk::runtime::ClockSnapshot;
using media_sdk::runtime::Generation;
using media_sdk::runtime::isPlaybackRateSupported;
using media_sdk::runtime::mediaDurationForPlaybackDuration;
using media_sdk::runtime::playbackRatesEqual;

namespace {

Result<void> failure(const char* message, MediaErrorCode code = MediaErrorCode::InternalStateError)
{
    return Result<void>::failure({ code, message, {} });
}

class SinkDevice final : public QtAudioOutput::Device
{
public:
    Result<void> open(const AudioFormat& format) override
    {
        m_pcm.setSampleRate(format.sampleRate);
        m_pcm.setChannelCount(format.channels);
        if (QMediaDevices::defaultAudioOutput().isNull())
            return failure("No default audio output device", MediaErrorCode::OpenFailed);
        return Result<void>::success();
    }

    Result<void> resume() override
    {
        if (!m_sink) {
            // A seek can follow a device change, even while playback is paused.
            m_output = QMediaDevices::defaultAudioOutput();
            if (m_output.isNull())
                return failure("No default audio output device", MediaErrorCode::OpenFailed);
            m_pcm.setSampleFormat(QAudioFormat::Float);
            // Qt's WASAPI sink converts to the mix format at start(). The
            // endpoint's native formats can exclude 44.1 kHz or mono input.
#if !defined(Q_OS_WIN)
            if (!m_output.isFormatSupported(m_pcm)) {
                m_pcm.setSampleFormat(QAudioFormat::Int16);
                if (!m_output.isFormatSupported(m_pcm))
                    return failure("Audio device does not support this sample rate or channel count",
                                   MediaErrorCode::UnsupportedFormat);
            }
#endif
            m_sink = std::make_unique<QAudioSink>(m_output, m_pcm);
            if (m_sink->isNull()) {
                m_sink.reset();
                return failure("Cannot create Qt audio output", MediaErrorCode::OpenFailed);
            }
            m_sink->setBufferSize(m_pcm.bytesForDuration(60'000));
            m_stream = m_sink->start();
        } else {
            m_sink->resume();
        }
        if (failed() || m_sink->state() == QtAudio::SuspendedState)
            return failure("Cannot start Qt audio output", MediaErrorCode::OpenFailed);
        return Result<void>::success();
    }

    void pause() override
    {
        if (m_stream)
            m_sink->suspend();
    }

    void reset() override
    {
        m_stream = nullptr;
        if (m_sink)
            m_sink->reset();
        // A stopped Windows audio client can retain PCM. Give each new
        // timeline a fresh client, including seeks made while suspended.
        m_sink.reset();
    }

    void close() override
    {
        reset();
        m_output = {};
    }

    bool failed() const override
    {
        if (!m_stream || m_sink->state() == QtAudio::StoppedState)
            return true;
#if defined(Q_OS_WIN)
        // The push-mode timer can signal idle after endpoint loss. Zero
        // writable bytes is not a drained device in that case.
        if (m_sink->state() == QtAudio::IdleState && m_sink->bytesFree() == 0) {
            const auto devices = QMediaDevices::audioOutputs();
            if (std::none_of(devices.cbegin(), devices.cend(), [this](const QAudioDevice& device) {
                    return device.id() == m_output.id();
                }))
                return true;
        }
#endif
        const auto error = m_sink->error();
        return error != QtAudio::NoError && error != QtAudio::UnderrunError;
    }

    int queuedFrames() const override
    {
        const auto free = m_sink->bytesFree();
        // On Windows a lost endpoint may still be listed for a short time.
        // Let the watchdog handle idle with no available buffer space.
        if (m_sink->state() == QtAudio::IdleState && free > 0)
            return 0;
        const auto bytes = std::max<qsizetype>(0, m_sink->bufferSize() - free);
        return static_cast<int>(bytes / m_pcm.bytesPerFrame());
    }

    int writeFrames(std::span<const std::byte> samples) override
    {
        const auto frames = std::min<qint64>(
            samples.size() / (sizeof(float) * m_pcm.channelCount()),
            m_sink->bytesFree() / m_pcm.bytesPerFrame());
        if (frames <= 0)
            return 0;

        const char* data = reinterpret_cast<const char*>(samples.data());
        if (m_pcm.sampleFormat() == QAudioFormat::Int16) {
            m_pcm16.resize(frames * m_pcm.channelCount());
            for (std::size_t i = 0; i < m_pcm16.size(); ++i) {
                float value;
                std::memcpy(&value, data + i * sizeof(float), sizeof(float));
                m_pcm16[i] = std::isfinite(value)
                    ? static_cast<qint16>(std::clamp(value * 32768.0f, -32768.0f, 32767.0f))
                    : 0;
            }
            data = reinterpret_cast<const char*>(m_pcm16.data());
        }
        const auto written = m_stream->write(data, frames * m_pcm.bytesPerFrame());
        if (written < 0 || written % m_pcm.bytesPerFrame() != 0 || failed())
            return -1;
        return static_cast<int>(written / m_pcm.bytesPerFrame());
    }

private:
    QAudioDevice m_output;
    QAudioFormat m_pcm;
    std::unique_ptr<QAudioSink> m_sink;
    QIODevice* m_stream = nullptr; // Borrowed from QAudioSink until reset().
    std::vector<qint16> m_pcm16;
};

} // namespace

// The SDK writes from its audio producer and issues controls from other threads.
// Only this event loop touches the sink. It never waits on the producer or GUI.
class QtAudioOutput::Worker final : public QObject
{
public:
    explicit Worker(std::unique_ptr<Device> device)
        : m_device(std::move(device))
    {
        m_timer.setTimerType(Qt::PreciseTimer);
        m_timer.setInterval(4);
        connect(&m_timer, &QTimer::timeout, this, &Worker::pump);
    }

    Result<void> open(const AudioFormat& format)
    {
        close();
        if (format.channels <= 0 || format.channels > 32 || format.sampleRate <= 0
            || format.sampleFormat != AudioSampleFormat::Float32) {
            return failure("Qt audio requires interleaved Float32 PCM", MediaErrorCode::UnsupportedFormat);
        }
        if (!m_device)
            return failure("Missing Qt audio device", MediaErrorCode::OpenFailed);
        auto result = m_device->open(format);
        if (!result.ok()) {
            m_device->close();
            return result;
        }
        m_format = format;
        m_generation = 1;
        m_paused = true;
        publish({});
        return result;
    }

    void pause()
    {
        if (!m_generation || m_paused)
            return;
        m_timer.stop();
        m_device->pause();
        m_paused = true;
        publish(snapshot());
    }

    Result<void> resume()
    {
        if (!m_generation)
            return failure("Qt audio output is closed");
        if (!m_paused)
            return Result<void>::success();
        auto result = m_device->resume();
        if (!result.ok()) {
            failDevice();
            return result;
        }
        m_paused = false;
        m_progress.start();
        pump();
        if (!m_generation)
            return failure("Qt audio device failed during resume");
        return result;
    }

    Result<void> flush()
    {
        if (!m_generation)
            return Result<void>::success();
        const bool restart = !m_paused;
        cancel();
        ++m_generation;
        m_device->reset();
        m_paused = true;
        publish({});
        return restart ? resume() : Result<void>::success();
    }

    void close()
    {
        if (!m_generation)
            return;
        cancel();
        m_device->close();
        m_generation = 0;
        m_paused = false;
        publish({});
    }

    ClockSnapshot snapshot() const
    {
        std::scoped_lock lock(m_mutex);
        return m_clock;
    }

    void submit(AudioBufferView buffer, std::promise<Result<void>> completion)
    {
        if (!m_generation || buffer.generation != m_generation || m_pending
            || !isPlaybackRateSupported(buffer.playbackRate)
            || (m_anchored && !playbackRatesEqual(m_rate, buffer.playbackRate))
            || buffer.bytes.size() % frameBytes() != 0) {
            completion.set_value(failure("Qt audio rejected a stale or invalid buffer"));
            return;
        }
        if (buffer.bytes.empty()) {
            completion.set_value(Result<void>::success());
            return;
        }
        m_pending.emplace(std::move(completion));
        m_buffer = buffer;
        m_retriedStart = false;
        m_progress.start();
        if (!m_paused)
            pump();
    }

private:
    std::size_t frameBytes() const { return sizeof(float) * m_format.channels; }

    void publish(ClockSnapshot clock)
    {
        clock.generation = m_generation;
        clock.paused = m_paused;
        std::scoped_lock lock(m_mutex);
        m_clock = clock;
    }

    void finishWrite(Result<void> result)
    {
        // Release the borrowed PCM view before the producer can reuse it.
        m_buffer = {};
        if (m_pending) {
            m_pending->set_value(std::move(result));
            m_pending.reset();
        }
    }

    void cancel()
    {
        m_timer.stop();
        m_anchored = false;
        m_partial = false;
        m_anchor = {};
        m_submitted = 0;
        m_played = 0;
        if (m_pending)
            finishWrite(failure("Qt audio write cancelled"));
    }

    void failDevice()
    {
        finishWrite(failure("Qt audio output failed or stalled"));
        close();
    }

    void pump()
    {
        if (!m_generation || m_paused)
            return;
        if (m_device->failed()) {
            failDevice();
            return;
        }

        if (m_pending) {
            const int accepted = m_device->writeFrames(m_buffer.bytes);
            if (accepted < 0 || static_cast<std::size_t>(accepted) > m_buffer.bytes.size() / frameBytes()) {
                failDevice();
                return;
            }
            if (accepted > 0) {
                if (!m_anchored || (m_played == m_submitted && !m_partial)) {
                    m_anchor = m_buffer.pts;
                    m_rate = m_buffer.playbackRate;
                    m_submitted = m_played = 0;
                    m_anchored = true;
                }
                m_buffer.bytes = m_buffer.bytes.subspan(accepted * frameBytes());
                m_partial = !m_buffer.bytes.empty();
                m_submitted += accepted;
                m_progress.restart();
            }
        }

        const auto played = std::max(m_played, m_submitted - m_device->queuedFrames());
        if (played > m_played) {
            m_played = played;
            m_progress.restart();
        }
        const auto duration = [this](std::int64_t frames) {
            return std::chrono::microseconds(frames * 1'000'000 / m_format.sampleRate);
        };
        publish({
            .position = m_anchor + mediaDurationForPlaybackDuration(duration(m_played), m_rate),
            .queuedDuration = duration(m_submitted - m_played),
            .valid = m_anchored,
        });

        if (m_pending && m_buffer.bytes.empty())
            finishWrite(Result<void>::success());
        // A very short final write can stay below PulseAudio's prebuffer
        // threshold. Uncork once to start playback without adding silence.
#if defined(Q_OS_LINUX)
        if (!m_pending && m_played < m_submitted && !m_retriedStart && m_progress.elapsed() >= 150) {
            m_retriedStart = true;
            m_device->pause();
            if (!m_device->resume().ok()) {
                failDevice();
                return;
            }
        }
#endif
        if (!m_pending && m_played == m_submitted)
            m_timer.stop();
        else if (m_progress.elapsed() >= 3000)
            failDevice();
        else if (!m_timer.isActive())
            m_timer.start();
    }

    std::unique_ptr<Device> m_device;
    QTimer m_timer { this };
    QElapsedTimer m_progress;
    AudioFormat m_format;
    Generation m_generation = 0;
    bool m_paused = false;
    bool m_anchored = false;
    bool m_partial = false;
    bool m_retriedStart = false;
    double m_rate = 1.0;
    std::chrono::microseconds m_anchor {};
    std::int64_t m_submitted = 0;
    std::int64_t m_played = 0;
    AudioBufferView m_buffer;
    std::optional<std::promise<Result<void>>> m_pending;
    mutable std::mutex m_mutex;
    ClockSnapshot m_clock;
};

QtAudioOutput::QtAudioOutput()
    : QtAudioOutput(std::make_unique<SinkDevice>())
{
}

QtAudioOutput::QtAudioOutput(std::unique_ptr<Device> device)
    : m_worker(std::make_unique<Worker>(std::move(device)))
{
    m_worker->moveToThread(&m_thread);
    m_thread.start();
}

QtAudioOutput::~QtAudioOutput()
{
    auto* owner = QThread::currentThread();
    QMetaObject::invokeMethod(m_worker.get(), [this, owner] {
        m_worker->close();
        m_worker->moveToThread(owner);
    }, Qt::BlockingQueuedConnection);
    m_thread.quit();
    m_thread.wait();
}

Result<void> QtAudioOutput::open(const AudioFormat& format)
{
    auto result = Result<void>::success();
    QMetaObject::invokeMethod(m_worker.get(), [&] { result = m_worker->open(format); },
                              Qt::BlockingQueuedConnection);
    return result;
}

Result<void> QtAudioOutput::write(AudioBufferView buffer)
{
    // One in-flight write provides backpressure without a second PCM queue.
    std::promise<Result<void>> completion;
    auto result = completion.get_future();
    QMetaObject::invokeMethod(m_worker.get(), [this, buffer, done = std::move(completion)]() mutable {
        m_worker->submit(buffer, std::move(done));
    }, Qt::QueuedConnection);
    return result.get();
}

ClockSnapshot QtAudioOutput::clock() const
{
    return m_worker->snapshot();
}

void QtAudioOutput::pause()
{
    QMetaObject::invokeMethod(m_worker.get(), &Worker::pause, Qt::BlockingQueuedConnection);
}

Result<void> QtAudioOutput::resume()
{
    auto result = Result<void>::success();
    QMetaObject::invokeMethod(m_worker.get(), &Worker::resume, Qt::BlockingQueuedConnection,
                              qReturnArg(result));
    return result;
}

Result<void> QtAudioOutput::flush()
{
    auto result = Result<void>::success();
    QMetaObject::invokeMethod(m_worker.get(), &Worker::flush, Qt::BlockingQueuedConnection,
                              qReturnArg(result));
    return result;
}

void QtAudioOutput::close()
{
    QMetaObject::invokeMethod(m_worker.get(), &Worker::close, Qt::BlockingQueuedConnection);
}
