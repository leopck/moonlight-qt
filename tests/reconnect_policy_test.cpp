#include "streaming/reconnectpolicy.h"

#include <cstdio>

static int s_Failures = 0;

#define CHECK(expr) \
    do { \
        if (!(expr)) { \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
            s_Failures++; \
        } \
    } while (0)

static constexpr int k_NetworkError = 110; // ETIMEDOUT

static void backsOffAndThenGivesUp()
{
    ReconnectPolicy policy;
    policy.onConnected(0);
    CHECK(policy.onTerminated(k_NetworkError, 60000));
    CHECK(policy.beginAttempt() == 1000);
    CHECK(policy.beginAttempt() == 2000);
    CHECK(policy.beginAttempt() == 4000);
    CHECK(policy.beginAttempt() == 8000);
    CHECK(policy.beginAttempt() == -1);
    CHECK(policy.attempt() == ReconnectPolicy::k_MaxAttempts);
}

static void permanentFailuresAreNotRetried()
{
    const int permanent[] = {
        ML_ERROR_GRACEFUL_TERMINATION,
        ML_ERROR_NO_VIDEO_TRAFFIC,
        ML_ERROR_NO_VIDEO_FRAME,
        ML_ERROR_UNEXPECTED_EARLY_TERMINATION,
        ML_ERROR_PROTECTED_CONTENT,
        ML_ERROR_FRAME_CONVERSION,
    };
    for (int error : permanent) {
        ReconnectPolicy policy;
        policy.onConnected(0);
        CHECK(!policy.onTerminated(error, 60000));
    }
}

// A host that accepts and immediately drops us must not be retried forever.
static void flappingConnectionRunsOutOfAttempts()
{
    ReconnectPolicy policy;
    uint64_t now = 0;
    policy.onConnected(now);
    int reconnects = 0;
    while (policy.onTerminated(k_NetworkError, now += ReconnectPolicy::k_StableMs - 1)) {
        CHECK(policy.beginAttempt() > 0);
        policy.onConnected(now);
        if (++reconnects > 100) {
            break;
        }
    }
    CHECK(reconnects == ReconnectPolicy::k_MaxAttempts);
}

static void stableConnectionEarnsFreshAttempts()
{
    ReconnectPolicy policy;
    policy.onConnected(0);
    CHECK(policy.onTerminated(k_NetworkError, 1));
    while (policy.beginAttempt() != -1) {}

    policy.onConnected(1000);
    CHECK(policy.onTerminated(k_NetworkError, 1000 + ReconnectPolicy::k_StableMs));
    CHECK(policy.beginAttempt() == 1000);
}

// Time spent offline must not count as a stable connection.
static void failedAttemptsDoNotEarnFreshAttempts()
{
    ReconnectPolicy policy;
    policy.onConnected(0);
    CHECK(policy.onTerminated(k_NetworkError, 1));
    while (policy.beginAttempt() != -1) {}
    CHECK(!policy.onTerminated(k_NetworkError, 1000000));
}

int main()
{
    backsOffAndThenGivesUp();
    permanentFailuresAreNotRetried();
    flappingConnectionRunsOutOfAttempts();
    stableConnectionEarnsFreshAttempts();
    failedAttemptsDoNotEarnFreshAttempts();

    if (s_Failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", s_Failures);
        return 1;
    }
    std::puts("reconnect policy: 5/5 cases passed");
    return 0;
}
