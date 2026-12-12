#pragma once

#include "SessionTimeline.h"

#include "media_sdk/Player.h"
#include "media_sdk/Result.h"
#include "media_sdk/runtime/AudioOutput.h"
#include "media_sdk/runtime/RuntimeTypes.h"
#include "media_sdk/session/PlaybackSessionTypes.h"

#include <chrono>
#include <concepts>
#include <cstdint>
#include <mutex>
#include <optional>
#include <variant>

namespace media_sdk::session {

template<typename RuntimeControl>
concept SessionRuntimeControl = requires(RuntimeControl& control,
                                         const MediaInfo& info,
                                         runtime::RuntimeTimeline timeline) {
    { control.openRuntimeForMedia(info) } -> std::same_as<Result<runtime::RuntimeTimeline>>;
    { control.completeSeek(timeline) } -> std::same_as<void>;
    { control.enqueueEndOfStream(timeline) } -> std::same_as<void>;
    { control.playbackClock(timeline) } -> std::same_as<std::optional<runtime::ClockSnapshot>>;
};

template<SessionRuntimeControl RuntimeControl>
class SessionEventRouter final : public IEventSink
{
public:
    SessionEventRouter(RuntimeControl& runtimeControl,
                       SessionTimeline& timeline,
                       ISessionEvents* events)
        : m_runtimeControl(runtimeControl)
        , m_timeline(timeline)
        , m_events(events)
    {
    }

    void beginOpen()
    {
        {
            std::lock_guard lock(m_mutex);
            ++m_acceptanceEpoch;
            m_pendingSeekTimeline.reset();
            m_pendingSeekTargetPosition.reset();
            m_pendingPlaybackRate.reset();
            m_pendingSeekRequestId = 0;
            m_pendingSeekKind = PendingSeekKind::Seek;
            m_positionGateTarget.reset();
            m_lastForwardedPosition.reset();
            m_runtimeEofForwarded = false;
            m_coreEofQueued = false;
            m_suppressMediaInfoUntilSeek = false;
            m_acceptsUnopenedErrors = true;
            m_runtimeEventSource.reset();
            m_timeline.clear();
        }
    }

    void beginSeek(runtime::RuntimeTimeline runtimeTimeline)
    {
        beginSeekInternal(runtimeTimeline, std::nullopt, false, PendingSeekKind::Seek, std::nullopt);
    }

    void beginSeek(runtime::RuntimeTimeline runtimeTimeline,
                   std::chrono::milliseconds targetPosition,
                   SeekRequestId requestId = 0)
    {
        beginSeekInternal(
            runtimeTimeline,
            targetPosition,
            false,
            PendingSeekKind::Seek,
            std::nullopt,
            requestId);
    }

    void beginRateChange(runtime::RuntimeTimeline runtimeTimeline,
                         std::chrono::milliseconds targetPosition,
                         double playbackRate,
                         SeekRequestId requestId = 0)
    {
        beginSeekInternal(
            runtimeTimeline,
            targetPosition,
            false,
            PendingSeekKind::RateChange,
            playbackRate,
            requestId);
    }

    void beginFallbackSeek(runtime::RuntimeTimeline runtimeTimeline)
    {
        beginSeekInternal(runtimeTimeline, std::nullopt, true, PendingSeekKind::Seek, std::nullopt);
    }

    void beginFallbackSeek(runtime::RuntimeTimeline runtimeTimeline,
                           std::chrono::milliseconds targetPosition,
                           SeekRequestId requestId = 0)
    {
        beginSeekInternal(
            runtimeTimeline,
            targetPosition,
            true,
            PendingSeekKind::Seek,
            std::nullopt,
            requestId);
    }

    void cancelFrameAcceptance()
    {
        {
            std::lock_guard lock(m_mutex);
            ++m_acceptanceEpoch;
            m_pendingSeekTimeline.reset();
            m_pendingSeekTargetPosition.reset();
            m_pendingPlaybackRate.reset();
            m_pendingSeekRequestId = 0;
            m_pendingSeekKind = PendingSeekKind::Seek;
            m_positionGateTarget.reset();
            m_lastForwardedPosition.reset();
            m_runtimeEofForwarded = false;
            m_coreEofQueued = false;
            m_suppressMediaInfoUntilSeek = false;
            m_acceptsUnopenedErrors = false;
            m_runtimeEventSource.reset();
            m_timeline.clear();
        }
    }

