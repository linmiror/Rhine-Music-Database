// Issue #271 回饋修復 R2：VulkanPresenter 的有界 GPU 空閒探針、held 延後重建與
// present fallback 回歸檢查。測試以注入的 Vulkan 回呼直接驅動真實產品狀態機，
// 不改任何產品程式碼；#include 產品 cpp 是為了存取匿名 namespace 的探針輔助，
// 以及 private 成員的 friend-injection 測試接縫。
#include <QCoreApplication>
#include <QDebug>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <type_traits>

#include "../src/fg/VulkanPresenter.cpp"

namespace {

int gChecks = 0;
int gFailures = 0;
QStringList gWarnings;
QtMessageHandler gPreviousHandler = nullptr;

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

int warningCountContaining(const QString &needle)
{
    int count = 0;
    for (const QString &warning : gWarnings) {
        if (warning.contains(needle))
            ++count;
    }
    return count;
}

void messageHandler(QtMsgType type, const QMessageLogContext &context, const QString &message)
{
    Q_UNUSED(context);
    if (type == QtWarningMsg) {
        gWarnings.append(message);
        return;
    }
    if (type == QtCriticalMsg || type == QtFatalMsg)
        std::fprintf(stderr, "QT(%d): %s\n", int(type), message.toUtf8().constData());
}

template <typename T>
T vkHandle(quintptr value)
{
    if constexpr (std::is_pointer_v<T>)
        return reinterpret_cast<T>(value);
    else
        return static_cast<T>(value);
}

struct FakeVk
{
    quintptr nextHandle = 0x1000;
    int createSwapchainCalls = 0;
    int destroySwapchainCalls = 0;
    int getSwapchainImagesCalls = 0;
    int createImageViewCalls = 0;
    int destroyImageViewCalls = 0;
    int createSemaphoreCalls = 0;
    int destroySemaphoreCalls = 0;
    int createFenceCalls = 0;
    int destroyFenceCalls = 0;
    int queueSubmitCalls = 0;
    int getFenceStatusCalls = 0;
    int waitFenceCalls = 0;
    int resetFencesCalls = 0;
    int acquireNextImageCalls = 0;
    int queuePresentCalls = 0;
    int surfaceCapabilitiesCalls = 0;

    VkResult createSwapchainResult = VK_SUCCESS;
    VkResult queueSubmitResult = VK_SUCCESS;
    VkResult getStatusResult = VK_SUCCESS;
    VkResult waitResult = VK_SUCCESS;
    VkResult resetResult = VK_SUCCESS;
    VkResult createFenceResult = VK_SUCCESS;
    VkResult acquireResult = VK_SUCCESS;
    VkResult queuePresentResult = VK_SUCCESS;
    VkResult createImageResult = VK_SUCCESS;
    VkResult createSemaphoreResult = VK_SUCCESS;
    VkResult surfaceCapabilitiesResult = VK_SUCCESS;

    std::deque<VkResult> queueSubmitResults;
    std::deque<VkResult> getStatusResults;
    std::deque<VkResult> waitResults;
    std::deque<VkResult> resetResults;
    std::deque<VkResult> createFenceResults;
    std::deque<VkResult> createSwapchainResults;

    quint32 acquireIndex = 0;
    quint32 swapchainImages = 3;

    VkSwapchainKHR lastOldSwapchain = VK_NULL_HANDLE;
    VkSwapchainKHR lastCreatedSwapchain = VK_NULL_HANDLE;
    VkSwapchainKHR lastDestroyedSwapchain = VK_NULL_HANDLE;
    VkExtent2D lastCreateExtent{};
    quint32 lastMinImageCount = 0;

    VkFence lastSubmitFence = VK_NULL_HANDLE;
    quint32 lastSubmitCount = 0;
    quint32 lastSubmitWaitSemaphores = 0;
    quint32 lastSubmitSignalSemaphores = 0;
    VkFence lastCreatedFence = VK_NULL_HANDLE;
    VkFence lastDestroyedFence = VK_NULL_HANDLE;
    VkFence lastWaitFence = VK_NULL_HANDLE;
    VkFence lastResetFence = VK_NULL_HANDLE;
    quint64 lastWaitTimeout = 0;
    quint32 lastWaitCount = 0;

    quint64 lastAcquireTimeout = 0;
    VkSemaphore lastAcquireSemaphore = VK_NULL_HANDLE;
    VkFence lastAcquireFence = VK_NULL_HANDLE;

    quint32 lastPresentWaitSemaphoreCount = 0;
    VkSemaphore lastPresentWaitSemaphore = VK_NULL_HANDLE;
    VkSwapchainKHR lastPresentSwapchain = VK_NULL_HANDLE;
    quint32 lastPresentImageIndex = 0;

    template <typename T>
    T alloc()
    {
        const quintptr value = nextHandle;
        nextHandle += 0x10;
        return vkHandle<T>(value);
    }

