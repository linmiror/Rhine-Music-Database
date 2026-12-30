// FG 闸门探针：验证两件决定 FSR3 帧生成架构成败的事实。
//
//   检查 A（方案文档 §5.1）：QRhi::setQueueSubmitParams() 是否对
//   QQuickRenderControl::endFrame() 触发的那次 offscreen 提交生效。
//   不生效就只能退回 QRhi::finish() 硬同步，FG 的流水线收益会被吃光。
//
//   检查 B（方案文档 §4.2）：应用自建的 VkSurfaceKHR（来自可见 QWindow）能否在
//   QRhi 创建的 VkDevice 上建交换链并 acquire。这决定"共享一个 device"这条路线是否成立。
//
// 这个探针不依赖应用代码（检查 B 会链接 VulkanPresenter 的目标源），因此可以单独构建、
// 单独运行；它需要真实 GPU 与显示服务，**不进 CTest 默认集**（CI runner 没有 GPU）。
//
// 退出码：0 两项都通过；10/11 实例或 QRhi 创建失败；20 检查 A 失败；21 检查 A 超时；
//         30 检查 B 失败。标准输出以 "GATE-A:" / "GATE-B:" 前缀给出可 grep 的结论。
// 扩展循环（检查 B 之后）：40 离屏目标失败；41 init 失败；42 固定循环失败；43 resize 失败；
//         44 resize 循环失败；45 deferred present 失败；46 release 未清 ready；
//         47 窗口最小化后恢复失败；48 surface 丢失。

#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickGraphicsDevice>
#include <QQuickItem>
#include <QQuickRenderControl>
#include <QQuickRenderTarget>
#include <QQuickWindow>
#include <QColor>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QSize>
#include <QTimer>
#include <QVulkanFunctions>
#include <QVulkanInstance>
#include <QWindow>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>
#include <rhi/qrhi.h>

#if RHINE_FFX_VK_AVAILABLE
#include "fg/VulkanPresenter.h"
#endif

namespace {

constexpr int kProbeSize = 64;
constexpr quint64 kSemaphoreTimeoutNs = 2'000'000'000ull; // 2 秒

int fail(int code, const char *message)
{
    std::fprintf(stderr, "GATE: FAIL %s\n", message);
    std::fflush(stderr);
    return code;
}

/// 检查 A：把信号量注入离屏帧的提交，再用带超时的等待确认它真的被 signal。
int probeQueueSubmitParams(QRhi *rhi, QVulkanInstance *instance)
{
    const auto *handles = static_cast<const QRhiVulkanNativeHandles *>(rhi->nativeHandles());
    if (!handles || handles->dev == VK_NULL_HANDLE)
        return fail(10, "QRhi 没有给出 VkDevice 原生句柄");

    std::fprintf(stderr, "PROBE: construct control/window\n");
    QQuickRenderControl control;
    QQuickWindow window(&control);
    window.setGraphicsDevice(QQuickGraphicsDevice::fromRhi(rhi));
    window.setColor(Qt::black);
    window.resize(kProbeSize, kProbeSize);
    std::fprintf(stderr, "PROBE: control initialize\n");
    if (!control.initialize())
        return fail(11, "QQuickRenderControl::initialize() 失败");
    if (control.rhi() != rhi)
        return fail(12, "QQuickRenderControl 没有复用传入的 QRhi");

    QRhiTexture *texture =
        rhi->newTexture(QRhiTexture::RGBA8, QSize(kProbeSize, kProbeSize), 1,
                        QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource);
    if (!texture->create())
        return fail(13, "离屏颜色纹理创建失败");
    std::unique_ptr<QRhiTexture> textureGuard(texture);
    std::unique_ptr<QRhiTextureRenderTarget> target(
        rhi->newTextureRenderTarget({QRhiColorAttachment(texture)}));
    // 没有 render pass descriptor 的纹理渲染目标 create() 会在 Qt 内部空指针崩溃。
    QRhiRenderPassDescriptor *renderPass = target->newCompatibleRenderPassDescriptor();
    if (!renderPass)
        return fail(14, "render pass 描述符创建失败");
    target->setRenderPassDescriptor(renderPass);
    if (!target->create())
        return fail(14, "离屏渲染目标创建失败");
    window.setRenderTarget(QQuickRenderTarget::fromRhiRenderTarget(target.get()));

    std::fprintf(stderr, "PROBE: load qml\n");
    QQmlEngine engine;
    QQmlComponent component(&engine);
    component.setData(R"(
import QtQuick
Item {
    width: 64
    height: 64
    Rectangle { anchors.fill: parent; color: "#d02020" }
})",
                      QUrl(QStringLiteral("qrc:/fg-gate-probe.qml")));
    QObject *root = component.create();
    if (!root)
        return fail(15, "探针 QML 根对象创建失败");
    auto *item = qobject_cast<QQuickItem *>(root);
    if (!item)
        return fail(16, "探针 QML 根节点不是 Item");
    item->setParentItem(window.contentItem());
    item->setSize(QSizeF(kProbeSize, kProbeSize));

    QVulkanDeviceFunctions *deviceFunctions = instance->deviceFunctions(handles->dev);
    if (!deviceFunctions)
        return fail(17, "拿不到设备级 Vulkan 函数表");

    VkSemaphoreCreateInfo semaphoreInfo{};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkSemaphore semaphore = VK_NULL_HANDLE;
    if (deviceFunctions->vkCreateSemaphore(handles->dev, &semaphoreInfo, nullptr, &semaphore) !=
        VK_SUCCESS)
        return fail(19, "信号量创建失败");

    QRhiVulkanQueueSubmitParams submit{};
    submit.signalSemaphoreCount = 1;
    submit.signalSemaphores = &semaphore;

