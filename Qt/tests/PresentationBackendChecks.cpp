#include "render/PresentationBackend.h"
#include "render/SceneLayerHost.h"
#include <QCoreApplication>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QWindow>
#include <rhi/qrhi_platform.h>
#if QT_CONFIG(vulkan) && __has_include(<vulkan/vulkan.h>)
#include <QVulkanInstance>
#endif
#include <cstdio>
#include <memory>

#ifdef RHINE_ISSUE271_VULKAN_BACKEND_TEST
#include "AppStorage.h"
#include <QElapsedTimer>
#include <QThread>
#endif

namespace {
QUrl writeQmlFixture(const QTemporaryDir &directory, const QString &name, const QByteArray &contents) {
    QFile file(directory.filePath(name));
    if (!file.open(QIODevice::WriteOnly) || file.write(contents) != contents.size() || !file.flush()) {
        return {};
    }
    return QUrl::fromLocalFile(file.fileName());
}

bool checkOverlayPixels(SceneLayerHost &layers, QRhi *rhi, QColor expectedForeground = Qt::blue) {
    if (!layers.isValid() || !layers.renderFrame()) {
        std::fprintf(stderr, "%s offscreen layer rendering failed\n", rhi->backendName());
        return false;
    }
    QRhiCommandBuffer *commands = nullptr;
    if (rhi->beginOffscreenFrame(&commands) != QRhi::FrameOpSuccess) {
        return false;
    }
    QRhiReadbackResult result;
    auto *updates = rhi->nextResourceUpdateBatch();
    updates->readBackTexture(QRhiReadbackDescription(layers.overlayTexture()), &result);
    commands->resourceUpdate(updates);
    const auto frameResult = rhi->endOffscreenFrame();
    const auto finishResult = rhi->finish();
    const auto size = result.pixelSize;
    if (frameResult != QRhi::FrameOpSuccess || finishResult != QRhi::FrameOpSuccess ||
        size != layers.pixelSize() || result.data.size() != qsizetype(size.width()) * size.height() * 4) {
        std::fprintf(stderr, "%s overlay readback failed\n", rhi->backendName());
        return false;
    }
    const QImage image(reinterpret_cast<const uchar *>(result.data.constData()), size.width(), size.height(),
                       QImage::Format_RGBA8888_Premultiplied);
    const auto foreground = image.pixelColor(size.width() / 2, size.height() / 2);
    const auto background = image.pixelColor(size.width() / 4, size.height() / 2);
    const auto corner = image.pixelColor(0, 0);
    if (foreground != expectedForeground || background != QColor(Qt::red) || corner.alpha() != 0) {
        std::fprintf(stderr, "%s overlay %dx%d returned foreground %08x, background %08x, corner %08x\n",
                     rhi->backendName(), size.width(), size.height(), foreground.rgba(), background.rgba(),
                     corner.rgba());
        return false;
    }
    return true;
}

bool checkOffscreenOverlay(QRhi *rhi, QWindow *window, QVulkanInstance *vulkanInstance = nullptr) {
    QTemporaryDir directory;
    if (!directory.isValid()) {
        return false;
    }
    const auto scene = writeQmlFixture(directory, QStringLiteral("Scene.qml"), "import QtQuick\nItem {}");
    const auto overlay = writeQmlFixture(directory, QStringLiteral("Overlay.qml"), R"qml(
import QtQuick
Item {
    id: root
    property color foreground: "blue"
    Rectangle {
        anchors.centerIn: parent
        width: parent.width * 0.75
        height: parent.height * 0.75
        color: "red"
    }
    Rectangle {
        anchors.centerIn: parent
        width: parent.width * 0.25
        height: parent.height * 0.25
        color: root.foreground
    }
}
)qml");
    QQmlEngine engine;
    SceneLayerHost layers;
    if (!layers.start(engine, scene, overlay, rhi, vulkanInstance, window)) {
        return false;
    }
    layers.setPixelRatio(window->devicePixelRatio());
    if (!checkOverlayPixels(layers, rhi)) {
        return false;
    }
    const auto renderedScene = layers.sceneRenderCount();
    const auto renderedOverlay = layers.overlayRenderCount();
    layers.setResourceRevision(1, 0);
    if (!checkOverlayPixels(layers, rhi) || layers.sceneRenderCount() != renderedScene + 1 ||
        layers.overlayRenderCount() != renderedOverlay) {
        std::fprintf(stderr, "%s scene-only update repainted the overlay\n", rhi->backendName());
        return false;
    }
    layers.overlayRootItem()->setProperty("foreground", QColor(Qt::green));
    if (!checkOverlayPixels(layers, rhi, Qt::green) || layers.sceneRenderCount() != renderedScene + 1 ||
        layers.overlayRenderCount() != renderedOverlay + 1) {
        std::fprintf(stderr, "%s HUD-only update repainted the 3D layer or did not update the HUD\n",
                     rhi->backendName());
        return false;
    }
    layers.setResourceRevision(1, 0);
    if (!layers.renderFrame() || layers.sceneRenderCount() != renderedScene + 1 ||
        layers.overlayRenderCount() != renderedOverlay + 1) {
        std::fprintf(stderr, "%s unchanged content repainted a layer\n", rhi->backendName());
        return false;
    }
    auto *sceneRoot = layers.sceneWindow()->contentItem()->childItems().constFirst();
    sceneRoot->setOpacity(0.5);
    if (!layers.renderFrame() || layers.sceneRenderCount() != renderedScene + 2 ||
        layers.overlayRenderCount() != renderedOverlay + 1) {
        std::fprintf(stderr, "%s 3D composition change did not independently update its layer\n",
                     rhi->backendName());
        return false;
    }
    layers.resize(QSize(640, 360));
    return checkOverlayPixels(layers, rhi, Qt::green) && layers.sceneRenderCount() == renderedScene + 3 &&
           layers.overlayRenderCount() == renderedOverlay + 2;
}

int checkVulkanOverlay() {
#if QT_CONFIG(vulkan) && __has_include(<vulkan/vulkan.h>)
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);
    QVulkanInstance instance;
    if (instance.create()) {
        QWindow window;
        window.setSurfaceType(QSurface::VulkanSurface);
        window.setVulkanInstance(&instance);
        QRhiVulkanInitParams parameters;
        parameters.inst = &instance;
        if (auto rhi = std::unique_ptr<QRhi>(QRhi::create(QRhi::Vulkan, &parameters))) {
            return checkOffscreenOverlay(rhi.get(), &window, &instance) ? 0 : 1;
        }
    }
#endif
    std::fprintf(stderr, "SKIP: no Vulkan device available\n");
    return 77;
}

