#pragma once

/**
 * @file presence_trigger.hpp
 * @brief Decides when a presence sensor signal starts an authentication attempt.
 *
 * Pure decision logic without hardware access, threads or logging, so it can be unit
 * tested. The class is not thread-safe; the caller serializes access with a mutex.
 */

#include <chrono>

class PresenceTrigger
{
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    /// What happens to a sensor edge.
    enum class EdgeAction
    {
        Start,                      ///< idle: an attempt starts right away
        QueuedDuringAuthentication, ///< remembered until the running attempt and its lockout are over
        QueuedDuringLockout,        ///< remembered until the lockout is over
        IgnoredAfterSuccess         ///< anti-bounce guard after a success: the door must not open twice
    };

    /// Result of an attempt as far as the trigger logic is concerned.
    enum class Outcome
    {
        Success,
        NoUsableFace, ///< no face or not frontal: retried automatically while somebody is still there
        Other         ///< forbidden, spoof, device error: needs a new sensor edge
    };

    /// Automatic retries per sensor edge, so an object left in front of the sensor cannot retry forever.
    static constexpr int kMaxAutoRetries = 5;

    /// A person entered the sensor range.
    EdgeAction onEdge(TimePoint now)
    {
        autoRetries_ = 0;
        if (running_) {
            request(true, false);
            return EdgeAction::QueuedDuringAuthentication;
        }
        if (now < readyAt_) {
            if (lastOutcome_ == Outcome::Success) {
                return EdgeAction::IgnoredAfterSuccess;
            }
            request(true, false);
            return EdgeAction::QueuedDuringLockout;
        }
        request(false, false);
        return EdgeAction::Start;
    }

    /**
     * @brief Periodic check whether somebody is still standing in front of the sensor.
     * @return true when an automatic retry was requested.
     */
    bool onPoll(TimePoint now, bool sensorActive)
    {
        if (!rearmed_ || pending_ || running_ || now < readyAt_) {
            return false;
        }
        if (!sensorActive || autoRetries_ >= kMaxAutoRetries) {
            rearmed_ = false; // person left or retries used up: wait for the next edge
            return false;
        }
        ++autoRetries_;
        request(false, true);
        return true;
    }

    /// true when an attempt is waiting to be started (not before readyAt()).
    bool pending() const { return pending_; }

    /// End of the current lockout.
    TimePoint readyAt() const { return readyAt_; }

    /**
     * @brief Consume the pending request once readyAt() has passed.
     * @return false when a remembered edge is dropped because nobody is there any more.
     */
    bool begin(bool sensorActive)
    {
        pending_ = false;
        if (needsPresence_ && !sensorActive) {
            return false;
        }
        running_ = true;
        rearmed_ = false;
        return true;
    }

    /**
     * @brief The attempt has finished; start the lockout.
     * @return true when an edge remembered during the attempt was discarded because of the success.
     */
    bool finish(TimePoint now, Outcome outcome, std::chrono::seconds lockout)
    {
        running_ = false;
        lastOutcome_ = outcome;
        rearmed_ = outcome == Outcome::NoUsableFace;
        readyAt_ = now + lockout;
        if (outcome == Outcome::Success && pending_) {
            pending_ = false;
            return true;
        }
        return false;
    }

    /// true when the latest request came from onPoll() instead of a sensor edge; read it right after begin().
    bool isAutoRetry() const { return autoRetry_; }
    int autoRetries() const { return autoRetries_; }

private:
    void request(bool needsPresence, bool autoRetry)
    {
        pending_ = true;
        needsPresence_ = needsPresence;
        autoRetry_ = autoRetry;
    }

    bool pending_ = false;
    bool needsPresence_ = false; // remembered edge: only valid if the person is still there
    bool running_ = false;
    bool rearmed_ = false;       // automatic retry allowed while somebody is present
    bool autoRetry_ = false;
    int autoRetries_ = 0;
    Outcome lastOutcome_ = Outcome::Other;
    TimePoint readyAt_{};
};
