#pragma once

#include <QtGlobal>

#include <vulkan/vulkan.h>

namespace RhineVulkanAcquire {

// vkAcquireNextImageKHR 的等待上限（无 image 返回时只记 Timeout）。
inline constexpr quint64 kAcquireTimeoutNs = 1'000'000'000ull;
// fence-only acquire 后，CPU 等待图像真正可用的上限；超时进入 held，本帧跳过。
inline constexpr quint64 kImageFreeWaitNs = 250'000'000ull;

struct State
{
    VkFence fence = VK_NULL_HANDLE;
    bool held = false;
    quint32 heldImageIndex = 0;
    bool heldSuboptimal = false;
    quint64 heldSinceNs = 0;
    bool heldWarningLogged = false;
};

enum class Result
{
    Frame,
    HeldFrame,
    OutOfDate,
    SurfaceLost,
    Timeout,
    Error,
};

enum class ResizePlan
{
    NoOp,
    DeferUntilHeldReturned,
    RebuildNow,
};

/// 只负责 fence-only acquire 的纯状态转移；不触碰 Vulkan 句柄，所有系统调用由 Ops 注入。
template <typename Ops>
class Machine
{
public:
    enum class ErrorOp
    {
        None,
        AcquireNextImage,
        WaitFence,
        ResetFence,
        CreateFence,
        MissingFence,
    };

    Machine(Ops &ops, State &state) : ops_(ops), state_(state) {}

    /// 确保有一个 unsignaled 的 acquire fence；失败时保留 Error 状态供调用方写 lastError。
    bool ensureFence()
    {
        if (state_.fence != VK_NULL_HANDLE)
            return true;
        if (state_.held) {
            recordFailure(ErrorOp::MissingFence, VK_ERROR_INITIALIZATION_FAILED);
            return false;
        }
        VkFence created = VK_NULL_HANDLE;
        const VkResult result = ops_.createFence(&created);
        if (result != VK_SUCCESS || created == VK_NULL_HANDLE) {
            recordFailure(ErrorOp::CreateFence,
                          result != VK_SUCCESS ? result : VK_ERROR_INITIALIZATION_FAILED);
            return false;
        }
        state_.fence = created;
        lastErrorOp_ = ErrorOp::None;
        lastVkResult_ = VK_SUCCESS;
        return true;
    }

    Result acquire(quint64 nowNs, quint32 *index, bool *suboptimal)
    {
        quint32 localIndex = 0;
        bool localSuboptimal = false;
        if (!index)
            index = &localIndex;
        if (!suboptimal)
            suboptimal = &localSuboptimal;
        *index = 0;
        *suboptimal = false;
        lastHeldWaitNs_ = 0;

        if (state_.held) {
            // held 时绝不再次 acquire；只对同一个 fence 做 0 超时轮询。
            if (state_.fence == VK_NULL_HANDLE) {
                *index = state_.heldImageIndex;
                *suboptimal = state_.heldSuboptimal;
                recordFailure(ErrorOp::MissingFence, VK_ERROR_INITIALIZATION_FAILED);
                return Result::Error;
            }
            const VkResult waited = ops_.waitFence(state_.fence, 0);
            if (waited == VK_TIMEOUT) {
                *index = state_.heldImageIndex;
                *suboptimal = state_.heldSuboptimal;
                lastErrorOp_ = ErrorOp::WaitFence;
                lastVkResult_ = waited;
                lastResult_ = Result::Timeout;
                return Result::Timeout;
            }
            if (waited != VK_SUCCESS) {
                *index = state_.heldImageIndex;
                *suboptimal = state_.heldSuboptimal;
                recordFailure(ErrorOp::WaitFence, waited);
                return Result::Error;
            }
            const VkResult reset = ops_.resetFence(state_.fence);
            if (reset != VK_SUCCESS) {
                *index = state_.heldImageIndex;
                *suboptimal = state_.heldSuboptimal;
                recordFailure(ErrorOp::ResetFence, reset);
                return Result::Error;
            }
            const quint32 heldIndex = state_.heldImageIndex;
            const bool heldSub = state_.heldSuboptimal;
            const quint64 heldSince = state_.heldSinceNs;
            lastHeldWaitNs_ = nowNs >= heldSince ? nowNs - heldSince : 0;
            clearHeld();
            lastErrorOp_ = ErrorOp::None;
            lastVkResult_ = VK_SUCCESS;
            lastResult_ = Result::HeldFrame;
            *index = heldIndex;
            *suboptimal = heldSub;
            return Result::HeldFrame;
        }

        if (!ensureFence())
            return Result::Error;

        const VkFence fence = state_.fence;
        quint32 acquiredIndex = 0;
        const VkResult acquired = ops_.acquireNextImage(&acquiredIndex, fence);
        if (acquired == VK_TIMEOUT || acquired == VK_NOT_READY) {
            lastErrorOp_ = ErrorOp::AcquireNextImage;
            lastVkResult_ = acquired;
            lastResult_ = Result::Timeout;
            return Result::Timeout;
        }
        if (acquired == VK_ERROR_OUT_OF_DATE_KHR) {
            lastErrorOp_ = ErrorOp::AcquireNextImage;
            lastVkResult_ = acquired;
            lastResult_ = Result::OutOfDate;
            return Result::OutOfDate;
        }
        if (acquired == VK_ERROR_SURFACE_LOST_KHR) {
            lastErrorOp_ = ErrorOp::AcquireNextImage;
            lastVkResult_ = acquired;
            lastResult_ = Result::SurfaceLost;
            return Result::SurfaceLost;
        }
        if (acquired != VK_SUCCESS && acquired != VK_SUBOPTIMAL_KHR) {
            recordFailure(ErrorOp::AcquireNextImage, acquired);
            return Result::Error;
        }
        const bool sub = (acquired == VK_SUBOPTIMAL_KHR);

        const VkResult waited = ops_.waitFence(fence, kImageFreeWaitNs);
        if (waited == VK_TIMEOUT) {
            enterHeld(acquiredIndex, sub, nowNs);
            *index = acquiredIndex;
            *suboptimal = sub;
            lastErrorOp_ = ErrorOp::WaitFence;
            lastVkResult_ = waited;
            lastResult_ = Result::Timeout;
            return Result::Timeout;
        }
        if (waited != VK_SUCCESS) {
            // acquire 已完成、fence 未确认 signal：同样按 held 保管，绝不 reset/destroy。
            enterHeld(acquiredIndex, sub, nowNs);
            *index = acquiredIndex;
            *suboptimal = sub;
            recordFailure(ErrorOp::WaitFence, waited);
            return Result::Error;
        }
        const VkResult reset = ops_.resetFence(fence);
        if (reset != VK_SUCCESS) {
            // fence 已 signal 但重置失败：仍保留 held，不返回未重置的 fence。
            enterHeld(acquiredIndex, sub, nowNs);
            *index = acquiredIndex;
            *suboptimal = sub;
            recordFailure(ErrorOp::ResetFence, reset);
            return Result::Error;
        }

        lastErrorOp_ = ErrorOp::None;
        lastVkResult_ = VK_SUCCESS;
        lastResult_ = Result::Frame;
        *index = acquiredIndex;
        *suboptimal = sub;
        return Result::Frame;
    }

