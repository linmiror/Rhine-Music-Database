#include "VulkanPresenter.h"
#include "VulkanAcquireState.h"

#include <QDebug>
#include <QSize>
#include <QStringList>
#include <QVulkanFunctions>
#include <QVulkanInstance>

#include <chrono>

#include <rhi/qrhi.h>
#include <rhi/qrhi_platform.h>

namespace {

VkExtent2D chooseExtent(const VkSurfaceCapabilitiesKHR &capabilities, QSize requested)
{
    if (capabilities.currentExtent.width != UINT32_MAX)
        return capabilities.currentExtent;

    VkExtent2D extent{quint32(qMax(1, requested.width())), quint32(qMax(1, requested.height()))};
    extent.width = qBound(capabilities.minImageExtent.width, extent.width,
                          capabilities.maxImageExtent.width);
    extent.height = qBound(capabilities.minImageExtent.height, extent.height,
                           capabilities.maxImageExtent.height);
    return extent;
}

VkCompositeAlphaFlagBitsKHR chooseCompositeAlpha(VkCompositeAlphaFlagsKHR supported)
{
    if (supported & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
        return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (supported & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR)
        return VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    if (supported & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR)
        return VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
    return VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;
}

}  // namespace

struct PresenterAcquireOps
{
    VulkanPresenter::Private *d = nullptr;
    VkResult acquireNextImage(quint32 *index, VkFence fence);
    VkResult waitFence(VkFence fence, quint64 timeoutNs);
    VkResult resetFence(VkFence fence);
    VkResult createFence(VkFence *out);
};

struct VulkanPresenter::Private
{
    QRhi *rhi = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    quint32 queueFamily = 0;
    VkSurfaceKHR surface = VK_NULL_HANDLE;

    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
    QSize extent;
    bool vsync = true;
    bool ready = false;
    bool needsRecreate = false;
    bool usable = false;
    bool paramsInstalled = false;
    // RHINE_FG_PRESENT_SYNC=idle 时退回无等待信号量的 present，并以有界的
    // GPU 空闲 fence 等待此前队列工作完成。这是排障用的安全通道：如果 Qt 没有
    // 消费 setQueueSubmitParams（比如离屏帧走了另一条提交路径），默认路径会在
    // present 上挂死，而这条通道能先把画面跑通。
    bool forceIdleSync = false;
    // 静默降级只警告一次：硬同步会让帧生成掉到同步节奏，不能悄悄发生。
    bool warnedIdleFallback = false;
    bool warnedSuboptimal = false;

    QVector<VkImage> images;
    QVector<VkImageView> views;
    // 重建期间的暂存区，成功后才整体换进上面的正式字段。
    QVector<VkImageView> pendingViews;
    QVector<VkSemaphore> pendingSemaphores;
    // 每个交换链图像一个：这张图能被重新 acquire，就证明上一次 present 已经
    // 消费掉它的信号量，所以永远不需要额外的围栏来回收它。
    QVector<VkSemaphore> renderDone;

    // fence-only acquire 的状态机持有唯一 acquireFence 与 held 状态；held 期间只
    // 非阻塞轮询同一个 fence，不再 acquire、也不向 queue 提交等待工作。
    PresenterAcquireOps acquireOps;
    RhineVulkanAcquire::State acquireState;
    RhineVulkanAcquire::Machine<PresenterAcquireOps> acquire;
    Private() : acquireOps{this}, acquire(acquireOps, acquireState) {}

    // 最近一次成功 acquire 返回、尚未被 present 验证消费的帧。新的 acquire 尝试、
    // resize/release 时清除；installSubmitParams/present 用它拒绝过期或重复注入。
    bool acquiredFramePending = false;
    quint32 lastImageIndex = 0;

    // 最近一次 vkCreateSwapchainKHR 失败/放弃后，旧链可能已被驱动 retire，下次重建
    // 不得再把它作为 oldSwapchain。
    bool swapchainMayBeRetired = false;
    // held 期间只记下目标尺寸；等 fence 确认 signal 后才允许销毁旧链并重建。
    bool pendingRecreate = false;
    QSize pendingRecreateExtent;
    // acquire 中完成 held 归还后的重建标记：下一次 resize(force) 直接确认已建好。
    bool rebuiltAfterHeld = false;

    // 按需提交的空 VkSubmitInfo + fence：fence 信号表示此前同一队列的提交都已完成。
    // 只在重建/退回同步路径/释放时触发，正常每帧上屏不使用、不等待它。
    VkFence idleFence = VK_NULL_HANDLE;
    bool idleProbePending = false;
    bool gpuIdleConfirmed = false;
    quint64 gpuSubmissions = 0;
    quint64 idleProbeSubmission = 0;
    quint64 gpuIdleWaitCount = 0;
    quint64 swapchainGeneration = 0;

    // QRhi 只保存指针，所以这份参数必须比 setQueueSubmitParams 活得更久。
    QRhiVulkanQueueSubmitParams params{};

    bool hasPending = false;
    Frame pendingFrame;

    QString error;

    PFN_vkGetDeviceProcAddr getDeviceProcAddr = nullptr;
    PFN_vkQueueSubmit queueSubmit = nullptr;
    PFN_vkGetFenceStatus getFenceStatus = nullptr;
    PFN_vkCreateSwapchainKHR createSwapchain = nullptr;
    PFN_vkDestroySwapchainKHR destroySwapchain = nullptr;
    PFN_vkGetSwapchainImagesKHR getSwapchainImages = nullptr;
    PFN_vkAcquireNextImageKHR acquireNextImage = nullptr;
    PFN_vkQueuePresentKHR queuePresent = nullptr;
    PFN_vkCreateSemaphore createSemaphore = nullptr;
    PFN_vkDestroySemaphore destroySemaphore = nullptr;
    PFN_vkCreateFence createFence = nullptr;
    PFN_vkDestroyFence destroyFence = nullptr;
    PFN_vkWaitForFences waitForFences = nullptr;
    PFN_vkResetFences resetFences = nullptr;
    PFN_vkCreateImageView createImageView = nullptr;
    PFN_vkDestroyImageView destroyImageView = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR getSurfaceSupport = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR getSurfaceCapabilities = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR getSurfaceFormats = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR getSurfacePresentModes = nullptr;

    // —— 启动期能力快照：一次填好，供启动报告与排障使用 ——
    QStringList supportedPresentModes;
    bool extPresentId = false;
    bool extPresentWait = false;
    bool extFifoLatestReady = false;
    bool extSwapchainMaintenance1 = false;
    bool extPresentTiming = false;