#ifdef RHINE_ISSUE271_VULKAN_BACKEND_TEST
bool drawVulkanBackendFrame(RhineRender::PresentationBackend *backend) {
    RhineRender::PresentationBackend::Frame frame;
    const auto acquired = backend->acquire(&frame);
    if (acquired != RhineRender::PresentationBackend::AcquireResult::Ok) {
        std::fprintf(stderr, "Vulkan backend acquire failed: result=%d error=%s\n",
                     int(acquired), qPrintable(backend->lastError()));
        return false;
    }
    QRhiCommandBuffer *commands = nullptr;
    if (backend->beginFrame(frame, &commands) != QRhi::FrameOpSuccess) {
        std::fprintf(stderr, "Vulkan backend beginFrame failed: %s\n", qPrintable(backend->lastError()));
        return false;
    }
    commands->beginPass(backend->target(frame), QColor(20, 30, 40), {1.0f, 0});
    commands->endPass();
    if (!backend->finishTarget(commands, frame) || !backend->endFrame(frame, true)) {
        std::fprintf(stderr, "Vulkan backend finish/endFrame failed: %s\n", qPrintable(backend->lastError()));
        return false;
    }
    return true;
}

int checkVulkanBackend() {
#if QT_CONFIG(vulkan) && __has_include(<vulkan/vulkan.h>)
    QVulkanInstance probeInstance;
    if (!probeInstance.create()) {
        std::fprintf(stderr, "SKIP: QVulkanInstance unavailable for Vulkan backend test\n");
        return 77;
    }
    QRhiVulkanInitParams probeParameters;
    probeParameters.inst = &probeInstance;
    if (!QRhi::probe(QRhi::Vulkan, &probeParameters)) {
        std::fprintf(stderr, "SKIP: no Vulkan device available for Vulkan backend test\n");
        return 77;
    }

    int checks = 0;
    int failures = 0;
    auto check = [&](bool condition, const char *what) {
        ++checks;
        if (!condition) {
            ++failures;
            std::fprintf(stderr, "ISSUE271_R2_BACKEND_FAIL: %s\n", what);
        }
        return condition;
    };
    auto printSummary = [&](int forceCalls, int sizeCalls, qint64 releaseMs) {
        std::printf("ISSUE271_R2_BACKEND_SUMMARY checks=%d failures=%d force_calls=%d size_calls=%d release_ms=%lld\n",
                    checks, failures, forceCalls, sizeCalls, static_cast<long long>(releaseMs));
        std::fflush(stdout);
    };

    QTemporaryDir storage;
    if (!check(storage.isValid(), "temporary portable storage is valid")) {
        printSummary(0, 0, -1);
        return 1;
    }
    const QString storageError = AppStorage::initializePortable(storage.path());
    if (!check(storageError.isEmpty(), "portable storage initializes")) {
        std::fprintf(stderr, "AppStorage::initializePortable error: %s\n", qPrintable(storageError));
        printSummary(0, 0, -1);
        return 1;
    }

    auto backend = RhineRender::createPresentationBackend(QStringLiteral("vulkan"));
    if (!check(backend != nullptr, "Vulkan backend factory returns an object")) {
        printSummary(0, 0, -1);
        return 1;
    }
    const bool initialized = backend->initialize(QSize(900, 600), true);
    if (!check(initialized, "Vulkan backend initializes")) {
        std::fprintf(stderr, "Vulkan backend initialize error: %s\n", qPrintable(backend->lastError()));
        backend->release();
        printSummary(0, 0, -1);
        return 1;
    }
    check(backend->ready(), "Vulkan backend reports ready after initialize");
    check(backend->rhi() != nullptr && backend->rhi()->backend() == QRhi::Vulkan,
          "QRhi backend is Vulkan");
    check(backend->window() != nullptr, "Vulkan backend exposes native window");
    if (failures) {
        backend->release();
        printSummary(0, 0, -1);
        return 1;
    }

    bool initialFramesOk = true;
    for (int i = 0; i < 2; ++i) {
        QCoreApplication::processEvents();
        initialFramesOk = drawVulkanBackendFrame(backend.get()) && initialFramesOk;
    }
    check(initialFramesOk, "two initial Vulkan backend frames render");
    if (failures) {
        backend->release();
        printSummary(0, 0, -1);
        return 1;
    }

    const QSize initialExtent = backend->extent();
    check(initialExtent.width() > 0 && initialExtent.height() > 0,
          "initial swapchain extent is non-empty");
    const quint64 skipsBefore = backend->resizeSkips();
    const quint64 recreatesBeforeDedup = backend->swapchainRecreates();
    const quint64 idleBeforeDedup = backend->deviceIdleWaits();
    check(backend->resize(initialExtent, false),
          "same-size non-forced resize returns true");
    check(backend->resizeSkips() == skipsBefore + 1,
          "same-size non-forced resize increments resizeSkips once");
    check(backend->swapchainRecreates() == recreatesBeforeDedup
              && backend->deviceIdleWaits() == idleBeforeDedup,
          "deduplicated resize performs no rebuild or idle-probe wait");
    QCoreApplication::processEvents();
    check(drawVulkanBackendFrame(backend.get()), "frame renders after deduplicated resize");
    if (failures) {
        backend->release();
        printSummary(0, 0, -1);
        return 1;
    }

    const quint64 recreatesBeforeForce = backend->swapchainRecreates();
    QElapsedTimer forceTimer;
    forceTimer.start();
    bool forceOk = backend->resize(initialExtent, true);
    int forceCalls = 1;
    while (forceOk && backend->swapchainRecreates() == recreatesBeforeForce
           && forceTimer.elapsed() < 2000) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
        forceOk = backend->resize(initialExtent, true);
        ++forceCalls;
    }
    if (!forceOk) {
        std::fprintf(stderr, "forced resize error: %s\n", qPrintable(backend->lastError()));
    }
    check(forceOk, "forced same-size resize succeeds within bounded retries");
    check(backend->swapchainRecreates() == recreatesBeforeForce + 1,
          "forced same-size resize rebuilds swapchain exactly once");
    check(forceTimer.elapsed() < 2000, "forced same-size rebuild finishes within 2s");
    QCoreApplication::processEvents();
    check(drawVulkanBackendFrame(backend.get()), "frame renders after forced same-size rebuild");
    if (failures) {
        backend->release();
        printSummary(forceCalls, 0, -1);
        return 1;
    }

    const QSize targetLogical(820, 580);
    backend->window()->resize(targetLogical);
    QElapsedTimer windowTimer;
    windowTimer.start();
    while (windowTimer.elapsed() < 500 && backend->window()->size() != targetLogical) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
    }
    const QSize requested = backend->window()->size() * backend->window()->devicePixelRatio();
    check(requested != initialExtent, "window resize produces a distinct requested pixel extent");
    const quint64 recreatesBeforeSize = backend->swapchainRecreates();
    QElapsedTimer sizeTimer;
    sizeTimer.start();
    bool sizeOk = backend->resize(requested, false);
    int sizeCalls = 1;
    while (sizeOk && (backend->extent() != requested
                      || backend->swapchainRecreates() == recreatesBeforeSize)
           && sizeTimer.elapsed() < 3000) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
        sizeOk = backend->resize(requested, false);
        ++sizeCalls;
    }
    if (!sizeOk) {
        std::fprintf(stderr, "different-size resize error: %s\n", qPrintable(backend->lastError()));
    }
    check(sizeOk, "different-size resize succeeds within bounded retries");
    check(backend->extent() == requested,
          "different-size resize reaches requested pixel extent");
    check(backend->swapchainRecreates() == recreatesBeforeSize + 1,
          "different-size resize rebuilds swapchain exactly once");
    check(sizeTimer.elapsed() < 3000, "different-size rebuild finishes within 3s");
    QCoreApplication::processEvents();
    check(drawVulkanBackendFrame(backend.get()), "frame renders at the new swapchain extent");
    if (failures) {
        backend->release();
        printSummary(forceCalls, sizeCalls, -1);
        return 1;
    }

    QElapsedTimer releaseTimer;
    releaseTimer.start();
    backend->release();
    const qint64 releaseMs = releaseTimer.elapsed();
    check(!backend->ready(), "Vulkan backend is not ready after release");
    check(releaseMs < 1000, "Vulkan backend release finishes without an unbounded wait");
    const bool passed = failures == 0;
    backend.reset();
    printSummary(forceCalls, sizeCalls, releaseMs);
    return passed ? 0 : 1;