    std::fprintf(stderr, "PROBE: render frame\n");
    control.polishItems();
    control.beginFrame();
    if (!control.commandBuffer())
        return fail(18, "beginFrame() 没有拿到 command buffer");
    control.sync();
    control.render();
    // 关键：在 endFrame() 之前挂上参数，让 Qt 的下一次 vkQueueSubmit 带上这个信号量。
    rhi->setQueueSubmitParams(&submit);
    control.endFrame();

    std::fprintf(stderr, "PROBE: endFrame done, waiting semaphore\n");
    // vkWaitSemaphores 只能等 timeline 信号量，而 Qt 注入点用的是 binary 信号量；
    // 用 Vulkan 1.0 就能做的办法判定：自己发一次"等待该信号量"的空提交，配一个围栏，
    // 带超时等围栏。围栏在 2 秒内被 signal ⇒ 说明 Qt 的提交确实 signal 了这个信号量。
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    if (deviceFunctions->vkCreateFence(handles->dev, &fenceInfo, nullptr, &fence) != VK_SUCCESS)
        return fail(20, "围栏创建失败");

    VkSubmitInfo submitInfo{};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.waitSemaphoreCount = 1;
    submitInfo.pWaitSemaphores = &semaphore;
    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    submitInfo.pWaitDstStageMask = &waitStage;
    const VkResult submitted =
        deviceFunctions->vkQueueSubmit(handles->gfxQueue, 1, &submitInfo, fence);
    VkResult waited = VK_ERROR_UNKNOWN;
    if (submitted == VK_SUCCESS)
        waited = deviceFunctions->vkWaitForFences(handles->dev, 1, &fence, VK_TRUE,
                                                  kSemaphoreTimeoutNs);
    deviceFunctions->vkDestroyFence(handles->dev, fence, nullptr);
    deviceFunctions->vkDestroySemaphore(handles->dev, semaphore, nullptr);
    if (waited == VK_SUCCESS) {
        std::printf("GATE-A: PASS setQueueSubmitParams 对 offscreen 提交生效（信号量在 2 秒内被 signal）\n");
        return 0;
    }
    if (waited == VK_TIMEOUT) {
        std::printf("GATE-A: FAIL-TIMEOUT 信号量未被 signal，注入对离屏帧不生效\n");
        return 21;
    }
    std::printf("GATE-A: FAIL vkWaitSemaphores 返回 %d\n", int(waited));
    return 20;
}