    static VkResult take(std::deque<VkResult> &queue, VkResult fallback)
    {
        if (queue.empty())
            return fallback;
        const VkResult result = queue.front();
        queue.pop_front();
        return result;
    }
};

FakeVk *gFake = nullptr;

struct FakeScope
{
    explicit FakeScope(FakeVk *fake) { gFake = fake; }
    ~FakeScope() { gFake = nullptr; }
};

static VKAPI_ATTR VkResult VKAPI_CALL fakeCreateSwapchainKHR(
    VkDevice, const VkSwapchainCreateInfoKHR *info, const VkAllocationCallbacks *, VkSwapchainKHR *out)
{
    if (!gFake)
        return VK_ERROR_INITIALIZATION_FAILED;
    FakeVk &f = *gFake;
    ++f.createSwapchainCalls;
    if (info) {
        f.lastOldSwapchain = info->oldSwapchain;
        f.lastCreateExtent = info->imageExtent;
        f.lastMinImageCount = info->minImageCount;
    }
    const VkResult result = FakeVk::take(f.createSwapchainResults, f.createSwapchainResult);
    if (result == VK_SUCCESS && out) {
        *out = f.alloc<VkSwapchainKHR>();
        f.lastCreatedSwapchain = *out;
    }
    return result;
}

static VKAPI_ATTR void VKAPI_CALL fakeDestroySwapchainKHR(
    VkDevice, VkSwapchainKHR swapchain, const VkAllocationCallbacks *)
{
    if (!gFake)
        return;
    ++gFake->destroySwapchainCalls;
    gFake->lastDestroyedSwapchain = swapchain;
}

static VKAPI_ATTR VkResult VKAPI_CALL fakeGetSwapchainImagesKHR(
    VkDevice, VkSwapchainKHR, uint32_t *count, VkImage *images)
{
    if (!gFake || !count)
        return VK_ERROR_INITIALIZATION_FAILED;
    FakeVk &f = *gFake;
    ++f.getSwapchainImagesCalls;
    if (!images) {
        *count = f.swapchainImages;
        return VK_SUCCESS;
    }
    const uint32_t n = std::min(*count, f.swapchainImages);
    for (uint32_t i = 0; i < n; ++i)
        images[i] = f.alloc<VkImage>();
    *count = n;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL fakeQueueSubmit(
    VkQueue, uint32_t submitCount, const VkSubmitInfo *submits, VkFence fence)
{
    if (!gFake)
        return VK_ERROR_INITIALIZATION_FAILED;
    FakeVk &f = *gFake;
    ++f.queueSubmitCalls;
    f.lastSubmitFence = fence;
    f.lastSubmitCount = submitCount;
    f.lastSubmitWaitSemaphores = 0;
    f.lastSubmitSignalSemaphores = 0;
    if (submits && submitCount > 0) {
        f.lastSubmitWaitSemaphores = submits[0].waitSemaphoreCount;
        f.lastSubmitSignalSemaphores = submits[0].signalSemaphoreCount;
    }
    return FakeVk::take(f.queueSubmitResults, f.queueSubmitResult);
}

static VKAPI_ATTR VkResult VKAPI_CALL fakeGetFenceStatus(VkDevice, VkFence)
{
    if (!gFake)
        return VK_ERROR_INITIALIZATION_FAILED;
    FakeVk &f = *gFake;
    ++f.getFenceStatusCalls;
    return FakeVk::take(f.getStatusResults, f.getStatusResult);
}

static VKAPI_ATTR VkResult VKAPI_CALL fakeWaitForFences(
    VkDevice, uint32_t count, const VkFence *fences, VkBool32, uint64_t timeout)
{
    if (!gFake)
        return VK_ERROR_INITIALIZATION_FAILED;
    FakeVk &f = *gFake;
    ++f.waitFenceCalls;
    f.lastWaitCount = count;
    f.lastWaitFence = (fences && count > 0) ? fences[0] : VK_NULL_HANDLE;
    f.lastWaitTimeout = timeout;
    return FakeVk::take(f.waitResults, f.waitResult);
}

static VKAPI_ATTR VkResult VKAPI_CALL fakeResetFences(VkDevice, uint32_t count, const VkFence *fences)
{
    if (!gFake)
        return VK_ERROR_INITIALIZATION_FAILED;
    FakeVk &f = *gFake;
    ++f.resetFencesCalls;
    f.lastResetFence = (fences && count > 0) ? fences[0] : VK_NULL_HANDLE;
    return FakeVk::take(f.resetResults, f.resetResult);
}

static VKAPI_ATTR VkResult VKAPI_CALL fakeCreateFence(
    VkDevice, const VkFenceCreateInfo *, const VkAllocationCallbacks *, VkFence *out)
{
    if (!gFake || !out)
        return VK_ERROR_INITIALIZATION_FAILED;
    FakeVk &f = *gFake;
    ++f.createFenceCalls;
    const VkResult result = FakeVk::take(f.createFenceResults, f.createFenceResult);
    if (result == VK_SUCCESS) {
        *out = f.alloc<VkFence>();
        f.lastCreatedFence = *out;
    } else {
        *out = VK_NULL_HANDLE;
    }
    return result;
}

static VKAPI_ATTR void VKAPI_CALL fakeDestroyFence(
    VkDevice, VkFence fence, const VkAllocationCallbacks *)
{
    if (!gFake)
        return;
    ++gFake->destroyFenceCalls;
    gFake->lastDestroyedFence = fence;
}

static VKAPI_ATTR VkResult VKAPI_CALL fakeAcquireNextImageKHR(
    VkDevice, VkSwapchainKHR, uint64_t timeout, VkSemaphore semaphore, VkFence fence,
    uint32_t *index)
{
    if (!gFake)
        return VK_ERROR_INITIALIZATION_FAILED;
    FakeVk &f = *gFake;
    ++f.acquireNextImageCalls;
    f.lastAcquireTimeout = timeout;
    f.lastAcquireSemaphore = semaphore;
    f.lastAcquireFence = fence;
    const VkResult result = f.acquireResult;
    if (index && (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR))
        *index = f.acquireIndex;
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL fakeQueuePresentKHR(
    VkQueue, const VkPresentInfoKHR *info)
{
    if (!gFake)
        return VK_ERROR_INITIALIZATION_FAILED;
    FakeVk &f = *gFake;
    ++f.queuePresentCalls;
    if (info) {
        f.lastPresentWaitSemaphoreCount = info->waitSemaphoreCount;
        f.lastPresentWaitSemaphore = (info->pWaitSemaphores && info->waitSemaphoreCount > 0)
            ? info->pWaitSemaphores[0] : VK_NULL_HANDLE;
        f.lastPresentSwapchain = (info->pSwapchains && info->swapchainCount > 0)
            ? info->pSwapchains[0] : VK_NULL_HANDLE;
        f.lastPresentImageIndex = (info->pImageIndices && info->swapchainCount > 0)
            ? info->pImageIndices[0] : 0;
    }
    return f.queuePresentResult;
}

static VKAPI_ATTR VkResult VKAPI_CALL fakeCreateSemaphore(
    VkDevice, const VkSemaphoreCreateInfo *, const VkAllocationCallbacks *, VkSemaphore *out)
{
    if (!gFake || !out)
        return VK_ERROR_INITIALIZATION_FAILED;
    FakeVk &f = *gFake;
    ++f.createSemaphoreCalls;
    if (f.createSemaphoreResult != VK_SUCCESS)
        return f.createSemaphoreResult;
    *out = f.alloc<VkSemaphore>();
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL fakeDestroySemaphore(
    VkDevice, VkSemaphore, const VkAllocationCallbacks *)
{
    if (gFake)
        ++gFake->destroySemaphoreCalls;
}

static VKAPI_ATTR VkResult VKAPI_CALL fakeCreateImageView(
    VkDevice, const VkImageViewCreateInfo *, const VkAllocationCallbacks *, VkImageView *out)
{
    if (!gFake || !out)
        return VK_ERROR_INITIALIZATION_FAILED;
    FakeVk &f = *gFake;
    ++f.createImageViewCalls;
    if (f.createImageResult != VK_SUCCESS)
        return f.createImageResult;
    *out = f.alloc<VkImageView>();
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL fakeDestroyImageView(
    VkDevice, VkImageView, const VkAllocationCallbacks *)
{
    if (gFake)
        ++gFake->destroyImageViewCalls;
}

static VKAPI_ATTR VkResult VKAPI_CALL fakeGetSurfaceCapabilities(
    VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR *caps)
{
    if (!gFake || !caps)
        return VK_ERROR_INITIALIZATION_FAILED;
    FakeVk &f = *gFake;
    ++f.surfaceCapabilitiesCalls;
    if (f.surfaceCapabilitiesResult != VK_SUCCESS)
        return f.surfaceCapabilitiesResult;
    std::memset(caps, 0, sizeof(*caps));
    caps->minImageCount = 2;
    caps->maxImageCount = 0;
    caps->currentExtent.width = UINT32_MAX;
    caps->currentExtent.height = UINT32_MAX;
    caps->minImageExtent = {1, 1};
    caps->maxImageExtent = {16384, 16384};
    caps->supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    caps->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    caps->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    return VK_SUCCESS;
}

void bindFake(VulkanPresenter::Private *d, FakeVk *fake)
{
    gFake = fake;
    d->createSwapchain = &fakeCreateSwapchainKHR;
    d->destroySwapchain = &fakeDestroySwapchainKHR;
    d->getSwapchainImages = &fakeGetSwapchainImagesKHR;
    d->queueSubmit = &fakeQueueSubmit;
    d->getFenceStatus = &fakeGetFenceStatus;
    d->waitForFences = &fakeWaitForFences;
    d->resetFences = &fakeResetFences;
    d->createFence = &fakeCreateFence;
    d->destroyFence = &fakeDestroyFence;
    d->acquireNextImage = &fakeAcquireNextImageKHR;
    d->queuePresent = &fakeQueuePresentKHR;
    d->createSemaphore = &fakeCreateSemaphore;
    d->destroySemaphore = &fakeDestroySemaphore;
    d->createImageView = &fakeCreateImageView;
    d->destroyImageView = &fakeDestroyImageView;
    d->getSurfaceCapabilities = &fakeGetSurfaceCapabilities;
}

template <typename Tag, typename Tag::type M>
struct Steal
{
    friend typename Tag::type probe(Tag) { return M; }
};

struct PresenterPrivateTag
{
    using type = std::unique_ptr<VulkanPresenter::Private> VulkanPresenter::*;
    friend type probe(PresenterPrivateTag);
};

template struct Steal<PresenterPrivateTag, &VulkanPresenter::d>;

VulkanPresenter::Private *privateOf(VulkanPresenter *presenter)
{
    auto &holder = (*presenter).*probe(PresenterPrivateTag{});
    return holder.get();
}

void seedReady(VulkanPresenter::Private *d, FakeVk *fake, QSize extent = QSize(800, 600),
               bool held = false)
{
    bindFake(d, fake);
    d->rhi = nullptr;
    d->instance = fake->alloc<VkInstance>();
    d->physicalDevice = fake->alloc<VkPhysicalDevice>();
    d->device = fake->alloc<VkDevice>();
    d->queue = fake->alloc<VkQueue>();
    d->surface = fake->alloc<VkSurfaceKHR>();
    d->swapchain = fake->alloc<VkSwapchainKHR>();
    d->format = VK_FORMAT_B8G8R8A8_UNORM;
    d->colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    d->presentMode = VK_PRESENT_MODE_FIFO_KHR;
    d->extent = extent;
    d->ready = true;
    d->usable = true;
    d->images = {fake->alloc<VkImage>(), fake->alloc<VkImage>(), fake->alloc<VkImage>()};
    d->views = {fake->alloc<VkImageView>(), fake->alloc<VkImageView>(), fake->alloc<VkImageView>()};
    d->renderDone = {fake->alloc<VkSemaphore>(), fake->alloc<VkSemaphore>(), fake->alloc<VkSemaphore>()};
    d->lastPresentNs.assign(3, 0);
    d->acquireState = RhineVulkanAcquire::State{};
    d->acquireState.fence = fake->alloc<VkFence>();
    d->acquireState.held = held;
    if (held) {
        d->acquireState.heldImageIndex = 1;
        d->acquireState.heldSinceNs = monotonicNs() - 5'000'000ull;
    }
    d->swapchainGeneration = 7;
}

void testProbeLifecycle()
{
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        check(!submitGpuIdleProbe(d), "probe without Vulkan handles/functions must fail");
        checkStr(d->error.contains("缺少必要的函数或队列"), "missing probe functions error", d->error);
    }
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake);
        gWarnings.clear();
        check(submitGpuIdleProbe(d), "initial probe submits");
        check(d->idleFence != VK_NULL_HANDLE, "initial probe creates idle fence");
        check(d->idleProbePending && !d->gpuIdleConfirmed, "initial probe pending/unconfirmed");
        check(fake.queueSubmitCalls == 1 && fake.lastSubmitFence == d->idleFence, "probe submits empty batch with idle fence");
        check(fake.lastSubmitCount == 1 && fake.lastSubmitWaitSemaphores == 0 && fake.lastSubmitSignalSemaphores == 0,
              "probe VkSubmitInfo is an empty submission");
        check(d->gpuIdleWaitCount == 1 && d->gpuSubmissions == 0 && d->idleProbeSubmission == 0,
              "probe accounting initialized");
        check(submitGpuIdleProbe(d), "pending probe submit is idempotent");
        check(fake.queueSubmitCalls == 1 && d->gpuIdleWaitCount == 1, "pending probe does not resubmit");

        fake.getStatusResult = VK_NOT_READY;
        const int waitBefore = fake.waitFenceCalls;
        check(!pollGpuIdle(d, 0), "nonblocking poll of unsignaled probe reports not ready");
        check(d->error.isEmpty(), "nonblocking pending probe has no error");
        check(fake.waitFenceCalls == waitBefore, "zero timeout poll does not call waitForFences");
        check(d->idleProbePending && !d->gpuIdleConfirmed, "pending probe remains after zero timeout");

        fake.waitResults.push_back(VK_TIMEOUT);
        check(!pollGpuIdle(d, kGpuIdleFirstWaitNs), "bounded wait timeout reports GPU not idle");
        check(d->error.isEmpty(), "bounded wait timeout has no error");
        check(fake.waitFenceCalls == waitBefore + 1 && fake.lastWaitTimeout == kGpuIdleFirstWaitNs,
              "bounded wait uses 20ms timeout");
        check(fake.lastWaitFence == d->idleFence && d->idleProbePending,
              "bounded wait reuses pending probe fence");
        check(fake.resetFencesCalls == 0, "timed-out probe is not reset");

        fake.waitResult = VK_SUCCESS;
        check(pollGpuIdle(d, kGpuIdleFirstWaitNs), "bounded wait success confirms GPU idle");
        check(!d->idleProbePending && d->gpuIdleConfirmed, "successful wait retires probe and confirms idle");
        check(fake.resetFencesCalls == 1 && fake.lastResetFence == d->idleFence,
              "confirmed probe resets idle fence");
        check(d->gpuIdleWaitCount == 1, "polling does not submit another probe");

        noteGpuWorkSubmitted(d);
        check(d->gpuSubmissions == 1 && !d->gpuIdleConfirmed, "new GPU work invalidates idle confirmation");
        fake.getStatusResult = VK_SUCCESS;
        check(pollGpuIdle(d, 0), "fresh probe after new work completes");
        check(fake.queueSubmitCalls == 2 && d->gpuIdleWaitCount == 2 && d->idleProbeSubmission == 1,
              "fresh probe is submitted with current GPU work count");
        check(d->gpuIdleConfirmed && !d->idleProbePending, "fresh probe confirms idle after all current work");

        noteGpuWorkSubmitted(d);
        check(submitGpuIdleProbe(d), "probe for stale-signal case submits");
        noteGpuWorkSubmitted(d);
        check(d->gpuSubmissions == 3 && d->idleProbePending && !d->gpuIdleConfirmed,
              "work queued after probe marks confirmation unconfirmed");
        const int submitsBeforeLate = fake.queueSubmitCalls;
        check(!pollGpuIdle(d, 0), "late signal is collected but does not report GPU idle");
        check(!d->gpuIdleConfirmed && !d->idleProbePending, "late signal of older probe must not confirm newer work");
        check(fake.queueSubmitCalls == submitsBeforeLate, "collecting pending probe reuses its submission");
        check(pollGpuIdle(d, 0), "new probe after stale confirmation succeeds");
        check(d->gpuIdleConfirmed && fake.queueSubmitCalls == submitsBeforeLate + 1,
              "new probe confirms idle and counts a new probe");

        noteGpuWorkSubmitted(d);
        fake.getStatusResult = VK_ERROR_DEVICE_LOST;
        check(!pollGpuIdle(d, 0), "getFenceStatus error fails probe");
        checkStr(d->error.contains("查询 GPU 空闲 fence 失败"), "getFenceStatus error text", d->error);
        check(d->idleProbePending, "errored pending probe stays pending for retry");
        fake.getStatusResult = VK_SUCCESS;
        check(pollGpuIdle(d, 0), "probe recovers after status error");
        check(d->gpuIdleConfirmed && d->idleProbeSubmission == d->gpuSubmissions,
              "recovered probe confirms idle");

        noteGpuWorkSubmitted(d);
        fake.getStatusResult = VK_NOT_READY;
        fake.waitResult = VK_ERROR_DEVICE_LOST;
        check(!pollGpuIdle(d, kGpuIdleFirstWaitNs), "waitForFences error fails probe");
        checkStr(d->error.contains("等待 GPU 空闲 fence 失败"), "waitForFences error text", d->error);
        fake.waitResult = VK_SUCCESS;
        check(pollGpuIdle(d, kGpuIdleFirstWaitNs), "probe recovers after wait error");
        check(d->gpuIdleConfirmed, "recovered wait confirms idle");

        noteGpuWorkSubmitted(d);
        fake.getStatusResult = VK_SUCCESS;
        fake.resetResult = VK_ERROR_DEVICE_LOST;
        check(!pollGpuIdle(d, 0), "resetFences error fails probe");
        checkStr(d->error.contains("重置 GPU 空闲 fence 失败"), "resetFences error text", d->error);
        check(d->idleProbePending && !d->gpuIdleConfirmed, "reset failure leaves probe pending/unconfirmed");
        fake.resetResult = VK_SUCCESS;
        check(pollGpuIdle(d, 0), "probe recovers after reset error");
        check(d->gpuIdleConfirmed && !d->idleProbePending, "recovered reset confirms idle");

        noteGpuWorkSubmitted(d);
        fake.queueSubmitResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        const int waitsBeforeQueueFail = d->gpuIdleWaitCount;
        check(!pollGpuIdle(d, 0), "queueSubmit error fails probe");
        checkStr(d->error.contains("提交 GPU 空闲探针失败"), "queueSubmit error text", d->error);
        check(!d->idleProbePending && d->gpuIdleWaitCount == waitsBeforeQueueFail,
              "failed probe submission is not counted as a wait");
        fake.queueSubmitResult = VK_SUCCESS;
        check(pollGpuIdle(d, 0), "probe recovers after queueSubmit error");
        check(d->gpuIdleWaitCount == waitsBeforeQueueFail + 1, "retry counts a new probe submission");
    }
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake);
        d->idleFence = VK_NULL_HANDLE;
        fake.createFenceResult = VK_ERROR_OUT_OF_HOST_MEMORY;
        check(!pollGpuIdle(d, 0), "createFence error fails probe");
        checkStr(d->error.contains("创建 GPU 空闲 fence 失败"), "createFence error text", d->error);
        check(d->idleFence == VK_NULL_HANDLE && !d->idleProbePending, "failed idle fence creation leaves no fence");
        fake.createFenceResult = VK_SUCCESS;
        check(pollGpuIdle(d, 0), "probe recovers after createFence error");
        check(d->idleFence != VK_NULL_HANDLE && d->gpuIdleConfirmed, "recovered fence confirms idle");
    }
}

