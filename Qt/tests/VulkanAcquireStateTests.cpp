#include "fg/VulkanAcquireState.h"

#include <cstdio>
#include <deque>
#include <string>
#include <type_traits>
#include <vector>

namespace {

using namespace RhineVulkanAcquire;

inline VkFence fakeFence(quintptr value)
{
    return reinterpret_cast<VkFence>(value);
}

const VkFence kFence = fakeFence(0x1001);
const VkFence kCreatedFence = fakeFence(0x2002);

struct FakeOps
{
    enum class Kind { CreateFence, AcquireNextImage, WaitFence, ResetFence };
    struct Call
    {
        Kind kind;
        VkFence fence;
        quint64 timeoutNs;
    };

    std::vector<Call> calls;
    std::deque<VkResult> createResults;
    std::deque<VkResult> acquireResults;
    std::deque<VkResult> waitResults;
    std::deque<VkResult> resetResults;
    VkFence nextCreatedFence = kCreatedFence;
    bool nullCreatedFence = false;
    quint32 nextAcquiredIndex = 0;

    static VkResult take(std::deque<VkResult> &queue, VkResult fallback)
    {
        if (queue.empty())
            return fallback;
        const VkResult value = queue.front();
        queue.pop_front();
        return value;
    }

    VkResult createFence(VkFence *out)
    {
        calls.push_back({Kind::CreateFence, VK_NULL_HANDLE, 0});
        const VkResult result = take(createResults, VK_SUCCESS);
        if (out)
        {
            *out = (result == VK_SUCCESS && !nullCreatedFence) ? nextCreatedFence
                                                               : VK_NULL_HANDLE;
        }
        return result;
    }

    VkResult acquireNextImage(quint32 *index, VkFence fence)
    {
        calls.push_back({Kind::AcquireNextImage, fence, 0});
        const VkResult result = take(acquireResults, VK_SUCCESS);
        if (index && (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR))
            *index = nextAcquiredIndex;
        return result;
    }

    VkResult waitFence(VkFence fence, quint64 timeoutNs)
    {
        calls.push_back({Kind::WaitFence, fence, timeoutNs});
        return take(waitResults, VK_SUCCESS);
    }

    VkResult resetFence(VkFence fence)
    {
        calls.push_back({Kind::ResetFence, fence, 0});
        return take(resetResults, VK_SUCCESS);
    }

    int count(Kind kind) const
    {
        int total = 0;
        for (const Call &call : calls)
        {
            if (call.kind == kind)
                ++total;
        }
        return total;
    }

    std::string sequence() const
    {
        std::string out;
        for (const Call &call : calls)
        {
            if (!out.empty())
                out += ",";
            switch (call.kind)
            {
            case Kind::CreateFence:
                out += "create";
                break;
            case Kind::AcquireNextImage:
                out += "acquire";
                break;
            case Kind::WaitFence:
                out += "wait(" + std::to_string(call.timeoutNs) + ")";
                break;
            case Kind::ResetFence:
                out += "reset";
                break;
            }
        }
        return out;
    }

    bool allOperationFences(VkFence expected) const
    {
        for (const Call &call : calls)
        {
            if (call.kind != Kind::CreateFence && call.fence != expected)
                return false;
        }
        return true;
    }
};

using Machine = Machine<FakeOps>;

template <typename T>
std::string show(const T &value)
{
    using D = std::decay_t<T>;
    if constexpr (std::is_enum_v<D>)
    {
        return std::to_string(static_cast<long long>(
            static_cast<std::underlying_type_t<D>>(value)));
    }
    else if constexpr (std::is_same_v<D, bool>)
    {
        return value ? "true" : "false";
    }
    else if constexpr (std::is_integral_v<D>)
    {
        return std::to_string(static_cast<long long>(value));
    }
    else if constexpr (std::is_same_v<D, std::string>)
    {
        return "\"" + value + "\"";
    }
    else
    {
        return "<value>";
    }
}

struct Runner
{
    int checks = 0;
    int failedChecks = 0;
    int cases = 0;
    int passedCases = 0;
    std::string current;