#if RHINE_FFX_VK_AVAILABLE
/// 检查 B：用可见 QWindow 的 surface 在共享 device 上建交换链并 acquire/present 一次。
int probeSwapchain(QRhi *rhi, QVulkanInstance *instance, QWindow *window)
{
    VulkanPresenter presenter;
    if (!VulkanPresenter::supported(rhi))
        return fail(29, "VulkanPresenter::supported() 认为当前 QRhi 不可用");

    const QSize extent(640, 360);
    window->resize(extent);
    window->show();
    // Wayland 下 surface 要等窗口真正 expose（提交了一次缓冲）之后才存在，
    // 只 create() 不转事件循环会拿到 VK_NULL_HANDLE。
    QElapsedTimer exposeClock;
    exposeClock.start();
    while (!window->isExposed() && exposeClock.elapsed() < 3000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    std::fprintf(stderr, "PROBE: exposed=%d\n", int(window->isExposed()));
    const VkSurfaceKHR surface = QVulkanInstance::surfaceForWindow(window);
    if (surface == VK_NULL_HANDLE)
        return fail(30, "QWindow 没有产出 VkSurfaceKHR");

    if (!presenter.init(rhi, surface, extent, false)) {
        std::fprintf(stderr, "GATE-B: init 失败：%s\n", qPrintable(presenter.lastError()));
        return fail(31, "VulkanPresenter::init() 失败");
    }

    VulkanPresenter::Frame frame;
    const auto acquired = presenter.acquire(&frame);
    if (acquired != VulkanPresenter::AcquireResult::Ok &&
        acquired != VulkanPresenter::AcquireResult::Suboptimal) {
        std::fprintf(stderr, "GATE-B: acquire 失败：%s\n", qPrintable(presenter.lastError()));
        return fail(32, "交换链 acquire 失败");
    }
    bool recreate = false;
    if (!presenter.present(frame, &recreate)) {
        std::fprintf(stderr, "GATE-B: present 失败：%s\n", qPrintable(presenter.lastError()));
        return fail(33, "交换链 present 失败");
    }
    std::printf("GATE-B: PASS 共享 device 上建链成功（%ux%u，%u 张图，格式 %d）\n",
                unsigned(extent.width()), unsigned(extent.height()), presenter.imageCount(),
                int(presenter.colorFormat()));
    presenter.release();
    Q_UNUSED(instance);
    return 0;
}

struct FramePhaseStats
{
    int requested = 0;
    int completed = 0;
    int attempts = 0;
    int acquireOk = 0;
    int acquireSuboptimal = 0;
    int acquireOutOfDate = 0;
    int acquireTimeout = 0;
    int acquireError = 0;
    int anomalies = 0;
    int renderFailures = 0;
    int installFailures = 0;
    int endFailures = 0;
    int presentFailures = 0;
    std::vector<double> acquireUs;
    std::vector<double> renderUs;
    std::vector<double> installUs;
    std::vector<double> endUs;
    std::vector<double> presentUs;
    std::vector<double> totalUs;
};

static double elapsedUs(std::chrono::steady_clock::time_point from,
                        std::chrono::steady_clock::time_point to)
{
    return std::chrono::duration<double, std::micro>(to - from).count();
}

static double averageUs(const std::vector<double> &values)
{
    if (values.empty())
        return 0.0;
    double sum = 0.0;
    for (double value : values)
        sum += value;
    return sum / double(values.size());
}

static double p95Us(std::vector<double> values)
{
    if (values.empty())
        return 0.0;
    std::sort(values.begin(), values.end());
    const size_t rank = size_t(std::ceil(0.95 * double(values.size())));
    const size_t index = rank == 0 ? 0 : std::min(rank - 1, values.size() - 1);
    return values[index];
}

static const char *acquireResultName(VulkanPresenter::AcquireResult result)
{
    switch (result) {
    case VulkanPresenter::AcquireResult::Ok:
        return "Ok";
    case VulkanPresenter::AcquireResult::Suboptimal:
        return "Suboptimal";
    case VulkanPresenter::AcquireResult::OutOfDate:
        return "OutOfDate";
    case VulkanPresenter::AcquireResult::Timeout:
        return "Timeout";
    case VulkanPresenter::AcquireResult::Error:
        return "Error";
    }
    return "Unknown";
}

static void pumpFor(int ms)
{
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

static void printPhaseStats(const QByteArray &phase, const FramePhaseStats &s)
{
    std::printf("LOOP: phase=%s requested=%d completed=%d attempts=%d acquire_ok=%d "
                "acquire_suboptimal=%d acquire_outofdate=%d acquire_timeout=%d "
                "acquire_error=%d anomalies=%d render_failures=%d install_failures=%d "
                "end_failures=%d present_failures=%d\n",
                phase.constData(), s.requested, s.completed, s.attempts, s.acquireOk,
                s.acquireSuboptimal, s.acquireOutOfDate, s.acquireTimeout, s.acquireError,
                s.anomalies, s.renderFailures, s.installFailures, s.endFailures,
                s.presentFailures);
    if (!s.totalUs.empty()) {
        std::printf("PERF: phase=%s frames=%d acquire_avg_us=%.3f acquire_p95_us=%.3f "
                    "render_avg_us=%.3f render_p95_us=%.3f install_avg_us=%.3f "
                    "install_p95_us=%.3f end_avg_us=%.3f end_p95_us=%.3f "
                    "present_avg_us=%.3f present_p95_us=%.3f total_avg_us=%.3f "
                    "total_p95_us=%.3f\n",
                    phase.constData(), int(s.totalUs.size()), averageUs(s.acquireUs),
                    p95Us(s.acquireUs), averageUs(s.renderUs), p95Us(s.renderUs),
                    averageUs(s.installUs), p95Us(s.installUs), averageUs(s.endUs),
                    p95Us(s.endUs), averageUs(s.presentUs), p95Us(s.presentUs),
                    averageUs(s.totalUs), p95Us(s.totalUs));
    }
    std::fflush(stdout);
}

/// 检查 B 的循环扩展：真实 QRhi 离屏帧（beginPass 清屏）→ 注入信号量 → endOffscreenFrame → present。
static bool runFrames(QRhi *rhi, VulkanPresenter &presenter, QRhiTextureRenderTarget *target,
                      const QByteArray &phase, int requested, const QSize &extent,
                      FramePhaseStats *out, int maxAnomalies)
{
    FramePhaseStats s;
    s.requested = requested;
    if (!rhi || !target || !presenter.ready()) {
        std::fprintf(stderr, "LOOP: phase=%s 无法开始（rhi/target/presenter 未就绪）\n",
                     phase.constData());
        if (out)
            *out = s;
        return false;
    }
    const auto clock = std::chrono::steady_clock::now;
    while (s.completed < requested) {
        if (s.attempts >= requested + maxAnomalies + 4) {
            std::fprintf(stderr, "LOOP: phase=%s 达到尝试上限（completed=%d attempts=%d）\n",
                         phase.constData(), s.completed, s.attempts);
            break;
        }
        ++s.attempts;
        const auto tAcquire0 = clock();
        VulkanPresenter::Frame frame;
        const auto acquired = presenter.acquire(&frame);
        const auto tAcquire1 = clock();
        const double acquireUs = elapsedUs(tAcquire0, tAcquire1);
        if (acquired == VulkanPresenter::AcquireResult::OutOfDate) {
            ++s.acquireOutOfDate;
            ++s.anomalies;
            std::fprintf(stderr,
                         "LOOP-ANOMALY: phase=%s kind=acquire_outofdate attempt=%d elapsed_us=%.1f\n",
                         phase.constData(), s.attempts, acquireUs);
            if (s.anomalies > maxAnomalies) {
                std::fprintf(stderr, "LOOP: phase=%s 异常次数超过上限 %d\n",
                             phase.constData(), maxAnomalies);
                break;
            }
            if (!presenter.resize(extent, true)) {
                std::fprintf(stderr, "LOOP: phase=%s OutOfDate 后 resize 失败：%s\n",
                             phase.constData(), qPrintable(presenter.lastError()));
                break;
            }
            pumpFor(5);
            continue;
        }
        if (acquired == VulkanPresenter::AcquireResult::Timeout) {
            ++s.acquireTimeout;
            ++s.anomalies;
            std::fprintf(stderr,
                         "LOOP-ANOMALY: phase=%s kind=acquire_timeout attempt=%d elapsed_us=%.1f\n",
                         phase.constData(), s.attempts, acquireUs);
            if (s.anomalies > maxAnomalies) {
                std::fprintf(stderr, "LOOP: phase=%s 超时次数超过上限 %d\n", phase.constData(),
                             maxAnomalies);
                break;
            }
            pumpFor(5);
            continue;
        }
        if (acquired == VulkanPresenter::AcquireResult::Error) {
            ++s.acquireError;
            std::fprintf(stderr, "LOOP: phase=%s acquire=Error：%s\n", phase.constData(),
                         qPrintable(presenter.lastError()));
            break;
        }
        if (acquired == VulkanPresenter::AcquireResult::Suboptimal)
            ++s.acquireSuboptimal;
        else
            ++s.acquireOk;

        QRhiCommandBuffer *commands = nullptr;
        const auto tRender0 = clock();
        const QRhi::FrameOpResult beginResult = rhi->beginOffscreenFrame(&commands);
        if (beginResult == QRhi::FrameOpSuccess && commands) {
            commands->beginPass(target, QColor(20, 30, 40), {1.0f, 0});
            commands->endPass();
        }
        const auto tRender1 = clock();
        if (beginResult != QRhi::FrameOpSuccess || !commands) {
            ++s.renderFailures;
            std::fprintf(stderr, "LOOP: phase=%s beginOffscreenFrame 失败（%d）\n",
                         phase.constData(), int(beginResult));
            if (beginResult == QRhi::FrameOpSuccess)
                rhi->endOffscreenFrame();
            break;
        }
        const double renderUs = elapsedUs(tRender0, tRender1);
        if (!presenter.installSubmitParams(rhi, frame)) {
            ++s.installFailures;
            std::fprintf(stderr, "LOOP: phase=%s installSubmitParams 失败：%s\n",
                         phase.constData(), qPrintable(presenter.lastError()));
            rhi->endOffscreenFrame();
            break;
        }
        const auto tInstall1 = clock();
        const double installUs = elapsedUs(tRender1, tInstall1);
        const QRhi::FrameOpResult endResult = rhi->endOffscreenFrame();
        const auto tEnd1 = clock();
        if (endResult != QRhi::FrameOpSuccess) {
            ++s.endFailures;
            std::fprintf(stderr, "LOOP: phase=%s endOffscreenFrame 失败（%d）\n",
                         phase.constData(), int(endResult));
            break;
        }
        const double endUs = elapsedUs(tInstall1, tEnd1);
        bool needsRecreate = false;
        const auto tPresent0 = clock();
        const bool presented = presenter.present(frame, &needsRecreate);
        const auto tPresent1 = clock();
        const double presentUs = elapsedUs(tPresent0, tPresent1);
        if (!presented) {
            ++s.presentFailures;
            ++s.anomalies;
            std::fprintf(stderr,
                         "LOOP-ANOMALY: phase=%s kind=present_failed attempt=%d "
                         "needs_recreate=%d error=%s\n",
                         phase.constData(), s.attempts, int(needsRecreate),
                         qPrintable(presenter.lastError()));
            if (s.anomalies > maxAnomalies) {
                std::fprintf(stderr, "LOOP: phase=%s present 失败次数超过上限 %d\n",
                             phase.constData(), maxAnomalies);
                break;
            }
            if (!presenter.resize(extent, true)) {
                std::fprintf(stderr, "LOOP: phase=%s present 失败后 resize 失败：%s\n",
                             phase.constData(), qPrintable(presenter.lastError()));
                break;
            }
            pumpFor(5);
            continue;
        }
        ++s.completed;
        s.acquireUs.push_back(acquireUs);
        s.renderUs.push_back(renderUs);
        s.installUs.push_back(installUs);
        s.endUs.push_back(endUs);
        s.presentUs.push_back(presentUs);
        s.totalUs.push_back(elapsedUs(tAcquire0, tPresent1));
    }
    printPhaseStats(phase, s);
    if (out)
        *out = s;
    return s.completed >= requested;
}

static bool renderFrameAndSubmit(QRhi *rhi, VulkanPresenter &presenter,
                                 QRhiTextureRenderTarget *target,
                                 const VulkanPresenter::Frame &frame, QString *why)
{
    QRhiCommandBuffer *commands = nullptr;
    const QRhi::FrameOpResult beginResult = rhi->beginOffscreenFrame(&commands);
    if (beginResult != QRhi::FrameOpSuccess || !commands) {
        *why = QStringLiteral("beginOffscreenFrame 失败（%1）").arg(int(beginResult));
        if (beginResult == QRhi::FrameOpSuccess)
            rhi->endOffscreenFrame();
        return false;
    }
    commands->beginPass(target, QColor(20, 30, 40), {1.0f, 0});
    commands->endPass();
    if (!presenter.installSubmitParams(rhi, frame)) {
        *why = presenter.lastError();
        rhi->endOffscreenFrame();
        return false;
    }
    const QRhi::FrameOpResult endResult = rhi->endOffscreenFrame();
    if (endResult != QRhi::FrameOpSuccess) {
        *why = QStringLiteral("endOffscreenFrame 失败（%1）").arg(int(endResult));
        return false;
    }
    return true;
}

static int probePresenterLoops(QRhi *rhi, QVulkanInstance *instance, QWindow *window)
{
    Q_UNUSED(instance);
    VulkanPresenter presenter;
    if (!VulkanPresenter::supported(rhi))
        return fail(39, "VulkanPresenter::supported() 认为当前 QRhi 不可用");
    const VkSurfaceKHR surface = QVulkanInstance::surfaceForWindow(window);
    if (surface == VK_NULL_HANDLE)
        return fail(48, "QWindow 没有产出 VkSurfaceKHR");

    const QSize probeSize(64, 64);
    std::unique_ptr<QRhiTexture> texture(rhi->newTexture(
        QRhiTexture::RGBA8, probeSize, 1, QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
    if (!texture || !texture->create())
        return fail(40, "循环用离屏颜色纹理创建失败");
    std::unique_ptr<QRhiTextureRenderTarget> target(
        rhi->newTextureRenderTarget({QRhiColorAttachment(texture.get())}));
    QRhiRenderPassDescriptor *renderPass = target->newCompatibleRenderPassDescriptor();
    if (!renderPass) {
        return fail(40, "循环用 render pass descriptor 创建失败");
    }
    target->setRenderPassDescriptor(renderPass);
    if (!target->create())
        return fail(40, "循环用离屏渲染目标创建失败");

    const QByteArray deviceName = rhi->driverInfo().deviceName;
    std::printf("LOOP: device=%s\n", deviceName.constData());
    std::fflush(stdout);

    for (int mode = 0; mode < 2; ++mode) {
        const bool vsync = (mode == 0);
        const QByteArray tag = vsync ? QByteArrayLiteral("vsync1") : QByteArrayLiteral("vsync0");
        const QSize fixedExtent(640, 360);
        window->showNormal();
        window->resize(fixedExtent);
        pumpFor(100);

        QElapsedTimer initTimer;
        initTimer.start();
        const bool initialized = presenter.init(rhi, surface, fixedExtent, vsync);
        const qint64 initNs = initTimer.nsecsElapsed();
        std::printf("TIMING: phase=init-%s ok=%d ms=%.3f width=%u height=%u images=%u "
                    "format=%d mode=%s\n",
                    tag.constData(), int(initialized), double(initNs) / 1e6,
                    unsigned(presenter.extent().width()), unsigned(presenter.extent().height()),
                    presenter.imageCount(), int(presenter.colorFormat()),
                    qPrintable(presenter.presentModeName()));
        std::fflush(stdout);
        if (!initialized) {
            std::fprintf(stderr, "LOOP: %s init 失败：%s\n", tag.constData(),
                         qPrintable(presenter.lastError()));
            return fail(41, "循环 VulkanPresenter::init() 失败");
        }

        FramePhaseStats fixedStats;
        if (!runFrames(rhi, presenter, target.get(), QByteArrayLiteral("fixed-") + tag, 120,
                       fixedExtent, &fixedStats, 4))
            return fail(42, "固定尺寸循环帧失败");

        const QSize resizedExtent(800, 450);
        window->resize(resizedExtent);
        pumpFor(100);
        QElapsedTimer resizeTimer;
        resizeTimer.start();
        const bool resized = presenter.resize(resizedExtent, true);
        const qint64 resizeNs = resizeTimer.nsecsElapsed();
        std::printf("TIMING: phase=resize-%s ok=%d ms=%.3f width=%u height=%u images=%u\n",
                    tag.constData(), int(resized), double(resizeNs) / 1e6,
                    unsigned(presenter.extent().width()), unsigned(presenter.extent().height()),
                    presenter.imageCount());
        std::fflush(stdout);
        if (!resized) {
            std::fprintf(stderr, "LOOP: %s resize 失败：%s\n", tag.constData(),
                         qPrintable(presenter.lastError()));
            return fail(43, "循环 VulkanPresenter::resize() 失败");
        }
        FramePhaseStats resizedStats;
        if (!runFrames(rhi, presenter, target.get(), QByteArrayLiteral("resize-") + tag, 30,
                       resizedExtent, &resizedStats, 4))
            return fail(44, "窗口尺寸变化后的循环帧失败");

        for (int rep = 0; rep < 2; ++rep) {
            VulkanPresenter::Frame frame;
            VulkanPresenter::AcquireResult acquired = VulkanPresenter::AcquireResult::Error;
            int tries = 0;
            while (tries < 5) {
                ++tries;
                acquired = presenter.acquire(&frame);
                if (acquired == VulkanPresenter::AcquireResult::Ok ||
                    acquired == VulkanPresenter::AcquireResult::Suboptimal)
                    break;
                if (acquired == VulkanPresenter::AcquireResult::OutOfDate) {
                    if (!presenter.resize(resizedExtent, true))
                        break;
                }
                pumpFor(5);
            }
            if (acquired != VulkanPresenter::AcquireResult::Ok &&
                acquired != VulkanPresenter::AcquireResult::Suboptimal) {
                std::fprintf(stderr, "LOOP: deferred %s rep=%d acquire 失败（%s，%s）\n",
                             tag.constData(), rep, acquireResultName(acquired),
                             qPrintable(presenter.lastError()));
                return fail(45, "deferred present 前 acquire 失败");
            }
            QString why;
            if (!renderFrameAndSubmit(rhi, presenter, target.get(), frame, &why)) {
                std::fprintf(stderr, "LOOP: deferred %s rep=%d 提交失败：%s\n", tag.constData(),
                             rep, qPrintable(why));
                return fail(45, "deferred present 前提交参数失败");
            }
            const bool deferred = presenter.presentDeferred(frame);
            const bool flushed = presenter.flushDeferredPresent();
            std::printf("DEFERRED: phase=%s rep=%d acquire=%s presentDeferred=%d "
                        "flushDeferredPresent=%d ready=%d\n",
                        tag.constData(), rep, acquireResultName(acquired), int(deferred),
                        int(flushed), int(presenter.ready()));
            std::fflush(stdout);
            if (!deferred || !flushed) {
                std::fprintf(stderr, "LOOP: deferred %s rep=%d 失败：%s\n", tag.constData(),
                             rep, qPrintable(presenter.lastError()));
                return fail(45, "presentDeferred/flushDeferredPresent 失败");
            }
        }

        QElapsedTimer releaseTimer;
        releaseTimer.start();
        presenter.release();
        const qint64 releaseNs = releaseTimer.nsecsElapsed();
        std::printf("TIMING: phase=release-%s ms=%.3f ready_after=%d\n", tag.constData(),
                    double(releaseNs) / 1e6, int(presenter.ready()));
        std::fflush(stdout);
        if (presenter.ready())
            return fail(46, "release 后 ready 仍为 true");
        pumpFor(30);
    }

    // 尝试最小化以触发 held/Timeout（若驱动不进入 held 则如實记录）。恢复后必须还能正常出帧。
    const QSize holdExtent(640, 360);
    window->showNormal();
    window->resize(holdExtent);
    pumpFor(150);
    QElapsedTimer holdInitTimer;
    holdInitTimer.start();
    const bool holdInitialized = presenter.init(rhi, surface, holdExtent, true);
    const qint64 holdInitNs = holdInitTimer.nsecsElapsed();
    std::printf("TIMING: phase=hold-init ok=%d ms=%.3f mode=%s\n", int(holdInitialized),
                double(holdInitNs) / 1e6, qPrintable(presenter.presentModeName()));
    std::fflush(stdout);
    if (!holdInitialized) {
        std::fprintf(stderr, "HOLD-ATTEMPT: init 失败：%s\n", qPrintable(presenter.lastError()));
        return fail(41, "最小化尝试前 init 失败");
    }
    FramePhaseStats warmStats;
    if (!runFrames(rhi, presenter, target.get(), QByteArrayLiteral("hold-warm"), 3,
                   holdExtent, &warmStats, 0))
        return fail(47, "最小化前正常帧失败");

    window->showMinimized();
    pumpFor(250);
    int minimizedAttempts = 0;
    int minimizedOk = 0;
    int minimizedTimeout = 0;
    int minimizedOutOfDate = 0;
    int minimizedError = 0;
    int minimizedPresentFailures = 0;
    for (int attempt = 0; attempt < 4; ++attempt) {
        ++minimizedAttempts;
        const auto t0 = std::chrono::steady_clock::now();
        VulkanPresenter::Frame frame;
        const auto acquired = presenter.acquire(&frame);
        const auto t1 = std::chrono::steady_clock::now();
        const double acquireUs = elapsedUs(t0, t1);
        if (acquired == VulkanPresenter::AcquireResult::OutOfDate) {
            ++minimizedOutOfDate;
            std::fprintf(stderr,
                         "HOLD: minimized attempt=%d acquire=OutOfDate elapsed_us=%.1f error=%s\n",
                         attempt, acquireUs, qPrintable(presenter.lastError()));
            break;
        }
        if (acquired == VulkanPresenter::AcquireResult::Timeout) {
            ++minimizedTimeout;
            std::fprintf(stderr,
                         "HOLD: minimized attempt=%d acquire=Timeout elapsed_us=%.1f error=%s\n",
                         attempt, acquireUs, qPrintable(presenter.lastError()));
            pumpFor(20);
            continue;
        }
        if (acquired == VulkanPresenter::AcquireResult::Error) {
            ++minimizedError;
            std::fprintf(stderr,
                         "HOLD: minimized attempt=%d acquire=Error elapsed_us=%.1f error=%s\n",
                         attempt, acquireUs, qPrintable(presenter.lastError()));
            break;
        }
        ++minimizedOk;
        QString why;
        if (!renderFrameAndSubmit(rhi, presenter, target.get(), frame, &why)) {
            ++minimizedPresentFailures;
            std::fprintf(stderr, "HOLD: minimized attempt=%d render/submit 失败：%s\n", attempt,
                         qPrintable(why));
            break;
        }
        bool recreate = false;
        const bool presented = presenter.present(frame, &recreate);
        std::fprintf(stderr,
                     "HOLD: minimized attempt=%d acquire=%s present=%d recreate=%d error=%s\n",
                     attempt, acquireResultName(acquired), int(presented), int(recreate),
                     qPrintable(presenter.lastError()));
        if (!presented) {
            ++minimizedPresentFailures;
            break;
        }
        pumpFor(16);
    }

    window->showNormal();
    window->resize(holdExtent);
    pumpFor(300);
    FramePhaseStats recoveryStats;
    const bool recovered = runFrames(rhi, presenter, target.get(),
                                     QByteArrayLiteral("hold-recovery"), 20, holdExtent,
                                     &recoveryStats, 4);
    std::printf("HOLD-ATTEMPT: minimized_attempts=%d acquire_ok=%d acquire_timeout=%d "
                "acquire_outofdate=%d acquire_error=%d present_failures=%d "
                "recovered_frames=%d recovered=%d\n",
                minimizedAttempts, minimizedOk, minimizedTimeout, minimizedOutOfDate,
                minimizedError, minimizedPresentFailures, recoveryStats.completed,
                int(recovered));
    std::fflush(stdout);
    if (!recovered) {
        std::fprintf(stderr, "HOLD-ATTEMPT: 窗口恢复后未能恢复出帧\n");
        return fail(47, "最小化后恢复出帧失败");
    }
    presenter.release();
    if (presenter.ready())
        return fail(46, "最小化尝试后 release 未清 ready");
    return 0;
}
#endif

#if RHINE_FFX_VK_AVAILABLE
static int probeIssue271Perf(QRhi *rhi, QVulkanInstance *instance, QWindow *window)
{
    Q_UNUSED(instance);
    VulkanPresenter presenter;
    if (!VulkanPresenter::supported(rhi))
        return fail(39, "VulkanPresenter::supported() 认为当前 QRhi 不可用");
    const VkSurfaceKHR surface = QVulkanInstance::surfaceForWindow(window);
    if (surface == VK_NULL_HANDLE)
        return fail(48, "QWindow 没有产出 VkSurfaceKHR");

    const QSize probeSize(64, 64);
    std::unique_ptr<QRhiTexture> texture(rhi->newTexture(
        QRhiTexture::RGBA8, probeSize, 1, QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
    if (!texture || !texture->create())
        return fail(40, "性能探针离屏颜色纹理创建失败");
    std::unique_ptr<QRhiTextureRenderTarget> target(
        rhi->newTextureRenderTarget({QRhiColorAttachment(texture.get())}));
    QRhiRenderPassDescriptor *renderPass = target->newCompatibleRenderPassDescriptor();
    if (!renderPass)
        return fail(40, "性能探针 render pass descriptor 创建失败");
    target->setRenderPassDescriptor(renderPass);
    if (!target->create())
        return fail(40, "性能探针离屏渲染目标创建失败");

    const QSize fixedExtent(640, 360);
    int fixedOk = 0;
    for (int mode = 0; mode < 2; ++mode) {
        const bool vsync = (mode == 0);
        const QByteArray tag = vsync ? QByteArrayLiteral("vsync1") : QByteArrayLiteral("vsync0");
        window->showNormal();
        window->resize(fixedExtent);
        pumpFor(100);
        QElapsedTimer initTimer;
        initTimer.start();
        const bool initialized = presenter.init(rhi, surface, fixedExtent, vsync);
        const qint64 initNs = initTimer.nsecsElapsed();
        std::printf("PERF_INIT: tag=%s ok=%d ms=%.3f width=%u height=%u images=%u format=%d mode=%s\n",
                    tag.constData(), int(initialized), double(initNs) / 1e6,
                    unsigned(presenter.extent().width()), unsigned(presenter.extent().height()),
                    presenter.imageCount(), int(presenter.colorFormat()),
                    qPrintable(presenter.presentModeName()));
        std::fflush(stdout);
        if (!initialized) {
            std::fprintf(stderr, "PERF: %s init 失败：%s\n", tag.constData(),
                         qPrintable(presenter.lastError()));
            return fail(41, "性能探针 init 失败");
        }
        FramePhaseStats warmStats;
        if (!runFrames(rhi, presenter, target.get(), QByteArrayLiteral("perf-warm-") + tag, 5,
                       fixedExtent, &warmStats, 4))
            return fail(42, "性能探针 warm 帧失败");
        FramePhaseStats fixedStats;
        if (!runFrames(rhi, presenter, target.get(), QByteArrayLiteral("perf-fixed-") + tag, 240,
                       fixedExtent, &fixedStats, 8))
            return fail(42, "性能探针固定尺寸帧失败");
        QElapsedTimer releaseTimer;
        releaseTimer.start();
        presenter.release();
        const qint64 releaseNs = releaseTimer.nsecsElapsed();
        std::printf("PERF_RELEASE: phase=fixed-%s ms=%.3f ready_after=%d\n", tag.constData(),
                    double(releaseNs) / 1e6, int(presenter.ready()));
        std::fflush(stdout);
        if (presenter.ready())
            return fail(46, "性能探针 release 后 ready 仍为 true");
        ++fixedOk;
        pumpFor(30);
    }

    window->showNormal();
    window->resize(fixedExtent);
    pumpFor(100);
    if (!presenter.init(rhi, surface, fixedExtent, true)) {
        std::fprintf(stderr, "PERF: resize 前 init 失败：%s\n", qPrintable(presenter.lastError()));
        return fail(41, "性能探针 resize 前 init 失败");
    }
    FramePhaseStats resizeWarm;
    if (!runFrames(rhi, presenter, target.get(), QByteArrayLiteral("perf-resize-warm"), 5,
                   fixedExtent, &resizeWarm, 4))
        return fail(44, "性能探针 resize warm 失败");

    const QSize sizes[] = {
        QSize(704, 396), QSize(640, 360), QSize(800, 450), QSize(720, 405), QSize(880, 495),
        QSize(640, 360), QSize(960, 540), QSize(768, 432), QSize(832, 468), QSize(640, 360),
    };
    constexpr int kResizeOps = 40;
    std::vector<double> resizeUsValues;
    std::vector<double> frameUsValues;
    int resizeOkCount = 0;
    int frameOkCount = 0;
    QElapsedTimer resizeTotal;
    resizeTotal.start();
    for (int iter = 0; iter < kResizeOps; ++iter) {
        const QSize targetSize = sizes[iter % int(sizeof(sizes) / sizeof(sizes[0]))];
        window->showNormal();
        window->resize(targetSize);
        pumpFor(16);
        QElapsedTimer rt;
        rt.start();
        const bool resized = presenter.resize(targetSize, false);
        const double resizeUs = double(rt.nsecsElapsed()) / 1000.0;
        FramePhaseStats one;
        const bool frameOk = resized
            && runFrames(rhi, presenter, target.get(), QByteArrayLiteral("perf-resize-frame"), 1,
                         targetSize, &one, 4);
        const double frameUs = one.totalUs.empty() ? 0.0 : one.totalUs.front();
        if (resized) {
            ++resizeOkCount;
            resizeUsValues.push_back(resizeUs);
        }
        if (frameOk) {
            ++frameOkCount;
            frameUsValues.push_back(frameUs);
        }
        std::printf("PERF_RESIZE_SAMPLE iter=%d width=%u height=%u resize_ok=%d resize_us=%.3f "
                    "frame_ok=%d frame_us=%.3f frame_attempts=%d anomalies=%d error=%s\n",
                    iter, unsigned(targetSize.width()), unsigned(targetSize.height()),
                    int(resized), resizeUs, int(frameOk), frameUs, one.attempts, one.anomalies,
                    qPrintable(presenter.lastError()));
        std::fflush(stdout);
    }
    const double resizeTotalMs = double(resizeTotal.nsecsElapsed()) / 1e6;
    std::printf("PERF_RESIZE_SUMMARY ops=%d resize_ok=%d frame_ok=%d resize_avg_us=%.3f "
                "resize_p95_us=%.3f frame_avg_us=%.3f frame_p95_us=%.3f wall_ms=%.3f\n",
                kResizeOps, resizeOkCount, frameOkCount, averageUs(resizeUsValues),
                p95Us(resizeUsValues), averageUs(frameUsValues), p95Us(frameUsValues),
                resizeTotalMs);
    std::fflush(stdout);

    QElapsedTimer releaseTimer;
    releaseTimer.start();
    presenter.release();
    const qint64 releaseNs = releaseTimer.nsecsElapsed();
    std::printf("PERF_RELEASE: phase=after-resize ms=%.3f ready_after=%d\n",
                double(releaseNs) / 1e6, int(presenter.ready()));
    std::fflush(stdout);
    if (presenter.ready())
        return fail(46, "性能探针 resize 后 release 未清 ready");
    if (fixedOk != 2 || resizeOkCount != kResizeOps || frameOkCount != kResizeOps)
        return fail(44, "性能探针存在失败样本");
    return 0;
}
#endif

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::fprintf(stderr, "PROBE: app\n");
    QGuiApplication application(argc, argv);

    std::fprintf(stderr, "PROBE: instance\n");
    QVulkanInstance instance;
    // vkWaitSemaphores 是 Vulkan 1.2 核心函数；实例版本过低时该函数指针为空。
    // 这里请求 1.3，QVulkanInstance 会按驱动能力自动下调。
    instance.setApiVersion(QVersionNumber(1, 3));
    if (!instance.create()) {
        std::fprintf(stderr, "GATE: 无法创建 QVulkanInstance（%s）\n",
                     qPrintable(instance.errorCode() ? QString::number(instance.errorCode())
                                                    : QStringLiteral("无错误码")));
        return 10;
    }

    std::fprintf(stderr, "PROBE: instance created\n");
    QRhiVulkanInitParams params;
    params.inst = &instance;
    // 关键：让 QRhi 建 device 时就启用交换链扩展。应用的呈现层要在这同一个 device 上
    // 创建自己的 VkSwapchainKHR，反过来补扩展是做不到的。
    params.deviceExtensions = {QByteArrayLiteral("VK_KHR_swapchain")};
    std::fprintf(stderr, "PROBE: creating rhi\n");
    std::unique_ptr<QRhi> rhi(QRhi::create(QRhi::Vulkan, &params, {}));
    if (!rhi) {
        std::fprintf(stderr, "GATE: QRhi::create(Vulkan) 失败\n");
        return 11;
    }
    const auto *handles = static_cast<const QRhiVulkanNativeHandles *>(rhi->nativeHandles());
    std::fprintf(stderr, "PROBE: handles=%p dev=%p physDev=%p queue=%p\n",
                 static_cast<const void *>(handles),
                 reinterpret_cast<void *>(handles ? handles->dev : VK_NULL_HANDLE),
                 reinterpret_cast<void *>(handles ? handles->physDev : VK_NULL_HANDLE),
                 reinterpret_cast<void *>(handles ? handles->gfxQueue : VK_NULL_HANDLE));
    std::printf("GATE: device=%p physDev=%p queueFamily=%u queue=%p\n",
                reinterpret_cast<void *>(handles ? handles->dev : VK_NULL_HANDLE),
                reinterpret_cast<void *>(handles ? handles->physDev : VK_NULL_HANDLE),
                handles ? handles->gfxQueueFamilyIdx : 0u,
                reinterpret_cast<void *>(handles ? handles->gfxQueue : VK_NULL_HANDLE));

    int result = 0;
    bool issue271Perf = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--issue271-perf") == 0)
            issue271Perf = true;
    }
#if RHINE_FFX_VK_AVAILABLE
    if (issue271Perf) {
        QWindow perfWindow;
        perfWindow.setVulkanInstance(&instance);
        perfWindow.setTitle(QStringLiteral("Rhine FG perf probe"));
        perfWindow.setGeometry(0, 0, 960, 540);
        perfWindow.setSurfaceType(QSurface::VulkanSurface);
        perfWindow.create();
        const int perfResult = probeIssue271Perf(rhi.get(), &instance, &perfWindow);
        perfWindow.destroy();
        std::printf("GATE: done result=%d\n", perfResult);
        return perfResult;
    }
#endif
    const int gateA = probeQueueSubmitParams(rhi.get(), &instance);
    if (gateA != 0)
        result = gateA;

#if RHINE_FFX_VK_AVAILABLE
    QWindow window;
    window.setVulkanInstance(&instance);
    window.setTitle(QStringLiteral("Rhine FG gate probe"));
    window.setGeometry(0, 0, 640, 360);
    // 必须声明成 Vulkan surface：平台窗口默认按 raster/OpenGL 建，那样
    // surfaceForWindow() 永远返回 VK_NULL_HANDLE。要在 create() 之前设置。
    window.setSurfaceType(QSurface::VulkanSurface);
    window.create();
    const int gateB = probeSwapchain(rhi.get(), &instance, &window);
    if (gateB != 0 && result == 0)
        result = gateB;
    if (gateB == 0) {
        const int loops = probePresenterLoops(rhi.get(), &instance, &window);
        if (loops != 0 && result == 0)
            result = loops;
    }
    window.destroy();
#else
    std::printf("GATE-B: SKIP 该构建没有编入 VulkanPresenter\n");
#endif

    std::printf("GATE: done result=%d\n", result);
    return result;
}