void testHeldResizeCoalescing()
{
    FakeVk fake;
    FakeScope scope(&fake);
    VulkanPresenter presenter;
    auto *d = privateOf(&presenter);
    seedReady(d, &fake, QSize(800, 600), true);
    const VkSwapchainKHR oldSwapchain = d->swapchain;
    const VkFence oldFence = d->acquireState.fence;
    const int oldGeneration = d->swapchainGeneration;
    gWarnings.clear();

    check(presenter.resize(QSize(1024, 700), false), "held resize returns true by deferring");
    check(d->pendingRecreate && d->pendingRecreateExtent == QSize(1024, 700),
          "held resize records requested extent");
    check(d->extent == QSize(800, 600) && d->swapchain == oldSwapchain
              && d->acquireState.held && d->acquireState.fence == oldFence
              && d->usable && d->swapchainGeneration == oldGeneration,
          "held resize leaves old swapchain/fence/usable/generation untouched");
    check(fake.createSwapchainCalls == 0 && fake.destroySwapchainCalls == 0
              && fake.destroyImageViewCalls == 0 && fake.destroySemaphoreCalls == 0
              && fake.destroyFenceCalls == 0 && fake.queueSubmitCalls == 0 && fake.waitFenceCalls == 0,
          "held resize performs no rebuild/destroy/probe calls");

    const struct { QSize size; bool force; } cases[] = {
        {QSize(1280, 720), true}, {QSize(800, 600), false}, {QSize(1024, 768), false}};
    for (const auto &c : cases) {
        check(presenter.resize(c.size, c.force), "held resize keeps returning true");
        check(d->pendingRecreate && d->pendingRecreateExtent == c.size,
              "held resize coalesces latest extent");
        check(d->extent == QSize(800, 600) && d->swapchain == oldSwapchain
                  && d->acquireState.fence == oldFence && d->swapchainGeneration == oldGeneration,
              "coalesced held resize does not rebuild old swapchain");
    }
    check(fake.createSwapchainCalls == 0 && fake.destroySwapchainCalls == 0
              && fake.queueSubmitCalls == 0 && fake.waitFenceCalls == 0,
          "coalesced held resizes stay nonblocking and untouched");
    check(gWarnings.isEmpty(), "held resize deferral emits no warning");
}

void testCompletePendingRecreateSuccess()
{
    FakeVk fake;
    FakeScope scope(&fake);
    VulkanPresenter presenter;
    auto *d = privateOf(&presenter);
    seedReady(d, &fake, QSize(800, 600), true);
    const VkSwapchainKHR oldSwapchain = d->swapchain;
    const VkFence oldFence = d->acquireState.fence;
    check(presenter.resize(QSize(1024, 768), false), "held resize schedules pending");
    d->acquireState.held = false; // 模擬 Machine 已確認 held 圖像歸還。

    fake.getStatusResult = VK_SUCCESS;
    fake.resetResult = VK_SUCCESS;
    check(completePendingRecreate(d, kGpuIdleFirstWaitNs), "complete pending rebuild succeeds when GPU idle");
    check(d->extent == QSize(1024, 768), "completed rebuild adopts latest extent");
    check(d->swapchain != oldSwapchain && d->swapchain != VK_NULL_HANDLE,
          "completed rebuild creates new swapchain");
    check(d->swapchainGeneration == 8, "completed rebuild increments swapchain generation once");
    check(!d->pendingRecreate && !d->needsRecreate && d->usable && d->rebuiltAfterHeld,
          "completed rebuild clears pending and marks rebuiltAfterHeld");
    checkStr(d->error.isEmpty(), "completed rebuild succeeds without an error notification", d->error);
    check(fake.createSwapchainCalls == 1 && fake.destroySwapchainCalls == 1
              && fake.lastDestroyedSwapchain == oldSwapchain,
          "completed rebuild destroys old swapchain once");
    check(fake.destroyImageViewCalls == 3 && fake.destroySemaphoreCalls == 3,
          "completed rebuild destroys old views and semaphores");
    check(fake.lastOldSwapchain == VK_NULL_HANDLE, "completed rebuild never passes retired/old swapchain");
    check(fake.lastCreateExtent.width == 1024 && fake.lastCreateExtent.height == 768
              && fake.lastMinImageCount == 3,
          "completed rebuild creates latest extent with FIFO image count");
    check(d->acquireState.fence == oldFence, "completed rebuild reuses existing acquire fence");
    check(fake.queueSubmitCalls == 1 && d->gpuIdleWaitCount == 1,
          "completed rebuild performs one idle probe submission");
    check(d->images.size() == 3 && d->views.size() == 3 && d->renderDone.size() == 3,
          "new swapchain has complete image/view/semaphore arrays");

    const int createsBefore = fake.createSwapchainCalls;
    const int submitsBefore = fake.queueSubmitCalls;
    check(!completePendingRecreate(d, 0), "repeated completePendingRecreate is no-op");
    check(fake.createSwapchainCalls == createsBefore && fake.queueSubmitCalls == submitsBefore,
          "no duplicate rebuild/probe after completion");

    check(presenter.resize(QSize(1024, 768), true), "rebuilt force resize acknowledges rebuilt chain");
    check(!d->rebuiltAfterHeld && d->swapchainGeneration == 8
              && fake.createSwapchainCalls == createsBefore && fake.queueSubmitCalls == submitsBefore,
          "acknowledging rebuilt chain does not rebuild again");

    fake.acquireIndex = 2;
    fake.acquireResult = VK_SUCCESS;
    fake.waitResult = VK_SUCCESS;
    fake.resetResult = VK_SUCCESS;
    VulkanPresenter::Frame frame;
    const auto acquire = presenter.acquire(&frame);
    check(acquire == VulkanPresenter::AcquireResult::Ok, "acquire after rebuild succeeds");
    check(frame.imageIndex == 2 && frame.image == d->images[2] && frame.view == d->views[2],
          "acquire after rebuild returns new swapchain image/view");
    check(d->acquiredFramePending && d->lastImageIndex == 2,
          "acquire after rebuild arms acquired-frame state");
    check(fake.acquireNextImageCalls == 1 && fake.lastAcquireFence == oldFence
              && fake.lastAcquireSemaphore == VK_NULL_HANDLE,
          "acquire uses reusable fence-only path");
    check(fake.lastAcquireTimeout == RhineVulkanAcquire::kAcquireTimeoutNs,
          "acquire timeout remains one second");
    check(fake.lastWaitTimeout == RhineVulkanAcquire::kImageFreeWaitNs,
          "image-free wait remains 250ms");
}

