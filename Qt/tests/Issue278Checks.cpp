#include "Host.h"
#include "LyricsController.h"
#include "LyricsScript.h"
#include "SettingsSchema.h"
#include "AppStorage.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QScopedValueRollback>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QVector>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <limits>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif

namespace {

int gChecks = 0;
int gFailures = 0;

void check(bool condition, const QString &message) {
    ++gChecks;
    if (!condition) {
        ++gFailures;
        const QByteArray text = message.toUtf8();
        std::fprintf(stderr, "FAIL: %s\n", text.constData());
        std::fflush(stderr);
    }
}

void expectEq(const QString &actual, const QString &expected, const QString &label) {
    check(actual == expected, label + QStringLiteral(" actual=[") + actual +
          QStringLiteral("] expected=[") + expected + QStringLiteral("]"));
}

void expectInt(qint64 actual, qint64 expected, const QString &label) {
    check(actual == expected, label + QStringLiteral(" actual=") + QString::number(actual) +
          QStringLiteral(" expected=") + QString::number(expected));
}

void expectDouble(double actual, double expected, const QString &label) {
    check(actual == expected, label + QStringLiteral(" actual=") + QString::number(actual, 'g', 17) +
          QStringLiteral(" expected=") + QString::number(expected, 'g', 17));
}

QByteArray compactJson(const QJsonObject &object) {
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

void expectObject(const QJsonObject &actual, const QJsonObject &expected, const QString &label) {
    check(actual == expected, label + QStringLiteral(" actual=[") + QString::fromUtf8(compactJson(actual)) +
          QStringLiteral("] expected=[") + QString::fromUtf8(compactJson(expected)) + QStringLiteral("]"));
}

QJsonObject freshObject(const QJsonObject &object) {
    return QJsonDocument::fromJson(compactJson(object)).object();
}

// Build a UTF-16 string from explicit code points so non-BMP test data does
// not depend on source-file encoding or compiler literal handling.
QString u4(std::initializer_list<uint> codepoints) {
    QString out;
    for (uint cp : codepoints) {
        if (cp <= 0xFFFF) {
            out.append(QChar(static_cast<ushort>(cp)));
        } else {
            const uint v = cp - 0x10000;
            out.append(QChar(static_cast<ushort>(0xD800 + (v >> 10))));
            out.append(QChar(static_cast<ushort>(0xDC00 + (v & 0x3FF))));
        }
    }
    return out;
}

// Test-only access to private controller state; no product header is changed.
template <typename Tag, typename Tag::type M>
struct Steal {
    friend typename Tag::type probe(Tag) { return M; }
};
struct ModeTag {
    using type = LyricsScript::Mode LyricsController::*;
    friend type probe(ModeTag);
};
struct ValidTag {
    using type = bool LyricsController::*;
    friend type probe(ValidTag);
};
struct RevisionTag {
    using type = quint64 LyricsController::*;
    friend type probe(RevisionTag);
};
struct RawDocTag {
    using type = QJsonObject LyricsController::*;
    friend type probe(RawDocTag);
};
struct ScriptDocTag {
    using type = QJsonObject LyricsController::*;
    friend type probe(ScriptDocTag);
};
template struct Steal<ModeTag, &LyricsController::m_lyricsScriptMode>;
template struct Steal<ValidTag, &LyricsController::m_scriptDocumentValid>;
template struct Steal<RevisionTag, &LyricsController::m_documentRevision>;
template struct Steal<RawDocTag, &LyricsController::m_document>;
template struct Steal<ScriptDocTag, &LyricsController::m_scriptDocument>;

LyricsScript::Mode modeOf(LyricsController &controller) {
    return controller.*probe(ModeTag{});
}
bool validOf(LyricsController &controller) {
    return controller.*probe(ValidTag{});
}
quint64 revisionOf(LyricsController &controller) {
    return controller.*probe(RevisionTag{});
}
QJsonObject &rawDocOf(LyricsController &controller) {
    return controller.*probe(RawDocTag{});
}
QJsonObject &scriptDocOf(LyricsController &controller) {
    return controller.*probe(ScriptDocTag{});
}

QJsonObject word(const QString &text, int start, int end) {
    return QJsonObject{{"text", text}, {"startMs", start}, {"endMs", end},
                       {"romanization", QStringLiteral("頭髮")}, {"note", QStringLiteral("頭髮 註記")}};
}

QJsonObject makeMetadataFixture() {
    const QString guai = u4({0x205E3});
    const QString lao = u4({0x35F2});

    QJsonArray words1{
        word(QStringLiteral("頭髮"), 0, 200), word(QStringLiteral(" "), 200, 220),
        word(QStringLiteral("乾淨"), 220, 420), word(QStringLiteral(" "), 420, 440),
        word(QStringLiteral("裏面"), 440, 640), word(QStringLiteral(" "), 640, 660),
        word(QStringLiteral("乾紅"), 660, 860), word(QStringLiteral(" "), 860, 880),
        word(QStringLiteral("二噁英"), 880, 1000)};
    QJsonObject line1{{"text", QStringLiteral("頭髮 乾淨 裏面 乾紅 二噁英")},
                      {"translation", QStringLiteral("乾紅 乾淨")},
                      {"startMs", 0}, {"endMs", 1000},
                      {"romanization", QStringLiteral("頭髮")},
                      {"note", QStringLiteral("頭髮 註記")}, {"words", words1}};

    QJsonArray words2{
        word(QStringLiteral("孩子"), 1000, 1150), word(QStringLiteral("请你"), 1150, 1300),
        word(QStringLiteral("别忘记"), 1300, 1650), word(QStringLiteral(" "), 1650, 1680),
        word(QStringLiteral("头发"), 1680, 2000)};
    QJsonObject line2{{"text", QStringLiteral("孩子请你别忘记 头发")},
                      {"translation", QStringLiteral("一出场 一出")},
                      {"startMs", 1000}, {"endMs", 2000},
                      {"romanization", QStringLiteral("頭髮")},
                      {"note", QStringLiteral("頭髮 註記")}, {"words", words2}};

    QJsonArray words3{word(guai, 2000, 2500), word(lao, 2500, 3000)};
    QJsonObject line3{{"text", guai + lao}, {"translation", QStringLiteral("頭髮 乾淨")},
                      {"startMs", 2000}, {"endMs", 3000},
                      {"romanization", QStringLiteral("頭髮")},
                      {"note", QStringLiteral("頭髮 註記")}, {"words", words3}};

    QJsonArray words4{word(QStringLiteral("一出"), 3000, 3200), word(QStringLiteral("场"), 3200, 4000)};
    QJsonObject line4{{"text", QStringLiteral("一出场")}, {"translation", QStringLiteral("干净")},
                      {"startMs", 3000}, {"endMs", 4000},
                      {"romanization", QStringLiteral("頭髮")},
                      {"note", QStringLiteral("頭髮 註記")}, {"words", words4}};

    QJsonArray words5{word(QStringLiteral("㓆x"), 4000, 4300), word(QStringLiteral("一出"), 4300, 4600),
                      word(QStringLiteral("场"), 4600, 5000)};
    QJsonObject line5{{"text", QStringLiteral("㓆x一出场")}, {"translation", QStringLiteral("里")},
                      {"startMs", 4000}, {"endMs", 5000},
                      {"romanization", QStringLiteral("頭髮")},
                      {"note", QStringLiteral("頭髮 註記")}, {"words", words5}};

    return QJsonObject{
        {"version", 1}, {"timing", "word"}, {"offsetMs", 0}, {"source", "local"},
        {"trackKey", "local:fixture:278"}, {"language", "zh-Hant"},
        {"romanization", QStringLiteral("頭髮 註記")}, {"title", QStringLiteral("頭髮 乾淨")},
        {"artist", QStringLiteral("乾紅")}, {"album", QStringLiteral("麪條")},
        {"plainText", QStringLiteral("頭髮 乾淨\n乾淨 裏面")},
        {"custom", QJsonObject{{"nested", QStringLiteral("頭髮")},
                               {"list", QJsonArray{QStringLiteral("乾淨"), 1, true}}}},
        {"lines", QJsonArray{line1, line2, line3, line4, line5}}};
}

QJsonObject setWordTexts(QJsonObject line, const QStringList &texts) {
    const QJsonArray words = line.value("words").toArray();
    QJsonArray output;
    for (int i = 0; i < words.size(); ++i) {
        QJsonObject item = words.at(i).toObject();
        if (i < texts.size()) {
            item["text"] = texts.at(i);
        }
        output.append(item);
    }
    line["words"] = output;
    return line;
}

QJsonObject buildExpectedMetadata(const QJsonObject &raw, LyricsScript::Mode mode) {
    QJsonObject expected = raw;
    QJsonArray lines = expected.value("lines").toArray();
    if (mode == LyricsScript::Mode::Simplified) {
        expected["plainText"] = QStringLiteral("头发 干净\n干净 里面");
        {
            QJsonObject line = lines.at(0).toObject();
            const QString phrase = QStringLiteral("二") + u4({0x2BAC7}) + QStringLiteral("英");
            line["text"] = QStringLiteral("头发 干净 里面 干红 ") + phrase;
            line["translation"] = QStringLiteral("干红 干净");
            line = setWordTexts(line, QStringList{
                QStringLiteral("头发"), QStringLiteral(" "), QStringLiteral("干净"), QStringLiteral(" "),
                QStringLiteral("里面"), QStringLiteral(" "), QStringLiteral("干红"), QStringLiteral(" "), phrase});
            lines[0] = line;
        }
        {
            QJsonObject line = lines.at(2).toObject();
            line["text"] = u4({0x34C6, 0x20D7E});
            line["translation"] = QStringLiteral("头发 干净");
            line = setWordTexts(line, QStringList{u4({0x34C6}), u4({0x20D7E})});
            lines[2] = line;
        }
    } else if (mode == LyricsScript::Mode::Traditional) {
        {
            QJsonObject line = lines.at(1).toObject();
            line["text"] = QStringLiteral("孩子請你別忘記 頭髮");
            line["translation"] = QStringLiteral("一出場 一齣");
            line = setWordTexts(line, QStringList{
                QStringLiteral("孩子"), QStringLiteral("請你"), QStringLiteral("別忘記"),
                QStringLiteral(" "), QStringLiteral("頭髮")});
            lines[1] = line;
        }
        {
            QJsonObject line = lines.at(3).toObject();
            line["text"] = QStringLiteral("一出場");
            line["translation"] = QStringLiteral("乾淨");
            line = setWordTexts(line, QStringList{QStringLiteral("一出"), QStringLiteral("場")});
            lines[3] = line;
        }
        {
            QJsonObject line = lines.at(4).toObject();
            const QString guai = u4({0x205E3});
            line["text"] = guai + QStringLiteral("x一齣場");
            line["translation"] = QStringLiteral("裏");
            line = setWordTexts(line, QStringList{guai + QStringLiteral("x"), QStringLiteral("一齣"),
                                                   QStringLiteral("場")});
            lines[4] = line;
        }
    }
    expected["lines"] = lines;
    return expected;
}

void checkJoinInvariant(const QJsonObject &document, const QString &label) {
    const QJsonArray lines = document.value("lines").toArray();
    for (int i = 0; i < lines.size(); ++i) {
        const QJsonObject line = lines.at(i).toObject();
        const QJsonArray words = line.value("words").toArray();
        QString joined;
        for (const QJsonValue &value : words) {
            joined += value.toObject().value("text").toString();
        }
        expectEq(joined, line.value("text").toString(),
                 label + QStringLiteral(" line %1 words join equals text").arg(i));
    }
}

QJsonObject lineDocument(const QString &text, const QStringList &wordTexts,
                         const QString &translation = QString()) {
    QJsonArray words;
    for (int i = 0; i < wordTexts.size(); ++i) {
        words.append(QJsonObject{{"text", wordTexts.at(i)}, {"startMs", i * 10}, {"endMs", i * 10 + 10},
                                 {"note", QStringLiteral("保留")}});
    }
    QJsonObject line{{"text", text}, {"translation", translation}, {"startMs", 0}, {"endMs", 1000},
                     {"words", words}};
    return QJsonObject{{"lines", QJsonArray{line}}};
}

QJsonObject firstLine(const QJsonObject &document) {
    return document.value("lines").toArray().at(0).toObject();
}

void checkModesAndText() {
    check(LyricsScript::modeFromPreference(QStringLiteral("original")) == LyricsScript::Mode::Original,
          QStringLiteral("modeFromPreference original"));
    check(LyricsScript::modeFromPreference(QStringLiteral("simplified")) == LyricsScript::Mode::Simplified,
          QStringLiteral("modeFromPreference simplified"));
    check(LyricsScript::modeFromPreference(QStringLiteral("traditional")) == LyricsScript::Mode::Traditional,
          QStringLiteral("modeFromPreference traditional"));
    for (const QString &value : {QString(), QStringLiteral("Simplified"), QStringLiteral("traditional "),
                                 QStringLiteral("bogus"), QStringLiteral("原樣")}) {
        check(LyricsScript::modeFromPreference(value) == LyricsScript::Mode::Original,
              QStringLiteral("modeFromPreference fallback for [%1]").arg(value));
    }

    const QString simpPhrase = QStringLiteral("二") + u4({0x2BAC7}) + QStringLiteral("英");
    const QString simpUnits = u4({0x34C6, 0x20D7E});
    const QString tradUnits = u4({0x205E3, 0x35F2});
    const QString tradX = u4({0x205E3}) + QStringLiteral("x");

    const struct TextCase {
        QString input;
        QString simplified;
        QString traditional;
    } textCases[] = {
        {QStringLiteral("頭髮"), QStringLiteral("头发"), QStringLiteral("頭髮")},
        {QStringLiteral("乾淨"), QStringLiteral("干净"), QStringLiteral("乾淨")},
        {QStringLiteral("裏面"), QStringLiteral("里面"), QStringLiteral("裏面")},
        {QStringLiteral("麪條"), QStringLiteral("面条"), QStringLiteral("麪條")},
        {QStringLiteral("麵條"), QStringLiteral("面条"), QStringLiteral("麵條")},
        {QStringLiteral("乾紅"), QStringLiteral("干红"), QStringLiteral("乾紅")},
        {QStringLiteral("乾斷食"), QStringLiteral("干断食"), QStringLiteral("乾斷食")},
        {QStringLiteral("情有獨鍾"), QStringLiteral("情有独钟"), QStringLiteral("情有獨鍾")},
        {QStringLiteral("二噁英"), simpPhrase, QStringLiteral("二噁英")},
        {QStringLiteral("一目瞭然"), QStringLiteral("一目了然"), QStringLiteral("一目瞭然")},
        {QStringLiteral("著"), QStringLiteral("著"), QStringLiteral("著")},
        {QStringLiteral("乾"), QStringLiteral("干"), QStringLiteral("乾")},
        {QStringLiteral("噁"), QStringLiteral("恶"), QStringLiteral("噁")},
        {tradUnits, simpUnits, tradUnits},
        {QStringLiteral("孩子请你别忘记"), QStringLiteral("孩子请你别忘记"), QStringLiteral("孩子請你別忘記")},
        {QStringLiteral("头发"), QStringLiteral("头发"), QStringLiteral("頭髮")},
        {QStringLiteral("干净"), QStringLiteral("干净"), QStringLiteral("乾淨")},
        {QStringLiteral("里面"), QStringLiteral("里面"), QStringLiteral("裏面")},
        {QStringLiteral("面条"), QStringLiteral("面条"), QStringLiteral("麪條")},
        {QStringLiteral("一出场"), QStringLiteral("一出场"), QStringLiteral("一出場")},
        {QStringLiteral("一出"), QStringLiteral("一出"), QStringLiteral("一齣")},
        {QStringLiteral("㓆x"), QStringLiteral("㓆x"), tradX},
        {QStringLiteral("㓆x一出场"), QStringLiteral("㓆x一出场"), tradX + QStringLiteral("一出場")},
        {QStringLiteral("发"), QStringLiteral("发"), QStringLiteral("發")},
        {QStringLiteral("干"), QStringLiteral("干"), QStringLiteral("幹")},
        {QStringLiteral("頭髮 乾淨 裏面 乾紅 二噁英"),
         QStringLiteral("头发 干净 里面 干红 ") + simpPhrase,
         QStringLiteral("頭髮 乾淨 裏面 乾紅 二噁英")},
        {QStringLiteral("孩子请你别忘记 头发"), QStringLiteral("孩子请你别忘记 头发"),
         QStringLiteral("孩子請你別忘記 頭髮")},
        {QStringLiteral("一出场 一出"), QStringLiteral("一出场 一出"), QStringLiteral("一出場 一齣")},
        {QStringLiteral("乾紅 二噁英 一出场"), QStringLiteral("干红 ") + simpPhrase + QStringLiteral(" 一出场"),
         QStringLiteral("乾紅 二噁英 一出場")},
    };
    for (const TextCase &item : textCases) {
        expectEq(LyricsScript::convertText(item.input, LyricsScript::Mode::Simplified), item.simplified,
                 QStringLiteral("Simplified [%1]").arg(item.input));
        expectEq(LyricsScript::convertText(item.input, LyricsScript::Mode::Traditional), item.traditional,
                 QStringLiteral("Traditional [%1]").arg(item.input));
        expectEq(LyricsScript::convertText(item.input, LyricsScript::Mode::Original), item.input,
                 QStringLiteral("Original [%1]").arg(item.input));
    }

    const QString unmapped = QStringLiteral("abc 123!? ") + u4({0x1F600, 0x20000}) +
                             QStringLiteral("あア한 著");
    expectEq(LyricsScript::convertText(unmapped, LyricsScript::Mode::Simplified), unmapped,
             QStringLiteral("unmapped Simplified"));
    expectEq(LyricsScript::convertText(unmapped, LyricsScript::Mode::Traditional), unmapped,
             QStringLiteral("unmapped Traditional"));
}

void checkDocumentTransforms() {
    const QJsonObject raw = makeMetadataFixture();
    const QByteArray rawBefore = compactJson(raw);

    const QJsonObject original = LyricsScript::convertDocument(raw, LyricsScript::Mode::Original);
    check(compactJson(original) == rawBefore, QStringLiteral("Original document must equal raw"));
    check(compactJson(raw) == rawBefore, QStringLiteral("raw document mutated by Original"));

    for (const auto mode : {LyricsScript::Mode::Simplified, LyricsScript::Mode::Traditional}) {
        const QString modeName = mode == LyricsScript::Mode::Simplified ? QStringLiteral("Simplified")
                                                                         : QStringLiteral("Traditional");
        const QJsonObject converted = LyricsScript::convertDocument(raw, mode);
        const QJsonObject expected = buildExpectedMetadata(raw, mode);
        expectObject(converted, expected, modeName + QStringLiteral(" metadata fixture"));
        check(compactJson(raw) == rawBefore, modeName + QStringLiteral(" conversion mutated raw document"));
        expectInt(converted.value("lines").toArray().size(), raw.value("lines").toArray().size(),
                  modeName + QStringLiteral(" line count"));
        if (converted.value("lines").toArray().size() == raw.value("lines").toArray().size()) {
            for (int i = 0; i < raw.value("lines").toArray().size(); ++i) {
                const QJsonObject rawLine = raw.value("lines").toArray().at(i).toObject();
                const QJsonObject outLine = converted.value("lines").toArray().at(i).toObject();
                expectInt(outLine.value("words").toArray().size(), rawLine.value("words").toArray().size(),
                          modeName + QStringLiteral(" line %1 word count").arg(i));
                expectDouble(outLine.value("startMs").toDouble(), rawLine.value("startMs").toDouble(),
                             modeName + QStringLiteral(" line %1 startMs").arg(i));
                expectDouble(outLine.value("endMs").toDouble(), rawLine.value("endMs").toDouble(),
                             modeName + QStringLiteral(" line %1 endMs").arg(i));
            }
        }
        checkJoinInvariant(converted, modeName);
    }

    // A phrase spanning word boundaries is converted as a whole line and
    // sliced at the original UTF-16 word boundaries when every word preserves
    // its length and no boundary splits a surrogate pair. Independent per-word
    // conversion would give 一齣 + 場 for 一出场, so this distinguishes the
    // slice path from fallback. Length-changing fallback, surrogate-boundary
    // guards, and malformed word arrays follow below.
    {
        const QJsonObject out = LyricsScript::convertDocument(
            lineDocument(QStringLiteral("一出场"), QStringList{QStringLiteral("一出"), QStringLiteral("场")},
                         QStringLiteral("干净")), LyricsScript::Mode::Traditional);
        const QJsonObject line = firstLine(out);
        expectEq(line.value("text").toString(), QStringLiteral("一出場"),
                 QStringLiteral("cross-word phrase Traditional line text"));
        expectEq(line.value("words").toArray().at(0).toObject().value("text").toString(), QStringLiteral("一出"),
                 QStringLiteral("cross-word phrase Traditional word 0"));
        expectEq(line.value("words").toArray().at(1).toObject().value("text").toString(), QStringLiteral("場"),
                 QStringLiteral("cross-word phrase Traditional word 1"));
        expectEq(line.value("translation").toString(), QStringLiteral("乾淨"),
                 QStringLiteral("cross-word phrase Traditional translation"));
        checkJoinInvariant(out, QStringLiteral("cross-word phrase Traditional"));
    }
    {
        const QJsonObject out = LyricsScript::convertDocument(
            lineDocument(QStringLiteral("七逕"), QStringList{QStringLiteral("七"), QStringLiteral("逕")},
                         QStringLiteral("干净")), LyricsScript::Mode::Simplified);
        const QJsonObject line = firstLine(out);
        expectEq(line.value("text").toString(), QStringLiteral("七迳"),
                 QStringLiteral("cross-word phrase Simplified line text"));
        expectEq(line.value("words").toArray().at(0).toObject().value("text").toString(), QStringLiteral("七"),
                 QStringLiteral("cross-word phrase Simplified word 0"));
        expectEq(line.value("words").toArray().at(1).toObject().value("text").toString(), QStringLiteral("迳"),
                 QStringLiteral("cross-word phrase Simplified word 1"));
        expectEq(line.value("translation").toString(), QStringLiteral("干净"),
                 QStringLiteral("cross-word phrase Simplified translation"));
        checkJoinInvariant(out, QStringLiteral("cross-word phrase Simplified"));
    }
    {
        const QJsonObject out = LyricsScript::convertDocument(
            lineDocument(QStringLiteral("㓆x一出场"),
                         QStringList{QStringLiteral("㓆x"), QStringLiteral("一出"), QStringLiteral("场")},
                         QStringLiteral("里")), LyricsScript::Mode::Traditional);
        const QJsonObject line = firstLine(out);
        const QString guai = u4({0x205E3});
        expectEq(line.value("text").toString(), guai + QStringLiteral("x一齣場"),
                 QStringLiteral("length-change fallback line text"));
        expectEq(line.value("words").toArray().at(0).toObject().value("text").toString(),
                 guai + QStringLiteral("x"), QStringLiteral("length-change fallback word 0"));
        expectEq(line.value("words").toArray().at(1).toObject().value("text").toString(),
                 QStringLiteral("一齣"), QStringLiteral("length-change fallback word 1"));
        expectEq(line.value("words").toArray().at(2).toObject().value("text").toString(),
                 QStringLiteral("場"), QStringLiteral("length-change fallback word 2"));
        expectEq(line.value("translation").toString(), QStringLiteral("裏"),
                 QStringLiteral("length-change fallback translation"));
        checkJoinInvariant(out, QStringLiteral("length-change fallback"));
    }
    {
        const QJsonObject out = LyricsScript::convertDocument(
            lineDocument(u4({0x205E3, 0x35F2}), QStringList{u4({0x205E3}), u4({0x35F2})}),
            LyricsScript::Mode::Simplified);
        const QJsonObject line = firstLine(out);
        expectEq(line.value("text").toString(), u4({0x34C6, 0x20D7E}),
                 QStringLiteral("surrogate-boundary line text"));
        expectEq(line.value("words").toArray().at(0).toObject().value("text").toString(), u4({0x34C6}),
                 QStringLiteral("surrogate-boundary word 0"));
        expectEq(line.value("words").toArray().at(1).toObject().value("text").toString(), u4({0x20D7E}),
                 QStringLiteral("surrogate-boundary word 1"));
        checkJoinInvariant(out, QStringLiteral("surrogate-boundary"));
    }
    {
        const QJsonObject out = LyricsScript::convertDocument(
            lineDocument(QStringLiteral("二噁英 頭髮"),
                         QStringList{QStringLiteral("二噁英"), QStringLiteral(" "), QStringLiteral("頭髮")}),
            LyricsScript::Mode::Simplified);
        const QJsonObject line = firstLine(out);
        const QString phrase = QStringLiteral("二") + u4({0x2BAC7}) + QStringLiteral("英");
        expectEq(line.value("text").toString(), phrase + QStringLiteral(" 头发"),
                 QStringLiteral("expansion fallback line text"));
        expectEq(line.value("words").toArray().at(0).toObject().value("text").toString(), phrase,
                 QStringLiteral("expansion fallback word 0"));
        expectEq(line.value("words").toArray().at(2).toObject().value("text").toString(),
                 QStringLiteral("头发"), QStringLiteral("expansion fallback word 2"));
        checkJoinInvariant(out, QStringLiteral("expansion fallback"));
    }
    {
        const QJsonArray words{
            QJsonObject{{"text", QStringLiteral("头")}, {"startMs", 1}},
            QJsonValue(QStringLiteral("oops")),
            QJsonObject{{"startMs", 2}},
            QJsonObject{{"text", QStringLiteral("发X")}, {"startMs", 3}},
            QJsonObject{{"text", QStringLiteral("头发")}, {"startMs", 4}}};
        const QJsonObject malformed{{"lines", QJsonArray{QJsonObject{
            {"text", QStringLiteral("头发")}, {"translation", QStringLiteral("干净")}, {"words", words}}}}};
        const QByteArray before = compactJson(malformed);
        const QJsonObject out = LyricsScript::convertDocument(malformed, LyricsScript::Mode::Traditional);
        const QJsonObject line = firstLine(out);
        const QJsonArray outWords = line.value("words").toArray();
        expectEq(line.value("text").toString(), QStringLiteral("頭髮"), QStringLiteral("malformed line text"));
        expectEq(line.value("translation").toString(), QStringLiteral("乾淨"), QStringLiteral("malformed translation"));
        expectInt(outWords.size(), 5, QStringLiteral("malformed word count"));
        if (outWords.size() == 5) {
            expectEq(outWords.at(0).toObject().value("text").toString(), QStringLiteral("頭"),
                     QStringLiteral("malformed word 0"));
            check(outWords.at(1).isString() && outWords.at(1).toString() == QStringLiteral("oops"),
                  QStringLiteral("malformed word 1 must stay the string oops"));
            check(outWords.at(2).isObject() && !outWords.at(2).toObject().contains(QStringLiteral("text")) &&
                      outWords.at(2).toObject().value("startMs").toInt() == 2,
                  QStringLiteral("malformed word 2 must stay an object without text"));
            expectEq(outWords.at(3).toObject().value("text").toString(), QStringLiteral("發X"),
                     QStringLiteral("malformed word 3"));
            expectEq(outWords.at(4).toObject().value("text").toString(), QStringLiteral("頭髮"),
                     QStringLiteral("malformed word 4"));
        }
        check(compactJson(malformed) == before, QStringLiteral("malformed input mutated"));
    }
    {
        const QJsonObject out = LyricsScript::convertDocument(
            lineDocument(QStringLiteral("头发"), QStringList{QStringLiteral("头"), QStringLiteral("发X")}),
            LyricsScript::Mode::Traditional);
        const QJsonObject line = firstLine(out);
        expectEq(line.value("text").toString(), QStringLiteral("頭髮"), QStringLiteral("join mismatch line text"));
        expectEq(line.value("words").toArray().at(0).toObject().value("text").toString(), QStringLiteral("頭"),
                 QStringLiteral("join mismatch word 0"));
        expectEq(line.value("words").toArray().at(1).toObject().value("text").toString(), QStringLiteral("發X"),
                 QStringLiteral("join mismatch word 1"));
    }
    {
        const QJsonObject input{{"lines", QJsonArray{QJsonObject{
            {"text", QStringLiteral("头发")}, {"translation", 42}, {"words", QStringLiteral("not-array")}}}}};
        const QJsonObject out = LyricsScript::convertDocument(input, LyricsScript::Mode::Traditional);
        const QJsonObject line = firstLine(out);
        expectEq(line.value("text").toString(), QStringLiteral("頭髮"), QStringLiteral("non-array words line text"));
        check(line.value("translation").isDouble() && line.value("translation").toInt() == 42,
              QStringLiteral("non-string translation was not preserved"));
        check(line.value("words").isString() && line.value("words").toString() == QStringLiteral("not-array"),
              QStringLiteral("non-array words was not preserved"));
    }
    {
        const QJsonObject input{{"plainText", QStringLiteral("頭髮")}, {"lines", QStringLiteral("not-array")},
                                {"other", QStringLiteral("乾淨")}};
        const QJsonObject out = LyricsScript::convertDocument(input, LyricsScript::Mode::Simplified);
        expectEq(out.value("plainText").toString(), QStringLiteral("头发"),
                 QStringLiteral("non-array lines plainText converted"));
        check(out.value("lines").isString() && out.value("lines").toString() == QStringLiteral("not-array"),
              QStringLiteral("non-array lines was not preserved"));
        expectEq(out.value("other").toString(), QStringLiteral("乾淨"), QStringLiteral("non-whitelisted field changed"));
    }
    {
        const QJsonObject input{{"lines", QJsonArray{QStringLiteral("raw-string"), 7,
                                                     QJsonObject{{"text", QStringLiteral("头发")}}}}};
        const QJsonObject out = LyricsScript::convertDocument(input, LyricsScript::Mode::Traditional);
        const QJsonArray lines = out.value("lines").toArray();
        expectInt(lines.size(), 3, QStringLiteral("non-object lines count"));
        check(lines.size() == 3 && lines.at(0).isString() && lines.at(0).toString() == QStringLiteral("raw-string"),
              QStringLiteral("non-object line 0 changed"));
        check(lines.size() == 3 && lines.at(1).isDouble() && lines.at(1).toInt() == 7,
              QStringLiteral("non-object line 1 changed"));
        if (lines.size() == 3) {
            expectEq(lines.at(2).toObject().value("text").toString(), QStringLiteral("頭髮"),
                     QStringLiteral("object line after non-object lines"));
        }
    }
    {
        check(LyricsScript::convertDocument(QJsonObject{}, LyricsScript::Mode::Simplified).isEmpty(),
              QStringLiteral("empty document must convert to empty"));
        const QJsonObject input{{"plainText", QString()},
                                {"lines", QJsonArray{QJsonObject{{"text", QString()}, {"translation", QString()},
                                                                 {"words", QJsonArray{}}},
                                                     QJsonObject{{"startMs", 5}, {"translation", QString()}}}}};
        check(LyricsScript::convertDocument(input, LyricsScript::Mode::Simplified) == input,
              QStringLiteral("empty strings/missing fields must stay unchanged"));
        check(LyricsScript::convertText(QString(), LyricsScript::Mode::Traditional).isEmpty(),
              QStringLiteral("empty text must stay empty"));
    }
}

void checkWordBoundaryOffsetOracle(const QString &prefix) {
    struct OffsetCase {
        QString label;
        LyricsScript::Mode mode;
        QString text;
        QStringList words;
        QStringList expectedWords;
        bool expectsSlice = false;
    };

    // TSV evidence (Qt/resources/lyrics-script):
    // - st-characters.tsv: 㓆 -> 𠗣 (1 -> 2 UTF-16 units), 𠆲 -> 儣 (2 -> 1)
    // - ts-phrases.tsv:    二噁英 -> 二𫫇英 (+1 UTF-16 unit in this context)
    // - ts-characters.tsv: 𠗣 -> 㓆 (2 -> 1), 㗲 -> 𠵾 (1 -> 2)
    // - st-phrases.tsv:21 一出场 -> 一出場 (independent words 一齣 + 場);
    //   st-phrases.tsv:14 一冲性子 -> 一沖性子 (independent words 一衝 + 性子);
    //   st-phrases.tsv:17 一出剧 -> 一齣劇 (independent words 一 + 出劇)
    // - ts-phrases.tsv:3 七逕 -> 七迳; :5 上鍊 -> 上链; :2 一目瞭然 -> 一目了然
    // Oracle: cross-word phrases are converted on the whole line and sliced at
    // original UTF-16 word boundaries only when every per-word conversion keeps
    // its UTF-16 length and no boundary splits a surrogate pair. Length-changing
    // or surrogate-unsafe cases must fall back to independent per-word
    // conversion with line.text equal to the joined words.
    const QString lu = u4({0x34C6});        // 㓆
    const QString guai = u4({0x205E3});     // 𠗣
    const QString jian = u4({0x201B2});     // 𠆲
    const QString fang = u4({0x5123});      // 儣
    const QString jiao = u4({0x35F2});      // 㗲
    const QString jiaoFan = u4({0x20D7E});  // 𠵾
    const QString eying = QStringLiteral("二") + u4({0x2BAC7}) + QStringLiteral("英"); // 二𫫇英

    const QVector<OffsetCase> cases{
        // Traditional: word 0 expands (+1), word 1 contracts (-1); the total
        // UTF-16 length is unchanged but the word 0 boundary moves from 2 to 3.
        {QStringLiteral("traditional-offset-expand-contract"), LyricsScript::Mode::Traditional,
         lu + QStringLiteral("a") + jian,
         QStringList{lu + QStringLiteral("a"), jian},
         QStringList{guai + QStringLiteral("a"), fang}},
        // Traditional reversed: contraction first, expansion second; a naive
        // slice at the old boundary lands inside the converted surrogate pair.
        {QStringLiteral("traditional-offset-contract-expand-fallback"), LyricsScript::Mode::Traditional,
         jian + QStringLiteral("a") + lu,
         QStringList{jian + QStringLiteral("a"), lu},
         QStringList{fang + QStringLiteral("a"), guai}},
        // Simplified: phrase expansion (+1) cancels character contraction (-1).
        {QStringLiteral("simplified-offset-expand-contract"), LyricsScript::Mode::Simplified,
         QStringLiteral("二噁英a") + guai,
         QStringList{QStringLiteral("二噁英a"), guai},
         QStringList{eying + QStringLiteral("a"), lu}},
        // Simplified reversed: contraction first, expansion second; the word
        // boundary falls inside the converted surrogate pair (fallback path).
        {QStringLiteral("simplified-offset-contract-expand-fallback"), LyricsScript::Mode::Simplified,
         guai + QStringLiteral("a") + jiao,
         QStringList{guai + QStringLiteral("a"), jiao},
         QStringList{lu + QStringLiteral("a"), jiaoFan}},
        // Empty word entries, count, and order must remain intact while the
        // non-empty word boundaries move.
        {QStringLiteral("traditional-offset-empty-words"), LyricsScript::Mode::Traditional,
         lu + QStringLiteral("a") + jian,
         QStringList{QString(), lu + QStringLiteral("a"), QString(), jian, QString()},
         QStringList{QString(), guai + QStringLiteral("a"), QString(), fang, QString()}},
        // Cross-word phrases that remain sliceable: whole-line conversion wins
        // over independent per-word conversion while UTF-16 lengths match.
        {QStringLiteral("traditional-cross-word-yichuchang"), LyricsScript::Mode::Traditional,
         QStringLiteral("一出场"), QStringList{QStringLiteral("一出"), QStringLiteral("场")},
         QStringList{QStringLiteral("一出"), QStringLiteral("場")}, true},
        {QStringLiteral("traditional-cross-word-yichongxingzi"), LyricsScript::Mode::Traditional,
         QStringLiteral("一冲性子"), QStringList{QStringLiteral("一冲"), QStringLiteral("性子")},
         QStringList{QStringLiteral("一沖"), QStringLiteral("性子")}, true},
        {QStringLiteral("traditional-cross-word-yichuju"), LyricsScript::Mode::Traditional,
         QStringLiteral("一出剧"), QStringList{QStringLiteral("一"), QStringLiteral("出剧")},
         QStringList{QStringLiteral("一"), QStringLiteral("齣劇")}, true},
        {QStringLiteral("simplified-cross-word-qijing"), LyricsScript::Mode::Simplified,
         QStringLiteral("七逕"), QStringList{QStringLiteral("七"), QStringLiteral("逕")},
         QStringList{QStringLiteral("七"), QStringLiteral("迳")}, true},
        {QStringLiteral("simplified-cross-word-shanglian"), LyricsScript::Mode::Simplified,
         QStringLiteral("上鍊"), QStringList{QStringLiteral("上"), QStringLiteral("鍊")},
         QStringList{QStringLiteral("上"), QStringLiteral("链")}, true},
        {QStringLiteral("simplified-cross-word-yimuliaoran"), LyricsScript::Mode::Simplified,
         QStringLiteral("一目瞭然"), QStringList{QStringLiteral("一目瞭"), QStringLiteral("然")},
         QStringList{QStringLiteral("一目了"), QStringLiteral("然")}, true},
    };

    for (const OffsetCase &item : cases) {
        const QString label = prefix + item.label;
        const QString expectedText = item.expectedWords.join(QString());
        const QString wholeConverted = LyricsScript::convertText(item.text, item.mode);
        check(item.words.join(QString()) == item.text,
              label + QStringLiteral(" fixture raw words join == text"));
        expectInt(item.words.size(), item.expectedWords.size(),
                  label + QStringLiteral(" fixture expected word count"));
        expectInt(item.text.size(), expectedText.size(),
                  label + QStringLiteral(" fixture offsetting UTF-16 length"));
        expectEq(wholeConverted, expectedText, label + QStringLiteral(" whole-line convertText"));

        if (item.expectsSlice) {
            expectInt(wholeConverted.size(), item.text.size(),
                      label + QStringLiteral(" slice precondition converted length unchanged"));
            QStringList perWord;
            int offset = 0;
            bool lengthsMatch = true;
            bool boundariesSafe = true;
            for (int i = 0; i < item.words.size(); ++i) {
                const QString convertedWord = LyricsScript::convertText(item.words.at(i), item.mode);
                perWord.append(convertedWord);
                if (convertedWord.size() != item.words.at(i).size()) {
                    lengthsMatch = false;
                }
                const QString expectedSlice = wholeConverted.mid(offset, item.words.at(i).size());
                expectEq(expectedSlice, item.expectedWords.at(i),
                         label + QStringLiteral(" oracle slice %1 from whole conversion").arg(i));
                offset += item.words.at(i).size();
                if (offset > 0 && offset < wholeConverted.size()) {
                    const ushort left = wholeConverted.at(offset - 1).unicode();
                    const ushort right = wholeConverted.at(offset).unicode();
                    if (left >= 0xD800 && left <= 0xDBFF && right >= 0xDC00 && right <= 0xDFFF) {
                        boundariesSafe = false;
                    }
                }
            }
            check(lengthsMatch, label + QStringLiteral(" slice precondition every word preserves UTF-16 length"));
            check(boundariesSafe, label + QStringLiteral(" slice boundaries do not split surrogate pairs"));
            check(perWord.join(QString()) != wholeConverted,
                  label + QStringLiteral(" genuine cross-word phrase differs from per-word conversion"));
        } else {
            QString perWordJoined;
            for (int i = 0; i < item.words.size(); ++i) {
                const QString convertedWord = LyricsScript::convertText(item.words.at(i), item.mode);
                expectEq(convertedWord, item.expectedWords.at(i),
                         label + QStringLiteral(" fallback per-word convertText %1").arg(i));
                perWordJoined += convertedWord;
            }
            expectEq(perWordJoined, wholeConverted,
                     label + QStringLiteral(" fallback per-word join == whole-line conversion"));
        }

        const QJsonObject rawDoc = lineDocument(item.text, item.words, QStringLiteral("abc 123"));
        const QJsonObject freshRaw = freshObject(rawDoc);
        const QByteArray rawBefore = compactJson(freshRaw);
        const QJsonObject converted = LyricsScript::convertDocument(freshRaw, item.mode);
        const QJsonObject line = firstLine(converted);

        const QJsonObject rawLine = freshRaw.value("lines").toArray().at(0).toObject();
        const QJsonArray rawWords = rawLine.value("words").toArray();
        QJsonObject expectedLine = rawLine;
        expectedLine["text"] = expectedText;
        QJsonArray expectedWordObjects;
        for (int i = 0; i < rawWords.size(); ++i) {
            QJsonObject word = rawWords.at(i).toObject();
            word["text"] = item.expectedWords.at(i);
            expectedWordObjects.append(word);
        }
        expectedLine["words"] = expectedWordObjects;
        expectObject(line, expectedLine,
                     label + QStringLiteral(" line text/translation/timing/words/metadata"));

        const QJsonArray outWords = line.value("words").toArray();
        expectInt(outWords.size(), item.expectedWords.size(),
                  label + QStringLiteral(" converted words count"));
        QString joined;
        int offset = 0;
        for (int i = 0; i < outWords.size() && i < rawWords.size(); ++i) {
            const QString outText = outWords.at(i).toObject().value("text").toString();
            joined += outText;
            if (item.expectsSlice) {
                const qsizetype rawSize = rawWords.at(i).toObject().value("text").toString().size();
                expectInt(outText.size(), rawSize,
                          label + QStringLiteral(" output word %1 UTF-16 length matches raw").arg(i));
                expectEq(outText, wholeConverted.mid(offset, rawSize),
                         label + QStringLiteral(" output word %1 is a whole-conversion slice").arg(i));
                offset += rawSize;
            }
        }
        expectEq(joined, expectedText, label + QStringLiteral(" words join == whole-line converted text"));
        expectEq(line.value("text").toString(), joined, label + QStringLiteral(" line.text == words join"));
        if (item.expectsSlice) {
            expectEq(line.value("text").toString(), wholeConverted,
                     label + QStringLiteral(" slice line.text equals whole-line conversion"));
        }
        check(compactJson(freshRaw) == rawBefore, label + QStringLiteral(" raw JSON unchanged"));
    }
}

void checkSettingsSchema() {
    const SettingsSchema::SettingDescriptor *descriptor = SettingsSchema::find(QStringLiteral("lyrics-script"));
    check(descriptor != nullptr, QStringLiteral("SettingsSchema has no lyrics-script descriptor"));
    if (!descriptor) {
        return;
    }
    expectEq(descriptor->id, QStringLiteral("lyrics-script"), QStringLiteral("descriptor id"));
    check(descriptor->section == SettingsSchema::SectionId::Playback, QStringLiteral("descriptor section"));
    check(descriptor->kind == SettingsSchema::SettingKind::Choice, QStringLiteral("descriptor kind"));
    check(descriptor->binding.kind == SettingsSchema::BindingKind::Preference, QStringLiteral("descriptor binding"));
    expectEq(descriptor->binding.preferenceKey, QStringLiteral("lyrics-script"),
             QStringLiteral("descriptor preferenceKey"));
    expectEq(descriptor->binding.actionPrefix, QStringLiteral("setting:lyrics-script:"),
             QStringLiteral("descriptor actionPrefix"));
    check(descriptor->storage == SettingsSchema::StorageType::Enum, QStringLiteral("descriptor storage"));
    expectInt(descriptor->order, 88, QStringLiteral("descriptor order"));
    expectEq(descriptor->titleZh, QStringLiteral("歌词字形"), QStringLiteral("descriptor titleZh"));
    expectEq(descriptor->titleEn, QStringLiteral("LYRIC SCRIPT"), QStringLiteral("descriptor titleEn"));
    expectEq(descriptor->description, QStringLiteral("统一转换歌词正文与翻译的繁简字形，歌曲信息保持不变。"),
             QStringLiteral("descriptor description"));
    expectEq(descriptor->defaultValue, QStringLiteral("original"), QStringLiteral("descriptor defaultValue"));
    check(descriptor->visible == nullptr, QStringLiteral("descriptor must not add a visibility restriction"));
    check(descriptor->enabled == nullptr, QStringLiteral("descriptor must not add an enabled restriction"));

    const QVector<SettingsSchema::SettingChoice> expected{
        {QStringLiteral("original"), QStringLiteral("保持原文")},
        {QStringLiteral("simplified"), QStringLiteral("简体")},
        {QStringLiteral("traditional"), QStringLiteral("繁体")}};
    check(descriptor->choices.size() == expected.size(), QStringLiteral("descriptor choices size"));
    for (int i = 0; i < expected.size() && i < descriptor->choices.size(); ++i) {
        expectEq(descriptor->choices.at(i).value, expected.at(i).value,
                 QStringLiteral("descriptor choice %1 value").arg(i));
        expectEq(descriptor->choices.at(i).label, expected.at(i).label,
                 QStringLiteral("descriptor choice %1 label").arg(i));
    }

    const SettingsSchema::SettingDescriptor *scale = SettingsSchema::find(QStringLiteral("lyrics-font-scale"));
    check(scale != nullptr && scale->order == 89, QStringLiteral("lyrics-font-scale order must stay 89"));

    SettingsSchema::SettingsContext context;
    context.host = nullptr;
    const QVector<SettingsSchema::SettingChoice> choices = SettingsSchema::choices(*descriptor, context);
    check(choices.size() == 3, QStringLiteral("SettingsSchema::choices size"));
    for (int i = 0; i < choices.size() && i < expected.size(); ++i) {
        expectEq(choices.at(i).value, expected.at(i).value, QStringLiteral("choices() value %1").arg(i));
        expectEq(choices.at(i).label, expected.at(i).label, QStringLiteral("choices() label %1").arg(i));
    }
    expectEq(SettingsSchema::resolvedDefault(*descriptor, context), QStringLiteral("original"),
             QStringLiteral("resolvedDefault"));
    expectEq(SettingsSchema::normalize(*descriptor, context, QString()), QStringLiteral("original"),
             QStringLiteral("normalize empty"));
    expectEq(SettingsSchema::normalize(*descriptor, context, QStringLiteral("Simplified")), QStringLiteral("original"),
             QStringLiteral("normalize invalid case"));
    expectEq(SettingsSchema::normalize(*descriptor, context, QStringLiteral("simplified")),
             QStringLiteral("simplified"), QStringLiteral("normalize valid simplified"));
    expectEq(SettingsSchema::normalize(*descriptor, context, QStringLiteral("traditional")),
             QStringLiteral("traditional"), QStringLiteral("normalize valid traditional"));
    check(SettingsSchema::visible(*descriptor, context), QStringLiteral("visible() must be true"));
    check(SettingsSchema::enabled(*descriptor, context), QStringLiteral("enabled() must be true"));
    expectEq(SettingsSchema::displayTitle(*descriptor, context), QStringLiteral("歌词字形"),
             QStringLiteral("displayTitle"));
    expectEq(SettingsSchema::displayLabel(*descriptor, context), QStringLiteral("保持原文"),
             QStringLiteral("displayLabel default"));
    check(SettingsSchema::validateRegistry().isEmpty(), QStringLiteral("validateRegistry must be empty"));
}

void checkHostPreferencePersistence(const QString &root) {
    {
        QSettings settings = AppStorage::settings();
        settings.remove(QStringLiteral("panel/lyrics-script"));
        settings.sync();
    }
    check(Host::isPreferenceKey(QStringLiteral("lyrics-script")),
          QStringLiteral("Host::isPreferenceKey must include lyrics-script"));
    check(!Host::isPreferenceKey(QStringLiteral("lyrics-script-unknown-probe")),
          QStringLiteral("Host::isPreferenceKey accepted an unknown probe key"));

    Host host(root, true);
    QScopedValueRollback<bool> online(host.offline, false);
    QVector<QPair<QString, QString>> events;
    QObject::connect(&host, &Host::preferenceChanged,
                     [&events](const QString &key, const QString &value) { events.append({key, value}); });

    check(host.preference(QStringLiteral("lyrics-script")).isEmpty(),
          QStringLiteral("fresh temp storage should have no lyrics-script value"));
    const SettingsSchema::SettingDescriptor *descriptor = SettingsSchema::find(QStringLiteral("lyrics-script"));
    SettingsSchema::SettingsContext context;
    context.host = &host;
    if (descriptor) {
        const SettingsSchema::SettingsValue initial = SettingsSchema::read(*descriptor, context);
        expectEq(initial.raw, QString(), QStringLiteral("read initial raw"));
        expectEq(initial.canonical, QStringLiteral("original"), QStringLiteral("read initial canonical"));
        check(initial.valid && initial.isDefault, QStringLiteral("read initial valid/isDefault"));
        expectEq(SettingsSchema::displayLabel(*descriptor, context), QStringLiteral("保持原文"),
                 QStringLiteral("displayLabel via host"));
    }

    host.setPreference(QStringLiteral("lyrics-script-unknown-probe"), QStringLiteral("x"));
    check(events.isEmpty(), QStringLiteral("unknown preference emitted a signal"));
    check(host.preference(QStringLiteral("lyrics-script-unknown-probe")).isEmpty(),
          QStringLiteral("unknown preference was persisted"));

    host.setPreference(QStringLiteral("lyrics-script"), QStringLiteral("simplified"));
    expectInt(events.size(), 1, QStringLiteral("setPreference signal count"));
    if (!events.isEmpty()) {
        expectEq(events.last().first, QStringLiteral("lyrics-script"), QStringLiteral("signal key"));
        expectEq(events.last().second, QStringLiteral("simplified"), QStringLiteral("signal value"));
    }
    expectEq(host.preference(QStringLiteral("lyrics-script")), QStringLiteral("simplified"),
             QStringLiteral("preference immediate readback"));
    {
        QSettings settings = AppStorage::settings();
        settings.sync();
        expectEq(settings.value(QStringLiteral("panel/lyrics-script")).toString(), QStringLiteral("simplified"),
                 QStringLiteral("settings.ini panel/lyrics-script"));
    }
    QFile iniFile(AppStorage::dataDirectory() + QStringLiteral("/settings.ini"));
    check(iniFile.open(QIODevice::ReadOnly), QStringLiteral("settings.ini could not be opened for read"));
    const QByteArray iniBytes = iniFile.readAll();
    check(iniBytes.contains("lyrics-script") && iniBytes.contains("simplified"),
          QStringLiteral("settings.ini bytes do not contain lyrics-script/simplified"));
    if (descriptor) {
        const SettingsSchema::SettingsValue stored = SettingsSchema::read(*descriptor, context);
        expectEq(stored.canonical, QStringLiteral("simplified"), QStringLiteral("read stored canonical"));
        expectEq(stored.raw, QStringLiteral("simplified"), QStringLiteral("read stored raw"));
        check(stored.valid && !stored.isDefault, QStringLiteral("read stored valid/not default"));
        expectEq(SettingsSchema::displayLabel(*descriptor, context), QStringLiteral("简体"),
                 QStringLiteral("displayLabel stored simplified"));
    }

    {
        Host reader(root, true);
        QScopedValueRollback<bool> readerOnline(reader.offline, false);
        expectEq(reader.preference(QStringLiteral("lyrics-script")), QStringLiteral("simplified"),
                 QStringLiteral("new Host instance readback"));
    }
    {
        Host offlineHost(root, true);
        int offlineSignals = 0;
        QObject::connect(&offlineHost, &Host::preferenceChanged,
                         [&offlineSignals](const QString &, const QString &) { ++offlineSignals; });
        check(offlineHost.preference(QStringLiteral("lyrics-script")).isEmpty(),
              QStringLiteral("offline Host preference should be empty"));
        offlineHost.setPreference(QStringLiteral("lyrics-script"), QStringLiteral("traditional"));
        check(offlineHost.preference(QStringLiteral("lyrics-script")).isEmpty(),
              QStringLiteral("offline Host setPreference should not persist"));
        expectInt(offlineSignals, 0, QStringLiteral("offline Host signal count"));
    }
    {
        QSettings settings = AppStorage::settings();
        settings.sync();
        expectEq(settings.value(QStringLiteral("panel/lyrics-script")).toString(), QStringLiteral("simplified"),
                 QStringLiteral("offline Host must not overwrite persisted preference"));
    }

    // Invalid raw value stays stored verbatim but resolves to original.
    host.setPreference(QStringLiteral("lyrics-script"), QStringLiteral("Simplified"));
    expectEq(host.preference(QStringLiteral("lyrics-script")), QStringLiteral("Simplified"),
             QStringLiteral("invalid raw preference should persist verbatim"));
    if (descriptor) {
        const SettingsSchema::SettingsValue invalidStored = SettingsSchema::read(*descriptor, context);
        expectEq(invalidStored.canonical, QStringLiteral("original"),
                 QStringLiteral("invalid stored value canonical"));
        check(invalidStored.valid && !invalidStored.isDefault,
              QStringLiteral("invalid stored value valid/not default"));
    }
}

void checkControllerCore() {
    {
        LyricsController controller(nullptr);
        check(modeOf(controller) == LyricsScript::Mode::Original,
              QStringLiteral("null-Host controller must start Original"));
        const quint64 initialRevision = revisionOf(controller);
        check(initialRevision >= 1 && initialRevision <= ((1ULL << 52) - 1),
              QStringLiteral("initial documentRevision out of range: %1").arg(initialRevision));
        check(&controller.document() == &rawDocOf(controller),
              QStringLiteral("Original document() must alias raw m_document"));
        check(controller.document().isEmpty(), QStringLiteral("new controller document should be empty"));

        int changed = 0;
        QObject::connect(&controller, &LyricsController::changed, [&changed] { ++changed; });
        const QJsonObject docA{{"plainText", QStringLiteral("頭髮")}};
        const QJsonObject docB{{"plainText", QStringLiteral("乾淨")}};
        controller.applyPlaybackSnapshot(QJsonObject{
            {"document", docA}, {"documentRevision", 55}, {"status", QStringLiteral("playing")},
            {"key", QStringLiteral("k55")}, {"index", 3}, {"offsetMs", 12.5}, {"positionMs", 99.0}});
        expectInt(static_cast<qint64>(revisionOf(controller)), 55, QStringLiteral("valid revision apply"));
        check(rawDocOf(controller) == docA, QStringLiteral("valid revision raw document"));
        check(!validOf(controller), QStringLiteral("Original mode should keep script cache invalid"));
        check(controller.document() == docA, QStringLiteral("Original document() after apply"));
        const QJsonObject snapshot = controller.playbackSnapshot();
        check(snapshot.value("document").toObject() == docA,
              QStringLiteral("playbackSnapshot document should be raw"));
        expectDouble(snapshot.value("documentRevision").toDouble(), 55.0,
                     QStringLiteral("playbackSnapshot revision 55"));
        expectInt(changed, 0, QStringLiteral("applyPlaybackSnapshot must not emit changed"));

        // Same valid revision: different raw is ignored, scalar fields update.
        controller.applyPlaybackSnapshot(QJsonObject{
            {"document", docB}, {"documentRevision", 55}, {"status", QStringLiteral("paused")},
            {"key", QStringLiteral("ignored")}, {"index", 9}, {"offsetMs", -5.0}, {"positionMs", -6.0}});
        expectInt(static_cast<qint64>(revisionOf(controller)), 55, QStringLiteral("same revision stays 55"));
        check(rawDocOf(controller) == docA, QStringLiteral("same revision must ignore different raw document"));
        expectEq(controller.status, QStringLiteral("paused"), QStringLiteral("same revision scalar status"));
        expectInt(controller.index, 9, QStringLiteral("same revision scalar index"));
        expectEq(controller.currentKey, QStringLiteral("ignored"), QStringLiteral("same revision scalar key"));
        expectDouble(controller.offsetMs, -5.0, QStringLiteral("same revision scalar offsetMs"));
        expectDouble(controller.positionMs, -6.0, QStringLiteral("same revision scalar positionMs"));
        expectInt(changed, 0, QStringLiteral("same revision must not emit changed"));

        controller.applyPlaybackSnapshot(QJsonObject{
            {"document", docB}, {"documentRevision", 56}, {"status", QStringLiteral("playing")},
            {"key", QStringLiteral("k56")}, {"index", 4}, {"offsetMs", 1.25}, {"positionMs", 2.5}});
        expectInt(static_cast<qint64>(revisionOf(controller)), 56, QStringLiteral("different valid revision"));
        check(rawDocOf(controller) == docB, QStringLiteral("different valid revision adopts raw document"));
        check(controller.document() == docB, QStringLiteral("Original document() aliases updated raw"));
        expectInt(changed, 0, QStringLiteral("valid revision apply emits no changed"));

        // Invalid/missing revisions fall back to direct adoption in Original mode.
        const QList<QJsonValue> invalidRevisions{
            QJsonValue(-1.0), QJsonValue(1.5), QJsonValue(QStringLiteral("43")), QJsonValue(true),
            QJsonValue(QJsonValue::Null), QJsonValue(std::numeric_limits<double>::quiet_NaN()),
            QJsonValue(std::numeric_limits<double>::infinity()), QJsonValue(9007199254740992.0)};
        int index = 0;
        for (const QJsonValue &revision : invalidRevisions) {
            const quint64 before = revisionOf(controller);
            const QJsonObject doc{{"plainText", QStringLiteral("文件 %1").arg(index)}};
            controller.applyPlaybackSnapshot(QJsonObject{
                {"document", doc}, {"documentRevision", revision}, {"status", QStringLiteral("badrev")},
                {"key", QStringLiteral("bad-%1").arg(index)}});
            expectInt(static_cast<qint64>(revisionOf(controller)), static_cast<qint64>(before + 1),
                      QStringLiteral("invalid revision increments revision %1").arg(index));
            check(rawDocOf(controller) == doc, QStringLiteral("invalid revision adopts document %1").arg(index));
            check(controller.document() == doc, QStringLiteral("invalid revision document() %1").arg(index));
            expectEq(controller.status, QStringLiteral("badrev"), QStringLiteral("invalid revision scalar %1").arg(index));
            ++index;
        }
        {
            const quint64 before = revisionOf(controller);
            const QJsonObject doc{{"plainText", QStringLiteral("missing")}};
            controller.applyPlaybackSnapshot(QJsonObject{{"document", doc}, {"status", QStringLiteral("missing")}});
            expectInt(static_cast<qint64>(revisionOf(controller)), static_cast<qint64>(before + 1),
                      QStringLiteral("missing revision increments revision"));
            check(rawDocOf(controller) == doc, QStringLiteral("missing revision adopts document"));
        }
        check(&controller.document() == &rawDocOf(controller),
              QStringLiteral("Original document() keeps raw address after snapshots"));
        check(changed == 0, QStringLiteral("controller changed count must remain zero for core applies"));
    }

    // Boundary revisions 0 and 2^52-1 are accepted.
    {
        LyricsController boundary(nullptr);
        const QJsonObject docA{{"plainText", QStringLiteral("A")}};
        const QJsonObject docB{{"plainText", QStringLiteral("B")}};
        boundary.applyPlaybackSnapshot(QJsonObject{{"document", docA}, {"documentRevision", 0}});
        expectInt(static_cast<qint64>(revisionOf(boundary)), 0, QStringLiteral("revision 0 accepted"));
        check(rawDocOf(boundary) == docA, QStringLiteral("revision 0 document adopted"));
        boundary.applyPlaybackSnapshot(QJsonObject{{"document", docB}, {"documentRevision", 9007199254740991.0}});
        check(revisionOf(boundary) == 9007199254740991ULL, QStringLiteral("revision 2^52-1 accepted"));
        check(rawDocOf(boundary) == docB, QStringLiteral("revision 2^52-1 document adopted"));
        expectDouble(boundary.playbackSnapshot().value("documentRevision").toDouble(), 9007199254740991.0,
                     QStringLiteral("snapshot revision 2^52-1"));
    }
}

void checkControllerScriptAndRevisions(const QString &root) {
    {
        QSettings settings = AppStorage::settings();
        settings.remove(QStringLiteral("panel/lyrics-script"));
        settings.sync();
    }
    Host host(root, true);
    QScopedValueRollback<bool> online(host.offline, false);
    QVector<QPair<QString, QString>> hostEvents;
    QObject::connect(&host, &Host::preferenceChanged,
                     [&hostEvents](const QString &key, const QString &value) { hostEvents.append({key, value}); });

    host.setPreference(QStringLiteral("lyrics-script"), QStringLiteral("simplified"));
    const QJsonObject raw = makeMetadataFixture();
    const QByteArray rawBytes = compactJson(raw);
    const QJsonObject expectedSimplified = buildExpectedMetadata(raw, LyricsScript::Mode::Simplified);
    const QJsonObject expectedTraditional = buildExpectedMetadata(raw, LyricsScript::Mode::Traditional);

    LyricsController controller(&host);
    check(modeOf(controller) == LyricsScript::Mode::Simplified,
          QStringLiteral("controller constructor should read simplified Host preference"));
    check(!validOf(controller), QStringLiteral("new controller script cache must start invalid"));
    int changed = 0;
    QObject::connect(&controller, &LyricsController::changed, [&changed] { ++changed; });

    controller.applyPlaybackSnapshot(QJsonObject{
        {"document", raw}, {"documentRevision", 1001}, {"status", QStringLiteral("playing")},
        {"key", QStringLiteral("k1")}, {"index", 1}, {"offsetMs", 10.0}, {"positionMs", 20.0}});
    expectInt(static_cast<qint64>(revisionOf(controller)), 1001, QStringLiteral("script initial revision"));
    check(rawDocOf(controller) == raw, QStringLiteral("script controller raw adopted"));
    check(!validOf(controller), QStringLiteral("apply must not eagerly convert document"));
    expectInt(changed, 0, QStringLiteral("script apply must not emit changed"));

    const QJsonObject &cachedSimplified = controller.document();
    check(validOf(controller), QStringLiteral("document() must populate script cache"));
    check(&cachedSimplified == &scriptDocOf(controller),
          QStringLiteral("non-Original document() must return the script cache member"));
    expectObject(cachedSimplified, expectedSimplified, QStringLiteral("document() simplified fixture"));
    expectObject(rawDocOf(controller), raw, QStringLiteral("raw member must stay raw"));
    {
        const QJsonObject snap = controller.playbackSnapshot();
        check(snap.value("document").toObject() == raw,
              QStringLiteral("playbackSnapshot must serialize raw document, not converted"));
        expectDouble(snap.value("documentRevision").toDouble(), 1001.0,
                     QStringLiteral("playbackSnapshot revision 1001"));
    }

    // Same revision with a genuinely fresh parsed document differing in content:
    // raw and cache validity must stay untouched, scalar fields update.
    const QJsonObject otherDoc{{"plainText", QStringLiteral("乾淨 裏面")},
                               {"lines", QJsonArray{QJsonObject{{"text", QStringLiteral("乾淨 裏面")}}}}};
    controller.applyPlaybackSnapshot(QJsonObject{
        {"document", freshObject(otherDoc)}, {"documentRevision", 1001},
        {"status", QStringLiteral("paused")}, {"key", QStringLiteral("ignored")}, {"index", 9},
        {"offsetMs", -5.0}, {"positionMs", -6.0}});
    expectInt(static_cast<qint64>(revisionOf(controller)), 1001, QStringLiteral("same revision stays 1001"));
    check(rawDocOf(controller) == raw, QStringLiteral("same revision must not replace raw document"));
    check(validOf(controller), QStringLiteral("same revision must not invalidate script cache"));
    check(compactJson(rawDocOf(controller)) == rawBytes, QStringLiteral("same revision raw bytes changed"));
    expectEq(controller.status, QStringLiteral("paused"), QStringLiteral("same revision script scalar status"));
    expectInt(controller.index, 9, QStringLiteral("same revision script scalar index"));
    expectEq(controller.currentKey, QStringLiteral("ignored"), QStringLiteral("same revision script scalar key"));
    expectDouble(controller.offsetMs, -5.0, QStringLiteral("same revision script scalar offsetMs"));
    expectDouble(controller.positionMs, -6.0, QStringLiteral("same revision script scalar positionMs"));
    expectInt(changed, 0, QStringLiteral("same revision must not emit changed"));
    expectObject(controller.document(), expectedSimplified, QStringLiteral("cache remains simplified snapshot"));

    // Valid different revision with a fresh object adopts and invalidates.
    controller.applyPlaybackSnapshot(QJsonObject{
        {"document", freshObject(otherDoc)}, {"documentRevision", 1002},
        {"status", QStringLiteral("playing")}, {"key", QStringLiteral("k2")}, {"index", 2},
        {"offsetMs", 1.0}, {"positionMs", 2.0}});
    expectInt(static_cast<qint64>(revisionOf(controller)), 1002, QStringLiteral("different revision 1002"));
    check(rawDocOf(controller) == otherDoc, QStringLiteral("different revision adopts fresh raw content"));
    check(!validOf(controller), QStringLiteral("different revision must invalidate script cache"));
    const QJsonObject expectedOther{{"plainText", QStringLiteral("干净 里面")},
                                    {"lines", QJsonArray{QJsonObject{{"text", QStringLiteral("干净 里面")}}}}};
    expectObject(controller.document(), expectedOther, QStringLiteral("rebuilt simplified other document"));
    check(validOf(controller), QStringLiteral("rebuilt other document cache valid"));
    expectInt(changed, 0, QStringLiteral("valid revision changes never emit changed"));

    // Mode switches always recompute from raw. Use raw again at a new revision.
    controller.applyPlaybackSnapshot(QJsonObject{{"document", raw}, {"documentRevision", 1003}});
    check(!validOf(controller), QStringLiteral("revision 1003 invalidates before conversion"));
    expectObject(controller.document(), expectedSimplified, QStringLiteral("revision 1003 simplified"));
    const int changedBeforeSameMode = changed;
    const int hostEventsBeforeSameMode = hostEvents.size();
    host.setPreference(QStringLiteral("lyrics-script"), QStringLiteral("simplified"));
    expectInt(hostEvents.size(), hostEventsBeforeSameMode + 1,
              QStringLiteral("Host should emit preferenceChanged on same-value set"));
    check(modeOf(controller) == LyricsScript::Mode::Simplified,
          QStringLiteral("same-mode preference keeps mode Simplified"));
    expectInt(changed, changedBeforeSameMode,
              QStringLiteral("same-mode preference with no failed dictionary must not emit changed"));
    check(validOf(controller), QStringLiteral("same-mode preference with no failed dictionary keeps cache valid"));
    check(rawDocOf(controller) == raw, QStringLiteral("same-mode preference keeps raw document"));
    expectObject(controller.document(), expectedSimplified, QStringLiteral("same-mode cache content"));

    const int changedBeforeTraditional = changed;
    host.setPreference(QStringLiteral("lyrics-script"), QStringLiteral("traditional"));
    check(modeOf(controller) == LyricsScript::Mode::Traditional,
          QStringLiteral("preference switch sets mode Traditional"));
    expectInt(changed, changedBeforeTraditional + 1, QStringLiteral("mode switch emits changed once"));
    check(!validOf(controller), QStringLiteral("mode switch invalidates cache before document()"));
    check(compactJson(rawDocOf(controller)) == rawBytes, QStringLiteral("mode switch must keep raw untouched"));
    const QJsonObject &cachedTraditional = controller.document();
    check(validOf(controller), QStringLiteral("Traditional document() populates cache"));
    check(&cachedTraditional == &scriptDocOf(controller),
          QStringLiteral("Traditional document() returns script cache member"));
    expectObject(cachedTraditional, expectedTraditional,
                 QStringLiteral("Traditional must be recomputed from raw, not double-converted"));
    // Raw begins with 頭髮 (traditional); converting Simplified output 头发 would lose it.
    check(cachedTraditional.value("lines").toArray().at(0).toObject().value("text").toString().startsWith(
              QStringLiteral("頭髮")),
          QStringLiteral("Traditional line 1 must start from raw 頭髮"));
    check(compactJson(rawDocOf(controller)) == rawBytes, QStringLiteral("Traditional conversion mutated raw"));

    const int changedBeforeOriginal = changed;
    host.setPreference(QStringLiteral("lyrics-script"), QStringLiteral("original"));
    check(modeOf(controller) == LyricsScript::Mode::Original,
          QStringLiteral("preference switch sets mode Original"));
    expectInt(changed, changedBeforeOriginal + 1, QStringLiteral("switch to Original emits changed once"));
    check(!validOf(controller), QStringLiteral("switch to Original invalidates script cache"));
    check(&controller.document() == &rawDocOf(controller),
          QStringLiteral("Original mode document() returns raw reference"));
    expectObject(controller.document(), raw, QStringLiteral("Original mode returns raw content"));

    // Invalid preference value maps to Original while Host keeps raw verbatim.
    host.setPreference(QStringLiteral("lyrics-script"), QStringLiteral("traditional"));
    check(validOf(controller) == false, QStringLiteral("switch invalidates before Traditional rebuild"));
    expectObject(controller.document(), expectedTraditional, QStringLiteral("rebuild Traditional before invalid"));
    const int changedBeforeInvalid = changed;
    host.setPreference(QStringLiteral("lyrics-script"), QStringLiteral("Simplified"));
    check(modeOf(controller) == LyricsScript::Mode::Original,
          QStringLiteral("invalid preference casing maps to Original"));
    expectInt(changed, changedBeforeInvalid + 1, QStringLiteral("invalid switch emits changed once"));
    expectEq(host.preference(QStringLiteral("lyrics-script")), QStringLiteral("Simplified"),
             QStringLiteral("Host stores invalid raw preference verbatim"));
    check(&controller.document() == &rawDocOf(controller),
          QStringLiteral("invalid preference document() returns raw"));
    expectObject(controller.document(), raw, QStringLiteral("invalid preference document content raw"));

    // Same-value Original preference emits on Host but is a no-op in controller.
    const int changedBeforeOriginalSame = changed;
    const int hostBeforeOriginalSame = hostEvents.size();
    host.setPreference(QStringLiteral("lyrics-script"), QStringLiteral("original"));
    expectInt(hostEvents.size(), hostBeforeOriginalSame + 1,
              QStringLiteral("same-value original Host emits"));
    expectInt(changed, changedBeforeOriginalSame,
              QStringLiteral("same-value original controller does not emit"));
    check(modeOf(controller) == LyricsScript::Mode::Original, QStringLiteral("mode stays Original after no-op"));

    // Non-Original invalid/missing revision fallback:
    // deep-equal fresh raw keeps revision/cache; differing raw adopts and invalidates.
    host.setPreference(QStringLiteral("lyrics-script"), QStringLiteral("simplified"));
    LyricsController fallback(&host);
    fallback.applyPlaybackSnapshot(QJsonObject{{"document", raw}, {"documentRevision", 200}});
    expectObject(fallback.document(), expectedSimplified, QStringLiteral("fallback initial simplified"));
    check(validOf(fallback), QStringLiteral("fallback initial cache valid"));
    const QJsonObject &cachedFallback = fallback.document();
    fallback.applyPlaybackSnapshot(QJsonObject{{"document", freshObject(raw)}});
    expectInt(static_cast<qint64>(revisionOf(fallback)), 200,
              QStringLiteral("missing revision deep-equal fresh raw keeps revision"));
    check(rawDocOf(fallback) == raw, QStringLiteral("missing revision deep-equal keeps raw object"));
    check(validOf(fallback), QStringLiteral("missing revision deep-equal keeps cache valid"));
    check(&fallback.document() == &cachedFallback,
          QStringLiteral("missing revision deep-equal keeps script cache object"));

    fallback.applyPlaybackSnapshot(QJsonObject{{"document", freshObject(raw)},
                                               {"documentRevision", QStringLiteral("201")}});
    expectInt(static_cast<qint64>(revisionOf(fallback)), 200,
              QStringLiteral("invalid string revision deep-equal keeps revision"));
    check(validOf(fallback), QStringLiteral("invalid revision deep-equal keeps cache valid"));
    check(rawDocOf(fallback) == raw, QStringLiteral("invalid revision deep-equal keeps raw"));

    const QJsonObject rawB{{"plainText", QStringLiteral("乾淨")},
                           {"lines", QJsonArray{QJsonObject{{"text", QStringLiteral("乾淨")}}}}};
    fallback.applyPlaybackSnapshot(QJsonObject{{"document", rawB},
                                               {"documentRevision", QStringLiteral("201")}});
    expectInt(static_cast<qint64>(revisionOf(fallback)), 201,
              QStringLiteral("invalid revision different raw increments revision"));
    check(rawDocOf(fallback) == rawB, QStringLiteral("invalid revision different raw adopts document"));
    check(!validOf(fallback), QStringLiteral("invalid revision different raw invalidates cache"));
    const QJsonObject expectedB{{"plainText", QStringLiteral("干净")},
                                {"lines", QJsonArray{QJsonObject{{"text", QStringLiteral("干净")}}}}};
    expectObject(fallback.document(), expectedB, QStringLiteral("invalid revision rebuilt document"));
    check(validOf(fallback), QStringLiteral("rebuilt document valid"));

    // Invalid revision with fresh deep-equal copy must keep cache valid.
    fallback.applyPlaybackSnapshot(QJsonObject{{"document", freshObject(rawB)}});
    expectInt(static_cast<qint64>(revisionOf(fallback)), 201,
              QStringLiteral("missing revision deep-equal B keeps revision"));
    check(validOf(fallback), QStringLiteral("missing revision deep-equal B keeps cache valid"));
    check(rawDocOf(fallback) == rawB, QStringLiteral("missing revision deep-equal B keeps raw"));

    // clear() increments revision, clears raw, invalidates cache and scalar state.
    const quint64 beforeClear = revisionOf(fallback);
    fallback.clear();
    expectInt(static_cast<qint64>(revisionOf(fallback)), static_cast<qint64>(beforeClear + 1),
              QStringLiteral("clear increments revision"));
    check(rawDocOf(fallback).isEmpty(), QStringLiteral("clear empties raw document"));
    check(!validOf(fallback), QStringLiteral("clear invalidates script cache"));
    const QJsonObject clearedSnap = fallback.playbackSnapshot();
    check(clearedSnap.value("document").toObject().isEmpty(), QStringLiteral("clear snapshot document empty"));
    expectDouble(clearedSnap.value("documentRevision").toDouble(), static_cast<double>(beforeClear + 1),
                 QStringLiteral("clear snapshot revision incremented"));
    check(fallback.document().isEmpty(), QStringLiteral("clear document() empty"));
    expectEq(fallback.status, QStringLiteral("idle"), QStringLiteral("clear status idle"));
    expectEq(fallback.currentKey, QString(), QStringLiteral("clear currentKey empty"));
    expectInt(fallback.index, -1, QStringLiteral("clear index -1"));
    check(fallback.message.isEmpty(), QStringLiteral("clear message empty"));
    expectDouble(fallback.positionMs, 0.0, QStringLiteral("clear positionMs zero"));
}

struct Timing {
    double avgUs = 0;
    double p95Us = 0;
    double totalMs = 0;
};

template <typename Fn>
Timing measure(int iterations, Fn &&fn) {
    QVector<qint64> samples;
    samples.reserve(iterations);
    qint64 totalNs = 0;
    QElapsedTimer timer;
    for (int i = 0; i < iterations; ++i) {
        timer.start();
        fn(i);
        const qint64 ns = timer.nsecsElapsed();
        samples.append(ns);
        totalNs += ns;
    }
    std::sort(samples.begin(), samples.end());
    Timing result;
    result.avgUs = (static_cast<double>(totalNs) / iterations) / 1000.0;
    result.totalMs = static_cast<double>(totalNs) / 1000000.0;
    const int index = std::min(iterations - 1,
                               std::max(0, static_cast<int>(std::ceil(iterations * 0.95)) - 1));
    result.p95Us = static_cast<double>(samples.at(index)) / 1000.0;
    return result;
}

QJsonObject makePerfDocument(int lineCount) {
    QJsonArray lines;
    for (int i = 0; i < lineCount; ++i) {
        const bool first = (i % 2) == 0;
        const QString text = first ? QStringLiteral("頭髮 乾淨 裏面") : QStringLiteral("乾紅 二噁英 一出场");
        const QString translation = first ? QStringLiteral("乾淨") : QStringLiteral("乾紅");
        QJsonArray words;
        if (first) {
            const QStringList texts{QStringLiteral("頭髮"), QStringLiteral(" "), QStringLiteral("乾淨"),
                                    QStringLiteral(" "), QStringLiteral("裏面")};
            for (int w = 0; w < texts.size(); ++w) {
                words.append(QJsonObject{{"text", texts.at(w)}, {"startMs", w * 100}, {"endMs", (w + 1) * 100}});
            }
        } else {
            const QStringList texts{QStringLiteral("乾紅"), QStringLiteral(" "), QStringLiteral("二噁英"),
                                    QStringLiteral(" "), QStringLiteral("一出场")};
            for (int w = 0; w < texts.size(); ++w) {
                words.append(QJsonObject{{"text", texts.at(w)}, {"startMs", w * 100}, {"endMs", (w + 1) * 100}});
            }
        }
        lines.append(QJsonObject{{"text", text}, {"translation", translation},
                                 {"startMs", i * 1000}, {"endMs", i * 1000 + 1000}, {"words", words}});
    }
    return QJsonObject{{"version", 1}, {"timing", "word"}, {"offsetMs", 0}, {"source", "local"},
                       {"trackKey", "local:perf:278"}, {"language", "zh-Hant"},
                       {"plainText", QStringLiteral("頭髮 乾淨 裏面")},
                       {"title", QStringLiteral("頭髮 乾淨")}, {"artist", QStringLiteral("乾紅")},
                       {"album", QStringLiteral("麪條")}, {"lines", lines}};
}

QString expectedPerfPlain(LyricsScript::Mode mode) {
    switch (mode) {
    case LyricsScript::Mode::Simplified:
        return QStringLiteral("头发 干净 里面");
    case LyricsScript::Mode::Traditional:
        return QStringLiteral("頭髮 乾淨 裏面");
    case LyricsScript::Mode::Original:
        return QStringLiteral("頭髮 乾淨 裏面");
    }
    return QString();
}

QString expectedPerfLine(LyricsScript::Mode mode, bool first) {
    if (mode == LyricsScript::Mode::Simplified) {
        return first ? QStringLiteral("头发 干净 里面")
                     : QStringLiteral("干红 二") + u4({0x2BAC7}) + QStringLiteral("英 一出场");
    }
    if (mode == LyricsScript::Mode::Traditional) {
        return first ? QStringLiteral("頭髮 乾淨 裏面") : QStringLiteral("乾紅 二噁英 一出場");
    }
    return first ? QStringLiteral("頭髮 乾淨 裏面") : QStringLiteral("乾紅 二噁英 一出场");
}

const char *modeName(LyricsScript::Mode mode) {
    switch (mode) {
    case LyricsScript::Mode::Original: return "original";
    case LyricsScript::Mode::Simplified: return "simplified";
    case LyricsScript::Mode::Traditional: return "traditional";
    }
    return "unknown";
}

bool runPerformance(const QString &root) {
    Host host(root, true);
    QScopedValueRollback<bool> online(host.offline, false);

    expectEq(LyricsScript::convertText(QStringLiteral("頭髮 乾淨"), LyricsScript::Mode::Simplified),
             QStringLiteral("头发 干净"), QStringLiteral("perf warm Simplified"));
    expectEq(LyricsScript::convertText(QStringLiteral("头发 干净"), LyricsScript::Mode::Traditional),
             QStringLiteral("頭髮 乾淨"), QStringLiteral("perf warm Traditional"));

    checkWordBoundaryOffsetOracle(QStringLiteral("perf fresh roundtrip "));

    const QVector<int> lineCounts{100, 1000};
    const QVector<LyricsScript::Mode> modes{LyricsScript::Mode::Original, LyricsScript::Mode::Simplified,
                                            LyricsScript::Mode::Traditional};
    for (int lines : lineCounts) {
        const QJsonObject rawDoc = makePerfDocument(lines);
        const QByteArray rawBytes = compactJson(rawDoc);

        quint64 checksum = 0;
        Timing serialize = measure(1000, [&](int) {
            const QByteArray bytes = QJsonDocument(rawDoc).toJson(QJsonDocument::Compact);
            checksum += static_cast<quint64>(bytes.size());
        });
        const QByteArray jsonBytes = compactJson(rawDoc);
        Timing parse = measure(1000, [&](int) {
            const QJsonDocument parsed = QJsonDocument::fromJson(jsonBytes);
            checksum += static_cast<quint64>(parsed.object().size());
        });
        std::fprintf(stdout,
                     "PERF_JSON_ROUNDTRIP lines=%d bytes=%lld serialize_avg_us=%.3f serialize_p95_us=%.3f "
                     "parse_avg_us=%.3f parse_p95_us=%.3f checksum=%llu\n",
                     lines, static_cast<long long>(jsonBytes.size()), serialize.avgUs, serialize.p95Us,
                     parse.avgUs, parse.p95Us, static_cast<unsigned long long>(checksum));
        std::fflush(stdout);

        QVector<QJsonObject> documentPool;
        for (int i = 0; i < 16; ++i) {
            documentPool.append(freshObject(rawDoc));
        }
        for (auto mode : modes) {
            const QJsonObject sample = LyricsScript::convertDocument(documentPool.at(0), mode);
            expectEq(sample.value("plainText").toString(), expectedPerfPlain(mode),
                     QStringLiteral("perf convert plainText %1 lines=%2").arg(modeName(mode)).arg(lines));
            const QJsonArray sampleLines = sample.value("lines").toArray();
            check(sampleLines.size() == lines, QStringLiteral("perf convert line count"));
            if (sampleLines.size() == lines) {
                expectEq(sampleLines.at(0).toObject().value("text").toString(), expectedPerfLine(mode, true),
                         QStringLiteral("perf convert line0 %1 lines=%2").arg(modeName(mode)).arg(lines));
                expectEq(sampleLines.at(1).toObject().value("text").toString(), expectedPerfLine(mode, false),
                         QStringLiteral("perf convert line1 %1 lines=%2").arg(modeName(mode)).arg(lines));
            }
            quint64 cs = 0;
            const Timing converted = measure(1000, [&](int i) {
                const QJsonObject out = LyricsScript::convertDocument(documentPool.at(i % 16), mode);
                cs += static_cast<quint64>(out.size());
            });
            check(cs == static_cast<quint64>(1000 * rawDoc.size()),
                  QStringLiteral("perf convert checksum lines=%1 mode=%2").arg(lines).arg(modeName(mode)));
            std::fprintf(stdout,
                         "PERF_CONVERT lines=%d mode=%s avg_us=%.3f p95_us=%.3f total_ms=%.3f\n",
                         lines, modeName(mode), converted.avgUs, converted.p95Us, converted.totalMs);
            std::fflush(stdout);
        }

        for (auto mode : modes) {
            const QString pref = QString::fromLatin1(modeName(mode));
            host.setPreference(QStringLiteral("lyrics-script"), pref);
            LyricsController controller(&host);
            const QJsonObject baseSnapshot{{"document", rawDoc}, {"documentRevision", 1001},
                                           {"status", "playing"}, {"key", "perf"}, {"index", 0},
                                           {"offsetMs", 0.0}, {"positionMs", 0.0}};
            const QByteArray snapshotBytes = compactJson(baseSnapshot);
            QVector<QJsonObject> snapshotPool;
            for (int i = 0; i < 16; ++i) {
                snapshotPool.append(QJsonDocument::fromJson(snapshotBytes).object());
            }
            controller.applyPlaybackSnapshot(snapshotPool.at(0));
            expectEq(controller.document().value("plainText").toString(), expectedPerfPlain(mode),
                     QStringLiteral("perf apply initial document lines=%1 mode=%2").arg(lines).arg(modeName(mode)));
            if (mode != LyricsScript::Mode::Original) {
                check(validOf(controller), QStringLiteral("perf initial cache valid"));
            }

            quint64 csSame = 0;
            const Timing applySame = measure(1000, [&](int i) {
                controller.applyPlaybackSnapshot(snapshotPool.at(i % 16));
                csSame += revisionOf(controller);
            });
            check(csSame == static_cast<quint64>(1000 * 1001),
                  QStringLiteral("perf same-revision checksum lines=%1 mode=%2").arg(lines).arg(modeName(mode)));
            check(revisionOf(controller) == 1001, QStringLiteral("perf same-revision final revision"));
            check(rawDocOf(controller) == rawDoc, QStringLiteral("perf same-revision raw unchanged"));
            if (mode != LyricsScript::Mode::Original) {
                check(validOf(controller), QStringLiteral("perf same-revision cache valid"));
            }

            quint64 csSameDoc = 0;
            const Timing applySameDoc = measure(1000, [&](int i) {
                controller.applyPlaybackSnapshot(snapshotPool.at(i % 16));
                csSameDoc += static_cast<quint64>(controller.document().size());
            });
            check(csSameDoc == static_cast<quint64>(1000 * rawDoc.size()),
                  QStringLiteral("perf same-revision apply+document checksum lines=%1 mode=%2")
                      .arg(lines).arg(modeName(mode)));

            quint64 csDoc = 0;
            const Timing docAccess = measure(10000, [&](int) {
                csDoc += static_cast<quint64>(controller.document().size());
            });
            check(csDoc == static_cast<quint64>(10000 * rawDoc.size()),
                  QStringLiteral("perf document access checksum lines=%1 mode=%2").arg(lines).arg(modeName(mode)));

            quint64 csDiff = 0;
            const Timing applyDiff = measure(1000, [&](int i) {
                QJsonObject snapshot = snapshotPool.at(i % 16);
                snapshot["documentRevision"] = 2000.0 + i;
                controller.applyPlaybackSnapshot(snapshot);
                csDiff += revisionOf(controller);
            });
            // Sum of 2000..2999 = 1000 * (2000 + 2999) / 2 = 2499500.
            check(csDiff == 2499500ULL,
                  QStringLiteral("perf diff-revision checksum lines=%1 mode=%2").arg(lines).arg(modeName(mode)));
            expectInt(static_cast<qint64>(revisionOf(controller)), 2999,
                      QStringLiteral("perf diff-revision final revision lines=%1 mode=%2").arg(lines).arg(modeName(mode)));
            check(rawDocOf(controller) == rawDoc, QStringLiteral("perf diff-revision raw unchanged"));
            if (mode != LyricsScript::Mode::Original) {
                check(!validOf(controller), QStringLiteral("perf diff-revision invalidates cache"));
            }

            quint64 csDiffDoc = 0;
            const Timing applyDiffDoc = measure(1000, [&](int i) {
                QJsonObject snapshot = snapshotPool.at(i % 16);
                snapshot["documentRevision"] = 3000.0 + i;
                controller.applyPlaybackSnapshot(snapshot);
                csDiffDoc += static_cast<quint64>(controller.document().value("plainText").toString().size());
            });
            check(csDiffDoc == static_cast<quint64>(1000 * expectedPerfPlain(mode).size()),
                  QStringLiteral("perf diff-revision apply+document checksum lines=%1 mode=%2")
                      .arg(lines).arg(modeName(mode)));
            expectInt(static_cast<qint64>(revisionOf(controller)), 3999,
                      QStringLiteral("perf diff-revision+document final revision lines=%1 mode=%2")
                          .arg(lines).arg(modeName(mode)));
            expectEq(controller.document().value("plainText").toString(), expectedPerfPlain(mode),
                     QStringLiteral("perf diff-revision+document final text lines=%1 mode=%2")
                         .arg(lines).arg(modeName(mode)));
            if (mode != LyricsScript::Mode::Original) {
                check(validOf(controller), QStringLiteral("perf diff-revision+document cache valid"));
            }

            const double nsPerCall = docAccess.avgUs * 1000.0;
            const double perSecondMs = applyDiffDoc.avgUs * 4.0 / 1000.0;
            const double perHourSeconds = (applyDiffDoc.avgUs * 4.0 * 3600.0) / 1000000.0;
            std::fprintf(stdout,
                         "PERF_APPLY lines=%d mode=%s apply_same_avg_us=%.3f apply_same_p95_us=%.3f "
                         "apply_same_with_document_avg_us=%.3f document_access_avg_ns=%.3f "
                         "apply_diff_avg_us=%.3f apply_diff_p95_us=%.3f "
                         "apply_diff_with_document_avg_us=%.3f apply_diff_with_document_p95_us=%.3f "
                         "apply_diff_with_document_4hz_ms_per_sec=%.6f apply_diff_with_document_4hz_sec_per_hour=%.6f\n",
                         lines, modeName(mode), applySame.avgUs, applySame.p95Us, applySameDoc.avgUs, nsPerCall,
                         applyDiff.avgUs, applyDiff.p95Us, applyDiffDoc.avgUs, applyDiffDoc.p95Us,
                         perSecondMs, perHourSeconds);
            std::fflush(stdout);
        }
    }
    std::fprintf(stdout, "ISSUE278_PERF_SUMMARY checks=%d failures=%d\n", gChecks, gFailures);
    std::fflush(stdout);
    return gFailures == 0;
}

struct MemoryInfo {
    bool valid = false;
    unsigned long long workingSet = 0;
    unsigned long long privateBytes = 0;
    unsigned long long peakWorkingSet = 0;
};

MemoryInfo memoryInfo() {
    MemoryInfo out;
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX counters{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&counters),
                             sizeof(counters))) {
        out.valid = true;
        out.workingSet = static_cast<unsigned long long>(counters.WorkingSetSize);
        out.privateBytes = static_cast<unsigned long long>(counters.PrivateUsage);
        out.peakWorkingSet = static_cast<unsigned long long>(counters.PeakWorkingSetSize);
    }
#endif
    return out;
}

