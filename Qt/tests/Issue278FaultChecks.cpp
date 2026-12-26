#include "LyricsScript.h"

#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QVector>
#include <QtCore/qtresource.h>
#include <cstdio>

// This target compiles LyricsScript.cpp against a test-only resource and a
// no-op product initializer, so missing dictionaries can be exercised without
// modifying the product or its embedded resources.
int qInitResources_rhine_lyrics_script() {
    return 0;
}

namespace {
int checks = 0;
int failures = 0;
int warningCount = 0;
int nonDictionaryWarnings = 0;

void check(bool condition, const char *message) {
    ++checks;
    if (!condition) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::fflush(stderr);
    }
}

bool same(const QJsonObject &a, const QJsonObject &b) {
    return QJsonDocument(a).toJson(QJsonDocument::Compact) ==
           QJsonDocument(b).toJson(QJsonDocument::Compact);
}

QJsonObject fixtureDocument() {
    QJsonObject word1;
    word1["text"] = QStringLiteral("頭");
    word1["startMs"] = 0;
    QJsonObject word2;
    word2["text"] = QStringLiteral("髮");
    word2["startMs"] = 500;
    QJsonObject line1;
    line1["text"] = QStringLiteral("頭髮");
    line1["translation"] = QStringLiteral("头发");
    line1["startMs"] = 0;
    line1["endMs"] = 1000;
    line1["words"] = QJsonArray{word1, word2};
    QJsonObject line2;
    line2["text"] = QStringLiteral("头发");
    line2["translation"] = QStringLiteral("頭髮");
    line2["startMs"] = 1000;
    line2["endMs"] = 2000;
    QJsonArray lines;
    lines.append(line1);
    lines.append(line2);
    QJsonObject document;
    document["plainText"] = QStringLiteral("頭髮 头发");
    document["lines"] = lines;
    return document;
}
} // namespace