    /// 同一张交换链图像两次 present 的间隔（指数滑动平均）。
    /// 它贴着刷新周期就说明合成器在压节奏，而不是 GPU 算不过来。
    double imageReuseMs = 0.0;
    QVector<quint64> lastPresentNs;
};

namespace {

bool createSwapchain(VulkanPresenter::Private *d);

void destroySwapchainObjects(VulkanPresenter::Private *d)
{
    if (!d || d->device == VK_NULL_HANDLE)
        return;

    for (VkImageView view : d->views)
    {
        if (view != VK_NULL_HANDLE && d->destroyImageView)
            d->destroyImageView(d->device, view, nullptr);
    }
    d->views.clear();
    d->images.clear();

    for (VkSemaphore semaphore : d->renderDone)
    {
        if (semaphore != VK_NULL_HANDLE && d->destroySemaphore)
            d->destroySemaphore(d->device, semaphore, nullptr);
    }
    d->renderDone.clear();

    if (d->swapchain != VK_NULL_HANDLE && d->destroySwapchain)
        d->destroySwapchain(d->device, d->swapchain, nullptr);
    d->swapchain = VK_NULL_HANDLE;
    d->swapchainMayBeRetired = false;
}

constexpr quint64 kGpuIdleFirstWaitNs = 20'000'000ull;

bool submitGpuIdleProbe(VulkanPresenter::Private *d)
{
    if (d->gpuIdleConfirmed)
        return true;
    if (d->idleProbePending)
        return true;
    if (!d->createFence || !d->queueSubmit || !d->getFenceStatus
        || d->device == VK_NULL_HANDLE || d->queue == VK_NULL_HANDLE)
    {
        d->error = QStringLiteral("FG present: GPU 空闲探针缺少必要的函数或队列");
        return false;
    }
    if (d->idleFence == VK_NULL_HANDLE)
    {
        VkFenceCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        const VkResult created = d->createFence(d->device, &info, nullptr, &d->idleFence);
        if (created != VK_SUCCESS)
        {
            d->error = QStringLiteral("FG present: 创建 GPU 空闲 fence 失败（%1）").arg(int(created));
            return false;
        }
    }
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.waitSemaphoreCount = 0;
    submit.commandBufferCount = 0;
    submit.signalSemaphoreCount = 0;
    const VkResult result = d->queueSubmit(d->queue, 1, &submit, d->idleFence);
    if (result != VK_SUCCESS)
    {
        d->error = QStringLiteral("FG present: 提交 GPU 空闲探针失败（%1）").arg(int(result));
        return false;
    }
    d->idleProbePending = true;
    d->gpuIdleConfirmed = false;
    d->idleProbeSubmission = d->gpuSubmissions;
    ++d->gpuIdleWaitCount;
    return true;
}

bool finishGpuIdleProbe(VulkanPresenter::Private *d)
{
    const VkResult reset = d->resetFences(d->device, 1, &d->idleFence);
    if (reset != VK_SUCCESS)
    {
        d->error = QStringLiteral("FG present: 重置 GPU 空闲 fence 失败（%1）").arg(int(reset));
        return false;
    }
    d->idleProbePending = false;
    // 探针只覆盖它提交前的队列工作；若期间又提交了新工作，需要再探一次。
    d->gpuIdleConfirmed = (d->idleProbeSubmission == d->gpuSubmissions);
    return d->gpuIdleConfirmed;
}

bool pollGpuIdle(VulkanPresenter::Private *d, quint64 timeoutNs)
{
    if (d->gpuIdleConfirmed)
        return true;
    if (!submitGpuIdleProbe(d))
        return false;
    VkResult result = d->getFenceStatus(d->device, d->idleFence);
    if (result == VK_SUCCESS)
        return finishGpuIdleProbe(d);
    if (result == VK_NOT_READY && timeoutNs == 0)
        return false;
    if (result != VK_NOT_READY)
    {
        d->error = QStringLiteral("FG present: 查询 GPU 空闲 fence 失败（%1）").arg(int(result));
        return false;
    }
    result = d->waitForFences(d->device, 1, &d->idleFence, VK_TRUE, timeoutNs);
    if (result == VK_SUCCESS)
        return finishGpuIdleProbe(d);
    if (result == VK_TIMEOUT)
        return false;
    d->error = QStringLiteral("FG present: 等待 GPU 空闲 fence 失败（%1）").arg(int(result));
    return false;
}

void noteGpuWorkSubmitted(VulkanPresenter::Private *d)
{
    // 任何新的队列提交都让旧的“GPU 已空闲”结论失效；下一次需要重建时再按需探针。
    d->gpuIdleConfirmed = false;
    ++d->gpuSubmissions;
}

// 先异步/有界地等 GPU 空闲，再完成被推迟的交换链重建。返回 false 且 error 为空
// 表示 GPU 仍未空闲，pendingRecreate 保持原样，调用方稍后重试；error 非空表示失败。
bool completePendingRecreate(VulkanPresenter::Private *d, quint64 waitNs)
{
    if (!d->pendingRecreate || d->acquireState.held)
        return false;
    const QSize pendingExtent =
        d->pendingRecreateExtent.isValid() ? d->pendingRecreateExtent : d->extent;
    if (!pollGpuIdle(d, waitNs))
        return false;

    d->pendingRecreate = false;
    d->acquiredFramePending = false;
    d->paramsInstalled = false;
    d->params = {};
    d->needsRecreate = false;
    const QSize previous = d->extent;
    d->extent = pendingExtent;
    // 旧交换链上的帧、视图与信号量必须在确认 GPU 空闲后才销毁；重建以
    // oldSwapchain=null 进行，避免驱动仍持有旧链时再把它交出去。
    destroySwapchainObjects(d);
    if (!createSwapchain(d))
    {
        d->usable = false;
        d->rebuiltAfterHeld = false;
        d->extent = previous;
        return false;
    }
    if (!d->acquire.ensureFence())
    {
        d->error = QStringLiteral("FG present: 重建后缺少可用的 acquire fence（%1）")
                       .arg(int(d->acquire.lastVkResult()));
        d->usable = false;
        d->rebuiltAfterHeld = false;
        d->extent = previous;
        return false;
    }
    d->rebuiltAfterHeld = true;
    return true;
}

}  // namespace

/// VulkanAcquireState::Machine 的 Vulkan 适配器：Machine 只做状态转移与采样，
/// 所有系统调用集中在这里。调用仍全部发生在 GUI/渲染同一线程。
VkResult PresenterAcquireOps::acquireNextImage(quint32 *index, VkFence fence)
    {
        if (!d || !d->acquireNextImage || d->device == VK_NULL_HANDLE
            || d->swapchain == VK_NULL_HANDLE)
            return VK_ERROR_INITIALIZATION_FAILED;
        return d->acquireNextImage(d->device, d->swapchain,
                                   RhineVulkanAcquire::kAcquireTimeoutNs, VK_NULL_HANDLE,
                                   fence, index);
}

VkResult PresenterAcquireOps::waitFence(VkFence fence, quint64 timeoutNs)
    {
        if (!d || !d->waitForFences || d->device == VK_NULL_HANDLE)
            return VK_ERROR_INITIALIZATION_FAILED;
        return d->waitForFences(d->device, 1, &fence, VK_TRUE, timeoutNs);
}

VkResult PresenterAcquireOps::resetFence(VkFence fence)
    {
        if (!d || !d->resetFences || d->device == VK_NULL_HANDLE)
            return VK_ERROR_INITIALIZATION_FAILED;
        return d->resetFences(d->device, 1, &fence);
}

VkResult PresenterAcquireOps::createFence(VkFence *out)
    {
        if (out)
            *out = VK_NULL_HANDLE;
        if (!d || !d->createFence || d->device == VK_NULL_HANDLE || !out)
            return VK_ERROR_INITIALIZATION_FAILED;
        VkFenceCreateInfo fenceInfo{};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fenceInfo.flags = 0;  // 传给 vkAcquireNextImageKHR 前必须 unsignaled
        return d->createFence(d->device, &fenceInfo, nullptr, out);
}

namespace {

bool loadProcedures(VulkanPresenter::Private *d, QVulkanInstance *instance)
{
    if (!instance)
    {
        d->error = QStringLiteral("FG present: QRhi 没有提供 QVulkanInstance");
        return false;
    }

    const auto gipa = instance->getInstanceProcAddr("vkGetDeviceProcAddr");
    if (!gipa)
    {
        d->error = QStringLiteral("FG present: 取不到 vkGetDeviceProcAddr");
        return false;
    }
    d->getDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa);

    auto loadDevice = [&](const char *name) {
        return d->getDeviceProcAddr(d->device, name);
    };

    d->queueSubmit = reinterpret_cast<PFN_vkQueueSubmit>(loadDevice("vkQueueSubmit"));
    d->getFenceStatus = reinterpret_cast<PFN_vkGetFenceStatus>(loadDevice("vkGetFenceStatus"));
    d->createSemaphore = reinterpret_cast<PFN_vkCreateSemaphore>(loadDevice("vkCreateSemaphore"));
    d->destroySemaphore = reinterpret_cast<PFN_vkDestroySemaphore>(loadDevice("vkDestroySemaphore"));
    d->createFence = reinterpret_cast<PFN_vkCreateFence>(loadDevice("vkCreateFence"));
    d->destroyFence = reinterpret_cast<PFN_vkDestroyFence>(loadDevice("vkDestroyFence"));
    d->waitForFences = reinterpret_cast<PFN_vkWaitForFences>(loadDevice("vkWaitForFences"));
    d->resetFences = reinterpret_cast<PFN_vkResetFences>(loadDevice("vkResetFences"));
    d->createImageView = reinterpret_cast<PFN_vkCreateImageView>(loadDevice("vkCreateImageView"));
    d->destroyImageView = reinterpret_cast<PFN_vkDestroyImageView>(loadDevice("vkDestroyImageView"));