    void onEvent(const PlayerEvent& event) override
    {
        if (const auto* payload = std::get_if<MediaInfoEvent>(&event.payload)) {
            handleMediaInfo(event, *payload);
            return;
        }

        if (const auto* payload = std::get_if<SeekCompletedEvent>(&event.payload)) {
            handleSeekCompleted(event, *payload);
            return;
        }

        if (std::holds_alternative<EndOfFileEvent>(event.payload)) {
            handleCoreEndOfFile(event);
            return;
        }

        if (std::holds_alternative<PositionChangedEvent>(event.payload)) {
            handlePositionChanged(event);
            return;
        }

        if (std::holds_alternative<StateChangedEvent>(event.payload)) {
            forwardIfAccepted(event);
            return;
        }

        if (std::holds_alternative<DecodePerformanceEvent>(event.payload)) {
            forwardIfAccepted(event);
            return;
        }

        if (std::holds_alternative<ErrorEvent>(event.payload)) {
            forwardErrorIfCurrentOrUnopened(event);
        }
    }

    bool acceptsError(EventMetadata metadata) const
    {
        if (m_timeline.acceptsCoreEvent(metadata))
            return true;

        std::lock_guard lock(m_mutex);
        return m_acceptsUnopenedErrors && !m_timeline.hasAcceptedTimeline();
    }

    std::optional<EventMetadata> runtimeErrorSource(runtime::RuntimeTimeline timeline) const
    {
        std::lock_guard lock(m_mutex);
        if (m_timeline.hasAcceptedTimeline())
            return m_timeline.coreForRuntimeTimeline(timeline);
        // Current device errors still need a source while opening or seeking.
        if (!m_acceptsUnopenedErrors)
            return std::nullopt;
        if (m_pendingSeekTimeline
            && (m_pendingSeekTimeline->sessionId != timeline.sessionId
                || m_pendingSeekTimeline->generation != timeline.generation)) {
            return std::nullopt;
        }
        return m_runtimeEventSource;
    }

    std::optional<EventMetadata> fallbackSource(runtime::SessionId sessionId) const
    {
        std::lock_guard lock(m_mutex);
        // A fallback advances the runtime generation and supersedes a pending seek or rate change.
        if (m_pendingSeekTimeline && m_pendingSeekTimeline->sessionId == sessionId
            && !m_suppressMediaInfoUntilSeek) {
            return m_runtimeEventSource;
        }
        return m_timeline.coreForRuntimeSession(sessionId);
    }

    void onEndOfStreamPresented(runtime::RuntimeTimeline runtimeTimeline)
    {
        const auto coreTimeline = m_timeline.coreForRuntimeTimeline(runtimeTimeline);
        if (!coreTimeline.has_value())
            return;

        {
            std::lock_guard lock(m_mutex);
            if (!m_coreEofQueued)
                return;
            if (m_runtimeEofForwarded)
                return;
            m_runtimeEofForwarded = true;
        }

        forwardRuntimeClockPosition(*coreTimeline, runtimeTimeline);
        forward({
            .metadata = *coreTimeline,
            .payload = EndOfFileEvent {},
        });
    }

    void onPlaybackClockTick(runtime::RuntimeTimeline runtimeTimeline,
                             runtime::ClockSnapshot clock)
    {
        const auto coreTimeline = m_timeline.coreForRuntimeTimeline(runtimeTimeline);
        if (!coreTimeline.has_value())
            return;

        forwardRuntimeClockPosition(*coreTimeline, runtimeTimeline, clock);
    }

private:
    enum class PendingSeekKind {
        Seek,
        RateChange
    };