    void check(bool ok, const char *expr, const char *file, int line)
    {
        ++checks;
        if (ok)
            return;
        ++failedChecks;
        std::printf("FAIL: case=%s at %s:%d: %s\n", current.c_str(), file, line, expr);
    }

    template <typename A, typename B>
    void equal(const A &actual, const B &expected, const char *actualExpr,
               const char *expectedExpr, const char *file, int line)
    {
        ++checks;
        if (actual == expected)
            return;
        ++failedChecks;
        const std::string a = show(actual);
        const std::string b = show(expected);
        std::printf("FAIL: case=%s at %s:%d: %s == %s (actual=%s expected=%s)\n",
                    current.c_str(), file, line, actualExpr, expectedExpr, a.c_str(),
                    b.c_str());
    }
};

#define CHECK(cond) r.check((cond), #cond, __FILE__, __LINE__)
#define CHECK_EQ(actual, expected) \
    r.equal((actual), (expected), #actual, #expected, __FILE__, __LINE__)

void testNormalImmediateSignal(Runner &r)
{
    CHECK_EQ(kAcquireTimeoutNs, quint64(1'000'000'000ull));
    CHECK_EQ(kImageFreeWaitNs, quint64(250'000'000ull));
    FakeOps ops;
    State state;
    state.fence = kFence;
    Machine m(ops, state);
    ops.nextAcquiredIndex = 2;
    quint32 index = 99;
    bool suboptimal = true;
    const Result result = m.acquire(1234, &index, &suboptimal);
    CHECK_EQ(result, Result::Frame);
    CHECK_EQ(index, quint32(2));
    CHECK(!suboptimal);
    CHECK(!state.held);
    CHECK(state.fence == kFence);
    CHECK_EQ(ops.sequence(), std::string("acquire,wait(250000000),reset"));
    CHECK(ops.allOperationFences(kFence));
    CHECK_EQ(m.lastResult(), Result::Frame);
    CHECK(m.lastErrorOp() == Machine::ErrorOp::None);
    CHECK_EQ(m.lastVkResult(), VK_SUCCESS);
    CHECK_EQ(m.lastHeldWaitNs(), quint64(0));
}

void testNormalSuboptimalSignal(Runner &r)
{
    FakeOps ops;
    State state;
    state.fence = kFence;
    ops.acquireResults.push_back(VK_SUBOPTIMAL_KHR);
    ops.nextAcquiredIndex = 3;
    Machine m(ops, state);
    quint32 index = 0;
    bool suboptimal = false;
    const Result result = m.acquire(10, &index, &suboptimal);
    CHECK_EQ(result, Result::Frame);
    CHECK_EQ(index, quint32(3));
    CHECK(suboptimal);
    CHECK(!state.held);
    CHECK_EQ(ops.sequence(), std::string("acquire,wait(250000000),reset"));
    CHECK_EQ(m.lastResult(), Result::Frame);
    CHECK(m.lastErrorOp() == Machine::ErrorOp::None);
}

void testEnsureFenceCreatesOnceAndReuses(Runner &r)
{
    FakeOps ops;
    State state;
    state.fence = VK_NULL_HANDLE;
    ops.nextCreatedFence = kCreatedFence;
    ops.nextAcquiredIndex = 5;
    Machine m(ops, state);
    quint32 index = 0;
    bool suboptimal = true;
    const Result first = m.acquire(10, &index, &suboptimal);
    CHECK_EQ(first, Result::Frame);
    CHECK_EQ(index, quint32(5));
    CHECK(!suboptimal);
    CHECK(state.fence == kCreatedFence);
    CHECK_EQ(ops.sequence(), std::string("create,acquire,wait(250000000),reset"));
    CHECK_EQ(ops.count(FakeOps::Kind::CreateFence), 1);
    CHECK(ops.allOperationFences(kCreatedFence));

    ops.calls.clear();
    ops.nextAcquiredIndex = 6;
    index = 0;
    suboptimal = true;
    const Result second = m.acquire(20, &index, &suboptimal);
    CHECK_EQ(second, Result::Frame);
    CHECK_EQ(index, quint32(6));
    CHECK(!suboptimal);
    CHECK_EQ(ops.sequence(), std::string("acquire,wait(250000000),reset"));
    CHECK_EQ(ops.count(FakeOps::Kind::CreateFence), 0);
    CHECK(state.fence == kCreatedFence);
}

void testAcquireWaitTimeoutEntersHeld(Runner &r)
{
    FakeOps ops;
    State state;
    state.fence = kFence;
    state.heldWarningLogged = true;
    ops.acquireResults.push_back(VK_SUBOPTIMAL_KHR);
    ops.nextAcquiredIndex = 4;
    ops.waitResults.push_back(VK_TIMEOUT);
    Machine m(ops, state);
    quint32 index = 0;
    bool suboptimal = false;
    const quint64 now = 5000;
    const Result result = m.acquire(now, &index, &suboptimal);
    CHECK_EQ(result, Result::Timeout);
    CHECK_EQ(index, quint32(4));
    CHECK(suboptimal);
    CHECK(state.held);
    CHECK_EQ(state.heldImageIndex, quint32(4));
    CHECK(state.heldSuboptimal);
    CHECK_EQ(state.heldSinceNs, now);
    CHECK(!state.heldWarningLogged);
    CHECK(state.fence == kFence);
    CHECK_EQ(ops.sequence(), std::string("acquire,wait(250000000)"));
    CHECK_EQ(ops.count(FakeOps::Kind::ResetFence), 0);
    CHECK(ops.allOperationFences(kFence));
    CHECK_EQ(m.lastResult(), Result::Timeout);
    CHECK(m.lastErrorOp() == Machine::ErrorOp::WaitFence);
    CHECK_EQ(m.lastVkResult(), VK_TIMEOUT);
}

void testHeldPollTimeoutNoAcquire(Runner &r)
{
    FakeOps ops;
    State state;
    state.fence = kFence;
    state.held = true;
    state.heldImageIndex = 9;
    state.heldSuboptimal = true;
    state.heldSinceNs = 100;
    state.heldWarningLogged = true;
    ops.waitResults.push_back(VK_TIMEOUT);
    ops.waitResults.push_back(VK_TIMEOUT);
    Machine m(ops, state);
    quint32 index = 0;
    bool suboptimal = false;
    const Result first = m.acquire(2000, &index, &suboptimal);
    CHECK_EQ(first, Result::Timeout);
    CHECK_EQ(index, quint32(9));
    CHECK(suboptimal);
    CHECK(state.held);
    CHECK_EQ(state.heldImageIndex, quint32(9));
    CHECK_EQ(state.heldSinceNs, quint64(100));
    CHECK(state.heldWarningLogged);
    CHECK_EQ(ops.sequence(), std::string("wait(0)"));
    CHECK(ops.allOperationFences(kFence));
    CHECK_EQ(ops.count(FakeOps::Kind::AcquireNextImage), 0);
    CHECK_EQ(ops.count(FakeOps::Kind::ResetFence), 0);

    index = 0;
    suboptimal = false;
    const Result second = m.acquire(3000, &index, &suboptimal);
    CHECK_EQ(second, Result::Timeout);
    CHECK_EQ(index, quint32(9));
    CHECK(suboptimal);
    CHECK(state.held);
    CHECK_EQ(ops.sequence(), std::string("wait(0),wait(0)"));
    CHECK_EQ(ops.count(FakeOps::Kind::AcquireNextImage), 0);
    CHECK_EQ(m.lastErrorOp(), Machine::ErrorOp::WaitFence);
    CHECK_EQ(m.lastVkResult(), VK_TIMEOUT);
    CHECK_EQ(m.lastHeldWaitNs(), quint64(0));
}

void testHeldWaitSuccessReturnsHeldFrame(Runner &r)
{
    FakeOps ops;
    State state;
    state.fence = kFence;
    state.held = true;
    state.heldImageIndex = 7;
    state.heldSuboptimal = true;
    state.heldSinceNs = 1000;
    state.heldWarningLogged = true;
    ops.waitResults.push_back(VK_SUCCESS);
    ops.resetResults.push_back(VK_SUCCESS);
    Machine m(ops, state);
    quint32 index = 1;
    bool suboptimal = false;
    const Result result = m.acquire(3500, &index, &suboptimal);
    CHECK_EQ(result, Result::HeldFrame);
    CHECK_EQ(index, quint32(7));
    CHECK(suboptimal);
    CHECK(!state.held);
    CHECK_EQ(state.heldImageIndex, quint32(0));
    CHECK(!state.heldSuboptimal);
    CHECK_EQ(state.heldSinceNs, quint64(0));
    CHECK(!state.heldWarningLogged);
    CHECK(state.fence == kFence);
    CHECK_EQ(ops.sequence(), std::string("wait(0),reset"));
    CHECK(ops.allOperationFences(kFence));
    CHECK_EQ(ops.count(FakeOps::Kind::AcquireNextImage), 0);
    CHECK_EQ(m.lastResult(), Result::HeldFrame);
    CHECK(m.lastErrorOp() == Machine::ErrorOp::None);
    CHECK_EQ(m.lastVkResult(), VK_SUCCESS);
    CHECK_EQ(m.lastHeldWaitNs(), quint64(2500));

    ops.calls.clear();
    ops.nextAcquiredIndex = 8;
    index = 0;
    suboptimal = true;
    const Result next = m.acquire(4000, &index, &suboptimal);
    CHECK_EQ(next, Result::Frame);
    CHECK_EQ(index, quint32(8));
    CHECK(!suboptimal);
    CHECK(!state.held);
    CHECK_EQ(ops.sequence(), std::string("acquire,wait(250000000),reset"));
    CHECK_EQ(m.lastHeldWaitNs(), quint64(0));
}

void testHeldResetFailureStaysHeld(Runner &r)
{
    FakeOps ops;
    State state;
    state.fence = kFence;
    state.held = true;
    state.heldImageIndex = 6;
    state.heldSinceNs = 500;
    ops.waitResults.push_back(VK_SUCCESS);
    ops.resetResults.push_back(VK_ERROR_DEVICE_LOST);
    ops.waitResults.push_back(VK_TIMEOUT);
    Machine m(ops, state);
    quint32 index = 0;
    bool suboptimal = true;
    const Result result = m.acquire(1200, &index, &suboptimal);
    CHECK_EQ(result, Result::Error);
    CHECK_EQ(index, quint32(6));
    CHECK(!suboptimal);
    CHECK(state.held);
    CHECK_EQ(state.heldImageIndex, quint32(6));
    CHECK_EQ(state.heldSinceNs, quint64(500));
    CHECK(state.fence == kFence);
    CHECK_EQ(ops.sequence(), std::string("wait(0),reset"));
    CHECK_EQ(ops.count(FakeOps::Kind::AcquireNextImage), 0);
    CHECK_EQ(m.lastResult(), Result::Error);
    CHECK(m.lastErrorOp() == Machine::ErrorOp::ResetFence);
    CHECK_EQ(m.lastVkResult(), VK_ERROR_DEVICE_LOST);

    const Result poll = m.acquire(1300, &index, &suboptimal);
    CHECK_EQ(poll, Result::Timeout);
    CHECK(state.held);
    CHECK_EQ(ops.sequence(), std::string("wait(0),reset,wait(0)"));
    CHECK_EQ(ops.count(FakeOps::Kind::AcquireNextImage), 0);
    CHECK_EQ(m.lastErrorOp(), Machine::ErrorOp::WaitFence);
    CHECK_EQ(m.lastVkResult(), VK_TIMEOUT);
}

void testHeldWaitDeviceLostKeepsHeldError(Runner &r)
{
    FakeOps ops;
    State state;
    state.fence = kFence;
    state.held = true;
    state.heldImageIndex = 11;
    state.heldSuboptimal = true;
    state.heldSinceNs = 222;
    state.heldWarningLogged = true;
    ops.waitResults.push_back(VK_ERROR_DEVICE_LOST);
    Machine m(ops, state);
    quint32 index = 0;
    bool suboptimal = false;
    const Result result = m.acquire(400, &index, &suboptimal);
    CHECK_EQ(result, Result::Error);
    CHECK_EQ(index, quint32(11));
    CHECK(suboptimal);
    CHECK(state.held);
    CHECK_EQ(state.heldImageIndex, quint32(11));
    CHECK(state.heldSuboptimal);
    CHECK_EQ(state.heldSinceNs, quint64(222));
    CHECK(state.heldWarningLogged);
    CHECK_EQ(ops.sequence(), std::string("wait(0)"));
    CHECK_EQ(ops.count(FakeOps::Kind::AcquireNextImage), 0);
    CHECK_EQ(ops.count(FakeOps::Kind::ResetFence), 0);
    CHECK_EQ(m.lastResult(), Result::Error);
    CHECK(m.lastErrorOp() == Machine::ErrorOp::WaitFence);
    CHECK_EQ(m.lastVkResult(), VK_ERROR_DEVICE_LOST);
}

void testAcquireResultMappingMatrix(Runner &r)
{
    struct Row
    {
        VkResult code;
        Result expected;
    };
    const Row rows[] = {
        {VK_ERROR_OUT_OF_DATE_KHR, Result::OutOfDate},
        {VK_ERROR_SURFACE_LOST_KHR, Result::SurfaceLost},
        {VK_TIMEOUT, Result::Timeout},
        {VK_NOT_READY, Result::Timeout},
        {VK_ERROR_DEVICE_LOST, Result::Error},
    };
    for (const Row &row : rows)
    {
        FakeOps ops;
        State state;
        state.fence = kFence;
        ops.acquireResults.push_back(row.code);
        ops.nextAcquiredIndex = 10;
        Machine m(ops, state);
        quint32 index = 77;
        bool suboptimal = true;
        const Result result = m.acquire(42, &index, &suboptimal);
        CHECK_EQ(result, row.expected);
        CHECK(!state.held);
        CHECK(state.fence == kFence);
        CHECK_EQ(ops.sequence(), std::string("acquire"));
        CHECK_EQ(ops.count(FakeOps::Kind::WaitFence), 0);
        CHECK_EQ(ops.count(FakeOps::Kind::ResetFence), 0);
        CHECK_EQ(m.lastResult(), row.expected);
        CHECK(m.lastErrorOp() == Machine::ErrorOp::AcquireNextImage);
        CHECK_EQ(m.lastVkResult(), row.code);
    }
}

void testWaitSuccessResetFailureEntersHeld(Runner &r)
{
    FakeOps ops;
    State state;
    state.fence = kFence;
    ops.acquireResults.push_back(VK_SUBOPTIMAL_KHR);
    ops.nextAcquiredIndex = 6;
    ops.waitResults.push_back(VK_SUCCESS);
    ops.resetResults.push_back(VK_ERROR_DEVICE_LOST);
    Machine m(ops, state);
    quint32 index = 0;
    bool suboptimal = false;
    const Result result = m.acquire(9000, &index, &suboptimal);
    CHECK_EQ(result, Result::Error);
    CHECK_EQ(index, quint32(6));
    CHECK(suboptimal);
    CHECK(state.held);
    CHECK_EQ(state.heldImageIndex, quint32(6));
    CHECK(state.heldSuboptimal);
    CHECK_EQ(state.heldSinceNs, quint64(9000));
    CHECK(state.fence == kFence);
    CHECK_EQ(ops.sequence(), std::string("acquire,wait(250000000),reset"));
    CHECK_EQ(m.lastResult(), Result::Error);
    CHECK(m.lastErrorOp() == Machine::ErrorOp::ResetFence);
    CHECK_EQ(m.lastVkResult(), VK_ERROR_DEVICE_LOST);
}

void testWaitFailureAfterAcquireEntersHeld(Runner &r)
{
    FakeOps ops;
    State state;
    state.fence = kFence;
    ops.nextAcquiredIndex = 8;
    ops.waitResults.push_back(VK_ERROR_DEVICE_LOST);
    Machine m(ops, state);
    quint32 index = 0;
    bool suboptimal = true;
    const Result result = m.acquire(7000, &index, &suboptimal);
    CHECK_EQ(result, Result::Error);
    CHECK_EQ(index, quint32(8));
    CHECK(!suboptimal);
    CHECK(state.held);
    CHECK_EQ(state.heldImageIndex, quint32(8));
    CHECK(!state.heldSuboptimal);
    CHECK_EQ(state.heldSinceNs, quint64(7000));
    CHECK(state.fence == kFence);
    CHECK_EQ(ops.sequence(), std::string("acquire,wait(250000000)"));
    CHECK_EQ(ops.count(FakeOps::Kind::ResetFence), 0);
    CHECK_EQ(m.lastResult(), Result::Error);
    CHECK(m.lastErrorOp() == Machine::ErrorOp::WaitFence);
    CHECK_EQ(m.lastVkResult(), VK_ERROR_DEVICE_LOST);
}

void testCreateFenceFailureCases(Runner &r)
{
    {
        FakeOps ops;
        State state;
        ops.createResults.push_back(VK_ERROR_OUT_OF_HOST_MEMORY);
        Machine m(ops, state);
        quint32 index = 7;
        bool suboptimal = true;
        const Result result = m.acquire(1, &index, &suboptimal);
        CHECK_EQ(result, Result::Error);
        CHECK(state.fence == VK_NULL_HANDLE);
        CHECK(!state.held);
        CHECK_EQ(ops.sequence(), std::string("create"));
        CHECK_EQ(ops.count(FakeOps::Kind::AcquireNextImage), 0);
        CHECK_EQ(m.lastResult(), Result::Error);
        CHECK(m.lastErrorOp() == Machine::ErrorOp::CreateFence);
        CHECK_EQ(m.lastVkResult(), VK_ERROR_OUT_OF_HOST_MEMORY);
    }
    {
        FakeOps ops;
        State state;
        ops.nullCreatedFence = true;
        Machine m(ops, state);
        quint32 index = 0;
        bool suboptimal = false;
        const Result result = m.acquire(2, &index, &suboptimal);
        CHECK_EQ(result, Result::Error);
        CHECK(state.fence == VK_NULL_HANDLE);
        CHECK_EQ(ops.sequence(), std::string("create"));
        CHECK_EQ(m.lastResult(), Result::Error);
        CHECK(m.lastErrorOp() == Machine::ErrorOp::CreateFence);
        CHECK_EQ(m.lastVkResult(), VK_ERROR_INITIALIZATION_FAILED);
    }
}

void testMissingFenceReturnsError(Runner &r)
{
    {
        FakeOps ops;
        State state;
        state.held = true;
        state.heldImageIndex = 3;
        state.heldSuboptimal = true;
        state.heldSinceNs = 77;
        state.heldWarningLogged = true;
        Machine m(ops, state);
        quint32 index = 0;
        bool suboptimal = false;
        const Result result = m.acquire(10, &index, &suboptimal);
        CHECK_EQ(result, Result::Error);
        CHECK_EQ(index, quint32(3));
        CHECK(suboptimal);
        CHECK(state.held);
        CHECK_EQ(state.heldImageIndex, quint32(3));
        CHECK_EQ(state.heldSinceNs, quint64(77));
        CHECK(state.heldWarningLogged);
        CHECK_EQ(ops.sequence(), std::string());
        CHECK_EQ(m.lastErrorOp(), Machine::ErrorOp::MissingFence);
        CHECK_EQ(m.lastVkResult(), VK_ERROR_INITIALIZATION_FAILED);
    }
    {
        FakeOps ops;
        State state;
        state.fence = kFence;
        Machine m(ops, state);
        CHECK(m.ensureFence());
        CHECK_EQ(ops.sequence(), std::string());
    }
    {
        FakeOps ops;
        State state;
        state.held = true;
        Machine m(ops, state);
        CHECK(!m.ensureFence());
        CHECK(state.fence == VK_NULL_HANDLE);
        CHECK_EQ(ops.sequence(), std::string());
        CHECK_EQ(m.lastErrorOp(), Machine::ErrorOp::MissingFence);
        CHECK_EQ(m.lastVkResult(), VK_ERROR_INITIALIZATION_FAILED);
    }
}

void testPlanResizeAllCombinations(Runner &r)
{
    int mismatches = 0;
    int seenNoOp = 0;
    int seenDefer = 0;
    int seenRebuild = 0;
    for (int mask = 0; mask < 32; ++mask)
    {
        const bool held = (mask & 1) != 0;
        const bool force = (mask & 2) != 0;
        const bool sameExtent = (mask & 4) != 0;
        const bool usable = (mask & 8) != 0;
        const bool hasSwapchain = (mask & 16) != 0;
        ResizePlan expected = ResizePlan::RebuildNow;
        if (held)
            expected = ResizePlan::DeferUntilHeldReturned;
        else if (!usable || !hasSwapchain || force)
            expected = ResizePlan::RebuildNow;
        else if (sameExtent)
            expected = ResizePlan::NoOp;
        const ResizePlan actual =
            Machine::planResize(held, force, sameExtent, usable, hasSwapchain);
        if (actual != expected)
            ++mismatches;
        if (actual == ResizePlan::NoOp)
            ++seenNoOp;
        else if (actual == ResizePlan::DeferUntilHeldReturned)
            ++seenDefer;
        else
            ++seenRebuild;
    }
    CHECK_EQ(mismatches, 0);
    CHECK_EQ(seenNoOp, 1);
    CHECK_EQ(seenDefer, 16);
    CHECK_EQ(seenRebuild, 15);
}

void runDisposeCase(Runner &r, bool hasFence, bool held, VkResult waitResult,
                    bool expectWait, bool expected, const char *expectedSequence)
{
    FakeOps ops;
    State state;
    state.fence = hasFence ? kFence : VK_NULL_HANDLE;
    state.held = held;
    state.heldImageIndex = 5;
    state.heldSuboptimal = true;
    state.heldSinceNs = 123;
    if (expectWait)
        ops.waitResults.push_back(waitResult);
    Machine m(ops, state);
    const bool disposed = m.fenceReleasedForDispose();
    CHECK_EQ(disposed, expected);
    CHECK_EQ(ops.sequence(), std::string(expectedSequence));
    CHECK_EQ(ops.count(FakeOps::Kind::ResetFence), 0);
    CHECK_EQ(state.held, held);
    if (hasFence)
        CHECK(state.fence == kFence);
    else
        CHECK(state.fence == VK_NULL_HANDLE);
    if (expectWait && waitResult == VK_TIMEOUT)
    {
        CHECK_EQ(m.lastResult(), Result::Timeout);
        CHECK(m.lastErrorOp() == Machine::ErrorOp::WaitFence);
        CHECK_EQ(m.lastVkResult(), VK_TIMEOUT);
    }
    else if (expectWait && waitResult == VK_ERROR_DEVICE_LOST)
    {
        CHECK_EQ(m.lastResult(), Result::Error);
        CHECK(m.lastErrorOp() == Machine::ErrorOp::WaitFence);
        CHECK_EQ(m.lastVkResult(), VK_ERROR_DEVICE_LOST);
    }
}

void testFenceReleasedForDisposeAllPaths(Runner &r)
{
    runDisposeCase(r, false, false, VK_SUCCESS, false, true, "");
    runDisposeCase(r, false, true, VK_SUCCESS, false, true, "");
    runDisposeCase(r, true, false, VK_TIMEOUT, false, true, "");
    runDisposeCase(r, true, true, VK_TIMEOUT, true, false, "wait(0)");
    runDisposeCase(r, true, true, VK_SUCCESS, true, true, "wait(0)");
    runDisposeCase(r, true, true, VK_ERROR_DEVICE_LOST, true, false, "wait(0)");
}

void testHeldRoundTripThenNextFrame(Runner &r)
{
    FakeOps ops;
    State state;
    state.fence = kFence;
    ops.nextAcquiredIndex = 4;
    ops.waitResults.push_back(VK_TIMEOUT);
    ops.waitResults.push_back(VK_TIMEOUT);
    ops.waitResults.push_back(VK_SUCCESS);
    Machine m(ops, state);
    quint32 index = 0;
    bool suboptimal = true;
    const Result first = m.acquire(100, &index, &suboptimal);
    CHECK_EQ(first, Result::Timeout);
    CHECK_EQ(index, quint32(4));
    CHECK(state.held);
    CHECK_EQ(state.heldSinceNs, quint64(100));
    const Result poll = m.acquire(200, &index, &suboptimal);
    CHECK_EQ(poll, Result::Timeout);
    CHECK_EQ(index, quint32(4));
    CHECK(state.held);
    const Result returned = m.acquire(300, &index, &suboptimal);
    CHECK_EQ(returned, Result::HeldFrame);
    CHECK_EQ(index, quint32(4));
    CHECK(!state.held);
    CHECK_EQ(m.lastHeldWaitNs(), quint64(200));
    CHECK_EQ(ops.sequence(),
             std::string("acquire,wait(250000000),wait(0),wait(0),reset"));
    CHECK_EQ(ops.count(FakeOps::Kind::AcquireNextImage), 1);
    ops.calls.clear();
    ops.nextAcquiredIndex = 5;
    const Result next = m.acquire(400, &index, &suboptimal);
    CHECK_EQ(next, Result::Frame);
    CHECK_EQ(index, quint32(5));
    CHECK(!state.held);
    CHECK_EQ(ops.sequence(), std::string("acquire,wait(250000000),reset"));
}

void runCase(Runner &r, const char *name, void (*fn)(Runner &))
{
    ++r.cases;
    r.current = name;
    const int before = r.failedChecks;
    fn(r);
    if (r.failedChecks == before)
    {
        ++r.passedCases;
        std::printf("PASS: %s\n", name);
    }
    else
    {
        std::printf("FAIL: %s\n", name);
    }
}

} // namespace

int main()
{
    Runner r;
    runCase(r, "normal_immediate_signal_frame", testNormalImmediateSignal);
    runCase(r, "normal_suboptimal_signal", testNormalSuboptimalSignal);
    runCase(r, "ensure_fence_creates_once_and_reuses", testEnsureFenceCreatesOnceAndReuses);
    runCase(r, "acquire_wait_timeout_enters_held", testAcquireWaitTimeoutEntersHeld);
    runCase(r, "held_poll_timeout_no_acquire", testHeldPollTimeoutNoAcquire);
    runCase(r, "held_wait_success_returns_held_frame", testHeldWaitSuccessReturnsHeldFrame);
    runCase(r, "held_reset_failure_stays_held", testHeldResetFailureStaysHeld);
    runCase(r, "held_wait_device_lost_keeps_held_error", testHeldWaitDeviceLostKeepsHeldError);
    runCase(r, "acquire_result_mapping_matrix", testAcquireResultMappingMatrix);
    runCase(r, "wait_success_reset_failure_enters_held", testWaitSuccessResetFailureEntersHeld);
    runCase(r, "wait_failure_after_acquire_enters_held", testWaitFailureAfterAcquireEntersHeld);
    runCase(r, "create_fence_failure_cases", testCreateFenceFailureCases);
    runCase(r, "missing_fence_returns_error", testMissingFenceReturnsError);
    runCase(r, "plan_resize_all_combinations", testPlanResizeAllCombinations);
    runCase(r, "fence_released_for_dispose_all_paths", testFenceReleasedForDisposeAllPaths);
    runCase(r, "held_round_trip_then_next_frame", testHeldRoundTripThenNextFrame);
    std::printf("SUMMARY: cases=%d passed=%d failed=%d checks=%d failed_checks=%d\n",
                r.cases, r.passedCases, r.cases - r.passedCases, r.checks, r.failedChecks);
    return (r.failedChecks == 0 && r.passedCases == r.cases) ? 0 : 1;
}