void testHeldReturnAcquireTriggersRebuildOnce()
{
    FakeVk fake;
    FakeScope scope(&fake);
    VulkanPresenter presenter;
    auto *d = privateOf(&presenter);
    seedReady(d, &fake, QSize(800, 600), true);
    const VkSwapchainKHR oldSwapchain = d->swapchain;
    const VkFence oldFence = d->acquireState.fence;
    check(presenter.resize(QSize(1024, 768), false), "held resize records pending rebuild");
    fake.waitResults.push_back(VK_SUCCESS); // held acquire fence poll (wait timeout 0).
    fake.getStatusResult = VK_SUCCESS;
    fake.resetResult = VK_SUCCESS;
    gWarnings.clear();

    VulkanPresenter::Frame frame;
    const auto result = presenter.acquire(&frame);
    check(result == VulkanPresenter::AcquireResult::Recovered,
          "held return with pending rebuild returns Recovered");
    check(!d->acquireState.held && d->acquireState.fence == oldFence,
          "held state clears while acquire fence stays reusable");
    check(d->extent == QSize(1024, 768) && d->swapchain != oldSwapchain
              && d->swapchainGeneration == 8,
          "held return rebuilds once at pending latest extent");
    check(!d->pendingRecreate && d->rebuiltAfterHeld && d->usable && d->error.isEmpty(),
          "held return marks rebuilt chain and returns notification via Recovered");
    check(!d->acquiredFramePending, "held return does not arm a frame");
    check(fake.createSwapchainCalls == 1 && fake.destroySwapchainCalls == 1
              && fake.destroyImageViewCalls == 3 && fake.destroySemaphoreCalls == 3
              && fake.lastDestroyedSwapchain == oldSwapchain,
          "held return destroys old chain exactly once");
    check(fake.lastOldSwapchain == VK_NULL_HANDLE, "held-return rebuild uses empty oldSwapchain");
    check(fake.waitFenceCalls == 1 && fake.lastWaitTimeout == 0 && fake.lastWaitFence == oldFence,
          "held acquire polls only with zero timeout");
    check(fake.queueSubmitCalls == 1 && d->gpuIdleWaitCount == 1,
          "held return completes one bounded idle probe");
    check(fake.resetFencesCalls == 2 && fake.lastResetFence == d->idleFence,
          "held fence and idle probe fence are reset");

    check(presenter.resize(QSize(1024, 768), true), "force resize acknowledges held-return rebuild");
    check(!d->rebuiltAfterHeld && fake.createSwapchainCalls == 1 && fake.queueSubmitCalls == 1,
          "acknowledging held-return rebuild does not create another chain");

    fake.acquireResult = VK_SUCCESS;
    fake.acquireIndex = 1;
    fake.waitResult = VK_SUCCESS;
    fake.resetResult = VK_SUCCESS;
    frame = VulkanPresenter::Frame{};
    const auto next = presenter.acquire(&frame);
    check(next == VulkanPresenter::AcquireResult::Ok && frame.imageIndex == 1
              && frame.image == d->images[1] && frame.view == d->views[1],
          "next acquire uses rebuilt swapchain");
    check(fake.acquireNextImageCalls == 1 && fake.createSwapchainCalls == 1,
          "next acquire does not rebuild again");
}

void testHeldReturnProbeTimeoutRetriesBoundedly()
{
    FakeVk fake;
    FakeScope scope(&fake);
    VulkanPresenter presenter;
    auto *d = privateOf(&presenter);
    seedReady(d, &fake, QSize(800, 600), true);
    const VkSwapchainKHR oldSwapchain = d->swapchain;
    check(presenter.resize(QSize(1024, 768), false), "held resize schedules pending");
    fake.waitResults.push_back(VK_SUCCESS); // held acquire fence poll.
    fake.waitResults.push_back(VK_TIMEOUT); // idle probe's bounded wait.
    fake.getStatusResult = VK_NOT_READY;
    fake.resetResult = VK_SUCCESS;

    VulkanPresenter::Frame frame;
    const auto result = presenter.acquire(&frame);
    check(result == VulkanPresenter::AcquireResult::Timeout,
          "held return with probe timeout remains Timeout instead of blocking");
    check(!d->acquireState.held && d->pendingRecreate && d->usable
              && d->extent == QSize(800, 600) && d->swapchain == oldSwapchain
              && !d->rebuiltAfterHeld,
          "held return timeout keeps old chain and pending state");
    check(d->error.isEmpty(), "bounded probe timeout has empty error");
    check(d->idleProbePending && d->gpuIdleWaitCount == 1 && fake.createSwapchainCalls == 0
              && fake.destroySwapchainCalls == 0,
          "timeout keeps pending probe and performs no rebuild");
    check(fake.waitFenceCalls == 2 && fake.lastWaitTimeout == kGpuIdleFirstWaitNs
              && fake.lastWaitFence == d->idleFence,
          "only the first probe wait uses the 20ms bound");

    const int waitBefore = fake.waitFenceCalls;
    const int submitBefore = fake.queueSubmitCalls;
    fake.getStatusResult = VK_SUCCESS;
    fake.resetResult = VK_SUCCESS;
    const auto retry = presenter.acquire(&frame);
    check(retry == VulkanPresenter::AcquireResult::Recovered,
          "next acquire retries pending rebuild without blocking");
    check(fake.waitFenceCalls == waitBefore && fake.queueSubmitCalls == submitBefore,
          "retry reuses pending probe with zero wait and no new submit");
    check(d->extent == QSize(1024, 768) && d->swapchain != oldSwapchain
              && d->swapchainGeneration == 8 && d->usable && d->rebuiltAfterHeld
              && !d->pendingRecreate && d->gpuIdleConfirmed,
          "retry completes one rebuild at latest extent");
    check(fake.createSwapchainCalls == 1 && fake.destroySwapchainCalls == 1,
          "retry rebuilds exactly once");
}

void testPendingResizeBoundedRetry()
{
    FakeVk fake;
    FakeScope scope(&fake);
    VulkanPresenter presenter;
    auto *d = privateOf(&presenter);
    seedReady(d, &fake, QSize(800, 600), false);
    const VkSwapchainKHR oldSwapchain = d->swapchain;
    fake.getStatusResult = VK_NOT_READY;
    fake.waitResult = VK_TIMEOUT;

    check(presenter.resize(QSize(960, 540), false), "GPU-busy resize defers instead of blocking");
    check(d->pendingRecreate && d->pendingRecreateExtent == QSize(960, 540)
              && !d->needsRecreate && d->extent == QSize(800, 600)
              && d->swapchain == oldSwapchain && d->usable && d->error.isEmpty(),
          "GPU-busy resize records pending extent without touching old chain");
    check(d->idleProbePending && d->gpuIdleWaitCount == 1 && fake.createSwapchainCalls == 0
              && fake.destroySwapchainCalls == 0 && fake.queueSubmitCalls == 1,
          "GPU-busy resize performs one bounded probe and no rebuild");
    check(fake.waitFenceCalls == 1 && fake.lastWaitTimeout == kGpuIdleFirstWaitNs,
          "first deferred resize waits at most 20ms");

    const int waitBefore = fake.waitFenceCalls;
    const int submitBefore = fake.queueSubmitCalls;
    check(presenter.resize(QSize(1024, 768), false), "pending resize retry remains nonblocking");
    check(d->pendingRecreate && d->pendingRecreateExtent == QSize(1024, 768)
              && d->extent == QSize(800, 600) && d->swapchain == oldSwapchain
              && d->error.isEmpty(),
          "nonblocking pending retry merges latest extent without rebuild");
    check(fake.waitFenceCalls == waitBefore && fake.queueSubmitCalls == submitBefore
              && d->gpuIdleWaitCount == 1,
          "pending retry uses zero timeout and no new submit");

    fake.getStatusResult = VK_SUCCESS;
    fake.resetResult = VK_SUCCESS;
    check(presenter.resize(QSize(1152, 648), false), "ready pending resize completes");
    check(d->extent == QSize(1152, 648) && d->swapchain != oldSwapchain
              && d->swapchainGeneration == 8 && d->usable && !d->pendingRecreate
              && d->rebuiltAfterHeld,
          "pending resize rebuilds once at merged latest extent");
    check(fake.createSwapchainCalls == 1 && fake.destroySwapchainCalls == 1
              && fake.lastDestroyedSwapchain == oldSwapchain
              && fake.lastOldSwapchain == VK_NULL_HANDLE,
          "pending rebuild destroys old chain and creates empty-oldSwapchain chain");
    check(fake.waitFenceCalls == waitBefore && fake.queueSubmitCalls == submitBefore,
          "ready pending rebuild reuses pending probe without waiting again");
}