    void beginSeekInternal(runtime::RuntimeTimeline runtimeTimeline,
                           std::optional<std::chrono::milliseconds> targetPosition,
                           bool suppressMediaInfoUntilSeek,
                           PendingSeekKind kind,
                           std::optional<double> playbackRate,
                           SeekRequestId requestId = 0)
    {
        {
            std::lock_guard lock(m_mutex);
            ++m_acceptanceEpoch;
            m_pendingSeekTimeline = runtimeTimeline;
            m_pendingSeekTargetPosition = targetPosition;
            m_pendingSeekKind = kind;
            m_pendingPlaybackRate = playbackRate;
            m_pendingSeekRequestId = requestId;
            m_positionGateTarget.reset();
            m_lastForwardedPosition.reset();
            m_runtimeEofForwarded = false;
            m_coreEofQueued = false;
            m_suppressMediaInfoUntilSeek = suppressMediaInfoUntilSeek;
            m_acceptsUnopenedErrors = true;
            m_timeline.clear();
        }
    }

    void handleMediaInfo(const PlayerEvent& event, const MediaInfoEvent& payload)
    {
        std::uint64_t mediaInfoEpoch = 0;
        {
            std::lock_guard lock(m_mutex);
            if (!m_acceptsUnopenedErrors || m_suppressMediaInfoUntilSeek)
                return;
            mediaInfoEpoch = ++m_acceptanceEpoch;
            m_pendingSeekTimeline.reset();
            m_pendingSeekTargetPosition.reset();
            m_pendingPlaybackRate.reset();
            m_pendingSeekRequestId = 0;
            m_pendingSeekKind = PendingSeekKind::Seek;
            m_positionGateTarget.reset();
            m_lastForwardedPosition.reset();
            m_runtimeEofForwarded = false;
            m_coreEofQueued = false;
            m_runtimeEventSource = event.metadata;
            m_timeline.clear();
        }

        const auto openResult = m_runtimeControl.openRuntimeForMedia(payload.info);
        if (!openResult.ok()) {
            {
                std::lock_guard lock(m_mutex);
                if (m_acceptanceEpoch != mediaInfoEpoch)
                    return;
                m_acceptsUnopenedErrors = false;
            }
            forward({
                .metadata = event.metadata,
                .payload = ErrorEvent {
                    .error = openResult.error(),
                },
            });
            return;
        }

        {
            std::lock_guard lock(m_mutex);
            if (m_acceptanceEpoch != mediaInfoEpoch)
                return;
            m_timeline.acceptCoreTimeline(event.metadata, openResult.value());
            m_acceptsUnopenedErrors = false;
        }
        forward(event);
    }

    void handleSeekCompleted(const PlayerEvent& event, const SeekCompletedEvent& payload)
    {
        const auto seekState = acceptPendingSeek(event.metadata, payload);
        if (!seekState.has_value())
            return;

        m_runtimeControl.completeSeek(seekState->timeline);
        {
            std::lock_guard lock(m_mutex);
            if (m_acceptanceEpoch != seekState->acceptanceEpoch)
                return;
        }
        if (seekState->kind == PendingSeekKind::RateChange) {
            forward({
                .metadata = event.metadata,
                .payload = PlaybackRateChangedEvent {
                    .playbackRate = seekState->playbackRate.value_or(runtime::kDefaultPlaybackRate),
                    .position = payload.position,
                },
            });
        } else {
            forward(event);
        }
    }

    void handlePositionChanged(const PlayerEvent& event)
    {
        const auto runtimeTimeline = m_timeline.runtimeForCoreEvent(event.metadata);
        if (!runtimeTimeline.has_value())
            return;

        forwardRuntimeClockPosition(event.metadata, *runtimeTimeline);
    }

    void forwardRuntimeClockPosition(EventMetadata metadata,
                                     runtime::RuntimeTimeline runtimeTimeline)
    {
        const auto clock = m_runtimeControl.playbackClock(runtimeTimeline);
        if (!clock.has_value())
            return;

        forwardRuntimeClockPosition(metadata, runtimeTimeline, *clock);
    }

    void forwardRuntimeClockPosition(EventMetadata metadata,
                                     runtime::RuntimeTimeline runtimeTimeline,
                                     runtime::ClockSnapshot clock)
    {
        if (!clock.valid || clock.generation != runtimeTimeline.generation)
            return;

        const auto runtimePosition =
            std::chrono::duration_cast<std::chrono::milliseconds>(clock.position);

        {
            std::lock_guard lock(m_mutex);
            if (m_positionGateTarget.has_value()) {
                if (runtimePosition < *m_positionGateTarget)
                    return;
                m_positionGateTarget.reset();
            }
            if (m_lastForwardedPosition.has_value()
                && *m_lastForwardedPosition == runtimePosition) {
                return;
            }
            m_lastForwardedPosition = runtimePosition;
        }

        forward({
            .metadata = metadata,
            .payload = PositionChangedEvent {
                .position = runtimePosition,
            },
        });
    }

