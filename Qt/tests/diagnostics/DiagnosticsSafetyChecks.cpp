#include "../support/QtTestDiscovery.h"
#include "AppStorage.h"
#include "DiagnosticsDirectory.h"
#include "SentryTelemetry.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QTemporaryDir>

class DiagnosticsSafetyTests : public QObject {
    Q_OBJECT

private:
    RHINE_TEST(telemetry_consent_and_degradation, "遥测授权偏好校验、隔离持久化与未激活静默降级") {
        QTemporaryDir storage;
        QVERIFY(storage.isValid());
        QVERIFY(AppStorage::initializePortable(storage.path()).isEmpty());
        QVERIFY(!diagnosticsDirectory().isEmpty());

        // 授权偏好判定：PR 构建不注入 DSN，发布构建可能注入；测试显式覆盖无效与有效 DSN 两条路径，
        // 不依赖执行环境，并用 guard 保证任何断言失败提前返回时也还原原来的 SENTRY_DSN。
        const bool hadSentryDsn = qEnvironmentVariableIsSet("SENTRY_DSN");
        const QByteArray savedSentryDsn = qgetenv("SENTRY_DSN");
        struct SentryDsnGuard {
            bool wasSet;
            QByteArray value;
            SentryDsnGuard(bool set, const QByteArray &saved) : wasSet(set), value(saved) {}
            ~SentryDsnGuard() { restore(); }
            void restore() const {
                if (wasSet) {
                    qputenv("SENTRY_DSN", value);
                } else {
                    qunsetenv("SENTRY_DSN");
                }
            }
        } sentryDsnGuard(hadSentryDsn, savedSentryDsn);

        // 无效 DSN：空值与 off 为关闭，newConsent 为空，授权判定保持关闭。
        qputenv("SENTRY_DSN", QByteArrayLiteral("not-a-valid-dsn"));
        QVERIFY(!RhineSentry::configured());
        QVERIFY(!RhineSentry::preferenceEnabled(QString()));
        QVERIFY(!RhineSentry::preferenceEnabled(QString::fromLatin1(RhineSentry::DisabledPreference)));
        QVERIFY(RhineSentry::newConsent().isEmpty());
        QVERIFY(!RhineSentry::preferenceEnabled(QStringLiteral("consent")));

        // 有效 DSN：新生成的同意标识非空且授权判定为开启。
        qputenv("SENTRY_DSN", QByteArrayLiteral("https://public@example.invalid/1"));
        QVERIFY(RhineSentry::configured());
        const auto consent = RhineSentry::newConsent();
        QVERIFY(!consent.isEmpty());
        QVERIFY(RhineSentry::preferenceEnabled(consent));

        // 先还原原始 SENTRY_DSN，后续断言仍在被测前的环境下运行；guard 兜底提前 return。
        sentryDsnGuard.restore();

        // 偏好写入与读取在隔离存储中生效，关闭后不激活遥测。
        QVERIFY(RhineSentry::savePreference(QLatin1String(RhineSentry::DisabledPreference)));
        QCOMPARE(RhineSentry::preference(), QLatin1String(RhineSentry::DisabledPreference));
        QVERIFY(!RhineSentry::enabled());
        QVERIFY(!RhineSentry::active());

        // 未激活状态下各类埋点与上下文上报应静默降级、不崩溃。
        RhineSentry::foreground();
        RhineSentry::playbackActive();
        RhineSentry::playbackAction(RhineSentry::PlaybackAction::Play);
        RhineSentry::page(QStringLiteral("detail"), QString(), true, false, false);
        RhineSentry::action(QStringLiteral("probe"));
        RhineSentry::renderEvent(QStringLiteral("noop"));
        RhineSentry::audioBackend(RhineSentry::AudioBackend::Apple);
        RhineSentry::pluginInstallEvent(QStringLiteral("noop"));
        void *trace = RhineSentry::beginPlaybackPreparation();
        RhineSentry::finishPlaybackPreparation(trace, false);
        RhineSentry::stop();
        QVERIFY(!RhineSentry::active());
    }
};

int main(int argc, char **argv) {
    if (argc == 2 && QByteArrayView(argv[1]) == "--list-cases") {
        return listQtTests(DiagnosticsSafetyTests::staticMetaObject);
    }
    QCoreApplication app(argc, argv);
    DiagnosticsSafetyTests tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "DiagnosticsSafetyChecks.moc"
