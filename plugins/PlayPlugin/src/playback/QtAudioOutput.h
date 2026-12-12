#pragma once

#include "media_sdk/runtime/AudioOutput.h"

#include <QThread>
#include <memory>

class QtAudioOutput final : public media_sdk::runtime::IAudioOutput
{
public:
    // Called exclusively on the audio thread. Frame counts are per channel.
    class Device
    {
    public:
        virtual ~Device() = default;
        virtual media_sdk::Result<void> open(const media_sdk::runtime::AudioFormat& format) = 0;
        virtual media_sdk::Result<void> resume() = 0;
        virtual void pause() = 0;
        virtual void reset() = 0;
        virtual void close() = 0;
        virtual bool failed() const = 0;
        virtual int queuedFrames() const = 0;
        // Non-blocking, returns frames accepted, zero for full or -1 on failure.
        virtual int writeFrames(std::span<const std::byte> samples) = 0;
    };

    QtAudioOutput();
    explicit QtAudioOutput(std::unique_ptr<Device> device);
    ~QtAudioOutput() override;

    media_sdk::Result<void> open(const media_sdk::runtime::AudioFormat& format) override;
    media_sdk::Result<void> write(media_sdk::runtime::AudioBufferView buffer) override;
    media_sdk::runtime::ClockSnapshot clock() const override;
    void pause() override;
    media_sdk::Result<void> resume() override;
    media_sdk::Result<void> flush() override;
    void close() override;

private:
    class Worker;
    QThread m_thread;
    std::unique_ptr<Worker> m_worker;
};
