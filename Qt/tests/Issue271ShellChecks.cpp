#include "Engine.h"
#include "render/PresentationBackend.h"
#include "render/PresentationStartupProbe.h"
#include "render/FrameGenerator.h"
#include "DeferredWindowTransition.h"
#include "fg/FgStats.h"
#include "fg/FgFrameTap.h"
#include "fg/AcquireBackoff.h"
#include "WindowsWindowSize.h"

#include <QtGlobal>
#include <QByteArray>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHash>
#include <QImage>
#include <QJsonArray>
#include <QList>
#include <QObject>
#include <QPoint>
#include <QPointer>
#include <QQuickRenderControl>
#include <QQuickWindow>
#include <QQmlContext>
#include <QQmlEngine>
#include <QScreen>
#include <QSize>
#include <QString>
#include <QThread>
#include <QUrl>
#include <QVariantMap>
#include <QVulkanInstance>
#include <QWindow>
#include <rhi/qrhi.h>
#include <array>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

// SceneLayerHost has no public way to clear its initial dirty flags or seed a
// headless layer, so expose its members in this test TU only. Its out-of-line
// public methods keep their normal mangling; we do not call its private methods.
#define private public
#include "render/SceneLayerHost.h"
#undef private
#include "render/PresentationShell.h"

namespace {

int gChecks = 0;
int gFailures = 0;

// PresentationShell::step() is out-of-line private. Replacing "private" with
// "public" would change MSVC's decorated member name, so expose the exact
// private members through the standard explicit-instantiation friend trick.
template <typename Tag, typename Tag::type M>
struct Steal {
    friend typename Tag::type probe(Tag) { return M; }
};

struct ShellStepTag {
    using type = void (PresentationShell::*)();
    friend type probe(ShellStepTag);
};
template struct Steal<ShellStepTag, &PresentationShell::step>;

struct ShellPresenterTag {
    using type = std::unique_ptr<RhineRender::PresentationBackend> PresentationShell::*;
    friend type probe(ShellPresenterTag);
};
template struct Steal<ShellPresenterTag, &PresentationShell::m_presenter>;

struct ShellWindowTag {
    using type = QWindow *PresentationShell::*;
    friend type probe(ShellWindowTag);
};
template struct Steal<ShellWindowTag, &PresentationShell::m_window>;

struct ShellRhiTag {
    using type = QRhi *PresentationShell::*;
    friend type probe(ShellRhiTag);
};
template struct Steal<ShellRhiTag, &PresentationShell::m_rhi>;

struct ShellHostTag {
    using type = std::unique_ptr<SceneLayerHost> PresentationShell::*;
    friend type probe(ShellHostTag);
};
template struct Steal<ShellHostTag, &PresentationShell::m_host>;

struct ShellSizeTag {
    using type = QSize PresentationShell::*;
    friend type probe(ShellSizeTag);
};
template struct Steal<ShellSizeTag, &PresentationShell::m_size>;

struct ShellDprTag {
    using type = qreal PresentationShell::*;
    friend type probe(ShellDprTag);
};
template struct Steal<ShellDprTag, &PresentationShell::m_dpr>;

struct ShellWindowDprTag {
    using type = qreal PresentationShell::*;
    friend type probe(ShellWindowDprTag);
};
template struct Steal<ShellWindowDprTag, &PresentationShell::m_windowDpr>;

struct ShellCompositeUboTag {
    using type = QRhiBuffer *PresentationShell::*;
    friend type probe(ShellCompositeUboTag);
};
template struct Steal<ShellCompositeUboTag, &PresentationShell::m_compositeUbo>;

struct ShellSamplerTag {
    using type = QRhiSampler *PresentationShell::*;
    friend type probe(ShellSamplerTag);
};
template struct Steal<ShellSamplerTag, &PresentationShell::m_sampler>;

struct ShellForcePresentTag {
    using type = bool PresentationShell::*;
    friend type probe(ShellForcePresentTag);
};
template struct Steal<ShellForcePresentTag, &PresentationShell::m_forcePresent>;

struct ShellPendingRealFrameTag {
    using type = bool PresentationShell::*;
    friend type probe(ShellPendingRealFrameTag);
};
template struct Steal<ShellPendingRealFrameTag, &PresentationShell::m_pendingRealFrame>;

struct ShellNeedRecreateTag {
    using type = bool PresentationShell::*;
    friend type probe(ShellNeedRecreateTag);
};
template struct Steal<ShellNeedRecreateTag, &PresentationShell::m_needRecreate>;

struct ShellPresentedFramesTag {
    using type = quint64 PresentationShell::*;
    friend type probe(ShellPresentedFramesTag);
};
template struct Steal<ShellPresentedFramesTag, &PresentationShell::m_presentedFrames>;

struct ShellFramesSinceRecreateTag {
    using type = int PresentationShell::*;
    friend type probe(ShellFramesSinceRecreateTag);
};
template struct Steal<ShellFramesSinceRecreateTag, &PresentationShell::m_framesSinceRecreate>;

struct ShellStoppedTag {
    using type = bool PresentationShell::*;
    friend type probe(ShellStoppedTag);
};
template struct Steal<ShellStoppedTag, &PresentationShell::m_stopped>;

template <typename Tag, typename Owner>
auto &privateMember(Owner &owner) {
    return owner.*probe(Tag {});
}

void callStep(PresentationShell &shell) {
    (shell.*probe(ShellStepTag {}))();
}

void check(bool condition, const char *what, int line) {
    ++gChecks;
    if (!condition) {
        ++gFailures;
        std::fprintf(stderr, "ISSUE271_R3_SHELL FAIL line=%d: %s\n", line, what);
    }
}

#define CHECK(cond) check((cond), #cond, __LINE__)

class FakeBackend final : public RhineRender::PresentationBackend {
  public:
    using AcquireResult = RhineRender::PresentationBackend::AcquireResult;