void testGenericResizeReadyAndFailureRecovery()
{
    FakeVk fake;
    FakeScope scope(&fake);
    VulkanPresenter presenter;
    auto *d = privateOf(&presenter);
    seedReady(d, &fake, QSize(800, 600), false);
    const VkFence oldFence = d->acquireState.fence;
    const VkSwapchainKHR firstSwapchain = d->swapchain;
    fake.getStatusResult = VK_SUCCESS;
    fake.resetResult = VK_SUCCESS;

    check(presenter.resize(QSize(960, 540), false), "normal resize succeeds when GPU idle");
    check(d->extent == QSize(960, 540) && d->swapchain != firstSwapchain
              && d->swapchainGeneration == 8 && d->usable && !d->pendingRecreate
              && !d->rebuiltAfterHeld && d->error.isEmpty(),
          "normal resize updates extent/generation and clears errors");
    check(fake.createSwapchainCalls == 1 && fake.destroySwapchainCalls == 1
              && fake.lastDestroyedSwapchain == firstSwapchain
              && fake.queueSubmitCalls == 1 && d->gpuIdleWaitCount == 1
              && d->acquireState.fence == oldFence,
          "normal resize probes once and reuses acquire fence");
    check(fake.lastOldSwapchain == firstSwapchain,
          "normal resize hands old swapchain to vkCreateSwapchainKHR");

    const int createBefore = fake.createSwapchainCalls;
    const int submitBefore = fake.queueSubmitCalls;
    check(presenter.resize(QSize(960, 540), false), "same-size non-forced resize is no-op");
    check(fake.createSwapchainCalls == createBefore && fake.queueSubmitCalls == submitBefore
              && d->swapchainGeneration == 8,
          "no-op resize performs no rebuild/probe");

    const VkSwapchainKHR secondSwapchain = d->swapchain;
    check(presenter.resize(QSize(960, 540), true), "forced same-size resize rebuilds once");
    check(d->extent == QSize(960, 540) && d->swapchain != secondSwapchain
              && d->swapchainGeneration == 9 && d->usable,
          "forced same-size resize creates next generation chain");
    check(fake.createSwapchainCalls == createBefore + 1
              && fake.queueSubmitCalls == submitBefore
              && fake.lastOldSwapchain == secondSwapchain,
          "forced same-size rebuild reuses confirmed idle and old-swapchain handoff");

    const int generationBeforeFailure = d->swapchainGeneration;
    const VkSwapchainKHR currentSwapchain = d->swapchain;
    fake.createSwapchainResult = VK_ERROR_OUT_OF_HOST_MEMORY;
    check(!presenter.resize(QSize(800, 600), false), "swapchain creation failure returns false");
    checkStr(d->error.contains("vkCreateSwapchainKHR 失败"), "swapchain creation failure error", d->error);
    check(!d->usable && d->extent == QSize(960, 540)
              && d->swapchainGeneration == generationBeforeFailure,
          "failed swapchain creation marks unusable and restores previous extent");
    check(d->swapchain == currentSwapchain && d->swapchainMayBeRetired,
          "failed oldSwapchain handoff marks old chain retired for cleanup");
    const int destroyBeforeRecovery = fake.destroySwapchainCalls;
    fake.createSwapchainResult = VK_SUCCESS;
    check(presenter.resize(QSize(800, 600), false), "resize recovers after creation failure");
    check(d->usable && d->extent == QSize(800, 600)
              && d->swapchainGeneration == generationBeforeFailure + 1
              && d->swapchain != currentSwapchain && d->error.isEmpty(),
          "recovery rebuild reaches requested extent and usable state");
    check(fake.lastOldSwapchain == VK_NULL_HANDLE
              && fake.lastDestroyedSwapchain == currentSwapchain
              && fake.destroySwapchainCalls == destroyBeforeRecovery + 1,
          "recovery destroys retired chain before creating with empty oldSwapchain");
}

void testPresentFallbackBoundedAndLateSignal()
{
    FakeVk fake;
    FakeScope scope(&fake);
    VulkanPresenter presenter;
    auto *d = privateOf(&presenter);
    seedReady(d, &fake, QSize(800, 600), false);
    fake.getStatusResult = VK_NOT_READY;
    fake.waitResult = VK_TIMEOUT;
    d->acquiredFramePending = true;
    d->lastImageIndex = 0;
    d->paramsInstalled = false;
    const VulkanPresenter::Frame frame{0, d->images[0], d->views[0]};
    gWarnings.clear();

    bool needsRecreate = true;
    check(!presenter.present(frame, &needsRecreate), "fallback present times out instead of presenting");
    check(!needsRecreate, "fallback timeout does not request wrapper recreate immediately");
    check(d->needsRecreate && !d->acquiredFramePending && !d->paramsInstalled,
          "fallback timeout marks needsRecreate and consumes acquired frame");
    checkStr(d->error.contains("GPU 未在有界等待内完成，取消本帧呈现"), "fallback timeout error", d->error);
    check(fake.queuePresentCalls == 0, "fallback timeout never calls queuePresent");
    check(fake.queueSubmitCalls == 1 && fake.waitFenceCalls == 1
              && fake.lastWaitTimeout == kGpuIdleFirstWaitNs
              && d->idleProbePending && d->gpuIdleWaitCount == 1,
          "fallback timeout uses one 20ms bounded idle probe");
    check(warningCountContaining(QStringLiteral("本帧未注入提交参数")) == 1,
          "missing submit params warning emitted once");

    d->acquiredFramePending = true;
    d->lastImageIndex = 0;
    const int waitsBefore = fake.waitFenceCalls;
    const int submitsBefore = fake.queueSubmitCalls;
    check(!presenter.present(frame, nullptr), "second pending fallback still times out");
    check(fake.queuePresentCalls == 0 && fake.queueSubmitCalls == submitsBefore
              && fake.waitFenceCalls == waitsBefore && d->gpuIdleWaitCount == 1,
          "pending fallback reuses probe nonblockingly with no new submit/wait");
    check(warningCountContaining(QStringLiteral("本帧未注入提交参数")) == 1,
          "missing submit params warning is not repeated");

    fake.getStatusResult = VK_SUCCESS;
    fake.resetResult = VK_SUCCESS;
    d->acquiredFramePending = true;
    d->lastImageIndex = 0;
    check(presenter.present(frame, nullptr),
          "fallback late signal completes in bounded nonblocking poll");
    check(fake.queuePresentCalls == 1
              && fake.lastPresentWaitSemaphoreCount == 0
              && fake.lastPresentWaitSemaphore == VK_NULL_HANDLE
              && fake.lastPresentSwapchain == d->swapchain
              && fake.lastPresentImageIndex == 0,
          "late-signal present submits with no wait semaphore");
    check(fake.queueSubmitCalls == submitsBefore && fake.waitFenceCalls == waitsBefore
              && !d->idleProbePending && !d->gpuIdleConfirmed,
          "late-signal poll reuses pending probe without waiting/submitting");
    check(!d->acquiredFramePending && !d->paramsInstalled && d->error.isEmpty()
              && d->gpuSubmissions == 1 && !d->gpuIdleConfirmed,
          "successful fallback present records new GPU work and consumes frame");
    check(warningCountContaining(QStringLiteral("本帧未注入提交参数")) == 1,
          "late-signal present does not repeat missing-params warning");
}