int runFirstLoad(const QString &modeArgument) {
    LyricsScript::Mode mode = LyricsScript::Mode::Original;
    if (modeArgument == QStringLiteral("simplified")) {
        mode = LyricsScript::Mode::Simplified;
    } else if (modeArgument == QStringLiteral("traditional")) {
        mode = LyricsScript::Mode::Traditional;
    } else if (modeArgument != QStringLiteral("original")) {
        std::fprintf(stderr, "unknown --first-load mode: %s\n", modeArgument.toUtf8().constData());
        return 2;
    }
    const QString sample = QStringLiteral("頭髮 乾淨 裏面 乾紅 二噁英");
    const MemoryInfo before = memoryInfo();
    QElapsedTimer timer;
    timer.start();
    const QString first = LyricsScript::convertText(sample, mode);
    const double firstCallUs = static_cast<double>(timer.nsecsElapsed()) / 1000.0;
    const MemoryInfo afterFirst = memoryInfo();
    QString expected;
    if (mode == LyricsScript::Mode::Simplified) {
        expected = QStringLiteral("头发 干净 里面 干红 二") + u4({0x2BAC7}) + QStringLiteral("英");
    } else {
        expected = sample;
    }
    const bool firstOk = first == expected;

    quint64 cs = 0;
    const Timing steady = measure(1000, [&](int) {
        cs += static_cast<quint64>(LyricsScript::convertText(sample, mode).size());
    });
    const MemoryInfo afterSteady = memoryInfo();
    const bool steadyOk = cs == static_cast<quint64>(1000 * expected.size());
    const bool memoryOk = before.valid && afterFirst.valid && afterSteady.valid;

    std::fprintf(stdout,
                 "PERF_FIRST_LOAD mode=%s first_call_us=%.3f first_out_ok=%d ws_before_bytes=%llu "
                 "private_before_bytes=%llu ws_after_first_bytes=%llu private_after_first_bytes=%llu "
                 "peak_ws_after_first_bytes=%llu ws_after_steady_bytes=%llu private_after_steady_bytes=%llu "
                 "peak_ws_after_steady_bytes=%llu steady_avg_us=%.3f steady_p95_us=%.3f steady_total_ms=%.3f "
                 "steady_out_ok=%d memory_ok=%d\n",
                 modeName(mode), firstCallUs, firstOk ? 1 : 0, before.workingSet, before.privateBytes,
                 afterFirst.workingSet, afterFirst.privateBytes, afterFirst.peakWorkingSet, afterSteady.workingSet,
                 afterSteady.privateBytes, afterSteady.peakWorkingSet, steady.avgUs, steady.p95Us, steady.totalMs,
                 steadyOk ? 1 : 0, memoryOk ? 1 : 0);
    std::fflush(stdout);
    if (!firstOk) {
        std::fprintf(stderr, "FAIL: first conversion output mismatch for mode %s\n", modeName(mode));
    }
    if (!steadyOk) {
        std::fprintf(stderr, "FAIL: steady conversion checksum mismatch for mode %s\n", modeName(mode));
    }
    if (!memoryOk) {
        std::fprintf(stderr, "FAIL: process memory counters unavailable for mode %s\n", modeName(mode));
    }
    return (firstOk && steadyOk && memoryOk) ? 0 : 1;
}

} // namespace