    bool initialize(QSize, bool, std::optional<QPoint> = {}) override {
        ++initializeCalls;
        return initializeOk;
    }
    QWindow *window() const override { return nullptr; }
    QRhi *rhi() const override { return nullptr; }
    bool resize(QSize pixels, bool force) override {
        ++resizeCalls;
        if (force) {
            ++forceResizeCalls;
            lastForceResize = pixels;
        }
        if (!resizeOk) {
            return false;
        }
        pixelExtent = pixels;
        return true;
    }
    AcquireResult acquire(Frame *frame) override {
        ++acquireCalls;
        AcquireResult result = defaultAcquire;
        if (!acquireQueue.empty()) {
            result = acquireQueue.front();
            acquireQueue.pop_front();
        }
        if (frame) {
            frame->imageIndex = 0;
        }
        return result;
    }
    QRhi::FrameOpResult beginFrame(const Frame &, QRhiCommandBuffer **commands) override {
        ++beginCalls;
        if (commands) {
            *commands = nullptr;
        }
        return beginOk ? QRhi::FrameOpSuccess : QRhi::FrameOpError;
    }
    QRhiRenderTarget *target(const Frame &) const override { return nullptr; }
    bool finishTarget(QRhiCommandBuffer *, const Frame &) override {
        ++finishTargetCalls;
        return true;
    }
    bool endFrame(const Frame &, bool rendered) override {
        ++endCalls;
        lastRendered = rendered;
        return endOk;
    }
    void release() override { ++releaseCalls; }
    bool supportsBoundedIdleConfirmation() const override { return boundedSupport; }
    bool confirmGpuIdle(int timeoutMs) override {
        ++confirmCalls;
        lastConfirmTimeoutMs = timeoutMs;
        return confirmOk;
    }
    void abandonGpuResources() override { ++abandonCalls; }
    bool ready() const override { return readyValue; }
    QSize extent() const override { return pixelExtent; }
    quint32 imageCount() const override { return 3; }
    QString formatName() const override { return QStringLiteral("BGRA8"); }
    QString presentModeName() const override { return QStringLiteral("FIFO"); }
    QString backendName() const override { return QStringLiteral("fake"); }
    QString lastError() const override { return errorValue; }

    bool initializeOk = true;
    bool resizeOk = true;
    bool beginOk = true;
    bool endOk = true;
    bool readyValue = true;
    bool boundedSupport = true;
    bool confirmOk = true;
    int initializeCalls = 0;
    int resizeCalls = 0;
    int forceResizeCalls = 0;
    int acquireCalls = 0;
    int beginCalls = 0;
    int finishTargetCalls = 0;
    int endCalls = 0;
    int releaseCalls = 0;
    int confirmCalls = 0;
    int abandonCalls = 0;
    int lastConfirmTimeoutMs = -1;
    bool lastRendered = false;
    QSize pixelExtent;
    QSize lastForceResize;
    AcquireResult defaultAcquire = AcquireResult::Ok;
    std::deque<AcquireResult> acquireQueue;
    QString errorValue;
};

void pumpEvents(int iterations = 8) {
    for (int i = 0; i < iterations; ++i) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(1);
    }
}

bool waitUntilExposed(QWindow &window, int budgetMs = 2000) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < budgetMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        if (window.isVisible() && window.isExposed()) {
            return true;
        }
        QThread::msleep(1);
    }
    return window.isVisible() && window.isExposed();
}