#else
    std::fprintf(stderr, "SKIP: Vulkan backend check not built with Vulkan sources\n");
    return 77;
#endif
}
#else
int checkVulkanBackend() {
    std::fprintf(stderr, "SKIP: Vulkan backend check sources are disabled\n");
    return 77;
}
#endif
}

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    if (app.arguments().contains(QStringLiteral("--vulkan"))) {
        return checkVulkanOverlay();
    }
    if (app.arguments().contains(QStringLiteral("--vulkan-backend"))) {
        return checkVulkanBackend();
    }
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Direct3D12);
    QRhiD3D12InitParams parameters;
    if (!QRhi::probe(QRhi::D3D12, &parameters)) {
        std::fprintf(stderr, "SKIP: no D3D12 device available\n");
        return 77;
    }
    auto backend = RhineRender::createPresentationBackend(QStringLiteral("d3d12"));
    if (!backend || !backend->initialize(QSize(960, 540), true)) {
        std::fprintf(stderr, "D3D12 presentation initialization failed\n");
        return 1;
    }
    bool ok = backend->rhi()->backend() == QRhi::D3D12;
    for (int i = 0; i < 30 && ok; ++i) {
        QCoreApplication::processEvents();
        if (i == 15) {
            backend->window()->resize(1024, 600);
            QCoreApplication::processEvents();
        }
        ok = backend->resize({}, i == 15);
        RhineRender::PresentationBackend::Frame frame;
        ok = ok && backend->acquire(&frame) == RhineRender::PresentationBackend::AcquireResult::Ok;
        QRhiCommandBuffer *commands = nullptr;
        ok = ok && backend->beginFrame(frame, &commands) == QRhi::FrameOpSuccess;
        if (!ok) {
            break;
        }
        commands->beginPass(backend->target(frame), QColor(20, 30, 40), {1.0f, 0});
        commands->endPass();
        ok = backend->finishTarget(commands, frame) && backend->endFrame(frame, true);
    }
    ok = ok && backend->extent() == backend->window()->size() * backend->window()->devicePixelRatio();
    ok = ok && checkOffscreenOverlay(backend->rhi(), backend->window());
    backend->release();
    ok = ok && !backend->ready();
    std::fprintf(stderr, "D3D12 native presentation and offscreen overlay: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