void testPresentErrorPathsAndValidation()
{
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake);
        d->acquiredFramePending = true;
        d->lastImageIndex = 0;
        fake.getStatusResult = VK_ERROR_DEVICE_LOST;
        const VulkanPresenter::Frame frame{0, d->images[0], d->views[0]};
        gWarnings.clear();
        check(!presenter.present(frame, nullptr), "idle probe status error cancels fallback present");
        check(fake.queuePresentCalls == 0 && d->needsRecreate
                  && d->error.contains("查询 GPU 空闲 fence 失败"),
              "status error propagates through present without queuePresent");
    }
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake);
        d->acquiredFramePending = true;
        d->lastImageIndex = 0;
        fake.getStatusResult = VK_SUCCESS;
        fake.resetResult = VK_ERROR_DEVICE_LOST;
        const VulkanPresenter::Frame frame{0, d->images[0], d->views[0]};
        gWarnings.clear();
        check(!presenter.present(frame, nullptr), "idle probe reset error cancels fallback present");
        check(fake.queuePresentCalls == 0 && d->needsRecreate
                  && d->error.contains("重置 GPU 空闲 fence 失败"),
              "reset error propagates through present without queuePresent");
    }
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake);
        d->acquiredFramePending = true;
        d->lastImageIndex = 0;
        d->paramsInstalled = true;
        fake.queuePresentResult = VK_ERROR_OUT_OF_DATE_KHR;
        const VulkanPresenter::Frame frame{0, d->images[0], d->views[0]};
        bool needsRecreate = false;
        gWarnings.clear();
        check(!presenter.present(frame, &needsRecreate), "OutOfDate presentation fails");
        check(needsRecreate && d->needsRecreate && !d->paramsInstalled
                  && !d->acquiredFramePending && d->error.isEmpty(),
              "OutOfDate presentation requests swapchain recreate");
        check(fake.queuePresentCalls == 1 && fake.lastPresentWaitSemaphoreCount == 1
                  && fake.lastPresentWaitSemaphore == d->renderDone[0]
                  && fake.queueSubmitCalls == 0,
              "OutOfDate path does not idle-probe and waits renderDone semaphore");
    }
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake);
        d->acquiredFramePending = true;
        d->lastImageIndex = 0;
        d->paramsInstalled = true;
        fake.queuePresentResult = VK_SUBOPTIMAL_KHR;
        const VulkanPresenter::Frame frame{0, d->images[0], d->views[0]};
        gWarnings.clear();
        check(presenter.present(frame, nullptr), "Suboptimal presentation still succeeds");
        check(!d->needsRecreate && !d->acquiredFramePending && fake.queuePresentCalls == 1,
              "Suboptimal presentation consumes frame without immediate recreate");
        check(warningCountContaining(QStringLiteral("交换链 suboptimal")) == 1,
              "suboptimal warning emitted once");
        d->acquiredFramePending = true;
        d->lastImageIndex = 0;
        d->paramsInstalled = true;
        check(presenter.present(frame, nullptr), "second suboptimal presentation succeeds");
        check(warningCountContaining(QStringLiteral("交换链 suboptimal")) == 1,
              "suboptimal warning remains once per presenter");
    }
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake);
        d->acquiredFramePending = true;
        d->lastImageIndex = 0;
        d->paramsInstalled = true;
        fake.queuePresentResult = VK_ERROR_DEVICE_LOST;
        const VulkanPresenter::Frame frame{0, d->images[0], d->views[0]};
        gWarnings.clear();
        check(!presenter.present(frame, nullptr), "queuePresent error fails");
        checkStr(d->error.contains("vkQueuePresentKHR 失败"), "queuePresent error text", d->error);
        check(!d->paramsInstalled && !d->acquiredFramePending && fake.queuePresentCalls == 1,
              "queuePresent error consumes frame and clears paramsInstalled");
    }
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake);
        const VulkanPresenter::Frame frame{0, d->images[0], d->views[0]};
        bool needsRecreate = true;
        check(!presenter.present(frame, &needsRecreate),
              "present without acquired frame fails validation");
        check(!needsRecreate && !d->needsRecreate
                  && d->error.contains("呈现的帧不是本次成功 acquire")
                  && fake.queuePresentCalls == 0,
              "present without acquired frame rejects before any GPU wait/present");
        const auto acq = presenter.acquire(nullptr);
        check(acq == VulkanPresenter::AcquireResult::Error,
              "acquire with null output returns Error");
    }
}

void testInstallSubmitParamsValidationAndForceSync()
{
    FakeVk fake;
    FakeScope scope(&fake);
    VulkanPresenter presenter;
    auto *d = privateOf(&presenter);
    seedReady(d, &fake);
    QRhi *dummyRhi = reinterpret_cast<QRhi *>(quintptr(0x1234));
    const VulkanPresenter::Frame frame0{0, d->images[0], d->views[0]};

    d->ready = false;
    check(!presenter.installSubmitParams(dummyRhi, frame0),
          "install params rejects unready presenter");
    check(d->error.contains("注入提交参数前没有可用的交换链"),
          "unready install error text");
    d->ready = true;
    check(!presenter.installSubmitParams(nullptr, frame0),
          "install params rejects null QRhi");
    check(d->error.contains("注入提交参数前没有可用的交换链"),
          "null QRhi install error text");

    d->paramsInstalled = true;
    d->error.clear();
    check(!presenter.installSubmitParams(dummyRhi, frame0),
          "install params rejects duplicate unconsumed params");
    check(d->error.contains("提交参数尚未被 present 消费") && d->paramsInstalled,
          "duplicate install error text and params stay installed");
    d->paramsInstalled = false;

    d->acquiredFramePending = false;
    d->error.clear();
    check(!presenter.installSubmitParams(dummyRhi, frame0),
          "install params requires acquired frame");
    check(d->error.contains("不匹配或已被消费"), "no acquired frame install error text");
    d->acquiredFramePending = true;
    d->lastImageIndex = 0;
    d->error.clear();
    const VulkanPresenter::Frame frame1{1, d->images[1], d->views[1]};
    check(!presenter.installSubmitParams(dummyRhi, frame1),
          "install params rejects mismatched frame index");
    check(d->error.contains("不匹配或已被消费"), "mismatched frame install error text");

    d->renderDone.clear();
    d->error.clear();
    check(!presenter.installSubmitParams(dummyRhi, frame0),
          "install params rejects missing renderDone semaphore");
    check(d->error.contains("renderDone 索引越界"), "renderDone bounds install error text");
    d->renderDone = {fake.alloc<VkSemaphore>(), fake.alloc<VkSemaphore>(), fake.alloc<VkSemaphore>()};

    d->forceIdleSync = true;
    const quint64 submissionsBefore = d->gpuSubmissions;
    d->error.clear();
    check(presenter.installSubmitParams(dummyRhi, frame0),
          "forceIdleSync install path accepts matching acquired frame");
    check(d->paramsInstalled && d->gpuSubmissions == submissionsBefore + 1
              && !d->gpuIdleConfirmed && d->error.isEmpty(),
          "forceIdleSync records queued work and installs params");
    d->error.clear();
    check(!presenter.installSubmitParams(dummyRhi, frame0),
          "duplicate install still rejected in forceIdleSync");
    check(d->error.contains("提交参数尚未被 present 消费"),
          "duplicate forceIdleSync install error text");

    fake.getStatusResult = VK_SUCCESS;
    fake.resetResult = VK_SUCCESS;
    gWarnings.clear();
    const int submitsBeforePresent = fake.queueSubmitCalls;
    check(presenter.present(frame0, nullptr),
          "forceIdleSync present completes after bounded idle probe");
    check(fake.queuePresentCalls == 1
              && fake.lastPresentWaitSemaphoreCount == 0
              && fake.lastPresentWaitSemaphore == VK_NULL_HANDLE,
          "forceIdleSync present passes no wait semaphore");
    check(fake.queueSubmitCalls == submitsBeforePresent + 1
              && d->gpuIdleWaitCount == 1 && !d->idleProbePending
              && !d->paramsInstalled && !d->acquiredFramePending
              && d->gpuSubmissions == submissionsBefore + 2 && !d->gpuIdleConfirmed,
          "forceIdleSync present probes once and records present work");
    check(warningCountContaining(QStringLiteral("本帧未注入提交参数")) == 0,
          "forceIdleSync present does not emit missing-params fallback warning");
}