QSize effectiveWindowSize(QWindow &window) {
    QSize windowSize = window.size();
#ifdef Q_OS_WIN
    const QSize client = WindowsWindowSize::logicalClientSize(window);
    const QSize resolved =
        WindowsWindowSize::resolvedWindowSize(windowSize, client, window.devicePixelRatio());
    if (resolved.width() > 0 && resolved.height() > 0) {
        windowSize = resolved;
    }
#endif
    return windowSize;
}

SceneLayerHost *configureShell(PresentationShell &shell, FakeBackend *fake, Engine &engine,
                               QWindow &window) {
    privateMember<ShellPresenterTag>(shell).reset(fake);
    privateMember<ShellWindowTag>(shell) = &window;
    privateMember<ShellRhiTag>(shell) = reinterpret_cast<QRhi *>(0x10);
    const QSize windowSize = effectiveWindowSize(window);
    const qreal dpr = window.devicePixelRatio();
    privateMember<ShellSizeTag>(shell) = windowSize;
    privateMember<ShellDprTag>(shell) = dpr;
    privateMember<ShellWindowDprTag>(shell) = dpr;
    fake->pixelExtent = QSize(qMax(1, qRound(windowSize.width() * dpr)),
                              qMax(1, qRound(windowSize.height() * dpr)));
    auto host = std::make_unique<SceneLayerHost>();
    SceneLayerHost *hostPtr = host.get();
    host->m_valid = true;
    host->m_suspended = false;
    host->m_ratio = dpr;
    host->m_size = windowSize;
    host->m_sceneTargetReady = true;
    host->m_sceneLayerVisible = engine.sceneLayerVisible();
    host->m_sceneLayerFrozen = engine.sceneLayerFrozen();
    host->m_resourceRevision = engine.sceneRevision();
    host->m_hudResourceRevision = engine.hudRevision();
    host->m_renderedSceneRevision = engine.sceneRevision();
    host->m_scene.dirty = false;
    host->m_overlay.dirty = false;
    privateMember<ShellHostTag>(shell) = std::move(host);
    privateMember<ShellCompositeUboTag>(shell) = reinterpret_cast<QRhiBuffer *>(0x20);
    privateMember<ShellSamplerTag>(shell) = reinterpret_cast<QRhiSampler *>(0x30);
    privateMember<ShellForcePresentTag>(shell) = true;
    privateMember<ShellPendingRealFrameTag>(shell) = false;
    privateMember<ShellNeedRecreateTag>(shell) = false;
    return hostPtr;
}

void testHeldRecoveryCycles(Engine &engine, QQmlEngine &qml, QWindow &window) {
    FakeBackend *fake = new FakeBackend;
    {
        PresentationShell shell(qml, engine, QStringLiteral("vulkan"));
        configureShell(shell, fake, engine, window);
        const int framesBeforeSuccess = privateMember<ShellFramesSinceRecreateTag>(shell);
        for (int i = 0; i < 6; ++i) {
            fake->acquireQueue.push_back(FakeBackend::AcquireResult::Recovered);
        }
        fake->acquireQueue.push_back(FakeBackend::AcquireResult::Ok);
        fake->defaultAcquire = FakeBackend::AcquireResult::Ok;
        for (int i = 0; i < 6; ++i) {
            callStep(shell);
            CHECK(shell.heldRecoveries() == static_cast<quint64>(i + 1));
            CHECK(shell.recreateStreak() == 0);
            CHECK(!shell.failed());
            CHECK(privateMember<ShellPresentedFramesTag>(shell) == 0);
            CHECK(privateMember<ShellForcePresentTag>(shell));
            CHECK(fake->acquireCalls == i + 1);
            CHECK(fake->beginCalls == 0);
            CHECK(fake->endCalls == 0);
        }
        callStep(shell);
        CHECK(shell.heldRecoveries() == 6);
        CHECK(shell.recreateStreak() == 0);
        CHECK(!shell.failed());
        CHECK(fake->acquireCalls == 7);
        CHECK(fake->beginCalls == 1);
        CHECK(fake->endCalls == 1);
        CHECK(privateMember<ShellPresentedFramesTag>(shell) == 1);
        CHECK(privateMember<ShellNeedRecreateTag>(shell) == false);
        CHECK(privateMember<ShellForcePresentTag>(shell) == false);
        CHECK(privateMember<ShellFramesSinceRecreateTag>(shell) == framesBeforeSuccess + 1);
    }
    pumpEvents();
}