    /// release 用：无 fence 或非 held 可直接销毁；held 仅在 wait(0)==SUCCESS 时允许释放。
    bool fenceReleasedForDispose()
    {
        if (state_.fence == VK_NULL_HANDLE || !state_.held)
            return true;
        const VkResult waited = ops_.waitFence(state_.fence, 0);
        if (waited == VK_SUCCESS)
            return true;
        if (waited == VK_TIMEOUT) {
            lastErrorOp_ = ErrorOp::WaitFence;
            lastVkResult_ = waited;
            lastResult_ = Result::Timeout;
            return false;
        }
        recordFailure(ErrorOp::WaitFence, waited);
        return false;
    }

    static ResizePlan planResize(bool held, bool force, bool sameExtent, bool usable,
                                 bool hasSwapchain)
    {
        if (held)
            return ResizePlan::DeferUntilHeldReturned;
        if (!usable || !hasSwapchain || force)
            return ResizePlan::RebuildNow;
        if (sameExtent)
            return ResizePlan::NoOp;
        return ResizePlan::RebuildNow;
    }

    Result lastResult() const { return lastResult_; }
    ErrorOp lastErrorOp() const { return lastErrorOp_; }
    VkResult lastVkResult() const { return lastVkResult_; }
    quint64 lastHeldWaitNs() const { return lastHeldWaitNs_; }

private:
    void enterHeld(quint32 index, bool suboptimal, quint64 nowNs)
    {
        state_.held = true;
        state_.heldImageIndex = index;
        state_.heldSuboptimal = suboptimal;
        state_.heldSinceNs = nowNs;
        state_.heldWarningLogged = false;
    }

    void clearHeld()
    {
        state_.held = false;
        state_.heldImageIndex = 0;
        state_.heldSuboptimal = false;
        state_.heldSinceNs = 0;
        state_.heldWarningLogged = false;
    }

    void recordFailure(ErrorOp op, VkResult result)
    {
        lastErrorOp_ = op;
        lastVkResult_ = result;
        lastResult_ = Result::Error;
    }

    Ops &ops_;
    State &state_;
    Result lastResult_ = Result::Error;
    ErrorOp lastErrorOp_ = ErrorOp::None;
    VkResult lastVkResult_ = VK_SUCCESS;
    quint64 lastHeldWaitNs_ = 0;
};

}  // namespace RhineVulkanAcquire