int main(int argc, char **argv) {
    QCoreApplication application(argc, argv);
    qInstallMessageHandler([](QtMsgType type, const QMessageLogContext &, const QString &message) {
        if (message.startsWith(QStringLiteral("LyricsScript: dictionary unavailable, falling back to original text:"))) {
            ++warningCount;
            return;
        }
        if (type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg) {
            ++nonDictionaryWarnings;
            std::fprintf(stderr, "QT:%s\n", message.toUtf8().constData());
            std::fflush(stderr);
        }
    });

    // The test resource auto-registers before main; remove it so both
    // directions observe genuinely missing dictionaries first.
    Q_CLEANUP_RESOURCE(lyrics_script_test);
    check(!QFile::exists(QStringLiteral(":/lyrics-script/st-characters.tsv")),
          "test cleanup left st-characters visible");
    check(!QFile::exists(QStringLiteral(":/lyrics-script/st-phrases.tsv")),
          "test cleanup left st-phrases visible");
    check(!QFile::exists(QStringLiteral(":/lyrics-script/ts-characters.tsv")),
          "test cleanup left ts-characters visible");
    check(!QFile::exists(QStringLiteral(":/lyrics-script/ts-phrases.tsv")),
          "test cleanup left ts-phrases visible");

    check(!LyricsScript::resetFailedLoads(), "resetFailedLoads before any failure must return false");
    check(LyricsScript::convertText(QStringLiteral("頭髮"), LyricsScript::Mode::Original) == QStringLiteral("頭髮"),
          "Original mode changed text");
    check(warningCount == 0, "Original mode emitted a dictionary warning");
    check(LyricsScript::convertText(QString(), LyricsScript::Mode::Simplified).isEmpty(),
          "empty Simplified input did not stay empty");
    check(warningCount == 0, "empty Simplified input loaded a dictionary or warned");

    const QJsonObject sample = fixtureDocument();

    // Simplified direction fails first.
    check(LyricsScript::convertText(QStringLiteral("頭髮"), LyricsScript::Mode::Simplified) == QStringLiteral("頭髮"),
          "Simplified failure did not safely fall back to original text");
    check(warningCount == 1, "Simplified failure did not warn exactly once");
    check(LyricsScript::convertText(QStringLiteral("頭髮"), LyricsScript::Mode::Simplified) == QStringLiteral("頭髮"),
          "Simplified repeat failure changed text");
    check(warningCount == 1, "Simplified repeated conversion warned again");
    check(same(LyricsScript::convertDocument(sample, LyricsScript::Mode::Simplified), sample),
          "Simplified failure did not return document unchanged");
    check(warningCount == 1, "Simplified document fallback warned again");

    // Traditional direction independently fails and warns once.
    check(LyricsScript::convertText(QStringLiteral("头发"), LyricsScript::Mode::Traditional) == QStringLiteral("头发"),
          "Traditional failure did not safely fall back to original text");
    check(warningCount == 2, "Traditional failure did not warn exactly once");
    check(LyricsScript::convertText(QStringLiteral("头发"), LyricsScript::Mode::Traditional) == QStringLiteral("头发"),
          "Traditional repeat failure changed text");
    check(warningCount == 2, "Traditional repeated conversion warned again");
    check(same(LyricsScript::convertDocument(sample, LyricsScript::Mode::Traditional), sample),
          "Traditional failure did not return document unchanged");
    check(warningCount == 2, "Traditional document fallback warned again");

    // Both failed flags are cleared in one reset; a second reset reports none.
    check(LyricsScript::resetFailedLoads(), "resetFailedLoads did not report the two failed directions");
    check(!LyricsScript::resetFailedLoads(), "resetFailedLoads reported a failure twice");

    // Retrying while resources are still absent fails safely in both
    // directions and does not warn a second time.
    check(LyricsScript::convertText(QStringLiteral("頭髮"), LyricsScript::Mode::Simplified) == QStringLiteral("頭髮"),
          "Simplified retry while missing did not fall back");
    check(warningCount == 2, "Simplified retry while missing warned again");
    check(LyricsScript::convertText(QStringLiteral("头发"), LyricsScript::Mode::Traditional) == QStringLiteral("头发"),
          "Traditional retry while missing did not fall back");
    check(warningCount == 2, "Traditional retry while missing warned again");

    // Restore the test-only resource. Both directions are in the failed state,
    // which must still block use of the restored resource until reset clears it.
    Q_INIT_RESOURCE(lyrics_script_test);
    check(QFile::exists(QStringLiteral(":/lyrics-script/st-characters.tsv")) &&
              QFile::exists(QStringLiteral(":/lyrics-script/st-phrases.tsv")) &&
              QFile::exists(QStringLiteral(":/lyrics-script/ts-characters.tsv")) &&
              QFile::exists(QStringLiteral(":/lyrics-script/ts-phrases.tsv")),
          "test resource did not re-register all four tables");
    check(LyricsScript::convertText(QStringLiteral("頭髮"), LyricsScript::Mode::Simplified) == QStringLiteral("頭髮"),
          "Simplified failed state did not block use of restored resource");
    check(LyricsScript::convertText(QStringLiteral("头发"), LyricsScript::Mode::Traditional) == QStringLiteral("头发"),
          "Traditional failed state did not block use of restored resource");
    check(warningCount == 2, "blocked failed state emitted a new warning");
    check(LyricsScript::resetFailedLoads(), "resetFailedLoads did not report the two retry failures");
    check(!LyricsScript::resetFailedLoads(), "resetFailedLoads did not clear both retry failures");

    check(LyricsScript::convertText(QStringLiteral("頭髮"), LyricsScript::Mode::Simplified) == QStringLiteral("头发"),
          "Simplified conversion did not recover after restoring resource and resetting failure");
    check(LyricsScript::convertText(QStringLiteral("头发"), LyricsScript::Mode::Traditional) == QStringLiteral("頭髮"),
          "Traditional conversion did not recover after restoring resource and resetting failure");
    check(warningCount == 2, "successful recovery emitted additional warnings");

    const QJsonObject convertedSimplified = LyricsScript::convertDocument(sample, LyricsScript::Mode::Simplified);
    const QJsonObject convertedTraditional = LyricsScript::convertDocument(sample, LyricsScript::Mode::Traditional);
    check(convertedSimplified.value("plainText").toString() == QStringLiteral("头发 头发"),
          "Simplified document recovery did not convert plainText");
    check(convertedTraditional.value("plainText").toString() == QStringLiteral("頭髮 頭髮"),
          "Traditional document recovery did not convert plainText");
    check(convertedSimplified.value("lines").toArray().at(0).toObject().value("text").toString() ==
              QStringLiteral("头发"),
          "Simplified document recovery did not convert line text");
    check(convertedTraditional.value("lines").toArray().at(0).toObject().value("text").toString() ==
              QStringLiteral("頭髮"),
          "Traditional document recovery did not convert line text");
    check(!LyricsScript::resetFailedLoads(), "successful dictionaries produced a failed flag");
    check(nonDictionaryWarnings == 0, "unexpected Qt warning/critical was emitted");

    std::fprintf(stdout, "ISSUE278_FAULT_SUMMARY checks=%d failures=%d warnings=%d dictionary_warn_once=%d\n",
                 checks, failures, warningCount, (warningCount == 2 && nonDictionaryWarnings == 0) ? 1 : 0);
    std::fflush(stdout);
    return failures == 0 ? 0 : 1;
}