void testRealFailuresStillAccumulate(Engine &engine, QQmlEngine &qml, QWindow &window) {
    FakeBackend *fake = new FakeBackend;
    {
        PresentationShell shell(qml, engine, QStringLiteral("vulkan"));
        configureShell(shell, fake, engine, window);
        fake->defaultAcquire = FakeBackend::AcquireResult::OutOfDate;
        for (int i = 0; i < 6; ++i) {
            callStep(shell);
            CHECK(shell.recreateStreak() == i + 1);
            CHECK(shell.heldRecoveries() == 0);
            CHECK(privateMember<ShellPresentedFramesTag>(shell) == 0);
        }
        CHECK(shell.recreateStreak() == 6);
        CHECK(shell.failed());
        CHECK(!shell.lastError().isEmpty());
        CHECK(fake->forceResizeCalls == 5);
        CHECK(fake->acquireCalls == 6);
        CHECK(fake->beginCalls == 0);
        CHECK(fake->endCalls == 0);
    }
    pumpEvents();
}

void testIdleShutdown(Engine &engine, QQmlEngine &qml, QWindow &window) {
    FakeBackend *fake = new FakeBackend;
    QElapsedTimer timer;
    timer.start();
    {
        PresentationShell shell(qml, engine, QStringLiteral("vulkan"));
        configureShell(shell, fake, engine, window);
        fake->confirmOk = true;
        shell.shutdown();
        CHECK(!shell.shutdownAbandoned());
        CHECK(fake->confirmCalls == 1);
        CHECK(fake->lastConfirmTimeoutMs == 20);
        CHECK(fake->releaseCalls == 1);
        CHECK(fake->abandonCalls == 0);
        CHECK(privateMember<ShellRhiTag>(shell) == nullptr);
        CHECK(privateMember<ShellHostTag>(shell) == nullptr);
        CHECK(privateMember<ShellStoppedTag>(shell));
        CHECK(qml.rootContext()->contextProperty("rhineHostWindow").value<QWindow *>() == nullptr);
        shell.shutdown();
        CHECK(fake->confirmCalls == 1);
        CHECK(fake->releaseCalls == 1);
        CHECK(fake->abandonCalls == 0);
    }
    const qint64 elapsed = timer.elapsed();
    CHECK(elapsed < 100);
    pumpEvents();
}

void testAbandonedShutdown(Engine &engine, QQmlEngine &qml, QWindow &window) {
    FakeBackend *fake = new FakeBackend;
    QElapsedTimer timer;
    timer.start();
    {
        PresentationShell shell(qml, engine, QStringLiteral("vulkan"));
        configureShell(shell, fake, engine, window);
        fake->confirmOk = false;
        shell.shutdown();
        const qint64 shutdownMs = timer.elapsed();
        CHECK(shutdownMs < 100);
        CHECK(shell.shutdownAbandoned());
        CHECK(fake->confirmCalls == 1);
        CHECK(fake->lastConfirmTimeoutMs == 20);
        CHECK(fake->abandonCalls == 1);
        CHECK(fake->releaseCalls == 1);
        CHECK(privateMember<ShellRhiTag>(shell) == nullptr);
        CHECK(privateMember<ShellHostTag>(shell) == nullptr);
        CHECK(privateMember<ShellStoppedTag>(shell));
        CHECK(!window.isVisible());
        CHECK(qml.rootContext()->contextProperty("rhineHostWindow").value<QWindow *>() == nullptr);
        shell.shutdown();
        CHECK(fake->confirmCalls == 1);
        CHECK(fake->abandonCalls == 1);
        CHECK(fake->releaseCalls == 1);
    }
    const qint64 totalMs = timer.elapsed();
    CHECK(totalMs < 100);
    pumpEvents();
}

} // namespace

bool runIssue271ShellChecks(const QString &root) {
    gChecks = 0;
    gFailures = 0;
    Engine engine(root, true);
    QQmlEngine qml;
    QWindow window;
    window.setFlags(Qt::Window | Qt::FramelessWindowHint);
    window.resize(640, 480);
    window.show();
    const bool exposed = waitUntilExposed(window);
    CHECK(exposed);
    if (!exposed) {
        std::fprintf(stderr, "ISSUE271_R3_SHELL_SUMMARY checks=%d failures=%d exposed=0\n", gChecks,
                     gFailures);
        return false;
    }
    pumpEvents();
    testHeldRecoveryCycles(engine, qml, window);
    testRealFailuresStillAccumulate(engine, qml, window);
    testIdleShutdown(engine, qml, window);
    testAbandonedShutdown(engine, qml, window);
    std::printf("ISSUE271_R3_SHELL_SUMMARY checks=%d failures=%d\n", gChecks, gFailures);
    std::fflush(stdout);
    return gFailures == 0;
}