    void handleCoreEndOfFile(const PlayerEvent& event)
    {
        const auto runtimeTimeline = m_timeline.runtimeForCoreEvent(event.metadata);
        if (!runtimeTimeline.has_value())
            return;

        {
            std::lock_guard lock(m_mutex);
            if (m_coreEofQueued)
                return;
            m_coreEofQueued = true;
            m_runtimeEofForwarded = false;
        }
        m_runtimeControl.enqueueEndOfStream(*runtimeTimeline);
    }

    void forwardIfAccepted(const PlayerEvent& event)
    {
        if (m_timeline.acceptsCoreEvent(event.metadata))
            forward(event);
    }

    void forwardErrorIfCurrentOrUnopened(const PlayerEvent& event)
    {
        if (!acceptsError(event.metadata))
            return;

        cancelFrameAcceptance();
        forward(event);
    }

    void forward(const PlayerEvent& event)
    {
        if (m_events)
            m_events->onEvent(event);
    }

    struct PendingSeekState {
        std::uint64_t acceptanceEpoch = 0;
        runtime::RuntimeTimeline timeline {};
        std::chrono::milliseconds targetPosition { 0 };
        PendingSeekKind kind = PendingSeekKind::Seek;
        std::optional<double> playbackRate;
    };

    [[nodiscard("empty means the seek completion does not match an active runtime seek")]]
    std::optional<PendingSeekState> acceptPendingSeek(
        EventMetadata metadata,
        const SeekCompletedEvent& completed)
    {
        std::lock_guard lock(m_mutex);
        if (!m_pendingSeekTimeline.has_value())
            return std::nullopt;
        if (m_pendingSeekRequestId != 0
            && completed.requestId != m_pendingSeekRequestId) {
            return std::nullopt;
        }
        if (m_pendingSeekTargetPosition.has_value()
            && completed.requestedPosition != *m_pendingSeekTargetPosition) {
            return std::nullopt;
        }

        PendingSeekState state {
            .acceptanceEpoch = m_acceptanceEpoch,
            .timeline = *m_pendingSeekTimeline,
            .targetPosition = m_pendingSeekTargetPosition.value_or(completed.position),
            .kind = m_pendingSeekKind,
            .playbackRate = m_pendingPlaybackRate,
        };
        m_pendingSeekTimeline.reset();
        m_pendingSeekTargetPosition.reset();
        m_pendingPlaybackRate.reset();
        m_pendingSeekRequestId = 0;
        m_pendingSeekKind = PendingSeekKind::Seek;
        m_positionGateTarget = state.targetPosition;
        m_lastForwardedPosition.reset();
        m_runtimeEofForwarded = false;
        m_coreEofQueued = false;
        m_suppressMediaInfoUntilSeek = false;
        // Commit while request validation and the epoch snapshot are still protected.
        m_runtimeEventSource = metadata;
        m_timeline.acceptCoreTimeline(metadata, state.timeline);
        return state;
    }

    RuntimeControl& m_runtimeControl;
    SessionTimeline& m_timeline;
    ISessionEvents* m_events = nullptr;
    mutable std::mutex m_mutex;
    std::optional<EventMetadata> m_runtimeEventSource;
    std::optional<runtime::RuntimeTimeline> m_pendingSeekTimeline;
    std::optional<std::chrono::milliseconds> m_pendingSeekTargetPosition;
    PendingSeekKind m_pendingSeekKind = PendingSeekKind::Seek;
    std::optional<double> m_pendingPlaybackRate;
    SeekRequestId m_pendingSeekRequestId = 0;
    std::optional<std::chrono::milliseconds> m_positionGateTarget;
    std::optional<std::chrono::milliseconds> m_lastForwardedPosition;
    std::uint64_t m_acceptanceEpoch = 0;
    bool m_runtimeEofForwarded = false;
    bool m_coreEofQueued = false;
    bool m_suppressMediaInfoUntilSeek = false;
    bool m_acceptsUnopenedErrors = false;
};

} // namespace media_sdk::session