    d->getSurfaceSupport = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceSupportKHR>(
        instance->getInstanceProcAddr("vkGetPhysicalDeviceSurfaceSupportKHR"));
    d->getSurfaceCapabilities = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(
        instance->getInstanceProcAddr("vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
    d->getSurfaceFormats = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceFormatsKHR>(
        instance->getInstanceProcAddr("vkGetPhysicalDeviceSurfaceFormatsKHR"));
    d->getSurfacePresentModes = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfacePresentModesKHR>(
        instance->getInstanceProcAddr("vkGetPhysicalDeviceSurfacePresentModesKHR"));

    // 交换链函数是设备扩展函数：vkGetDeviceProcAddr 对"没有在设备上启用"的扩展
    // 返回空指针，所以这里同时起到能力探测的作用。返回空通常意味着 Qt 建
    // VkDevice 时没有启用 VK_KHR_swapchain（Qt 侧要
    // QQuickGraphicsConfiguration::setDeviceExtensions）。
    d->createSwapchain = reinterpret_cast<PFN_vkCreateSwapchainKHR>(
        loadDevice("vkCreateSwapchainKHR"));
    d->destroySwapchain = reinterpret_cast<PFN_vkDestroySwapchainKHR>(
        loadDevice("vkDestroySwapchainKHR"));
    d->getSwapchainImages = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(
        loadDevice("vkGetSwapchainImagesKHR"));
    d->acquireNextImage = reinterpret_cast<PFN_vkAcquireNextImageKHR>(
        loadDevice("vkAcquireNextImageKHR"));
    d->queuePresent = reinterpret_cast<PFN_vkQueuePresentKHR>(loadDevice("vkQueuePresentKHR"));

    if (!d->createSwapchain || !d->destroySwapchain || !d->getSwapchainImages
        || !d->acquireNextImage || !d->queuePresent)
    {
        d->error = QStringLiteral(
            "FG present: 设备没有启用 VK_KHR_swapchain（或不是标准 loader 创建的设备）");
        return false;
    }

    if (!d->queueSubmit || !d->getFenceStatus || !d->createSemaphore || !d->destroySemaphore
        || !d->createFence || !d->destroyFence || !d->waitForFences || !d->resetFences
        || !d->createImageView || !d->destroyImageView || !d->getSurfaceSupport
        || !d->getSurfaceCapabilities || !d->getSurfaceFormats || !d->getSurfacePresentModes)
    {
        d->error = QStringLiteral("FG present: Vulkan 核心/表面函数表不完整");
        return false;
    }
    return true;
}

quint64 monotonicNs()
{
    return quint64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count());
}

const char *presentModeLabel(VkPresentModeKHR mode)
{
    switch (mode)
    {
    case VK_PRESENT_MODE_IMMEDIATE_KHR:
        return "IMMEDIATE";
    case VK_PRESENT_MODE_MAILBOX_KHR:
        return "MAILBOX";
    case VK_PRESENT_MODE_FIFO_KHR:
        return "FIFO";
    case VK_PRESENT_MODE_FIFO_RELAXED_KHR:
        return "FIFO_RELAXED";
#ifdef VK_PRESENT_MODE_FIFO_LATEST_READY_KHR
    case VK_PRESENT_MODE_FIFO_LATEST_READY_KHR:
        return "FIFO_LATEST_READY";
#endif
    default:
        return "OTHER";
    }
}

/// 记录一次成功上屏，更新"同图像复用间隔"。
///
/// 这个数是区分「GPU 渲染来不及」和「合成器不取图」最便宜的信号：前者会让间隔
/// 大小不一，后者会把间隔钉在刷新周期上（60Hz → 16.7ms）。
void notePresentedImage(VulkanPresenter::Private *d, quint32 imageIndex)
{
    if (int(imageIndex) >= d->lastPresentNs.size())
        return;
    const quint64 now = monotonicNs();
    const quint64 previous = d->lastPresentNs[int(imageIndex)];
    d->lastPresentNs[int(imageIndex)] = now;
    if (previous == 0)
        return;
    const double intervalMs = double(now - previous) / 1e6;
    d->imageReuseMs = d->imageReuseMs == 0.0 ? intervalMs
                                             : d->imageReuseMs * 0.85 + intervalMs * 0.15;
}

/// 设备扩展支持探测。必须在设备创建之后查：VkPhysicalDevice 有效即可，
/// 是否已在 VkDevice 上启用由调用方另行判断（这里只做"驱动有没有"）。
void queryPresentExtensionSupport(VulkanPresenter::Private *d, QVulkanInstance *instance)
{
    quint32 count = 0;
    if (instance->functions()->vkEnumerateDeviceExtensionProperties(
            d->physicalDevice, nullptr, &count, nullptr)
        != VK_SUCCESS
        || count == 0)
    {
        return;
    }
    QVector<VkExtensionProperties> extensions(static_cast<int>(count));
    if (instance->functions()->vkEnumerateDeviceExtensionProperties(
            d->physicalDevice, nullptr, &count, extensions.data())
        != VK_SUCCESS)
    {
        return;
    }
    extensions.resize(static_cast<int>(count));
    for (const VkExtensionProperties &extension : extensions)
    {
        const auto name = QByteArray(extension.extensionName);
        if (name == "VK_KHR_present_id")
            d->extPresentId = true;
        else if (name == "VK_KHR_present_wait")
            d->extPresentWait = true;
        else if (name == "VK_KHR_present_mode_fifo_latest_ready"
                 || name == "VK_EXT_present_mode_fifo_latest_ready")
            d->extFifoLatestReady = true;
        else if (name == "VK_KHR_swapchain_maintenance1"
                 || name == "VK_EXT_swapchain_maintenance1")
            d->extSwapchainMaintenance1 = true;
        else if (name == "VK_EXT_present_timing")
            d->extPresentTiming = true;
    }
}

/// 一行覆盖"这个交换链到底是什么状态"的全部事实。
/// 现场排障最常缺的就是这些数字：呈现模式、图像数、格式与颜色空间、扩展可用性。
QString describePresentSetup(VulkanPresenter::Private *d, QVulkanInstance *instance)
{
    VkPhysicalDeviceProperties props{};
    instance->functions()->vkGetPhysicalDeviceProperties(d->physicalDevice, &props);
    const QStringList modes = d->supportedPresentModes;
    return QStringLiteral("设备 %1 · API %2.%3.%4 · driver 0x%5 · 交换链 %6x%7 %8 张"
                          " · 格式 %9 · 颜色空间 %10 · 呈现 %11（可选 %12）"
                          " · 扩展 present_id=%13 present_wait=%14 fifo_latest_ready=%15"
                          " maintenance1=%16 present_timing=%17")
        .arg(QString::fromUtf8(props.deviceName))
        .arg(VK_API_VERSION_MAJOR(props.apiVersion))
        .arg(VK_API_VERSION_MINOR(props.apiVersion))
        .arg(VK_API_VERSION_PATCH(props.apiVersion))
        .arg(props.driverVersion, 0, 16)
        .arg(d->extent.width())
        .arg(d->extent.height())
        .arg(d->images.size())
        .arg(int(d->format))
        .arg(int(d->colorSpace))
        .arg(QString::fromLatin1(presentModeLabel(d->presentMode)))
        .arg(modes.join(QLatin1Char('/')))
        .arg(d->extPresentId ? 1 : 0)
        .arg(d->extPresentWait ? 1 : 0)
        .arg(d->extFifoLatestReady ? 1 : 0)
        .arg(d->extSwapchainMaintenance1 ? 1 : 0)
        .arg(d->extPresentTiming ? 1 : 0);
}

bool createSwapchain(VulkanPresenter::Private *d)
{
    if (!d->device || d->surface == VK_NULL_HANDLE)
    {
        d->error = QStringLiteral("FG present: 交换链创建前缺少设备或 surface");
        return false;
    }

    VkSurfaceCapabilitiesKHR capabilities{};
    VkResult result = d->getSurfaceCapabilities(d->physicalDevice, d->surface, &capabilities);
    if (result != VK_SUCCESS)
    {
        d->error = QStringLiteral("FG present: 查询 surface 能力失败（%1）").arg(int(result));
        return false;
    }

    if ((capabilities.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) == 0)
    {
        d->error = QStringLiteral("FG present: surface 不支持 COLOR_ATTACHMENT 用法");
        return false;
    }

    const VkExtent2D extent = chooseExtent(capabilities, d->extent);
    if (extent.width == 0 || extent.height == 0)
    {
        d->error = QStringLiteral("FG present: 交换链尺寸为 0（窗口可能已最小化）");
        return false;
    }

    quint32 imageCount = capabilities.minImageCount + 1;
    // 非 FIFO（MAILBOX/IMMEDIATE）时多要几张图，让渲染能跑到合成器前面。
    // 实测（1262x1370、插帧关、强制动画）：3 张 318fps vs 6 张 335fps，只差约 5%—— 所以
    // 交换链图像数从来不是"帧率上不去"的主因，主因是 FIFO 呈现模式本身（vkcube 实测
    // FIFO 47fps vs MAILBOX 125fps）以及场景静止时引擎主动休眠。多要几张只是顺带。
    // RHINE_FG_SWAP_IMAGES 可以覆盖（A/B 用：设 3 就退回旧行为）。
    if (d->presentMode != VK_PRESENT_MODE_FIFO_KHR) {
        static const int overrideImages = qEnvironmentVariableIntValue("RHINE_FG_SWAP_IMAGES");
        const quint32 wanted = overrideImages > 0 ? quint32(overrideImages) : 6u;
        if (imageCount < wanted)
            imageCount = wanted;
    }
    if (capabilities.maxImageCount > 0 && imageCount > capabilities.maxImageCount)
        imageCount = capabilities.maxImageCount;

    // 排障：OutOfDate 的成因几乎都在这些字段里（extent 与 surface 实际尺寸不符、
    // transform 不匹配、compositeAlpha/usage 选到了不支持的值）。只在显式开诊断时打，
    // 因为重建不频繁但也不希望正常运行时刷屏。
    if (qEnvironmentVariableIsSet("RHINE_FG_DIAG")) {
        qWarning().noquote()
            << "FG present: 交换链" << extent.width << "x" << extent.height
            << "· surface currentExtent" << capabilities.currentExtent.width << "x"
            << capabilities.currentExtent.height << "· min/max 图像"
            << capabilities.minImageCount << capabilities.maxImageCount << "选用" << imageCount
            << "· transform" << int(capabilities.currentTransform) << "· compositeAlpha"
            << QString::number(capabilities.supportedCompositeAlpha, 16)
            << "· usage" << QString::number(capabilities.supportedUsageFlags, 16);
    }

    VkSwapchainCreateInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    info.surface = d->surface;
    info.minImageCount = imageCount;
    info.imageFormat = d->format;
    info.imageColorSpace = d->colorSpace;
    info.imageExtent = extent;
    info.imageArrayLayers = 1;
    // TRANSFER_DST 让调用方可以把 FG 合成结果直接 blit 进来，不必再建中间目标。
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                      | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = capabilities.currentTransform;
    info.compositeAlpha = chooseCompositeAlpha(capabilities.supportedCompositeAlpha);
    info.presentMode = d->presentMode;
    info.clipped = VK_TRUE;
    // 失败重建后旧链可能已被驱动 retire，绝不再把它作为 oldSwapchain；由 resize
    // 在本次重建前先清掉旧句柄，这里只用仍可交接的链。
    const bool passOldSwapchain =
        d->swapchain != VK_NULL_HANDLE && !d->swapchainMayBeRetired;
    info.oldSwapchain = passOldSwapchain ? d->swapchain : VK_NULL_HANDLE;

    // 事务式重建：新的交换链/视图/信号量全部在局部变量里建好，最后一步才替换
    // 旧状态。中途失败时旧交换链仍然完整可用，不会留下"视图没了但交换链还在"
    // 这种一半销毁的状态（那种状态下一次 acquire 会直接越界）。
    VkSwapchainKHR newSwapchain = VK_NULL_HANDLE;
    result = d->createSwapchain(d->device, &info, nullptr, &newSwapchain);
    if (result != VK_SUCCESS)
    {
        d->error = QStringLiteral("FG present: vkCreateSwapchainKHR 失败（%1）").arg(int(result));
        d->usable = false;
        if (passOldSwapchain)
            d->swapchainMayBeRetired = true;
        return false;
    }

    auto abandon = [&](const QString &message) {
        for (VkSemaphore semaphore : d->pendingSemaphores)
        {
            if (semaphore != VK_NULL_HANDLE)
                d->destroySemaphore(d->device, semaphore, nullptr);
        }
        d->pendingSemaphores.clear();
        for (VkImageView view : d->pendingViews)
        {
            if (view != VK_NULL_HANDLE)
                d->destroyImageView(d->device, view, nullptr);
        }
        d->pendingViews.clear();
        if (newSwapchain != VK_NULL_HANDLE)
            d->destroySwapchain(d->device, newSwapchain, nullptr);
        d->usable = false;
        if (passOldSwapchain)
            d->swapchainMayBeRetired = true;
        d->error = message;
        return false;
    };

    quint32 count = 0;
    result = d->getSwapchainImages(d->device, newSwapchain, &count, nullptr);
    if (result != VK_SUCCESS || count == 0)
        return abandon(QStringLiteral("FG present: 取交换链图像数量失败（%1）").arg(int(result)));

    QVector<VkImage> newImages(static_cast<int>(count));
    result = d->getSwapchainImages(d->device, newSwapchain, &count, newImages.data());
    if (result != VK_SUCCESS)
        return abandon(QStringLiteral("FG present: 取交换链图像失败（%1）").arg(int(result)));
    newImages.resize(static_cast<int>(count));

    d->pendingViews.clear();
    d->pendingViews.resize(static_cast<int>(count));
    for (int i = 0; i < static_cast<int>(count); ++i)
    {
        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = newImages[i];
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = d->format;
        viewInfo.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                               VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        result = d->createImageView(d->device, &viewInfo, nullptr, &d->pendingViews[i]);
        if (result != VK_SUCCESS)
            return abandon(QStringLiteral("FG present: 创建交换链图像视图失败（%1）").arg(int(result)));
    }

    VkSemaphoreCreateInfo semaphoreInfo{};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    d->pendingSemaphores.clear();
    d->pendingSemaphores.resize(static_cast<int>(count));
    for (int i = 0; i < static_cast<int>(count); ++i)
    {
        result = d->createSemaphore(d->device, &semaphoreInfo, nullptr, &d->pendingSemaphores[i]);
        if (result != VK_SUCCESS)
            return abandon(QStringLiteral("FG present: 创建呈现信号量失败（%1）").arg(int(result)));
    }

    // 到这里新交换链已经完全可用，可以安全地拆旧的。
    for (VkImageView view : d->views)
    {
        if (view != VK_NULL_HANDLE)
            d->destroyImageView(d->device, view, nullptr);
    }
    for (VkSemaphore semaphore : d->renderDone)
    {
        if (semaphore != VK_NULL_HANDLE)
            d->destroySemaphore(d->device, semaphore, nullptr);
    }
    if (d->swapchain != VK_NULL_HANDLE)
        d->destroySwapchain(d->device, d->swapchain, nullptr);

    d->swapchain = newSwapchain;
    d->images = newImages;
    d->views = d->pendingViews;
    d->renderDone = d->pendingSemaphores;
    d->pendingViews.clear();
    d->pendingSemaphores.clear();
    d->swapchainMayBeRetired = false;
    // 新交换链的图像句柄全变了，复用间隔必须重新起算，否则第一次会算出天文数字。
    d->lastPresentNs.assign(d->images.size(), 0);
    d->imageReuseMs = 0.0;

    d->extent = QSize(int(extent.width), int(extent.height));
    d->needsRecreate = false;
    d->usable = true;
    ++d->swapchainGeneration;
    return true;
}

}  // namespace

VulkanPresenter::VulkanPresenter() : d(new Private) {}

VulkanPresenter::~VulkanPresenter()
{
    release();
}

bool VulkanPresenter::supported(QRhi *rhi)
{
    return rhi && rhi->backend() == QRhi::Vulkan;
}

bool VulkanPresenter::init(QRhi *rhi, VkSurfaceKHR surface, QSize extent, bool vsync)
{
    d->error.clear();
    // 上一次部分初始化（createSwapchain 成功但 fence 失败等）可能留下句柄；
    // 重新初始化前必须先释放，不能让新状态覆盖旧句柄造成泄漏。
    if (d->ready || d->swapchain != VK_NULL_HANDLE
        || d->acquireState.fence != VK_NULL_HANDLE || d->device != VK_NULL_HANDLE
        || d->instance != VK_NULL_HANDLE)
        release();

    if (!supported(rhi))
    {
        d->error = QStringLiteral("FG present: 只支持 Vulkan 后端");
        return false;
    }
    if (surface == VK_NULL_HANDLE)
    {
        d->error = QStringLiteral("FG present: 没有有效的 VkSurfaceKHR");
        return false;
    }

    const auto *handles = static_cast<const QRhiVulkanNativeHandles *>(rhi->nativeHandles());
    if (!handles || handles->dev == VK_NULL_HANDLE || handles->physDev == VK_NULL_HANDLE
        || !handles->inst)
    {
        d->error = QStringLiteral("FG present: QRhi 没有提供完整的 Vulkan 原生句柄");
        return false;
    }
    if (handles->gfxQueue == VK_NULL_HANDLE)
    {
        d->error = QStringLiteral("FG present: QRhi 没有暴露图形队列（gfxQueue 为空）");
        return false;
    }

    d->rhi = rhi;
    d->instance = handles->inst->vkInstance();
    d->physicalDevice = handles->physDev;
    d->device = handles->dev;
    d->queue = handles->gfxQueue;
    d->queueFamily = handles->gfxQueueFamilyIdx;
    d->surface = surface;
    d->extent = extent;
    d->vsync = vsync;
    // 排障通道：强制走无等待信号量的 present，并在提交/呈现前用有界的
    // GPU 空闲 fence 等待此前队列工作完成（不再调用无上限的 vkDeviceWaitIdle）。
    // 用环境变量而不是编译开关，是因为"Qt 到底有没有消费 setQueueSubmitParams"
    // 只有跑起来才知道，需要能不改代码就切过去验证。
    d->forceIdleSync = qEnvironmentVariable("RHINE_FG_PRESENT_SYNC").trimmed().toLower()
                       == QStringLiteral("idle");

    if (!loadProcedures(d.get(), handles->inst))
        return false;

    VkBool32 supportedByQueue = VK_FALSE;
    const VkResult supportResult =
        d->getSurfaceSupport(d->physicalDevice, d->queueFamily, d->surface, &supportedByQueue);
    if (supportResult != VK_SUCCESS || supportedByQueue != VK_TRUE)
    {
        d->error = QStringLiteral("FG present: 图形队列不支持向这个 surface 呈现");
        return false;
    }

    quint32 formatCount = 0;
    if (d->getSurfaceFormats(d->physicalDevice, d->surface, &formatCount, nullptr) != VK_SUCCESS
        || formatCount == 0)
    {
        d->error = QStringLiteral("FG present: surface 没有可用格式");
        return false;
    }
    QVector<VkSurfaceFormatKHR> formats(static_cast<int>(formatCount));
    d->getSurfaceFormats(d->physicalDevice, d->surface, &formatCount, formats.data());
    formats.resize(int(formatCount));

    VkSurfaceFormatKHR chosen = formats.first();
    bool foundPreferred = false;
    for (const VkSurfaceFormatKHR &candidate : formats)
    {
        if ((candidate.format == VK_FORMAT_B8G8R8A8_UNORM
             || candidate.format == VK_FORMAT_R8G8B8A8_UNORM)
            && candidate.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
        {
            chosen = candidate;
            foundPreferred = true;
            break;
        }
    }
    if (!foundPreferred && formats.size() == 1 && formats[0].format == VK_FORMAT_UNDEFINED)
    {
        chosen.format = VK_FORMAT_B8G8R8A8_UNORM;
        chosen.colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    }
    d->format = chosen.format;
    d->colorSpace = chosen.colorSpace;

    quint32 modeCount = 0;
    if (d->getSurfacePresentModes(d->physicalDevice, d->surface, &modeCount, nullptr)
            == VK_SUCCESS
        && modeCount > 0)
    {
        QVector<VkPresentModeKHR> modes(static_cast<int>(modeCount));
        d->getSurfacePresentModes(d->physicalDevice, d->surface, &modeCount, modes.data());
        modes.resize(int(modeCount));

        d->supportedPresentModes.clear();
        for (VkPresentModeKHR mode : modes)
            d->supportedPresentModes << QString::fromLatin1(presentModeLabel(mode));

        d->presentMode = VK_PRESENT_MODE_FIFO_KHR;
        if (!vsync)
        {
            for (VkPresentModeKHR mode : modes)
            {
                if (mode == VK_PRESENT_MODE_MAILBOX_KHR)
                {
                    d->presentMode = mode;
                    break;
                }
            }
            if (d->presentMode == VK_PRESENT_MODE_FIFO_KHR)
            {
                for (VkPresentModeKHR mode : modes)
                {
                    if (mode == VK_PRESENT_MODE_IMMEDIATE_KHR)
                    {
                        d->presentMode = mode;
                        break;
                    }
                }
            }
        }
    }

    if (!createSwapchain(d.get()))
        return false;
    // 交换链先建好，再确保有一个 unsignaled 的 acquire fence。
    if (!d->acquire.ensureFence())
    {
        d->error = QStringLiteral("FG present: 创建 acquire fence 失败（%1）")
                       .arg(int(d->acquire.lastVkResult()));
        d->usable = false;
        return false;
    }

    d->ready = true;
    qInfo().noquote() << "FG present: 已建立" << d->extent << "的交换链，格式"
                      << int(d->format) << "，共" << d->images.size() << "张图像";
    // 启动报告：一次把"这条 Vulkan 呈现链路处在什么配置"讲清楚。
    // 只在初始化/重建时打，正常运行时不会刷屏。
    queryPresentExtensionSupport(d.get(), handles->inst);
    qInfo().noquote() << "FG present 配置:" << describePresentSetup(d.get(), handles->inst);
    return true;
}

void VulkanPresenter::release()
{
    // 释放路径也只做一次有界等待：空提交的 fence 覆盖此前同一队列的所有工作。
    // 超时绝不无限阻塞 GUI 线程；资源在无法确认 GPU 空闲时按既有 held 模式放弃句柄，
    // 交由 QRhi 随后的 vkDestroyDevice 回收。
    bool gpuIdle = false;
    if (d->device != VK_NULL_HANDLE)
        gpuIdle = pollGpuIdle(d.get(), kGpuIdleFirstWaitNs);

    // held 且 fence 仍未 signal：整套 swapchain/views/renderDone/fence 都放弃句柄，
    // 不 reset、不 destroy，交由 vkDestroyDevice 回收。非 held 时空闲的 acquireFence
    // 与交换链资源正常销毁；held 只有 wait(0)==SUCCESS 且 reset 成功才允许销毁。
    const bool wasHeld = d->acquireState.held;
    bool disposeResources = true;
    VkFence acquireFence = d->acquireState.fence;
    if (acquireFence != VK_NULL_HANDLE)
    {
        if (wasHeld)
        {
            disposeResources = d->acquire.fenceReleasedForDispose();
            if (disposeResources && d->resetFences && d->destroyFence
                && d->device != VK_NULL_HANDLE)
            {
                if (d->resetFences(d->device, 1, &acquireFence) == VK_SUCCESS)
                    d->destroyFence(d->device, acquireFence, nullptr);
                else
                    disposeResources = false;
            }
            else
            {
                disposeResources = false;
            }
        }
        else if (d->destroyFence && d->device != VK_NULL_HANDLE)
        {
            // 非 held：fence 已空闲且 unsignaled，不涉及未完成的 acquire 或 queue 工作，
            // 可以直接销毁。
            d->destroyFence(d->device, acquireFence, nullptr);
        }
    }

    if (disposeResources && gpuIdle && d->device != VK_NULL_HANDLE)
        destroySwapchainObjects(d.get());

    // 探针 fence 只有在已确认完成/重置后才可销毁；仍在飞时放弃句柄。
    if (d->idleFence != VK_NULL_HANDLE)
    {
        if (!d->idleProbePending && d->destroyFence && d->device != VK_NULL_HANDLE)
            d->destroyFence(d->device, d->idleFence, nullptr);
        d->idleFence = VK_NULL_HANDLE;
    }
    d->idleProbePending = false;
    d->gpuIdleConfirmed = false;
    d->gpuSubmissions = 0;
    d->idleProbeSubmission = 0;

    // 无论是否放弃资源，都清掉本对象的句柄与使用标记，避免重复销毁或再次使用。
    d->acquireState = RhineVulkanAcquire::State{};
    d->acquiredFramePending = false;
    d->lastImageIndex = 0;
    d->swapchainMayBeRetired = false;
    d->pendingRecreate = false;
    d->pendingRecreateExtent = QSize();
    d->rebuiltAfterHeld = false;

    d->hasPending = false;
    d->pendingFrame = Frame{};
    d->paramsInstalled = false;
    d->params = {};
    d->ready = false;
    d->usable = false;
    d->needsRecreate = false;
    d->swapchain = VK_NULL_HANDLE;
    d->images.clear();
    d->views.clear();
    d->renderDone.clear();
    d->pendingViews.clear();
    d->pendingSemaphores.clear();
    d->lastPresentNs.clear();
    d->device = VK_NULL_HANDLE;
    d->physicalDevice = VK_NULL_HANDLE;
    d->queue = VK_NULL_HANDLE;
    d->surface = VK_NULL_HANDLE;
    d->instance = VK_NULL_HANDLE;
    d->rhi = nullptr;
}

bool VulkanPresenter::resize(QSize extent, bool force)
{
    d->error.clear();
    if (!d->ready)
    {
        d->error = QStringLiteral("FG present: 交换链还没有初始化");
        return false;
    }
    if (!extent.isValid() || extent.width() <= 0 || extent.height() <= 0)
    {
        d->error = QStringLiteral("FG present: 无效的新尺寸");
        return false;
    }

    const bool sameExtent = (extent == d->extent);
    const bool hasSwapchain = (d->swapchain != VK_NULL_HANDLE);
    // held 归还后已按 pendingRecreateExtent 建好新链，但那张归还的旧图已经销毁，
    // 需要由 PresentationShell 的 recreate 流程再调用一次 resize(force=true)。
    // 这里只确认并消费标记，让 backend 为新链重建包装目标，不重复建链。
    if (d->rebuiltAfterHeld && force && !d->acquireState.held && d->usable && sameExtent
        && !d->needsRecreate && !d->pendingRecreate)
    {
        d->rebuiltAfterHeld = false;
        return true;
    }

    const RhineVulkanAcquire::ResizePlan plan = RhineVulkanAcquire::Machine<
        PresenterAcquireOps>::planResize(d->acquireState.held, force, sameExtent, d->usable,
                                         hasSwapchain);
    if (plan == RhineVulkanAcquire::ResizePlan::DeferUntilHeldReturned)
    {
        // held 时不得销毁/重建交换链：旧链上仍有尚未归还的 image，销毁它违反
        // VUID-vkDestroySwapchainKHR-swapchain-01282。只记下（并合并到最新的）目标
        // 尺寸，等 acquire 确认 fence signal 后再重建。
        d->pendingRecreate = true;
        d->pendingRecreateExtent = extent;
        return true;
    }

    // 之前因 GPU 未在首轮有界等待内空闲而推迟的重建：先重试完成它（合并最新尺寸）。
    // 未就绪时返回 true 保持旧目标不变，由后续 resize/acquire 重试，不阻塞 GUI。
    // 先消费可能存在的延后呈现：它仍绑定旧链，必须在销毁旧链之前提交。
    flushDeferredPresent();
    if (d->pendingRecreate)
    {
        d->pendingRecreateExtent = extent;
        d->needsRecreate = false;
        if (completePendingRecreate(d.get(),
                                    d->idleProbePending ? 0 : kGpuIdleFirstWaitNs))
            return true;
        return d->error.isEmpty();
    }

    if (plan == RhineVulkanAcquire::ResizePlan::NoOp)
        return true;

    // 重建会销毁旧交换链上的 view/renderDone；先确保此前队列提交（含刚被消费的
    // 延后呈现）都已完成。第一次探针最多等 20ms，之后只非阻塞轮询，不无限挂起。
    if (!pollGpuIdle(d.get(), d->idleProbePending ? 0 : kGpuIdleFirstWaitNs))
    {
        if (!d->error.isEmpty())
            return false;
        // 目标已记入 pending，避免 acquire 因旧的 needsRecreate 立即返回 OutOfDate
        // 而触发外层重建计数；后续统一由 pendingRecreate 路径完成重建。
        d->needsRecreate = false;
        d->pendingRecreate = true;
        d->pendingRecreateExtent = extent;
        return true;
    }

    const QSize previous = d->extent;
    d->extent = extent;
    d->needsRecreate = false;
    d->pendingRecreate = false;
    d->rebuiltAfterHeld = false;

    // 上一次 vkCreateSwapchainKHR 失败/放弃后旧链可能已被驱动 retire：先销毁并清空，
    // 本次绝不能把已 retire 的链再次作为 oldSwapchain。
    if (d->swapchainMayBeRetired && d->swapchain != VK_NULL_HANDLE)
        destroySwapchainObjects(d.get());

    // 旧交换链上的帧与提交参数随本次重建失效。
    d->acquiredFramePending = false;
    d->paramsInstalled = false;
    d->params = {};

    if (!createSwapchain(d.get()))
    {
        // 失败一律标为不可用，并恢复旧尺寸；后续 resize 可重试。
        d->usable = false;
        d->extent = previous;
        return false;
    }

    // acquireFence 在 init 创建一次，非 held 重建跨链复用空闲的 unsignaled fence；
    // 只有 fence 意外缺失（如部分初始化失败重试）时才补建。
    if (!d->acquire.ensureFence())
    {
        d->error = QStringLiteral("FG present: 重建后缺少可用的 acquire fence（%1）")
                       .arg(int(d->acquire.lastVkResult()));
        d->usable = false;
        return false;
    }

    // 不做后台周期性 held 重建：恢复依赖 Expose/Resize/Show 事件触发本次 resize；
    // 遮挡期间 acquire 只做非阻塞 fence 轮询。
    return true;
}

bool VulkanPresenter::confirmGpuIdle(int timeoutMs)
{
    if (!d->ready || d->device == VK_NULL_HANDLE || d->queue == VK_NULL_HANDLE)
        return true;
    const quint64 waitNs = timeoutMs > 0 ? quint64(timeoutMs) * 1'000'000ull : 0;
    return pollGpuIdle(d.get(), waitNs);
}

void VulkanPresenter::abandon()
{
    // 不调用任何驱动等待或销毁：GPU 状态未知时由进程回收整套句柄。
    d->acquireState = RhineVulkanAcquire::State{};
    d->acquiredFramePending = false;
    d->lastImageIndex = 0;
    d->swapchainMayBeRetired = false;
    d->pendingRecreate = false;
    d->pendingRecreateExtent = QSize();
    d->rebuiltAfterHeld = false;
    d->hasPending = false;
    d->pendingFrame = Frame{};
    d->paramsInstalled = false;
    d->params = {};
    d->ready = false;
    d->usable = false;
    d->needsRecreate = false;
    d->swapchain = VK_NULL_HANDLE;
    d->images.clear();
    d->views.clear();
    d->renderDone.clear();
    d->pendingViews.clear();
    d->pendingSemaphores.clear();
    d->lastPresentNs.clear();
    d->idleFence = VK_NULL_HANDLE;
    d->idleProbePending = false;
    d->gpuIdleConfirmed = false;
    d->gpuSubmissions = 0;
    d->idleProbeSubmission = 0;
    d->device = VK_NULL_HANDLE;
    d->physicalDevice = VK_NULL_HANDLE;
    d->queue = VK_NULL_HANDLE;
    d->surface = VK_NULL_HANDLE;
    d->instance = VK_NULL_HANDLE;
    d->rhi = nullptr;
    d->error.clear();
}

VulkanPresenter::AcquireResult VulkanPresenter::acquire(Frame *out)
{
    d->error.clear();
    if (!out)
        return AcquireResult::Error;
    *out = Frame{};

    if (!d->ready || d->swapchain == VK_NULL_HANDLE || !d->usable)
    {
        d->error = QStringLiteral("FG present: 交换链不可用");
        return AcquireResult::OutOfDate;
    }

    // 先把上一次延后的呈现消费掉：它仍对应上一次 acquire 的图像，必须在清标记前 present。
    if (d->hasPending)
        flushDeferredPresent();
    // 延后帧已消费；从这里开始，上一次返回的帧不再是"最近一次成功 acquire"。
    d->acquiredFramePending = false;
    if (d->pendingRecreate && !d->acquireState.held)
    {
        if (completePendingRecreate(d.get(),
                                    d->idleProbePending ? 0 : kGpuIdleFirstWaitNs))
            return AcquireResult::Recovered;
        if (!d->error.isEmpty())
            return AcquireResult::OutOfDate;
        return AcquireResult::Timeout;
    }
    if (!d->acquireState.held && d->needsRecreate)
        return AcquireResult::OutOfDate;

    quint32 imageIndex = 0;
    bool suboptimal = false;
    const RhineVulkanAcquire::Result acquired =
        d->acquire.acquire(monotonicNs(), &imageIndex, &suboptimal);
    const VkResult vkResult = d->acquire.lastVkResult();

    if (acquired == RhineVulkanAcquire::Result::Timeout)
    {
        if (d->acquireState.held)
        {
            if (!d->acquireState.heldWarningLogged)
            {
                d->acquireState.heldWarningLogged = true;
                qWarning().noquote()
                    << "FG present: acquire 图像" << imageIndex << "等待"
                    << (RhineVulkanAcquire::kImageFreeWaitNs / 1'000'000ull)
                    << "ms 未就绪，进入 held（本帧不渲染、不呈现、不提交队列）";
            }
            d->error = QStringLiteral("FG present: 等待图像可用超时（held image %1）")
                           .arg(imageIndex);
        }
        else
        {
            // vkAcquireNextImageKHR 未分配 image（VK_TIMEOUT / VK_NOT_READY）：
            // fence 保持 unsignaled，可直接供下一次 acquire 复用。
            d->error = QStringLiteral("FG present: 等不到可用交换链图像（窗口可能最小化，%1）")
                           .arg(int(vkResult));
        }
        return AcquireResult::Timeout;
    }

    using AcquireMachine = RhineVulkanAcquire::Machine<PresenterAcquireOps>;
    auto setAcquireError = [&](const QString &fallback) {
        switch (d->acquire.lastErrorOp())
        {
        case AcquireMachine::ErrorOp::AcquireNextImage:
            d->error = QStringLiteral("FG present: vkAcquireNextImageKHR 失败（%1）")
                           .arg(int(vkResult));
            break;
        case AcquireMachine::ErrorOp::WaitFence:
            d->error = QStringLiteral("FG present: 等待 acquire fence 失败（%1）")
                           .arg(int(vkResult));
            break;
        case AcquireMachine::ErrorOp::ResetFence:
            d->error = QStringLiteral("FG present: 重置 acquire fence 失败（%1）")
                           .arg(int(vkResult));
            break;
        case AcquireMachine::ErrorOp::CreateFence:
            d->error = QStringLiteral("FG present: 创建 acquire fence 失败（%1）")
                           .arg(int(vkResult));
            break;
        case AcquireMachine::ErrorOp::MissingFence:
            d->error = QStringLiteral("FG present: 缺少可用的 acquire fence（%1）")
                           .arg(int(vkResult));
            break;
        case AcquireMachine::ErrorOp::None:
        default:
            d->error = fallback;
            break;
        }
    };

    if (acquired == RhineVulkanAcquire::Result::OutOfDate)
    {
        d->needsRecreate = true;
        return AcquireResult::OutOfDate;
    }
    if (acquired == RhineVulkanAcquire::Result::SurfaceLost)
    {
        d->needsRecreate = true;
        d->error = QStringLiteral("FG present: surface 已丢失，需要重建（%1）")
                       .arg(int(vkResult));
        return AcquireResult::Error;
    }
    if (acquired == RhineVulkanAcquire::Result::Error)
    {
        // 包含 DEVICE_LOST、held 轮询/重置失败、fence 创建失败等；lastError 必含
        // VkResult 数值，不崩溃也不忙等。若已进入 held，仍只走阻塞度为 0 的轮询。
        setAcquireError(QStringLiteral("FG present: fence-only acquire 失败（%1）")
                            .arg(int(vkResult)));
        if (!d->acquireState.held || d->acquireState.heldWarningLogged)
            return AcquireResult::Error;
        d->acquireState.heldWarningLogged = true;
        qWarning().noquote() << "FG present: acquire 图像" << imageIndex
                             << QStringLiteral("未能确认可用，进入 held（%1）").arg(int(vkResult));
        return AcquireResult::Error;
    }

    if (suboptimal)
        d->needsRecreate = true;

    if (acquired == RhineVulkanAcquire::Result::HeldFrame)
    {
        const quint64 waitedMs = d->acquire.lastHeldWaitNs() / 1'000'000ull;
        qInfo().noquote() << "FG present: held 图像" << imageIndex << "已归还，恢复呈现（等待"
                          << waitedMs << "ms）";

        if (d->pendingRecreate)
        {
            // fence 已确认 signal 并 reset，held 已清；此刻才允许销毁旧链。重建前仍
            // 有界确认此前队列工作（含本帧之前的提交）完成；未就绪则保留 pending，
            // 稍后由后续 resize/acquire 重试，不阻塞 GUI 线程。
            if (completePendingRecreate(d.get(),
                                        d->idleProbePending ? 0 : kGpuIdleFirstWaitNs))
                return AcquireResult::Recovered;
            if (!d->error.isEmpty())
            {
                // createSwapchain 已设 usable=false/lastError；后续 resize 可重试。
                return AcquireResult::OutOfDate;
            }
            return AcquireResult::Timeout;
        }
    }

    if (int(imageIndex) >= d->images.size() || int(imageIndex) >= d->views.size())
    {
        d->error = QStringLiteral("FG present: acquire 返回了越界的图像索引");
        return AcquireResult::Error;
    }

    d->lastImageIndex = imageIndex;
    d->acquiredFramePending = true;
    out->imageIndex = imageIndex;
    out->image = d->images[int(imageIndex)];
    out->view = d->views[int(imageIndex)];
    return suboptimal ? AcquireResult::Suboptimal : AcquireResult::Ok;
}

bool VulkanPresenter::installSubmitParams(QRhi *rhi, const Frame &frame)
{
    d->error.clear();
    if (!d->ready || !rhi)
    {
        d->error = QStringLiteral("FG present: 注入提交参数前没有可用的交换链");
        return false;
    }
    if (d->paramsInstalled)
    {
        // 前一次注入的提交参数尚未被 present 消费：此时覆盖 QRhi 的参数会丢失
        // 上一次的 signalSemaphore 交接，拒绝重复注入并保留现状。
        d->error = QStringLiteral("FG present: 提交参数尚未被 present 消费，拒绝重复注入");
        return false;
    }
    if (!d->acquiredFramePending || frame.imageIndex != d->lastImageIndex)
    {
        d->error = QStringLiteral("FG present: 注入的帧与最近一次成功 acquire 不匹配或已被消费");
        return false;
    }
    if (int(frame.imageIndex) >= d->renderDone.size())
    {
        d->error = QStringLiteral("FG present: 注入帧的 renderDone 索引越界");
        return false;
    }

    if (d->forceIdleSync)
    {
        // 排障通道：不注入信号量，present 会在有界 GPU 空闲 fence 确认队列
        // 工作完成后再呈现。
        noteGpuWorkSubmitted(d.get());
        d->paramsInstalled = true;
        return true;
    }

    // fence-only acquire 之后没有 acquire semaphore 可等：Qt 的渲染提交直接开始，
    // 只在完成后 signal 本图对应的 renderDone，供 present 等待。
    d->params = QRhiVulkanQueueSubmitParams{};
    d->params.waitSemaphoreCount = 0;
    d->params.waitSemaphores = nullptr;
    d->params.signalSemaphoreCount = 1;
    d->params.signalSemaphores = &d->renderDone[int(frame.imageIndex)];
    // present 由本类自己做，不需要 QRhi 帮忙挂 present 等待信号量。
    d->params.presentWaitSemaphoreCount = 0;
    d->params.presentWaitSemaphores = nullptr;

    rhi->setQueueSubmitParams(&d->params);
    noteGpuWorkSubmitted(d.get());
    d->paramsInstalled = true;
    return true;
}

bool VulkanPresenter::present(const Frame &frame, bool *needsRecreate)
{
    d->error.clear();
    if (needsRecreate)
        *needsRecreate = false;
    if (!d->ready || d->swapchain == VK_NULL_HANDLE || !d->usable)
    {
        d->error = QStringLiteral("FG present: 交换链不可用");
        return false;
    }
    if (!d->acquiredFramePending || frame.imageIndex != d->lastImageIndex)
    {
        // 只接受最近一次成功 acquire 返回且尚未消费的帧；校验失败不得动其标记。
        d->error = QStringLiteral("FG present: 呈现的帧不是本次成功 acquire 的图像或已被消费");
        return false;
    }
    // 校验通过即视为本次 acquire 已消费：无论随后呈现成功、OutOfDate、SurfaceLost
    // 或其它失败，都不能把这帧留给下一次 present；同时令重复 install 被拒绝。
    d->acquiredFramePending = false;
    if (int(frame.imageIndex) >= d->renderDone.size())
    {
        d->error = QStringLiteral("FG present: 图像索引越界");
        return false;
    }

    // 只有真的把 renderDone 注入给 Qt 的提交，才能等它；否则这个信号量永远不会
    // 有信号，present 会在驱动里挂死。两种情况都退回设备空闲同步，画面正确、
    // 代价是这一帧掉到同步节奏。
    const bool waitOnRenderDone = d->paramsInstalled && !d->forceIdleSync;
    if (!waitOnRenderDone && !d->forceIdleSync && !d->warnedIdleFallback)
    {
        // 走到这里说明 installSubmitParams() 没成功（图像索引不匹配等）：present 只能等
        // 整个 VkDevice 排空，单次 50ms 级，帧生成会退化到同步节奏。以前这条路径完全
        // 静默，排障时只能看到"上屏 55ms"却查不到原因，所以至少要留下一条日志。
        d->warnedIdleFallback = true;
        qWarning().noquote() << "FG present: 本帧未注入提交参数，退回有界 GPU 空闲 fence 等待"
                             << d->error;
    }
    if (!waitOnRenderDone)
    {
        // 用空提交的 fence 覆盖此前队列提交（含本帧 QRhi 渲染），只做有界等待；
        // GPU 未在时限内完成时取消本帧呈现并返回错误，不把 GUI 线程永久挂起。
        if (!pollGpuIdle(d.get(), d->idleProbePending ? 0 : kGpuIdleFirstWaitNs))
        {
            d->paramsInstalled = false;
            d->params = {};
            d->needsRecreate = true;
            if (d->error.isEmpty())
                d->error = QStringLiteral("FG present: GPU 未在有界等待内完成，取消本帧呈现");
            return false;
        }
    }

    VkPresentInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    info.waitSemaphoreCount = waitOnRenderDone ? 1u : 0u;
    info.pWaitSemaphores = waitOnRenderDone ? &d->renderDone[int(frame.imageIndex)] : nullptr;
    info.swapchainCount = 1;
    info.pSwapchains = &d->swapchain;
    info.pImageIndices = &frame.imageIndex;

    // queuePresent 也是一次队列提交；使空闲确认失效，下一次需要重建时重新探测。
    noteGpuWorkSubmitted(d.get());
    const VkResult result = d->queuePresent(d->queue, &info);
    d->paramsInstalled = false;
    if (result == VK_ERROR_OUT_OF_DATE_KHR)
    {
        d->needsRecreate = true;
        if (needsRecreate)
            *needsRecreate = true;
        return false;
    }
    if (result == VK_ERROR_SURFACE_LOST_KHR)
    {
        d->needsRecreate = true;
        d->error = QStringLiteral("FG present: surface 已丢失");
        if (needsRecreate)
            *needsRecreate = true;
        return false;
    }
    if (result == VK_SUBOPTIMAL_KHR)
    {
        // Suboptimal 只表示"这张图已经呈现出去，但交换链不再最优"（常见于窗口尺寸刚变）。
        // 为此整链重建（有界 GPU 空闲等待 + 5 张 image/view/semaphore + 全部纹理与管线）代价
        // 太高，而且重建本身会再吃几帧——实测 gapP50 26ms 与均值 52ms 的双峰就是它造成的。
        // 真正的重建交给 VK_ERROR_OUT_OF_DATE_KHR 与窗口的 Resize/Expose 事件。
        if (!d->warnedSuboptimal)
        {
            d->warnedSuboptimal = true;
            qWarning().noquote() << "FG present: 交换链 suboptimal（继续使用，等 OutOfDate 或窗口事件再重建）";
        }
        // 呈现已提交，本次 acquire 的帧已被消费。
        d->acquiredFramePending = false;
        notePresentedImage(d.get(), frame.imageIndex);
        return true;
    }
    if (result != VK_SUCCESS)
    {
        d->error = QStringLiteral("FG present: vkQueuePresentKHR 失败（%1）").arg(int(result));
        return false;
    }
    // 呈现已提交，本次 acquire 的帧已被消费。
    d->acquiredFramePending = false;
    notePresentedImage(d.get(), frame.imageIndex);
    return true;
}

bool VulkanPresenter::presentDeferred(const Frame &frame)
{
    if (d->hasPending)
        flushDeferredPresent();
    d->pendingFrame = frame;
    d->hasPending = true;
    return true;
}

bool VulkanPresenter::flushDeferredPresent()
{
    if (!d->hasPending)
        return true;
    const Frame frame = d->pendingFrame;
    d->hasPending = false;
    return present(frame, nullptr);
}

bool VulkanPresenter::ready() const
{
    return d->ready;
}

QSize VulkanPresenter::extent() const
{
    return d->extent;
}

quint64 VulkanPresenter::swapchainGeneration() const
{
    return d->swapchainGeneration;
}

quint64 VulkanPresenter::gpuIdleProbeCount() const
{
    return d->gpuIdleWaitCount;
}

VkFormat VulkanPresenter::colorFormat() const
{
    return d->format;
}

quint32 VulkanPresenter::imageCount() const
{
    return quint32(d->images.size());
}

QString VulkanPresenter::presentModeName() const
{
    // 这个字符串会直接显示在性能面板上，所以用 Vulkan 的正式名字，方便和
    // 外部工具（vulkaninfo / vkcube --present_mode）的输出对齐。
    switch (d->presentMode)
    {
    case VK_PRESENT_MODE_MAILBOX_KHR:
        return QStringLiteral("MAILBOX");
    case VK_PRESENT_MODE_IMMEDIATE_KHR:
        return QStringLiteral("IMMEDIATE");
    case VK_PRESENT_MODE_FIFO_RELAXED_KHR:
        return QStringLiteral("FIFO_RELAXED");
#ifdef VK_PRESENT_MODE_FIFO_LATEST_READY_KHR
    case VK_PRESENT_MODE_FIFO_LATEST_READY_KHR:
        return QStringLiteral("FIFO_LATEST_READY");
#endif
    case VK_PRESENT_MODE_FIFO_KHR:
        return QStringLiteral("FIFO");
    default:
        return QStringLiteral("UNKNOWN");
    }
}

double VulkanPresenter::imageReuseMs() const
{
    return d->imageReuseMs;
}

VkImage VulkanPresenter::imageAt(quint32 index) const
{
    return index < quint32(d->images.size()) ? d->images.at(int(index)) : VK_NULL_HANDLE;
}

quint32 VulkanPresenter::indexOf(VkImage image) const
{
    for (int i = 0; i < d->images.size(); ++i) {
        if (d->images.at(i) == image)
            return quint32(i);
    }
    return UINT32_MAX;
}

QString VulkanPresenter::lastError() const
{
    return d->error;
}