int main(int argc, char **argv) {
    qInstallMessageHandler([](QtMsgType type, const QMessageLogContext &, const QString &message) {
        const char *level = "DEBUG";
        if (type == QtInfoMsg) {
            level = "INFO";
        } else if (type == QtWarningMsg) {
            level = "WARN";
        } else if (type == QtCriticalMsg) {
            level = "CRITICAL";
        } else if (type == QtFatalMsg) {
            level = "FATAL";
        }
        std::fprintf(stderr, "QT_%s: %s\n", level, message.toUtf8().constData());
        std::fflush(stderr);
    });

    QStringList rawArguments;
    for (int i = 1; i < argc; ++i) {
        rawArguments.append(QString::fromLocal8Bit(argv[i]));
    }

    if (rawArguments.size() >= 1 && rawArguments.at(0) == QStringLiteral("--first-load")) {
        QCoreApplication application(argc, argv);
        if (rawArguments.size() != 2) {
            std::fprintf(stderr, "usage: RhineIssue278Regression --first-load original|simplified|traditional\n");
            return 2;
        }
        return runFirstLoad(rawArguments.at(1));
    }

    const bool performance = rawArguments.contains(QStringLiteral("--perf"));
    QString root = rawArguments.isEmpty() ? QString() : rawArguments.at(0);
    if (root.startsWith(QStringLiteral("--"))) {
        root.clear();
    }
    if (root.isEmpty()) {
        std::fprintf(stderr, "usage: RhineIssue278Regression <resources-root> [--perf]\n");
        return 2;
    }

    QGuiApplication application(argc, argv);
    QTemporaryDir storage;
    check(storage.isValid(), QStringLiteral("QTemporaryDir could not be created"));
    const QString storageError = AppStorage::initializePortable(storage.path());
    check(storageError.isEmpty(), QStringLiteral("AppStorage::initializePortable failed: %1").arg(storageError));
    if (!storage.isValid() || !storageError.isEmpty()) {
        return 1;
    }

    if (performance) {
        return runPerformance(root) ? 0 : 1;
    }

    checkSettingsSchema();
    checkHostPreferencePersistence(root);
    checkControllerCore();
    checkControllerScriptAndRevisions(root);
    checkModesAndText();
    checkDocumentTransforms();
    checkWordBoundaryOffsetOracle(QStringLiteral("functional fresh roundtrip "));

    std::fprintf(stdout, "ISSUE278_FUNCTIONAL_SUMMARY checks=%d failures=%d\n", gChecks, gFailures);
    std::fflush(stdout);
    return gFailures == 0 ? 0 : 1;
}