void testAcquireTransitionsIncludingHeld()
{
    FakeVk fake;
    FakeScope scope(&fake);
    VulkanPresenter presenter;
    auto *d = privateOf(&presenter);
    seedReady(d, &fake, QSize(800, 600), false);
    fake.acquireResult = VK_SUCCESS;
    fake.acquireIndex = 1;
    fake.waitResult = VK_SUCCESS;
    fake.resetResult = VK_SUCCESS;
    gWarnings.clear();
    VulkanPresenter::Frame frame;
    auto result = presenter.acquire(&frame);
    check(result == VulkanPresenter::AcquireResult::Ok,
          "normal acquire succeeds");
    check(frame.imageIndex == 1 && frame.image == d->images[1] && frame.view == d->views[1],
          "normal acquire maps image/view by index");
    check(d->acquiredFramePending && d->lastImageIndex == 1 && d->error.isEmpty(),
          "normal acquire arms frame state without error");
    check(fake.acquireNextImageCalls == 1
              && fake.lastAcquireSemaphore == VK_NULL_HANDLE
              && fake.lastAcquireFence == d->acquireState.fence
              && fake.lastAcquireTimeout == RhineVulkanAcquire::kAcquireTimeoutNs,
          "acquire is fence-only with one second acquire timeout");
    check(fake.waitFenceCalls == 1
              && fake.lastWaitTimeout == RhineVulkanAcquire::kImageFreeWaitNs
              && fake.resetFencesCalls == 1
              && fake.lastResetFence == d->acquireState.fence,
          "acquire waits 250ms and resets acquire fence after success");

    fake.acquireResult = VK_ERROR_OUT_OF_DATE_KHR;
    result = presenter.acquire(&frame);
    check(result == VulkanPresenter::AcquireResult::OutOfDate && d->needsRecreate,
          "OutOfDate acquire marks needsRecreate");
    check(fake.acquireNextImageCalls == 2, "OutOfDate acquire calls acquireNextImage");
    const int acquireCallsWhenBlocked = fake.acquireNextImageCalls;
    fake.acquireResult = VK_SUCCESS;
    result = presenter.acquire(&frame);
    check(result == VulkanPresenter::AcquireResult::OutOfDate
              && d->needsRecreate
              && fake.acquireNextImageCalls == acquireCallsWhenBlocked,
          "needsRecreate blocks further acquire without Vulkan call");
    d->needsRecreate = false;

    fake.acquireResult = VK_ERROR_SURFACE_LOST_KHR;
    result = presenter.acquire(&frame);
    check(result == VulkanPresenter::AcquireResult::Error && d->needsRecreate
              && d->error.contains("surface 已丢失"),
          "SurfaceLost acquire reports error and needsRecreate");
    d->needsRecreate = false;

    fake.acquireResult = VK_SUCCESS;
    fake.acquireIndex = 2;
    fake.waitResults.push_back(VK_TIMEOUT);
    const int waitsBeforeHeld = fake.waitFenceCalls;
    const int acquiresBeforeHeld = fake.acquireNextImageCalls;
    result = presenter.acquire(&frame);
    check(result == VulkanPresenter::AcquireResult::Timeout,
          "image-free fence timeout returns Timeout");
    check(d->acquireState.held && d->acquireState.heldImageIndex == 2
              && !d->acquiredFramePending,
          "image-free timeout enters held on acquired index");
    check(fake.waitFenceCalls == waitsBeforeHeld + 1
              && fake.lastWaitTimeout == RhineVulkanAcquire::kImageFreeWaitNs
              && fake.acquireNextImageCalls == acquiresBeforeHeld + 1,
          "held entry waits image-free bound and does not reacquire");
    check(d->error.contains("等待图像可用超时（held image 2）"),
          "held timeout error includes held image");
    check(warningCountContaining(QStringLiteral("进入 held")) == 1,
          "held timeout warning emitted once");

    fake.waitResult = VK_TIMEOUT;
    const int waitsBeforeHeldPoll = fake.waitFenceCalls;
    const int acquiresBeforeHeldPoll = fake.acquireNextImageCalls;
    result = presenter.acquire(&frame);
    check(result == VulkanPresenter::AcquireResult::Timeout && d->acquireState.held,
          "held poll timeout keeps held state");
    check(fake.acquireNextImageCalls == acquiresBeforeHeldPoll
              && fake.waitFenceCalls == waitsBeforeHeldPoll + 1
              && fake.lastWaitTimeout == 0,
          "held poll uses zero timeout and never calls acquireNextImage");
    check(d->error.contains("等待图像可用超时（held image 2）"),
          "held poll timeout error includes held image");
    check(warningCountContaining(QStringLiteral("进入 held")) == 1,
          "held poll timeout does not repeat warning");

    fake.waitResult = VK_SUCCESS;
    fake.resetResult = VK_SUCCESS;
    frame = VulkanPresenter::Frame{};
    result = presenter.acquire(&frame);
    check(result == VulkanPresenter::AcquireResult::Ok,
          "held return after fence signal succeeds on same held image");
    check(frame.imageIndex == 2 && frame.image == d->images[2]
              && frame.view == d->views[2]
              && !d->acquireState.held && d->acquiredFramePending
              && d->lastImageIndex == 2 && d->error.isEmpty(),
          "held return arms held image without new acquire");
    check(fake.acquireNextImageCalls == acquiresBeforeHeldPoll,
          "held return does not call acquireNextImage again");

    d->acquireState.held = true;
    d->acquireState.heldWarningLogged = true;
    d->acquireState.heldImageIndex = 0;
    d->acquireState.heldSinceNs = monotonicNs() - 2'000'000ull;
    fake.waitResult = VK_SUCCESS;
    fake.resetResults.push_back(VK_ERROR_DEVICE_LOST);
    const int warningsBeforeResetError = warningCountContaining(QStringLiteral("进入 held"));
    result = presenter.acquire(&frame);
    check(result == VulkanPresenter::AcquireResult::Error && d->acquireState.held,
          "held return reset failure reports Error and remains held");
    checkStr(d->error.contains("重置 acquire fence 失败"),
             "held reset failure error text", d->error);
    check(warningCountContaining(QStringLiteral("进入 held")) == warningsBeforeResetError,
          "held reset failure does not duplicate warning after heldWarningLogged");
    fake.resetResult = VK_SUCCESS;
    result = presenter.acquire(&frame);
    check(result == VulkanPresenter::AcquireResult::Ok && !d->acquireState.held
              && frame.imageIndex == 0,
          "held reset failure recovers on next acquire");
}

void testReleaseCleanupCases()
{
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake, QSize(800, 600), false);
        fake.getStatusResult = VK_SUCCESS;
        fake.resetResult = VK_SUCCESS;
        const int generation = d->swapchainGeneration;
        presenter.release();
        check(!d->ready && !d->usable && d->device == VK_NULL_HANDLE
                  && d->queue == VK_NULL_HANDLE && d->swapchain == VK_NULL_HANDLE
                  && d->images.isEmpty() && d->views.isEmpty()
                  && d->renderDone.isEmpty() && d->acquireState.fence == VK_NULL_HANDLE
                  && d->idleFence == VK_NULL_HANDLE && d->rhi == nullptr,
              "release clears ready/device/swapchain/fences and arrays");
        check(fake.queueSubmitCalls == 1 && fake.getFenceStatusCalls == 1
                  && fake.resetFencesCalls == 1,
              "release runs one bounded idle probe");
        check(fake.destroyFenceCalls == 2
                  && fake.destroySwapchainCalls == 1
                  && fake.destroyImageViewCalls == 3
                  && fake.destroySemaphoreCalls == 3,
              "idle-able release destroys idle fence, acquire fence and swapchain objects");
        check(d->gpuIdleWaitCount == 1 && d->swapchainGeneration == generation,
              "release retains probe count and swapchain generation counters");
        const int submitsBefore = fake.queueSubmitCalls;
        const int getsBefore = fake.getFenceStatusCalls;
        const int destroysBefore = fake.destroyFenceCalls;
        const int swapchainDestroysBefore = fake.destroySwapchainCalls;
        presenter.release();
        check(fake.queueSubmitCalls == submitsBefore
                  && fake.getFenceStatusCalls == getsBefore
                  && fake.destroyFenceCalls == destroysBefore
                  && fake.destroySwapchainCalls == swapchainDestroysBefore,
              "second release is a no-op");
    }
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake, QSize(800, 600), false);
        const VkFence acquireFence = d->acquireState.fence;
        const int generation = d->swapchainGeneration;
        fake.getStatusResult = VK_NOT_READY;
        fake.waitResult = VK_TIMEOUT;
        presenter.release();
        check(fake.queueSubmitCalls == 1 && fake.waitFenceCalls == 1
                  && fake.lastWaitTimeout == kGpuIdleFirstWaitNs,
              "release probe timeout uses bounded 20ms wait");
        check(fake.destroyFenceCalls == 1
                  && fake.lastDestroyedFence == acquireFence
                  && fake.destroySwapchainCalls == 0
                  && fake.destroyImageViewCalls == 0
                  && fake.destroySemaphoreCalls == 0
                  && fake.resetFencesCalls == 0,
              "non-held probe timeout destroys idle acquire fence but not unconfirmed swapchain");
        check(!d->ready && d->idleFence == VK_NULL_HANDLE
                  && d->gpuIdleWaitCount == 1 && d->swapchainGeneration == generation,
              "probe-timeout release clears handles and retains counters");
    }
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake, QSize(800, 600), true);
        const VkFence acquireFence = d->acquireState.fence;
        fake.getStatusResult = VK_NOT_READY;
        fake.waitResult = VK_TIMEOUT;
        presenter.release();
        check(fake.queueSubmitCalls == 1 && fake.waitFenceCalls == 2
                  && fake.lastWaitTimeout == 0 && fake.lastWaitFence == acquireFence,
              "held probe timeout polls both idle probe and held acquire fence boundedly");
        check(fake.destroyFenceCalls == 0 && fake.destroySwapchainCalls == 0
                  && fake.destroyImageViewCalls == 0 && fake.resetFencesCalls == 0,
              "held acquire fence timeout abandons all unconfirmed resources");
        check(!d->ready && d->idleFence == VK_NULL_HANDLE
                  && d->idleProbePending == false,
              "held timeout clears state without retrying destruction");
    }
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake, QSize(800, 600), true);
        const VkFence acquireFence = d->acquireState.fence;
        fake.getStatusResult = VK_SUCCESS;
        fake.resetResult = VK_SUCCESS;
        fake.waitResult = VK_TIMEOUT;
        presenter.release();
        check(fake.queueSubmitCalls == 1 && fake.waitFenceCalls == 1
                  && fake.lastWaitTimeout == 0 && fake.lastWaitFence == acquireFence,
              "idle-able GPU still polls held acquire fence zero-timeout");
        check(fake.resetFencesCalls == 1 && fake.lastResetFence != VK_NULL_HANDLE
                  && fake.lastResetFence != acquireFence,
              "idle probe reset counted separately from held fence");
        check(fake.destroyFenceCalls == 1
                  && fake.lastDestroyedFence != acquireFence
                  && fake.destroySwapchainCalls == 0
                  && fake.destroyImageViewCalls == 0,
              "held acquire timeout rejects dispose while idle fence can be destroyed");
        check(!d->ready && d->idleFence == VK_NULL_HANDLE,
              "held timeout release clears state");
    }
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake, QSize(800, 600), true);
        fake.getStatusResult = VK_SUCCESS;
        fake.resetResult = VK_ERROR_DEVICE_LOST;
        fake.waitResult = VK_TIMEOUT;
        presenter.release();
        check(fake.queueSubmitCalls == 1 && fake.resetFencesCalls == 1
                  && fake.waitFenceCalls == 1 && fake.lastWaitTimeout == 0,
              "idle reset failure still polls held acquire fence boundedly");
        check(fake.destroyFenceCalls == 0 && fake.destroySwapchainCalls == 0
                  && fake.destroyImageViewCalls == 0,
              "idle reset failure abandons unconfirmed resources without destroy");
        check(!d->ready && d->idleFence == VK_NULL_HANDLE,
              "idle reset failure clears release state");
    }
}

