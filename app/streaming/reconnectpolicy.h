#pragma once

#include <cstdint>

#include <Limelight.h>

// Decides whether a dropped stream is worth retrying and how long to wait.
// It has no Qt, SDL or socket state, so it can be tested without a stream.
class ReconnectPolicy
{
public:
    static constexpr int k_MaxAttempts = 4;

    // A stream must last this long before it earns a fresh set of attempts.
    // Otherwise a host that accepts and then drops us would be retried forever.
    static constexpr uint64_t k_StableMs = 10000;

    // These failures have a cause that retrying cannot remove, such as a
    // blocked port, so the user needs to see the error instead.
    static bool isRetryable(int errorCode)
    {
        switch (errorCode) {
        case ML_ERROR_GRACEFUL_TERMINATION:
        case ML_ERROR_NO_VIDEO_TRAFFIC:
        case ML_ERROR_NO_VIDEO_FRAME:
        case ML_ERROR_UNEXPECTED_EARLY_TERMINATION:
        case ML_ERROR_PROTECTED_CONTENT:
        case ML_ERROR_FRAME_CONVERSION:
            return false;
        default:
            return true;
        }
    }

    void onConnected(uint64_t nowMs)
    {
        m_Connected = true;
        m_ConnectedAtMs = nowMs;
    }

    // Returns true if the caller should start retrying.
    bool onTerminated(int errorCode, uint64_t nowMs)
    {
        if (m_Connected && nowMs - m_ConnectedAtMs >= k_StableMs) {
            m_Attempt = 0;
        }
        m_Connected = false;
        return isRetryable(errorCode) && m_Attempt < k_MaxAttempts;
    }

    // Consumes one attempt and returns its delay, or -1 if none remain.
    int beginAttempt()
    {
        if (m_Attempt >= k_MaxAttempts) {
            return -1;
        }
        return 1000 << m_Attempt++;
    }

    int attempt() const
    {
        return m_Attempt;
    }

private:
    int m_Attempt = 0;
    bool m_Connected = false;
    uint64_t m_ConnectedAtMs = 0;
};
