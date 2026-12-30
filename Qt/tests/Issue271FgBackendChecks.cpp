// Issue #271 R3：FgBackend 有界 GPU 空閒探針 / resize 延後合併 / release 放棄所有權回歸。
// 以真 QRhi Vulkan 裝置跑一次空閒 resize，再用注入的 Vulkan 回呼驅動 timeout/error 路徑。
// 產品程式碼不改；測試直接 include 產品 cpp 以取得 Private 的故障注入接縫。
#include <QElapsedTimer>
#include <QDebug>
#include <QGuiApplication>
#include <QSize>
#include <QString>
#include <QVulkanInstance>
#include <QVector3D>
#include <cstdio>
#include <cstring>
#include <memory>
#include <type_traits>
#include <rhi/qrhi.h>

#include "../src/render/FrameGenerator.h"

#define private public
#include "../src/fg/FgBackend.h"
#undef private

#include "../src/fg/FgBackend.cpp"

namespace {
int gChecks = 0;
int gFailures = 0;

void check(bool condition, const char *what)
{
    ++gChecks;
    if (!condition) {
        ++gFailures;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

void checkStr(bool condition, const char *what, const QString &actual)
{
    ++gChecks;
    if (!condition) {
        ++gFailures;
        std::fprintf(stderr, "FAIL: %s [actual: %s]\n", what, actual.toUtf8().constData());
    }
}

template <typename T>
T vkHandle(quintptr value)
{
    if constexpr (std::is_pointer_v<T>)
        return reinterpret_cast<T>(value);
    else
        return static_cast<T>(value);
}

struct FakeFgVk
{
    int queueSubmitCalls = 0;
    int getFenceStatusCalls = 0;
    int waitFencesCalls = 0;
    int resetFencesCalls = 0;
    int createFenceCalls = 0;
    int destroyFenceCalls = 0;

    uint32_t lastSubmitCount = 0;
    VkStructureType lastSubmitSType = VK_STRUCTURE_TYPE_MAX_ENUM;
    uint32_t lastWaitSemaphoreCount = 999;
    uint32_t lastSignalSemaphoreCount = 999;
    uint32_t lastCommandBufferCount = 999;
    VkFence lastSubmitFence = VK_NULL_HANDLE;
    VkFence lastStatusFence = VK_NULL_HANDLE;
    uint32_t lastWaitFenceCount = 0;
    VkFence lastWaitFence = VK_NULL_HANDLE;
    VkBool32 lastWaitAll = VK_FALSE;
    uint64_t lastWaitTimeout = 0;
    VkFence lastResetFence = VK_NULL_HANDLE;
    uint32_t lastResetCount = 0;
    VkFence lastDestroyedFence = VK_NULL_HANDLE;

    VkResult submitResult = VK_SUCCESS;
    VkResult getStatusResult = VK_NOT_READY;
    VkResult waitResult = VK_TIMEOUT;
    VkResult resetResult = VK_SUCCESS;
    VkResult createFenceResult = VK_SUCCESS;
    VkFence createdFence = vkHandle<VkFence>(0x5001);
};

FakeFgVk *gFakeFgVk = nullptr;

VKAPI_ATTR VkResult VKAPI_CALL fakeQueueSubmit(VkQueue queue, uint32_t submitCount,
                                               const VkSubmitInfo *pSubmits, VkFence fence)
{
    Q_UNUSED(queue);
    auto *fake = gFakeFgVk;
    ++fake->queueSubmitCalls;
    fake->lastSubmitCount = submitCount;
    fake->lastSubmitFence = fence;
    if (pSubmits && submitCount > 0) {
        fake->lastSubmitSType = pSubmits[0].sType;
        fake->lastWaitSemaphoreCount = pSubmits[0].waitSemaphoreCount;
        fake->lastSignalSemaphoreCount = pSubmits[0].signalSemaphoreCount;
        fake->lastCommandBufferCount = pSubmits[0].commandBufferCount;
    }
    return fake->submitResult;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeGetFenceStatus(VkDevice device, VkFence fence)
{
    Q_UNUSED(device);
    auto *fake = gFakeFgVk;
    ++fake->getFenceStatusCalls;
    fake->lastStatusFence = fence;
    return fake->getStatusResult;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeCreateFence(VkDevice device, const VkFenceCreateInfo *pCreateInfo,
                                               const VkAllocationCallbacks *pAllocator, VkFence *pFence)
{
    Q_UNUSED(device);
    Q_UNUSED(pCreateInfo);
    Q_UNUSED(pAllocator);
    auto *fake = gFakeFgVk;
    ++fake->createFenceCalls;
    if (pFence)
        *pFence = fake->createFenceResult == VK_SUCCESS ? fake->createdFence : VK_NULL_HANDLE;
    return fake->createFenceResult;
}

VKAPI_ATTR void VKAPI_CALL fakeDestroyFence(VkDevice device, VkFence fence,
                                            const VkAllocationCallbacks *pAllocator)
{
    Q_UNUSED(device);
    Q_UNUSED(pAllocator);
    auto *fake = gFakeFgVk;
    ++fake->destroyFenceCalls;
    fake->lastDestroyedFence = fence;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeWaitForFences(VkDevice device, uint32_t fenceCount,
                                                 const VkFence *pFences, VkBool32 waitAll,
                                                 uint64_t timeout)
{
    Q_UNUSED(device);
    auto *fake = gFakeFgVk;
    ++fake->waitFencesCalls;
    fake->lastWaitFenceCount = fenceCount;
    fake->lastWaitFence = pFences ? pFences[0] : VK_NULL_HANDLE;
    fake->lastWaitAll = waitAll;
    fake->lastWaitTimeout = timeout;
    return fake->waitResult;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeResetFences(VkDevice device, uint32_t fenceCount,
                                               const VkFence *pFences)
{
    Q_UNUSED(device);
    auto *fake = gFakeFgVk;
    ++fake->resetFencesCalls;
    fake->lastResetCount = fenceCount;
    fake->lastResetFence = pFences ? pFences[0] : VK_NULL_HANDLE;
    return fake->resetResult;
}

void seedFakeFg(FgBackend &fg, QRhi *rhi, FakeFgVk *fake)
{
    gFakeFgVk = fake;
    FgBackend::Private *d = fg.d.get();
    d->rhi = rhi;
    d->ready = true;
    d->renderSize = QSize(640, 360);
    d->displaySize = QSize(640, 360);
    d->colorFormat = QRhiTexture::RGBA8;
    d->resizePending = false;
    d->pendingRhi = nullptr;
    d->pendingRenderSize = QSize();
    d->pendingDisplaySize = QSize();
    d->pendingColorFormat = QRhiTexture::RGBA16F;
    d->idleProbeCount = 0;
    d->releaseAbandoned = false;
    d->idleFence = VK_NULL_HANDLE;
    d->idleProbePending = false;
    d->error.clear();
    d->device = vkHandle<VkDevice>(0x100);
    d->physicalDevice = vkHandle<VkPhysicalDevice>(0x300);
    d->queue = vkHandle<VkQueue>(0x200);
    d->fiCreated = false;
    d->ofCreated = false;
    d->fns = VkFns{};
    d->fns.queueSubmit = &fakeQueueSubmit;
    d->fns.getFenceStatus = &fakeGetFenceStatus;
    d->fns.createFence = &fakeCreateFence;
    d->fns.destroyFence = &fakeDestroyFence;
    d->fns.waitForFences = &fakeWaitForFences;
    d->fns.resetFences = &fakeResetFences;
}

void seedPendingRelease(FgBackend &fg, QRhi *rhi, int probeCount)
{
    FgBackend::Private *d = fg.d.get();
    d->resizePending = true;
    d->pendingRhi = rhi;
    d->pendingRenderSize = QSize(800, 450);
    d->pendingDisplaySize = QSize(800, 450);
    d->pendingColorFormat = QRhiTexture::RGBA8;
    d->idleProbePending = true;
    d->idleFence = vkHandle<VkFence>(0x5001);
    d->idleProbeCount = probeCount;
    d->error.clear();
}

void testFakeSubmitAndFenceFailures(QRhi *rhi)
{
    {
        FakeFgVk fake;
        FgBackend fg;
        seedFakeFg(fg, rhi, &fake);
        fake.submitResult = VK_ERROR_DEVICE_LOST;
        const bool resized = fg.resize(rhi, QSize(800, 450), QSize(800, 450), QRhiTexture::RGBA8);
        check(!resized, "submit failure: resize reports false");
        checkStr(fg.lastError().contains(QStringLiteral("提交 GPU 空闲探针失败")),
                 "submit failure: error surfaced", fg.lastError());
        check(!fg.resizePending(), "submit failure: pending cancelled (probe never submitted)");
        check(fg.available(), "submit failure: old context remains available");
        check(fg.gpuIdleProbeCount() == 0, "submit failure: probe count unchanged");
        FgBackend::Private *d = fg.d.get();
        check(d->pendingRhi == nullptr, "submit failure: pending rhi cleared");
        check(d->pendingRenderSize.isEmpty() && d->pendingDisplaySize.isEmpty(),
              "submit failure: pending sizes cleared");
        check(d->pendingColorFormat == QRhiTexture::RGBA16F, "submit failure: pending format reset");
        check(d->renderSize == QSize(640, 360) && d->displaySize == QSize(640, 360),
              "submit failure: old sizes retained");
        check(d->idleFence != VK_NULL_HANDLE, "submit failure: fence handle retained for later cleanup");
        check(!d->idleProbePending, "submit failure: no probe pending after submit rejected");
        check(fake.createFenceCalls == 1 && fake.queueSubmitCalls == 1, "submit failure: one create/submit");
        check(fake.getFenceStatusCalls == 0 && fake.waitFencesCalls == 0 && fake.resetFencesCalls == 0,
              "submit failure: no status/wait/reset after rejected submit");
        check(fake.destroyFenceCalls == 0, "submit failure: no destroy before release");
        fg.release();
        check(!fg.releaseAbandoned(), "submit failure: normal release not abandoned");
        check(fake.destroyFenceCalls == 1, "submit failure: release destroys orphan fence");
        check(!fg.available(), "submit failure: release clears ready");
    }
    {
        FakeFgVk fake;
        FgBackend fg;
        seedFakeFg(fg, rhi, &fake);
        fake.createFenceResult = VK_ERROR_OUT_OF_HOST_MEMORY;
        const bool resized = fg.resize(rhi, QSize(800, 450), QSize(800, 450), QRhiTexture::RGBA8);
        check(!resized, "createFence failure: resize reports false");
        checkStr(fg.lastError().contains(QStringLiteral("创建 GPU 空闲 fence 失败")),
                 "createFence failure: error surfaced", fg.lastError());
        check(!fg.resizePending(), "createFence failure: pending cancelled");
        check(fg.available(), "createFence failure: old context remains available");
        check(fg.gpuIdleProbeCount() == 0, "createFence failure: probe count unchanged");
        check(fg.d->idleFence == VK_NULL_HANDLE, "createFence failure: no fence handle stored");
        check(fake.createFenceCalls == 1 && fake.queueSubmitCalls == 0, "createFence failure: submit not called");
        check(fake.getFenceStatusCalls == 0 && fake.waitFencesCalls == 0, "createFence failure: no wait");
        fg.release();
        check(!fg.releaseAbandoned(), "createFence failure: release normal");
    }
    {
        FakeFgVk fake;
        FgBackend fg;
        seedFakeFg(fg, rhi, &fake);
        fg.d->fns.queueSubmit = nullptr;
        const bool resized = fg.resize(rhi, QSize(800, 450), QSize(800, 450), QRhiTexture::RGBA8);
        check(!resized, "missing fn: resize reports false");
        checkStr(fg.lastError().contains(QStringLiteral("缺少必要的函数或队列")),
                 "missing fn: error surfaced", fg.lastError());
        check(!fg.resizePending(), "missing fn: pending cancelled");
        check(fg.available(), "missing fn: old context unaffected");
        check(fake.createFenceCalls == 0 && fake.queueSubmitCalls == 0 && fake.waitFencesCalls == 0,
              "missing fn: no Vulkan calls made");
        fg.d->fns.queueSubmit = &fakeQueueSubmit;
        fg.release();
        check(!fg.releaseAbandoned(), "missing fn: release normal");
    }
    {
        // fence status 回報錯誤：未知 GPU 狀態，不得銷毀舊資源；保留 pending 供後續有界處理。
        FakeFgVk fake;
        FgBackend fg;
        seedFakeFg(fg, rhi, &fake);
        fake.getStatusResult = VK_ERROR_DEVICE_LOST;
        const bool resized = fg.resize(rhi, QSize(800, 450), QSize(800, 450), QRhiTexture::RGBA8);
        check(!resized, "status error: resize reports false");
        checkStr(fg.lastError().contains(QStringLiteral("查询 GPU 空闲 fence 失败")),
                 "status error: error surfaced", fg.lastError());
        check(fg.resizePending(), "status error: pending retained to avoid unsafe destroy");
        check(!fg.available(), "status error: old context not offered while pending");
        check(fg.gpuIdleProbeCount() == 1, "status error: single probe submitted");
        check(fake.queueSubmitCalls == 1 && fake.getFenceStatusCalls == 1, "status error: submit + query");
        check(fake.waitFencesCalls == 0 && fake.resetFencesCalls == 0, "status error: no wait/reset");
        check(fake.destroyFenceCalls == 0, "status error: resources not destroyed");
        fg.release();
        check(fg.releaseAbandoned(), "status error: release abandons unknown-state GPU resources");
        check(fake.getFenceStatusCalls == 2 && fake.waitFencesCalls == 0, "status error: release polls non-blocking only");
        check(fake.resetFencesCalls == 0 && fake.destroyFenceCalls == 0, "status error: release destroys nothing");
        check(fg.d->device == VK_NULL_HANDLE && fg.d->idleFence == VK_NULL_HANDLE,
              "status error: handles cleared after abandon");
    }
    {
        // waitForFences 回報非 TIMEOUT 錯誤：錯誤有界上報、pending 保留、release 不再等待。
        FakeFgVk fake;
        FgBackend fg;
        seedFakeFg(fg, rhi, &fake);
        fake.waitResult = VK_ERROR_DEVICE_LOST;
        const bool resized = fg.resize(rhi, QSize(800, 450), QSize(800, 450), QRhiTexture::RGBA8);
        check(!resized, "wait error: resize reports false");
        checkStr(fg.lastError().contains(QStringLiteral("等待 GPU 空闲 fence 失败")),
                 "wait error: error surfaced", fg.lastError());
        check(fg.resizePending(), "wait error: pending retained");
        check(fake.waitFencesCalls == 1 && fake.lastWaitTimeout == 20'000'000ull, "wait error: bounded 20ms wait");
        check(fake.resetFencesCalls == 0 && fake.destroyFenceCalls == 0, "wait error: no reset/destroy");
        fg.release();
        check(fg.releaseAbandoned(), "wait error: release abandons unknown GPU state");
        check(fake.waitFencesCalls == 1, "wait error: release does not wait again");
        check(fake.getFenceStatusCalls == 2, "wait error: release uses non-blocking status");
        check(fake.destroyFenceCalls == 0, "wait error: release destroys nothing");
    }
    {
        // resetFences 失敗：不得誤判 GPU 已空閒；保留 pending、release 非阻塞再確認。
        FakeFgVk fake;
        FgBackend fg;
        seedFakeFg(fg, rhi, &fake);
        fake.getStatusResult = VK_SUCCESS;
        fake.resetResult = VK_ERROR_DEVICE_LOST;
        const bool resized = fg.resize(rhi, QSize(800, 450), QSize(800, 450), QRhiTexture::RGBA8);
        check(!resized, "reset error: resize reports false");
        checkStr(fg.lastError().contains(QStringLiteral("重置 GPU 空闲 fence 失败")),
                 "reset error: error surfaced", fg.lastError());
        check(fg.resizePending(), "reset error: pending retained");
        check(!fg.available(), "reset error: context not offered");
        check(fake.resetFencesCalls == 1 && fake.waitFencesCalls == 0, "reset error: reset attempted after success status");
        check(fake.destroyFenceCalls == 0, "reset error: no destroy");
        fg.release();
        check(fg.releaseAbandoned(), "reset error: release abandons rather than destroys");
        check(fake.resetFencesCalls == 2 && fake.waitFencesCalls == 0, "reset error: release retries reset non-blocking");
        check(fake.destroyFenceCalls == 0, "reset error: release leaves fence intact");
    }
}

void testFakePendingCoalesceAndComplete(QRhi *rhi)
{
    FakeFgVk fake;
    FgBackend fg;
    seedFakeFg(fg, rhi, &fake);
    fake.getStatusResult = VK_NOT_READY;
    fake.waitResult = VK_TIMEOUT;
    const bool first = fg.resize(rhi, QSize(800, 450), QSize(800, 450), QRhiTexture::RGBA8);
    check(!first, "pending: first resize returns false on 20ms timeout");
    FgBackend::Private *d = fg.d.get();
    check(fg.resizePending(), "pending: state set");
    check(!fg.available(), "pending: available false while pending");
    check(fg.gpuIdleProbeCount() == 1, "pending: exactly one probe submitted");
    check(fake.queueSubmitCalls == 1 && fake.createFenceCalls == 1, "pending: one fence submit");
    check(fake.lastSubmitCount == 1 && fake.lastSubmitSType == VK_STRUCTURE_TYPE_SUBMIT_INFO,
          "pending: empty VkSubmitInfo submit");
    check(fake.lastWaitSemaphoreCount == 0 && fake.lastSignalSemaphoreCount == 0
              && fake.lastCommandBufferCount == 0,
          "pending: probe submit carries no semaphores or commands");
    check(fake.getFenceStatusCalls == 1 && fake.waitFencesCalls == 1, "pending: initial bounded poll");
    check(fake.lastWaitTimeout == 20'000'000ull && fake.lastWaitFenceCount == 1 && fake.lastWaitAll == VK_TRUE,
          "pending: waitForFences 20ms wait-all single fence");
    check(fake.lastSubmitFence == d->idleFence && d->idleFence != VK_NULL_HANDLE, "pending: fence supplied to submit");
    check(fake.resetFencesCalls == 0 && fake.destroyFenceCalls == 0, "pending: old resources not destroyed");
    check(d->renderSize == QSize(640, 360) && d->displaySize == QSize(640, 360), "pending: old target retained");
    check(d->ready, "pending: old context still ready internally");
    check(d->pendingRhi == rhi && d->pendingRenderSize == QSize(800, 450)
              && d->pendingDisplaySize == QSize(800, 450) && d->pendingColorFormat == QRhiTexture::RGBA8,
          "pending: first target queued");

    const bool second = fg.resize(rhi, QSize(1024, 576), QSize(1024, 576), QRhiTexture::BGRA8);
    check(!second, "pending: second resize stays false");
    check(fg.resizePending(), "pending: still pending");
    check(fg.gpuIdleProbeCount() == 1 && fake.queueSubmitCalls == 1, "pending: second resize reuses in-flight probe");
    check(fake.getFenceStatusCalls == 2 && fake.waitFencesCalls == 1, "pending: second poll is non-blocking (timeout 0)");
    check(d->pendingRenderSize == QSize(1024, 576) && d->pendingDisplaySize == QSize(1024, 576)
              && d->pendingColorFormat == QRhiTexture::BGRA8,
          "pending: second target replaces queued target");
    check(d->renderSize == QSize(640, 360), "pending: old target still retained after coalesce");

    const bool third = fg.resize(rhi, QSize(1280, 720), QSize(1280, 720), QRhiTexture::RGBA8);
    check(!third, "pending: third resize stays false");
    check(fake.getFenceStatusCalls == 3 && fake.waitFencesCalls == 1 && fake.queueSubmitCalls == 1,
          "pending: third poll still non-blocking and no extra submit");
    check(d->pendingRenderSize == QSize(1280, 720) && d->pendingDisplaySize == QSize(1280, 720)
              && d->pendingColorFormat == QRhiTexture::RGBA8,
          "pending: third target replaces queued target");

    fake.getStatusResult = VK_SUCCESS;
    QElapsedTimer timer;
    timer.start();
    const bool completed = fg.resize(rhi, QSize(1280, 720), QSize(1280, 720), QRhiTexture::RGBA8);
    const qint64 completeMs = timer.elapsed();
    checkStr(completed, "complete: resize rebuilds to latest target once", fg.lastError());
    check(!fg.resizePending(), "complete: pending cleared");
    check(fg.available(), "complete: available true after rebuild");
    check(fg.gpuIdleProbeCount() == 1, "complete: no additional probe for completion");
    check(fg.renderSize() == QSize(1280, 720) && fg.displaySize() == QSize(1280, 720),
          "complete: rebuilt at latest queued target, not earlier target");
    check(d->colorFormat == QRhiTexture::RGBA8, "complete: latest color format installed");
    check(fake.resetFencesCalls == 1, "complete: completed fence reset once");
    check(fake.getFenceStatusCalls == 4 && fake.waitFencesCalls == 1, "complete: completion poll non-blocking");
    check(fake.queueSubmitCalls == 1, "complete: no extra probe submit");
    check(fake.destroyFenceCalls == 1, "complete: old fake fence destroyed during release");
    check(!fg.releaseAbandoned(), "complete: release before rebuild was idle-confirmed");
    std::printf("ISSUE271_R3_FG_PENDING_COMPLETE rebuilt=%d complete_ms=%lld probes=%llu\n",
                completed ? 1 : 0, static_cast<long long>(completeMs),
                static_cast<unsigned long long>(fg.gpuIdleProbeCount()));
    fg.release();
    check(!fg.available(), "complete: final release clears ready");
    check(!fg.releaseAbandoned(), "complete: final idle release not abandoned");
    check(fg.gpuIdleProbeCount() == 1, "complete: counter preserved across releases");
}

void testFakeReleasePaths(QRhi *rhi)
{
    {
        FakeFgVk fake;
        FgBackend fg;
        seedFakeFg(fg, rhi, &fake);
        seedPendingRelease(fg, rhi, 3);
        fake.getStatusResult = VK_NOT_READY;
        fg.release();
        check(fg.releaseAbandoned(), "release timeout: abandoned flag true");
        check(!fg.available() && !fg.resizePending(), "release timeout: not available and no pending flag");
        check(fg.gpuIdleProbeCount() == 3, "release timeout: probe counter preserved");
        check(fake.getFenceStatusCalls == 1 && fake.queueSubmitCalls == 0 && fake.waitFencesCalls == 0,
              "release timeout: non-blocking status only, no submit/wait");
        check(fake.resetFencesCalls == 0 && fake.destroyFenceCalls == 0,
              "release timeout: no reset/destroy of possibly in-use resources");
        FgBackend::Private *d = fg.d.get();
        check(d->device == VK_NULL_HANDLE && d->queue == VK_NULL_HANDLE && d->idleFence == VK_NULL_HANDLE,
              "release timeout: handles relinquished");
        check(d->fiCreated == false && d->ofCreated == false && !d->idleProbePending,
              "release timeout: context flags/state cleared");
        check(d->renderSize.isEmpty() && d->displaySize.isEmpty() && d->pendingRenderSize.isEmpty(),
              "release timeout: sizes cleared");
        check(fg.renderSize().isEmpty() && fg.displaySize().isEmpty(), "release timeout: public sizes empty");
        const int statusBefore = fake.getFenceStatusCalls;
        fg.release();
        check(!fg.releaseAbandoned(), "release timeout: second release clears latest release status");
        check(fake.getFenceStatusCalls == statusBefore && fake.destroyFenceCalls == 0,
              "release timeout: second release makes no Vulkan call");
    }
    {
        FakeFgVk fake;
        FgBackend fg;
        seedFakeFg(fg, rhi, &fake);
        seedPendingRelease(fg, rhi, 2);
        fake.getStatusResult = VK_SUCCESS;
        fg.release();
        check(!fg.releaseAbandoned(), "release completion: successfully confirmed idle");
        check(fake.getFenceStatusCalls == 1 && fake.resetFencesCalls == 1, "release completion: status + reset once");
        check(fake.waitFencesCalls == 0 && fake.queueSubmitCalls == 0, "release completion: no wait or extra submit");
        check(fake.destroyFenceCalls == 1 && fake.lastDestroyedFence == vkHandle<VkFence>(0x5001),
              "release completion: idle fence destroyed after reset");
        check(fg.d->device == VK_NULL_HANDLE && fg.d->idleFence == VK_NULL_HANDLE, "release completion: handles cleared");
        check(!fg.available(), "release completion: not ready");
    }
    {
        FakeFgVk fake;
        FgBackend fg;
        seedFakeFg(fg, rhi, &fake);
        seedPendingRelease(fg, rhi, 4);
        fake.getStatusResult = VK_SUCCESS;
        fake.resetResult = VK_ERROR_DEVICE_LOST;
        fg.release();
        check(fg.releaseAbandoned(), "release reset failure: abandons instead of destroying");
        check(fake.getFenceStatusCalls == 1 && fake.resetFencesCalls == 1 && fake.destroyFenceCalls == 0,
              "release reset failure: status then failed reset, no destroy");
        check(fake.waitFencesCalls == 0, "release reset failure: no blocking wait");
        checkStr(fg.lastError().contains(QStringLiteral("重置 GPU 空闲 fence 失败")),
                 "release reset failure: error retained", fg.lastError());
        check(fg.d->idleFence == VK_NULL_HANDLE && fg.d->device == VK_NULL_HANDLE,
              "release reset failure: handles relinquished");
    }
    {
        FakeFgVk fake;
        FgBackend fg;
        seedFakeFg(fg, rhi, &fake);
        seedPendingRelease(fg, rhi, 1);
        fake.getStatusResult = VK_ERROR_DEVICE_LOST;
        fg.release();
        check(fg.releaseAbandoned(), "release status error: abandons unknown GPU state");
        check(fake.getFenceStatusCalls == 1 && fake.resetFencesCalls == 0 && fake.destroyFenceCalls == 0
                  && fake.waitFencesCalls == 0,
              "release status error: bounded non-blocking status, no destroy/wait");
        checkStr(fg.lastError().contains(QStringLiteral("查询 GPU 空闲 fence 失败")),
                 "release status error: error retained", fg.lastError());
    }
}

void testRealGpuIdleResize(QRhi *rhi)
{
    FgBackend fg;
    check(FgBackend::compiledIn(), "real: FgBackend compiled with FSR3 Vulkan");
    check(FgBackend::supported(rhi), "real: Vulkan QRhi supported");
    check(!fg.available(), "real: fresh backend unavailable");
    QElapsedTimer timer;
    timer.start();
    const bool initial = fg.resize(rhi, QSize(640, 360), QSize(640, 360), QRhiTexture::RGBA8);
    const qint64 initialMs = timer.elapsed();
    checkStr(initial, "real: initial context creation succeeds on Vulkan", fg.lastError());
    if (!initial) {
        std::printf("ISSUE271_R3_FG_REAL initial_ok=0 initial_ms=%lld probes=%llu\n",
                    static_cast<long long>(initialMs),
                    static_cast<unsigned long long>(fg.gpuIdleProbeCount()));
        fg.release();
        return;
    }
    check(fg.available(), "real: initial available");
    check(!fg.resizePending(), "real: initial not pending");
    check(fg.gpuIdleProbeCount() == 0, "real: initial creation submits no idle probe");
    check(fg.renderSize() == QSize(640, 360) && fg.displaySize() == QSize(640, 360), "real: initial sizes installed");
    bool noop = fg.resize(rhi, QSize(640, 360), QSize(640, 360), QRhiTexture::RGBA8);
    check(noop, "real: same-target resize is no-op true");
    check(fg.gpuIdleProbeCount() == 0, "real: same-target resize submits no probe");

    timer.restart();
    const bool resized = fg.resize(rhi, QSize(800, 450), QSize(800, 450), QRhiTexture::BGRA8);
    const qint64 resizeMs = timer.elapsed();
    checkStr(resized, "real: idle GPU resize succeeds", fg.lastError());
    check(fg.available(), "real: resized context available");
    check(!fg.resizePending(), "real: resized not pending");
    check(fg.gpuIdleProbeCount() == 1, "real: idle resize submitted exactly one idle probe");
    check(fg.renderSize() == QSize(800, 450) && fg.displaySize() == QSize(800, 450),
          "real: resized target installed");
    check(fg.d->colorFormat == QRhiTexture::BGRA8, "real: resized format installed");
    check(!fg.releaseAbandoned(), "real: idle confirmation avoided abandon");
    check(fg.resize(rhi, QSize(800, 450), QSize(800, 450), QRhiTexture::BGRA8),
          "real: same-target resize after rebuild is no-op");
    check(fg.gpuIdleProbeCount() == 1, "real: normal resize no-op does not add probes");
    std::printf("ISSUE271_R3_FG_REAL initial_ok=1 initial_ms=%lld resize_ok=%d resize_ms=%lld probes=%llu\n",
                static_cast<long long>(initialMs), resized ? 1 : 0, static_cast<long long>(resizeMs),
                static_cast<unsigned long long>(fg.gpuIdleProbeCount()));
    timer.restart();
    fg.release();
    const qint64 releaseMs = timer.elapsed();
    check(!fg.available(), "real: release clears availability");
    check(!fg.releaseAbandoned(), "real: idle release normal");
    std::printf("ISSUE271_R3_FG_RELEASE release_ms=%lld abandoned=%d probes=%llu\n",
                static_cast<long long>(releaseMs), fg.releaseAbandoned() ? 1 : 0,
                static_cast<unsigned long long>(fg.gpuIdleProbeCount()));
}

}  // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    QVulkanInstance instance;
    if (!instance.create()) {
        std::fprintf(stderr, "SKIP: QVulkanInstance unavailable for FgBackend tests\n");
        return 77;
    }
    QRhiVulkanInitParams params;
    params.inst = &instance;
    std::unique_ptr<QRhi> rhi(QRhi::create(QRhi::Vulkan, &params));
    if (!rhi) {
        std::fprintf(stderr, "SKIP: no Vulkan QRhi device for FgBackend tests\n");
        return 77;
    }
    testFakeSubmitAndFenceFailures(rhi.get());
    testFakePendingCoalesceAndComplete(rhi.get());
    testFakeReleasePaths(rhi.get());
    testRealGpuIdleResize(rhi.get());
    std::printf("ISSUE271_R3_FG_SUMMARY checks=%d failures=%d\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