void testPendingCompleteFailuresAndRecovery()
{
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake, QSize(800, 600), false);
        fake.getStatusResult = VK_NOT_READY;
        fake.waitResult = VK_TIMEOUT;
        check(presenter.resize(QSize(1024, 768), false),
              "busy resize creates pending state for failure test");
        const VkSwapchainKHR oldSwapchain = d->swapchain;
        fake.getStatusResult = VK_SUCCESS;
        fake.resetResult = VK_SUCCESS;
        fake.createSwapchainResult = VK_ERROR_OUT_OF_HOST_MEMORY;
        VulkanPresenter::Frame frame;
        const auto result = presenter.acquire(&frame);
        check(result == VulkanPresenter::AcquireResult::OutOfDate
                  && d->error.contains("vkCreateSwapchainKHR 失败"),
              "pending rebuild creation failure reports OutOfDate with error");
        check(!d->usable && !d->pendingRecreate && !d->rebuiltAfterHeld
                  && d->extent == QSize(800, 600)
                  && d->swapchainGeneration == 7
                  && d->swapchain == VK_NULL_HANDLE,
              "creation failure marks unusable and restores previous extent");
        check(fake.destroySwapchainCalls == 1
                  && fake.lastDestroyedSwapchain == oldSwapchain
                  && fake.createSwapchainCalls == 1,
              "creation failure destroyed old chain before attempting new chain");
        fake.createSwapchainResult = VK_SUCCESS;
        check(presenter.resize(QSize(1024, 768), false),
              "resize recovers after pending creation failure");
        check(d->usable && d->extent == QSize(1024, 768)
                  && d->swapchainGeneration == 8
                  && d->swapchain != VK_NULL_HANDLE && d->error.isEmpty(),
              "recovery builds usable swapchain at requested extent");
    }
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake, QSize(800, 600), false);
        const VkSwapchainKHR oldSwapchain = d->swapchain;
        d->acquireState.fence = VK_NULL_HANDLE;
        d->pendingRecreate = true;
        d->pendingRecreateExtent = QSize(1024, 768);
        fake.getStatusResult = VK_SUCCESS;
        fake.resetResult = VK_SUCCESS;
        fake.createFenceResults.push_back(VK_SUCCESS); // idle probe fence.
        fake.createFenceResults.push_back(VK_ERROR_OUT_OF_HOST_MEMORY); // acquire fence.
        const bool completed = completePendingRecreate(d, 0);
        check(!completed, "pending rebuild fails when reconstructed acquire fence cannot be created");
        check(d->error.contains("重建后缺少可用的 acquire fence"),
              "missing acquire fence failure error text");
        check(!d->usable && !d->rebuiltAfterHeld && d->extent == QSize(800, 600)
                  && d->acquireState.fence == VK_NULL_HANDLE
                  && d->swapchainGeneration == 8 && d->swapchain != VK_NULL_HANDLE,
              "missing acquire fence marks unusable and restores old extent");
        check(fake.createFenceCalls == 2 && fake.createSwapchainCalls == 1
                  && fake.destroySwapchainCalls == 1
                  && fake.lastDestroyedSwapchain == oldSwapchain,
              "fence failure happens after one rebuilt swapchain and old destroy");

        const VkSwapchainKHR failedChain = d->swapchain;
        check(presenter.resize(QSize(1024, 768), false),
              "resize recovers after missing acquire fence failure");
        check(d->usable && d->extent == QSize(1024, 768)
                  && d->swapchainGeneration == 9
                  && d->acquireState.fence != VK_NULL_HANDLE
                  && d->error.isEmpty(),
              "recovery recreates a usable swapchain and acquire fence");
        check(fake.createSwapchainCalls == 2 && fake.createFenceCalls == 3
                  && failedChain != VK_NULL_HANDLE
                  && fake.lastOldSwapchain == failedChain
                  && d->swapchain != failedChain,
              "recovery hands failed chain as oldSwapchain then replaces it");
    }
}
}

void testConfirmGpuIdleAndAbandon()
{
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        check(presenter.confirmGpuIdle(20), "unready presenter confirms idle without device work");
        check(fake.queueSubmitCalls == 0 && fake.getFenceStatusCalls == 0 && fake.waitFenceCalls == 0,
              "unready confirm issues no Vulkan probe calls");
        presenter.abandon();
        check(fake.destroyFenceCalls == 0 && fake.destroySwapchainCalls == 0,
              "unready abandon issues no destruction");
        check(!d->ready && d->device == VK_NULL_HANDLE && d->queue == VK_NULL_HANDLE,
              "unready abandon leaves presenter closed");
    }
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake, QSize(800, 600), false);
        fake.getStatusResult = VK_NOT_READY;
        fake.waitResult = VK_TIMEOUT;
        check(!presenter.confirmGpuIdle(0), "nonblocking confirm reports busy GPU");
        check(fake.queueSubmitCalls == 1 && fake.getFenceStatusCalls == 1
                  && fake.waitFenceCalls == 0 && d->idleProbePending
              && d->error.isEmpty(),
              "zero-timeout confirm submits one probe and never waits");
        check(!presenter.confirmGpuIdle(20), "bounded confirm reports busy GPU after timeout");
        check(fake.queueSubmitCalls == 1 && fake.waitFenceCalls == 1
                  && fake.lastWaitTimeout == 20'000'000ull && fake.lastWaitFence == d->idleFence
              && d->error.isEmpty(),
              "bounded confirm reuses pending probe with requested timeout");
        check(presenter.confirmGpuIdle(5) == false && fake.queueSubmitCalls == 1
                  && fake.waitFenceCalls == 2 && fake.lastWaitTimeout == 5'000'000ull,
              "repeated confirm is bounded and does not resubmit probe");
        const int submits = fake.queueSubmitCalls;
        const int destroys = fake.destroyFenceCalls + fake.destroySwapchainCalls
                             + fake.destroyImageViewCalls + fake.destroySemaphoreCalls;
        const int waits = fake.waitFenceCalls;
        const int statusQueries = fake.getFenceStatusCalls;
        const int waitCount = d->gpuIdleWaitCount;
        const int generation = d->swapchainGeneration;
        presenter.abandon();
        check(fake.queueSubmitCalls == submits && fake.waitFenceCalls == waits
                  && fake.getFenceStatusCalls == statusQueries && destroys == 0
              && fake.createSwapchainCalls == 0,
              "abandon drops busy GPU context without waits, submits or destroys");
        check(!d->ready && !d->usable && d->device == VK_NULL_HANDLE && d->queue == VK_NULL_HANDLE
                  && d->surface == VK_NULL_HANDLE && d->instance == VK_NULL_HANDLE
                  && d->swapchain == VK_NULL_HANDLE && d->images.isEmpty() && d->views.isEmpty()
                  && d->renderDone.isEmpty() && d->idleFence == VK_NULL_HANDLE
                  && !d->idleProbePending && !d->gpuIdleConfirmed && !d->pendingRecreate
                  && d->acquireState.fence == VK_NULL_HANDLE && d->rhi == nullptr,
              "abandon clears GPU handles, fences and presenter state");
        check(d->gpuIdleWaitCount == waitCount && d->swapchainGeneration == generation,
              "abandon retains monotonic counters");
        check(presenter.confirmGpuIdle(20), "confirm after abandon is a no-op success");
        presenter.abandon();
        presenter.release();
        check(fake.queueSubmitCalls == submits && fake.waitFenceCalls == waits
                  && fake.getFenceStatusCalls == statusQueries && fake.destroyFenceCalls == 0
                  && fake.destroySwapchainCalls == 0 && fake.resetFencesCalls == 0,
              "repeated abandon/release after abandon performs no Vulkan calls");
    }
    {
        FakeVk fake;
        FakeScope scope(&fake);
        VulkanPresenter presenter;
        auto *d = privateOf(&presenter);
        seedReady(d, &fake, QSize(800, 600), false);
        fake.getStatusResult = VK_SUCCESS;
        fake.resetResult = VK_SUCCESS;
        check(presenter.confirmGpuIdle(20), "idle GPU is confirmed");
        check(fake.queueSubmitCalls == 1 && fake.getFenceStatusCalls == 1
                  && fake.waitFenceCalls == 0 && fake.resetFencesCalls == 1
                  && d->gpuIdleConfirmed && !d->idleProbePending && d->idleFence != VK_NULL_HANDLE,
              "idle confirm retires probe fence without waiting");
        const int submits = fake.queueSubmitCalls;
        check(presenter.confirmGpuIdle(20) && fake.queueSubmitCalls == submits,
              "confirmed idle is memoized without another probe");
        fake.getStatusResult = VK_NOT_READY;
        fake.waitResult = VK_TIMEOUT;
        noteGpuWorkSubmitted(d);
        check(!presenter.confirmGpuIdle(20) && fake.queueSubmitCalls == submits + 1
                  && fake.waitFenceCalls == 1 && fake.lastWaitTimeout == 20'000'000ull,
              "GPU work after confirmation invalidates cache and probes again");
        fake.getStatusResult = VK_ERROR_DEVICE_LOST;
        check(!presenter.confirmGpuIdle(0) && d->error.contains("查询 GPU 空闲 fence 失败"),
              "status error is reported by confirm");
        fake.getStatusResult = VK_NOT_READY;
        fake.waitResult = VK_ERROR_DEVICE_LOST;
        check(!presenter.confirmGpuIdle(20) && d->error.contains("等待 GPU 空闲 fence 失败"),
              "wait error is reported by confirm");
        presenter.release();
        check(!d->ready && fake.destroyFenceCalls >= 1,
              "release still clears presenter after confirm errors");
    }
}

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    gPreviousHandler = qInstallMessageHandler(messageHandler);
    testProbeLifecycle();
    testHeldResizeCoalescing();
    testCompletePendingRecreateSuccess();
    testHeldReturnAcquireTriggersRebuildOnce();
    testHeldReturnProbeTimeoutRetriesBoundedly();
    testPendingResizeBoundedRetry();
    testGenericResizeReadyAndFailureRecovery();
    testPresentFallbackBoundedAndLateSignal();
    testPresentErrorPathsAndValidation();
    testInstallSubmitParamsValidationAndForceSync();
    testAcquireTransitionsIncludingHeld();
    testReleaseCleanupCases();
    testPendingCompleteFailuresAndRecovery();
    testConfirmGpuIdleAndAbandon();
    qInstallMessageHandler(gPreviousHandler);
    std::printf("ISSUE271_R2_SUMMARY checks=%d failures=%d\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
