#include "PluginTestPackage.h"
#include "HitsGate.h"
#include "PluginControl.h"
#include "DspSettings.h"
#include <QEventLoop>
#include "NativeHud.h"
#include "PlaybackCapabilities.h"
#include "DesktopLyricsLayout.h"
#include "AppStorage.h"
#include "ProviderRegistry.h"
#include "PlatformFeatures.h"
#include "fg/FgCapability.h"
#include "fg/FgConfig.h"
#include "render/ArchiveHudLabel.h"
#include "NativeApplication.h"
#include "NativeCards.h"
#include "NativeScene.h"
#ifdef Q_OS_MACOS
#include "MacMenuBarSettings.h"
#endif
#if RHINE_SENTRY
#include "SentryTelemetry.h"
#endif
#include <cstring>
#include "LocalCollections.h"
#include "MusicData.h"
#include "MusicGrouping.h"
#include "MusicDiscover.h"
#include "PlayerBar.h"
#include "PlayerIcons.h"
#include "ToolbarIcons.h"
#include "SettingsCard.h"
#include "SettingsSchema.h"
#include "DiscoverArtwork.h"
#include "DiscoverMusicCard.h"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QThread>
#include <QDebug>
#include <QDir>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QPainter>
#include <QScopeGuard>
#include <QScopedValueRollback>
#include <QSet>
#include <QTemporaryDir>
#include <QUrl>
#include <QRegularExpression>
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {
QJsonObject song(int index) {
    auto value =
        MusicData::item("song", QString::number(index), "本地曲目 " + QString::number(index), "测试歌手");
    value["album"] = "测试专辑";
    value["albumID"] = "42";
    value["duration"] = 180000;
    value["wiki"] = "第一段百科\n第二段百科\n第三段百科\n第四段百科";
    value["artists"] = QJsonArray{QJsonObject{{"id", "7"}, {"name", "测试歌手"}}};
    return value;
}

// 辅助函数：检查 hits 中是否存在指定 action
bool hasAction(const QJsonArray &hits, const QString &action) {
    for (const auto &value : hits) {
        if (value.toObject()["action"].toString() == action) {
            return true;
        }
    }
    return false;
}

// 辅助函数：获取指定 action 的 hit 对象
QJsonObject getHit(const QJsonArray &hits, const QString &action) {
    for (const auto &value : hits) {
        auto hit = value.toObject();
        if (hit["action"].toString() == action) {
            return hit;
        }
    }
    return QJsonObject();
}

bool hasHudText(const QJsonArray &commands, const QString &label) {
    return std::any_of(commands.cbegin(), commands.cend(), [&](const auto &entry) {
        const auto command = entry.toArray();
        return command.at(0) == "text" && command.at(1) == label;
    });
}

bool hasHudText(const NativeHud &hud, const QString &label) {
    return hasHudText(hud.commands, label);
}

double hudTextOpacity(const QJsonArray &commands, const QString &label) {
    QVector<double> saved;
    double opacity = 1.;
    for (const auto &value : commands) {
        const auto command = value.toArray();
        if (command[0] == "save") {
            saved.append(opacity);
        } else if (command[0] == "restore" && !saved.isEmpty()) {
            opacity = saved.takeLast();
        } else if (command[0] == "alpha") {
            opacity *= command[1].toDouble();
        } else if (command[0] == "text" && command[1] == label) {
            return opacity;
        }
    }
    return -1.;
}

QStringList settingsInSection(SettingsSchema::SectionId id) {
    QVector<const SettingsSchema::SettingDescriptor *> rows;
    for (const auto &descriptor : SettingsSchema::descriptors()) {
        if (descriptor.section == id) {
            rows.append(&descriptor);
        }
    }
    std::sort(rows.begin(), rows.end(),
              [](const auto *left, const auto *right) { return left->order < right->order; });
    QStringList ids;
    for (const auto *row : rows) {
        ids.append(row->id);
    }
    return ids;
}

/** 锁定设置分组顺序、动态默认值和行备注字号，避免后续排序改动回退。 */
bool checkSettingsSchema() {
    struct ExpectedSection {
        SettingsSchema::SectionId id;
        int number;
        const char *titleEn;
        const char *titleZh;
    };
    const QVector<ExpectedSection> expectedSections{
        {SettingsSchema::SectionId::Provider, 1, "PROVIDER ACCESS", "音乐平台"},
        {SettingsSchema::SectionId::Audio, 2, "AUDIO", "音频"},
        {SettingsSchema::SectionId::Playback, 3, "PLAYBACK", "播放"},
        {SettingsSchema::SectionId::Preferences, 4, "TERMINAL PREFERENCES", "终端偏好"},
        {SettingsSchema::SectionId::Rendering, 5, "RENDERING SETTINGS", "渲染设置"},
        {SettingsSchema::SectionId::Experimental, 6, "EXPERIMENTAL FEATURES", "实验性功能"},
        {SettingsSchema::SectionId::Storage, 7, "STORAGE", "存储与缓存"},
        {SettingsSchema::SectionId::Performance, 8, "PERFORMANCE", "性能与诊断"},
        {SettingsSchema::SectionId::Footer, 9, "CONFIG", "配置管理"},
#if RHINE_UPDATER
        {SettingsSchema::SectionId::Update, 10, "SOFTWARE UPDATE", "软件更新"},
#endif
        {SettingsSchema::SectionId::Project, 11, "PROJECT", "项目与开源参考"},
#if RHINE_REHEARSAL
        {SettingsSchema::SectionId::Rehearsal, 12, "MUSIC STUDIO", "音乐工作室 · 全部歌曲"},
#endif
    };
    const auto &sections = SettingsSchema::sections();
    if (sections.size() != expectedSections.size()) {
        qCritical() << "Settings section count changed" << sections.size();
        return false;
    }
    for (int index = 0; index < expectedSections.size(); ++index) {
        const auto &actual = sections.at(index);
        const auto &expected = expectedSections.at(index);
        if (actual.id != expected.id || actual.number != expected.number ||
            actual.titleEn != expected.titleEn || actual.titleZh != expected.titleZh) {
            qCritical() << "Settings section order or title changed at" << index;
            return false;
        }
    }
    QStringList audio{"quality"};
    const auto playback = PlaybackCapabilities::configured();
    if (playback.automaticTransition) {
        audio.append("apple-smart-transition");
    }
    if (playback.qtPcmOutput) {
        audio.append("audio-output-policy");
    }
    audio.append("mv-auto");
    if (playback.exclusiveOutput) {
        audio.append("audio-exclusive");
    }
    audio.append("alternative");
#if RHINE_DSP
    audio.append({"dsp-eq", "dsp-band-32", "dsp-band-64", "dsp-band-125", "dsp-band-250", "dsp-band-500",
                  "dsp-band-1000", "dsp-band-2000", "dsp-band-4000", "dsp-band-8000", "dsp-band-16000",
                  "dsp-gain", "dsp-low", "dsp-mid", "dsp-high", "dsp-crossfeed", "dsp-space",
                  "dsp-compressor", "dsp-limiter"});
    audio.append({"dsp-432", "dsp-bypass", "dsp-fade", "dsp-convolver", "dsp-ir-mix", "dsp-protect"});
    for (const auto &p : DspSettings::parameters) {
        audio.append(p.key);
    }
    for (const auto &key : audio) {
        if (!key.startsWith("dsp-")) {
            continue;
        }
        const auto *setting = SettingsSchema::find(key);
        if (!setting || !setting->showDescription || setting->description.trimmed().isEmpty() ||
            setting->restartHint.isEmpty() || !setting->compactNote().contains(setting->description) ||
            !setting->compactNote().contains(setting->restartHint)) {
            qCritical() << "DSP setting missing effect description or activation hint" << key;
            return false;
        }
    }
#endif
    QStringList preferences{"theme", "case-appearance", "text-scale", "modern-player-bar", "archive-mask",
                            "play-button-style"};
#ifdef Q_OS_WIN
    preferences.append("taskbar-title");
#endif
    if constexpr (PlatformFeatures::InterfaceSounds) {
        preferences.append("ui-sounds");
    }
    preferences.append({"archive-tutorial", "onboarding", "window", "song-id", "close-behavior", "startup-animation",
                        "replay", "official-player"});
    const QVector<QPair<SettingsSchema::SectionId, QStringList>> expectedRows{
        {SettingsSchema::SectionId::Audio, audio},
        {SettingsSchema::SectionId::Playback,
         {
             "playback-preset", "lyrics-script", "lyrics-font-scale", "lyrics-blur",
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
             "cantonese-spelling",
#endif
             "desktop-lyrics",
#ifdef Q_OS_MACOS
             "menu-bar-lyrics",
#endif
             "global-shortcuts-settings", "archive-shortcuts-settings", "single-play-mode",
             "archive-disc-action", "archive-disc-double-click-action", "archive-enter-action",
             "archive-arrow-keys",
             "archive-track-key-action", "archive-column-key-action",
             "archive-wheel-action", "archive-drag-action",
             "detail-autoplay", "resume-playback", "skip-detail-on-switch",
#ifdef RHINE_MUSICKIT
             "apple-add-playlist-songs", "apple-add-favorite-songs",
#endif
         }},
        {SettingsSchema::SectionId::Preferences, preferences},
        {SettingsSchema::SectionId::Rendering,
         {"graphics-backend", "gpu-index", "vsync", "render-scale", "dynamic-resolution", "aa-mode",
          "aa-scale", "msaa", "fsr-quality", "fsr-sharpness", "fg", "motion"}},
        {SettingsSchema::SectionId::Project,
         {"project-home", "project-rhine", "project-lyricsx", "project-lyricskit", "project-lyrimuse",
          "project-playlistout"}},
    };
    for (const auto &expected : expectedRows) {
        if (settingsInSection(expected.first) != expected.second) {
            qCritical() << "Settings rows changed inside section" << int(expected.first);
            return false;
        }
    }

    SettingsSchema::SettingsContext context;
    const auto *theme = SettingsSchema::find("theme");
    const auto *textScale = SettingsSchema::find("text-scale");
    const auto *transition = SettingsSchema::find("apple-smart-transition");
    if (!theme || SettingsSchema::resolvedDefault(*theme, context) != "system" ||
        SettingsSchema::choices(*theme, context).size() != 3 ||
        SettingsSchema::normalize(*theme, context, "system") != "system" ||
        SettingsSchema::displayLabel(*theme, context) != QStringLiteral("跟随系统") ||
        (transition && SettingsSchema::resolvedDefault(*transition, context) != "on")) {
        qCritical() << "界面配色未恢复系统选项或播放过渡未默认启用";
        return false;
    }
    if (!textScale || textScale->binding.preferenceKey != "text-scale" ||
        SettingsSchema::resolvedDefault(*textScale, context) != "100" ||
        SettingsSchema::choices(*textScale, context).size() != 4 ||
        SettingsSchema::normalize(*textScale, context, "invalid") != "100" ||
        SettingsSchema::normalize(*textScale, context, "200") != "130" ||
        !Host::isPreferenceKey("text-scale")) {
        qCritical() << "Interface scale preference is missing its default, choices, migration, or key";
        return false;
    }
    const auto *dynamicResolution = SettingsSchema::find("dynamic-resolution");
    if (!dynamicResolution || dynamicResolution->binding.preferenceKey != "dynamic-resolution" ||
        !Host::isPreferenceKey("dynamic-resolution") ||
        SettingsSchema::resolvedDefault(*dynamicResolution, context) != "on" ||
        SettingsSchema::switchTarget(*dynamicResolution, context) != "off") {
        qCritical() << "Dynamic resolution must default to on and expose a saved off option";
        return false;
    }
    const auto *caseAppearance = SettingsSchema::find("case-appearance");
    const auto caseChoices = caseAppearance ? SettingsSchema::choices(*caseAppearance, context)
                                            : QVector<SettingsSchema::SettingChoice>{};
#if defined(Q_OS_IOS)
    const QString expectedCaseDefault = QStringLiteral("glass");
    const bool expectedGlassDefault = true;
#else
    const QString expectedCaseDefault = QStringLiteral("classic");
    const bool expectedGlassDefault = false;
#endif
    if (!caseAppearance || caseAppearance->binding.preferenceKey != "case-appearance" ||
        caseAppearance->titleZh != QStringLiteral("主题") ||
        SettingsSchema::defaultCaseAppearance(true) != "glass" ||
        SettingsSchema::defaultCaseAppearance(false) != "classic" ||
        !SettingsSchema::isGlassCaseAppearance("glass") ||
        SettingsSchema::isGlassCaseAppearance("classic") ||
        SettingsSchema::isGlassCaseAppearance(QString()) != expectedGlassDefault ||
        SettingsSchema::resolvedDefault(*caseAppearance, context) != expectedCaseDefault ||
        caseChoices.size() != 2 || caseChoices[0].value != "classic" ||
        caseChoices[0].label != QStringLiteral("莱茵") || caseChoices[1].value != "glass" ||
        caseChoices[1].label != QStringLiteral("透明") ||
        SettingsSchema::normalize(*caseAppearance, context, "glass") != "glass" ||
        SettingsSchema::normalize(*caseAppearance, context, "invalid") != expectedCaseDefault ||
        !Host::isPreferenceKey("case-appearance")) {
        qCritical() << "主题设置缺少默认值、莱茵/透明候选项、归一化或偏好键";
        return false;
    }
    const auto *modernPlayerBar = SettingsSchema::find("modern-player-bar");
    const auto modernPlayerBarChoices =
        modernPlayerBar ? SettingsSchema::choices(*modernPlayerBar, context)
                        : QVector<SettingsSchema::SettingChoice>{};
    if (!modernPlayerBar || modernPlayerBar->binding.preferenceKey != "modern-player-bar" ||
        !Host::isPreferenceKey("modern-player-bar") ||
        SettingsSchema::resolvedDefault(*modernPlayerBar, context) != "off" ||
        SettingsSchema::read(*modernPlayerBar, context).boolean ||
        modernPlayerBarChoices.size() != 2 || modernPlayerBarChoices[0].value != "off" ||
        modernPlayerBarChoices[0].label != QStringLiteral("关闭（经典）") ||
        modernPlayerBarChoices[1].value != "on" ||
        modernPlayerBarChoices[1].label != QStringLiteral("开启（两行）") ||
        SettingsSchema::normalize(*modernPlayerBar, context, "on") != "on" ||
        SettingsSchema::normalize(*modernPlayerBar, context, "invalid") != "off" ||
        !modernPlayerBar->showDescription || modernPlayerBar->description.trimmed().isEmpty()) {
        qCritical() << "现代底栏设置缺少默认关闭、开关候选项、归一化或偏好键";
        return false;
    }
    // 紧凑布局的底栏不支持该选项，只有桌面 HUD 可用的平台才显示开关。
    if (SettingsSchema::visible(*modernPlayerBar, context) != PlatformFeatures::desktopHudAvailable()) {
        qCritical() << "现代底栏设置的可见性与桌面 HUD 可用性不一致";
        return false;
    }
    const auto *detailAutoplay = SettingsSchema::find("detail-autoplay");
    const QString expectedAutoplayDefault = PlatformFeatures::isIPhone() ? QStringLiteral("on")
                                                                         : QStringLiteral("off");
    if (!detailAutoplay || detailAutoplay->binding.preferenceKey != "detail-autoplay" ||
        SettingsSchema::defaultDetailAutoplay(true) != "on" ||
        SettingsSchema::defaultDetailAutoplay(false) != "off" ||
        !SettingsSchema::isDetailAutoplayEnabled("on") ||
        SettingsSchema::isDetailAutoplayEnabled("off") ||
        SettingsSchema::isDetailAutoplayEnabled(QString()) != PlatformFeatures::isIPhone() ||
        SettingsSchema::resolvedDefault(*detailAutoplay, context) != expectedAutoplayDefault ||
        SettingsSchema::normalize(*detailAutoplay, context, "on") != "on" ||
        SettingsSchema::normalize(*detailAutoplay, context, "invalid") != expectedAutoplayDefault ||
        !Host::isPreferenceKey("detail-autoplay")) {
        qCritical() << "进入详情自动播放设置缺少默认值、平台解析或归一化";
        return false;
    }
    const auto *arrowKeys = SettingsSchema::find("archive-arrow-keys");
    const auto *trackArrow = SettingsSchema::find("archive-track-key-action");
    const auto *columnArrow = SettingsSchema::find("archive-column-key-action");
    const auto arrowDefault = ArchiveKeyboard::DefaultVerticalCollections
                                  ? QString::fromLatin1(ArchiveKeyboard::VerticalCollectionsValue)
                                  : QString::fromLatin1(ArchiveKeyboard::VerticalTracksValue);
    if (!arrowKeys || !trackArrow || !columnArrow ||
        !Host::isPreferenceKey(ArchiveKeyboard::PreferenceKey) ||
        SettingsSchema::resolvedDefault(*arrowKeys, context) != arrowDefault ||
        SettingsSchema::choices(*arrowKeys, context).size() != 2 ||
        SettingsSchema::normalize(*arrowKeys, context, "vertical-tracks") != "vertical-tracks" ||
        SettingsSchema::normalize(*arrowKeys, context, "invalid") != arrowDefault ||
        SettingsSchema::displayTitle(*trackArrow, context) !=
            (ArchiveKeyboard::DefaultVerticalCollections ? QStringLiteral("左右方向键操作")
                                                         : QStringLiteral("上下方向键操作")) ||
        SettingsSchema::displayTitle(*columnArrow, context) !=
            (ArchiveKeyboard::DefaultVerticalCollections ? QStringLiteral("上下方向键操作")
                                                         : QStringLiteral("左右方向键操作"))) {
        qCritical() << "方向键布局设置或关联标题缺少默认值、选项或归一化";
        return false;
    }
    const auto *mask = SettingsSchema::find("archive-mask");
    const auto *debug = SettingsSchema::find("debug-mode");
    const auto *vsync = SettingsSchema::find("vsync");
    constexpr bool expectedVSync = true;
    if (!vsync || SettingsSchema::resolvedDefault(*vsync, context) != (expectedVSync ? "on" : "off") ||
        SettingsSchema::read(*vsync, context).boolean != expectedVSync ||
        RhineFg::windowVSyncEnabled({}) != expectedVSync ||
        !RhineFg::windowVSyncEnabled(QStringLiteral("on")) ||
        RhineFg::windowVSyncEnabled(QStringLiteral("off"))) {
        qCritical() << "垂直同步默认值或已保存设置不符合平台约定";
        return false;
    }
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
    constexpr bool debugModeVisible = true;
#else
    constexpr bool debugModeVisible = false;
#endif
#if RHINE_SENTRY
    const bool debugModeEnabled = !RhineSentry::enabled();
#else
    constexpr bool debugModeEnabled = true;
#endif
    if (!mask || SettingsSchema::resolvedDefault(*mask, context) != "0" || context.archiveMaskStrength != 0 ||
        !debug || SettingsSchema::resolvedDefault(*debug, context) != "off" ||
        SettingsSchema::visible(*debug, context) != debugModeVisible ||
        SettingsSchema::enabled(*debug, context) != debugModeEnabled) {
        qCritical() << "Right mask default or telemetry-gated debug mode settings are invalid";
        return false;
    }
    if constexpr (PlatformFeatures::InterfaceSounds) {
        const auto *sounds = SettingsSchema::find("ui-sounds");
        if (!sounds || SettingsSchema::displayLabel(*sounds, context) != QStringLiteral("开启")) {
            qCritical() << "Interface sounds preference lost its enabled label";
            return false;
        }
        const auto options = SettingsSchema::choices(*sounds, context);
        if (options.size() != 2 || options.at(0).value != "off" ||
            options.at(0).label != QStringLiteral("关闭") || options.at(1).value != "on" ||
            options.at(1).label != QStringLiteral("开启")) {
            qCritical() << "Interface sounds preference has missing or invalid dropdown choices";
            return false;
        }
        if (!SettingsSchema::read(*sounds, context).boolean ||
            SettingsSchema::switchTarget(*sounds, context) != "off" || !Host::isPreferenceKey("ui-sounds")) {
            qCritical() << "Interface sounds preference did not default to on";
            return false;
        }
    }

    SettingsSchema::SettingDescriptor title;
    title.kind = SettingsSchema::SettingKind::Action;
    title.titleEn = "TITLE";
    title.titleZh = "标题";
    title.description = "备注";
    title.showDescription = true;
    title.actionLabel = "操作";
    SettingsSchema::SettingsSection section;
    section.titleEn = "TEST";
    section.titleZh = "测试";
    SettingsCard::RowModel row;
    row.descriptor = &title;
    row.label = title.actionLabel;
    row.enabled = true;
    SettingsCard::SectionModel sectionModel;
    sectionModel.meta = &section;
    sectionModel.rows.append(row);
    SettingsCard::Model model;
    model.viewport = {0, 0, 1000, 300};
    model.sections.append(sectionModel);
    const auto layout = SettingsCard::layout(model);
    row.choices = {{"a", "A"}, {"b", "B"}, {"c", "C"}, {"d", "D"}, {"e", "E"}, {"f", "F"}, {"g", "G"}};
    const QRectF anchor(600, 240, 240, 48);
    const auto menu = SettingsCard::choiceMenu(row, anchor, model.viewport, 50, 0);
    if (menu.size() != 4 || menu.last().action != "settings:options-from:3" ||
        menu.last().bounds.bottom() != anchor.top() || !model.viewport.contains(menu.first().bounds)) {
        qCritical() << "Long dropdown did not open above its anchor with reachable overflow choices";
        return false;
    }
    const auto lastPage = SettingsCard::choiceMenu(row, anchor, model.viewport, 50, 6);
    if (lastPage.size() != 2 || lastPage.first().label != "G" || lastPage.last().action != "settings:options-from:3") {
        return false;
    }
    SettingsCard::Colors colors;
    colors.ink = {0, 0, 0, 1};
    colors.muted = {0.5, 0.5, 0.5, 1};
    colors.faint = {0, 0, 0, 0.1};
    colors.line = {0, 0, 0, 0.2};
    colors.soft = {0, 0, 0, 0.03};
    colors.gold = {0.8, 0.6, 0.2, 1};
    double titleSize = 0;
    double noteSize = 0;
    QJsonArray noteColor;
    SettingsCard::Canvas canvas;
    canvas.fill = [](double, double, double, double, QJsonArray) {};
    canvas.text = [&](QString value, double, double, double size, QString, double, QJsonArray color) {
        if (value == title.titleZh) {
            titleSize = size;
        } else if (value == title.description) {
            noteSize = size;
            noteColor = color;
        }
    };
    canvas.fit = [](QString value, double, double, QString) { return value; };
    canvas.hit = [](double, double, double, double, QString, QString) {};
    canvas.centered = [](QString, double, double, double, QString, bool) {};
    canvas.stroke = [](const QRectF &, QJsonArray) {};
    canvas.custom = [](QString, const QRectF &, double) {};
    SettingsCard::paint(model, layout, colors, canvas);
    if (titleSize <= 0 || titleSize != noteSize || noteColor != colors.muted) {
        qCritical() << "Settings note size or muted color differs from its title";
        return false;
    }
    return true;
}

// 测试使用已安装的第一个远程来源；core-only 时退回内置来源。
QString hudTestProvider() {
    for (const auto &id : ProviderRegistry::instance().ids()) {
        if (id != "local" && id != "siren") {
            return id;
        }
    }
    return "siren";
}

// 创建测试用的 MusicLibrary
MusicLibrary *createTestMusicLibrary(Host *host, const QString &provider, const QJsonObject &content) {
    MusicLibrary *music = new MusicLibrary(host, content);
    music->provider = provider;
    music->api.provider = provider;
    music->uid = "42";
    music->nickname = "测试账号";
    music->status = "离线固定时间校验";
    music->keyword = "本地";
    music->loginStatus = "等待确认";
    music->coverImage.clear();
    music->replaceLikedIDs(QJsonArray{"1"});

    QJsonArray songs;
    for (int index = 1; index <= 20; ++index) {
        songs.append(song(index));
    }
    music->current = songs.first().toObject();
    music->tracks = songs;
    for (int lane = 0; lane < 5; ++lane) {
        music->lists[lane] = songs;
        music->totals[lane] = songs.size();
        music->hasMore[lane] = false;
    }
    music->player.queue.replace(songs);
    music->player.current = music->current;
    music->player.queue.select(2);
    music->player.state = {
        {"playing", true}, {"position", 45678}, {"duration", 180000}, {"volume", 0.7}, {"seekable", true}};
    music->player.status = "原生播放器";
    music->player.quality = "exhigh";
    music->player.alternative = false;
    music->discover->items = songs;
    music->discover->status = "本地发现";
    music->discover->more = true;
    return music;
}
}

/**
 * Native HUD 核心功能回归测试
 *
 * 验证关键交互逻辑和状态管理，不依赖像素对比。
 */
namespace {
bool checkReverseCollectionSort(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    constexpr auto reverse = "music:sort:detail:toggle-reverse";
    MusicLibrary music(&host, content);
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    const QJsonObject frame{{"mode", "detail"}, {"detail", 1}};
    const QJsonArray original{song(1), song(2), song(3)};
    const QJsonArray reversed{song(3), song(2), song(1)};
    for (const auto &kind : {"playlist", "album"}) {
        music.directory = std::make_shared<MusicDirectory>();
        music.current = music.directory->item = MusicData::item(kind, "123", "倒序测试");
        music.directoryInfo = true;
        music.directory->songs = original;
        music.directory->ids = {"1", "missing", "2", "3"};
        music.directory->cursor = 4;
        hud.draw(frame, 1920, 1.);
        const auto option = getHit(hud.hits, reverse);
        if (option.isEmpty()) {
            return false;
        }
        hud.action(option["action"].toString());
        const auto queue = music.directorySource();
        if (!hud.modal.isEmpty() || music.directory->orderedSongs() != reversed || queue.items != reversed ||
            queue.ids != QJsonArray{"3", "2", "missing", "1"} || music.directory->index != 2 ||
            !music.restoreSessionState(music.sessionState()) || music.directory->orderedSongs() != reversed) {
            return false;
        }
        auto legacy = music.sessionState();
        auto folders = legacy["directories"].toArray();
        auto folder = folders.last().toObject();
        folder["sortField"] = "reverse";
        folder.remove("sortDescending");
        folders.replace(folders.size() - 1, folder);
        legacy["directories"] = folders;
        if (!music.restoreSessionState(legacy) || music.directory->sortField != "none" ||
            music.directory->orderedSongs() != reversed) {
            return false;
        }
        hud.action(reverse);
        if (music.directory->orderedSongs() != original || music.directory->index != 0) {
            return false;
        }
    }
    return true;
}

/** 固定分页输入验证全量排序、恢复原序与点击映射，不访问真实音乐服务。 */
bool checkSorting(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    constexpr auto reverse = "music:sort:detail:toggle-reverse";
    Host host(root, true);
    MusicLibrary music(&host, content);
    music.provider = hudTestProvider();
    music.api.provider = hudTestProvider();
    music.uid = "42";
    const auto track = [](int id, QString title, QString album, QString artist) {
        auto value = song(id);
        value["title"] = title;
        value["album"] = album;
        value["artist"] = artist;
        return value;
    };
    const QJsonArray original{track(1, "Z", "B", "C"), track(2, "A10", "A", "B"), track(3, "A2", "A", "A"),
                              track(4, "A2", "", "A")};
    if (MusicData::sortOrder(original, "title") != QVector<int>{2, 3, 1, 0} ||
        MusicData::sortOrder(original, "album") != QVector<int>{1, 2, 0, 3} ||
        MusicData::sortOrder(original, "artist") != QVector<int>{2, 3, 1, 0} ||
        MusicData::searchOrder(original, "A2") != QVector<int>{2, 3} ||
        MusicData::searchOrder(original, "", "title") != QVector<int>{2, 3, 1, 0}) {
        qCritical() << "Stable natural sorting or missing-name placement failed";
        return false;
    }
    int pages = 0;
    bool failed = false;
    host.fixture = [&](QString route, QJsonObject parameters) {
        QJsonValue value;
        if (route.endsWith("/songs")) {
            ++pages;
            if (failed) {
                return QJsonObject{{"body", QJsonObject{{"code", 500}, {"message", "测试补页失败"}}}};
            }
            QJsonArray values;
            for (const auto &id : parameters["args"].toArray().at(0).toArray()) {
                const auto index = id.toString().toInt() - 1;
                if (index >= 0 && index < original.size()) {
                    values.append(original.at(index));
                }
            }
            value = values;
        }
        return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", value}}}};
    };
    HudSceneActions scene;
    scene.mode = [](QString) {};
    scene.pointer = [](QString, double, double, double) {};
    NativeHud hud(&host, &glyphs, &music, scene);
    hud.reduced = true;
    QJsonObject frame{{"mode", "detail"}, {"selected", 0}, {"detail", 1}};
    const auto settle = [&] {
        QElapsedTimer elapsed;
        elapsed.start();
        while (hud.state()["sortLoading"].toBool() && elapsed.elapsed() < 3000) {
            QCoreApplication::processEvents();
            QThread::msleep(1);
        }
        return !hud.state()["sortLoading"].toBool();
    };
    music.directory = std::make_shared<MusicDirectory>();
    music.directory->item = MusicData::item("playlist", "8", "排序测试");
    music.directory->songs = QJsonArray{original.first()};
    music.directory->ids = QJsonArray{"1", "missing", "2", "3", "4"};
    music.directory->cursor = 1;
    music.current = music.directory->item;
    music.directoryInfo = true;
    frame["mode"] = "detail";
    hud.draw(frame, 1920, 50);
    const auto playButton = getHit(hud.hits, "music:play-loaded");
    const auto sortButton = getHit(hud.hits, "music:sort-menu");
    const auto reverseButton = getHit(hud.hits, reverse);
    const auto search = getHit(hud.hits, "music:playlist-search");
    if (sortButton.isEmpty() || sortButton["y"] != playButton["y"] ||
        sortButton["height"] != playButton["height"] ||
        sortButton["x"].toDouble() <= playButton["x"].toDouble() + playButton["width"].toDouble() ||
        reverseButton["y"] != sortButton["y"] || reverseButton["height"] != sortButton["height"] ||
        reverseButton["x"].toDouble() <= sortButton["x"].toDouble() + sortButton["width"].toDouble() ||
        search["x"].toDouble() <= reverseButton["x"].toDouble() + reverseButton["width"].toDouble() ||
        hasAction(hud.hits, "music:sort:detail:album")) {
        qCritical() << "Playlist sorting button is not collapsed or aligned with play-all";
        return false;
    }
    hud.action("music:playlist-search");
    if (hud.state()["inputX"] != search["x"] || hud.state()["inputWidth"] != search["width"]) {
        qCritical() << "Playlist search input no longer aligns with the relocated field";
        return false;
    }
    hud.action("music:playlist-search-close");
    hud.action("music:sort-menu");
    hud.draw(frame, 1920, 51);
    if (hasAction(hud.hits, reverse) || hasAction(hud.hits, "music:sort:detail:reverse")) {
        qCritical() << "Reverse order is still offered as a sorting method";
        return false;
    }
    for (const auto &field : {"none", "title", "album", "artist"}) {
        if (!hasAction(hud.hits, "music:sort:detail:" + QString(field))) {
            qCritical() << "Sorting menu is missing an option" << field;
            return false;
        }
    }
    hud.action("music:sort:detail:album");
    if (!hud.modal.isEmpty()) {
        qCritical() << "Sorting selection did not dismiss the menu";
        return false;
    }
    if (!settle() || music.directory->songs != original) {
        qCritical() << "Playlist sorting did not finish pagination";
        return false;
    }
    hud.draw(frame, 1920, 51);
    const auto sorted = QJsonArray{original.at(1), original.at(2), original.at(0), original.at(3)};
    const auto queueSource = music.directorySource();
    if (music.libraryItems() != sorted || MusicData::slice(queueSource.items, 0, 4) != sorted ||
        queueSource.ids.last().toString() != "missing" || music.directory->index != 2 ||
        music.directory->cursor != 5) {
        qCritical() << "Library, selection, queue or pagination did not follow detail sorting";
        return false;
    }
    const auto saved = music.sessionState();
    if (!music.restoreSessionState(saved) || music.libraryItems() != sorted ||
        music.directory->sortField != "album") {
        qCritical() << "Session restore lost playlist sorting";
        return false;
    }
    const auto playingQueue = music.player.queue.items();
    hud.action(reverse);
    const QJsonArray reversed{original.at(3), original.at(0), original.at(2), original.at(1)};
    const auto reversedQueue = music.directorySource();
    if (music.directory->sortField != "album" || !music.directory->sortDescending ||
        music.libraryItems() != reversed || reversedQueue.items != reversed ||
        reversedQueue.ids != QJsonArray{"4", "1", "3", "2", "missing"} || music.directory->index != 1 ||
        music.player.queue.items() != playingQueue || !music.restoreSessionState(music.sessionState()) ||
        music.libraryItems() != reversed) {
        qCritical() << "Reversing album sort lost its field, selected song, playback order or saved direction";
        return false;
    }
    hud.draw(frame, 1920, 51.1);
    if (getHit(hud.hits, "music:track:0")["label"] != "A2" ||
        getHit(hud.hits, "music:track:1")["label"] != "Z") {
        qCritical() << "Reversed display rows are out of sync with their song hits";
        return false;
    }
    hud.action("music:sort:detail:title");
    const QJsonArray reversedTitle{original.at(0), original.at(1), original.at(3), original.at(2)};
    if (!music.directory->sortDescending || music.libraryItems() != reversedTitle) {
        qCritical() << "Changing the sorting method reset the reverse switch";
        return false;
    }
    hud.action("music:sort:detail:album");
    hud.action(reverse);
    hud.draw(frame, 1920, 51.2);
    const auto first = getHit(hud.hits, "music:track:0");
    const auto last = getHit(hud.hits, "music:track:3");
    if (first.isEmpty() || last.isEmpty() || first["y"].toDouble() >= last["y"].toDouble()) {
        qCritical() << "Playlist sorted hits lost their canonical indices";
        return false;
    }
    hud.action("music:track:0");
    if (music.current["id"] != "2") {
        qCritical() << "Sorted playlist selected the wrong song";
        return false;
    }
    music.returnToDirectory();
    frame["mode"] = "archive";
    hud.draw(frame, 1920, 52);
    if (music.libraryItems() != sorted || hasAction(hud.hits, "music:sort-menu")) {
        qCritical() << "Archive did not retain sorted songs or exposed a sorting control";
        return false;
    }
    music.navigateDirectory(1);
    if (music.current["id"] != "3") {
        qCritical() << "Archive navigation did not follow sorted order";
        return false;
    }
    music.showDirectoryInfo();
    frame["mode"] = "detail";
    hud.draw(frame, 1920, 53);
    hud.action("music:sort-menu");
    hud.action("music:sort:detail:none");
    if (music.libraryItems() != original || music.directory->index != 2) {
        qCritical() << "Default order did not preserve the selected song";
        return false;
    }
    // 补页失败须停止重试，关闭页面须取消尚未发出的请求。
    music.directory->ids.append("5");
    failed = true;
    const auto beforeFailure = pages;
    hud.action("music:sort-menu");
    hud.action("music:sort:detail:artist");
    if (!settle() || pages != beforeFailure + 1 || !music.status.contains("未能补齐")) {
        qCritical() << "Sorting pagination did not stop after failure";
        return false;
    }
    const auto beforeClose = pages;
    hud.action("music:sort-menu");
    hud.action("music:sort:detail:album");
    hud.openModal("saved");
    hud.draw(frame, 1920, 54);
    QCoreApplication::processEvents();
    if (hud.state()["sortLoading"].toBool() || pages != beforeClose ||
        hasAction(hud.hits, "music:sort-menu") || hasAction(hud.hits, "music:sort:library:title")) {
        qCritical() << "Library exposed sorting controls or kept loading a closed detail page";
        return false;
    }
    return true;
}

/** 竖屏歌单搜索只限定当前目录，结果播放沿用完整歌单队列并保持排序不改队列。 */
bool checkMobilePlaylistActions(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    std::unique_ptr<MusicLibrary> music(createTestMusicLibrary(&host, hudTestProvider(), content));
    const auto track = [](int id, QString title) {
        auto value = song(id);
        value["title"] = title;
        value["album"] = "Archive";
        value["artist"] = "Artist";
        value["provider"] = hudTestProvider();
        return value;
    };
    const QJsonArray songs{track(1, "Alpha"), track(2, "Remote Alpha"), track(3, "Last")};
    QJsonArray ids;
    for (const auto &value : songs) {
        ids.append(value.toObject()["id"]);
    }
    auto directory = std::make_shared<MusicDirectory>();
    directory->item = MusicData::item("playlist", "88", "核心歌单");
    directory->item["trackCount"] = songs.size();
    directory->songs = songs;
    directory->ids = ids;
    directory->cursor = ids.size();
    directory->parentLane = 2;
    music->directory = directory;
    music->current = directory->item;
    music->tracks = songs;
    music->trackIDs = ids;
    music->trackCursor = ids.size();
    music->selectedLane = 2;
    music->player.queue.replace(songs);
    music->player.current = songs.first().toObject();
    music->player.queue.select(0);
    host.fixture = [songs](QString route, QJsonObject) {
        QJsonValue value;
        if (route.endsWith("/songs")) {
            value = songs;
        }
        return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", value}}}};
    };
    HudSceneActions scene;
    scene.mode = [](QString) {};
    scene.pointer = [](QString, double, double, double) {};
    NativeHud hud(&host, &glyphs, music.get(), scene);
    hud.reduced = true;
    const QJsonObject frame{{"mode", "archive"}, {"detail", 1}, {"selected", 0}};
    music->frame = frame;
    constexpr double width = 393. * 1080 / 852;
    hud.draw(frame, width, 1);
    if (hud.state()["archiveKind"].toString() != "playlist" || !hasAction(hud.hits, "mobile:play-archive") ||
        !hasAction(hud.hits, "mobile:playlist-search") || !hasAction(hud.hits, "mobile:playlist-sort")) {
        qCritical() << "Mobile playlist toolbar is incomplete";
        return false;
    }

    const auto queueBeforeSort = music->player.queue.items();
    hud.action("mobile:playlist-sort");
    hud.draw(frame, width, 2);
    if (music->directory->sortField != "title" || music->player.queue.items() != queueBeforeSort) {
        qCritical() << "Playlist sorting changed playback queue";
        return false;
    }

    music->keyword = "global";
    const auto globalResults = music->lists[0];
    hud.action("mobile:playlist-search");
    hud.draw(frame, width, 3);
    hud.setQuery("Remote");
    hud.draw(frame, width, 4);
    if (!hud.state()["playlistSearchScoped"].toBool() || !hud.state()["playlistSearchComplete"].toBool() ||
        !hasAction(hud.hits, "music:result:0:2") || music->keyword != "global" ||
        music->lists[0] != globalResults) {
        qCritical() << "Playlist-scoped search leaked global state or missed its result";
        return false;
    }
    const auto expectedQueue = music->directory->orderedSongs();
    hud.action("music:result:0:2");
    QCoreApplication::processEvents();
    if (music->player.current["id"] != "2" || music->player.queue.items() != expectedQueue ||
        music->player.queue.index() != 2) {
        qCritical() << "Playlist search result did not use the complete playlist queue";
        return false;
    }

    auto glassArchive = frame;
    glassArchive["glassCase"] = true;
    music->directory = std::make_shared<MusicDirectory>(*directory);
    directory = music->directory;
    directory->item["kind"] = "album";
    music->setDirectorySort("none", false);
    const auto albumQueue = music->player.queue.items();
    hud.draw(glassArchive, width, 5);
    if (!hasAction(hud.hits, "mobile:play-archive") || !hasAction(hud.hits, "mobile:playlist-search") ||
        !hasAction(hud.hits, "mobile:playlist-sort")) {
        qCritical() << "Compact glass album is missing its track toolbar";
        return false;
    }
    hud.action("mobile:playlist-sort");
    hud.action("mobile:playlist-search");
    hud.setQuery("Remote");
    hud.draw(glassArchive, width, 5.5);
    if (directory->sortField != "title" || music->player.queue.items() != albumQueue ||
        !hud.state()["playlistSearchComplete"].toBool() || !hasAction(hud.hits, "music:result:0:2")) {
        qCritical() << "Compact glass album toolbar did not sort and search the current album";
        return false;
    }
    hud.key("Escape", false);
    hud.draw(frame, width, 5.9);
    music->directory.reset();
    music->selectedLane = 1;
    music->columns[1] = "收藏的歌曲";
    music->lists[1] = songs;
    music->totals[1] = songs.size();
    music->hasMore[1] = false;
    music->current = songs.first().toObject();
    music->changed();
    hud.draw(frame, width, 6);
    if (!hasAction(hud.hits, "mobile:play-liked") || !hasAction(hud.hits, "mobile:playlist-search") ||
        !hasAction(hud.hits, "mobile:playlist-sort")) {
        qCritical() << "Liked archive depended on its display label";
        return false;
    }
    return true;
}

/** 专辑/歌单详情卡改版只调整内部；外框、封面、播放/排序与曲目行仍沿用原坐标。 */
bool checkCollectionCard(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    MusicLibrary music(&host, content);
    music.provider = hudTestProvider();
    music.api.provider = hudTestProvider();
    music.uid = "42";
    music.current = MusicData::item("album", "165148405", "孤星 OST", "塞壬唱片-MSR");
    music.current["date"] = "2023-05-09";
    music.current["trackCount"] = 20;
    music.current["description"] = "从来没有人质疑日升月落，也没有人质疑万物生长。";
    QJsonArray songs;
    for (int index = 1; index <= 20; ++index) {
        songs.append(song(index));
    }
    music.tracks = songs;
    const QString coverKey = "file:///rhine-offline/collection-cover.png";
    QImage cover(64, 64, QImage::Format_RGB32);
    cover.fill(Qt::green);
    host.fixtureImage(coverKey, cover);
    music.coverImage = coverKey;
    HudSceneActions scene;
    scene.mode = [](QString) {};
    scene.pointer = [](QString, double, double, double) {};
    NativeHud hud(&host, &glyphs, &music, scene);
    hud.reduced = true;
    const QJsonObject frame{{"mode", "detail"}, {"detail", 1}};
    for (const double stageWidth : {1280.0, 1920.0, 2560.0}) {
        const QRectF expected(40, 260, stageWidth - 80, 696);
        if (hud.detailBounds(stageWidth) != expected) {
            qCritical() << "Collection card changed its external geometry" << stageWidth;
            return false;
        }
        const auto layout = hud.containerLayout(stageWidth);
        const auto sideWidth = layout.sidebar - 44;
        const auto coverSize = std::min(250.0, sideWidth - 16);
        const auto artX = layout.left + 22 + (sideWidth - coverSize) / 2;
        hud.draw(frame, stageWidth, 50);
        bool artwork = false;
        bool kicker = false;
        for (const auto &value : hud.commands) {
            const auto command = value.toArray();
            if (command.size() == 6 && command.first() == "image" && command.at(1) == coverKey) {
                artwork = command.at(2).toDouble() == artX && command.at(3).toDouble() == 352 &&
                          command.at(4).toDouble() == coverSize && command.at(5).toDouble() == coverSize;
            }
            if (command.size() > 2 && command.first() == "text" && command.at(1) == "03 / ALBUM RECORD") {
                kicker = true;
            }
        }
        const auto play = getHit(hud.hits, "music:play-loaded");
        const auto firstRow = getHit(hud.hits, "music:track:0");
        const auto secondRow = getHit(hud.hits, "music:track:1");
        if (!artwork || !kicker || play.isEmpty() || firstRow.isEmpty() || secondRow.isEmpty()) {
            qCritical() << "Collection card lost its archive artwork, header or principal actions"
                        << stageWidth << artwork << kicker;
            return false;
        }
        if (play["x"].toDouble() != layout.x || play["y"].toDouble() != 339 ||
            play["width"].toDouble() != 180 || play["height"].toDouble() != 44) {
            qCritical() << "Collection toolbar moved from its fixed layout" << stageWidth;
            return false;
        }
        bool sheetRule = false;
        for (const auto &value : hud.commands) {
            const auto command = value.toArray();
            if (command.size() == 6 && command.first() == "fill" &&
                command.at(3).toDouble() == expected.y() && command.at(5).toDouble() == 3) {
                sheetRule = command.at(2).toDouble() == layout.x - 18 &&
                            command.at(4).toDouble() == layout.width + 18;
            }
        }
        if (!sheetRule) {
            qCritical() << "Collection card top rule no longer reaches the sheet divider" << stageWidth;
            return false;
        }
        if (firstRow["x"].toDouble() != layout.x - 8 || firstRow["y"].toDouble() != layout.rowsY ||
            firstRow["width"].toDouble() != layout.width - 6 ||
            firstRow["height"].toDouble() != layout.rowHeight - 2 ||
            secondRow["y"].toDouble() - firstRow["y"].toDouble() != layout.rowHeight) {
            qCritical() << "Collection track rows changed their fixed geometry" << stageWidth;
            return false;
        }
        for (const auto &value : hud.hits) {
            const auto hit = value.toObject();
            const auto action = hit["action"].toString();
            const bool cardAction = action == "music:play-loaded" || action == "music:sort-menu" ||
                                    action == "music:artist-tab:songs" ||
                                    action == "music:artist-tab:albums" ||
                                    action == "music:rename-playlist" || action == "music:delete-playlist" ||
                                    action == "music:subscribe" || action == "music:source";
            if (!cardAction) {
                continue;
            }
            const QRectF rectangle(hit["x"].toDouble(), hit["y"].toDouble(), hit["width"].toDouble(),
                                   hit["height"].toDouble());
            if (!expected.contains(rectangle)) {
                qCritical() << "Collection action escaped the card bounds" << stageWidth << action;
                return false;
            }
        }
    }
    // 歌单管理入口与收藏/来源按钮保持原有槽位，改版后仍然可点击。
    music.current = MusicData::item("playlist", "8", "测试歌单", "测试账号");
    music.current["creatorID"] = "42";
    music.current["owned"] = true;
    music.current["dirId"] = "8";
    hud.draw(frame, 1920, 50);
    const auto sort = getHit(hud.hits, "music:sort-menu");
    const auto layout = hud.containerLayout(1920);
    if (sort["x"].toDouble() != layout.x + 195 || sort["y"].toDouble() != 339 ||
        sort["width"].toDouble() != 180 || sort["height"].toDouble() != 44) {
        qCritical() << "Playlist sort no longer aligns with the play-all button";
        return false;
    }
    for (const auto &action :
         {"music:rename-playlist", "music:delete-playlist", "music:subscribe", "music:source"}) {
        if (!hasAction(hud.hits, action)) {
            qCritical() << "Collection card lost a management action" << action;
            return false;
        }
    }
    // 收藏按钮需读取真实收藏集合，不能在已收藏时仍显示“＋ 收藏”。
    const auto playlistKey = music.current["key"].toString();
    music.subscriptions.insert(playlistKey);
    music.subscriptionStates.insert(playlistKey, "subscribed");
    hud.draw(frame, 1920, 50);
    bool subscribedLabel = false;
    for (const auto &value : hud.commands) {
        const auto command = value.toArray();
        if (command.size() > 2 && command.first() == "text" && command.at(1) == "✓ 已收藏歌单") {
            subscribedLabel = true;
        }
    }
    if (!subscribedLabel) {
        qCritical() << "Collection card did not reflect an existing subscription";
        return false;
    }
    // “我喜欢的音乐”是账号维护的特殊歌单，不提供改名、删除和收藏入口。
    music.subscriptions.remove(playlistKey);
    music.subscriptionStates.remove(playlistKey);
    music.current["special"] = true;
    hud.draw(frame, 1920, 50);
    for (const auto &action : {"music:rename-playlist", "music:delete-playlist", "music:subscribe"}) {
        if (hasAction(hud.hits, action)) {
            qCritical() << "Liked playlist exposed a management action" << action;
            return false;
        }
    }
    // 歌手页仍保留歌曲/专辑切换，专辑页不再绘制歌曲控件。
    music.current = MusicData::item("artist", "7", "测试歌手", "测试歌手");
    hud.draw(frame, 1920, 50);
    if (!hasAction(hud.hits, "music:artist-tab:songs") || !hasAction(hud.hits, "music:artist-tab:albums")) {
        qCritical() << "Artist card lost its songs/albums switch";
        return false;
    }
    return true;
}

bool checkCollectionPlaybackStatus(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    MusicLibrary music(&host, content);
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    const QJsonObject frame{{"mode", "detail"}, {"detail", 1}};
    music.refreshArchive();
    auto playing = song(51);
    playing["provider"] = music.provider;
    playing["title"] = "播放曲目";
    auto previous = song(52);
    previous["provider"] = music.provider;
    previous["title"] = "上次选中的曲目";
    if (!music.openArchiveSnapshot("播放来源", {playing, previous}, playing, true) ||
        !music.archiveSelectionIsPlaybackSource()) {
        qCritical() << "Could not set the active collection for the detail card";
        return false;
    }
    music.selectDirectory(1, "detail");
    music.showDirectoryInfo();
    hud.draw(frame, 1280., 51.);
    const auto renderedText = [&](const QString &text) -> QJsonArray {
        for (const auto &value : hud.commands) {
            const auto command = value.toArray();
            if (command.at(0) == "text" && command.at(1) == text) {
                return command;
            }
        }
        return {};
    };
    const auto rowTitle = renderedText(previous["title"].toString());
    const auto note = renderedText(QStringLiteral("（上次选择）"));
    const auto disabledPlay = renderedText(QStringLiteral("正在播放"));
    const auto trackLayout = hud.containerLayout(1280.);
    const auto highlight = [&](double top) {
        return std::any_of(hud.commands.cbegin(), hud.commands.cend(), [&](const auto &value) {
            const auto command = value.toArray();
            return command.at(0) == "fill" && command.at(2).toDouble() == trackLayout.x - 8 &&
                   command.at(3).toDouble() == top && command.at(4).toDouble() == 3;
        });
    };
    if (rowTitle.isEmpty() || note.isEmpty() || note.at(2).toDouble() <= rowTitle.at(2).toDouble() ||
        note.at(4).toDouble() >= rowTitle.at(4).toDouble() || !highlight(trackLayout.rowsY) ||
        highlight(trackLayout.rowsY + trackLayout.rowHeight) || disabledPlay.at(3).toDouble() != 351. ||
        hasAction(hud.hits, "music:play-loaded")) {
        qCritical() << "Collection details did not distinguish the previous selection and current playback";
        return false;
    }
    hud.draw(frame, 440., 52.);
    if (renderedText(QStringLiteral("正在播放")).isEmpty() ||
        renderedText(QStringLiteral("（上次选择）")).isEmpty() || hasAction(hud.hits, "music:play-loaded")) {
        qCritical() << "Compact collection details lost the disabled playback control or selection note";
        return false;
    }
    if (!music.openArchiveSnapshot("另一张歌单", {previous, playing}, previous, false, true)) {
        return false;
    }
    music.showDirectoryInfo();
    hud.draw(frame, 1280., 53.);
    if (!hasAction(hud.hits, "music:play-loaded") || !renderedText(QStringLiteral("（上次选择）")).isEmpty()) {
        qCritical() << "An unopened track was marked as the last selection";
        return false;
    }
    music.selectDirectory(0, "detail");
    music.showDirectoryInfo();
    hud.draw(frame, 1280., 54.);
    if (renderedText(QStringLiteral("（上次选择）")).isEmpty()) {
        qCritical() << "An explicit selection of the first track was not remembered";
        return false;
    }

    return true;
}

bool checkRenderScaleStepper(Glyphs &glyphs) {
    const auto *descriptor = SettingsSchema::find("render-scale");
    const auto sections = SettingsSchema::sections();
    const auto section = std::find_if(sections.cbegin(), sections.cend(), [](const auto &entry) {
        return entry.id == SettingsSchema::SectionId::Rendering;
    });
    if (!descriptor || section == sections.cend()) {
        return false;
    }

    const auto savedTextScale = glyphs.textScale();
    const auto savedRenderScale = qgetenv("RHINE_RENDER_SCALE");
    const auto savedSupersample = qgetenv("RHINE_SUPERSAMPLE");
    const auto restore = qScopeGuard([&] {
        glyphs.setTextScale(savedTextScale);
        for (const auto &[key, value] : {std::pair{"RHINE_RENDER_SCALE", savedRenderScale},
                                         std::pair{"RHINE_SUPERSAMPLE", savedSupersample}}) {
            if (value.isNull()) {
                qunsetenv(key);
            } else {
                qputenv(key, value);
            }
        }
    });
    SettingsCard::Model model;
    model.desktop = true;
    model.viewport = {0, 0, 750, 420};
    model.sections.append({&*section, {SettingsCard::RowModel{.descriptor = descriptor}}});
    auto &row = model.sections.first().rows.first();
    row.numericValues = descriptor->steps;
    QHash<QString, QPointF> text;
    QStringList actions;
    const auto noop = [](auto &&...) {};
    SettingsCard::Canvas canvas{
        noop,
        [&](const QString &value, double x, double y, double, QString, double, QJsonArray) {
            text.insert(value, {x, y});
        },
        [&glyphs](QString value, double size, double width, const QString &weight) {
            return glyphs.width(value, size, weight) <= width ? value : QStringLiteral("…");
        },
        [&](double, double, double, double, QString action, QString) { actions.append(action); },
        noop,
        noop,
        noop};
    const SettingsSchema::SettingsContext context;
    for (bool glass : {false, true}) {
        canvas.design = glass ? HudUi::Design::Glass : HudUi::Design::Rhine;
        canvas.control = {};
        if (glass) {
            canvas.control = noop;
        }
        for (const double textScale : {1., 1.3}) {
            model.textScale = textScale;
            glyphs.setTextScale(textScale);
            for (const int factor : {1, 2}) {
                qputenv("RHINE_SUPERSAMPLE", QByteArray::number(factor));
                for (const int percent : descriptor->steps) {
                    qputenv("RHINE_RENDER_SCALE", QByteArray::number(percent));
                    row.value = SettingsSchema::read(*descriptor, context);
                    row.label = SettingsSchema::displayLabel(*descriptor, context);
                    row.decrementValue = SettingsSchema::nextValue(*descriptor, context, -1);
                    row.incrementValue = SettingsSchema::nextValue(*descriptor, context, 1);
                    text.clear();
                    actions.clear();
                    const auto layout = SettingsCard::layout(model);
                    SettingsCard::paint(model, layout, {}, canvas);
                    const auto control = layout.sections.first().rows.first().control;
                    const QString value = QString::number(percent) + "%";
                    const auto note = row.label.section(QStringLiteral(" · "), 1);
                    if (!text.contains(value) ||
                        (glass && text[value].x() < control.left() + 14 * textScale) ||
                        (!note.isEmpty() && (!text.contains(note) || text[note].y() <= text[value].y())) ||
                        !actions.contains(QStringLiteral("render-scale:") + QString::number(percent))) {
                        qCritical() << "Render scale stepper lost a value, note or hit target" << row.label
                                    << textScale;
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

/** 歌曲详情里的同专辑曲目测试 */
bool checkAlbumTrackSelection(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    MusicLibrary music(&host, content);
    music.provider = hudTestProvider();
    music.api.provider = hudTestProvider();
    music.uid = "42";
    music.directory = std::make_shared<MusicDirectory>();
    music.directory->item = MusicData::item("playlist", "9", "目录");
    QJsonArray directorySongs;
    for (int index = 1; index <= 4; ++index) {
        directorySongs.append(song(index));
    }
    music.directory->songs = directorySongs;
    music.current = song(5);
    music.current["wiki"] = QStringLiteral("百科资料与背景信息\n").repeated(20);
    music.current["description"] = QStringLiteral("专辑简介与发行背景\n").repeated(16);
    music.current["date"] = "2025-07-24";
    QJsonArray albumTracks;
    for (int index = 6; index <= 23; ++index) {
        albumTracks.append(song(index));
    }
    music.tracks = albumTracks;
    music.albumLoaded = true;
    HudSceneActions scene;
    scene.mode = [](QString) {};
    scene.pointer = [](QString, double, double, double) {};
    NativeHud hud(&host, &glyphs, &music, scene);
    const QJsonObject frame{{"mode", "detail"}, {"detail", 1}};
    if constexpr (PlatformFeatures::PagedSongDetail) {
        music.keyword = "  breeze  ";
        auto matchedTrack = music.tracks.at(2).toObject();
        matchedTrack["title"] = "Sea Breeze";
        matchedTrack["translatedTitle"] = "海风";
        music.tracks.replace(2, matchedTrack);
        auto artistMatch = music.tracks.at(3).toObject();
        artistMatch["artist"] = "Breeze";
        music.tracks.replace(3, artistMatch);
        const auto trackCover = QUrl::fromLocalFile(root + "/test-track-cover.png").toString();
        const auto albumCover = QUrl::fromLocalFile(root + "/test-album-cover.png").toString();
        QImage art(320, 240, QImage::Format_RGB32);
        art.fill(QColor("#355864"));
        host.fixtureImage(trackCover, art);
        {
            QPainter painter(&art);
            painter.fillRect(35, 32, 250, 176, QColor("#263e48"));
            painter.setPen(Qt::NoPen);
            painter.setBrush(QColor("#d3ae6e"));
            painter.drawEllipse(QPointF(160, 120), 62, 62);
            painter.setBrush(QColor("#263e48"));
            painter.drawEllipse(QPointF(160, 120), 15, 15);
        }
        host.fixtureImage(albumCover, art);
        music.current["cover"] = trackCover;
        const auto artworkBounds = [&hud](const QString &key) {
            for (const auto &value : hud.commands) {
                const auto command = value.toArray();
                if (command.first() == "image" && command.at(1) == key) {
                    return QRectF(command.at(2).toDouble(), command.at(3).toDouble(),
                                  command.at(4).toDouble(), command.at(5).toDouble());
                }
            }
            return QRectF();
        };
        const auto capture = [&](const QString &name) {
            const auto path = qEnvironmentVariable("RHINE_HUD_CAPTURE_DIR");
            if (path.isEmpty()) {
                return;
            }
            QDir().mkpath(path);
            QImage preview(1920, 1080, QImage::Format_ARGB32_Premultiplied);
            preview.fill(Qt::transparent);
            QPainter painter(&preview);
            glyphs.commands(painter, hud.commands, [&host](QString key) { return host.image(key); });
            painter.end();
            preview.save(path + "/" + name + ".png");
        };
        const auto surface = [&hud] {
            const auto bounds = hud.detailBounds(1920);
            for (const auto &command : hud.commands) {
                const auto fill = command.toArray();
                if ((fill.first() == "fill" || fill.first() == "frosted-panel") &&
                    fill[2].toDouble() == bounds.x() &&
                    fill[3].toDouble() == bounds.y() && fill[4].toDouble() == bounds.width() &&
                    fill[5].toDouble() == bounds.height()) {
                    return fill[1].toArray();
                }
            }
            return QJsonArray{};
        };
        const auto tabsMatch = [&hud, &music](bool album) {
            const auto bounds = hud.detailBounds(1920);
            const auto overview = getHit(hud.hits, "tab:overview");
            const auto comments = getHit(hud.hits, "tab:comments");
            const bool threeTabs = music.commentsAvailable();
            const auto overviewWidth = threeTabs ? 3. / 7. : .5;
            const auto albumStart = threeTabs ? 5. / 7. : .5;
            const auto start = album ? albumStart : 0.;
            const auto width = album ? 1. - start : overviewWidth;
            bool railMatches = false;
            bool highlightMatches = false;
            bool overviewTextMatches = false;
            int railFills = 0;
            for (const auto &value : hud.commands) {
                const auto command = value.toArray();
                if (command.first() == "fill" && command.at(3) == 260 && command.at(5) == 3) {
                    ++railFills;
                    const auto color = command.at(1).toArray();
                    railMatches |= command.at(2) == bounds.x() && command.at(4) == bounds.width() &&
                                   color.at(3).toDouble() > 0 && color.at(3).toDouble() < 1;
                    highlightMatches |= command.at(2) == bounds.x() + bounds.width() * start &&
                                        qFuzzyCompare(command.at(4).toDouble(), bounds.width() * width) &&
                                        color.at(3) == 1;
                } else if (command.first() == "text" && command.at(1) == "01" && command.at(3) == 233) {
                    overviewTextMatches |= command.at(2) == 1920 * .56;
                }
            }
            return railFills == 2 && railMatches && highlightMatches && overviewTextMatches &&
                   overview["x"] == bounds.x() &&
                   qFuzzyCompare(overview["width"].toDouble(), bounds.width() * overviewWidth) &&
                   !comments.isEmpty() == threeTabs &&
                   (comments.isEmpty() ||
                    (qFuzzyCompare(comments["x"].toDouble(), bounds.x() + bounds.width() * 3. / 7.) &&
                     qFuzzyCompare(comments["width"].toDouble(), bounds.width() * 2. / 7.)));
        };
        hud.reduced = false;
        hud.themeMode = "dark";
        hud.dark = true;
        hud.draw(frame, 1920, 50);
        if (!tabsMatch(false)) {
            qCritical() << "Song detail overview tab lost its rail, highlight or text alignment";
            return false;
        }
        if (!hasAction(hud.hits, "music:enqueue") || !hasAction(hud.hits, "music:play-next") ||
            hasAction(hud.hits, "detail:more")) {
            qCritical() << "Rhine song actions must remain directly accessible";
            return false;
        }
        capture("song-detail-01");
        bool albumLinked = false;
        for (const auto &value : hud.hits) {
            const auto target = value.toObject();
            albumLinked |= target["action"] == "tab:history" && target["label"] == "测试专辑";
        }
        if (!albumLinked || getHit(hud.hits, "music:artist:0")["label"] != "测试歌手" ||
            hasAction(hud.hits, "tab:notes") || !hasAction(hud.hits, "music:album-track:0") ||
            hud.m_songTextViewport.height() < 200) {
            qCritical() << "Song overview lost its inline links, album fallback or encyclopedia space";
            return false;
        }
        const auto body = hud.m_songTextViewport.center();
        hud.wheel(body.x(), body.y(), 0, 0, 83.);
        if (hud.m_songTextScroll != 83.) {
            qCritical() << "Song encyclopedia ignored continuous scrolling";
            return false;
        }
        if (surface().at(3).toDouble() != .96) {
            qCritical() << "Song detail standard surface missing";
            return false;
        }
        hud.glassBackend = NativeHud::GlassBackend::Frosted;
        auto glassFrame = frame;
        glassFrame["glassCase"] = true;
        hud.draw(glassFrame, 1920, 50);
        capture("song-detail-01-glass");
        const auto shortTitle = music.current.value("title");
        music.current["title"] = QStringLiteral("Whisper a Secret to Me (Instrumental) ").repeated(3);
        hud.glassBackend = NativeHud::GlassBackend::None;
        hud.draw(glassFrame, 1280, 50.01);
        capture("song-detail-narrow-fallback");
        const auto play = getHit(hud.hits, "music:play");
        const auto moreButton = getHit(hud.hits, "detail:more");
        const auto narrowBounds = hud.detailBounds(1280);
        if (play.isEmpty() || moreButton.isEmpty() || hud.state()["nativeGlassPage"].toBool() ||
            play["x"].toDouble() + play["width"].toDouble() > moreButton["x"].toDouble() ||
            moreButton["x"].toDouble() + moreButton["width"].toDouble() > narrowBounds.right() ||
            hasAction(hud.hits, "music:enqueue")) {
            qCritical() << "Glass layout depends on native materials or exceeds narrow panel";
            return false;
        }
        music.current["title"] = shortTitle;
        hud.glassBackend = NativeHud::GlassBackend::Frosted;
        hud.draw(glassFrame, 1920, 50.02);
        const auto topTab = getHit(hud.hits, "tab:overview");
        const auto more = getHit(hud.hits, "detail:more");
        const auto bodyTop = hud.m_songTextViewport.top();
        if (more.isEmpty() || topTab["label"] != "歌曲档案" || hasAction(hud.hits, "music:enqueue") ||
            hasAction(hud.hits, "music:play-next") || !hasAction(hud.hits, "music:play")) {
            qCritical() << "Glass song actions did not start collapsed";
            return false;
        }
        hud.action(more["action"].toString());
        hud.draw(glassFrame, 1920, 50.1);
        capture("song-detail-01-expanded");
        if (!hasAction(hud.hits, "music:enqueue") || !hasAction(hud.hits, "music:play-next") ||
            hud.m_songTextViewport.top() <= bodyTop) {
            qCritical() << "Glass queue actions missing or overlapping the overview";
            return false;
        }
        hud.key("Escape", false);
        hud.draw(glassFrame, 1920, 50.2);
        if (hasAction(hud.hits, "music:enqueue") || hud.m_songTextViewport.top() != bodyTop) {
            qCritical() << "Escape failed to collapse glass song actions";
            return false;
        }
        hud.action("tab:history");
        hud.draw(glassFrame, 1920, 51);
        const auto movingRow = getHit(hud.hits, "music:album-track:2");
        const auto movingSurface = surface();
        if (!hud.animating(51) || std::abs(movingSurface.at(3).toDouble() - .88) > .001 ||
            getHit(hud.hits, "tab:overview") != topTab) {
            qCritical() << "Album transition changed the fixed tabs or the translucent surface"
                        << hud.animating(51) << movingSurface << topTab << getHit(hud.hits, "tab:overview");
            return false;
        }
        if (artworkBounds(trackCover).isEmpty()) {
            qCritical() << "Album page did not use the song artwork while album artwork was unavailable";
            return false;
        }
        capture("song-detail-03-transition");
        music.current["albumCover"] = albumCover;
        hud.draw(glassFrame, 1920, 52);
        const auto albumTab = getHit(hud.hits, "tab:history");
        if (albumTab["label"] != "专辑" || albumTab["width"] != topTab["width"] ||
            albumTab["x"].toDouble() <= topTab["x"].toDouble()) {
            qCritical() << "Glass album tab lost its equal-width segment";
            return false;
        }
        const auto stableRow = getHit(hud.hits, "music:album-track:2");
        if (movingRow["x"].toDouble() <= stableRow["x"].toDouble() || surface() != movingSurface) {
            qCritical() << "Forward navigation did not land inside the same translucent surface";
            return false;
        }
        const auto artwork = artworkBounds(albumCover);
        const auto albumLink = getHit(hud.hits, "music:open-album");
        if (artwork.isEmpty() || !artworkBounds(trackCover).isEmpty() ||
            artwork.left() <= hud.m_songTextViewport.right() || artwork.top() >= 323 ||
            albumLink["y"].toDouble() <= artwork.bottom() ||
            albumLink["y"].toDouble() + albumLink["height"].toDouble() >= 555 ||
            !qFuzzyCompare(artwork.width() / artwork.height(), 320. / 240.)) {
            qCritical() << "Album cover or library link overlaps the text or track list";
            return false;
        }
        const QRectF listBounds = hud.m_songTrackViewport;
        const auto rowY = stableRow["y"].toDouble();
        const auto titleX = stableRow["x"].toDouble() + 35.;
        const auto titleY = rowY + 8.;
        const QJsonArray yellow{0.835, 0.639, 0.282, 1};
        const auto prefixWidth = glyphs.width("Sea ", 16, "bold");
        const auto matchWidth = glyphs.width("Breeze", 16, "bold");
        bool boldTitle = false;
        bool shiftedNumber = false;
        bool matchesSearch = false;
        int yellowLines = 0;
        for (const auto &value : hud.commands) {
            const auto command = value.toArray();
            if (command.at(0) == "text") {
                boldTitle |= command.at(1) == "Sea Breeze（海风）" && command.at(5) == "bold";
                shiftedNumber |= command.at(1) == "03" && command.at(3) == rowY + 11. &&
                                 command.at(2).toDouble() >= stableRow["x"].toDouble() + 8;
            } else if (command.at(0) == "fill" && command.at(1) == yellow && command.at(5) == 2 &&
                       listBounds.contains(command.at(2).toDouble(), command.at(3).toDouble())) {
                ++yellowLines;
                matchesSearch |= qFuzzyCompare(command.at(2).toDouble(), titleX + prefixWidth) &&
                                 command.at(3) == titleY + 17. &&
                                 qFuzzyCompare(command.at(4).toDouble(), matchWidth);
            }
        }
        if (!boldTitle || !shiftedNumber || !matchesSearch || yellowLines != 1) {
            qCritical() << "Album track numbers, bold song titles or title-only search highlight regressed";
            return false;
        }
        capture("song-detail-03");
        hud.themeMode = "light";
        hud.dark = false;
        hud.draw(glassFrame, 1920, 52.1);
        capture("song-detail-03-light");
        const auto bio = hud.m_songTextViewport.center();
        hud.wheel(bio.x(), bio.y(), 0, 0, 77.);
        if (hud.m_songTextScroll != 77. || hud.m_songTrackScroll != 0.) {
            qCritical() << "Album introduction and track list do not scroll independently";
            return false;
        }
        const auto list = hud.m_songTrackViewport.center();
        hud.wheel(list.x(), list.y(), 0, 0, 10000.);
        hud.draw(glassFrame, 1920, 52.2);
        if (!hasAction(hud.hits, "music:album-track:17") || hasAction(hud.hits, "music:album-track:0") ||
            hud.m_songTextScroll != 77.) {
            qCritical() << "Album track scrolling did not reach the bottom or hide offscreen rows";
            return false;
        }
        hud.reduced = true;
        QString escapeMode;
        QObject::connect(&music, &MusicLibrary::modeRequested, &hud, [&](const QString &mode) {
            escapeMode = mode;
        });
        hud.key("Escape", false);
        if (escapeMode != "archive" || music.directoryInfo || hud.tab != "overview") {
            qCritical() << "Escape from the album tab did not return to the library";
            return false;
        }
        hud.action("tab:history");
        hud.draw(frame, 1920, 53.);
        if (!tabsMatch(true)) {
            qCritical() << "Rhine album tab lost its rail after a theme change";
            return false;
        }
    } else {
        hud.tab = "history";
        for (const double width : {1280., 1920., 2560.}) {
            hud.draw(frame, width, 50);
            const auto artistTarget = getHit(hud.hits, "music:artist:0");
            const auto albumTarget = getHit(hud.hits, "music:open-album");
            if (artistTarget.isEmpty() || albumTarget.isEmpty() ||
                artistTarget["width"] != albumTarget["width"] || artistTarget["y"] != albumTarget["y"]) {
                qCritical() << "Legacy artist and album actions lost their shared action slot";
                return false;
            }
        }
    }
    hud.draw(frame, 1920, 54);
    if (!hasAction(hud.hits, "music:album-track:2") || hasAction(hud.hits, "music:track:2")) {
        qCritical() << "Album track rows do not use their own selection route";
        return false;
    }
    hud.action("music:album-track:2");
    if (music.current["id"] != "8") {
        qCritical() << "Album track row selected the directory song at the same index";
        return false;
    }
    return true;
}

/** 换源后未认证来源不得沿用上一个来源缓存下来的账号。 */
bool checkAccountCacheScope(const QString &root, const QJsonObject &content) {
    Host host(root, false);
    auto &registry = ProviderRegistry::instance();
    QJsonArray previous;
    for (const auto &id : registry.ids()) {
        const auto manifest = registry.manifest(id);
        if (!manifest.isEmpty()) {
            previous.append(QJsonObject{{"manifest", manifest}});
        }
    }
    const auto restoreRegistry = qScopeGuard([&] { registry.load(root, previous); });
    const QString first = "account-scope-a";
    const QString second = "account-scope-b";
    auto manifests = previous;
    for (const auto &id : {first, second}) {
        QJsonObject manifest{{"id", id}};
        manifest["display"] = QJsonObject{{"name", id}};
        manifest["capabilities"] = QJsonObject{};
        manifests.append(QJsonObject{{"manifest", manifest}});
    }
    registry.load(root, manifests);
    MusicLibrary music(&host, content);
    music.provider = music.api.provider = first;
    const QString firstPrefKey = "account-id-" + music.accountKey();
    host.setPreference(firstPrefKey, "cached-user");
    if (host.preference(firstPrefKey) != "cached-user") {
        qCritical() << "Failed to persist first provider account preference";
        return false;
    }
    music.uid = "cached-user";
    music.nickname = "缓存账号";
    music.switchProvider(second);
    return music.uid.isEmpty() && music.nickname == QStringLiteral("未登录") && music.provider == second;
}

/** 插件重载后不作废账号代数，正在查看的歌单目录与曲目保持不变。 */
bool checkPluginReloadArchivePreservation(const QString &root, const QJsonObject &content) {
    Host host(root, true);
    auto &registry = ProviderRegistry::instance();
    QJsonArray previous;
    for (const auto &id : registry.ids()) {
        const auto manifest = registry.manifest(id);
        if (!manifest.isEmpty()) {
            previous.append(QJsonObject{{"manifest", manifest}});
        }
    }
    const auto restoreRegistry = qScopeGuard([&] { registry.load(root, previous); });
    const QString id = "reload-test";
    auto manifests = previous;
    QJsonObject manifest{{"id", id}};
    manifest["display"] = QJsonObject{{"name", id}};
    manifest["capabilities"] = QJsonObject{};
    manifests.append(QJsonObject{{"manifest", manifest}});
    registry.load(root, manifests);

    MusicLibrary music(&host, content);
    music.provider = music.api.provider = id;
    music.lists[2] = QJsonArray{
        QJsonObject{{"kind", "playlist"}, {"id", "pl-1"}, {"key", "playlist:pl-1"}, {"title", "歌单A"},
                    {"provider", id}, {"trackCount", 1}},
        QJsonObject{{"kind", "playlist"}, {"id", "pl-2"}, {"key", "playlist:pl-2"}, {"title", "歌单B"},
                    {"provider", id}, {"trackCount", 1}}};
    music.refreshArchive();
    if (!music.directory) {
        qCritical() << "Initial refreshArchive did not open a directory";
        return false;
    }
    music.directory->updateSongs(QJsonArray{song(1)}, {});
    const auto genBefore = music.accountGeneration();
    const auto dirBefore = music.directory;
    const auto keyBefore = music.directory->item["key"].toString();

    music.reloadPluginState();
    music.refreshArchive();
    if (music.accountGeneration() != genBefore) {
        qCritical() << "accountGeneration changed on plugin reload:" << genBefore << "->"
                    << music.accountGeneration();
        return false;
    }
    if (music.directory != dirBefore || !music.directory ||
        music.directory->item["key"].toString() != keyBefore || music.directory->songs.isEmpty()) {
        qCritical() << "Active archive directory or songs lost after plugin reload";
        return false;
    }
    const auto cols = music.archiveColumns();
    const bool hasActive = std::any_of(cols.cbegin(), cols.cend(),
                                       [](const auto &col) { return !col.songs.isEmpty(); });
    if (!hasActive) {
        qCritical() << "Active archive column missing or empty after plugin reload";
        return false;
    }
    return true;
}

/** 登录已失效状态下重载插件，不得抹除失效标记或从缓存恢复旧账号。 */
bool checkPluginReloadExpiredAccount(const QString &root, const QJsonObject &content) {
    Host host(root, false);
    auto &registry = ProviderRegistry::instance();
    QJsonArray previous;
    for (const auto &id : registry.ids()) {
        const auto manifest = registry.manifest(id);
        if (!manifest.isEmpty()) {
            previous.append(QJsonObject{{"manifest", manifest}});
        }
    }
    const auto restoreRegistry = qScopeGuard([&] { registry.load(root, previous); });
    const QString id = "reload-expired-test";
    auto manifests = previous;
    QJsonObject manifest{{"id", id}};
    manifest["display"] = QJsonObject{{"name", id}};
    manifest["capabilities"] = QJsonObject{};
    manifests.append(QJsonObject{{"manifest", manifest}});
    registry.load(root, manifests);

    MusicLibrary music(&host, content);
    music.provider = music.api.provider = id;
    const QString prefKey = "account-id-" + music.accountKey();
    host.setPreference(prefKey, "stale-user");
    if (host.preference(prefKey) != "stale-user") {
        qCritical() << "Failed to persist test account preference";
        return false;
    }
    music.accountExpired = true;
    music.uid.clear();
    music.nickname = QStringLiteral("登录已失效");
    music.reloadPluginState();
    if (!music.accountExpired || !music.uid.isEmpty() || music.nickname != QStringLiteral("登录已失效")) {
        qCritical() << "Expired account state corrupted on plugin reload:"
                    << "expired=" << music.accountExpired << "uid=" << music.uid
                    << "nickname=" << music.nickname;
        return false;
    }
    return true;
}

/** 插件重载作废在途详情请求时，必须清理条目的加载标记，避免后续归档加载卡死。 */
bool checkPluginReloadClearsInflightArchiveLoad(const QString &root, const QJsonObject &content) {
    Host host(root, true);
    auto &registry = ProviderRegistry::instance();
    QJsonArray previous;
    for (const auto &id : registry.ids()) {
        const auto manifest = registry.manifest(id);
        if (!manifest.isEmpty()) {
            previous.append(QJsonObject{{"manifest", manifest}});
        }
    }
    const auto restoreRegistry = qScopeGuard([&] { registry.load(root, previous); });
    const QString id = "reload-inflight-test";
    auto manifests = previous;
    QJsonObject manifest{{"id", id}};
    manifest["display"] = QJsonObject{{"name", id}};
    manifest["capabilities"] = QJsonObject{};
    manifests.append(QJsonObject{{"manifest", manifest}});
    registry.load(root, manifests);

    MusicLibrary music(&host, content);
    music.provider = music.api.provider = id;
    music.frame["mode"] = "archive";
    music.lists[2] = QJsonArray{QJsonObject{{"kind", "playlist"}, {"id", "pl-1"}, {"key", "playlist:pl-1"},
                                            {"title", "歌单A"}, {"provider", id}, {"trackCount", 1}}};
    music.refreshArchive();
    const auto beforeCols = music.archiveColumns();
    const bool anyLoadingBefore = std::any_of(beforeCols.cbegin(), beforeCols.cend(),
                                              [](const auto &col) { return col.loading; });
    if (!anyLoadingBefore) {
        qCritical() << "Expected an in-flight archive load before plugin reload";
        return false;
    }
    music.reloadPluginState();
    const auto afterCols = music.archiveColumns();
    const bool anyLoadingAfter = std::any_of(afterCols.cbegin(), afterCols.cend(),
                                             [](const auto &col) { return col.loading; });
    if (anyLoadingAfter || music.directoryLoading) {
        qCritical() << "Stale archive loading state remained after plugin reload:"
                    << "anyLoadingAfter=" << anyLoadingAfter
                    << "directoryLoading=" << music.directoryLoading;
        return false;
    }
    return true;
}

/** 插件重载后，账号代数不变但来源代数递增，账号资料与能力查询的在途守卫必须失效。 */
bool checkPluginReloadAccountRequests(const QString &root, const QJsonObject &content) {
    Host host(root, true);
    auto &registry = ProviderRegistry::instance();
    QJsonArray previous;
    for (const auto &id : registry.ids()) {
        const auto manifest = registry.manifest(id);
        if (!manifest.isEmpty()) {
            previous.append(QJsonObject{{"manifest", manifest}});
        }
    }
    const auto restoreRegistry = qScopeGuard([&] { registry.load(root, previous); });
    const QString id = "reload-account-guard-test";
    auto manifests = previous;
    QJsonObject manifest{{"id", id}};
    manifest["display"] = QJsonObject{{"name", id}};
    manifest["capabilities"] = QJsonObject{};
    manifests.append(QJsonObject{{"manifest", manifest}});
    registry.load(root, manifests);

    MusicLibrary music(&host, content);
    music.provider = music.api.provider = id;
    const auto accountGen = music.accountGeneration();
    const auto sourceGen = music.sourceGeneration();
    const auto guard = music.validAccountSource(accountGen);
    if (!guard()) {
        qCritical() << "Expected validAccountSource guard to be active before reload";
        return false;
    }
    music.reloadPluginState();
    if (music.accountGeneration() != accountGen || music.sourceGeneration() != sourceGen + 1 || guard()) {
        qCritical() << "Account source guard did not invalidate on plugin reload:"
                    << "accountGen=" << music.accountGeneration() << "sourceGen=" << music.sourceGeneration()
                    << "guard=" << guard();
        return false;
    }
    return true;
}

/** 顶层歌单被移除时应退回总览并提示；嵌套子目录不应被误删。 */
bool checkArchiveRemovedWhileOpen(const QString &root, const QJsonObject &content) {
    Host host(root, true);
    auto &registry = ProviderRegistry::instance();
    QJsonArray previous;
    for (const auto &id : registry.ids()) {
        const auto manifest = registry.manifest(id);
        if (!manifest.isEmpty()) {
            previous.append(QJsonObject{{"manifest", manifest}});
        }
    }
    const auto restoreRegistry = qScopeGuard([&] { registry.load(root, previous); });
    const QString id = "reload-remove-test";
    auto manifests = previous;
    QJsonObject manifest{{"id", id}};
    manifest["display"] = QJsonObject{{"name", id}};
    manifest["capabilities"] = QJsonObject{};
    manifests.append(QJsonObject{{"manifest", manifest}});
    registry.load(root, manifests);

    // 场景 A：正在浏览顶层歌单时歌单被移除，应重置 directory 并设置提示文案。
    {
        MusicLibrary music(&host, content);
        music.provider = music.api.provider = id;
        music.lists[2] = QJsonArray{QJsonObject{{"kind", "playlist"}, {"id", "pl-1"}, {"key", "playlist:pl-1"},
                                                {"title", "歌单A"}, {"provider", id}, {"trackCount", 1}}};
        music.refreshArchive();
        if (!music.directory || music.directory->parent != nullptr) {
            qCritical() << "Expected top-level archive directory";
            return false;
        }
        music.lists[2] = {};
        music.refreshArchive();
        if (music.directory != nullptr || music.status != QStringLiteral("歌单已被插件移除，已返回总览")) {
            qCritical() << "Top-level removal did not reset directory or status:"
                        << "dir=" << bool(music.directory) << "status=" << music.status;
            return false;
        }
    }
    // 场景 B：正在浏览嵌套子目录（parent != nullptr）时，不应被误判为顶层歌单移除并强行清空。
    {
        MusicLibrary music(&host, content);
        music.provider = music.api.provider = id;
        music.lists[2] = QJsonArray{QJsonObject{{"kind", "playlist"}, {"id", "pl-1"}, {"key", "playlist:pl-1"},
                                                {"title", "歌单A"}, {"provider", id}, {"trackCount", 1}}};
        music.refreshArchive();
        auto nested = std::make_shared<MusicDirectory>();
        nested->parent = music.directory;
        music.directory = nested;
        music.lists[2] = {};
        music.refreshArchive();
        if (music.directory != nested) {
            qCritical() << "Nested directory was unexpectedly cleared when archive column was removed";
            return false;
        }
    }
    return true;
}

bool checkSongOverviewExtras(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    if (!PlatformFeatures::PagedSongDetail) {
        return true;
    }
    Host host(root, true);
    auto &registry = ProviderRegistry::instance();
    QJsonArray previous;
    for (const auto &id : registry.ids()) {
        const auto manifest = registry.manifest(id);
        if (!manifest.isEmpty()) {
            previous.append(QJsonObject{{"manifest", manifest}});
        }
    }
    const auto restoreRegistry = qScopeGuard([&] { registry.load(root, previous); });
    const QString provider = "song-overview-fixture";
    auto manifests = previous;
    manifests.append(QJsonObject{{"manifest", QJsonObject{{"id", provider},
        {"display", QJsonObject{{"name", "Overview fixture"}}},
        {"capabilities", QJsonObject{{"mv", true}, {"mutations", QJsonObject{{"likeSong", true}}}}},
        {"operations", QJsonObject{{"mv", true}, {"mvVersions", true}, {"comments", true}}}}}});
    registry.load(root, manifests);
    MusicLibrary music(&host, content);
    music.provider = music.api.provider = provider;
    music.current = MusicData::item("song", "100", "Sea Breeze", "示例歌手", provider);
    music.current["translatedTitle"] = "海风";
    music.current["wiki"] = "曲风：摇滚\n影视节目：示例动画\n来源：音乐百科";
    const auto poster = QUrl::fromLocalFile(root + "/song-overview-mv-fixture.png").toString();
    QImage art(320, 180, QImage::Format_RGB32);
    art.fill(QColor("#476374"));
    host.fixtureImage(poster, art);
    QString resolvedVideo;
    QString commentSort;
    int versionsCalls = 0;
    int commentsCalls = 0;
    int albumCalls = 0;
    const auto reply = [](const QJsonValue &value) {
        return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", value}}}};
    };
    host.fixture = [&](QString route, QJsonObject parameters) {
        const auto args = parameters["args"].toArray();
        if (route.endsWith("/mvVersions")) {
            ++versionsCalls;
            const auto id = args.at(0).toObject()["id"].toString();
            const QJsonArray candidates = id == "100" || id == "104"
                ? QJsonArray{QJsonObject{{"id", "123"}}, QJsonObject{{"id", "456"}}} : QJsonArray{};
            return reply(QJsonObject{{"versions", candidates}});
        }
        if (route.endsWith("/mv")) {
            resolvedVideo = args.at(0).toObject()["videoID"].toString();
            return reply(QJsonObject{{"id", resolvedVideo}, {"cover", poster}});
        }
        if (route.endsWith("/detail") && args.at(0).toObject()["kind"] == "album") {
            ++albumCalls;
            const auto related = MusicData::item("song", "201", "同专辑的另一首歌", "示例歌手", provider);
            return reply(QJsonArray{args.at(0), QJsonArray{related}, QJsonArray{"201"}});
        }
        if (route.endsWith("/comments")) {
            ++commentsCalls;
            commentSort = args.at(2).toString();
            if (args.at(1) == "101" && commentSort == "new") {
                return reply(QJsonObject{
                    {"comments", QJsonArray{QJsonObject{{"id", "353"}, {"content", "最新评论正文"}}}}});
            }
            const QJsonArray comments =
                args.at(1) == "101"
                    ? QJsonArray{QJsonObject{{"id", "350"}, {"content", QStringLiteral("过长的评论").repeated(180)},
                                             {"likedCount", 999}},
                                 QJsonObject{{"id", "351"}, {"content", "先返回的评论"}, {"likedCount", 1}},
                                 QJsonObject{
                                     {"id", "352"}, {"content", "点赞最多的评论"}, {"likedCount", 50}}}
                    : args.at(1) == "100"
                          ? QJsonArray{QJsonObject{{"id", "352"}, {"content", "MV 下方的热门评论"}}}
                          : QJsonArray{};
            return reply(QJsonObject{{"comments", comments}});
        }
        return reply({});
    };
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    const QJsonObject frame{{"mode", "detail"}, {"detail", 1}};
    const auto draw = [&] { hud.draw(frame, 1920, 50); };
    const auto wait = [&](auto ready) {
        QElapsedTimer elapsed;
        elapsed.start();
        while (!ready() && elapsed.elapsed() < 3500) {
            QCoreApplication::processEvents();
            draw();
            QThread::msleep(1);
        }
        return ready();
    };
    draw();
    const auto fullWidth = hud.m_songTextViewport.width();
    if (!hasHudText(hud, "Sea Breeze（海风）") || !hasHudText(hud, "音乐百科") ||
        !hasHudText(hud, "相关节目：示例动画") ||
        hasHudText(hud, "来源：音乐百科") || hasAction(hud.hits, "song-overview:mv") ||
        !wait([&] { return hasAction(hud.hits, "song-overview:mv") && hasHudText(hud, "MV 下方的热门评论"); }) ||
        hud.m_songTextViewport.width() >= fullWidth || resolvedVideo != "123" || albumCalls != 0) {
        qCritical() << "Song overview has the wrong wiki labels, MV priority or comments layout";
        return false;
    }
    const auto mv = getHit(hud.hits, "song-overview:mv");
    const auto hot = getHit(hud.hits, "song-overview:comments");
    if (mv["x"].toDouble() >= hud.m_songTextViewport.x() || hot["width"].toDouble() != fullWidth ||
        hot["y"].toDouble() < mv["y"].toDouble() + mv["height"].toDouble()) {
        qCritical() << "MV must appear to the left of the wiki and above the full-width comment";
        return false;
    }
    QString openedID;
    QString openedTrack;
    QObject::connect(&hud, &NativeHud::songMvRequested, &hud, [&](const QJsonObject &track, const QString &id) {
        openedID = id;
        openedTrack = track["id"].toString();
    });
    hud.action("song-overview:mv");
    if (openedID != "123" || openedTrack != "100" || !music.player.current.isEmpty()) {
        qCritical() << "The overview poster did not request the viewed song's MV";
        return false;
    }

    music.current["id"] = "101";
    music.current["title"] = "Sea Breeze（海风）";
    music.current["albumID"] = "42";
    draw();
    if (!hasHudText(hud, "Sea Breeze（海风）") || hasAction(hud.hits, "song-overview:mv") ||
        !wait([&] { return hasHudText(hud, "点赞最多的评论") && hasHudText(hud, "同专辑的另一首歌"); }) ||
        commentSort != "hot" || hasHudText(hud, "过长的评论") || hasHudText(hud, "先返回的评论") ||
        albumCalls != 1 || hud.m_songTextViewport.width() >= fullWidth) {
        qCritical() << "Song overview did not show album tracks and the hottest comment that fits";
        return false;
    }
    // 独立的离线来源提供全部三个标签，切换设计系统不能重新请求歌曲资料。
    const auto railWidth = hud.detailBounds(1920).width();
    if (!qFuzzyCompare(getHit(hud.hits, "tab:overview")["width"].toDouble(), railWidth * 3. / 7.) ||
        !qFuzzyCompare(getHit(hud.hits, "tab:comments")["width"].toDouble(), railWidth * 2. / 7.)) {
        qCritical() << "Rhine three-tab proportions changed";
        return false;
    }
    auto glass = frame;
    glass["glassCase"] = true;
    hud.draw(glass, 1920, 50);
    const auto overview = getHit(hud.hits, "tab:overview");
    const auto comments = getHit(hud.hits, "tab:comments");
    const auto album = getHit(hud.hits, "tab:history");
    if (overview.isEmpty() || comments.isEmpty() || album.isEmpty() ||
        overview["width"] != comments["width"] || album["width"] != comments["width"] ||
        !qFuzzyCompare(overview["x"].toDouble() + overview["width"].toDouble(), comments["x"].toDouble()) ||
        !qFuzzyCompare(comments["x"].toDouble() + comments["width"].toDouble(), album["x"].toDouble()) ||
        !hasAction(hud.hits, "music:like") || !hasAction(hud.hits, "music:add-to-playlist") ||
        !hasHudText(hud, "点赞最多的评论") || albumCalls != 1 || versionsCalls != 2 || commentsCalls != 2) {
        qCritical() << "Glass tabs, provider actions or shared overview state changed";
        return false;
    }
    music.current["id"] = "102";
    music.current["title"] = "示例歌曲";
    music.current.remove("translatedTitle");
    music.current.remove("albumID");
    music.albumLoaded = false;
    music.tracks = {};
    draw();
    if (!hasHudText(hud, "示例歌曲") || !wait([&] { return commentsCalls == 3; }) || hasHudText(hud, "热门评论 ↗") ||
        hasAction(hud.hits, "song-overview:mv") || hud.m_songTextViewport.width() != fullWidth ||
        versionsCalls != 3) {
        qCritical() << "Song overview did not expand the wiki when no preview was available";
        return false;
    }
    music.current.remove("wiki");
    draw();
    if (!hasHudText(hud, "哎呀，这首歌的相关信息有点少呢。")) {
        qCritical() << "Missing related information did not show the neutral placeholder";
        return false;
    }

    const auto chooseTrack = [&](const QString &id, bool showDetails) {
        auto track = MusicData::item("song", id, "示例歌曲", "示例歌手", provider);
        track["duration"] = 180000;
        track["albumID"] = "42";
        track["cover"] = poster;
        track["wiki"] = "百科资料";
        music.choose(track, false, showDetails);
    };
    const int beforeCancelled = versionsCalls;
    chooseTrack("104", true);
    draw();
    chooseTrack("103", false);
    QCoreApplication::processEvents();
    if (versionsCalls != beforeCancelled) {
        qCritical() << "Leaving a song did not cancel its queued preview request";
        return false;
    }
    chooseTrack("104", true);
    draw();
    if (!wait([&] { return hasAction(hud.hits, "song-overview:mv"); }) ||
        versionsCalls != beforeCancelled + 1) {
        qCritical() << "Returning to a song did not reload its cancelled preview";
        return false;
    }

    chooseTrack("101", true);
    draw();
    if (!wait([&] { return hasHudText(hud, "点赞最多的评论"); })) {
        qCritical() << "The second song did not load its hot comment preview";
        return false;
    }
    const auto toggleLike = getHit(hud.hits, "music:like");
    const auto right = hud.detailBounds(1920).right() - 24;
    if (hasAction(hud.hits, "song-detail:close") || hasHudText(hud, "×") ||
        !qFuzzyCompare(toggleLike["x"].toDouble() + toggleLike["width"].toDouble(), right)) {
        qCritical() << "Song overview must place its favorite control at the right edge";
        return false;
    }
    hud.action("tab:history");
    draw();
    if (hasAction(hud.hits, "song-detail:close") || hasHudText(hud, "×")) {
        qCritical() << "Album tab must not show a close control";
        return false;
    }
    hud.action("tab:overview");
    hud.action("tab:comments");
    if (!wait([&] { return music.comments.status == "ready"; })) {
        return false;
    }
    if (hasAction(hud.hits, "song-detail:close") || hasAction(hud.hits, "comments:close") ||
        hasHudText(hud, "×")) {
        qCritical() << "Comments tab must not show a close control";
        return false;
    }
    hud.action("comments:sort:new");
    if (!wait([&] { return music.comments.status == "ready"; }) ||
        music.comments.items.value(0).value("content") != "最新评论正文") {
        qCritical() << "The latest comment fixture did not load";
        return false;
    }
    hud.action("tab:overview");
    draw();
    hud.action("tab:comments");
    if (music.comments.sort != "new") {
        qCritical() << "Reopening the regular comments tab should remember the latest sort";
        return false;
    }
    hud.action("tab:overview");
    draw();
    const auto hotPreview = std::find_if(hud.hits.cbegin(), hud.hits.cend(), [](const QJsonValue &entry) {
        return entry.toObject().value("label") == "查看热门评论";
    });
    if (hotPreview == hud.hits.cend()) {
        qCritical() << "The hot comments preview is missing";
        return false;
    }
    hud.action(hotPreview->toObject().value("action").toString());
    if (!wait([&] { return music.comments.status == "ready"; }) || !hud.commentsMode ||
        music.comments.sort != "hot" || !music.comments.hotExcerpt(music.current).startsWith("过长的评论")) {
        qCritical() << "The hot comments preview did not open the hot comments list";
        return false;
    }
    music.directory = std::make_shared<MusicDirectory>();
    music.directory->item = MusicData::item("playlist", "85", "原歌单", {}, provider);
    music.directory->songs.append(music.current);
    const auto originalTrack = music.current["id"];
    QString escapeMode;
    QObject::connect(&music, &MusicLibrary::modeRequested, &hud, [&](const QString &mode) {
        escapeMode = mode;
    });
    for (const auto &tabRoute : {"tab:comments", "tab:history", "tab:overview"}) {
        hud.action(tabRoute);
        draw();
        escapeMode.clear();
        hud.key("Escape", false);
        if (escapeMode != "archive" || hud.commentsMode || music.directoryInfo ||
            music.current["id"] != originalTrack) {
            qCritical() << "Escape must return from each song tab to the library" << tabRoute;
            return false;
        }
    }
    return true;
}

/** 同专辑曲目滚动条：抓滑块不跳、拖到底请求下一页、点空白不命中隐藏行（#120 反馈）。 */
bool checkAlbumScrollRail(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    MusicLibrary music(&host, content);
    music.provider = hudTestProvider();
    music.api.provider = hudTestProvider();
    music.uid = "42";
    music.current = song(5);
    QJsonArray albumTracks;
    for (int index = 5; index <= 15; ++index) {
        albumTracks.append(song(index));
    }
    music.tracks = albumTracks;
    QJsonArray remainingIds;
    for (int index = 16; index <= 41; ++index) {
        remainingIds.append(QString::number(index));
    }
    music.trackIDs = remainingIds;
    music.trackCursor = 0;
    HudSceneActions scene;
    scene.mode = [](QString) {};
    scene.pointer = [](QString, double, double, double) {};
    NativeHud hud(&host, &glyphs, &music, scene);
    hud.tab = "history";
    hud.dark = true;
    const QJsonObject frame{{"mode", "detail"}, {"detail", 1}};
    hud.draw(frame, 1920, 50);
    const auto thumb = hud.albumScrollThumb();
    if (hud.albumScrollRail().isEmpty() || thumb.isEmpty()) {
        qCritical() << "Album track list is missing its scroll rail";
        return false;
    }
    // 新旧专辑详情的可视行数不同，第一行完全不可见的曲目都不能命中。
    const auto firstHidden = PlatformFeatures::PagedSongDetail
                                 ? int(std::ceil(hud.m_songTrackViewport.height() / NativeHud::SongAlbumTrackRowHeight))
                                 : 5;
    if (!getHit(hud.hits, "music:album-track:" + QString::number(firstHidden)).isEmpty()) {
        qCritical() << "Album track list left a hit area outside the viewport" << firstHidden;
        return false;
    }
    // 按下滑块本身不应改变滚动位置；移动后才跟随。
    hud.scrollAlbumRailTo(thumb.top());
    if (hud.albumScrollOffset() > .01) {
        qCritical() << "Grabbing the album scroll thumb jumped the list";
        return false;
    }
    hud.scrollAlbumRailTo(thumb.top() + 8);
    const double moved = hud.albumScrollOffset();
    if (moved <= .01) {
        qCritical() << "Dragging the album scroll thumb did not move the list";
        return false;
    }
    // 拖到已载入曲目末尾要和滚轮一样请求下一页，而不是停在原地。
    hud.scrollAlbumRailTo(hud.albumScrollRail().bottom() + 200);
    hud.draw(frame, 1920, 50.2);
    if (!music.trackLoad) {
        qCritical() << "Reaching the end of the album track list did not request the next page";
        return false;
    }
    return true;
}

/** 200% 禁用画质选项，恢复默认也要清除被覆盖的 AA 请求。 */
bool checkSupersamplingSettings(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    const QList<QPair<const char *, QByteArray>> environment{
        {"RHINE_RENDER_SCALE", qgetenv("RHINE_RENDER_SCALE")},
        {"RHINE_SUPERSAMPLE", qgetenv("RHINE_SUPERSAMPLE")},
        {"RHINE_AA_MODE", qgetenv("RHINE_AA_MODE")},
        {"RHINE_FG", qgetenv("RHINE_FG")},
    };
    const auto restore = qScopeGuard([&environment] {
        for (const auto &[name, value] : environment) {
            if (value.isNull()) {
                qunsetenv(name);
            } else {
                qputenv(name, value);
            }
        }
    });
    qputenv("RHINE_RENDER_SCALE", "200");
    qputenv("RHINE_SUPERSAMPLE", "1");
#ifdef Q_OS_DARWIN
    qputenv("RHINE_AA_MODE", "metalfx");
#else
    qputenv("RHINE_AA_MODE", "fsr");
#endif
    qputenv("RHINE_FG", "on");

    const SettingsSchema::SettingsContext context;
    const auto *scale = SettingsSchema::find("render-scale");
    const auto *aa = SettingsSchema::find("aa-mode");
    const auto *fg = SettingsSchema::find("fg");
    if (!scale || !aa || !fg || SettingsSchema::read(*scale, context).integer != 200 ||
        SettingsSchema::enabled(*aa, context) || SettingsSchema::enabled(*fg, context)) {
        qCritical() << "200% must disable the AA and frame generation controls";
        return false;
    }

    // 旧配置带有 2× 因子时，恢复默认倍率后依然处于超采样。
    qputenv("RHINE_SUPERSAMPLE", "2");
    MusicLibrary music(&host, content);
    NativeHud hud(&host, &glyphs, &music, {});
    if (hud.archiveMaskStrength != 0) {
        qCritical() << "Right mask must start disabled without a saved preference";
        return false;
    }
    hud.archiveMaskStrength = 50;
    const bool wasOffline = host.offline;
    host.offline = false;
    const auto restoreOffline = qScopeGuard([&host, wasOffline] { host.offline = wasOffline; });
#if defined(Q_OS_IOS)
    hud.action("setting:case-appearance:classic");
#endif
    hud.action("setting:theme:light");
    hud.action("setting:case-appearance:glass");
    const auto *themeSetting = SettingsSchema::find("theme");
    SettingsSchema::SettingsContext transparentThemeContext;
    transparentThemeContext.host = &host;
    if (host.preference("case-appearance") != "glass" || hud.themeMode != "dark" || !hud.dark ||
        host.preference("theme") != "dark" || !themeSetting ||
        SettingsSchema::enabled(*themeSetting, transparentThemeContext)) {
        qCritical() << "切换到透明主题后必须自动切到深色并锁死界面配色";
        return false;
    }
    hud.action("setting:theme:light");
    hud.action("theme");
    if (hud.themeMode != "dark" || !hud.dark || host.preference("theme") != "dark") {
        qCritical() << "透明主题锁死期间不得允许切换界面配色";
        return false;
    }
    host.setPreference("debug-mode", "on");
#if RHINE_DSP
    hud.action("setting:dsp-eq:custom");
    hud.action("setting:dsp-band-32:6");
    hud.action("setting:dsp-band-16000:-4");
    if (host.preference("dsp-eq") != "custom" || host.preference("dsp-band-32") != "6" ||
        host.preference("dsp-band-16000") != "-4") {
        qCritical() << "自定义均衡器必须保存低频和高频增益";
        return false;
    }
#endif
    hud.action("settings:restore-defaults");
#if RHINE_DSP
    if (host.preference("dsp-eq") != "off" || host.preference("dsp-band-32") != "0" ||
        host.preference("dsp-band-16000") != "0") {
        qCritical() << "恢复默认设置后必须清空自定义均衡器";
        return false;
    }
#endif
#if defined(Q_OS_IOS)
    if (host.preference("case-appearance") != "glass" ||
        SettingsSchema::enabled(*themeSetting, transparentThemeContext) || hud.themeMode != "dark") {
        qCritical() << "iOS 恢复默认设置后必须保持透明主题并锁定深色界面配色";
        return false;
    }
#else
    if (host.preference("case-appearance") != "classic" ||
        !SettingsSchema::enabled(*themeSetting, transparentThemeContext) || hud.themeMode != "system") {
        qCritical() << "恢复默认设置后必须切回莱茵主题并解锁界面配色";
        return false;
    }
#endif
    const bool debugModeDisabled = host.preference("debug-mode") == "off";
    if (hud.archiveMaskStrength != 0) {
        qCritical() << "Restoring defaults must disable the right mask";
        return false;
    }
    if (!debugModeDisabled) {
        qCritical() << "Restoring defaults must disable debug mode";
        return false;
    }
#if RHINE_SENTRY
    const auto *debugSetting = SettingsSchema::find("debug-mode");
    SettingsSchema::SettingsContext debugContext;
    debugContext.host = &host;
    const bool debugModeEnabled = debugSetting && SettingsSchema::enabled(*debugSetting, debugContext);
    if (!debugModeEnabled) {
        host.setPreference("debug-mode", "on");
        hud.action("debug-mode");
        if (host.preference("debug-mode") != "off") {
            qCritical() << "Enabled telemetry must force debug mode off";
            return false;
        }
    } else {
        host.setPreference("debug-mode", "off");
        hud.action("debug-mode");
        if (host.preference("debug-mode") != "on") {
            qCritical() << "Disabled telemetry must leave debug mode editable";
            return false;
        }
        host.setPreference("debug-mode", "off");
    }
#endif
    return qEnvironmentVariable("RHINE_RENDER_SCALE") == SettingsSchema::resolvedDefault(*scale, context) &&
           qgetenv("RHINE_AA_MODE") == "off";
}
}

namespace {
bool checkPlayButtonStyles(Glyphs &glyphs) {
    for (const bool boxed : {false, true}) {
        PlayerBar::State state;
        state.boxedPlayButton = boxed;
        const auto draw = [&glyphs, &state](double morph) {
            state.playMorph = morph;
            QJsonArray commands;
            PlayerBar::appendPlayButton(commands, state, {24, 24}, 46, {0, 0, 0, 1}, {1, 1, 1, 1});
            QImage image(48, 48, QImage::Format_ARGB32_Premultiplied);
            image.fill(Qt::transparent);
            QPainter painter(&image);
            glyphs.commands(painter, commands, [](QString) { return QImage(); });
            painter.end();
            return image;
        };
        const auto play = draw(0);
        const auto transition = draw(0.5);
        const auto pause = draw(1);
        if ((play.pixelColor(3, 3).alpha() == 255) != boxed || play == pause || transition == play ||
            transition == pause) {
            qCritical() << "Play button style, endpoints or in-between frame regressed" << boxed;
            return false;
        }
    }
    return true;
}

/** 验证同一展示组件在嵌入与浮窗组合下的交互边界，不复制绘制实现。 */
// ===== issue #149 播放條控件排布（第二段）=====
namespace {
struct PlayerBarBox {
    QString action;
    QRectF rect;
};
QRectF hudHitRect(const QJsonObject &hit) {
    return {hit["x"].toDouble(), hit["y"].toDouble(), hit["width"].toDouble(), hit["height"].toDouble()};
}
QRectF playerBarTextRect(Glyphs &glyphs, const QJsonArray &command) {
    const auto size = command.at(4).toDouble();
    const auto weight = command.at(5).toString();
    const auto width = glyphs.width(command.at(1).toString(), size, weight);
    return {command.at(2).toDouble(), command.at(3).toDouble(), width, size};
}
double playerBarOverlap(const QRectF &a, const QRectF &b) {
    const auto intersection = a.intersected(b);
    if (intersection.isEmpty()) {
        return 0.;
    }
    return intersection.width() * intersection.height();
}
} // namespace

bool checkPlayerBarControlLayout(Glyphs &glyphs) {
    PlayerBar::State state;
    state.title = "Control's Wishes / 很长的歌曲标题用于验证文本裁切边界";
    state.artist = "塞壬唱片-MSR";
    state.album = "孤星";
    state.hasTrack = true;
    state.canLike = true;
    state.likeKnown = true;
    state.musicVideo = true;
    state.seekable = true;
    state.applicationVolume = true;
    state.volume = .72;
    state.mode = "one";
    state.durationMs = 195000;
    state.positionMs = 0;

    const auto transport = QStringList{"player:prev", "player:toggle", "player:next"};
    const auto companions = QStringList{"player:mv", "player:sleep-timer"};
    const auto widthList = QVector<double>{1122.3, 1238., 1344., 1492., 1920.};

    const auto evaluate = [&](bool glass, double width, bool verbose) -> QPair<bool, QString> {
        const QRectF row(0., 1080. - PlayerBar::RowHeight, width, PlayerBar::RowHeight);
        const auto drawing =
            glass ? PlayerBar::renderGlassControls(state, row, true, glyphs, 10., {}, {}, {})
                  : PlayerBar::render(state, row, true, glyphs);
        QVector<PlayerBarBox> transportBoxes;
        QVector<PlayerBarBox> companionBoxes;
        QVector<PlayerBarBox> lyricBoxes;
        bool lyricsButton = false;
        for (const auto &value : drawing.hits) {
            const auto hit = value.toObject();
            const auto action = hit["action"].toString();
            const auto rect = hudHitRect(hit);
            if (transport.contains(action)) {
                transportBoxes.append({action, rect});
            } else if (companions.contains(action)) {
                companionBoxes.append({action, rect});
            } else if (action == "player:lyrics") {
                lyricBoxes.append({action, rect});
                // 曲名資訊區的歌詞熱區寬度遠大於按鈕，48x48 才是「词」按鈕。
                if (std::abs(rect.width() - 48.) < .01 && std::abs(rect.height() - 48.) < .01) {
                    lyricsButton = true;
                }
            }
        }
        bool mv = false;
        bool sleep = false;
        for (const auto &box : companionBoxes) {
            mv = mv || box.action == "player:mv";
            sleep = sleep || box.action == "player:sleep-timer";
        }
        QStringList failures;
        // A1：中央播放鍵命中區不得與右側附加控件或任一個歌詞熱區相交。
        for (const auto &left : transportBoxes) {
            for (const auto &right : companionBoxes + lyricBoxes) {
                if (playerBarOverlap(left.rect, right.rect) > .5) {
                    failures.append(QString("%1×%2").arg(left.action, right.action));
                }
            }
        }
        // A2：右側附加控件彼此（含歌詞按鈕）不得相交。
        QVector<PlayerBarBox> rightSide = companionBoxes;
        if (lyricsButton) {
            for (const auto &box : lyricBoxes) {
                if (std::abs(box.rect.width() - 48.) < .01) {
                    rightSide.append(box);
                }
            }
        }
        for (int i = 0; i < rightSide.size(); ++i) {
            for (int j = i + 1; j < rightSide.size(); ++j) {
                if (playerBarOverlap(rightSide.at(i).rect, rightSide.at(j).rect) > .5) {
                    failures.append(QString("%1×%2").arg(rightSide.at(i).action, rightSide.at(j).action));
                }
            }
        }
        // A3：检查真实图标轮廓，避免文字替换后重叠检查失效。
        QRectF mvIcon, lyricIcon, clockUnion;
        QPointF origin;
        for (const auto &value : drawing.commands) {
            const auto command = value.toArray();
            if (command.first() == "translate") {
                origin = {command.at(1).toDouble(), command.at(2).toDouble()};
            } else if (command.first() == "fill-path") {
                const auto path = command.at(1).toString();
                if (path == PlayerIcons::musicTv || path == PlayerIcons::quote) {
                    auto &bounds = path == PlayerIcons::musicTv ? mvIcon : lyricIcon;
                    bounds = glyphs.path(path).boundingRect().translated(origin);
                }
            } else if (command.first() == "text" && QRegularExpression(QStringLiteral("^\\d+:\\d\\d$"))
                                                        .match(command.at(1).toString())
                                                        .hasMatch()) {
                clockUnion = clockUnion.united(playerBarTextRect(glyphs, command));
            }
        }
        if (mv != !mvIcon.isEmpty() || lyricsButton != !lyricIcon.isEmpty()) {
            failures.append("图标与点击区域不一致");
        }
        const auto clockWidth = 50. + 22. * (glyphs.textScale() - 1.);
        const auto transportRight = glass ? row.center().x() + 89. : row.center().x() + 110. + clockWidth;
        for (const auto &bounds : {mvIcon, lyricIcon}) {
            if (!bounds.isEmpty() &&
                (bounds.left() < transportRight + 11.5 || bounds.intersects(clockUnion))) {
                failures.append("图标与播放控件重叠");
            }
        }
        // A4：可見性門檻（非透明 mv=true）：>=1492 三者必須都在，1122.3 三者必須都不在。
        QRectF infoLyricsRect;
        for (const auto &box : lyricBoxes) {
            if (box.rect.width() > 48.5 && infoLyricsRect.isNull()) {
                infoLyricsRect = box.rect;
            }
        }
        const auto infoLyrics = !infoLyricsRect.isNull();
        QStringList expectFailures;
        if (width >= 1492. - .01) {
            if (!mv) {
                expectFailures.append(QStringLiteral("缺MV"));
            }
            if (!sleep) {
                expectFailures.append(QStringLiteral("缺睡眠定時"));
            }
            if (!lyricsButton) {
                expectFailures.append(QStringLiteral("缺歌詞按鈕"));
            }
        }
        const auto narrowLimit = glass ? 1074. : 1238.;
        if (width < narrowLimit - .5 && (mv || lyricsButton || sleep)) {
            expectFailures.append(QStringLiteral("窄寬度仍畫右側控件"));
        }
        if (!infoLyrics) {
            expectFailures.append(QStringLiteral("曲名資訊區歌詞熱區消失"));
        }
        failures += expectFailures;
        if (verbose || !failures.isEmpty()) {
            qInfo().noquote() << "[playerbar-geometry] glass=" << (glass ? 1 : 0) << "w=" << width
                              << "mv=" << (mv ? 1 : 0) << "sleep=" << (sleep ? 1 : 0)
                              << "lyricBtn=" << (lyricsButton ? 1 : 0)
                              << "infoLyrics=" << (infoLyrics ? 1 : 0)
                              << "mvIconW=" << QString::number(mvIcon.width(), 'f', 2)
                              << "lyricsIconW=" << QString::number(lyricIcon.width(), 'f', 2)
                              << "transportRight=" << QString::number(transportRight, 'f', 2)
                              << "infoLyricsRect=[" << QString::number(infoLyricsRect.left(), 'f', 1) << ","
                              << QString::number(infoLyricsRect.width(), 'f', 1)
                              << "] overlaps=" << failures.size() << (failures.isEmpty() ? "PASS" : "FAIL")
                              << (failures.isEmpty() ? QString() : failures.join(QLatin1Char(',')));
        }
        return {failures.isEmpty(), failures.join(QLatin1Char(','))};
    };

    bool ok = true;
    for (const bool glass : {false, true}) {
        for (const auto width : widthList) {
            const auto result = evaluate(glass, width, true);
            if (!result.first) {
                qCritical() << "Player bar accessory overlaps at" << width << (glass ? "glass" : "embedded")
                            << result.second;
                ok = false;
            }
        }
    }
    // Exercise the actual hover bridge and verify that hidden actions are restored inside it.
    for (bool glass : {false, true}) {
        const QRectF row(0., 984., 1080., PlayerBar::RowHeight);
        const auto render = [&](const PlayerBar::State &snapshot) {
            return glass ? PlayerBar::renderGlassControls(snapshot, row, true, glyphs, 10., {}, {}, {})
                         : PlayerBar::render(snapshot, row, true, glyphs);
        };
        auto snapshot = state;
        const auto closed = render(snapshot);
        if (!closed.overflowTrigger || closed.overflowBounds) {
            return false;
        }
        snapshot.overflowPointer = closed.overflowTrigger->center();
        const auto opened = render(snapshot);
        if (!opened.overflowBounds || opened.overflowCommands.isEmpty()) {
            return false;
        }
        snapshot.overflowWasOpen = true;
        snapshot.overflowPointer = opened.overflowBounds->topLeft() + QPointF(4., 4.);
        const auto inside = render(snapshot);
        QStringList overflowActions;
        for (const auto &value : inside.hits) {
            const auto hit = value.toObject();
            if (hudHitRect(hit).bottom() <= row.top()) {
                overflowActions.append(hit["action"].toString());
            }
        }
        if (overflowActions != QStringList{"player:sleep-timer", "player:lyrics", "player:mv"}) {
            qCritical() << "Incorrect playback overflow actions" << overflowActions;
            return false;
        }
        snapshot.overflowPointer = QPointF(0., 0.);
        if (render(snapshot).overflowBounds) {
            return false;
        }
    }
    // Scan both themes because their transport bounds differ.
    double firstFailure = -1.;
    for (double width = 1024.; width <= 1920. + .01; width += 8.) {
        if (!evaluate(false, width, false).first || !evaluate(true, width, false).first) {
            firstFailure = width;
            break;
        }
    }
    qInfo().noquote() << "[playerbar-geometry] scan 1024..1920 step 8 firstFailure="
                      << (firstFailure < 0. ? QStringLiteral("none") : QString::number(firstFailure));
    if (firstFailure >= 0.) {
        qCritical() << "Player bar accessory overlap reappeared at width" << firstFailure;
        ok = false;
    }
    return ok;
}
// ===== end issue #149 =====

bool hasPlayerIcon(const QJsonArray &commands, const QString &icon) {
    return std::any_of(commands.begin(), commands.end(), [&](const QJsonValue &value) {
        const auto op = value.toArray();
        return op.first() == "fill-path" && op.at(1) == icon;
    });
}

bool checkPlayerBar(Glyphs &glyphs) {
    PlayerBar::State state;
    state.title = "Control's Wishes / 很长的歌曲标题用于验证文本裁切边界";
    state.artist = "塞壬唱片-MSR";
    state.album = "孤星";
    state.hasTrack = true;
    state.canLike = true;
    state.musicVideo = true;
    state.likeKnown = true;
    state.seekable = true;
    state.durationMs = 195000;
    state.positionMs = 102000;
    for (const auto width : {1280.0, 1920.0, 2560.0}) {
        const QRectF row(0, 984, width, PlayerBar::RowHeight);
        const auto drawing = PlayerBar::render(state, row, false, glyphs);
        if (!drawing.seek || !drawing.volume || !drawing.inputBounds.contains(*drawing.seek) ||
            !row.contains(*drawing.volume) || !hasAction(drawing.hits, "player:lyrics") ||
            !hasAction(drawing.hits, "player:open") || !hasAction(drawing.hits, "player:mv")) {
            qCritical() << "Player bar lost seeking, volume, lyrics or queue";
            return false;
        }
        for (const auto &value : drawing.hits) {
            const auto hit = value.toObject();
            const QRectF bounds(hit["x"].toDouble(), hit["y"].toDouble(), hit["width"].toDouble(),
                                hit["height"].toDouble());
            if (!drawing.inputBounds.contains(bounds) || !hit["fixed"].toBool()) {
                qCritical() << "Player bar hit escaped its row";
                return false;
            }
        }
        const auto lyrics = getHit(drawing.hits, "player:lyrics");
        const auto mv = getHit(drawing.hits, "player:mv");
        if (mv["x"].toDouble() + mv["width"].toDouble() / 2 != row.right() - 435) {
            qCritical() << "MV action is missing or no longer centered beside the player controls"
                        << "row:" << row << "hit:" << mv << "expected center:" << row.right() - 435;
            return false;
        }
        const auto toggle = getHit(drawing.hits, "player:toggle");
        const QRectF toggleRect(toggle["x"].toDouble(), toggle["y"].toDouble(), toggle["width"].toDouble(),
                                toggle["height"].toDouble());
        if (drawing.seek->left() != row.left() || drawing.seek->width() != row.width() ||
            drawing.seek->top() >= row.top() || toggleRect.center() != row.center() ||
            lyrics["y"].toDouble() < drawing.seek->bottom()) {
            qCritical() << "Full-width boundary seek or centered player layout regressed";
            return false;
        }
    }
    // 新增操作不能压住歌曲入口，四种模式的命中中心与主播放键一致。
    for (const auto &mode : {QString("off"), QString("all"), QString("one"), QString("shuffle")}) {
        state.mode = mode;
        const auto drawing = PlayerBar::render(state, {0, 984, 1920, PlayerBar::RowHeight}, false, glyphs);
        const auto &modeIcon = mode == "one"       ? PlayerIcons::repeatOne
                               : mode == "all"     ? PlayerIcons::repeat
                               : mode == "shuffle" ? PlayerIcons::shuffle
                                                   : PlayerIcons::sequence;
        if (!hasPlayerIcon(drawing.commands, modeIcon) ||
            !hasPlayerIcon(drawing.commands, PlayerIcons::timer)) {
            return false;
        }
        auto selected = state;
        selected.lyricsActive = mode == "one" || mode == "shuffle";
        selected.musicVideoActive = mode == "all" || mode == "shuffle";
        const QRectF bar(0, 0, 1920, PlayerBar::RowHeight);
        const auto active = PlayerBar::render(selected, bar, true, glyphs);
        if (!hasPlayerIcon(active.commands,
                          selected.lyricsActive ? PlayerIcons::quoteFill : PlayerIcons::quote) ||
            !hasPlayerIcon(active.commands,
                          selected.musicVideoActive ? PlayerIcons::musicTvFill : PlayerIcons::musicTv)) {
            return false;
        }
        const auto folder = qEnvironmentVariable("RHINE_HUD_CAPTURE_DIR");
        if (!folder.isEmpty()) {
            QDir().mkpath(folder);
            QImage image(3840, 192, QImage::Format_ARGB32_Premultiplied);
            image.fill(Qt::transparent);
            QPainter painter(&image);
            painter.scale(2, 2);
            glyphs.commands(painter, active.commands, [](QString) { return QImage(); });
            painter.end();
            image.save(folder + "/player-icons-" + mode + ".png");
        }
        for (const auto &action : {QString("music:like-current"), QString("player:mode")}) {
            const auto hit = getHit(drawing.hits, action);
            if (hit.isEmpty() || hit["y"].toDouble() + hit["height"].toDouble() / 2 != 1032) {
                qCritical() << "Player accessory lost its centered action";
                return false;
            }
        }
        int lyricsTargets = 0;
        for (const auto &value : drawing.hits) {
            lyricsTargets += value.toObject()["action"] == "player:lyrics" ? 1 : 0;
        }
        if (lyricsTargets != 2) {
            qCritical() << "Song and lyric button must share the lyrics action";
            return false;
        }
    }
    // 用实际字形绘制器确认进度竖线跨过交界线，而不是只检查命令坐标。
    const auto drawing = PlayerBar::render(state, {0, 984, 1920, PlayerBar::RowHeight}, false, glyphs);
    QImage image(1920, 1080, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    glyphs.commands(painter, drawing.commands, [](QString) { return QImage(); });
    painter.end();
    const auto markerX = qRound(1920 * state.positionMs / state.durationMs);
    if (image.pixelColor(markerX, 981).alpha() == 0 || image.pixelColor(markerX, 989).alpha() == 0) {
        qCritical() << "Progress marker must remain visible above and below the boundary";
        return false;
    }
    // 缺少 MV 入口时，右侧附加图标应向左等距补位，避免留下空档。
    {
        auto compactIcons = state;
        compactIcons.musicVideo = false;
        const QRectF row(0, 984, 1920, PlayerBar::RowHeight);
        const auto compactDrawing = PlayerBar::render(compactIcons, row, false, glyphs);
        if (hasAction(compactDrawing.hits, "player:mv")) {
            qCritical() << "MV hit must not appear when musicVideo is disabled";
            return false;
        }
        std::optional<double> lyricsCenter;
        for (const auto &value : compactDrawing.hits) {
            const auto hit = value.toObject();
            if (hit["action"].toString() == "player:lyrics" &&
                std::abs(hit["width"].toDouble() - 48.) < .01 &&
                std::abs(hit["height"].toDouble() - 48.) < .01) {
                lyricsCenter = hit["x"].toDouble() + hit["width"].toDouble() / 2.;
            }
        }
        const auto sleep = getHit(compactDrawing.hits, "player:sleep-timer");
        const double sleepCenter = sleep["x"].toDouble() + sleep["width"].toDouble() / 2.;
        const auto modeCenter = hudHitRect(getHit(compactDrawing.hits, "player:mode")).center().x();
        const auto fullTimer = hudHitRect(getHit(drawing.hits, "player:sleep-timer")).center().x();
        if (!lyricsCenter || sleep.isEmpty() || std::abs(modeCenter - *lyricsCenter - 55.) > .01 ||
            std::abs(*lyricsCenter - sleepCenter - 55.) > .01 ||
            std::abs(row.right() - fullTimer - PlayerBar::sleepTimerAnchorOffset(true)) > .01 ||
            std::abs(row.right() - sleepCenter - PlayerBar::sleepTimerAnchorOffset(false)) > .01) {
            qCritical() << "Player bar accessory icons did not compact when MV is disabled"
                        << "lyricsCenter:" << lyricsCenter.value_or(-1.) << "sleepCenter:" << sleepCenter;
            return false;
        }
    }
    state.hasTrack = false;
    state.canLike = false;
    state.seekable = false;
    state.applicationVolume = false;
    const auto empty = PlayerBar::render(state, {0, 0, 1920, PlayerBar::RowHeight}, true, glyphs);
    if (empty.seek || empty.volume || hasAction(empty.hits, "player:lyrics")) {
        qCritical() << "Unavailable player operations remained interactive";
        return false;
    }
    return true;
}

// 现代底栏是默认关闭的外观选项；这里同时锁定默认绘制与新排布的可读性、热区和单行对齐。
bool checkModernPlayerBar(Glyphs &glyphs) {
    PlayerBar::State state;
    state.title = QStringLiteral("晨雾");
    state.artist = QStringLiteral("测试歌手");
    state.album = QStringLiteral("示例专辑");
    state.quality = QStringLiteral("无损");
    state.hasTrack = true;
    state.canLike = true;
    state.likeKnown = true;
    state.musicVideo = true;
    state.seekable = true;
    state.durationMs = 195000;
    state.positionMs = 102000;
    state.volume = .72;
    state.mode = "one";
    state.applicationVolume = true;

    const auto rowFor = [](bool glass) {
        return glass ? QRectF(GlassPlayerBar::EdgeInset, 1080. - GlassPlayerBar::EdgeInset - GlassPlayerBar::RowHeight,
                              1920. - 2. * GlassPlayerBar::EdgeInset, GlassPlayerBar::RowHeight)
                     : QRectF(0., 984., 1920., PlayerBar::RowHeight);
    };
    const auto render = [&](bool glass, const PlayerBar::State &snapshot, const QRectF &row) {
        return glass ? PlayerBar::renderGlassControls(snapshot, row, true, glyphs, 10., {}, {}, {})
                     : PlayerBar::render(snapshot, row, true, glyphs);
    };
    const auto textCommand = [](const PlayerBar::Drawing &drawing, const QString &value) {
        for (const auto &entry : drawing.commands) {
            const auto command = entry.toArray();
            if (command.size() == 8 && command.at(0) == "text" && command.at(1) == value) {
                return command;
            }
        }
        return QJsonArray{};
    };
    const auto hasText = [&](const PlayerBar::Drawing &drawing, const QString &value) {
        return !textCommand(drawing, value).isEmpty();
    };
    const auto hasTextContaining = [&](const PlayerBar::Drawing &drawing, const QString &part) {
        return std::any_of(drawing.commands.cbegin(), drawing.commands.cend(), [&](const QJsonValue &entry) {
            const auto command = entry.toArray();
            return command.size() == 8 && command.at(0) == "text" && command.at(1).toString().contains(part);
        });
    };
    const auto hasEmptyText = [](const PlayerBar::Drawing &drawing) {
        return std::any_of(drawing.commands.cbegin(), drawing.commands.cend(), [](const QJsonValue &entry) {
            const auto command = entry.toArray();
            return command.size() == 8 && command.at(0) == "text" && command.at(1).toString().isEmpty();
        });
    };
    const auto verticallyCentered = [&](const QJsonArray &command, double baseSize, double centerY) {
        if (command.isEmpty()) {
            return false;
        }
        const auto bounds = glyphs.bounds(command.at(1).toString(), baseSize, command.at(5).toString());
        const double visualCenter = command.at(3).toDouble() + bounds["y"].toDouble() +
                                    bounds["height"].toDouble() / 2.;
        return std::abs(visualCenter - centerY) < .05;
    };

    // 关闭时，即使快照带有音质，也必须保持现有文案与绘制；显式 false 与默认值完全一致。
    auto disabled = state;
    disabled.modernBar = false;
    for (const bool glass : {false, true}) {
        const auto row = rowFor(glass);
        const auto byDefault = render(glass, state, row);
        const auto explicitOff = render(glass, disabled, row);
        if (byDefault.commands != explicitOff.commands || byDefault.hits != explicitOff.hits ||
            !hasText(byDefault, QStringLiteral("NOW PLAYING / 当前音轨")) ||
            !hasText(byDefault, QStringLiteral("测试歌手 / 示例专辑")) ||
            !hasText(byDefault, QStringLiteral("OUTPUT / 输出")) || !hasText(byDefault, "队列") ||
            hasText(byDefault, QStringLiteral("无损"))) {
            qCritical() << "默认底栏绘制被现代布局选项改变" << glass;
            return false;
        }
    }

    auto modern = state;
    modern.modernBar = true;
    for (const bool glass : {false, true}) {
        const auto row = rowFor(glass);
        const auto drawing = render(glass, modern, row);
        if (!hasText(drawing, state.title) || !hasText(drawing, state.artist) ||
            !hasText(drawing, state.quality) || hasTextContaining(drawing, "示例专辑") ||
            hasTextContaining(drawing, "NOW PLAYING") || hasTextContaining(drawing, "OUTPUT") ||
            hasTextContaining(drawing, QStringLiteral("队列")) ||
            !hasText(drawing, QStringLiteral("音量")) || !hasText(drawing, "72%") ||
            !hasText(drawing, "01:42") || !hasText(drawing, "03:15") ||
            !hasAction(drawing.hits, "player:open") || !hasAction(drawing.hits, "player:volume-fraction:0") ||
            !hasAction(drawing.hits, "player:lyrics") || !hasAction(drawing.hits, "player:mv")) {
            qCritical() << "现代底栏缺少两行信息、音质徽标、完整时长/功能或仍绘制旧标签" << glass;
            return false;
        }
        const auto title = textCommand(drawing, state.title);
        const auto elapsed = textCommand(drawing, "01:42");
        const auto duration = textCommand(drawing, "03:15");
        const auto titleBounds = glyphs.bounds(state.title, 22., "demibold");
        const double titleCenter = title.isEmpty()
                                       ? 0.
                                       : title.at(3).toDouble() + titleBounds["y"].toDouble() +
                                             titleBounds["height"].toDouble() / 2.;
        if (title.isEmpty() || elapsed.isEmpty() || duration.isEmpty() ||
            std::abs(elapsed.at(2).toDouble() - (row.center().x() - 157.)) > .01 ||
            std::abs(duration.at(2).toDouble() - (row.center().x() + 110.)) > .01 ||
            !verticallyCentered(elapsed, 11., row.center().y()) ||
            !verticallyCentered(duration, 11., row.center().y()) ||
            !verticallyCentered(textCommand(drawing, QStringLiteral("音量")), 14., row.center().y()) ||
            !verticallyCentered(textCommand(drawing, QStringLiteral("无损")), 10.5, titleCenter)) {
            qCritical() << "现代底栏时钟、音量或音质徽标未对齐到对应行的视觉中心" << glass;
            return false;
        }
        // 主操作图标和右侧简化后的输出/队列控件共用底栏中心线。
        const auto centeredActions = QStringList{"player:toggle", "player:volume-fraction:0", "player:open",
                                                  "player:mode", "player:sleep-timer", "player:mv",
                                                  "music:like-current"};
        for (const auto &action : centeredActions) {
            const auto hit = getHit(drawing.hits, action);
            if (!hit.isEmpty() &&
                std::abs(hudHitRect(hit).center().y() - row.center().y()) > .01) {
                qCritical() << "现代底栏图标中心线不一致" << glass << action;
                return false;
            }
        }

        auto noQuality = modern;
        noQuality.quality.clear();
        if (hasText(render(glass, noQuality, row), state.quality)) {
            qCritical() << "现代底栏在音质为空时仍绘制了徽标" << glass;
            return false;
        }
    }

    // 每首歌曲读数较长时，时钟不能压到右侧附加控件；透明底栏也须为此隐藏溢出图标。
    for (const bool glass : {false, true}) {
        for (const double width : {1122.3, 1238., 1344., 1492., 1920., 2560.}) {
            QRectF row = rowFor(glass);
            row.setWidth(glass ? width - 2. * GlassPlayerBar::EdgeInset : width);
            auto snapshot = modern;
            snapshot.title = QStringLiteral("很长的歌曲标题用于验证两行信息能够正常省略");
            snapshot.artist = QStringLiteral("很长的歌手名称用于验证滚动边界和右侧控件间距不会互相覆盖");
            const auto drawing = render(glass, snapshot, row);
            QVector<QRectF> clocks;
            for (const auto &entry : drawing.commands) {
                const auto command = entry.toArray();
                if (command.size() == 8 && command.at(0) == "text" &&
                    QRegularExpression(QStringLiteral("^\\d+:\\d\\d$")).match(command.at(1).toString()).hasMatch()) {
                    clocks.append(playerBarTextRect(glyphs, command));
                }
            }
            if (clocks.size() != 2) {
                qCritical() << "现代底栏缺少可布局的时钟" << glass << width;
                return false;
            }
            for (const auto &entry : drawing.hits) {
                const auto hit = entry.toObject();
                const auto action = hit["action"].toString();
                const auto bounds = hudHitRect(hit);
                // 歌曲热区覆盖整段信息区，不是同一行上的图标；仅检查按钮与时钟是否相交。
                if (action == "player:lyrics" && bounds.width() > 48.5) {
                    continue;
                }
                for (const auto &clock : clocks) {
                    if (clock.intersected(bounds).width() > .5 && clock.intersected(bounds).height() > .5) {
                        qCritical() << "现代底栏时钟与交互控件重叠" << glass << width << action << clock << bounds;
                        return false;
                    }
                }
            }
        }
    }

    // 窄宽度先省略歌名/收起徽标，而不是压住右侧控件；长歌手名走专属滚动轨道。
    auto narrow = modern;
    narrow.title = QStringLiteral("很长的歌曲标题用于验证现代底栏窄宽度时正常省略显示");
    const auto narrowDrawing = render(false, narrow, {0., 0., 500., PlayerBar::RowHeight});
    if (hasText(narrowDrawing, narrow.quality) || !hasTextContaining(narrowDrawing, QStringLiteral("…"))) {
        qCritical() << "现代底栏窄宽度未优先省略标题并隐藏音质徽标";
        return false;
    }
    auto scrolling = modern;
    scrolling.artist = QStringLiteral("这是一个用于验证现代底栏第二行能够独立滚动而不携带专辑名的超长歌手名称");
    scrolling.albumScrollTime = 2.;
    const auto scrollDrawing = render(false, scrolling, rowFor(false));
    if (!scrollDrawing.albumScrolling || !hasText(scrollDrawing, scrolling.artist) ||
        hasTextContaining(scrollDrawing, "示例专辑")) {
        qCritical() << "现代底栏第二行歌手滚动轨道回归";
        return false;
    }

    const QString failureStatus = QStringLiteral("后台播放服务已断开，请重新打开应用");
    auto failed = modern;
    failed.failed = true;
    failed.quality.clear();
    failed.status = failureStatus;
    for (const bool glass : {false, true}) {
        const auto drawing = render(glass, failed, rowFor(glass));
        if (!hasText(drawing, failureStatus) || !hasText(drawing, state.title) ||
            hasTextContaining(drawing, state.artist) || hasTextContaining(drawing, "示例专辑")) {
            qCritical() << "现代底栏播放失败时未显示完整错误文案，或仍显示歌手信息" << glass;
            return false;
        }
    }

    auto failedWithoutStatus = failed;
    failedWithoutStatus.status.clear();
    for (const bool glass : {false, true}) {
        const auto drawing = render(glass, failedWithoutStatus, rowFor(glass));
        if (!hasText(drawing, QStringLiteral("音频连接中断")) || !hasText(drawing, state.title) ||
            hasTextContaining(drawing, state.artist) || hasEmptyText(drawing)) {
            qCritical() << "现代底栏播放失败且状态为空时未显示音频连接中断回退，或仍显示歌手/空文案" << glass;
            return false;
        }
    }

    auto failedScrolling = failed;
    failedScrolling.artist = QStringLiteral("这是一个用于验证播放失败时不会被滚动显示的特别长歌手名称");
    failedScrolling.albumScrollTime = 2.;
    for (const bool glass : {false, true}) {
        const auto drawing = render(glass, failedScrolling, rowFor(glass));
        if (drawing.albumScrolling || hasTextContaining(drawing, QStringLiteral("这是一个用于验证播放失败时")) ||
            !hasText(drawing, failureStatus) || !hasText(drawing, state.title)) {
            qCritical() << "现代底栏播放失败时仍滚动或显示歌手文本" << glass;
            return false;
        }
    }

    auto recovered = modern;
    recovered.failed = false;
    recovered.quality = state.quality;
    recovered.status = failureStatus;
    for (const bool glass : {false, true}) {
        const auto row = rowFor(glass);
        const auto drawing = render(glass, recovered, row);
        const auto normalDrawing = render(glass, modern, row);
        if (drawing.commands != normalDrawing.commands || drawing.hits != normalDrawing.hits ||
            !hasText(drawing, state.title) || !hasText(drawing, state.artist) || !hasText(drawing, state.quality) ||
            hasTextContaining(drawing, failureStatus)) {
            qCritical() << "现代底栏解除失败后未恢复标题、歌手与音质，或仍把残留状态当副标题" << glass;
            return false;
        }
    }
    auto recoveredScrolling = scrolling;
    recoveredScrolling.failed = false;
    recoveredScrolling.status = failureStatus;
    const auto recoveredScrollDrawing = render(false, recoveredScrolling, rowFor(false));
    if (!recoveredScrollDrawing.albumScrolling || !hasText(recoveredScrollDrawing, recoveredScrolling.artist) ||
        hasTextContaining(recoveredScrollDrawing, failureStatus)) {
        qCritical() << "现代底栏解除失败后未恢复正常歌手滚动行为";
        return false;
    }

    for (const bool glass : {false, true}) {
        auto classicFailed = failed;
        classicFailed.modernBar = false;
        const auto drawing = render(glass, classicFailed, rowFor(glass));
        if (!hasText(drawing, failureStatus) || !hasText(drawing, state.title)) {
            qCritical() << "经典底栏播放失败时丢失错误状态或歌名" << glass;
            return false;
        }
        auto classicWithoutStatus = classicFailed;
        classicWithoutStatus.status.clear();
        const auto fallbackDrawing = render(glass, classicWithoutStatus, rowFor(glass));
        if (!hasText(fallbackDrawing, QStringLiteral("音频连接中断")) || !hasText(fallbackDrawing, state.title)) {
            qCritical() << "经典底栏播放失败且状态为空时丢失音频连接中断回退或歌名" << glass;
            return false;
        }
    }
    return true;
}

bool checkGlassPlayerBar(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    music.player.current = song(802);
    music.player.coverImage = QStringLiteral("glass-player-cover");
    music.player.state["seekable"] = true;
    music.player.state["duration"] = 180000;
    music.player.state["position"] = 15000;
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    const QJsonObject classic{{"mode", "archive"}};
    if constexpr (PlatformFeatures::MusicVideo) {
        for (bool enabled : {true, false}) {
            host.preferenceChanged("mv-auto", enabled ? "on" : "off");
            hud.draw(classic, 1920, 0.);
            if (!hasPlayerIcon(hud.commands, enabled ? PlayerIcons::musicTvFill : PlayerIcons::musicTv)) {
                qCritical() << "MV preference did not update the playback bar";
                return false;
            }
        }
    }
    QJsonObject glass = classic;
    glass["glassCase"] = true;
    const auto hasText = [&](const QJsonArray &commands, const QString &text) {
        return std::any_of(commands.cbegin(), commands.cend(), [&](const QJsonValue &value) {
            const auto command = value.toArray();
            return command.at(0) == "text" && command.at(1) == text;
        });
    };
    const auto hasPlayingTitle = [&](const QJsonArray &commands) {
        return hasText(commands, music.player.current["title"].toString());
    };
    // 外观开关通过真实设置动作写入，再由实际底栏绘制验证开启与恢复。测试 Host 默认离线，
    // 只有非离线实例才持久化普通偏好；此作用域结束后恢复离线状态，避免影响后续断言。
    {
        const bool wasOffline = host.offline;
        host.offline = false;
        const auto restoreOffline = qScopeGuard([&] { host.offline = wasOffline; });
        hud.action(QStringLiteral("setting:modern-player-bar:on"));
        if (host.preference("modern-player-bar") != "on") {
            qCritical() << "现代底栏设置动作未保存偏好";
            return false;
        }
        hud.draw(classic, 1920, 20.);
        if (!hasPlayingTitle(hud.commands) || !hasText(hud.commands, music.player.current["artist"].toString()) ||
            hasText(hud.commands, QStringLiteral("NOW PLAYING / 当前音轨")) ||
            hasText(hud.commands, QStringLiteral("OUTPUT / 输出"))) {
            qCritical() << "现代底栏外观开关未驱动真实播放栏" << hasPlayingTitle(hud.commands)
                        << hasText(hud.commands, music.player.current["artist"].toString())
                        << hasText(hud.commands, QStringLiteral("NOW PLAYING / 当前音轨"))
                        << hasText(hud.commands, QStringLiteral("OUTPUT / 输出"));
            return false;
        }
        hud.action(QStringLiteral("setting:modern-player-bar:off"));
        if (host.preference("modern-player-bar") != "off") {
            qCritical() << "关闭现代底栏设置未恢复偏好";
            return false;
        }
        hud.draw(classic, 1920, 20.);
        if (!hasPlayingTitle(hud.commands) || !hasText(hud.commands, QStringLiteral("OUTPUT / 输出"))) {
            qCritical() << "关闭现代底栏后未恢复旧版播放栏" << hasPlayingTitle(hud.commands)
                        << hasText(hud.commands, QStringLiteral("OUTPUT / 输出"));
            return false;
        }
    }
    hud.draw(glass, 1920, 20.);
    if (!hud.glassPlayerSurface.commands.isEmpty() || !hasPlayingTitle(hud.commands) ||
        !hud.state()["glassPlayer"].toBool()) {
        return false;
    }

    hud.glassBackend = NativeHud::GlassBackend::Apple;
    hud.draw(glass, 1920, 21.);
    if (!hasPlayingTitle(hud.glassPlayerSurface.commands) || hasPlayingTitle(hud.commands) ||
        !hasAction(hud.hits, "player:seek-fraction:0")) {
        return false;
    }
    const auto seek = hud.playerSeekRect;
    const auto toggle = getHit(hud.hits, "player:toggle");
    const auto &panel = hud.glassPlayerSurface;
    const auto artwork = std::find_if(panel.commands.cbegin(), panel.commands.cend(), [](const auto &value) {
        return value.toArray().at(0) == "rounded-image";
    });
    if (panel.bounds.height() >= PlayerBar::RowHeight || panel.bounds.left() != 1080 - panel.bounds.bottom() ||
        panel.bounds.left() != 1920 - panel.bounds.right() ||
        artwork == panel.commands.cend()) {
        return false;
    }
    const auto cover = (*artwork).toArray();
    if (cover.at(4) != 54 || cover.at(5) != 54 ||
        !qFuzzyCompare(cover.at(6).toDouble() / cover.at(4).toDouble(),
                       panel.cornerRadius / panel.bounds.height())) {
        return false;
    }
    if (!seek || seek->center().x() != toggle["x"].toDouble() + toggle["width"].toDouble() / 2. ||
        seek->top() <= toggle["y"].toDouble() + toggle["height"].toDouble()) {
        return false;
    }
    const auto center = panel.bounds.center();
    const QJsonArray color = hud.dark ? QJsonArray{1., 1., 1., 1.} : QJsonArray{.141, .161, .145, 1.};
    QJsonArray transport;
    GlassPlayerBar::appendSkipIcon(transport, center + QPointF(-67., 0.), GlassPlayerBar::SkipHeight * .8,
                                   -1., color);
    GlassPlayerBar::appendPlayIcon(transport, center, GlassPlayerBar::PlayHeight * .8, {}, color);
    GlassPlayerBar::appendSkipIcon(transport, center + QPointF(67., 0.), GlassPlayerBar::SkipHeight * .8,
                                   1., color);
    if (std::search(panel.commands.cbegin(), panel.commands.cend(), transport.cbegin(), transport.cend()) ==
        panel.commands.cend()) {
        return false;
    }
    const auto raster = [&]() {
        const auto &panel = hud.glassPlayerSurface;
        QImage pixels(panel.bounds.size().toSize(), QImage::Format_ARGB32_Premultiplied);
        pixels.fill(Qt::transparent);
        QPainter painter(&pixels);
        painter.translate(-panel.bounds.topLeft());
        const auto image = [](QString) {
            QImage cover(64, 64, QImage::Format_ARGB32_Premultiplied);
            cover.fill(QColor(24, 180, 210));
            return cover;
        };
        glyphs.commands(painter, panel.commands, image);
        painter.save();
        painter.setClipRect(panel.progressBounds);
        glyphs.commands(painter, panel.progressCommands, image);
        painter.restore();
        painter.end();
        return pixels;
    };
    const auto thin = raster();
    const auto staticCommands = panel.commands;
    const auto progressCommands = panel.progressCommands;
    music.player.state["position"] = 20000;
    hud.draw(glass, 1920, 21.01);
    if (panel.commands != staticCommands || panel.progressCommands == progressCommands ||
        panel.progressBounds.width() >= panel.bounds.width() / 2.) {
        return false;
    }
    music.player.state["position"] = 15000;
    hud.draw(glass, 1920, 21.02);
    const auto originalHits = hud.hits;
    if (!hud.setGlassSeekExpanded(true)) {
        return false;
    }
    hud.draw(glass, 1920, 21.1);
    const auto thick = raster();
    const auto localCenter = seek->center() - hud.glassPlayerSurface.bounds.topLeft();
    const auto sample = QPoint(qRound(localCenter.x()), qRound(localCenter.y() + 4.));
    const auto playedSample = QPoint(qRound(localCenter.x() - seek->width() / 2. + 12.),
                                     qRound(localCenter.y()));
    const auto coverCorner = QPoint(qRound(cover.at(2).toDouble() - panel.bounds.x()),
                                    int(std::ceil(cover.at(3).toDouble() - panel.bounds.y())));
    if (thin.pixelColor(sample).alpha() != 0 || thick.pixelColor(sample).alpha() == 0 ||
        thin.pixelColor(playedSample) != QColor(Qt::white) ||
        thick.pixelColor(playedSample) != QColor(Qt::white) ||
        thin.pixelColor(coverCorner).alpha() != 0 ||
        hud.playerSeekRect != seek || hud.hits != originalHits) {
        return false;
    }
    for (const auto &label : {QStringLiteral("0:15"), QStringLiteral("−2:45")}) {
        const auto time = std::find_if(panel.progressCommands.cbegin(), panel.progressCommands.cend(), [&](const auto &value) {
            const auto command = value.toArray();
            return command.at(0) == "text" && command.at(1) == label;
        });
        if (time == panel.progressCommands.cend()) {
            return false;
        }
        const auto command = (*time).toArray();
        const auto size = command.at(4).toDouble();
        const auto outline = glyphs.boundsAtSize(label, size, command.at(5).toString());
        const auto glyphBottom = command.at(3).toDouble() + outline["y"].toDouble() +
                                 outline["height"].toDouble();
        if (size < 15. || glyphBottom > seek->center().y() - 10.) {
            return false;
        }
    }
    hud.setGlassSeekExpanded(false);
    hud.draw(glass, 1920, 21.2);
    if (raster() != thin) {
        return false;
    }
    hud.draw(classic, 1920, 22.);
    if (!hud.glassPlayerSurface.commands.isEmpty() || !hasPlayingTitle(hud.commands) ||
        hud.state()["glassPlayer"].toBool()) {
        return false;
    }

    hud.draw(glass, 500, 23.);
    return hud.glassPlayerSurface.commands.isEmpty() && !hud.state()["glassPlayer"].toBool();
}

bool checkGlassPlayMotion(Glyphs &glyphs) {
    GlassPlayerBar::PlayMotion motion;
    const GlassPlayPose play;
    const GlassPlayPose pause{1.};
    const auto initial = motion.update(false, 0., false);
    const auto start = motion.update(true, 1., false);
    const auto small = motion.update(true, 1.105, false);
    const auto rebound = motion.update(true, 1.315, false);
    const auto end = motion.update(true, 1.6, false);
    if (initial != play || start != play || small.scale >= .35 || small.opacity >= .5 ||
        std::abs(small.pauseMix - .5) > .01 || rebound.pauseMix != 1. || rebound.scale <= 1.07 ||
        end != pause || motion.active(1.6)) {
        return false;
    }
    const auto reverse = motion.update(false, 2., false);
    const auto beforeInterrupt = motion.update(false, 2.16, false);
    const auto afterInterrupt = motion.update(true, 2.16, false);
    if (reverse != pause || beforeInterrupt != afterInterrupt || !motion.active(2.16) ||
        motion.update(false, 2.2, true) != play || motion.active(2.2)) {
        return false;
    }

    const auto captureRoot = qEnvironmentVariable("RHINE_HUD_CAPTURE_DIR");
    if (!captureRoot.isEmpty()) {
        QDir().mkpath(captureRoot);
        QImage strip(8 * 100, 200, QImage::Format_ARGB32_Premultiplied);
        strip.fill(QColor("#35293d"));
        QPainter painter(&strip);
        for (int direction = 0; direction < 2; ++direction) {
            GlassPlayerBar::PlayMotion preview;
            preview.update(direction != 0, 0., true);
            preview.update(direction == 0, 1., false);
            for (int frame = 0; frame < 8; ++frame) {
                PlayerBar::State state;
                state.glassPlayPose = preview.update(direction == 0, 1. + frame * .07, false);
                QJsonArray commands;
                GlassPlayerBar::appendPlayIcon(commands, {50. + frame * 100., 50. + direction * 100.}, 60.,
                                               state, {1., 1., 1., 1.});
                glyphs.commands(painter, commands, {});
            }
        }
        painter.end();
        strip.save(captureRoot + "/glass-play-keyframes.png");
    }
    return true;
}

bool checkQueueFeedbackMaterials(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    music.player.state = {{"duration", 180000}, {"seekable", true}};
    QJsonObject frame{{"mode", "archive"}, {"glassCase", true}};
    const QString label = "已设为下一首";
    for (const bool dark : {false, true}) {
        hud.dark = dark;
        frame["background"] = dark ? QJsonArray{.006, .012, .027} : QJsonArray{.76, .82, .92};
        hud.glassBackend = NativeHud::GlassBackend::Apple;
        hud.showQueueFeedback(true, true);
        hud.draw(frame, 1920, 10.);
        const auto native = hud.glassQueueFeedbackSurface;
        if (native.bounds.isEmpty() || native.cornerRadius <= 0. || !hasHudText(native.commands, label) ||
            hasHudText(hud, label) || !hud.playerSeekRect ||
            native.bounds.bottom() + 8. >= hud.playerSeekRect->top()) {
            return false;
        }

        hud.glassBackend = NativeHud::GlassBackend::Frosted;
        hud.draw(frame, 1920, 11.);
        QList<QJsonArray> panels;
        for (const auto &value : hud.commands) {
            const auto command = value.toArray();
            if (command.at(0) == "frosted-panel") {
                panels.append(command);
            }
        }
        if (panels.size() != 2 || !hud.glassQueueFeedbackSurface.bounds.isEmpty() ||
            !hasHudText(hud, label)) {
            return false;
        }
        const auto &frosted = panels.back();
        const QRectF bounds(frosted.at(2).toDouble(), frosted.at(3).toDouble(), frosted.at(4).toDouble(),
                            frosted.at(5).toDouble());
        if (bounds != native.bounds || frosted.at(1) != panels.front().at(1) ||
            frosted.at(1).toArray().at(3).toDouble() >= 1.) {
            return false;
        }
    }
    hud.glassBackend = NativeHud::GlassBackend::Apple;
    frame["glassCase"] = false;
    hud.draw(frame, 1920, 12.);
    return hud.glassQueueFeedbackSurface.bounds.isEmpty() && hasHudText(hud, label);
}

bool checkGlassPageMotion(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    music.current = song(802);
    music.player.current = music.current;
    NativeHud hud(&host, &glyphs, &music, {});
    hud.glassBackend = NativeHud::GlassBackend::Apple;
    const QJsonObject archive{{"mode", "archive"}, {"glassCase", true}};
    hud.draw(archive, 1920, 10.);
    if (hud.state()["glassPage"].toBool()) {
        return false;
    }

    for (const QString &page : {QStringLiteral("search"), QStringLiteral("settings"), QStringLiteral("player")}) {
        hud.openModal(page);
        const double start = hud.lastTime;
        for (const auto elapsed : {0., .05, .4}) {
            hud.draw(archive, 1920, start + elapsed);
            const auto bounds = hud.modalBounds(1920).translated(0, hud.modalOffset());
            if (hud.glassPageSurface.bounds != bounds || hud.glassPageSurface.cornerRadius <= 0. ||
                hud.glassPageSurface.commands.isEmpty() ||
                hud.glassPageSurface.opacity != hud.motion.opacity) {
                return false;
            }
            const auto hasLegacyBackground = [&](const QJsonValue &value) {
                const auto cmd = value.toArray();
                return cmd[0] == "fill" && cmd[4] == bounds.width() && cmd[5] == bounds.height();
            };
            if (std::any_of(hud.commands.cbegin(), hud.commands.cend(), hasLegacyBackground) ||
                std::any_of(hud.glassPageSurface.commands.cbegin(), hud.glassPageSurface.commands.cend(),
                            hasLegacyBackground)) {
                return false;
            }
        }
        hud.closeModal();
        hud.draw(archive, 1920, start + .45);
        if (!hud.state()["glassPage"].toBool()) {
            return false;
        }
        hud.draw(archive, 1920, start + .8);
        if (hud.state()["glassPage"].toBool()) {
            return false;
        }
    }

    auto detail = archive;
    detail["mode"] = "detail";
    detail["detail"] = 1.;
    detail["songDetailOpacity"] = .25;
    hud.draw(detail, 1920, 15.);
    const QString discMarker = "DRAG TO INSPECT";
    if (hud.glassPageSurface.bounds != hud.detailBounds(1920) || hud.glassPageSurface.cornerRadius != 30. ||
        hud.glassPageSurface.opacity != .25 || hudTextOpacity(hud.commands, discMarker) != .25) {
        return false;
    }
    detail["songDetailOpacity"] = 1.;
    hud.draw(detail, 1920, 15.1);
    auto returning = archive;
    returning["songDetailOpacity"] = .65;
    hud.draw(returning, 1920, 15.2);
    if (hud.glassPageSurface.opacity != .65 || hudTextOpacity(hud.commands, discMarker) != .65 ||
        hasAction(hud.hits, "viewer")) {
        return false;
    }
    returning["songDetailOpacity"] = 0.;
    hud.draw(returning, 1920, 15.4);
    if (hud.state()["glassPage"].toBool() || hasHudText(hud, discMarker)) {
        return false;
    }
    hud.draw(detail, 1920, 15.6);
    hud.lyricsMode = true;
    hud.draw(detail, 1920, 16.);
    hud.draw(detail, 1920, 16.12);
    const double lyricsOpacity = hudTextOpacity(hud.commands, "关闭");
    if (lyricsOpacity <= 0. || lyricsOpacity >= 1. ||
        std::abs(hud.glassPageSurface.opacity + lyricsOpacity - 1.) > 1e-6) {
        return false;
    }
    hud.draw(detail, 1920, 16.3);
    if (hud.state()["glassPage"].toBool() || hudTextOpacity(hud.commands, "关闭") != 1.) {
        return false;
    }
    hud.lyricsMode = false;
    music.current = MusicData::item("playlist", "glass-background", "玻璃歌单");
    hud.openModal("detail-sort");
    hud.draw(detail, 1920, 16.4);
    const auto detailBounds = hud.detailBounds(1920);
    if (!std::any_of(hud.commands.cbegin(), hud.commands.cend(), [&](const auto &value) {
            const auto cmd = value.toArray();
            return cmd.at(0) == "fill-path" &&
                   cmd.at(1) == HudUi::roundedRectPath(detailBounds, HudUi::Glass.panelRadius);
        })) {
        return false;
    }
    hud.reduced = true;
    hud.openModal("search");
    hud.draw(archive, 1920, 17.);
    if (!hud.state()["glassPage"].toBool() || hud.glassPlayerSurface.commands.isEmpty()) {
        return false;
    }

    if constexpr (PlatformFeatures::DesktopMusicSearch) {
        hud.draw(archive, 500, 18.);
        if (hud.state()["nativeGlassPage"].toBool() || !hud.state()["compactAggregateSearch"].toBool() ||
            hud.state()["inputWidth"].toDouble() <= 0. || !hud.glassPageSurface.bounds.isEmpty()) {
            return false;
        }
        hud.draw(archive, 1080, 19.);
        if (!hud.state()["nativeGlassPage"].toBool()) {
            return false;
        }
        hud.glassBackend = NativeHud::GlassBackend::None;
        hud.draw(archive, 1920, 21.);
        return hud.state()["glassPage"].toBool() && !hud.state()["nativeGlassPage"].toBool();
    }

    const auto noGlass = [&] {
        const auto state = hud.state();
        return hud.glassPageSurface.commands.isEmpty() && hud.glassPlayerSurface.commands.isEmpty() &&
               !state["glassPage"].toBool() && state["glassInsetColor"].toString().isEmpty();
    };
    hud.draw(archive, 500, 18.);
    const auto opaquePage = [](const QJsonValue &value) {
        const auto cmd = value.toArray();
        return cmd[0] == "fill" && cmd[2] == 0 && cmd[3] == 0 && cmd[4] == 393 &&
               cmd[1].toArray()[3] == 1.;
    };
    if (!noGlass() || !hud.state()["compactInputVisible"].toBool() ||
        !std::any_of(hud.commands.cbegin(), hud.commands.cend(), opaquePage)) {
        return false;
    }

    hud.draw(archive, 1080, 19.);
    if (!noGlass()) {
        return false;
    }
    hud.draw(archive, 1920, 20.);
    if (!hud.state()["glassPage"].toBool() || hud.state()["glassInsetColor"].toString().isEmpty() ||
        hud.glassPlayerSurface.commands.isEmpty()) {
        return false;
    }
    hud.glassBackend = NativeHud::GlassBackend::None;
    hud.draw(archive, 1920, 21.);
    return noGlass() && hud.state()["glassPlayer"].toBool();
}

bool checkGlassInsetColors(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    music.provider = music.api.provider = QStringLiteral("netease");
    NativeHud hud(&host, &glyphs, &music, {});
    hud.dark = true;
    hud.reduced = true;
    hud.glassBackend = NativeHud::GlassBackend::Apple;
    const QJsonObject classic{{"mode", "archive"}};
    auto glass = classic;
    glass["glassCase"] = true;
    glass["background"] = QJsonArray{.006, .012, .027};

    hud.draw(glass, 1920, 20.);
    hud.openModal("discover");
    music.discover->items = {
        MusicData::item("playlist", "first", "Featured playlist"),
        MusicData::item("playlist", "second", "Next discovery"),
    };
    hud.draw(glass, 1920, 21.);
    const auto inset = QColor(hud.state()["glassInsetColor"].toString());
    const auto sameColor = [&](const QJsonArray &rgba) {
        return rgba.size() == 4 &&
               QColor::fromRgbF(rgba[0].toDouble(), rgba[1].toDouble(), rgba[2].toDouble()).name() == inset.name();
    };
    const auto commands = hud.glassPageSurface.commands;
    for (int index : {0, 1}) {
        const auto bounds = DiscoverMusicCard::entryBounds(hud.modalBounds(1920), index);
        const auto paint = std::find_if(commands.cbegin(), commands.cend(), [&](const QJsonValue &value) {
            const auto cmd = value.toArray();
            return cmd[0] == "fill-path" &&
                   cmd[1] == HudUi::roundedRectPath(bounds, HudUi::Glass.corners.group);
        });
        if (paint == commands.cend() || !sameColor((*paint).toArray()[2].toArray()) ||
            (*paint).toArray()[2].toArray()[3].toDouble() >= 1.) {
            return false;
        }
    }

    hud.openModal("search");
    hud.draw(glass, 1920, 22.);
    const auto glassSearch = hud.glassPageSurface.commands;
    const auto hasInset = [&](const QJsonValue &value) {
        const auto cmd = value.toArray();
        const auto color = cmd[0] == "fill-path" ? cmd[2].toArray() : cmd[1].toArray();
        return (cmd[0] == "fill" || cmd[0] == "fill-path") && sameColor(color) && color[3] == 1.;
    };
    hud.draw(classic, 1920, 23.);
    return inset.isValid() && inset.blue() > inset.green() && inset.green() > inset.red() &&
           std::any_of(glassSearch.cbegin(), glassSearch.cend(), hasInset) &&
           hud.state()["nativeGlassPage"].toBool() == PlatformFeatures::DesktopMusicSearch &&
           std::none_of(hud.commands.cbegin(), hud.commands.cend(), hasInset);
}

bool checkPortraitLiquidGlass(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    ResponsiveHudCanvas glassCanvas(glyphs, 1., 852., true, true, true);
    if (glassCanvas.amber.size() < 4 || glassCanvas.amber[2].toDouble() <= glassCanvas.amber[1].toDouble() ||
        glassCanvas.amber[1].toDouble() <= glassCanvas.amber[0].toDouble()) {
        qCritical() << "Portrait glass accent check failed";
        return false;
    }

    // iOS 原生底栏（UITabBarController + UITabAccessory）使用 tabBar 快照，且不因滚动收起。
    ResponsiveHudLayout layout;
    layout.resize(500., 393.);
    PlayerBar::State nativePlayer;
    nativePlayer.title = "原生迷你播放栏";
    nativePlayer.artist = "测试歌手";
    nativePlayer.cover = "native-cover";
    nativePlayer.hasTrack = true;
    nativePlayer.playing = true;
    layout.setPlayer(nativePlayer);
    QJsonObject nativeTabs{{"mode", "archive"}, {"dark", true}, {"glassCase", true},
                           {"appleGlass", true}, {"nativeBottomBarInset", 0.}};
    QJsonArray commands;
    QJsonArray hits;
    QVector<HudGlassSurface> surfaces;
    layout.arrange(commands, hits, nativeTabs, "archive", glyphs, &surfaces);
    if (surfaces.size() != 1 || !surfaces.front().tabBar || !surfaces.front().commands.isEmpty() ||
        hasAction(hits, "home") || hasAction(hits, "player:toggle")) {
        qCritical() << "Native iOS tab bar snapshot check failed" << surfaces.size();
        return false;
    }
    const auto &nativeState = *surfaces.front().tabBar;
    if (nativeState.selectedIndex != 0 || nativeState.title != nativePlayer.title ||
        nativeState.subtitle != nativePlayer.artist || nativeState.cover != nativePlayer.cover ||
        !nativeState.hasTrack || !nativeState.playing || !nativeState.presented) {
        qCritical() << "Native iOS tab bar state mismatch";
        return false;
    }
    nativeTabs["modal"] = "search";
    nativeTabs["nativeBottomBarInset"] = 210.;
    layout.arrange(commands, hits, nativeTabs, "search", glyphs, &surfaces);
    const auto nativeScroll = layout.state({})["compactScrollRect"].toObject();
    if (surfaces.size() != 1 || !surfaces.front().tabBar || surfaces.front().tabBar->selectedIndex != 2 ||
        hasAction(hits, "search") || nativeScroll.isEmpty() ||
        std::abs(nativeScroll["y"].toDouble() + nativeScroll["height"].toDouble() - 870.) > .01) {
        qCritical() << "Native iOS tab bar inset scroll check failed" << nativeScroll;
        return false;
    }

#if RHINE_DSP
    for (const QString route : {"tuning", "settings"}) {
        nativeTabs["modal"] = route;
        layout.arrange(commands, hits, nativeTabs, route, glyphs, &surfaces);
        if (surfaces.size() != 1 || !surfaces.front().tabBar ||
            surfaces.front().tabBar->selectedIndex != 3 || hasAction(hits, "tuning")) {
            return false;
        }
    }
#endif
    MusicLibrary music(&host, content);
    music.current = song(802);
    music.player.current = music.current;
    music.player.state["seekable"] = true;
    music.player.state["duration"] = 180000;
    music.player.state["position"] = 15000;
    NativeHud hud(&host, &glyphs, &music, {});
    hud.dark = true;
    hud.reduced = true;
    hud.glassBackend = NativeHud::GlassBackend::Apple;
    hud.nativeBottomBarInset = 210.;

    // 1. 标准竖屏页共用原生底栏快照，滚动热区停在底栏上方。
    const QJsonObject archive{{"mode", "archive"}, {"glassCase", true}};
    hud.draw(archive, 500, 10.);
    if (hud.glassSurfaces.size() != 1 || !hud.glassSurfaces.front().tabBar ||
        hud.state()["glassPlayer"].toBool()) {
        qCritical() << "Portrait standard archive glass check failed" << hud.glassSurfaces.size();
        return false;
    }
    const double capsuleTop = hud.state()["playerBounds"].toObject()["y"].toDouble();
    for (const QString &page : {QStringLiteral("discover"), QStringLiteral("search"),
                                QStringLiteral("settings"), QStringLiteral("saved")}) {
        hud.openModal(page);
        hud.draw(archive, 500, 11.);
        if (hud.glassSurfaces.size() != 1 || !hud.glassSurfaces.front().tabBar) {
            qCritical() << "Portrait page missing native tab bar" << page << hud.glassSurfaces.size();
            return false;
        }
        const auto state = hud.state();
        const auto scrollKey = page == "settings" ? QStringLiteral("settingsScrollRect")
                                                  : QStringLiteral("compactScrollRect");
        const auto scrollRect = state[scrollKey].toObject();
        if (!scrollRect.isEmpty() &&
            scrollRect["y"].toDouble() + scrollRect["height"].toDouble() > capsuleTop + .5) {
            qCritical() << "Portrait page scroll rect overlaps bottom bar" << page << scrollRect << capsuleTop;
            return false;
        }
    }
    hud.closeModal();

    // 2. 播放队列不留控件热区，封面查看页仍使用独立控制坞。
    hud.openModal("player");
    hud.draw(archive, 500, 12.);
    const auto queueState = hud.state();
    const auto queueScroll = queueState["compactScrollRect"].toObject();
    const double queueBottom = 1080. - ResponsiveHudLayout::BottomGestureInset * 500. / 393.;
    if (!hud.glassSurfaces.isEmpty() || queueState["glassPlayer"].toBool() || !queueState["seek"].isNull() ||
        !queueState["playerBounds"].isNull() || hasAction(hud.hits, "player:toggle") ||
        std::abs(queueScroll["y"].toDouble() + queueScroll["height"].toDouble() - queueBottom) > .01) {
        return false;
    }
    hud.closeModal();

    hud.draw(QJsonObject{{"mode", "detail"}, {"viewer", true}, {"glassCase", true}}, 500, 13.);
    if (hud.glassSurfaces.size() != 1 || !hasAction(hud.hits, "viewer:clear") ||
        !hasAction(hud.hits, "viewer:reset")) {
        return false;
    }

    // 3. 打开歌曲详情页过渡期间，液态玻璃胶囊随首页列表同步淡出，不提前消失。
    hud.reduced = false;
    hud.draw(archive, 500, 13.5);
    if (hud.glassSurfaces.size() != 1 || !hud.glassSurfaces.front().tabBar ||
        hud.glassSurfaces.front().tabBar->playing) {
        return false;
    }
    music.player.state["playing"] = true;
    hud.draw(archive, 500, 13.51);
    if (hud.glassSurfaces.size() != 1 || !hud.glassSurfaces.front().tabBar ||
        !hud.glassSurfaces.front().tabBar->playing) {
        return false;
    }
    hud.draw(archive, 500, 13.55);
    if (hud.glassSurfaces.size() != 1 || !hud.glassSurfaces.front().tabBar ||
        !hud.glassSurfaces.front().tabBar->playPose ||
        hud.glassSurfaces.front().tabBar->playPose->scale >= 1. || !hud.animating(13.55)) {
        return false;
    }
    const auto playingControls = *hud.glassSurfaces.front().tabBar;
    const QJsonObject songOpening{{"mode", "detail"}, {"detail", .4}, {"glassCase", true}};
    hud.draw(songOpening, 500, 13.6);
    const double archiveOpacity = hudTextOpacity(hud.commands, music.libraryName());
    if (hud.glassSurfaces.size() != 1 || archiveOpacity <= 0. || archiveOpacity >= 1. ||
        hudTextOpacity(hud.commands, "唱片档案") != 0.) {
        return false;
    }
    const auto &tabs = hud.glassSurfaces.front();
    if (tabs.opacity != archiveOpacity || tabs.offsetY != 0. || tabs.tabBar != playingControls ||
        tabs.acceptsInput || !tabs.departing) {
        qCritical() << "Portrait transition glass surface mismatch" << tabs.opacity << archiveOpacity
                    << tabs.offsetY << tabs.acceptsInput << tabs.departing;
        return false;
    }
    hud.reduced = true;

    // 4. 歌曲详情与歌词页采用白色可变粗细进度条、三枚圆角实心播控键与精简元信息。
    music.provider = "siren";
    music.current["provider"] = music.provider;
    music.current["key"] = "siren:song:802";
    music.player.current = music.current;
    music.replaceLikedIDs(QJsonArray{"802"});
    const QJsonObject songDetail{{"mode", "detail"}, {"detail", 1.}, {"glassCase", true}};
    music.player.actualQuality = "standard";
    hud.draw(songDetail, 500, 14.);
    const auto qualityHit = getHit(hud.hits, "quality:open");
    const auto seekHit = hud.state()["seek"].toObject();
    if (qualityHit.isEmpty() ||
        qualityHit["y"].toDouble() < seekHit["y"].toDouble() + seekHit["height"].toDouble()) {
        qCritical() << "Portrait glass quality badge missing or covered by seek";
        return false;
    }
    const auto artistAt20pt = [](const QJsonValue &value) {
        const auto command = value.toArray();
        return command.at(0) == "text" && command.at(1) == "测试歌手" && command.at(4).toDouble() == 20.;
    };
    const auto redHeart = [](const QJsonValue &value) {
        const auto command = value.toArray();
        return command.at(0) == "fill-path" && command.at(2).toArray() == QJsonArray{1., .27, .34, 1.};
    };
    if (!hud.glassSurfaces.isEmpty() || !hud.state()["glassPlayer"].toBool() ||
        hud.state()["seek"].isNull() || hasHudText(hud, "PLAYBACK POSITION") ||
        hasHudText(hud, "STEREO") || hasHudText(hud, "已暂停") || !hasHudText(hud, "0:15") ||
        !hasHudText(hud, QStringLiteral("−2:45")) ||
        std::none_of(hud.commands.cbegin(), hud.commands.cend(), redHeart) ||
        std::none_of(hud.commands.cbegin(), hud.commands.cend(), artistAt20pt)) {
        qCritical() << "Portrait glass song detail appearance check failed";
        return false;
    }
    const auto thinCommands = hud.commands;
    if (!hud.setGlassSeekExpanded(true)) {
        return false;
    }
    hud.draw(songDetail, 500, 14.2);
    if (hud.commands == thinCommands || !hasAction(hud.hits, "player:prev") ||
        !hasAction(hud.hits, "player:toggle") || !hasAction(hud.hits, "player:next")) {
        return false;
    }
    hud.setGlassSeekExpanded(false);

    hud.lyricsMode = true;
    hud.draw(songDetail, 500, 15.);
    const auto lyricsBack = getHit(hud.hits, "player:lyrics-close");
    if (!hud.glassSurfaces.isEmpty() || !hud.state()["glassPlayer"].toBool() || !hasHudText(hud, "0:15") ||
        !hasHudText(hud, QStringLiteral("−2:45")) ||
        std::none_of(hud.commands.cbegin(), hud.commands.cend(), redHeart) || lyricsBack.isEmpty() ||
        hasAction(hud.hits, "back")) {
        qCritical() << "Portrait glass lyrics appearance check failed";
        return false;
    }
    hud.action(lyricsBack["action"].toString());
    if (hud.lyricsMode || hud.frame["mode"] != "detail") {
        qCritical() << "Portrait glass lyrics header did not return to the player";
        return false;
    }

    // 5. macOS（无 nativeBottomBarInset）使用与横屏一致的轻量双胶囊液态玻璃与 Qt 热区。
    hud.nativeBottomBarInset.reset();
    hud.reduced = true;
    music.current["cover"] = QString();
    music.player.current["cover"] = QString();
    hud.draw(archive, 500, 15.5);
    if (hud.glassSurfaces.size() != 2 || hud.glassSurfaces.front().tabBar.has_value() ||
        hud.glassSurfaces.back().tabBar.has_value() || !hasAction(hud.hits, "home") ||
        !hasAction(hud.hits, "player:toggle")) {
        qCritical() << "macOS portrait 2-capsule check failed" << hud.glassSurfaces.size()
                    << hasAction(hud.hits, "home") << hasAction(hud.hits, "player:toggle");
        return false;
    }
    const auto hasGlassSymbol = [](const QJsonArray &cmds, const QString &name) {
        return std::any_of(cmds.cbegin(), cmds.cend(), [&](const QJsonValue &value) {
            const auto cmd = value.toArray();
            return cmd.at(0) == "symbol" && cmd.at(1).toString() == name;
        });
    };
    const auto hasGlassPathCommand = [](const QJsonArray &cmds) {
        return std::any_of(cmds.cbegin(), cmds.cend(), [](const QJsonValue &value) {
            return value.toArray().at(0) == "path";
        });
    };
    const auto miniCmds = hud.glassSurfaces.front().commands;
    const auto tabCmds = hud.glassSurfaces.back().commands;
    if (!hasGlassSymbol(miniCmds, "music.note") || !hasGlassSymbol(miniCmds, "pause.fill") ||
        !hasGlassSymbol(miniCmds, "forward.end.fill") || hasGlassPathCommand(miniCmds)) {
        qCritical() << "macOS portrait mini-player did not emit expected SF Symbols";
        return false;
    }
    const bool discoverAvailable = music.isLocal() || !music.isSiren();
    for (const auto &tab : hudGlassTabs) {
        const bool expected = QLatin1String(tab.route) != "discover" || discoverAvailable;
        if (hasGlassSymbol(tabCmds, QString::fromLatin1(tab.symbol)) != expected) {
            qCritical() << "macOS portrait tab bar SF Symbol mismatch" << tab.symbol << expected;
            return false;
        }
    }
    if (hasGlassPathCommand(tabCmds)) {
        qCritical() << "macOS portrait tab bar should not emit hand-drawn path icons";
        return false;
    }
#ifdef Q_OS_DARWIN
    const auto hasVisiblePixels = [&](const HudGlassSurface &surface) {
        const QSize size(qCeil(surface.bounds.width()), qCeil(surface.bounds.height()));
        QImage canvas(size, QImage::Format_ARGB32_Premultiplied);
        canvas.fill(Qt::transparent);
        QPainter painter(&canvas);
        painter.translate(-surface.bounds.topLeft());
        glyphs.commands(painter, surface.commands, [&host](QString key) { return host.image(key); }, true);
        painter.end();
        for (int y = 0; y < canvas.height(); ++y) {
            const auto *row = reinterpret_cast<const QRgb *>(canvas.constScanLine(y));
            for (int x = 0; x < canvas.width(); ++x) {
                if (qAlpha(row[x]) > 0) {
                    return true;
                }
            }
        }
        return false;
    };
    if (!hasVisiblePixels(hud.glassSurfaces.front()) || !hasVisiblePixels(hud.glassSurfaces.back())) {
        qCritical() << "macOS portrait SF Symbol rasterization produced empty output";
        return false;
    }
#endif
    music.player.state["playing"] = false;
    hud.draw(archive, 500, 15.55);
    if (hud.glassSurfaces.size() != 2 || !hasGlassSymbol(hud.glassSurfaces.front().commands, "play.fill")) {
        qCritical() << "macOS portrait mini-player did not switch back to play.fill";
        return false;
    }
    hud.openModal("search");
    hud.draw(archive, 500, 15.6);
    const auto macScroll = hud.state()["compactScrollRect"].toObject();
    if (std::none_of(hud.commands.cbegin(), hud.commands.cend(), [](const QJsonValue &value) {
            const auto cmd = value.toArray();
            return cmd.at(0) == "fill" && cmd.at(2) == 0 && cmd.at(3) == 0 && cmd.at(4) == 393 &&
                   cmd.at(5).toDouble() > 840. && cmd.at(1).toArray().at(3) == 1;
        })) {
        qCritical() << "Portrait search requires an opaque page behind its floating controls";
        return false;
    }
    if (hud.glassSurfaces.size() != 2 || macScroll["height"].toDouble() > 0. ||
        !hud.state()["compactAggregateSearch"].toBool() || !hasAction(hud.hits, "home") ||
        !hasAction(hud.hits, "search") || hasAction(hud.hits, "close-modal")) {
        qCritical() << "Portrait search did not retain the glass navigation and mini-player";
        return false;
    }
    hud.closeModal();
    hud.glassBackend = NativeHud::GlassBackend::Frosted;
    hud.draw(archive, 500, 16.);
    if (!hud.glassSurfaces.isEmpty()) {
        qCritical() << "Frosted fallback left glass surfaces" << hud.glassSurfaces.size();
        return false;
    }
    return true;
}

bool checkFrostedHud(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    music.current = song(802);
    music.player.current = music.current;
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    hud.glassBackend = NativeHud::GlassBackend::Frosted;
    QJsonObject frame{{"mode", "detail"}, {"detail", 1}, {"glassCase", true}};
    const auto panels = [&] {
        QVector<QJsonArray> result;
        for (const auto &value : hud.commands) {
            const auto command = value.toArray();
            if (command.at(0) == "frosted-panel") {
                result.append(command);
            }
        }
        return result;
    };

    for (const bool dark : {false, true}) {
        hud.dark = dark;
        frame["background"] = dark ? QJsonArray{.006, .012, .027} : QJsonArray{.76, .82, .92};
        hud.draw(frame, 1920, 20.);
        const auto surfaces = panels();
        const auto state = hud.state();
        if (surfaces.size() != 2 || !state["glassPage"].toBool() || state["nativeGlassPage"].toBool() ||
            !hud.glassPageSurface.commands.isEmpty() || !hud.glassPlayerSurface.commands.isEmpty()) {
            return false;
        }
        const auto &detail = surfaces.front();
        const auto &player = surfaces.back();
        const auto detailBounds = hud.detailBounds(1920);
        if (detail.at(2) != detailBounds.x() || detail.at(3) != detailBounds.y() ||
            detail.at(4) != detailBounds.width() || detail.at(5) != detailBounds.height() ||
            detail.at(6) != 30. || player.at(6).toDouble() <= 0.) {
            return false;
        }
        const QRectF bounds(player.at(2).toDouble(), player.at(3).toDouble(), player.at(4).toDouble(),
                            player.at(5).toDouble());
        QImage pixels(bounds.size().toSize(), QImage::Format_ARGB32_Premultiplied);
        pixels.fill(Qt::black);
        QPainter painter(&pixels);
        painter.fillRect(0, 0, pixels.width() / 2, pixels.height(), Qt::white);
        painter.translate(-bounds.topLeft());
        glyphs.commands(painter, QJsonArray{QJsonValue(player)}, [](QString) { return QImage(); });
        painter.end();

        const int middle = pixels.height() / 2;
        const auto overWhite = qGray(pixels.pixel(pixels.width() / 4, middle));
        const auto overBlack = qGray(pixels.pixel(pixels.width() * 3 / 4, middle));
        if (overWhite - overBlack < 25 || overWhite - overBlack > 70 ||
            pixels.pixelColor(0, 0) != QColor(Qt::white) ||
            (dark && overWhite > 112) || (!dark && overBlack < 160)) {
            return false;
        }
    }

    hud.lyricsMode = true;
    hud.draw(frame, 1920, 21.);
    if (panels().size() != 1 || hud.state()["glassPage"].toBool()) {
        return false;
    }

    hud.lyricsMode = false;
    hud.openModal("search");
    frame["mode"] = "archive";
    hud.draw(frame, 1920, 22.);
    if (panels().size() != 2 || hud.state()["glassInsetColor"].toString().isEmpty()) {
        return false;
    }
    hud.draw(frame, 500, 23.);
    if (!panels().isEmpty() || hud.state()["glassPage"].toBool() ||
        !hud.state()["compactAggregateSearch"].toBool() || !hud.state()["compactInputVisible"].toBool()) {
        return false;
    }
    frame["glassCase"] = false;
    hud.draw(frame, 1920, 24.);
#ifdef Q_OS_WIN
    if constexpr (PlatformFeatures::DesktopMusicSearch) {
        if (panels().size() != 1 || !hud.state()["glassPage"].toBool() ||
            hud.state()["glassInsetColor"].toString().isEmpty()) {
            return false;
        }
        hud.closeModal();
        hud.draw(frame, 1920, 25.);
    }
#endif
    return panels().isEmpty() && hud.state()["glassInsetColor"].toString().isEmpty();
}

bool checkDesktopPlayerHeight(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    music.player.current = song(802);
    music.player.state["seekable"] = true;
    music.player.state["duration"] = 180000;
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    struct Viewport {
        double windowHeight;
        double screenHeight;
        double barHeight;
    };
    const Viewport cases[] = {
        {720., 1080., 75.6}, {900., 1080., 79.2}, {1080., 1080., 89.64}, {720., 1440., 100.8}};
    for (const auto &viewport : cases) {
        hud.setDesktopPlayerViewport(viewport.windowHeight, viewport.screenHeight);
        const double scale = viewport.windowHeight / 1080.;
        for (const bool glass : {false, true}) {
            hud.glassBackend = glass ? NativeHud::GlassBackend::Apple : NativeHud::GlassBackend::None;
            hud.draw({{"mode", "archive"}, {"glassCase", glass}}, 1920., 20.);
            const double bottom = glass ? 1080. - GlassPlayerBar::EdgeInset : 1080.;
            const auto play = getHit(hud.hits, "player:toggle");
            if (!hud.playerBounds || !hud.playerSeekRect ||
                !hud.playerBounds->contains(*hud.playerSeekRect) || play.isEmpty()) {
                return false;
            }
            // The input shield extends six stage units above the painted row for the seek control.
            const double paintedHeight =
                glass ? hud.glassPlayerSurface.bounds.height() : hud.playerBounds->height() - 6.;
            const double playY = play["y"].toDouble() + play["height"].toDouble() / 2.;
            if (!qFuzzyCompare(paintedHeight * scale, viewport.barHeight) ||
                !qFuzzyCompare(hud.playerBounds->bottom(), bottom) ||
                !qFuzzyCompare(playY, bottom - paintedHeight / 2.)) {
                return false;
            }
        }
    }
    return true;
}

bool checkGlassArchiveCounter(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    music.current = song(802);
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    // 复现应用窗口略低于屏幕时，玻璃与标准播放条上方空间缩小的布局。
    hud.setDesktopPlayerViewport(820., 1000.);
    const auto number = MusicData::pad(music.libraryIndex() + 1);
    for (const bool glassCase : {true, false}) {
        hud.draw(QJsonObject{{"mode", "archive"}, {"glassCase", glassCase}}, 1640, glassCase ? 20. : 21.);
        double counterBottom = 0.;
        double sessionTop = 0.;
        for (const auto &value : hud.commands) {
            const auto command = value.toArray();
            if (command.at(0) != "text") {
                continue;
            }
            if (command.at(1) == number && command.at(2).toDouble() == 60.) {
                counterBottom = command.at(3).toDouble() + command.at(4).toDouble();
            } else if (command.at(2).toDouble() == 75.) {
                sessionTop = command.at(3).toDouble();
            }
        }
        if (!(counterBottom > 0. && counterBottom < sessionTop)) {
            qCritical() << "Archive counter overlapped footer session label" << glassCase << counterBottom
                        << sessionTop;
            return false;
        }
    }

    return true;
}

bool checkGlassDiscovery(Glyphs &glyphs) {
    ResponsiveHudLayout onePagePolicy;
    onePagePolicy.resize(393. * 1080. / 852.);
    DiscoverMusicCard::Model onePageModel;
    onePageModel.glass = true;
    onePageModel.onePage = true;
    const auto addRail = [&](QString id, QString title, QString kind, int count) {
        auto &section = onePageModel.sections.emplaceBack();
        section.id = id;
        section.title = title;
        section.featured = id == "featured";
        section.english = "FEATURED / INDEX";
        for (int i = 0; i < count; ++i) {
            auto &entry = section.entries.emplaceBack();
            entry.index = i;
            entry.section = id;
            entry.image = "wide-cover";
            entry.imageAspect = 2.;
            entry.kind = kind;
            entry.title = i == 0 ? "晨间播放列表" : "轻松时光";
            entry.artist = "测试音乐人";
        }
    };
    addRail("daily", "为你推荐", "playlist", 3);
    addRail("recent", "最近播放", "song", 4);
    addRail("featured", "精选推荐", "playlist", 4);
    addRail("charts", "歌曲榜", "song", 8);
    addRail("albums", "专辑榜", "album", 4);
    addRail("history", "本机历史", "song", 6);
    onePagePolicy.setDiscover(onePageModel);
    QJsonArray discoveryCommands;
    QJsonArray discoveryHits;
    onePagePolicy.arrange(discoveryCommands, discoveryHits,
                          {{"modal", "discover"}, {"glassCase", true}}, "discover", glyphs);
    const double unit = onePagePolicy.unit();
    const auto item = [&](const QString &id) {
        const auto rect = hudHitRect(getHit(discoveryHits, "discover:item:" + id));
        return QRectF(rect.topLeft() / unit, rect.size() / unit);
    };
    const auto personal = item("daily:0");
    const auto recent = item("recent:0");
    if (!hasHudText(discoveryCommands, "为你推荐") || hasHudText(discoveryCommands, "FEATURED / INDEX") ||
        hasHudText(discoveryCommands, "PLAYLIST / 歌单") || personal.height() <= personal.width() ||
        std::abs(recent.width() - 158.) > .01 || recent.top() <= personal.bottom() ||
        hasAction(discoveryHits, "mobile:play-discover:featured:0") ||
        hasAction(discoveryHits, "mobile:play-discover:daily:0")) {
        qCritical() << "Glass discovery lost navigation or repeated its metadata";
        return false;
    }
    // 宽图两端红色，居中裁方后只应看见绿色，角落应露出页面底色。
    QImage wideCover(400, 200, QImage::Format_RGB32);
    wideCover.fill(Qt::red);
    QPainter stripes(&wideCover);
    stripes.fillRect(100, 0, 200, 200, Qt::green);
    stripes.end();
    QImage discoveryImage(393, 852, QImage::Format_ARGB32_Premultiplied);
    discoveryImage.fill(Qt::transparent);
    QPainter discoveryPainter(&discoveryImage);
    discoveryPainter.scale(852. / 1080., 852. / 1080.);
    glyphs.commands(discoveryPainter, discoveryCommands, [&](QString key) {
        return key == "wide-cover" ? wideCover : QImage();
    });
    discoveryPainter.end();
    const auto captureRoot = qEnvironmentVariable("RHINE_HUD_CAPTURE_DIR");
    if (!captureRoot.isEmpty()) {
        QDir().mkpath(captureRoot);
        discoveryImage.save(captureRoot + "/discover-glass-crop.png");
    }
    const auto paper = discoveryImage.pixelColor(10, 170);
    const int x = qRound(recent.left());
    const int y = qRound(recent.top());
    const int edge = qRound(recent.width()) - 1;
    for (int dx : {0, edge}) {
        for (int dy : {0, edge}) {
            if (discoveryImage.pixelColor(x + dx, y + dy) != paper) {
                qCritical() << "Discovery artwork lost a rounded corner" << dx << dy;
                return false;
            }
        }
    }
    if (discoveryImage.pixelColor(x + 8, y + 70) != QColor(Qt::green) ||
        discoveryImage.pixelColor(x + edge - 8, y + 70) != QColor(Qt::green)) {
        qCritical() << "Glass discovery did not crop the image inside the visible rounded frame";
        return false;
    }
    const auto draw = [&] {
        onePagePolicy.arrange(discoveryCommands, discoveryHits,
                              {{"modal", "discover"}, {"glassCase", true}}, "discover", glyphs);
    };
    // 高频惯性帧应持续前进，平移不应让圆角封面缓存失效。
    onePagePolicy.setMotion(1., false);
    if (!onePagePolicy.startFlick(600. * unit, {})) {
        qCritical() << "Discovery did not start vertical momentum";
        return false;
    }
    double lastTop = recent.top();
    for (int frame = 1; frame <= 8; ++frame) {
        onePagePolicy.setMotion(1. + frame / 120., false);
        onePagePolicy.advanceFlick();
        draw();
        const double top = item("recent:0").top();
        if (top >= lastTop || !onePagePolicy.animating(1. + frame / 120.)) {
            qCritical() << "Discovery momentum stalled at frame" << frame;
            return false;
        }
        lastTop = top;
    }
    onePagePolicy.stopFlick();
    const auto priorHits = glyphs.scaledImageCacheHits();
    QPainter scrolled(&discoveryImage);
    scrolled.scale(852. / 1080., 852. / 1080.);
    glyphs.commands(scrolled, discoveryCommands, [&](QString) { return wideCover; });
    scrolled.end();
    if (glyphs.scaledImageCacheHits() == priorHits) {
        qCritical() << "Scrolling invalidated all discovery cover crops";
        return false;
    }
    onePagePolicy.focusDiscoverSection("featured");
    draw();
    const auto banner = item("featured:0");
    const auto first = item("charts:0");
    const auto fourth = item("charts:3");
    if (!hasHudText(discoveryCommands, "精选推荐") || banner.width() <= banner.height() ||
        first.top() <= banner.bottom() || std::abs(fourth.top() - first.top() - 168.) > .01 ||
        first.left() != fourth.left() || item("charts:4").left() <= first.right()) {
        qCritical() << "Discovery spotlight or grouped track geometry mismatch";
        return false;
    }
    onePagePolicy.scroll(500. * unit, "charts");
    draw();
    const auto visible = onePagePolicy.discoverVisibleEntries(onePageModel);
    if (std::abs(item("charts:7").right() - 373.) > .01 || !visible.contains({3, 7}) ||
        item("charts:4").top() != first.top() || item("featured:0") != banner) {
        qCritical() << "Discovery scrolling broke track hit testing or artwork prefetch";
        return false;
    }
    onePagePolicy.focusDiscoverSection("history");
    const auto beforeDraw = onePagePolicy.discoverVisibleEntries(onePageModel);
    draw();
    if (beforeDraw != onePagePolicy.discoverVisibleEntries(onePageModel) || item("history:5").isEmpty() ||
        !item("history:6").isEmpty() || item("history:3").bottom() > 708.) {
        qCritical() << "Discovery last-section jump did not respect the footer or partial column";
        return false;
    }
    return true;
}

bool checkPortraitCollectionPicker(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    NativeHud hud(&host, &glyphs, &music, {});
    hud.dark = true;
    hud.reduced = true;
    const QJsonArray rows{
        QJsonObject{{"position", 0}, {"title", "喜爱歌曲"}, {"artist", "232 首"}},
        QJsonObject{{"position", 2}, {"title", "资料库歌曲"}, {"artist", "359 首"}},
        QJsonObject{{"position", 5}, {"title", "星穹铁道 · 洞穴寓言（中篇）"}, {"artist", "HOYO-MiX"}},
        QJsonObject{{"position", 8}, {"title", "衝撃 - Single"}, {"artist", "1 首"}}};
    QJsonObject frame{{"mode", "archive"}, {"glassCase", true}, {"selected", 0}};
    const auto draw = [&](double progress) {
        frame["archiveOverview"] = progress;
        hud.draw(frame, 393. * 1080. / 852., 2. - progress, 393.);
        for (const auto &entry : hud.commands) {
            const auto op = entry.toArray();
            if (op.at(0) == "vertical-mask" && op.at(6).toDouble() < 0.) {
                return op.at(1).toArray().at(3).toDouble();
            }
        }
        return 0.;
    };
    hud.setArchiveOverviewSelection(0, true, true, rows);
    if (draw(1.) != 1. || !hasHudText(hud, "232 首") || !hasHudText(hud, "HOYO-MiX") ||
        !hasAction(hud.hits, "archive:overview:choose:5") || hasHudText(hud, "▶ 全部") ||
        !getHit(hud.hits, "archive:overview:choose:0")["label"].toString().contains("已选中")) {
        qCritical() << "Portrait collection metadata, selection or routing mismatch";
        return false;
    }
    const auto folder = qEnvironmentVariable("RHINE_HUD_CAPTURE_DIR");
    if (!folder.isEmpty()) {
        QDir().mkpath(folder);
        QImage image(393, 852, QImage::Format_ARGB32_Premultiplied);
        image.fill(QColor("#0b1627"));
        QPainter painter(&image);
        painter.scale(852. / 1080., 852. / 1080.);
        glyphs.commands(painter, hud.commands, [&](QString key) { return host.image(key); });
        painter.end();
        image.save(folder + "/archive-picker-hud.png");
    }
    hud.setArchiveOverviewSelection(std::nullopt);
    const double start = draw(.85);
    const double middle = draw(.3);
    const double tail = draw(.03);
    if (start != 1. || middle != 1. || tail <= 0. || tail >= 1. || draw(0.) != 0.) {
        qCritical() << "Portrait ruler mask disappeared before the scene settled";
        return false;
    }
    return true;
}

bool checkArchiveThemeSwitch(Glyphs &glyphs) {
    QJsonObject source{{"mode", "archive"},
                       {"dark", true},
                       {"archivePlaylist", true},
                       {"archiveColumnsActive", true},
                       {"archiveName", "全部歌曲"},
                       {"archivePlayEnabled", true},
                       {"archivePlayAction", "mobile:play-archive"},
                       {"archiveSort", "none"},
                       {"archiveRows", QJsonArray{song(1), song(2), song(3)}}};
    ResponsiveHudLayout layout;
    QJsonArray commands, hits;
    const auto folder = qEnvironmentVariable("RHINE_HUD_CAPTURE_DIR");
    for (double width : {500., 780.}) {
        layout.resize(width, 393.);
        const double unit = width / 393.;
        for (const bool glass : {false, true, false}) {
            source["glassCase"] = glass;
            layout.arrange(commands, hits, source, "archive", glyphs);
            double right = 0;
            for (const QString route :
                 {"mobile:play-archive", "mobile:playlist-search", "mobile:playlist-sort"}) {
                const auto rect = hudHitRect(getHit(hits, route));
                if (rect.left() < right || rect.right() > width || rect.height() < 44 * unit ||
                    rect.top() < 110 * unit || rect.bottom() > layout.state({})["archiveListY"].toDouble()) {
                    qCritical() << "Archive toolbar bounds" << route << rect << width;
                    return false;
                }
                const QRectF local(rect.topLeft() / unit, rect.size() / unit);
                const auto path = HudUi::roundedRectPath(local, local.height() / 2);
                const auto capsule = [&](const QJsonValue &value) {
                    const auto cmd = value.toArray();
                    return cmd[0] == "fill-path" && cmd[1] == path;
                };
                if (std::any_of(commands.cbegin(), commands.cend(), capsule) != glass) {
                    qCritical() << "Archive toolbar theme mismatch" << route << glass << local;
                    return false;
                }
                right = rect.right();
            }
            if (!folder.isEmpty() && glass) {
                QDir().mkpath(folder);
                QImage image(int(width), 1080, QImage::Format_ARGB32_Premultiplied);
                image.fill(QColor("#0b1627"));
                QPainter painter(&image);
                glyphs.commands(painter, commands, [](QString) { return QImage(); });
                painter.end();
                if (!image.save(folder + "/archive-glass-" + QString::number(width) + ".png")) {
                    return false;
                }
            }
        }
    }
    source["glassCase"] = true;
    source["appleGlass"] = true;
    source["nativeBottomBarInset"] = 190.;
    source["archiveRows"] = QJsonArray{song(1), song(2), song(3), song(4), song(5), song(6)};
    for (const int index : {0, 2, 5}) {
        source["archiveIndex"] = index;
        QVector<HudGlassSurface> layers;
        layout.arrange(commands, hits, source, "archive", glyphs, &layers);
        const double unit = 780. / 393.;
        const double top = layout.state({})["archiveListY"].toDouble();
        const int first = std::clamp(index - 1, 0, 2);
        for (int row = first; row < first + 4; ++row) {
            const auto action = row == index ? QStringLiteral("open") : "mobile:archive:" + QString::number(row);
            const auto rect = hudHitRect(getHit(hits, action));
            if (std::abs(rect.top() - top - (row - first) * 48. * unit) > .01 ||
                std::abs(rect.height() - 48. * unit) > .01 || !hasHudText(commands, "测试歌手") ||
                !hasHudText(commands, "03:00")) {
                qCritical() << "Glass archive row or metadata mismatch" << index << row << rect;
                return false;
            }
        }
    }
    QVector<HudGlassSurface> surfaces;
    layout.arrange(commands, hits, source, "archive", glyphs, &surfaces);
    const auto tools = hudHitRect(getHit(hits, "mobile:playlist-search"))
                           .united(hudHitRect(getHit(hits, "mobile:playlist-sort")));
    const auto play = hudHitRect(getHit(hits, "mobile:play-archive"));
    const auto header = hudHitRect(getHit(hits, "archive:overview:open"));
    if (surfaces.size() != 4 || !surfaces.back().tabBar || !header.contains(surfaces[0].bounds) ||
        surfaces[1].bounds != play || surfaces[2].bounds != tools || play.intersects(tools) ||
        !hasHudText(surfaces[0].commands, "切换") || !hasHudText(surfaces[1].commands, "播放全部") ||
        surfaces[2].commands.isEmpty() || surfaces[2].cornerRadius != tools.height() / 2 ||
        tools.intersects(surfaces.back().bounds)) {
        qCritical() << "Archive accessory placement mismatch" << surfaces.size() << tools;
        return false;
    }
    // 相同数据和选中位置下，两页列表应产生完全相同的绘制命令。
    const auto listCommands = [](const QJsonArray &ops) {
        QJsonArray result;
        bool list = false;
        for (const auto &entry : ops) {
            const auto op = entry.toArray();
            if (op.at(0) == "clip" && op.at(3) == 393 && std::abs(op.at(4).toDouble() - 192.) < .01) {
                list = true;
            }
            if (list || (op.at(0) == "vertical-mask" && op.at(6).toDouble() > 0.)) {
                result.append(op);
            }
        }
        return result;
    };
    const auto homeRows = listCommands(commands);
    auto picker = source;
    picker["archiveOverviewActive"] = true;
    layout.arrange(commands, hits, picker, "archive", glyphs, &surfaces);
    const auto cancel = hudHitRect(getHit(hits, "archive:overview:cancel"));
    if (homeRows.size() < 2 || listCommands(commands) != homeRows) {
        qCritical() << "Collection picker diverged from the archive list";
        return false;
    }
    if (cancel != header || !hasHudText(commands, "选择专辑")) {
        qCritical() << "Switch and return controls changed position" << header << cancel;
        return false;
    }
    source["appleGlass"] = false;
    source["archivePlayEnabled"] = false;
    layout.arrange(commands, hits, source, "archive", glyphs);
    return !hasAction(hits, "mobile:play-archive") && hasAction(hits, "mobile:playlist-search") &&
           hasAction(hits, "mobile:playlist-sort");
}

bool checkThemeContractParity(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    music.current = song(802);
    music.current["albumID"] = QStringLiteral("album-802");
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    const auto hasCapsule = [](const QJsonArray &commands, const QRectF &rect) {
        const auto path = HudUi::roundedRectPath(rect, rect.height() / 2);
        return std::any_of(commands.cbegin(), commands.cend(), [&](const QJsonValue &value) {
            const auto cmd = value.toArray();
            return cmd[0] == "fill-path" && cmd[1] == path;
        });
    };
    const auto checkHits = [&](const QStringList &actions) {
        return std::all_of(actions.cbegin(), actions.cend(), [&](const QString &action) {
            const auto rect = hudHitRect(getHit(hud.hits, action));
            return rect.width() > 0 && rect.height() > 0;
        });
    };

    QJsonObject frame{{"mode", "detail"}, {"detail", 1.}, {"glassCase", false}};
    hud.dark = true;
    hud.glassBackend = NativeHud::GlassBackend::None;
    hud.draw(frame, 1920., 60.0);
    if (!checkHits({"music:play", "tab:history", "viewer"})) {
        qCritical() << "Rhine theme missing core detail actions";
        return false;
    }

    frame["glassCase"] = true;
    hud.glassBackend = NativeHud::GlassBackend::Frosted;
    hud.draw(frame, 1920., 60.1);
    const auto glassViewer = hudHitRect(getHit(hud.hits, "viewer"));
    if (!checkHits({"music:play", "tab:history", "viewer", "detail:more"}) ||
        !hasCapsule(hud.commands, glassViewer)) {
        qCritical() << "Glass theme missing core actions or capsule viewer button" << glassViewer;
        return false;
    }
    hud.action("detail:more");
    hud.draw(frame, 1920., 60.2);
    const auto panel = hud.detailBounds(1920.);
    for (const QString action : {"music:enqueue", "music:play-next"}) {
        const auto rect = hudHitRect(getHit(hud.hits, action));
        if (rect.isEmpty() || !panel.contains(rect)) {
            qCritical() << "Glass overflow action out of bounds" << action << rect << panel;
            return false;
        }
    }
    hud.key("Escape", false);

    // 切回莱茵主题时，不应残留透明主题的胶囊查看封面路径。
    frame["glassCase"] = false;
    hud.glassBackend = NativeHud::GlassBackend::None;
    hud.draw(frame, 1920., 60.3);
    if (hasCapsule(hud.commands, glassViewer)) {
        qCritical() << "Capsule viewer path leaked into Rhine theme";
        return false;
    }

    // 覆盖深浅色 × 三种材质后端的透明主题组合。
    frame["glassCase"] = true;
    const auto panelPath = HudUi::roundedRectPath(panel, HudUi::Glass.panelRadius);
    for (const bool dark : {true, false}) {
        hud.dark = dark;
        for (const auto backend : {NativeHud::GlassBackend::Apple, NativeHud::GlassBackend::Frosted,
                                   NativeHud::GlassBackend::None}) {
            hud.glassBackend = backend;
            hud.draw(frame, 1920., 61.0 + (dark ? 1. : 0.) + int(backend) * 0.1);
            if (!checkHits({"music:play", "tab:history", "viewer"})) {
                qCritical() << "Glass combination missing core actions" << dark << int(backend);
                return false;
            }
            if (backend == NativeHud::GlassBackend::Apple) {
                if (hud.glassPageSurface.cornerRadius != HudUi::Glass.panelRadius) {
                    qCritical() << "Apple glass panel radius mismatch" << dark
                                << hud.glassPageSurface.cornerRadius;
                    return false;
                }
            } else if (backend == NativeHud::GlassBackend::Frosted) {
                const bool hasFrosted =
                    std::any_of(hud.commands.cbegin(), hud.commands.cend(), [](const QJsonValue &value) {
                        const auto cmd = value.toArray();
                        return cmd[0] == "frosted-panel" && cmd[6].toDouble() == HudUi::Glass.panelRadius;
                    });
                if (!hasFrosted) {
                    qCritical() << "Frosted glass panel radius mismatch" << dark;
                    return false;
                }
            } else {
                const bool hasSolidPanel =
                    std::any_of(hud.commands.cbegin(), hud.commands.cend(), [&](const QJsonValue &value) {
                        const auto cmd = value.toArray();
                        return cmd[0] == "fill-path" && cmd[1] == panelPath;
                    });
                if (!hasSolidPanel) {
                    qCritical() << "Solid glass fallback missing rounded panel" << dark;
                    return false;
                }
            }
        }
    }

    // 验证竖屏音质偏好页在透明主题下使用冷蓝色强调色，而非硬编码莱茵金色。
    ResponsiveHudLayout portrait;
    portrait.resize(500., 393.);
    portrait.setQuality({QStringLiteral("无损"),
                         QStringLiteral("SQ"),
                         QStringLiteral("LOSSLESS"),
                         QStringLiteral("hires"),
                         {{QStringLiteral("lossless"), QStringLiteral("无损"), QStringLiteral("LOSSLESS"),
                           QStringLiteral("无损编码")},
                          {QStringLiteral("hires"), QStringLiteral("高解析无损"),
                           QStringLiteral("HI-RES AUDIO"), QStringLiteral("高解析录音")}}});
    QJsonObject qualitySource{{"mode", "detail"},
                              {"modal", "quality"},
                              {"dark", true},
                              {"glassCase", true},
                              {"providerName", "测试音乐源"}};
    QJsonArray qCommands, qHits;
    portrait.arrange(qCommands, qHits, qualitySource, "quality", glyphs);
    const auto expectedAccent = HudUi::Glass.palette(true).accent;
    const auto sameColor = [](const QJsonArray &lhs, const QJsonArray &rhs) {
        if (lhs.size() < 3 || rhs.size() < 3) {
            return false;
        }
        return std::abs(lhs[0].toDouble() - rhs[0].toDouble()) < 0.01 &&
               std::abs(lhs[1].toDouble() - rhs[1].toDouble()) < 0.01 &&
               std::abs(lhs[2].toDouble() - rhs[2].toDouble()) < 0.01;
    };
    const bool hasBlueCheck = std::any_of(qCommands.cbegin(), qCommands.cend(), [&](const QJsonValue &value) {
        const auto cmd = value.toArray();
        return cmd[0] == "ellipse" && sameColor(cmd[1].toArray(), expectedAccent);
    });
    if (!hasBlueCheck) {
        qCritical() << "Portrait glass quality page did not use glass accent color";
        return false;
    }

    // 验证页脚不再绘制 POWERED BY RHINE LAB。
    hud.dark = true;
    hud.glassBackend = NativeHud::GlassBackend::Frosted;
    hud.draw(frame, 1920., 64.0);
    const bool hasPoweredBy =
        std::any_of(hud.commands.cbegin(), hud.commands.cend(), [](const QJsonValue &v) {
            const auto cmd = v.toArray();
            return cmd[0] == "text" && cmd[1].toString().contains(QStringLiteral("POWERED BY"));
        });
    if (hasPoweredBy) {
        qCritical() << "Footer should no longer render POWERED BY RHINE LAB";
        return false;
    }

    // 验证桌面音质弹窗在透明主题下不再在重点圆角卡片下方画出直线。
    hud.modal = QStringLiteral("quality");
    hud.draw(frame, 1920., 64.2);
    const bool hasFeaturedUnderline =
        std::any_of(hud.commands.cbegin(), hud.commands.cend(), [](const QJsonValue &v) {
            const auto cmd = v.toArray();
            if (cmd[0] != "fill" || cmd[5].toDouble() != 1.) {
                return false;
            }
            const double y = cmd[3].toDouble();
            return std::abs(y - (122. + 278. + 174.)) < 1.5;
        });
    if (hasFeaturedUnderline) {
        qCritical() << "Featured quality card in glass theme should not have a straight underline";
        return false;
    }

    // 验证透明主题下设置下拉菜单采用统一圆角浮层容器和 ✓ 选中标记。
    hud.modal = QStringLiteral("settings");
    hud.draw(frame, 1920., 64.3);
    hud.action(QStringLiteral("settings:category:interface"));
    hud.draw(frame, 1920., 64.4);
    hud.action(QStringLiteral("expand:theme"));
    hud.draw(frame, 1920., 64.5);
    const bool hasCheckmark =
        std::any_of(hud.commands.cbegin(), hud.commands.cend(), [](const QJsonValue &v) {
            const auto cmd = v.toArray();
            return cmd[0] == "text" && cmd[1].toString() == QStringLiteral("✓");
        });
    if (!hasCheckmark) {
        qCritical() << "Glass settings dropdown missing selected checkmark";
        return false;
    }
    // 验证下拉菜单展开后，点击其他设置行或空白区域只会命中收起遮罩，不会误改底层设置。
    const auto topHitAt = [&](const QPointF &point) {
        QString topAction;
        for (const auto &entry : hud.hits) {
            const auto hit = entry.toObject();
            if (QRectF(hit["x"].toDouble(), hit["y"].toDouble(), hit["width"].toDouble(),
                       hit["height"].toDouble())
                    .contains(point)) {
                topAction = hit["action"].toString();
            }
        }
        return topAction;
    };
    const auto themeTrigger = hudHitRect(getHit(hud.hits, "expand:theme"));
    const auto optionHit = hudHitRect(getHit(hud.hits, "setting:theme:light"));
    const auto sidebarRow = hudHitRect(getHit(hud.hits, "settings:category:lyrics"));
    if (themeTrigger.isEmpty() || optionHit.isEmpty() || optionHit.intersects(themeTrigger) ||
        topHitAt(optionHit.center()) != QStringLiteral("setting:theme:light") ||
        topHitAt(themeTrigger.center()) != QStringLiteral("expand:theme") ||
        (!sidebarRow.isEmpty() &&
         topHitAt(sidebarRow.center()) != QStringLiteral("settings:dismiss-options")) ||
        topHitAt(QPointF(themeTrigger.left() - 120., themeTrigger.center().y())) !=
            QStringLiteral("settings:dismiss-options") ||
        topHitAt(QPointF(200., 200.)) != QStringLiteral("settings:dismiss-options")) {
        qCritical() << "Settings dropdown dismiss mask failed to block surrounding controls" << themeTrigger
                    << optionHit << sidebarRow;
        return false;
    }
    hud.expandedPreference.clear();

    // 验证透明主题下音乐来源选中卡片显示 ✓ 当前平台 徽章，不再绘制左侧竖条。
    hud.action(QStringLiteral("settings:category:sources"));
    hud.draw(frame, 1920., 64.6);
    const bool hasActiveBadge =
        std::any_of(hud.commands.cbegin(), hud.commands.cend(), [](const QJsonValue &v) {
            const auto cmd = v.toArray();
            return cmd[0] == "text" && cmd[1].toString() == QStringLiteral("✓ 当前平台");
        });
    if (!hasActiveBadge) {
        qCritical() << "Glass provider card missing active badge";
        return false;
    }

    // 验证队列移除按钮 × 在透明主题下为标准正圆（宽高相等）。
    PlaybackQueueCard::Model queueModel;
    queueModel.bounds = {200, 100, 1520, 840};
    queueModel.tracks = QJsonArray{song(1), song(2)};
    queueModel.current = song(1);
    queueModel.currentIndex = 0;
    queueModel.glass = true;
    queueModel.dark = true;
    QRectF removeRect;
    PlaybackQueueCard::Canvas queueCanvas;
    queueCanvas.fill = [](double, double, double, double, QJsonArray) {};
    queueCanvas.text = [](QString, double, double, double, QString, QJsonArray) {};
    queueCanvas.fit = [](QString s, double, double, QString) { return s; };
    queueCanvas.hit = [&](double x, double y, double w, double h, QString action, QString) {
        if (action == QStringLiteral("player:remove:1")) {
            removeRect = QRectF(x, y, w, h);
        }
    };
    queueCanvas.image = [](QString, double, double, double, double) {};
    queueCanvas.surface = [](QRectF, QJsonArray, HudUi::Shape) {};
    PlaybackQueueCard::paint(queueModel, queueCanvas);
    if (removeRect.isEmpty() || removeRect.width() != removeRect.height()) {
        qCritical() << "Queue remove button is not a circle" << removeRect;
        return false;
    }

    // 验证透明主题下 Spotlight 搜索条为单一圆角填充，不再叠加矩形底块造成两段色差。
    hud.glassBackend = NativeHud::GlassBackend::Apple;
    hud.modal = QStringLiteral("search");
    hud.draw(frame, 1920., 64.7);
    const auto spotlightState = hud.state();
    const double spotX = spotlightState["inputX"].toDouble();
    const double spotY = spotlightState["inputY"].toDouble();
    const double spotW = spotlightState["inputWidth"].toDouble();
    const double spotH = spotlightState["inputHeight"].toDouble();
    const auto &spotCommands =
        hud.glassPageSurface.commands.isEmpty() ? hud.commands : hud.glassPageSurface.commands;
    const auto panelBounds = hud.modalBounds(1920.);
    const QRectF bar(panelBounds.left() + 13, spotY, panelBounds.width() - 26, spotH);
    const auto barPath = HudUi::roundedRectPath(bar, bar.height() / 2);
    const bool hasSpotlightBarPath =
        std::count_if(spotCommands.cbegin(), spotCommands.cend(), [&](const QJsonValue &v) {
            const auto cmd = v.toArray();
            return cmd[0] == "fill-path" && cmd[1] == barPath;
        }) == 1;
    const bool hasSpotlightRawFill =
        std::any_of(spotCommands.cbegin(), spotCommands.cend(), [&](const QJsonValue &v) {
            const auto cmd = v.toArray();
            const QRectF rect(cmd[2].toDouble(), cmd[3].toDouble(), cmd[4].toDouble(), cmd[5].toDouble());
            return cmd[0] == "fill" && (rect == bar || rect == QRectF(spotX, spotY, spotW, spotH));
        });
    if (!hasSpotlightBarPath || hasSpotlightRawFill) {
        qCritical() << "Glass spotlight search bar should use a single rounded fill-path"
                    << hasSpotlightBarPath << hasSpotlightRawFill;
        return false;
    }

    // 验证透明主题下非 Spotlight（歌单内）搜索不绘制「检索词」标签且居中对齐 54px 输入框。
    QJsonObject playlistFrame{{"mode", "detail"}, {"detail", 1.}, {"glassCase", true}};
    music.current = QJsonObject{
        {"id", "pl-1"}, {"kind", "playlist"}, {"title", "Test Playlist"}, {"count", 1}};
    music.lists[0] = QJsonArray{song(802)};
    hud.modal.clear();
    hud.draw(playlistFrame, 520., 64.8);
    hud.action(QStringLiteral("mobile:playlist-search"));
    hud.draw(playlistFrame, 1920., 64.9);
    const auto scopedGlassState = hud.state();
    const auto &scopedCommands =
        hud.glassPageSurface.commands.isEmpty() ? hud.commands : hud.glassPageSurface.commands;
    const bool hasGlassQueryLabel =
        std::any_of(scopedCommands.cbegin(), scopedCommands.cend(), [](const QJsonValue &v) {
            const auto cmd = v.toArray();
            return cmd[0] == "text" && cmd[1].toString().contains(QStringLiteral("检索词"));
        });
    if (scopedGlassState["playlistSearchScoped"].toBool() &&
        (hasGlassQueryLabel || scopedGlassState["inputHeight"].toDouble() != 54.)) {
        qCritical() << "Glass scoped search toolbar mismatch" << hasGlassQueryLabel
                    << scopedGlassState["inputHeight"];
        return false;
    }

    hud.modal.clear();
    return true;
}

bool checkSettingsThemeBounds(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    const QJsonObject frame{{"mode", "archive"}, {"glassCase", true}};
    for (const QString page : {"settings", "tuning"}) {
        NativeHud hud(&host, &glyphs, &music, {});
        hud.dark = true;
        hud.glassBackend = NativeHud::GlassBackend::None;
        hud.draw(frame, 1920., 1.);
        hud.openModal(page);
        hud.draw(frame, 1920., 1.05);
        const bool entering = hasHudText(hud, QStringLiteral("RHINE LAB"));
        hud.draw(frame, 1920., 2.);
        if (!entering || !hud.motion.finished() || !hasHudText(hud, QStringLiteral("RHINE LAB"))) {
            qCritical() << "Glass settings lost archive underlay" << page << entering;
            return false;
        }
    }
    SettingsCard::RowModel row;
    row.descriptor = SettingsSchema::find("theme");
    row.choices = {{"light", "浅色"}, {"dark", "深色"}};
    row.expanded = true;
    SettingsCard::Layout layout;
    layout.viewport = {30, 200, 600, 380};
    SettingsCard::SectionLayout section;
    section.rows.append({&row, 1., {}, {310, 650, 300, 48}, true});
    layout.sections.append(section);
    for (double initial : {94., 240., 474.}) {
        const auto scroll = SettingsCard::revealExpandedControl(layout, initial);
        const auto trigger = section.rows.first().control.translated(0, -scroll);
        const auto cells = SettingsCard::choiceMenu(row, trigger, layout.viewport, 48, 0);
        if (!layout.viewport.contains(trigger) || cells.size() != 2 ||
            !layout.viewport.contains(cells.front().bounds.united(cells.back().bounds)) ||
            std::abs(scroll - initial) > 24. || (initial == 240. && scroll != initial)) {
            qCritical() << "Dropdown exceeds viewport or jumps" << initial << scroll << trigger;
            return false;
        }
    }
    return true;
}

bool checkGlassSettingsGroups(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    hud.dark = true;
    const QJsonObject frame{{"mode", "archive"}, {"glassCase", true}, {"detail", 1}, {"selected", 0}};
    const auto draw = [&](const QString &name) {
        hud.draw(frame, 393. * 1080. / 852., 1., 393.);
        const auto folder = qEnvironmentVariable("RHINE_HUD_CAPTURE_DIR");
        if (!folder.isEmpty() && !name.isEmpty()) {
            QDir().mkpath(folder);
            QImage image(393, 852, QImage::Format_ARGB32_Premultiplied);
            image.fill(Qt::transparent);
            QPainter painter(&image);
            painter.scale(852. / 1080., 852. / 1080.);
            glyphs.commands(painter, hud.commands, [&](QString key) { return host.image(key); });
            painter.end();
            image.save(folder + "/settings-" + name + ".png");
        }
    };
    hud.openModal("settings");
    draw("index");
    const auto sources = hudHitRect(getHit(hud.hits, "settings:category:sources"));
    const auto appearance = hudHitRect(getHit(hud.hits, "settings:category:interface"));
    if (sources.isEmpty() || appearance.size() != sources.size() ||
        std::abs(appearance.bottom() - sources.top()) > .01) {
        qCritical() << "Glass settings category alignment mismatch" << appearance << sources;
        return false;
    }
    hud.action("settings:category:interface");
    draw("interface");
    const auto theme = hudHitRect(getHit(hud.hits, "expand:theme"));
    const double cy = theme.center().y() * 852. / 1080.;
    const bool outlined = std::any_of(hud.commands.cbegin(), hud.commands.cend(), [&](const auto &entry) {
        const auto cmd = entry.toArray();
        if (cmd.at(0) != "path") {
            return false;
        }
        const auto chip = glyphs.path(cmd.at(1).toString()).boundingRect();
        return std::abs(chip.center().y() - cy) < 1. && chip.right() > 340. &&
               chip.width() > 44. && chip.width() < 160. && chip.height() >= 28. && chip.height() < 44.;
    });
    if (theme.isEmpty() || !outlined) {
        qCritical() << "Collapsed theme choice is missing its visible button" << theme << cy;
        return false;
    }
    hud.action("settings:index");
    draw({});
    hud.action("settings:category:playback");
    draw("playback");
    hud.action("settings:index");
    draw({});
    hud.action("settings:category:sources");
    draw("sources");
    return hasAction(hud.hits, "settings:index");
}

bool checkHudGlassMaterials(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    const auto record = [](const char *name, bool passed) {
        if (!passed) {
            qCritical() << "Native HUD check failed:" << name;
        }
        return passed;
    };
    bool ok = record("glass player theme, layout and input", checkGlassPlayerBar(host, glyphs, content));
    ok &= record("desktop player height and hit regions", checkDesktopPlayerHeight(host, glyphs, content));
    ok &= record("settings fallback, dropdown bounds", checkSettingsThemeBounds(host, glyphs, content));
    ok &= record("settings stepper padding", checkRenderScaleStepper(glyphs));
    ok &= record("glass settings groups", checkGlassSettingsGroups(host, glyphs, content));
    ok &= record("glass discovery artwork", checkGlassDiscovery(glyphs));
    ok &= record("portrait collection picker", checkPortraitCollectionPicker(host, glyphs, content));
    ok &= record("archive toolbar theme and hit regions", checkArchiveThemeSwitch(glyphs));
    ok &= record("dual-theme contract parity and material matrix",
                 checkThemeContractParity(host, glyphs, content));
    ok &= record("glass archive counter clears the session label",
                 checkGlassArchiveCounter(host, glyphs, content));
    ok &= record("glass play and pause keyframes and interruption", checkGlassPlayMotion(glyphs));
    ok &= record("queue feedback material and progress clearance",
                 checkQueueFeedbackMaterials(host, glyphs, content));
    ok &= record("glass page motion and solid fallback", checkGlassPageMotion(host, glyphs, content));
    ok &= record("Qt frosted panels, contrast and layout scope", checkFrostedHud(host, glyphs, content));
    ok &= record("glass discovery and search inset colors", checkGlassInsetColors(host, glyphs, content));
    ok &= record("portrait Liquid Glass surfaces and transport controls",
                 checkPortraitLiquidGlass(host, glyphs, content));
    return ok;
}

bool checkDetailIdReveal(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    music.current = song(0);
    NativeHud hud(&host, &glyphs, &music, {});
    const QJsonObject detail{{"mode", "detail"}, {"detail", 1}};
    const auto labelAt = [&](double time) -> QString {
        hud.draw(detail, 1920, time);
        for (const auto &value : hud.commands) {
            const auto cmd = value.toArray();
            // ID 随播放栏和页脚上下移动，用左列的大字号定位。
            if (cmd[0] == "text" && cmd[2] == 60 && cmd[4] == 37 * hud.textScale()) {
                return cmd[1].toString();
            }
        }
        return {};
    };
    const auto previousPreference = host.preference("song-id");
    const auto hiddenCaption = labelAt(10.);
    const bool hiddenByDefault = hiddenCaption.isEmpty();
    const bool wasOffline = host.offline;
    host.offline = false;
    const auto restoreOffline = qScopeGuard([&host, wasOffline] { host.offline = wasOffline; });
    host.setPreference("song-id", QStringLiteral("on"));
    music.current["id"] = "0xabcdef012345";
    const auto first = labelAt(10.);
    const auto partial = labelAt(10.15);
    const auto settled = labelAt(12.);
    const auto reduced = labelAt(13.);
    const bool firstAnimated = first.size() == 10 && first != partial && partial.startsWith("0X") &&
                               partial != "0XABCDEF01";
    const bool revealed = firstAnimated && settled == "0XABCDEF01" && !hud.animating(12.);
    hud.reduced = true;
    music.current["id"] = QStringLiteral("abcde0123🎵-song");
    const auto reducedLabel = labelAt(13.);
    const bool reducedReveal = reducedLabel == QStringLiteral("abcde0123🎵") &&
                               music.current["id"] == QStringLiteral("abcde0123🎵-song");
    host.setPreference("song-id", previousPreference.isEmpty() ? QStringLiteral("off") : previousPreference);
    if (!hiddenByDefault) {
        qCritical() << "Detail song ID was visible before explicitly enabling song-id" << hiddenCaption;
    }
    if (!revealed || !reducedReveal) {
        qCritical() << "Detail ID reveal diagnostics" << "preference" << host.preference("song-id") << "first"
                    << first << "partial" << partial << "settled" << settled << "animating" << hud.animating(12.)
                    << "reducedFlag" << hud.reduced << "reducedLabel" << reducedLabel << "earlierReduced" << reduced;
    }
    return hiddenByDefault && revealed && reducedReveal;
}

bool checkCoverControls(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    music.current = MusicData::item("song", "cover-test-id", "Cover test");
    NativeHud hud(&host, &glyphs, &music, {});
    for (double width : {1920., 500.}) {
        for (const auto &surface : {QStringLiteral("clear"), QStringLiteral("frosted")}) {
            hud.draw({{"mode", "detail"}, {"viewer", true}, {"viewerState", QJsonObject{{"surface", surface}}}},
                     width, 30.);
            QStringList choices;
            for (const auto &hit : hud.hits) {
                const auto item = hit.toObject();
                if (item["label"].toString().endsWith(QStringLiteral("，已选中"))) {
                    choices.append(item["action"].toString());
                }
            }
            if (choices != QStringList{"viewer:" + surface} ||
                !hasAction(hud.hits, "viewer:clear") || !hasAction(hud.hits, "viewer:frosted")) {
                return false;
            }
            for (const auto &value : hud.commands) {
                const auto cmd = value.toArray();
                if (cmd[0] == "text" && cmd[1] == music.current["id"]) {
                    return false;
                }
            }
        }
    }
    return true;
}

bool checkTitleMarquees(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    const auto longTitle = QStringLiteral("很长的唱片标题 ").repeated(12);
    PlayerBar::State state;
    state.album = longTitle;
    const QRectF row(0, 984, 1920, PlayerBar::RowHeight);
    state.albumScrollTime = .5;
    const auto waiting = PlayerBar::render(state, row, false, glyphs);
    state.albumScrollTime = 1.5;
    const auto moving = PlayerBar::render(state, row, false, glyphs);
    state.albumScrollTime = 1000.;
    const auto settled = PlayerBar::render(state, row, false, glyphs);
    state.albumScrollTime += 1.;
    const auto later = PlayerBar::render(state, row, false, glyphs);
    if (!waiting.albumScrolling || !moving.albumScrolling || waiting.commands == moving.commands ||
        settled.albumScrolling || later.albumScrolling || settled.commands != later.commands) {
        qCritical() << "Player album title did not stop marqueeing after one pass";
        return false;
    }

    MusicLibrary music(&host, content);
    music.refreshArchive();
    const auto track = song(0);
    if (!music.openArchiveSnapshot(longTitle, {track}, track, false)) {
        return false;
    }
    HudSceneActions scene;
    scene.mode = [](QString) {};
    NativeHud hud(&host, &glyphs, &music, scene);
    const QJsonObject frame{{"mode", "archive"}};
    hud.draw(frame, 1920, 10.);
    if (!hud.marqueeActive()) {
        qCritical() << "Archive marquee slept before its initial delay elapsed";
        return false;
    }
    hud.draw(frame, 1920, 1000.);
    if (hud.marqueeActive() || hud.animating(1000.)) {
        qCritical() << "Archive marquee kept a settled HUD awake";
        return false;
    }
    if (!music.openArchiveSnapshot(QStringLiteral("下一张 ") + longTitle, {track}, track, false)) {
        return false;
    }
    hud.draw(frame, 1920, 1001.);
    if (!hud.marqueeActive()) {
        return false;
    }
    // 较窄宽屏（如 iPad 横屏）下，长标题裁剪/滚动区域右边界必须留出与右侧导航栏的间距。
    for (const double stageWidth : {1440., 1280.}) {
        hud.draw(frame, stageWidth, stageWidth == 1440. ? 10. : 1000.);
        std::optional<double> navHitLeft;
        for (const auto &value : hud.hits) {
            const auto hit = value.toObject();
            const auto action = hit["action"].toString();
            if (action == "discover" || action == "search" || action == "saved" || action == "settings") {
                const double left = hit["x"].toDouble();
                navHitLeft = navHitLeft ? std::min(*navHitLeft, left) : left;
            }
        }
        if (!navHitLeft) {
            qCritical() << "Missing navigation hits at stageWidth" << stageWidth;
            return false;
        }
        double clipRight = -1.;
        for (const auto &value : hud.commands) {
            const auto cmd = value.toArray();
            if (cmd.size() >= 5 && cmd.at(0).toString() == "clip" &&
                std::abs(cmd.at(1).toDouble() - 59.) < .01) {
                clipRight = cmd.at(1).toDouble() + cmd.at(3).toDouble();
                break;
            }
        }
        if (clipRight >= 0. && clipRight >= *navHitLeft) {
            qCritical() << "Archive brand marquee clip overlapped navigation at width" << stageWidth
                        << "clipRight:" << clipRight << "navHitLeft:" << *navHitLeft;
            return false;
        }
        for (const auto &value : hud.hits) {
            const auto hit = value.toObject();
            if (hit["action"].toString() == "music:directory-info" &&
                std::abs(hit["x"].toDouble() - 59.) < .01) {
                const double titleHitRight = hit["x"].toDouble() + hit["width"].toDouble();
                if (titleHitRight >= *navHitLeft) {
                    qCritical() << "Archive brand hit overlapped navigation at width" << stageWidth
                                << "titleHitRight:" << titleHitRight << "navHitLeft:" << *navHitLeft;
                    return false;
                }
            }
        }
    }
    return true;
}

/** 独立 Qt 在减少动效时也应在手势尚未释放的情况下跟随横拖切列。 */
bool checkSceneArchiveDrag(const QString &root) {
    NativeScene scene(root);
    scene.resize(1920, 1080);
    scene.diagnostics(true);
    if (!scene.review("archive")) {
        return false;
    }
    scene.setMode("archive");
    scene.reduced(true);
    const auto before = scene.sample(2.12).value("stats").toObject();
    const auto left = before.value("topLeft").toArray();
    const auto right = before.value("topRight").toArray();
    if (left.size() != 2 || right.size() != 2 || !before.value("selectedCell").isObject()) {
        return false;
    }
    // 按画面里卡片的横轴拖一张卡的宽度，隔离纵向轨道的位移。
    const QPointF delta(right.at(0).toDouble() - left.at(0).toDouble(),
                        right.at(1).toDouble() - left.at(1).toDouble());
    scene.pointer("pointerdown", 960, 540);
    scene.pointer("pointermove", 960 + delta.x() * 1.2, 540 + delta.y() * 1.2);
    const auto during = scene.sample(2.14).value("stats").toObject();
    return during.value("holdingArchive").toBool() &&
           during.value("selectedCell").toObject().value("lane") !=
               before.value("selectedCell").toObject().value("lane");
}

SceneMath::Matrix matrixAt(const QByteArray &bytes, qsizetype index) {
    std::array<float, 16> values;
    std::memcpy(values.data(), bytes.constData() + index * 64, 64);
    SceneMath::Matrix matrix;
    std::copy(values.begin(), values.end(), matrix.values.begin());
    return matrix;
}

SceneMath::Matrix matrixFromJson(const QJsonArray &values) {
    SceneMath::Matrix matrix;
    for (int i = 0; i < 16 && i < values.size(); ++i) {
        matrix.values[i] = values.at(i).toDouble();
    }
    return matrix;
}

bool checkArchivePickRectLattice(const QString &root) {
    NativeScene scene(root);
    scene.resize(1920, 1080);
    if (!scene.review("archive")) {
        qCritical() << "Archive scene fixture failed to load";
        return false;
    }
    scene.setMode("archive");
    scene.reduced(true);
    scene.diagnostics(true);
    QJsonArray songs;
    for (int index = 0; index < 8; ++index) {
        songs.append(song(index + 1));
    }
    const QJsonArray columns{QJsonObject{{"position", 0},
                                         {"key", "archive:lattice:0"},
                                         {"title", "栅格列"},
                                         {"songs", songs},
                                         {"selected", 3}}};
    scene.setArchiveColumns(columns, 0, 3);
    const auto rects = scene.sample(1.6).value("stats").toObject().value("pickRects").toArray();
    if (rects.isEmpty()) {
        qCritical() << "Archive scene reported no pick rects";
        return false;
    }
    // 同一条列内：按行号排好，相邻行的屏幕中心间距必须均匀，否则拾取面与画面对不上。
    QHash<int, QMap<int, double>> lanes;
    for (const auto &entry : rects) {
        const auto rect = entry.toObject();
        lanes[rect.value("lane").toInt()][rect.value("row").toInt()] = rect.value("y").toDouble();
    }
    int checked = 0;
    for (auto it = lanes.cbegin(); it != lanes.cend(); ++it) {
        const auto rows = it.value();
        QVector<QPair<int, double>> ordered;
        for (auto row = rows.cbegin(); row != rows.cend(); ++row) {
            ordered.append({row.key(), row.value()});
        }
        QVector<double> gaps;
        for (int index = 1; index < ordered.size(); ++index) {
            if (ordered.at(index).first - ordered.at(index - 1).first != 1) {
                continue;
            }
            gaps.append(std::abs(ordered.at(index).second - ordered.at(index - 1).second));
        }
        if (gaps.size() < 3) {
            continue;
        }
        double mean = 0.;
        for (const double gap : gaps) {
            mean += gap;
        }
        mean /= gaps.size();
        // 屏幕行距按透视变化（实测 7.5~20px），只要求每段都为正、且不出现量级跳变。
        for (const double gap : gaps) {
            if (gap <= 1. || gap > mean * 4.) {
                qCritical() << "Archive pick lattice has an unusable row gap" << mean << gap << gaps;
                return false;
            }
        }
        checked += int(gaps.size());
    }
    if (checked < 3) {
        qCritical() << "Archive pick lattice had too few adjacent rows" << checked;
        return false;
    }
    // 缝隙兜底：两张相邻卡片中心之间的中点必须仍能点中某张卡（不能返回空），
    // 否则用户点在唱片之间的缝上会完全没反应（#103）。
    {
        QHash<int, QMap<int, QJsonObject>> gapLanes;
        for (const auto &entry : rects) {
            const auto rect = entry.toObject();
            gapLanes[rect.value("lane").toInt()][rect.value("row").toInt()] = rect;
        }
        int gapChecked = 0;
        for (auto lane = gapLanes.cbegin(); lane != gapLanes.cend(); ++lane) {
            const auto rows = lane.value();
            QVector<QJsonObject> ordered;
            for (auto row = rows.cbegin(); row != rows.cend(); ++row) {
                ordered.append(row.value());
            }
            for (int index = 1; index < ordered.size(); ++index) {
                const double x = ordered.at(index).value("x").toDouble();
                const double upper = ordered.at(index - 1).value("y").toDouble();
                const double lower = ordered.at(index).value("y").toDouble();
                const double mid = (upper + lower) / 2;
                if (x < 0. || x > 1920. || mid < 0. || mid > 1080.) {
                    continue;
                }
                if (!scene.archivePick(x, mid)) {
                    qCritical() << "Archive gap: no card under the seam" << lane.key() << mid;
                    return false;
                }
                ++gapChecked;
            }
        }
        if (gapChecked < 2) {
            qCritical() << "Archive gap: too few seams probed" << gapChecked;
            return false;
        }
    }
    // 拾取成本自测：拿一张真实卡片的屏幕中心反复点，给出单次耗时（#103 性能要求）。
    QJsonObject first;
    for (const auto &entry : rects) {
        const auto candidate = entry.toObject();
        if (scene.archivePick(candidate.value("x").toDouble(), candidate.value("y").toDouble())) {
            first = candidate;
            break;
        }
    }
    const double pickX = first.value("x").toDouble();
    const double pickY = first.value("y").toDouble();
    if (!first.isEmpty()) {
        QElapsedTimer timer;
        timer.start();
        int hits = 0;
        for (int index = 0; index < 20000; ++index) {
            if (scene.archivePick(pickX, pickY)) {
                ++hits;
            }
        }
        const double micros = double(timer.nsecsElapsed()) / 1000.0 / 20000.0;
        qInfo() << "[pick cost] usec per pick" << micros << "hits" << hits;
    }
    return true;
}
/** 资料库拾取必须跟画出来的可见面重合（盒脊含在内），不能留死区（#117）。 */
bool checkArchivePickBoundary(const QString &root) {
    NativeScene scene(root);
    scene.resize(1920, 1080);
    if (!scene.review("archive")) {
        qCritical() << "Archive scene fixture failed to load";
        return false;
    }
    scene.setMode("archive");
    scene.reduced(true);
    scene.diagnostics(true);
    QJsonArray songs;
    for (int index = 0; index < 8; ++index) {
        songs.append(song(index + 1));
    }
    QJsonArray columns;
    columns.append(QJsonObject{{"position", 0},
                               {"key", QStringLiteral("archive:scan:0")},
                               {"title", QStringLiteral("扫描列")},
                               {"songs", songs},
                               {"selected", 3}});
    scene.setArchiveColumns(columns, 0, 3);
    const auto rects = scene.sample(1.6).value("stats").toObject().value("pickRects").toArray();
    QHash<QString, QJsonArray> hulls;
    for (const auto &entry : rects) {
        const auto rect = entry.toObject();
        hulls.insert(QStringLiteral("%1/%2").arg(rect.value("lane").toInt()).arg(rect.value("row").toInt()),
                     rect.value("hull").toArray());
    }
    // 该 y 上卡片轮廓的左沿：盒子是凸的，把穿过这条横线的所有棱求交取最小 x 即可。
    const auto silhouetteLeft = [](const QJsonArray &corners, double y) {
        double best = 1e100;
        for (int first = 0; first < corners.size(); ++first) {
            for (int second = first + 1; second < corners.size(); ++second) {
                const int diff = first ^ second;
                if (diff == 0 || (diff & (diff - 1)) != 0) {
                    continue;
                }
                const auto from = corners.at(first).toArray();
                const auto to = corners.at(second).toArray();
                const double fromY = from.at(1).toDouble();
                const double toY = to.at(1).toDouble();
                if ((y < fromY && y < toY) || (y > fromY && y > toY)) {
                    continue;
                }
                const double ratio = fromY == toY ? 0. : (y - fromY) / (toY - fromY);
                best = std::min(best, from.at(0).toDouble() + ratio * (to.at(0).toDouble() - from.at(0).toDouble()));
            }
        }
        return best;
    };
    // 判决：同一列里相邻两张卡的接管点，必须落在后一张卡**画出来的**轮廓左沿上。
    // 旧实现用写死的面板常数，盒脊只覆盖 z 0.017..0.206（模型实际 −0.130..0.197），
    // 于是在这 18~25px 的可见盒脊上点不中（#117 评审：要越过盒脊中线）。
    int checked = 0;
    double worst = 0.;
    for (const double y : {270., 540., 810.}) {
        int previousLane = std::numeric_limits<int>::min();
        int previousRow = std::numeric_limits<int>::min();
        for (int x = 0; x < 1920; ++x) {
            const auto cell = scene.pick(x, y);
            const int lane = cell ? cell->lane : std::numeric_limits<int>::min();
            const int row = cell ? cell->row : std::numeric_limits<int>::min();
            if (lane == previousLane && row == previousRow) {
                continue;
            }
            if (cell && lane == previousLane) {
                const auto key = QStringLiteral("%1/%2").arg(lane).arg(row);
                const auto corners = hulls.value(key);
                const double left = silhouetteLeft(corners, y);
                if (left > -1e90 && left > 3 && left < 1916 && std::abs(x - left) <= 80) {
                    const double delta = std::abs(x - left);
                    if (delta > 4) {
                        qInfo() << "[pick boundary] drift" << delta << "lane" << lane << "row" << row << "x" << x
                                << "silhouetteLeft" << left << "previous lane/row" << previousLane << previousRow;
                    }
                    worst = std::max(worst, delta);
                    ++checked;
                }
            }
            previousLane = lane;
            previousRow = row;
        }
    }
    if (checked < 6) {
        qCritical() << "Archive pick boundary: too few same-lane transitions" << checked;
        return false;
    }
    qInfo() << "[pick boundary] same-lane transitions" << checked << "worst px" << worst;
    if (worst > 3) {
        qCritical() << "Archive pick boundary drifts off the drawn face by" << worst << "px";
        return false;
    }
    return true;
}

bool checkArchiveOverviewDetail(const QString &root) {
    // 透明盒仅在深色模式启用，莱茵盒需覆盖两种明暗模式。
    for (const auto &[dark, glass] : {std::pair{false, false}, std::pair{true, false}, std::pair{true, true}}) {
        NativeScene scene(root);
        scene.resize(1280, 720);
        scene.theme(dark);
        scene.setGlassCase(glass);
        scene.setMode("archive");
        QJsonArray tracks;
        for (int i = 1; i <= 12; ++i) {
            auto track = song(i);
            track["cover"] = QStringLiteral("test-cover-%1").arg(i);
            tracks.append(track);
        }
        scene.setArchiveColumns(
            {QJsonObject{{"position", 0}, {"key", "rack"}, {"title", "Rack"}, {"songs", tracks}}}, 0, 5);
        const auto hasTitle = [](const QJsonObject &frame) {
            const auto spines = frame["archiveSpines"].toArray();
            return std::any_of(spines.cbegin(), spines.cend(), [](const auto &spine) {
                return !spine.toObject()["title"].toString().isEmpty();
            });
        };
        const QSet<QString> expected = glass
            ? QSet<QString>{"Glass_Rack", "Glass_RackGlass"}
            : QSet<QString>{"Frosted_Polymer", "Ivory_Edges", "Optical_Diffuser"};
        const auto hasRackMaterials = [&](const QJsonObject &frame) {
            QSet<QString> materials;
            for (const auto &entry : frame["draws"].toArray()) {
                const auto draw = entry.toObject();
                if (draw["asset"] == "cassette" && draw["instanced"].toBool() && draw["count"].toInt() > 0) {
                    materials.insert(draw["name"].toString());
                }
            }
            if (materials != expected) {
                qCritical() << "Archive rack materials" << materials << "expected" << expected
                            << "overview" << frame["archiveOverview"];
                return false;
            }
            return true;
        };
        const auto near = scene.sample(1.);
        if (!hasTitle(near) || !hasRackMaterials(near) || near["archiveSpineLowDetail"].toBool()) {
            qCritical() << "Near archive must keep full-detail titles and geometry" << glass;
            return false;
        }
        scene.setArchiveGesture(true);
        bool hiddenDuringZoom = false;
        bool farShown = false;
        for (int tick = 61; tick <= 180; ++tick) {
            const auto frame = scene.sample(tick / 60.);
            const bool lowDetail = frame["archiveSpineLowDetail"].toBool();
            const bool titled = hasTitle(frame);
            if (!hasRackMaterials(frame)) {
                return false;
            }
            if (lowDetail && titled) {
                farShown = hiddenDuringZoom && !frame["archiveHudLabels"].toArray().isEmpty() &&
                           frame["archiveOverview"].toDouble() >= .99;
                continue;
            }
            const auto spines = frame["archiveSpines"].toArray();
            const bool hasCover = std::any_of(spines.cbegin(), spines.cend(), [](const auto &spine) {
                return !spine.toObject()["cover"].toString().isEmpty();
            });
            hiddenDuringZoom |= lowDetail && !titled && hasCover;
        }
        if (!farShown) {
            qCritical() << "Zoom-out must hide spine titles before showing coarse titles"
                        << glass << hiddenDuringZoom;
            return false;
        }
        scene.setArchiveGesture(false);
        QJsonObject returned;
        for (int tick = 181; tick <= 320; ++tick) {
            returned = scene.sample(tick / 60.);
            if (!hasRackMaterials(returned)) {
                return false;
            }
        }
        if (!hasTitle(returned) || returned["archiveSpineLowDetail"].toBool()) {
            qCritical() << "Zoom-in must restore full-detail titles and geometry" << glass;
            return false;
        }
    }
    return true;
}

bool checkGlassArchiveScene(const QString &root) {
    QFile model(root + "/glass/archive-cassette.json");
    if (!model.open(QIODevice::ReadOnly)) {
        return false;
    }
    const auto meshes = QJsonDocument::fromJson(model.readAll()).object()["meshes"].toArray();
    const auto topOf = [&meshes](const QString &name) {
        for (const auto &mesh : meshes) {
            const auto part = mesh.toObject();
            if (part["name"] == name) {
                return part["maximum"].toArray().at(1).toDouble();
            }
        }
        return 0.;
    };
    // 俯瞰长焦下，两层只有 0.0002 的间距时会出现深度冲突。为封条保留模型空间余量。
    const double spineTop = topOf("Glass_Spine");
    const double shellTop = topOf("Glass_Glass");
    const double rackTop = topOf("Glass_RackGlass");
    if (shellTop <= 0. || rackTop <= 0. || spineTop - std::max(shellTop, rackTop) < 0.004) {
        qCritical() << "透明盒顶部封条必须高于玻璃顶面" << spineTop << shellTop << rackTop;
        return false;
    }
    NativeScene scene(root);
    constexpr int width = 1280;
    constexpr int height = 720;
    scene.resize(width, height);
    scene.theme(true);
    scene.setGlassCase(true);
    scene.setMode("archive");
    QJsonArray tracks;
    for (int i = 1; i <= 32; ++i) {
        tracks.append(song(i));
    }
    QJsonArray columns;
    for (int i = 0; i < 8; ++i) {
        columns.append(QJsonObject{{"position", i}, {"key", QString::number(i)},
                                   {"title", QString("Archive %1").arg(i)}, {"songs", tracks}});
    }
    scene.setArchiveColumns(columns, 3, 12);
    QJsonObject frame;
    for (int tick = 1; tick <= 180; ++tick) {
        frame = scene.sample(tick / 60.);
    }
    const auto rackDraw = [](const QJsonObject &current, const QString &name) {
        for (const auto &entry : current["draws"].toArray()) {
            auto draw = entry.toObject();
            if (draw["name"] == name && draw["instanced"].toBool() && draw["count"].toInt() > 0) {
                draw.remove("count");
                return draw;
            }
        }
        return QJsonObject{};
    };
    const auto nearShell = rackDraw(frame, "Glass_RackGlass");
    const auto nearDisc = rackDraw(frame, "Glass_Rack");
    if (nearShell.isEmpty() || nearDisc.isEmpty() || !nearShell["transparent"].toBool() ||
        nearShell["depthWrite"].toBool() || nearDisc["transparent"].toBool() || !nearDisc["depthWrite"].toBool()) {
        return false;
    }
    const int glassId = nearShell["id"].toInt();
    const int discId = nearDisc["id"].toInt();
    const auto viewProjection =
        matrixFromJson(frame["projection"].toArray()) * matrixFromJson(frame["view"].toArray());
    const auto selected = frame["stats"].toObject()["selectedCell"].toObject();
    const int selectedLane = selected["lane"].toInt();
    const int selectedRow = selected["row"].toInt();
    const auto rack = scene.drawBuffers.value(glassId);
    QPointF hoverPoint;
    quint32 hoverId = 0;
    int tested = 0;
    for (qsizetype i = 0; i < rack.ids.size(); ++i) {
        const auto id = rack.ids.at(i);
        const int lane = qint16(id >> 16);
        const int row = qint16(id);
        // 只采样前景架仍露出的盒脊，避开抽出的唱片以及遮挡的后排。
        if (lane != selectedLane || row < selectedRow + 2 || row > selectedRow + 8) {
            continue;
        }
        const auto local = SceneMath::Vector{-2.501, 3.25, 0.017};
        const auto clip = viewProjection.point(matrixAt(rack.matrices, i).point(local));
        if (std::abs(clip.x) >= 0.96 || std::abs(clip.y) >= 0.96) {
            continue;
        }
        const QPointF point((clip.x + 1) * width / 2., (1 - clip.y) * height / 2.);
        const auto hit = scene.pick(point.x(), point.y());
        if (!hit || hit->lane != lane || hit->row != row) {
            qCritical() << "透明主题盒脊命中错位" << lane << row;
            return false;
        }
        hoverPoint = point;
        hoverId = id;
        ++tested;
    }
    if (tested < 2) {
        return false;
    }
    scene.pointer("pointermove", hoverPoint.x(), hoverPoint.y());
    scene.sample(3.05);
    const auto spines = scene.drawBuffers.value(ArchiveSpineDrawId);
    const auto hovered = spines.ids.indexOf(hoverId);
    float glow = 0.f;
    if (hovered >= 0 && (hovered + 1) * qsizetype(sizeof(glow)) <= spines.themes.size()) {
        std::memcpy(&glow, spines.themes.constData() + hovered * sizeof(glow), sizeof(glow));
    }
    if (glow <= 0.f) {
        qCritical() << "鼠标指向的盒脊未亮起" << hoverId;
        return false;
    }

    bool checkedOverview = false;
    scene.setArchiveGesture(true);
    for (int tick = 184; tick <= 660; ++tick) {
        if (tick == 540) {
            checkedOverview = frame["archiveOverview"].toDouble() >= .99;
            scene.setArchiveGesture(false);
        }
        frame = scene.sample(tick / 60.);
        if (rackDraw(frame, "Glass_RackGlass") != nearShell || rackDraw(frame, "Glass_Rack") != nearDisc ||
            !scene.drawBuffers.contains(glassId) || !scene.drawBuffers.contains(discId)) {
            qCritical() << "缩放时透明外盖和盘片必须保持相同的网格及材质" << tick;
            return false;
        }
        const auto glass = scene.drawBuffers.value(glassId);
        const bool ordered = std::is_sorted(glass.ids.cbegin(), glass.ids.cend(), [](quint32 left, quint32 right) {
            const auto leftLane = qint16(left >> 16);
            const auto rightLane = qint16(right >> 16);
            if (leftLane != rightLane) {
                return leftLane > rightLane;
            }
            return qint16(left) < qint16(right);
        });
        if (glass.ids.size() < 2 || !ordered) {
            qCritical() << "拉远期间的玻璃混合顺序必须保持由远到近" << tick;
            return false;
        }
        const auto solid = scene.drawBuffers.value(discId);
        for (qsizetype i = 0; i < glass.ids.size(); ++i) {
            const auto solidIndex = solid.ids.indexOf(glass.ids.at(i));
            if (solidIndex < 0 || glass.matrices.mid(i * 64, 64) != solid.matrices.mid(solidIndex * 64, 64) ||
                glass.themes.mid(i * 4, 4) != solid.themes.mid(solidIndex * 4, 4)) {
                qCritical() << "复用的玻璃实例缓冲没有保留同一架位的矩阵与主题数据";
                return false;
            }
        }
    }
    return checkedOverview && frame["archiveOverview"].toDouble() <= .01;
}

bool checkDesktopArchiveScene(const QString &root) {
    NativeScene scene(root);
    scene.resize(1920, 1080);
    scene.setMode("archive");
    scene.reduced(true);
    QJsonArray tracks;
    for (int i = 0; i < 18; ++i) {
        tracks.append(song(i + 1));
    }
    QJsonArray columns{
        QJsonObject{{"position", 0},
                    {"key", "rack-a"},
                    {"title", "好き"},
                    {"songs", tracks},
                    {"selected", 9},
                    {"playing", true}},
        QJsonObject{
            {"position", 1}, {"key", "rack-b"}, {"title", "孤星"}, {"songs", tracks}, {"selected", 9}},
    };
    scene.setArchiveColumns(columns, 0, 9);
    auto frame = scene.sample(1);
    const auto spines = frame.value("archiveSpines").toArray();
    const auto data = scene.drawBuffers.value(ArchiveSpineDrawId);
    if (spines.size() < 2 || data.ids.size() != spines.size() ||
        data.matrices.size() != spines.size() * 64 || !frame["archiveHudLabels"].toArray().isEmpty()) {
        return false;
    }
    scene.setArchiveGesture(true);
    frame = scene.sample(1.025);
    const auto labels = frame["archiveHudLabels"].toArray();
    const auto surfaces = scene.drawBuffers.value(ArchiveHudDrawId);
    const auto rackInstances = scene.drawBuffers.value(ArchiveSpineDrawId);
    if (labels.size() <= 2 || surfaces.matrices.size() != labels.size() * 64 ||
        surfaces.ids.size() != labels.size()) {
        return false;
    }
    for (int i = 0; i < labels.size(); ++i) {
        const auto label = labels.at(i).toObject();
        const int rack = rackInstances.ids.indexOf((surfaces.ids.at(i) << 16) | 12);
        if (rack < 0 || label.contains("x") || label.contains("y") ||
            label["selected"].toBool() != (surfaces.ids.at(i) == 2u) ||
            (label["key"] == "rack-a") != (surfaces.ids.at(i) % 2u == 0u)) {
            return false;
        }
        const auto local = matrixAt(rackInstances.matrices, rack).inverse() * matrixAt(surfaces.matrices, i);
        if (local.direction({0, 0, 1}).dot({0, 1, 0}) < .999 || local.point({}).y < 3.7) {
            qCritical() << "Playlist HUD lost its parent top-plane transform";
            return false;
        }
    }
    scene.resize(1152, 900);
    frame = scene.sample(1.03, false);
    if (scene.drawBuffers.value(ArchiveHudDrawId).matrices != surfaces.matrices) {
        qCritical() << "Resizing the viewport moved a playlist label in world space";
        return false;
    }
    scene.setArchiveGesture(true, -1);
    frame = scene.sample(1.05);
    const auto preview = frame["archiveHudLabels"].toArray();
    const bool highlighted = std::any_of(preview.cbegin(), preview.cend(), [](const auto &value) {
        const auto label = value.toObject();
        return label["selected"].toBool() && label["key"] == "rack-b" && !label["playing"].toBool();
    });
    if (!highlighted || frame["archiveOverview"].toDouble() < .9) {
        return false;
    }
    scene.setArchiveOverviewPositions(QSet<int>{1});
    const auto single = scene.sample(1.065)["archiveHudLabels"].toArray();
    if (single.size() < 2 || !std::all_of(single.cbegin(), single.cend(), [](const auto &entry) {
            return entry.toObject()["position"].toInt(-1) == 1;
        })) {
        qCritical() << "Filtered archive should show only its matching rack";
        return false;
    }
    // Three widely separated source rows must occupy adjacent slots, retaining the source IDs on their tags.
    NativeScene compact(root);
    compact.resize(1920, 1080);
    compact.setMode("archive");
    compact.reduced(true);
    QJsonArray sparse;
    for (int position : {0, 4, 8, 12}) {
        sparse.append(QJsonObject{{"position", position}, {"key", QString::number(position)}, {"songs", tracks}});
    }
    compact.setArchiveColumns(sparse, 4, 0);
    compact.setArchiveOverviewPositions(QSet<int>{0, 8, 12}, 1);
    compact.setArchiveGesture(true);
    const auto packed = compact.sample(1.1)["archiveHudLabels"].toArray();
    const auto tags = compact.drawBuffers.value(ArchiveHudDrawId);
    const auto spinesBySlot = compact.drawBuffers.value(ArchiveSpineDrawId);
    double lastHeight = 0.;
    for (int i = -1; i <= 1; ++i) {
        const int slot = (2 - 1) + i;
        const int tag = tags.ids.indexOf(quint32(slot));
        const int spine = spinesBySlot.ids.indexOf((quint32(quint16(slot)) << 16) | 13u);
        const int expectedSource = i == -1 ? 12 : (i == 0 ? 8 : 0);
        if (tag < 0 || spine < 0 || packed.at(tag).toObject()["position"].toInt(-1) != expectedSource) {
            qCritical() << "Filtered racks left an empty slot or lost their source ID" << slot;
            return false;
        }
        const double height = matrixAt(spinesBySlot.matrices, spine).point({}).y;
        if (i > -1 && height <= lastHeight) {
            qCritical() << "Upper rack did not expose its spine above the preceding rack" << slot << lastHeight << height;
            return false;
        }
        lastHeight = height;
    }
    scene.setArchiveOverviewPositions(QSet<int>{});
    const auto empty = scene.sample(1.075);
    if (!empty["archiveHudLabels"].toArray().isEmpty() || !empty["archiveSpines"].toArray().isEmpty() ||
        !empty["archiveIndexItems"].toArray().isEmpty()) {
        qCritical() << "Empty filter retained a rack or index";
        return false;
    }
    scene.setArchiveOverviewPositions(std::nullopt);
    scene.setArchiveGesture(false);
    columns.append(QJsonObject{{"position", 4}, {"key", "archive:search"}, {"title", "Search"},
                               {"songs", tracks}, {"selected", 9}});
    scene.setArchiveColumns(columns, 4, 9);
    frame = scene.sample(1.1);
    if (!frame["archiveHudLabels"].toArray().isEmpty() ||
        frame["stats"].toObject()["selectedCell"].toObject()["lane"].toInt() != 0) {
        return false;
    }
    // One more column continues to the next copy of rack-a instead of rewinding across the gap.
    scene.setArchiveCommitOffset(-1, 0);
    scene.setArchiveColumns(columns, 0, 9);
    frame = scene.sample(1.15);
    const auto wrapped = frame["stats"].toObject()["selectedCell"].toObject();
    if (wrapped["lane"].toInt() != -1) {
        return false;
    }
    // Multiple vertical turns retain the logical song, and the local scene origin is recentred.
    constexpr int turns = 140;
    scene.setArchiveCommitOffset(0, int(tracks.size()) * turns);
    scene.setArchiveColumns(columns, 0, 9);
    frame = scene.sample(1.2);
    const auto stats = frame["stats"].toObject();
    if (stats["selectedCell"].toObject()["row"].toInt() != wrapped["row"].toInt() + tracks.size() * turns ||
        stats["coordinateOrigin"].toObject()["row"].toInt() <= 0 ||
        frame["archiveSpines"].toArray().isEmpty()) {
        return false;
    }
    // 入场动画收敛后，激活歌单的 3D 文字中心应落在可见舞台正中（1920x984 的中心 960, 492）。
    scene.resize(1920, 1080);
    scene.setArchiveGesture(true);
    for (int i = 1; i <= 12; ++i) {
        frame = scene.sample(1.2 + i * 0.05);
    }
    const auto screenMatrix =
        matrixFromJson(frame["projection"].toArray()) * matrixFromJson(frame["view"].toArray());
    const auto settledLabels = frame["archiveHudLabels"].toArray();
    const auto settledSurfaces = scene.drawBuffers.value(ArchiveHudDrawId);
    const auto settledSpines = scene.drawBuffers.value(ArchiveSpineDrawId);
    constexpr double hudWidth = 2.9 * (2048. / 192.);
    constexpr double anchorU = (5.8 - hudWidth / 2.) / hudWidth;
    bool centeredSelected = false;
    bool liftedDiscOnLeft = false;
    const auto draws = frame["draws"].toArray();
    const bool hudOnTop = std::any_of(draws.cbegin(), draws.cend(), [](const QJsonValue &value) {
        const auto draw = value.toObject();
        return draw["id"].toInt() == ArchiveHudDrawId && !draw["depthTest"].toBool(true) &&
               draw["order"].toInt() >= 100;
    });
    for (int i = 0; i < settledLabels.size(); ++i) {
        if (settledLabels.at(i).toObject()["selected"].toBool()) {
            const auto surface = matrixAt(settledSurfaces.matrices, i);
            const auto clip = screenMatrix.point(surface.point({anchorU, 0., 0.}));
            const double screenX = (clip.x + 1.) * 960.;
            const double screenY = (1. - clip.y) * 540.;
            centeredSelected = std::abs(screenX - 960.) < 2. && std::abs(screenY - 492.) < 2.;
            const int selectedRow = frame["stats"].toObject()["selectedCell"].toObject()["row"].toInt();
            const quint32 discId = (settledSurfaces.ids.at(i) << 16) | quint16(selectedRow);
            const int discIndex = settledSpines.ids.indexOf(discId);
            if (discIndex >= 0) {
                const auto discClip = screenMatrix.point(matrixAt(settledSpines.matrices, discIndex).point({}));
                const auto leftClip = screenMatrix.point(surface.point({-0.5, 0., 0.}));
                liftedDiscOnLeft = discClip.x < leftClip.x;
            }
        }
    }
    if (!centeredSelected || !liftedDiscOnLeft || !hudOnTop) {
        qCritical() << "Selected playlist HUD failed centering, left-of-text disc placement, or no-occlusion"
                    << centeredSelected << liftedDiscOnLeft << hudOnTop;
        return false;
    }
    // 校验三维空间歌单索引指示器：位于取出唱片左侧、笔直且延伸至视口外、编号从上到下递增、不受视口尺寸影响且支持三维射线命中。
    const auto indexItems = frame["archiveIndexItems"].toArray();
    const auto indexSurfaces = scene.drawBuffers.value(ArchiveIndexDrawId);
    const bool indexDrawValid = std::any_of(draws.cbegin(), draws.cend(), [](const QJsonValue &value) {
        const auto draw = value.toObject();
        return draw["id"].toInt() == ArchiveIndexDrawId && !draw["depthTest"].toBool(true) &&
               !draw["depthWrite"].toBool(true) && draw["order"].toInt() == 99;
    });
    int railSegmentCount = 0;
    int fixedReticleCount = 0;
    int badgeCount = 0;
    bool indexLeftOfDisc = false;
    bool indexPickMatched = false;
    bool railStraight = true;
    std::optional<double> firstRailY;
    std::optional<double> firstRailZ;
    double railMinClipY = 1e9;
    double railMaxClipY = -1e9;
    double pos0ScreenY = -1.;
    double pos1ScreenY = -1.;
    for (int i = 0; i < indexItems.size(); ++i) {
        const auto item = indexItems.at(i).toObject();
        const double code = item["code"].toDouble();
        if (code < -2.5) {
            ++fixedReticleCount;
            continue;
        }
        if (code < -1.5) {
            ++railSegmentCount;
            const auto seg = matrixAt(indexSurfaces.matrices, i);
            const auto p0 = seg.point({0., -0.5, 0.});
            const auto p1 = seg.point({0., 0.5, 0.});
            if (!firstRailY) {
                firstRailY = p0.y;
                firstRailZ = p0.z;
            }
            if (std::abs(p0.y - *firstRailY) > 1e-4 || std::abs(p1.y - *firstRailY) > 1e-4 ||
                std::abs(p0.z - *firstRailZ) > 1e-4 || std::abs(p1.z - *firstRailZ) > 1e-4) {
                railStraight = false;
            }
            const auto c0 = screenMatrix.point(p0);
            const auto c1 = screenMatrix.point(p1);
            railMinClipY = std::min({railMinClipY, c0.y, c1.y});
            railMaxClipY = std::max({railMaxClipY, c0.y, c1.y});
            continue;
        }
        ++badgeCount;
        const auto badge = matrixAt(indexSurfaces.matrices, i);
        const auto badgeClip = screenMatrix.point(badge.point({}));
        const double badgeScreenY = (1. - badgeClip.y) * 540.;
        if (item["selected"].toBool()) {
            pos0ScreenY = badgeScreenY;
        } else if (item["position"].toInt(-1) == 1 && badgeScreenY >= 0. && badgeScreenY <= 1080.) {
            // 密集循环下同一序号可能在上下两份副本中同时出现；仅取位于选中项下方的邻近副本验证顺序。
            if (pos0ScreenY < 0. || badgeScreenY > pos0ScreenY) {
                pos1ScreenY = badgeScreenY;
            }
        }
        if (item["selected"].toBool()) {
            const auto badgeRightClip = screenMatrix.point(badge.point({0.5, 0., 0.}));
            const int selectedRow = frame["stats"].toObject()["selectedCell"].toObject()["row"].toInt();
            const int rackIndex = settledSpines.ids.indexOf(((indexSurfaces.ids.at(i) >> 1) << 16) |
                                                            quint16(selectedRow));
            if (rackIndex >= 0) {
                const auto discClip = screenMatrix.point(matrixAt(settledSpines.matrices, rackIndex).point({}));
                indexLeftOfDisc = badgeRightClip.x < discClip.x;
            }
            const double pickX = (badgeClip.x + 1.) * 960.;
            const auto picked = scene.archiveIndexPick(pickX, badgeScreenY);
            indexPickMatched = picked.has_value() && picked->position == item["position"].toInt(-1);
        }
    }
    const bool railExtendsOffscreen = railMaxClipY > 1.0 && railMinClipY < -1.0;
    const bool topToBottomOrder = pos0ScreenY >= 0. && pos1ScreenY >= 0. && pos0ScreenY < pos1ScreenY;
    // 点击非选中歌单的 3D 歌单文字本身也能精准命中对应歌单编号，支持直接点击切换。
    bool titlePickMatched = false;
    for (int i = 0; i < settledLabels.size(); ++i) {
        const auto obj = settledLabels.at(i).toObject();
        if (!obj["selected"].toBool()) {
            const auto surface = matrixAt(settledSurfaces.matrices, i);
            const auto titleClip = screenMatrix.point(surface.point({-0.44, 0., 0.}));
            const double titleX = (titleClip.x + 1.) * 960.;
            const double titleY = (1. - titleClip.y) * 540.;
            const auto picked = scene.archiveIndexPick(titleX, titleY);
            titlePickMatched = picked.has_value() && picked->position == obj["position"].toInt(-1);
            if (titlePickMatched) {
                break;
            }
        }
    }
    const auto savedIndexMatrices = indexSurfaces.matrices;
    scene.resize(1152, 900);
    scene.sample(1.81, false);
    const bool worldSpaceStable = scene.drawBuffers.value(ArchiveIndexDrawId).matrices == savedIndexMatrices;
    scene.resize(1920, 1080);
    if (!indexDrawValid || badgeCount != settledLabels.size() || railSegmentCount < 16 ||
        fixedReticleCount != 1 || !railStraight ||
        !railExtendsOffscreen || !topToBottomOrder || !titlePickMatched ||
        indexSurfaces.matrices.size() != indexItems.size() * 64 || !indexLeftOfDisc ||
        !indexPickMatched || !worldSpaceStable) {
        qCritical() << "3D world-space archive index rail failed layout, straightness, order, or picking check"
                    << indexDrawValid << badgeCount << settledLabels.size() << railSegmentCount
                    << fixedReticleCount << railStraight << railExtendsOffscreen << topToBottomOrder
                    << titlePickMatched << indexLeftOfDisc << indexPickMatched << worldSpaceStable;
        return false;
    }

    // 镜头先用五排建立远景。更远的排依次入场，仍只对最近三排生成标签。
    NativeScene wide(root);
    wide.resize(2880, 1080);
    wide.setMode("archive");
    QJsonArray racks;
    constexpr int center = 6;
    for (int position = 0; position < 13; ++position) {
        const auto key = QString("rack-%1").arg(position);
        racks.append(QJsonObject{{"position", position}, {"key", key}, {"title", key}, {"songs", tracks}});
    }
    wide.setArchiveColumns(racks, center, 0);
    for (int tick = 1; tick <= 120; ++tick) {
        wide.sample(tick / 60.);
    }
    wide.setArchiveGesture(true);
    wide.sample(2.025);
    const auto firstIds = wide.drawBuffers.value(ArchiveSpineDrawId).ids;
    const auto distance = [](quint32 id) { return std::abs(qint16(id >> 16) - (2 - center)); };
    if (firstIds.isEmpty() ||
        std::any_of(firstIds.cbegin(), firstIds.cend(), [&](quint32 id) { return distance(id) > 2; })) {
        qCritical() << "Archive overview submitted a distant rack before its entrance";
        return false;
    }

    const auto heights = [&] {
        const auto buffer = wide.drawBuffers.value(ArchiveSpineDrawId);
        QHash<quint32, float> result;
        for (qsizetype i = 0; i < buffer.ids.size(); ++i) {
            const auto id = buffer.ids.at(i);
            if (distance(id) > 2) {
                float y = 0;
                std::memcpy(&y, buffer.matrices.constData() + (i * 16 + 13) * sizeof(float), sizeof(y));
                result.insert(id, y);
            }
        }
        return result;
    };
    QHash<quint32, float> raised;
    QJsonObject overview;
    for (int tick = 122; tick <= 260; ++tick) {
        overview = wide.sample(tick / 60.);
        const auto frameHeights = heights();
        for (auto it = frameHeights.cbegin(); it != frameHeights.cend(); ++it) {
            raised[it.key()] = std::max(raised.value(it.key(), it.value()), it.value());
        }
    }
    const auto settled = heights();
    const bool landed = [&] {
        for (auto it = settled.cbegin(); it != settled.cend(); ++it) {
            if (raised.value(it.key(), it.value()) > it.value() + 2.) {
                return true;
            }
        }
        return false;
    }();
    QSet<int> core;
    bool bounded = true;
    for (const auto id : wide.drawBuffers.value(ArchiveSpineDrawId).ids) {
        bounded &= distance(id) <= 4;
        if (distance(id) <= 2) {
            core.insert(qint16(id >> 16));
        }
    }
    const auto anchors = overview["archiveHudLabels"].toArray();
    const bool validTags = !anchors.isEmpty() && anchors.size() <= 7 &&
                           std::all_of(anchors.cbegin(), anchors.cend(), [](const auto &value) {
                               const int position = value.toObject()["position"].toInt(-1);
                               return position >= center - 3 && position <= center + 3;
                           });
    if (!bounded || core.size() != 5 || !landed || !validTags) {
        qCritical() << "Archive overview did not keep five core racks, settle outer racks, or cap callouts"
                    << core.size() << landed << bounded << anchors;
        return false;
    }
    // 俯瞰模式忽略空闲节能休眠，所有唱片保持持续呼吸，且切列沿用弹簧曲线而非瞬移。
    wide.energyIdle(true);
    const auto breathA = wide.sample(5.0);
    const auto spineA = wide.drawBuffers.value(ArchiveSpineDrawId).matrices;
    for (int tick = 1; tick <= 60; ++tick) {
        wide.sample(5.0 + tick / 30.);
    }
    const auto breathB = wide.sample(7.05);
    const auto spineB = wide.drawBuffers.value(ArchiveSpineDrawId).matrices;
    if (!wide.changed() || spineA == spineB || breathA["archiveOverview"].toDouble() < .95 ||
        breathB["archiveOverview"].toDouble() < .95) {
        qCritical() << "Archive overview stopped breathing or entered idle sleep";
        return false;
    }
    const auto reticleX = [&](const QJsonObject &sampleFrame) {
        const auto items = sampleFrame["archiveIndexItems"].toArray();
        const auto buf = wide.drawBuffers.value(ArchiveIndexDrawId);
        for (int i = 0; i < items.size(); ++i) {
            if (items.at(i).toObject()["code"].toDouble() < -2.5) {
                return matrixAt(buf.matrices, i).point({}).x;
            }
        }
        return 1e9;
    };
    const double reticleBefore = reticleX(breathB);
    wide.setArchiveGesture(true, -1, 0, false);
    const auto midSlideFrame = wide.sample(7.10);
    const double midLane = wide.archiveLaneCameraOffset();
    const double reticleMid = reticleX(midSlideFrame);
    QJsonObject movedFrame;
    for (int tick = 1; tick <= 90; ++tick) {
        movedFrame = wide.sample(7.10 + tick / 30.);
    }
    const double reticleAfter = reticleX(movedFrame);
    if (midLane >= 0. || midLane <= -1. || std::abs(wide.archiveLaneCameraOffset() + 1.) > 0.02 ||
        std::abs(reticleBefore - reticleMid) > 1e-4 || std::abs(reticleBefore - reticleAfter) > 1e-4) {
        qCritical() << "Archive overview column switch did not follow the damped spring curve or moved fixed reticle"
                    << midLane << wide.archiveLaneCameraOffset() << reticleBefore << reticleMid << reticleAfter;
        return false;
    }
    const auto emitterAtOne = movedFrame["lightEmitter"].toArray();
    if (emitterAtOne.size() != 16 || std::abs(emitterAtOne.at(12).toDouble()) > 0.25 ||
        movedFrame["selectedEmission"].toDouble(1.) > 0.05) {
        qCritical() << "Archive overview lighting did not follow the newly selected rack"
                    << emitterAtOne << movedFrame["selectedEmission"];
        return false;
    }
    const auto cellY = [&](int lane, int row) {
        const auto buffer = wide.drawBuffers.value(ArchiveSpineDrawId);
        const quint32 targetId = (quint32(quint16(lane)) << 16) | quint16(row);
        const int idx = buffer.ids.indexOf(targetId);
        float y = 0.f;
        if (idx >= 0) {
            std::memcpy(&y, buffer.matrices.constData() + (idx * 16 + 13) * sizeof(float), sizeof(y));
        }
        return double(y);
    };
    const int laneOne = 2 - center - 1;
    const double liftedY = cellY(laneOne, 12);
    const double neighborY = cellY(laneOne, 11);
    wide.setArchiveGesture(true, -2, 0, false);
    QJsonObject midSwitch;
    for (int tick = 1; tick <= 8; ++tick) {
        midSwitch = wide.sample(10.10 + tick * 0.05);
    }
    const double returningY = cellY(laneOne, 12) - cellY(laneOne, 11);
    const double peakDelta = liftedY - neighborY;
    for (int tick = 1; tick <= 90; ++tick) {
        wide.sample(10.50 + tick / 30.);
    }
    const double returnedDelta = cellY(laneOne, 12) - cellY(laneOne, 11);
    if (peakDelta < 0.45 || returningY <= returnedDelta + 0.15 || returningY >= peakDelta - 0.10 ||
        midSwitch["lightEmitter"].toArray().size() != 16) {
        qCritical() << "Archive overview did not smoothly lower the previously lifted disc"
                    << peakDelta << returningY << returnedDelta;
        return false;
    }
    // 校验循环首尾衔接（从最后一首位置 12 跨步到位置 0）：三维索引编号与歌单名称逐帧一一对应，无跳变或错位。
    wide.setArchiveGesture(true, -7, 0, false);
    QJsonObject wrappedFrame;
    for (int tick = 1; tick <= 90; ++tick) {
        wrappedFrame = wide.sample(13.6 + tick / 30.);
    }
    const auto wrappedLabels = wrappedFrame["archiveHudLabels"].toArray();
    const auto wrappedIndex = wrappedFrame["archiveIndexItems"].toArray();
    QSet<int> labelPositions;
    QSet<int> indexPositions;
    int selectedLabelPos = -1;
    int selectedIndexPos = -1;
    for (const auto &v : wrappedLabels) {
        const auto obj = v.toObject();
        labelPositions.insert(obj["position"].toInt(-1));
        if (obj["selected"].toBool()) {
            selectedLabelPos = obj["position"].toInt(-1);
        }
    }
    for (const auto &v : wrappedIndex) {
        const auto obj = v.toObject();
        if (obj["code"].toDouble() < 0.5) {
            continue;
        }
        indexPositions.insert(obj["position"].toInt(-1));
        if (obj["selected"].toBool()) {
            selectedIndexPos = obj["position"].toInt(-1);
        }
    }
    if (selectedLabelPos != 0 || selectedIndexPos != 0 || labelPositions != indexPositions ||
        !indexPositions.contains(12) || !indexPositions.contains(0)) {
        qCritical() << "3D index rail desynced across wrap-around boundary 013 -> 001"
                    << selectedLabelPos << selectedIndexPos << labelPositions << indexPositions;
        return false;
    }
    // 校验边缘淡出：中心排文字与编号不透明度为 1，边缘排（距离 3 排）同步平滑淡出而非突兀消失；退出俯瞰同样平滑淡出。
    const auto hudFadeAt = [&](const QJsonObject &sampleFrame, int targetPos) {
        const auto lbls = sampleFrame["archiveHudLabels"].toArray();
        const auto buf = wide.drawBuffers.value(ArchiveHudDrawId);
        for (int i = 0; i < lbls.size(); ++i) {
            if (lbls.at(i).toObject()["position"].toInt(-1) == targetPos &&
                (i + 1) * int(sizeof(float)) <= buf.themes.size()) {
                float value = -1.f;
                std::memcpy(&value, buf.themes.constData() + i * int(sizeof(float)), sizeof(float));
                return double(value);
            }
        }
        return -1.;
    };
    const auto badgeFadeAt = [&](const QJsonObject &sampleFrame, int targetPos) {
        for (const auto &v : sampleFrame["archiveIndexItems"].toArray()) {
            const auto obj = v.toObject();
            if (obj["code"].toDouble() >= 0.5 && obj["position"].toInt(-1) == targetPos) {
                return obj["dist"].toDouble(-1.);
            }
        }
        return -1.;
    };
    const double centerHudFade = hudFadeAt(wrappedFrame, 0);
    const double edgeHudFade = hudFadeAt(wrappedFrame, 3);
    const double edgeBadgeFade = badgeFadeAt(wrappedFrame, 3);
    // 再向下切 1 行时，刚离开视野的边缘排在首拍不会瞬间消失，而是随距离继续平滑衰减。
    wide.setArchiveGesture(true, -8, 0, false);
    const auto stepStartFrame = wide.sample(16.65);
    const double fadingEdgeHud = hudFadeAt(stepStartFrame, 10);
    wide.setArchiveGesture(false);
    const auto exitMidFrame = wide.sample(16.80);
    double exitHudOpacity = -1.;
    for (const auto &d : exitMidFrame["draws"].toArray()) {
        if (d.toObject()["id"].toInt() == ArchiveHudDrawId) {
            exitHudOpacity = d.toObject()["opacity"].toDouble(-1.);
        }
    }
    if (std::abs(centerHudFade - 1.) > 1e-3 || edgeHudFade <= 0.05 || edgeHudFade >= 0.95 ||
        std::abs(edgeHudFade - edgeBadgeFade) > 1e-3 || fadingEdgeHud <= 0. || fadingEdgeHud >= edgeHudFade ||
        exitHudOpacity <= 0.05 || exitHudOpacity >= 0.95) {
        qCritical() << "3D overview text/index fade-out check failed" << centerHudFade << edgeHudFade
                    << edgeBadgeFade << fadingEdgeHud << exitHudOpacity;
        return false;
    }
    scene.resize(1920, 1080);
    scene.reduced(false);
    scene.setArchiveGesture(false);
    scene.setArchiveOverviewPositions(std::nullopt);
    scene.setMode("detail");
    double opacity = 0.;
    bool extracting = false;
    for (int tick = 120; tick <= 230; ++tick) {
        opacity = scene.sample(tick / 30., true, true)["songDetailOpacity"].toDouble();
        extracting |= opacity > 0. && opacity < 1.;
    }
    if (!extracting || opacity != 1.) {
        qCritical() << "Landscape detail did not fade in along disc extraction" << opacity;
        return false;
    }
    scene.setMode("archive");
    bool returning = false;
    for (int tick = 231; tick <= 290; ++tick) {
        const auto next = scene.sample(tick / 30.)["songDetailOpacity"].toDouble();
        if (next > opacity + 1e-6 || (next > 0. && !scene.changed())) {
            qCritical() << "Landscape detail stopped following the returning disc" << opacity << next;
            return false;
        }
        returning |= next > 0. && next < 1.;
        opacity = next;
    }
    if (!returning || opacity != 0.) {
        qCritical() << "Landscape detail did not finish fading out with disc return" << opacity;
        return false;
    }
    return true;
}

bool checkDesktopArchiveStartup(const QString &root, Host &host, Glyphs &glyphs,
                                const QJsonObject &content) {
    NativeScene original(root);
    NativeScene desktop(root);
    original.resize(1920, 1080);
    desktop.resize(1920, 1080);
    desktop.setArchiveColumns({}, -1, -1);
    const auto cardCount = [](const QJsonObject &frame) {
        return frame["stats"].toObject()["archiveCount"].toInt();
    };
    const auto spinesFollowCards = [&](const QJsonObject &frame) {
        const auto spines = frame["archiveSpines"].toArray();
        const auto &buffers = desktop.drawBuffers;
        QSet<quint32> visibleActors;
        for (const auto &value : frame["draws"].toArray()) {
            const auto draw = value.toObject();
            const auto id = draw["id"].toInt();
            if (id < 0 && !draw["shadowOnly"].toBool()) {
                visibleActors.insert(buffers.value(id).ids.value(0));
            }
        }
        const auto spinesBuffer = buffers.value(ArchiveSpineDrawId);
        const auto cardsBuffer = buffers.value(10);
        return spines.size() == cardCount(frame) + visibleActors.size() &&
               spinesBuffer.ids.size() == spines.size() && spinesBuffer.matrices.size() == spines.size() * 64 &&
               spinesBuffer.matrices.startsWith(cardsBuffer.matrices);
    };
    const auto allDefaultSpines = [&](const QJsonObject &frame) {
        const auto spines = frame["archiveSpines"].toArray();
        return !spines.isEmpty() && spinesFollowCards(frame) &&
               std::all_of(spines.cbegin(), spines.cend(), [](const QJsonValue &spine) { return spine.isNull(); });
    };
    for (const double time : {.5, 4., 10., 23., 28.}) {
        const auto reference = original.sample(time);
        const auto intro = desktop.sample(time);
        if (intro["mode"] != "boot" || intro.contains("archiveSpines") || intro["view"] != reference["view"] ||
            intro["boot"] != reference["boot"] || intro["boot"].toObject().isEmpty() ||
            (time >= 23. && cardCount(reference) <= 0) || cardCount(intro) != cardCount(reference)) {
            qCritical() << "Desktop archive changed the original startup sequence" << time;
            return false;
        }
    }
    const auto opened = desktop.sample(35.);
    if (opened["mode"] != "archive" || cardCount(opened) == 0) {
        qCritical() << "Startup did not finish in the decorative archive";
        return false;
    }
    original.reduced(true);
    desktop.reduced(true);
    if (!original.review("archive") || !desktop.review("archive")) {
        return false;
    }
    const auto reference = original.sample(2.1);
    const auto empty = desktop.sample(2.1);
    if (cardCount(reference) <= 0 || cardCount(empty) != cardCount(reference) ||
        !allDefaultSpines(empty) || !empty["archiveHudLabels"].toArray().isEmpty() ||
        desktop.archivePick(960, 540) || desktop.pick(960, 540)) {
        qCritical() << "Empty desktop archive did not retain the full decorative CD wave";
        return false;
    }
    QJsonObject column{{"position", 0}, {"key", "rack"}, {"title", "Rack"}, {"songs", QJsonArray{}}};
    desktop.setMode("archive");
    desktop.setArchiveColumns({column}, 0, 0);
    desktop.setArchiveGesture(true, 1, 1);
    const auto held = desktop.sample(2.2);
    if (cardCount(held) != cardCount(reference) || held["archiveOverview"].toDouble() > 0 ||
        !allDefaultSpines(held) || !held["archiveHudLabels"].toArray().isEmpty() || desktop.archivePick(960, 540)) {
        qCritical() << "An empty collection removed the decorative wave or accepted a browse gesture";
        return false;
    }
    desktop.setArchiveGesture(false);
    column["songs"] = QJsonArray{song(1), song(2)};
    desktop.setArchiveColumns({column}, 0, 0);
    const auto populated = desktop.sample(2.3);
    const auto populatedSpines = populated["archiveSpines"].toArray();
    if (!spinesFollowCards(populated) || !std::any_of(populatedSpines.cbegin(), populatedSpines.cend(),
                                                    [](const QJsonValue &spine) { return spine.isObject(); })) {
        qCritical() << "Adding songs did not restore the desktop archive layout";
        return false;
    }

    const QJsonObject coldRack{{"position", 1}, {"key", "cold-rack"}, {"title", "Cold rack"},
                               {"songs", QJsonArray{}}};
    for (int i = 0; i < 6; ++i) {
        desktop.setArchiveColumns({column, coldRack}, i % 2, 0);
        const auto switched = desktop.sample(2.31 + i * 0.01);
        const auto spines = switched["archiveSpines"].toArray();
        if (!spinesFollowCards(switched) || (i % 2 == 1 &&
            std::none_of(spines.cbegin(), spines.cend(), [](const QJsonValue &spine) { return spine.isNull(); }))) {
            qCritical() << "Rapid switching to an unloaded playlist left visible cases without a spine" << i;
            return false;
        }
    }

    column["songs"] = QJsonArray{};
    desktop.setArchiveColumns({column}, 0, 0);
    const auto cleared = desktop.sample(2.4);
    if (cardCount(cleared) <= 0 || !allDefaultSpines(cleared) || desktop.pick(960, 540)) {
        qCritical() << "Clearing a populated archive did not restore its non-interactive wave";
        return false;
    }

    NativeScene loading(root);
    NativeApplication app(&host, &glyphs, &loading, content);
    app.music.refreshArchive();
    const auto loadedSong = song(1);
    if (!app.music.openArchiveSnapshot("Startup test", {loadedSong}, loadedSong, false, true) ||
        loading.mode() != "boot") {
        qCritical() << "Data arriving during startup interrupted the animation";
        return false;
    }
    column["songs"] = QJsonArray{loadedSong};
    column["position"] = 7;
    loading.setArchiveColumns({column}, 7, 0);
    app.step(33.23, 1920);
    const auto before = app.music.frame["stats"].toObject()["modelPosition"].toArray();
    app.step(33.25, 1920);
    const auto after = app.music.frame["stats"].toObject()["modelPosition"].toArray();
    if (loading.mode() != "detail" || app.music.current["id"] != loadedSong["id"] ||
        !app.music.player.current.isEmpty() || app.music.frame["detail"].toDouble() < .99 ||
        before.size() != 3 || after.size() != 3 ||
        std::abs(before.at(0).toDouble() - after.at(0).toDouble()) > .1 ||
        std::abs(before.at(2).toDouble() - after.at(2).toDouble()) > .1) {
        qCritical() << "Startup did not hand off the extracted disc in place" << before << after;
        return false;
    }
    app.hud.action("replay");
    app.step(34., 1920);
    app.hud.key("Enter", false);
    if (loading.mode() != "detail") {
        qCritical() << "Skipping the intro did not open the selected song";
        return false;
    }
    app.music.restoringAccount = true;
    app.step(34.1, 1920);
    app.music.accountExpired = true;
    app.music.restoringAccount = false;
    app.step(34.2, 1920, true);
    if (loading.mode() != "archive" || app.music.frame["mode"] != "archive") {
        qCritical() << "Late account expiration left the startup detail on screen";
        return false;
    }
    app.hud.action("replay");
    app.step(70., 1920);
    if (loading.mode() != "archive") {
        qCritical() << "Expired startup session opened cached song details";
        return false;
    }
    app.music.accountExpired = false;
    app.music.current = {};
    app.hud.action("replay");
    app.step(106., 1920);
    if (loading.mode() != "archive") {
        qCritical() << "Startup opened a detail page without a song";
        return false;
    }
    return true;
}

bool checkPluginInitialization(const QString &root, Glyphs &glyphs) {
    Host host(root, true);
    const auto content = QJsonDocument::fromJson(host.read("slots.json").toUtf8()).object();
    NativeScene scene(root);
    scene.resize(1920, 1080);
    NativeApplication app(&host, &glyphs, &scene, content);
    auto &music = app.music;
    music.provider = music.api.provider = QStringLiteral("plugin-startup-fixture");
    music.uid = QStringLiteral("42");
    music.refreshArchive();
    scene.setMode("archive");
    const auto step = [&](double time) { app.step(time, 1920, false, 1920); };
    const auto portraitSkipAction = [&](double stageWidth, const QString &label) -> QString {
        const auto skip = getHit(app.hud.hits, "skip");
        const QRectF area(skip["x"].toDouble(), skip["y"].toDouble(), skip["width"].toDouble(),
                          skip["height"].toDouble());
        const double unit = stageWidth / 393.;
        const auto matchesLabel = [&](const auto &entry) {
            const auto command = entry.toArray();
            if (command.at(0) != "text" || command.at(1) != label) {
                return false;
            }
            const auto bounds = glyphs.boundsAtSize(label, command.at(4).toDouble(), command.at(5).toString());
            const QRectF ink(command.at(2).toDouble() + bounds["x"].toDouble(),
                             command.at(3).toDouble() + bounds["y"].toDouble(),
                             bounds["width"].toDouble(), bounds["height"].toDouble());
            return !ink.isEmpty() && area.contains(ink);
        };
        if (!QRectF(0., 0., stageWidth, 1080.).contains(area) ||
            area.height() < 44. * unit ||
            area.bottom() > 1080. - ResponsiveHudLayout::BottomGestureInset * unit ||
            std::count_if(app.hud.hits.cbegin(), app.hud.hits.cend(), [](const auto &entry) {
                return entry.toObject()["action"] == "skip";
            }) != 1 ||
            std::none_of(app.hud.commands.cbegin(), app.hud.commands.cend(), matchesLabel)) {
            qCritical() << "Portrait startup control does not match its bottom hit area" << label << skip;
            return {};
        }
        return skip["action"].toString();
    };
    step(1.);

    emit music.pluginLoginSucceeded();
    step(2.);
    if (app.hud.modal != "confirm" || !hasAction(app.hud.hits, "confirm:yes") || scene.mode() != "archive") {
        qCritical() << "Successful plugin login did not wait for confirmation";
        return false;
    }
    app.hud.action("close-modal");
    app.hud.action("confirm:yes");
    if (scene.mode() != "archive") {
        qCritical() << "Dismissed plugin confirmation started initialization";
        return false;
    }

    emit music.pluginLoginSucceeded();
    music.logout();
    music.uid = QStringLiteral("42");
    app.hud.action("confirm:yes");
    if (scene.mode() != "archive") {
        qCritical() << "Plugin confirmation outlived its login session";
        return false;
    }

    emit music.pluginLoginSucceeded();
    step(4.);
    app.hud.action("confirm:yes");
    step(50.);
    if (scene.mode() != "boot" || !app.hud.modal.isEmpty() || hasAction(app.hud.hits, "skip") ||
        !hasHudText(app.hud, QStringLiteral("准备三维场景…")) || !hasHudText(app.hud, "0%")) {
        qCritical() << "Plugin confirmation did not start with the scene preparation progress";
        return false;
    }
    app.hud.key("Enter", false);
    app.hud.key("Escape", false);
    app.hud.action("skip");
    app.hud.action("back");
    if (scene.mode() != "boot") {
        qCritical() << "Plugin intro could be skipped during preparation";
        return false;
    }
    app.setStartupScenePrepared();
    step(51.);
    if (hasAction(app.hud.hits, "skip") ||
        !hasHudText(app.hud, QStringLiteral("读取插件歌单目录…")) || !hasHudText(app.hud, "40%")) {
        qCritical() << "Scene readiness skipped the pending plugin catalog preparation";
        return false;
    }
    step(63.);
    if (scene.mode() != "boot" || !hasAction(app.hud.hits, "skip") || !hasHudText(app.hud, "100%")) {
        qCritical() << "Finished preparation did not enable early entry";
        return false;
    }
    app.step(63.1, 540., false, 393.);
    const auto preparedAction = portraitSkipAction(540., QStringLiteral("进入资料库 ↗"));
    if (preparedAction.isEmpty()) {
        return false;
    }
    app.hud.action(preparedAction);
    if (scene.mode() != "archive") {
        qCritical() << "Plugin intro could not be skipped after preparation";
        return false;
    }

    emit music.pluginLoginSucceeded();
    step(64.);
    app.hud.action("confirm:yes");
    step(65.);
    step(68.);
    app.hud.action("replay");
    step(99.);
    if (scene.mode() != "archive") {
        qCritical() << "Plugin intro did not finish on its original timeline";
        return false;
    }

    app.hud.action("replay");
    step(100.);
    if (scene.mode() != "boot" || !hasAction(app.hud.hits, "skip") || hasHudText(app.hud, "100%")) {
        qCritical() << "Ordinary intro replay stayed locked after plugin initialization";
        return false;
    }
    app.step(100.1, 810., false, 768.);
    const auto replayAction = portraitSkipAction(810., QStringLiteral("ENTER SYSTEM ↗"));
    if (replayAction.isEmpty()) {
        return false;
    }
    app.hud.action(replayAction);
    if (scene.mode() != "archive") {
        qCritical() << "Ordinary intro replay could not be skipped";
        return false;
    }
    return true;
}

bool checkLyricsBrowsing(Host &host, Glyphs &glyphs, const QJsonObject &content, double width) {
    MusicLibrary music(&host, content);
    music.current = song(1);
    music.player.current = music.current;
    music.player.state = QJsonObject{{"seekable", true}};
    const QJsonArray lines{QJsonObject{{"text", "当前测试句"}, {"startMs", 0}},
                           QJsonObject{{"text", "后续测试句"}, {"translation", "后续译文"}, {"startMs", 5000}},
                           QJsonObject{{"text", "结束测试句"}, {"startMs", 10000}}};
    music.player.lyrics.applyPlaybackSnapshot(
        {{"document", QJsonObject{{"lines", lines}}}, {"index", 0}, {"status", "ready"}});
    HudSceneActions scene;
    scene.mode = [](QString) {};
    scene.pointer = [](QString, double, double, double) {};
    NativeHud hud(&host, &glyphs, &music, scene);
    hud.reduced = true;
    hud.action("player:lyrics");
    const QJsonObject frame{{"mode", "detail"}, {"detail", 1}};
    hud.draw(frame, width, 50);
    const auto drawsLyrics = [&](const char *operation) {
        int count = 0;
        for (const auto &value : hud.commands) {
            const auto command = value.toArray();
            if (command[0] == QLatin1String(operation) &&
                (command[1] == "后续测试句" || command[1] == "后续译文")) {
                ++count;
            }
        }
        return count == 2;
    };
    if (hasAction(hud.hits, "player:lyrics-follow") || !drawsLyrics("blur-text")) {
        return false;
    }
    const bool compact = width < 1080;
    const double wheelX = compact ? width / 2 : width * .7;
    const double wheelY = compact ? hud.state()["lyricsContentTop"].toDouble() + 40 : 560.;
    hud.wheel(wheelX, wheelY, -120, 1, 35.);
    hud.draw(frame, width, 50.1);
    const auto follow = getHit(hud.hits, "player:lyrics-follow");
    if (!drawsLyrics("text") || drawsLyrics("blur-text")) {
        return false;
    }
    if (compact) {
        if (!follow.isEmpty()) {
            return false;
        }
        music.player.lyrics.index = 1;
        hud.draw(frame, width, 50.2);
        music.player.lyrics.index = 0;
        hud.draw(frame, width, 50.3);
    } else {
        if (follow["label"] != "回到当前句") {
            return false;
        }
        hud.action(follow["action"].toString());
        hud.draw(frame, width, 50.2);
    }
    return !hasAction(hud.hits, "player:lyrics-follow") && drawsLyrics("blur-text");
}

bool checkUntimedCantoneseHud(const QString &root, Glyphs &glyphs, const QJsonObject &content, double width) {
    if (!LyricPronunciation::Available) {
        return true;
    }
    Host host(root, true);
    host.fixture = [](QString route, QJsonObject params) -> QJsonObject {
        if (route != "/local/cantonese") {
            return {};
        }
        QJsonArray readings;
        for (const auto &row : params["lines"].toArray()) {
            readings.append(row.toObject()["text"].toString().isEmpty() ? QString{}
                                                                        : QStringLiteral("néih hóu"));
        }
        return {{"body", QJsonObject{{"code", 200}, {"value", QJsonArray{}}, {"lineReadings", readings}}}};
    };
    MusicLibrary music(&host, content);
    music.current = song(1);
    music.current["provider"] = "local";
    music.player.current = music.current;
    music.player.state = QJsonObject{{"seekable", true}};
    const QString plain =
        QStringLiteral("第一句\n\n") + QStringLiteral("你好\n").repeated(24) + QStringLiteral("末句");
    const QJsonObject document{{"language", "yue"}, {"plainText", plain}};
    music.player.lyrics.applyPlaybackSnapshot({{"document", document}, {"status", "ready"}});
    HudSceneActions scene;
    scene.mode = [](QString) {};
    NativeHud hud(&host, &glyphs, &music, scene);
    hud.reduced = true;
    hud.action("player:lyrics");
    const QJsonObject frame{{"mode", "detail"}, {"detail", 1}};
    hud.draw(frame, width, 50);
    QCoreApplication::processEvents();
    hud.draw(frame, width, 50.1);
    const auto visible = [&](const QString &text) {
        return std::any_of(hud.commands.cbegin(), hud.commands.cend(), [&](const QJsonValue &value) {
            const auto op = value.toArray();
            return op.at(0) == "text" && op.at(1) == text;
        });
    };
    const auto hasTimelineHit = [&] {
        return std::any_of(hud.hits.cbegin(), hud.hits.cend(),
                           [](const QJsonValue &value) {
                               return value.toObject()["action"].toString().startsWith("player:lyric-line:");
                           }) ||
               hasAction(hud.hits, "player:lyrics-follow");
    };
    if (!visible("第一句") || !visible("néih hóu") || visible("•••") || visible("末句") ||
        !hasAction(hud.hits, "player:lyrics-pronunciation") || hasTimelineHit()) {
        return false;
    }
    const bool compact = width < 1080;
    hud.wheel(compact ? width / 2 : width * .7,
              compact ? hud.state()["lyricsContentTop"].toDouble() + 40 : 560., -120, 1, 10000.);
    hud.draw(frame, width, 51.);
    return visible("末句") && !visible("第一句") && !hasTimelineHit() &&
           music.player.lyrics.document() == document;
}

/** 留白输入不能触发详情返回、关闭弹窗或滚动后方队列。 */
bool checkPlayerInput(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    NativeScene scene(root);
    scene.review("detail");
    NativeApplication app(&host, &glyphs, &scene, content);
    app.music.current = song(1);
    const QJsonObject frame{{"mode", "detail"}, {"detail", 1}};
    app.hud.draw(frame, 1920, 50);
    for (const auto x : {600.0, 1350.0}) {
        app.pointer("pointermove", x, 1040);
        app.pointer("pointerdown", x, 1040);
        app.pointer("pointerup", x, 1040);
        if (scene.mode() != "detail") {
            qCritical() << "Player whitespace navigated the underlying library";
            return false;
        }
    }
    for (int index = 0; index < 20; ++index) {
        app.music.player.queue.enqueue(song(index));
    }
    app.hud.openModal("player");
    app.hud.draw(frame, 1920, 50);
    app.hud.queueOffset = 2;
    for (const auto x : {600.0, 1350.0}) {
        app.pointer("pointerdown", x, 1040);
        app.pointer("pointerup", x, 1040);
        app.hud.wheel(x, 1040, -120);
    }
    // 按下留白后移出播放栏再释放，同样不能构成弹窗外点击。
    app.pointer("pointerdown", 600, 1040);
    app.pointer("pointerup", 600, 100);
    if (app.hud.closing || app.hud.queueOffset != 2) {
        qCritical() << "Player whitespace closed or scrolled the underlying panel";
        return false;
    }
    app.hud.draw(frame, 393. * 1080 / 852, 50);
    app.pointer("pointerdown", 40, 400);
    app.pointer("pointerup", 40, 400);
    if (app.hud.closing) {
        qCritical() << "Mobile panel whitespace closed the panel";
        return false;
    }
    // 实际场景投影中，竖屏详情的左右上角应等高；横屏仍保留原有斜视角。
    scene.resize(393, 852);
    scene.reduced(true);
    scene.review("detail");
    QJsonObject settled;
    for (int step = 0; step < 240; ++step) {
        settled = scene.sample(100 + step / 60.);
    }
    const auto stats = settled["stats"].toObject();
    const auto left = stats["topLeft"].toArray();
    const auto right = stats["topRight"].toArray();
    if (left.size() != 2 || right.size() != 2 || left[1] != right[1]) {
        qCritical() << "Portrait album did not settle into a front view" << stats;
        return false;
    }
    scene.resize(1920, 1080);
    scene.setMode("detail");
    for (int step = 0; step < 240; ++step) {
        settled = scene.sample(110 + step / 60.);
    }
    const auto landscape = settled["stats"].toObject();
    if (landscape["topLeft"].toArray()[1] == landscape["topRight"].toArray()[1]) {
        qCritical() << "Portrait front view changed the landscape camera";
        return false;
    }
    app.hud.closeModal();
    app.hud.draw({{"mode", "boot"}}, 1920, 100);
    if (app.hud.playerBounds || !app.hud.state()["playerBounds"].isNull()) {
        qCritical() << "Hidden player retained its input shield";
        return false;
    }
    return true;
}
}

#ifdef Q_OS_DARWIN
/** 缓存命中仍须更新矩阵；身份、材质和模板变化不能串用上一代描述。 */
static bool checkCardMaterialCache() {
    NativeCards cached;
    const QJsonObject material{{"color", QJsonArray{.1, .2, .3}},
                               {"attenuation", QJsonArray{.8, .7, .6}},
                               {"transmission", .5},
                               {"thickness", .02}};
    QJsonArray local;
    for (int i = 0; i < 16; ++i) {
        local.append(i % 5 == 0 ? 1. : 0.);
    }
    local[12] = 2.;
    const QJsonObject part{{"base", material},     {"high", material},          {"low", material},
                           {"localMatrix", local}, {"name", "Frosted_Polymer"}, {"partIndex", 1},
                           {"castShadow", true}};
    QJsonObject card{{"id", 2}, {"musicKey", "first"}, {"selected", true}};
    double state[20]{};
    for (int i = 0; i < 16; ++i) {
        state[i] = i % 5 == 0 ? 1. : 0.;
    }
    state[16] = 1;
    state[17] = .7;
    for (int phase = 0; phase < 12; ++phase) {
        state[12] += 3;
        if (phase == 2) {
            state[16] = .25;
        } else if (phase == 3) {
            state[17] = .2;
        } else if (phase == 4) {
            state[18] = 1;
        } else if (phase == 5) {
            state[19] = .8;
        } else if (phase == 6) {
            card["musicKey"] = "second";
            card["selected"] = false;
        } else if (phase == 7) {
            card["shadowOnly"] = true;
        }
        const auto revision = phase < 8 ? 1 : 2;
        QJsonObject nextPart = part;
        if (revision == 2) {
            nextPart["name"] = "Changed";
            nextPart["high"] = QJsonObject();
        }
        const QJsonObject input{{"appearanceRevision", revision},
                                {"actorTemplate", QJsonArray{nextPart}},
                                {"actors", phase == 10 ? QJsonArray() : QJsonArray{card}},
                                {"globalSubdued", phase < 9 ? .1 : .9}};
        const QByteArray bytes =
            phase == 10 ? QByteArray() : QByteArray(reinterpret_cast<const char *>(state), sizeof(state));
        auto result = input;
        auto reference = input;
        NativeCards fresh;
        SceneDrawBuffers buffers;
        SceneDrawBuffers expected;
        if (!cached.expand(result, bytes, buffers).isEmpty() ||
            !fresh.expand(reference, bytes, expected).isEmpty() || result != reference ||
            buffers.keys() != expected.keys()) {
            qCritical() << "Card cache retained stale draw state" << phase;
            return false;
        }
        for (auto it = buffers.cbegin(); it != buffers.cend(); ++it) {
            if (it->matrices != expected[it.key()].matrices || it->ids != expected[it.key()].ids) {
                qCritical() << "Card cache lost current transform or identity" << phase;
                return false;
            }
        }
    }
    return true;
}

#endif
namespace {
/** 同一控制器跨比例回归：桌面快照不变，窄屏命中与输入使用一致坐标。 */
bool checkArchiveOutline(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    music.current = song(1);
    NativeHud hud(&host, &glyphs, &music, {});
    const QJsonObject frame{{"mode", "archive"}, {"selected", 0}, {"detail", 1}};
    for (const bool dark : {false, true}) {
        hud.dark = dark;
        hud.themeMode = dark ? "dark" : "light";
        hud.draw(frame, 1920, 50);
        QRectF bounds;
        for (const auto &value : hud.hits) {
            const auto hit = value.toObject();
            if (hit["action"] == "open" && hit["label"] == "查看歌曲详情 →") {
                bounds = QRectF(hit["x"].toDouble(), hit["y"].toDouble(), hit["width"].toDouble(),
                                hit["height"].toDouble());
                break;
            }
        }
        if (!bounds.isValid()) {
            return false;
        }
        QVector<QRectF> edges{{bounds.left(), bounds.top(), bounds.width(), 1},
                              {bounds.left(), bounds.bottom() - 1, bounds.width(), 1},
                              {bounds.left(), bounds.top() + 1, 1, bounds.height() - 2},
                              {bounds.right() - 1, bounds.top() + 1, 1, bounds.height() - 2}};
        for (const auto &value : hud.commands) {
            const auto command = value.toArray();
            if (command[0] == "fill") {
                edges.removeOne(QRectF(command[2].toDouble(), command[3].toDouble(), command[4].toDouble(),
                                       command[5].toDouble()));
            } else if (command[0] == "text" && command[1].toString().startsWith("点击打开")) {
                return false;
            }
        }
        if (!edges.isEmpty()) {
            return false;
        }
    }
    return true;
}

bool checkArchiveShortcutGuide(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    music.refreshArchive();
    auto track = song(1);
    track["provider"] = music.provider;
    if (!music.openArchiveSnapshot("Collection", {track}, track, false)) {
        return false;
    }

    GlobalShortcuts shortcuts(&host);
    NativeHud hud(&host, &glyphs, &music, {});
    hud.shortcuts = &shortcuts;
    hud.reduced = true;
    const QJsonObject archive{{"mode", "archive"}, {"detail", 1}, {"viewer", false}};
    hud.draw(archive, 1920, 10.);

    const auto textY = [&](const QString &label) -> std::optional<double> {
        for (const auto &value : hud.commands) {
            const auto command = value.toArray();
            if (command.at(0) == "text" && command.at(1) == label) {
                return command.at(3).toDouble();
            }
        }
        return std::nullopt;
    };
    const auto textX = [&](const QString &label) -> std::optional<double> {
        for (const auto &value : hud.commands) {
            const auto command = value.toArray();
            if (command.at(0) == "text" && command.at(1) == label) {
                return command.at(2).toDouble();
            }
        }
        return std::nullopt;
    };
    if (PlatformFeatures::isIPad()) {
        const auto select = textY("选择歌曲");
        const auto tap = textY("点选唱片");
        const auto hold = textY("长按切换专辑");
        const auto swipeHint = textY("上下左右滑动");
        const auto tapHint = textY("点击");
        const auto holdHint = textY("长按");
        if (!select || !tap || !hold || *select >= *tap || *tap >= *hold ||
            !swipeHint || !tapHint || !holdHint || *swipeHint >= *tapHint || *tapHint >= *holdHint ||
            textY("上下选曲") || textY("立刻播放该乐曲") ||
            !hasAction(hud.hits, "setting:archive-tutorial:off")) {
            return false;
        }
        host.preferenceChanged("archive-tutorial", "off");
        hud.draw(archive, 1920, 10.1);
        return !textY("选择歌曲") && !hasAction(hud.hits, "setting:archive-tutorial:off");
    }
    auto glassArchive = archive;
    glassArchive["glassCase"] = true;
    hud.setDesktopPlayerViewport(720., 1080.);
    hud.draw(glassArchive, 1920, 10.);
    const auto counterTop = textY("TRACK / SELECT");
    double guideBottom = 0.;
    for (const auto &value : hud.commands) {
        const auto command = value.toArray();
        if (command.at(0) == "fill" && command.at(2).toDouble() == 55.) {
            guideBottom = std::max(guideBottom, command.at(3).toDouble() + command.at(5).toDouble());
        }
    }
    if (!counterTop || !qFuzzyCompare(guideBottom, *counterTop)) {
        return false;
    }
    hud.draw(archive, 1920, 10.);

    const auto pagingY = textY("前后跳 8 首");
    const auto jumpY = textY("跳转到歌单首尾");
    const auto homeKeyY = textY("Home");
    const auto endKeyY = textY("End");
    const auto pickY = textY("点选唱片");
    const auto homeKeyX = textX("Home");
    const auto endKeyX = textX("End");
    if (!pagingY || !jumpY || !homeKeyY || !endKeyY || !pickY || !homeKeyX || !endKeyX ||
        !(*pagingY < *jumpY && *jumpY < *pickY) ||
        !(*pagingY < *homeKeyY && *homeKeyY < *pickY) ||
        !(*pagingY < *endKeyY && *endKeyY < *pickY) || !(*homeKeyX < *endKeyX)) {
        qCritical() << "Archive tutorial did not list Home / End together on the first-last row";
        return false;
    }
    const auto play = textY("立刻播放该乐曲");
    const auto append = textY("添加到播放队列");
    const auto next = textY("下一首立刻播放");
#ifdef Q_OS_MACOS
    const auto playKey = QStringLiteral("Enter");
    const auto appendKey = QStringLiteral("Shift+Enter");
    const auto nextKey = QStringLiteral("Option+Enter");
    const auto customPlayKey = QStringLiteral("Shift+P");
#else
    const auto playKey = shortcuts.binding("archive-play");
    const auto appendKey = shortcuts.binding("archive-append");
    const auto nextKey = shortcuts.binding("archive-next");
#endif
    if (!play || !append || !next || *play >= *append || *append >= *next ||
        playKey.isEmpty() || !textY(playKey) || appendKey.isEmpty() || !textY(appendKey) ||
        nextKey.isEmpty() || !textY(nextKey)) {
        qCritical() << "Archive playback shortcuts did not appear on separate tutorial rows";
        return false;
    }

    const auto *tutorial = SettingsSchema::find("archive-tutorial");
    if (!tutorial || SettingsSchema::resolvedDefault(*tutorial, {}) != "on" ||
        !hasAction(hud.hits, tutorial->binding.actionPrefix + "off")) {
        qCritical() << "Archive tutorial did not expose its default close action";
        return false;
    }
    // 离线 Host 不写入偏好，直接送达设置变更通知。
    host.preferenceChanged(tutorial->binding.preferenceKey, "off");
    hud.draw(archive, 1920, 10.1);
    if (textY("左右选曲") || hasAction(hud.hits, tutorial->binding.actionPrefix + "off")) {
        qCritical() << "Archive tutorial remained visible after being hidden";
        return false;
    }
    host.preferenceChanged(tutorial->binding.preferenceKey, "on");
    hud.draw(archive, 1920, 10.2);
    if (!textY("左右选曲") || !hasAction(hud.hits, tutorial->binding.actionPrefix + "off")) {
        qCritical() << "Archive tutorial did not return after being enabled";
        return false;
    }
    host.preferenceChanged("archive-arrow-keys", "vertical-tracks");
    hud.draw(archive, 1920, 10.3);
    const auto swappedTrackY = textY("上下选曲");
    const auto swappedAlbumY = textY("切换歌单 / 专辑");
    const auto upKeyY = textY("↑");
    const auto leftKeyY = textY("←");
    if (!swappedTrackY || textY("左右选曲") || !swappedAlbumY || !upKeyY || !leftKeyY ||
        *upKeyY >= *leftKeyY) {
        qCritical() << "Archive tutorial did not update for vertical-tracks arrow layout";
        return false;
    }
    host.preferenceChanged("archive-arrow-keys", "vertical-collections");
    hud.draw(archive, 1920, 10.4);
    if (!textY("左右选曲") || textY("上下选曲")) {
        qCritical() << "Archive tutorial did not restore vertical-collections arrow layout";
        return false;
    }

    host.preferenceChanged("archive-enter-action", "details");
    hud.draw(archive, 1920, 10.5);
    if (!textY("打开歌曲详情") || textY("立刻播放该乐曲") || !textY(playKey)) {
        qCritical() << "Archive tutorial did not follow Enter action";
        return false;
    }

    if (!shortcuts.setBinding("archive-play", "Shift+P") ||
        !shortcuts.setBinding("archive-append", {})) {
        return false;
    }
    hud.draw(archive, 1920, 11.);
#ifndef Q_OS_MACOS
    const auto customPlayKey = shortcuts.binding("archive-play");
#endif
    if (!textY("立刻播放该乐曲") || !textY(customPlayKey) || textY(playKey) ||
        textY("添加到播放队列") || textY(appendKey) || !textY("下一首立刻播放") || !textY(nextKey)) {
        qCritical() << "Archive tutorial did not follow changed and cleared shortcuts";
        return false;
    }

    hud.reduced = false;
    hud.openModal("settings");
    hud.action("settings:category:interface");
    hud.draw(archive, 1920, 12.);
    hud.key("ArrowDown", false);
    hud.draw(archive, 1920, 12.1);
    const double settingsScroll = hud.settingsScroll;
    hud.action("shortcuts:archive");
    hud.draw(archive, 1920, 12.16);
    const auto hasFade = [&] {
        return std::any_of(hud.commands.cbegin(), hud.commands.cend(), [](const auto &entry) {
            const auto command = entry.toArray();
            return command.at(0) == "alpha" && command.at(1).toDouble() > 0. &&
                   command.at(1).toDouble() < 1.;
        });
    };
    if (!hasFade() || hud.modal != "settings" || !textY("设置") || !textY("资料库快捷键") ||
        hasAction(hud.hits, "settings:category:interface")) {
        qCritical() << "Shortcut editor did not fade over the settings page and block background controls";
        return false;
    }
    hud.draw(archive, 1920, 12.4);
    if (!hasAction(hud.hits, "shortcuts:close") || !textY("关闭") ||
        !hasAction(hud.hits, "shortcuts:record:archive-play") ||
        !hasAction(hud.hits, "shortcuts:record:archive-append") ||
        !hasAction(hud.hits, "shortcuts:record:archive-next") ||
        hasAction(hud.hits, "shortcuts:enabled") || hasAction(hud.hits, "shortcuts:record:toggle")) {
        qCritical() << "Archive shortcut settings should expose only local playback bindings";
        return false;
    }
    hud.key("ArrowDown", false);
    hud.action("shortcuts:record:archive-play");
    hud.action("shortcuts:close");
    hud.draw(archive, 1920, 12.49);
    if (!hasFade() || !textY("关闭") || !shortcuts.recording().isEmpty() ||
        hasAction(hud.hits, "settings:category:interface") ||
        hasAction(hud.hits, "shortcuts:record:archive-play")) {
        qCritical() << "Closing shortcuts did not cancel recording and fade out before restoring settings input";
        return false;
    }
    hud.draw(archive, 1920, 12.6);
    if (hud.modal != "settings" || hud.settingsScroll != settingsScroll || textY("关闭") ||
        !hasAction(hud.hits, "settings:category:interface")) {
        qCritical() << "The settings page did not retain its scroll position after closing shortcuts";
        return false;
    }
    if constexpr (PlatformFeatures::GlobalShortcuts) {
        hud.draw(archive, 1000, 13.);
        hud.action("settings:category:interface");
        hud.action("shortcuts:open");
        hud.draw(archive, 1000, 13.3);
        if (hud.modal != "settings" || !hasAction(hud.hits, "shortcuts:record:toggle") ||
            !hasAction(hud.hits, "shortcuts:record:window") ||
            hasAction(hud.hits, "shortcuts:record:archive-play")) {
            qCritical() << "Global shortcut editor did not retain its controls in compact settings";
            return false;
        }
        hud.key("Escape", false);
        hud.draw(archive, 1000, 13.6);
        if (hud.modal != "settings" || hud.state()["shortcutSettingsVisible"].toBool()) {
            qCritical() << "Escape did not close only the shortcut editor";
            return false;
        }
    }
    shortcuts.restoreDefaults(true);
    return true;
}

bool checkDesktopArchivePlaybackActions(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    constexpr auto playSelection = "archive:play-selection";
    constexpr auto returnToPlaying = "archive:return-playing";
    constexpr auto directoryInfo = "music:directory-info";
    MusicLibrary music(&host, content);
    music.refreshArchive();
    auto playing = song(51);
    auto browsing = song(52);
    playing["provider"] = music.provider;
    browsing["provider"] = music.provider;
    auto otherTrack = song(53);
    otherTrack["provider"] = music.provider;
    if (!music.openArchiveSnapshot("Playing collection", {playing, otherTrack}, playing, true, true)) {
        return false;
    }
    music.player.state["playing"] = true;
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    const QJsonObject frame{{"mode", "archive"}, {"selected", 0}, {"detail", 1}};
    hud.draw(frame, 1920, 10.);
    if (getHit(hud.hits, directoryInfo)["label"] != "查看歌单详情" ||
        hasAction(hud.hits, playSelection) || hasAction(hud.hits, returnToPlaying) ||
        !hasAction(hud.hits, "player:open")) {
        qCritical() << "Unexpected archive actions or missing queue button in the player bar";
        return false;
    }
    hud.draw(frame, 760., 10.05);
    if (!hasHudText(hud, "播放全部") || hasAction(hud.hits, "mobile:play-archive") || hasAction(hud.hits, returnToPlaying) ||
        !hasAction(hud.hits, directoryInfo) || !hasAction(hud.hits, "mobile:playlist-search") ||
        !hasAction(hud.hits, "mobile:playlist-sort")) {
        qCritical() << "Playing collection must retain a disabled Play All in the compact toolbar";
        return false;
    }
    hud.draw(frame, 1920, 10.08);
    hud.action(getHit(hud.hits, "player:open")["action"].toString());
    hud.draw(frame, 1920, 10.1);
    if (hud.modal != "player" || !hasAction(hud.hits, "player:queue:0") || !music.archiveSelectionIsPlaybackSource()) {
        return false;
    }
    hud.key("Escape", false);
    hud.draw(frame, 1920, 10.2);
    if (!hud.modal.isEmpty() ||
        !music.archiveSelectTrack(1, false)) {
        return false;
    }
    hud.draw(frame, 1920, 10.3);
    if (getHit(hud.hits, playSelection)["label"] != "播放歌曲" || music.player.current["id"] != playing["id"] ||
        !music.openArchiveSnapshot("Other collection", {playing, browsing}, playing, false)) {
        qCritical() << "Previewing another track should expose explicit playback without starting it";
        return false;
    }
    hud.draw(frame, 1920, 10.4);
    if (getHit(hud.hits, playSelection)["label"] != "播放该歌单" || !music.archiveSelectTrack(1, false)) {
        qCritical() << "Switching collections must be offered even when both tracks match";
        return false;
    }
    for (const double width : {1920., 760.}) {
        hud.draw(frame, width, 11.);
        const auto play = width >= 1080. ? playSelection : "mobile:play-archive";
        if (width >= 1080.) {
            const auto button = getHit(hud.hits, play);
            const auto header = getHit(hud.hits, directoryInfo);
            const auto title = getHit(hud.hits, "open");
            const auto breadcrumb = std::any_of(hud.hits.cbegin(), hud.hits.cend(), [&](const auto &value) {
                const auto hit = value.toObject();
                return hit["action"] == directoryInfo && hit["label"] == header["label"] &&
                       hit["x"].toDouble() == title["x"].toDouble() - 10 &&
                       hit["y"].toDouble() + hit["height"].toDouble() <= title["y"].toDouble();
            });
            const auto rightOfDetail = std::any_of(hud.hits.cbegin(), hud.hits.cend(), [&](const auto &value) {
                const auto other = value.toObject();
                return other["action"] == "open" && other["y"] == button["y"] &&
                       other["x"].toDouble() + other["width"].toDouble() < button["x"].toDouble();
            });
            if (header["x"] != 59 || header["label"] != "查看歌单详情" || !breadcrumb ||
                !rightOfDetail || button["label"] != "播放该歌单") {
                qCritical() << "Archive lost the collection title link, breadcrumb or Play All";
                return false;
            }
        }
        if (!hasAction(hud.hits, play) || !hasAction(hud.hits, returnToPlaying) ||
            hasAction(hud.hits, "music:parent") ||
            hasAction(hud.hits, "back")) {
            qCritical() << "Browsing another desktop collection lost Play All or Return to Playing" << width;
            return false;
        }
    }
    auto glassArchive = frame;
    glassArchive["glassCase"] = true;
    music.directory->item["kind"] = "album";
    hud.draw(glassArchive, 760., 11.1);
    const auto play = getHit(hud.hits, "mobile:play-archive");
    const auto back = getHit(hud.hits, returnToPlaying);
    const auto search = getHit(hud.hits, "mobile:playlist-search");
    const auto sort = getHit(hud.hits, "mobile:playlist-sort");
    const auto listTop = hud.state()["archiveListY"].toDouble();
    if (play.isEmpty() || back.isEmpty() || search.isEmpty() || sort.isEmpty() ||
        back["y"].toDouble() >= play["y"].toDouble() || back["x"].toDouble() >= 317. * 760. / 393. ||
        back["y"] != getHit(hud.hits, "archive:overview:open")["y"] ||
        play["y"] != search["y"] || play["y"] != sort["y"] ||
        listTop - play["y"].toDouble() > 68. * 760. / 393. + .01 ||
        play["y"].toDouble() + play["height"].toDouble() >= listTop) {
        qCritical() << "Browsing a compact glass album must keep playback and collection actions above its list";
        return false;
    }
    music.directory->item["kind"] = "playlist";

    int playbackStarts = 0;
    QObject::connect(&music.player, &MusicPlayer::playbackStarting, &hud, [&] { ++playbackStarts; });
    const QJsonObject detailFrame{{"mode", "detail"}, {"detail", 1}};
    hud.draw(detailFrame, 1920, 11.5);
    if (!hasAction(hud.hits, returnToPlaying)) {
        return false;
    }
    const auto collection = music.directory;
    const auto size = music.player.queue.size();
    hud.action(getHit(hud.hits, "music:enqueue")["action"].toString());
    hud.draw(detailFrame, 1920, 11.6);
    const auto newRow = "player:queue:" + QString::number(size);
    if (music.player.queue.size() != size + 1 || music.player.queue.at(size)["id"] != browsing["id"] ||
        !hasHudText(hud, "已加入播放队列")) {
        return false;
    }
    hud.action("player:open");
    hud.draw(detailFrame, 1920, 11.7);
    if (!hasAction(hud.hits, newRow) || music.directory != collection ||
        music.player.current["id"] != playing["id"] || playbackStarts != 0) {
        return false;
    }
    hud.action(getHit(hud.hits, "player:remove:" + QString::number(size))["action"].toString());
    hud.draw(detailFrame, 1920, 11.75);
    if (music.player.queue.size() != size || hasAction(hud.hits, newRow) || music.directory != collection) {
        return false;
    }
    hud.key("Escape", false);
    hud.draw(detailFrame, 1920, 11.8);
    hud.action(returnToPlaying);
    hud.draw(frame, 1920, 12.);
    if (playbackStarts != 0 || music.current["id"] != playing["id"] ||
        music.player.current["id"] != playing["id"] || hasAction(hud.hits, playSelection) ||
        hasAction(hud.hits, returnToPlaying)) {
        qCritical() << "Return to Playing restarted the track or failed to restore its collection";
        return false;
    }
    QString mode;
    QObject::connect(&music, &MusicLibrary::modeRequested, &hud, [&](const QString &next) { mode = next; });
    hud.draw(detailFrame, 1920, 13.);
    hud.key("Escape", false);
    // History points at a different track than playback when we leave this collection.
    if (mode != "archive" || !music.archiveSelectTrack(1, false) ||
        !music.openArchiveSnapshot("Other collection", {browsing}, browsing, false)) {
        return false;
    }
    const auto guideShows = [&](const QString &text) {
        return std::any_of(hud.commands.cbegin(), hud.commands.cend(), [&](const auto &value) {
            const auto cmd = value.toArray();
            return cmd[0] == "text" && cmd[1] == text;
        });
    };
    hud.draw(detailFrame, 1920, 13.5);
    mode.clear();
    hud.key("Escape", false);
    if (mode != "archive" || music.current["id"] != browsing["id"]) {
        qCritical() << "Escape should close song details before returning to the playing collection";
        return false;
    }
    hud.draw(frame, 1920, 14.);
    const bool showKeyboardGuide = !PlatformFeatures::isIPad();
    if (guideShows("返回正在播放的列表") != showKeyboardGuide || guideShows("Esc") != showKeyboardGuide) {
        return false;
    }
    hud.key("Escape", false);
    hud.draw(frame, 1920, 14.5);
    if (!music.archiveSelectionIsPlaybackSource() || music.current["id"] != playing["id"] || playbackStarts ||
        guideShows("返回正在播放的列表") || guideShows("Esc")) {
        qCritical() << "Escape should locate the playing song and clear its return hint";
        return false;
    }
    if (!music.openArchiveSnapshot("Other collection", {playing, browsing, otherTrack}, browsing, false)) {
        return false;
    }
    hud.draw(frame, 760., 14.7);
    mode.clear();
    hud.action(getHit(hud.hits, directoryInfo)["action"].toString());
    if (!music.directoryInfo || music.current["title"] != "Other collection" ||
        mode != "detail" || playbackStarts != 0 || music.player.current["id"] != playing["id"]) {
        qCritical() << "Compact archive title failed to open the browsed playlist without changing playback";
        return false;
    }
    music.returnToDirectory();
    mode.clear();
    hud.draw(frame, 1920, 14.8);
    const auto browsingInfo = getHit(hud.hits, directoryInfo);
    hud.action(browsingInfo["action"].toString());
    if (!music.directoryInfo || music.current["title"] != "Other collection" ||
        music.player.current["id"] != playing["id"] || playbackStarts != 0 || mode != "detail") {
        qCritical() << "Opening a browsed playlist changed playback or failed to show its details";
        return false;
    }
    music.returnToDirectory();
    hud.draw(frame, 1920, 14.9);
    hud.action(getHit(hud.hits, playSelection)["action"].toString());
    hud.draw(frame, 1920, 15.);
    const auto info = getHit(hud.hits, directoryInfo);
    if (!music.archiveSelectionIsPlaybackSource() || music.player.current["id"] != browsing["id"] ||
        info != browsingInfo || hasAction(hud.hits, returnToPlaying) || hasAction(hud.hits, playSelection) ||
        music.player.queue.size() != 3 || music.player.queue.index() != 1 || playbackStarts != 1) {
        qCritical() << "Playing a browsed collection should start its selected track and replace the queue";
        return false;
    }
    hud.action(info["action"].toString());
    if (!music.directoryInfo || music.current["title"] != "Other collection" || playbackStarts != 1) {
        return false;
    }
    music.returnToDirectory();
    if (!music.archiveSelectTrack(0, false) || !music.appendSelectedArchiveTrack() ||
        music.player.queue.at(2)["id"] != playing["id"] || !music.queueSelectedArchiveTrackNext() ||
        music.player.queue.index() != 0 || music.player.queue.at(1)["id"] != playing["id"] || playbackStarts != 1) {
        qCritical() << "Queueing a selected track changed current playback or inserted it in the wrong position";
        return false;
    }
    const auto manualQueue = music.player.queue.items();
    hud.draw(frame, 1920, 15.1);
    hud.action(getHit(hud.hits, playSelection)["action"].toString());
    return music.archiveSelectionIsPlaybackSource() && music.player.current["id"] == playing["id"] &&
           music.player.queue.items() == manualQueue && playbackStarts == 2;
}

bool checkArchiveTrackListPlayback(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    music.refreshArchive();
    QJsonArray tracks;
    for (int index = 0; index < 18; ++index) {
        auto track = song(51 + index);
        track["provider"] = music.provider;
        tracks.append(track);
    }
    constexpr int selectedIndex = 10;
    constexpr int targetIndex = 11;
    const auto target = tracks.at(targetIndex).toObject();
    if (!music.openArchiveSnapshot("Collection", tracks, tracks.at(selectedIndex).toObject(), false)) {
        return false;
    }

    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    hud.skipDetailOnSwitch = false;
    int playbackStarts = 0;
    QObject::connect(&music.player, &MusicPlayer::playbackStarting, &hud, [&] { ++playbackStarts; });
    const QJsonObject archive{{"mode", "archive"}, {"detail", 1}, {"viewer", false}};
    const auto directPlay = "archive:track-play:" + QString::number(targetIndex);
    hud.draw(archive, 1920, 10.);
    if (hasAction(hud.hits, directPlay)) {
        qCritical() << "Archive direct play appeared before entering the song list";
        return false;
    }

    hud.key("Tab", false);
    hud.draw(archive, 1920, 11.);
    const auto row = getHit(hud.hits, "archive:track:" + QString::number(targetIndex));
    const auto play = getHit(hud.hits, directPlay);
    const auto bounds = [](const QJsonObject &hit) {
        return QRectF(hit["x"].toDouble(), hit["y"].toDouble(), hit["width"].toDouble(),
                      hit["height"].toDouble());
    };
    const auto rowBounds = bounds(row);
    const auto playBounds = bounds(play);
    if (!rowBounds.isValid() || !playBounds.isValid() || playBounds.left() < rowBounds.right() ||
        !rowBounds.contains(QPointF(rowBounds.center().x(), playBounds.center().y())) ||
        hasAction(hud.hits, "archive:track-play:0")) {
        qCritical() << "Song list play button did not match its visible row" << row << play;
        return false;
    }
    hud.action(play["action"].toString());
    if (playbackStarts != 1 || music.archiveTrackIndex() != targetIndex ||
        music.player.current["id"] != target["id"] || !music.archiveSelectionIsPlaybackSource() ||
        music.frame["mode"] != "archive") {
        qCritical() << "Song list direct play did not start the absolute track in its collection";
        return false;
    }

    host.preferenceChanged("archive-disc-action", "preview");
    hud.clickArchiveDisc(selectedIndex);
    if (music.archiveTrackIndex() != selectedIndex || playbackStarts != 1 || music.frame["mode"] != "archive") {
        return false;
    }
    music.frame["mode"] = "archive";
    host.preferenceChanged("archive-disc-double-click-action", "details");
    hud.doubleClickArchiveDisc(selectedIndex);
    if (!hud.hasArchiveDiscDoubleClickAction() || music.archiveTrackIndex() != selectedIndex ||
        playbackStarts != 1 || music.frame["mode"] != "detail") {
        return false;
    }
    music.frame["mode"] = "archive";
    host.preferenceChanged("archive-disc-double-click-action", "off");
    hud.doubleClickArchiveDisc(targetIndex);
    if (hud.hasArchiveDiscDoubleClickAction() || music.archiveTrackIndex() != selectedIndex ||
        playbackStarts != 1 || music.frame["mode"] != "archive") {
        return false;
    }
    host.preferenceChanged("archive-disc-action", "details");
    hud.clickArchiveDisc(targetIndex);
    if (music.archiveTrackIndex() != targetIndex || playbackStarts != 1 || music.frame["mode"] != "detail") {
        return false;
    }
    music.frame["mode"] = "archive";
    hud.key("Tab", false);
    hud.draw(archive, 1920, 12.);
    hud.action(directPlay);
    if (hasAction(hud.hits, directPlay) || playbackStarts != 1) {
        qCritical() << "Song list direct play remained active after leaving the list";
        return false;
    }

    // The offline Host does not persist preferences; deliver the live update as the service would.
    host.preferenceChanged("archive-wheel-action", "preview");
    hud.scrollArchiveTracks(-1);
    if (music.archiveTrackIndex() != selectedIndex || playbackStarts != 1 || music.frame["mode"] != "archive") {
        return false;
    }
    host.preferenceChanged("archive-wheel-action", "details");
    hud.scrollArchiveTracks(1);
    if (music.archiveTrackIndex() != targetIndex || playbackStarts != 1 || music.frame["mode"] != "detail") {
        return false;
    }
    music.frame["mode"] = "archive";
    host.preferenceChanged("archive-wheel-action", "play");
    hud.scrollArchiveTracks(-2);
    if (music.archiveTrackIndex() != targetIndex - 2 || playbackStarts != 2 ||
        music.player.current["id"] != tracks.at(targetIndex - 2).toObject()["id"]) {
        return false;
    }
    host.preferenceChanged("archive-disc-double-click-action", "play");
    for (const auto *singleAction : {"play", "details"}) {
        host.preferenceChanged("archive-disc-action", singleAction);
        hud.clickArchiveDisc(targetIndex);
        hud.clickArchiveDisc(selectedIndex);
        if (music.archiveTrackIndex() != selectedIndex || playbackStarts != 2 ||
            music.frame["mode"] != "archive" ||
            music.player.current["id"] != tracks.at(targetIndex - 2).toObject()["id"]) {
            qCritical() << "Single disc clicks must preview immediately while double-click plays" << singleAction;
            return false;
        }
    }
    hud.doubleClickArchiveDisc(selectedIndex);
    if (!hud.hasArchiveDiscDoubleClickAction() || music.archiveTrackIndex() != selectedIndex ||
        playbackStarts != 3 || music.frame["mode"] != "archive" ||
        music.player.current["id"] != tracks.at(selectedIndex).toObject()["id"]) {
        return false;
    }

    host.preferenceChanged("archive-disc-double-click-action", "off");
    hud.clickArchiveDisc(targetIndex);
    return music.archiveTrackIndex() == targetIndex && playbackStarts == 3 && music.frame["mode"] == "detail";
}

bool checkArchiveTrackListUnification(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    music.refreshArchive();
    QJsonArray tracks;
    for (int index = 0; index < 4; ++index) {
        auto track = song(71 + index);
        track["provider"] = music.provider;
        tracks.append(track);
    }
    if (!music.openArchiveSnapshot("LoneTrail", tracks, tracks.first().toObject(), false)) {
        qCritical() << "Failed to open archive snapshot for track list unification check";
        return false;
    }

    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    int playbackStarts = 0;
    QObject::connect(&music.player, &MusicPlayer::playbackStarting, &hud, [&] { ++playbackStarts; });
    const QJsonObject archive{{"mode", "archive"}, {"detail", 1}, {"viewer", false}};

    // 构造后未手动发射偏好变更前，默认动作应已按当前平台默认预设绑定。
    hud.clickArchiveDisc(1);
    if (RHINE_MOBILE) {
        if (music.archiveTrackIndex() != 1 || playbackStarts != 0) {
            qCritical() << "Mobile NativeHud did not bind browse-first disc click default";
            return false;
        }
        hud.doubleClickArchiveDisc(1);
        if (playbackStarts != 1) {
            qCritical() << "Mobile NativeHud did not bind browse-first disc double-click default";
            return false;
        }
    } else if (music.archiveTrackIndex() != 1 || playbackStarts != 1) {
        qCritical() << "Desktop NativeHud did not bind playback-first disc click default";
        return false;
    }
    music.selectArchiveTrack(0, MusicLibrary::TrackAction::Preview, false);
    playbackStarts = 0;

    // 横屏开启孤星模式后应记录列表遮挡边界，关闭后清空。
    hud.draw(archive, 1920., 10.);
    if (hud.archiveTrackListActive() || hud.archiveTrackListBounds.has_value()) {
        qCritical() << "Landscape archive started in track list mode unexpectedly";
        return false;
    }
    hud.action("archive:tab-mode");
    hud.draw(archive, 1920., 11.);
    if (!hud.archiveTrackListActive() || !hud.archiveTrackListBounds ||
        hud.archiveTrackListBounds->isEmpty()) {
        qCritical() << "Landscape Lone Trail mode did not record archiveTrackListBounds";
        return false;
    }

    // 横屏孤星模式下滚轮与键盘方向键均为非循环边界。
    host.preferenceChanged("archive-wheel-action", "preview");
    hud.scrollArchiveTracks(-1);
    if (music.archiveTrackIndex() != 0) {
        qCritical() << "Lone Trail wheel wrapped around at top";
        return false;
    }
    hud.key("ArrowLeft", false);
    if (music.archiveTrackIndex() != 0) {
        qCritical() << "Lone Trail keyboard ArrowLeft wrapped around at top";
        return false;
    }
    for (int step = 0; step < 5; ++step) {
        hud.key("ArrowRight", false);
    }
    if (music.archiveTrackIndex() != tracks.size() - 1) {
        qCritical() << "Lone Trail keyboard ArrowRight did not clamp at bottom";
        return false;
    }
    hud.scrollArchiveTracks(1);
    if (music.archiveTrackIndex() != tracks.size() - 1) {
        qCritical() << "Lone Trail wheel wrapped around at bottom";
        return false;
    }

    // 关闭孤星模式后，切换到竖屏应保持 archiveTrackListActive() 为 true，且按 Tab 不篡改横屏开关。
    hud.action("archive:tab-mode");
    hud.draw(archive, 1920., 12.);
    if (hud.trackListMode || hud.archiveTrackListBounds.has_value()) {
        qCritical() << "Disabling Lone Trail mode did not clear trackListMode or bounds";
        return false;
    }
    constexpr double portraitWidth = 393. * 1080. / 852.;
    hud.draw(archive, portraitWidth, 13., 393.);
    if (!hud.compactLayout() || !hud.archiveTrackListActive() ||
        !hud.state()["archiveTrackList"].toBool()) {
        qCritical() << "Portrait mode did not activate unified Lone Trail state";
        return false;
    }
    hud.key("Tab", false);
    if (hud.trackListMode) {
        qCritical() << "Portrait Tab key mutated desktop trackListMode preference";
        return false;
    }

    // 竖屏下滚轮与键盘同样不循环，滚轮遵循设置项。
    hud.scrollArchiveTracks(1);
    if (music.archiveTrackIndex() != tracks.size() - 1 || playbackStarts != 0) {
        qCritical() << "Portrait scroll wrapped around at bottom or played in preview mode";
        return false;
    }
    host.preferenceChanged("archive-wheel-action", "play");
    hud.scrollArchiveTracks(-1);
    if (music.archiveTrackIndex() != tracks.size() - 2 || playbackStarts != 1) {
        qCritical() << "Portrait wheel scroll ignored archive-wheel-action=play";
        return false;
    }
    host.preferenceChanged("archive-wheel-action", "preview");
    hud.scrollArchiveTracks(1);
    if (music.archiveTrackIndex() != tracks.size() - 1 || playbackStarts != 1) {
        qCritical() << "Portrait scroll ignored archive-wheel-action=preview";
        return false;
    }
    playbackStarts = 0;
    hud.key("ArrowRight", false);
    if (music.archiveTrackIndex() != tracks.size() - 1) {
        qCritical() << "Portrait keyboard ArrowRight wrapped around at bottom";
        return false;
    }
    host.preferenceChanged("archive-disc-action", "preview");
    host.preferenceChanged("archive-disc-double-click-action", "play");
    hud.clickArchiveDisc(0);
    if (music.archiveTrackIndex() != 0 || playbackStarts != 0) {
        qCritical() << "Portrait disc click ignored browse-first preview preference";
        return false;
    }
    hud.doubleClickArchiveDisc(0);
    if (music.archiveTrackIndex() != 0 || playbackStarts != 1) {
        qCritical() << "Portrait disc double-click did not play";
        return false;
    }
    return true;
}

bool checkPortraitSettings(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    constexpr double width = 375. * 1080. / 667.;
    constexpr double unit = width / 393.;
    const QJsonObject frame{{"mode", "archive"}, {"detail", 1}, {"selected", 0}};
    const auto draw = [&](double time = 50.) { hud.draw(frame, width, time, 375.); };
    draw(49.);
    hud.openModal("settings");
    draw(49.);
    hud.reduced = false;
    const auto moving = [&](double direction) {
        for (const auto &entry : hud.commands) {
            const auto command = entry.toArray();
            if (command.at(0) == "translate" && command.at(2).toDouble() == 0. &&
                command.at(1).toDouble() * direction > 0. && std::abs(command.at(1).toDouble()) < 32.) {
                return true;
            }
        }
        return false;
    };
    hud.action("settings:category:interface");
    draw(49.1);
    draw(49.2);
    if (!moving(1.) || hasAction(hud.hits, "settings:index")) {
        qCritical() << "Portrait settings did not slide in with input suspended";
        return false;
    }
    draw(49.4);
    if (!hasAction(hud.hits, "settings:index")) {
        qCritical() << "Portrait settings did not resume input after entry";
        return false;
    }
    hud.action("settings:index");
    draw(49.5);
    draw(49.6);
    if (!moving(-1.) || hasAction(hud.hits, "settings:category:interface")) {
        qCritical() << "Portrait settings did not reverse the slide on return";
        return false;
    }
    draw(49.8);
    for (const auto &entry : hud.commands) {
        const auto command = entry.toArray();
        if (command.at(0) == "fill" && command.at(2) == 20. && command.at(4) == 2. &&
            command.at(5).toDouble() > 20.) {
            qCritical() << "Portrait settings retained a category focus stripe";
            return false;
        }
    }
    hud.reduced = true;
    if (!hasAction(hud.hits, "settings:category:sources")) {
        qCritical() << "Portrait settings did not open on the category index";
        return false;
    }
    hud.action("settings:category:sources");
    draw();
    if (hud.modal != "settings" || !hasAction(hud.hits, "provider:siren") ||
        !hasAction(hud.hits, "settings:index") || hasAction(hud.hits, "settings:category:sources")) {
        qCritical() << "Portrait music sources did not open the combined platform page";
        return false;
    }
    const auto back = hudHitRect(getHit(hud.hits, "settings:index"));
    bool aligned = false;
    for (const auto &entry : hud.commands) {
        const auto command = entry.toArray();
        if (command.at(0) == "text" && command.at(1) == "音乐来源") {
            const auto bounds = glyphs.bounds(command.at(1).toString(), command.at(4).toDouble(),
                                               command.at(5).toString());
            const double center = command.at(3).toDouble() + bounds["y"].toDouble() +
                                  bounds["height"].toDouble() / 2.;
            aligned = std::abs(back.center().y() / unit - center) < .01;
            break;
        }
    }
    if (!aligned) {
        qCritical() << "Portrait settings back control is off the title centerline";
        return false;
    }
    const auto siren = getHit(hud.hits, "provider:siren");
    const auto providers = ProviderRegistry::instance().ids();
    for (const auto &id : providers) {
        if (id == "siren" || (id == "local" && !PlatformFeatures::LocalMusic)) {
            continue;
        }
        const auto second = getHit(hud.hits, "provider:" + id);
        if (siren["y"] != second["y"] || siren["x"].toDouble() >= second["x"].toDouble() ||
            siren["height"].toDouble() < 44. * unit || siren["width"] != second["width"]) {
            qCritical() << "Portrait source cards did not form a two-column touch grid";
            return false;
        }
        break;
    }
    hud.dragSettings(-1080.);
    draw();
    const auto plugins = getHit(hud.hits, "plugins");
    if (plugins["width"].toDouble() <= siren["width"].toDouble()) {
        qCritical() << "Portrait music sources lost the full-width plugin card";
        return false;
    }
    hud.action("settings:index");
    draw();
    if (!hasAction(hud.hits, "settings:category:sources")) {
        qCritical() << "The combined source page did not return to the settings index";
        return false;
    }

    const auto originalTheme = hud.themeMode;
    const QString targetTheme = originalTheme == "light" ? "dark" : "light";
    const auto targetLabel = targetTheme == "light" ? QStringLiteral("亮色") : QStringLiteral("暗色");
    hud.setSettingsSearch(targetLabel);
    draw();
    if (!hasAction(hud.hits, "settings:search-submit") ||
        getHit(hud.hits, "settings:found:0").value("label") != "界面配色") {
        qCritical() << "Portrait settings search did not match an unselected theme option";
        return false;
    }
    hud.action("settings:search-submit");
    draw();
    if (!hasAction(hud.hits, "expand:theme")) {
        qCritical() << "Portrait search did not reveal its target";
        return false;
    }
    hud.action("expand:theme");
    draw();
    const auto theme = getHit(hud.hits, "expand:theme");
    const auto optionAction = "setting:theme:" + targetTheme;
    const auto option = getHit(hud.hits, optionAction);
    if (!option["radio"].toBool() ||
        option["y"].toDouble() < theme["y"].toDouble() + theme["height"].toDouble() - .01 ||
        hasAction(hud.hits, "settings:dismiss-options")) {
        qCritical() << "Portrait settings rendered the options outside the inline radio group";
        return false;
    }
    hud.action(optionAction);
    draw();
    const bool selected = hud.themeMode == targetTheme && getHit(hud.hits, optionAction)["checked"].toBool();
    hud.action("setting:theme:" + originalTheme);
    hud.key("Escape", false);
    if (!selected) {
        qCritical() << "Portrait inline setting did not keep the new selection checked";
        return false;
    }

    hud.reduced = false;
    draw(51.);
    hud.settingsScroll = 0.;
    hud.dragSettings(20. * unit);
    const auto beforeFlick = hud.settingsScroll;
    if (beforeFlick <= 0. || !hud.flickSettings(500. * unit)) {
        qCritical() << "Portrait settings did not start scrolling with inertia";
        return false;
    }
    draw(51.07);
    if (hud.settingsScroll <= beforeFlick || !hud.stopSettingsFlick()) {
        qCritical() << "Portrait settings inertia did not advance or stop on a new press";
        return false;
    }
    return true;
}

// ---------------------------- BEGIN 區塊 ------------------------------------
namespace {
// WCAG 2.1 相對亮度；顏色一律走 jcommand 內的原文，不接受手抄常數。
double contrastChannel(double value) {
    value = std::clamp(value, 0., 1.);
    return value <= .04045 ? value / 12.92 : std::pow((value + .055) / 1.055, 2.4);
}
double contrastLuminance(const QJsonArray &color) {
    return .2126 * contrastChannel(color.at(0).toDouble()) +
           .7152 * contrastChannel(color.at(1).toDouble()) +
           .0722 * contrastChannel(color.at(2).toDouble());
}
double contrastRatio(const QJsonArray &a, const QJsonArray &b) {
    const double la = contrastLuminance(a), lb = contrastLuminance(b);
    return (std::max(la, lb) + .05) / (std::min(la, lb) + .05);
}
QJsonArray contrastComposite(const QJsonArray &top, const QJsonArray &bottom) {
    const double alpha = std::clamp(top.at(3).toDouble(1.), 0., 1.);
    QJsonArray out;
    for (int i = 0; i < 3; ++i) {
        out.append(top.at(i).toDouble() * alpha + bottom.at(i).toDouble() * (1. - alpha));
    }
    out.append(1.);
    return out;
}
QString contrastDescribe(const QJsonArray &color) {
    return QString("#%1%2%3 a%4")
        .arg(int(std::lround(color.at(0).toDouble() * 255.)), 2, 16, QLatin1Char('0'))
        .arg(int(std::lround(color.at(1).toDouble() * 255.)), 2, 16, QLatin1Char('0'))
        .arg(int(std::lround(color.at(2).toDouble() * 255.)), 2, 16, QLatin1Char('0'))
        .arg(color.at(3).toDouble(1.), 0, 'f', 2)
        .toUpper();
}
// fill-path 只由 roundedRectPath 產生（絕對 M/L/H/V/C），座標外框即該填色矩形。
std::optional<QRectF> contrastPathBounds(const QString &path) {
    static const QRegularExpression token(QStringLiteral("([A-Za-z])|(-?\\d+(?:\\.\\d+)?)"));
    auto matches = token.globalMatch(path);
    double left = 0, right = 0, top = 0, bottom = 0;
    bool any = false;
    QChar op;
    QVector<double> pending;
    auto take = [&](double x, double y) {
        if (!any) {
            left = right = x;
            top = bottom = y;
            any = true;
            return;
        }
        left = std::min(left, x);
        right = std::max(right, x);
        top = std::min(top, y);
        bottom = std::max(bottom, y);
    };
    while (matches.hasNext()) {
        const auto match = matches.next();
        const auto command = match.captured(0);
        if (command.at(0).isLetter()) {
            op = command.at(0).toUpper();
            pending.clear();
            continue;
        }
        pending.append(command.toDouble());
        if (op == QLatin1Char('M') || op == QLatin1Char('L')) {
            if (pending.size() >= 2) {
                take(pending.at(0), pending.at(1));
                pending.clear();
            }
        } else if (op == QLatin1Char('H')) {
            take(pending.last(), top);
            pending.clear();
        } else if (op == QLatin1Char('V')) {
            take(left, pending.last());
            pending.clear();
        } else if (op == QLatin1Char('C')) {
            while (pending.size() >= 6) {
                for (int i = 0; i < 6; i += 2) {
                    take(pending.at(i), pending.at(i + 1));
                }
                pending.remove(0, 6);
            }
        }
    }
    if (!any) {
        return std::nullopt;
    }
    return QRectF(left, top, right - left, bottom - top);
}
struct ContrastPaint {
    int index = 0;
    QRectF rect;
    QJsonArray color;
    double alpha = 1.;
};
struct ContrastRow {
    QString frame;
    QString layer;
    QString text;
    QString weight;
    double size = 0;
    double ratio = 0;
    double need = 0;
    QJsonArray color;
    QJsonArray backdrop;
    bool ok = false;
};
// 重放單一命令層：回傳覆蓋錨點的最終背景（未上不透明底色時改用最亮透射參考）。
QJsonArray contrastBackdrop(const QVector<ContrastPaint> &paints, int index, double x, double y,
                            const QJsonArray &base, bool transmissive) {
    QJsonArray backdrop = base;
    bool painted = false;
    for (const auto &paint : paints) {
        if (paint.index >= index) {
            break;
        }
        if (paint.rect.height() < 4. || paint.rect.width() < 8. ||
            !paint.rect.adjusted(-.01, -.01, .01, .01).contains(x, y)) {
            continue;
        }
        QJsonArray color = paint.color;
        QJsonArray scaled = color;
        scaled[3] = color.at(3).toDouble(1.) * paint.alpha;
        backdrop = contrastComposite(scaled, backdrop);
        if (scaled.at(3).toDouble() >= .999) {
            painted = true;
        }
    }
    // 透射時（頁面未鋪底色）文字壓在 3D 場景上；場景底色即 glass paper
    // （ResponsiveHudCanvas.cpp:46 註解「沿用 3D 場景的深藍底色」同源），故仍以 base 為底。
    return painted || !transmissive ? backdrop : base;
}
} // namespace

bool checkPortraitGlassContrast(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    music.current = song(802);
    music.player.current = music.current;
    music.player.state["seekable"] = true;
    music.player.state["duration"] = 180000;
    music.player.state["position"] = 15000;
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;

    // 透明主題的頁面底色（glass 恆為深藍紙色，與 3D 場景底色同源）。
    const auto dumpRoot = qEnvironmentVariable("RHINE_HUD_CONTRAST_DUMP");
    QJsonArray dumps;
    QVector<ContrastRow> rows;
    QStringList failures;
    QStringList coverage;
    int skipped = 0;
    double seed = 900.;

    // strict = issue #141 目標 frame，一律套 WCAG 4.5/3.0；反回歸 frame 只要求
    // 不低於 3.0 的可讀下限，實際色值另以 dump 對照 HEAD 基線（見 PLAN.md 第 4 節）。
    const auto runFrame = [&](const QString &name, const QJsonObject &frame, double width, bool dark,
                              bool glass, bool strict, const QStringList &expect) {
        hud.dark = dark;
        // NativeHud::draw 只在 glassBackend != None 時把 glassCase 轉成 appleGlass
        // （NativeHud.cpp:907-909），否則走 canvas 非玻璃路徑，玻璃面板命令不會出現。
        hud.glassBackend = glass ? NativeHud::GlassBackend::Apple : NativeHud::GlassBackend::None;
        hud.draw(frame, width, seed++);
        const QJsonArray base = ResponsiveHudCanvas::paperColor(dark, glass);
        const bool transmissive = dark && glass;
        QVector<QPair<QString, QJsonArray>> layers{{QStringLiteral("commands"), hud.commands}};
        for (int index = 0; index < hud.glassSurfaces.size(); ++index) {
            layers.append({QStringLiteral("glass%1").arg(index), hud.glassSurfaces[index].commands});
        }
        QStringList texts;
        for (const auto &layer : layers) {
            const auto &commands = layer.second;
            QVector<ContrastPaint> paints;
            QHash<int, double> alphaAt;
            QVector<double> stack{1.};
            for (int index = 0; index < commands.size(); ++index) {
                const auto command = commands.at(index).toArray();
                const auto op = command.at(0).toString();
                if (op == "save") {
                    stack.append(stack.last());
                } else if (op == "restore") {
                    if (stack.size() > 1) {
                        stack.removeLast();
                    }
                } else if (op == "alpha") {
                    stack.last() = stack.last() * command.at(1).toDouble();
                } else if (op == "text") {
                    alphaAt.insert(index, stack.last());
                } else if (op == "fill") {
                    paints.append({index,
                                   QRectF(command.at(2).toDouble(), command.at(3).toDouble(),
                                          command.at(4).toDouble(), command.at(5).toDouble()),
                                   command.at(1).toArray(), stack.last()});
                } else if (op == "fill-path") {
                    const auto bounds = contrastPathBounds(command.at(1).toString());
                    if (bounds) {
                        paints.append({index, *bounds, command.at(2).toArray(), stack.last()});
                    }
                }
            }
            for (int index = 0; index < commands.size(); ++index) {
                const auto command = commands.at(index).toArray();
                if (command.at(0).toString() != "text") {
                    continue;
                }
                const QString value = command.at(1).toString();
                const double x = command.at(2).toDouble();
                const double y = command.at(3).toDouble();
                const double size = command.at(4).toDouble();
                const QString weight = command.at(5).toString();
                QJsonArray color = command.at(7).toArray();
                bool numeric = color.size() >= 3;
                for (int i = 0; i < color.size() && numeric; ++i) {
                    numeric = color.at(i).isDouble();
                }
                if (!numeric) {
                    ++skipped;
                    continue;
                }
                color.append(color.size() > 3 ? color.at(3).toDouble() : 1.);
                color[3] = color.at(3).toDouble() * alphaAt.value(index, 1.);
                const auto backdrop =
                    contrastBackdrop(paints, index, x + 1., y + size / 2., base, transmissive);
                const auto foreground = contrastComposite(color, backdrop);
                const bool large = size >= 18. - .01 ||
                                   ((weight == "bold" || weight == "demibold") && size >= 14. - .01);
                const double need = strict ? (large ? 3. : 4.5) : 3.;
                const double ratio = contrastRatio(foreground, backdrop);
                ContrastRow row{name, layer.first, value, weight, size, ratio, need, color, backdrop,
                                ratio + 1e-9 >= need};
                rows.append(row);
                texts.append(value);
                qInfo().noquote() << "[contrast]" << name << layer.first << value << "size" << size
                                  << weight << "fg" << contrastDescribe(color) << "bg"
                                  << contrastDescribe(backdrop) << "ratio" << QString::number(ratio, 'f', 2)
                                  << "need" << need << (row.ok ? "PASS" : "FAIL");
                if (!row.ok) {
                    failures.append(QString("%1/%2/%3 %4:1 < %5:1 (fg %6 bg %7)")
                                        .arg(name, layer.first, value)
                                        .arg(ratio, 0, 'f', 2)
                                        .arg(need, 0, 'f', 1)
                                        .arg(contrastDescribe(color), contrastDescribe(backdrop)));
                }
            }
        }
        for (const auto &wanted : expect) {
            const bool found = std::any_of(texts.cbegin(), texts.cend(), [&](const QString &value) {
                return value == wanted || value.startsWith(wanted);
            });
            if (!found) {
                coverage.append(QString("%1 缺少「%2」").arg(name, wanted));
                qWarning().noquote() << "[contrast] coverage gap" << name << wanted;
            }
        }
        if (!dumpRoot.isEmpty()) {
            QJsonArray layerDumps;
            for (const auto &layer : layers) {
                layerDumps.append(QJsonObject{{"name", layer.first}, {"commands", layer.second}});
            }
            dumps.append(QJsonObject{{"name", name},
                                     {"dark", dark},
                                     {"glass", glass},
                                     {"strict", strict},
                                     {"base", base},
                                     {"transmissive", transmissive},
                                     {"brightScene", base},
                                     {"layers", layerDumps}});
        }
    };

    constexpr double portrait = 393. * 1080. / 852.;
    const auto frameFor = [](bool dark, bool glass) {
        // appleGlass 讓底部導航與播放條走玻璃面板路徑（ResponsiveHudLayout.cpp:500-555），
        // 文字命令才會出現在 glassSurfaces[*].commands 裡。
        return QJsonObject{{"dark", dark}, {"glassCase", glass}, {"appleGlass", glass}, {"mode", "archive"}};
    };

    // 具名覆蓋：底部導航（issue #141 指定，塞壬唱片源無發現頁 #140）+ 隊列頁標題與曲目名。
    QStringList navLabels{QStringLiteral("资料库"), QStringLiteral("搜索"), QStringLiteral("设置")};
    if (music.isLocal() || !music.isSiren()) {
        navLabels.insert(1, QStringLiteral("发现"));
    }
    QStringList queueTexts{QStringLiteral("播放队列")};
    for (const auto &key : {QStringLiteral("title"), QStringLiteral("artist")}) {
        const auto value = music.current[key].toString();
        if (!value.isEmpty()) {
            queueTexts.append(value);
        }
    }
    // 目標：豎屏 + dark + glass（issue #141 現場）。
    runFrame("portrait-glass/home", frameFor(true, true), portrait, true, true, true,
             navLabels);
    hud.openModal("player");
    runFrame("portrait-glass/queue", frameFor(true, true), portrait, true, true, true,
             queueTexts);
    hud.closeModal();
    hud.openModal("settings");
    runFrame("portrait-glass/settings", frameFor(true, true), portrait, true, true, true, {});
    hud.closeModal();
    hud.openModal("saved");
    runFrame("portrait-glass/saved", frameFor(true, true), portrait, true, true, true, {});
    hud.closeModal();
    hud.openModal("discover");
    runFrame("portrait-glass/discover", frameFor(true, true), portrait, true, true, true, {});
    hud.closeModal();
    hud.openModal("search");
    runFrame("portrait-glass/search", frameFor(true, true), portrait, true, true, true, {});
    hud.closeModal();

    // 反回歸：深色常規、淺色、桌面。
    // 判別 frame：dark=false 旗標 + glassCase=true（修復前淺色 ink 壓在深藍場景上 → FAIL）。
    runFrame("portrait-glasslight/home", frameFor(false, true), portrait, false, true, true,
             navLabels);
    hud.openModal("player");
    runFrame("portrait-glasslight/queue", frameFor(false, true), portrait, false, true, true,
             queueTexts);
    hud.closeModal();
    runFrame("portrait-dark/home", frameFor(true, false), portrait, true, false, false,
             navLabels);
    hud.openModal("player");
    runFrame("portrait-dark/queue", frameFor(true, false), portrait, true, false, false,
             queueTexts);
    hud.closeModal();
    runFrame("portrait-light/home", frameFor(false, false), portrait, false, false, false,
             navLabels);
    hud.openModal("player");
    runFrame("portrait-light/queue", frameFor(false, false), portrait, false, false, false,
             queueTexts);
    hud.closeModal();
    runFrame("desktop-dark/home", frameFor(true, false), 1920., true, false, false, {});
    hud.openModal("player");
    runFrame("desktop-dark/queue", frameFor(true, false), 1920., true, false, false,
             queueTexts);
    hud.closeModal();

    if (!dumpRoot.isEmpty()) {
        QDir().mkpath(dumpRoot);
        QFile file(dumpRoot + "/issue141-contrast-dump.json");
        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            file.write(QJsonDocument(QJsonObject{{"frames", dumps}}).toJson(QJsonDocument::Indented));
            file.close();
        }
    }
    qInfo().noquote() << "[contrast] measured" << rows.size() << "violations" << failures.size()
                      << "skipped(non-numeric color)" << skipped << "coverage gaps" << coverage.size();
    if (!failures.isEmpty()) {
        for (const auto &failure : failures) {
            qCritical().noquote() << "Contrast below WCAG target" << failure;
        }
        return false;
    }
    return true;
}

/** Music Studio follows the playing song. A stale click after a resize must not open it. */
bool checkRehearsalEntry(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    std::unique_ptr<MusicLibrary> music(createTestMusicLibrary(&host, hudTestProvider(), content));
    music->current["title"] = "春日序曲 (Instrumental)";
    music->player.current = music->current;
    HudSceneActions scene;
    scene.mode = [](QString) {};
    scene.pointer = [](QString, double, double, double) {};
    NativeHud hud(&host, &glyphs, music.get(), scene);
    hud.reduced = true;
    QJsonObject frame{{"mode", "detail"}, {"detail", 1}};
    const auto route = QStringLiteral("player:rehearsal");
    int requests = 0;
    QObject::connect(&hud, &NativeHud::rehearsalRequested, &hud, [&requests] { ++requests; });
    const auto check = [&](double width, bool expected, bool capture = false) {
        hud.draw(frame, width, 100);
        const auto hit = getHit(hud.hits, route);
        const auto viewer = getHit(hud.hits, "viewer");
        const auto before = requests;
        hud.action(route);
        if ((!hit.isEmpty()) != expected || requests - before != int(expected)) {
            qCritical() << "Rehearsal visibility or stale input mismatch" << width << hud.lyricsMode << hit;
            return false;
        }
        const auto bounds = hud.state()["songDetailBounds"].toObject();
        if (expected) {
            const auto button = hudHitRect(hit);
            const auto panel = hudHitRect(bounds);
            if (viewer.isEmpty() || !panel.contains(button) || button.left() < panel.center().x() ||
                hit["label"] != "逆向分析") {
                qCritical() << "Music Studio entry outside detail header" << bounds << hit;
                return false;
            }
            for (const auto action : {"music:like", "player:lyrics-close", "music:play", "music:artist:0"}) {
                if (button.intersects(hudHitRect(getHit(hud.hits, action)))) {
                    qCritical() << "Music Studio entry overlaps" << action;
                    return false;
                }
            }
            const auto &commands =
                hud.glassPageSurface.commands.isEmpty() ? hud.commands : hud.glassPageSurface.commands;
            bool labelFits = false;
            bool rounded = false;
            for (const auto &value : commands) {
                const auto cmd = value.toArray();
                if (cmd[0] == "text" && cmd[1] == "逆向分析") {
                    const auto ink = glyphs.textPath(cmd[1].toString(), cmd[2].toDouble(), cmd[3].toDouble(),
                                                     cmd[4].toDouble(), cmd[5].toString()).boundingRect();
                    labelFits = button.adjusted(-1., -1., 1., 1.).contains(ink);
                } else if (cmd[0] == "fill-path") {
                    rounded |= cmd[1] == HudUi::roundedRectPath(button, button.height() / 2);
                }
            }
            if (!labelFits || rounded != frame.value("glassCase").toBool()) {
                qCritical() << "Music Studio entry layout mismatch" << button << hud.lyricsMode << labelFits << rounded;
                return false;
            }
            const auto folder = qEnvironmentVariable("RHINE_HUD_CAPTURE_DIR");
            if (capture && !folder.isEmpty() && width == 1920. && !hud.lyricsMode) {
                QDir().mkpath(folder);
                QImage preview(1920, 1080, QImage::Format_ARGB32_Premultiplied);
                preview.fill(QColor("#eeece4"));
                QPainter painter(&preview);
                glyphs.commands(painter, commands, [&host](QString key) { return host.image(key); });
                painter.end();
                preview.save(folder + "/rehearsal-entry.png");
            }
        }
        return true;
    };
    for (const bool lyrics : {false, true}) {
        hud.lyricsMode = lyrics;
        for (const double width : {1920., 1079., 540., 1080., 1920.}) {
            if (!check(width, PlatformFeatures::Rehearsal && width >= 1080, true)) {
                return false;
            }
        }
    }
    hud.lyricsMode = false;
    if (PlatformFeatures::Rehearsal) {
        music->current["title"] = QStringLiteral("春日序曲").repeated(10);
        music->player.current = music->current;
        host.preferenceChanged("text-scale", "130");
        for (auto backend : {NativeHud::GlassBackend::None, NativeHud::GlassBackend::Frosted,
                             NativeHud::GlassBackend::Apple}) {
            hud.glassBackend = backend;
            hud.dark = backend != NativeHud::GlassBackend::None;
            frame["glassCase"] = hud.dark;
            for (bool lyrics : {false, true}) {
                hud.lyricsMode = lyrics;
                if (!check(1080., true) || !check(1920., true)) {
                    return false;
                }
            }
        }
        host.preferenceChanged("text-scale", "100");
        hud.lyricsMode = false;
        hud.dark = false;
        frame["glassCase"] = false;
        const auto checkSurfaces = [&](double sheet, double workspace, bool showDetail, bool showBar) {
            hud.setRehearsalTransition(sheet, workspace);
            hud.draw(frame, 1920., 105.);
            return hasAction(hud.hits, route) == showDetail &&
                   hud.state()["playerBounds"].isObject() == showBar;
        };
        if (!checkSurfaces(1., 0., false, true) || !checkSurfaces(0., 1., false, false) ||
            !checkSurfaces(0., 0., true, true)) {
            qCritical() << "Rehearsal sheet and workspace must hand off the player bar";
            return false;
        }
    }
    music->player.current = song(2);
    if (!check(1920, false)) {
        return false;
    }
    music->player.current = {};
    return check(1920, false);
}

bool checkLyricsPointerReveal(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    NativeScene scene(root);
    NativeApplication app(&host, &glyphs, &scene, content);
    app.music.current = song(1);
    app.music.player.current = song(1);
    app.music.player.lyrics.applyPlaybackSnapshot(
        {{"document", QJsonObject{{"lines", QJsonArray{QJsonObject{{"text", "第一句测试歌词"},
                                                                   {"startMs", 0}},
                                                       QJsonObject{{"text", "第二句测试歌词"},
                                                                   {"startMs", 5000}}}}}},
         {"index", 0},
         {"status", "ready"}});
    app.hud.reduced = true;
    constexpr double width = 393. * 1080 / 852;
    const QJsonObject frame{{"mode", "detail"}, {"detail", 1}};
    app.hud.draw(frame, width, 50);
    const auto freePoint = [](const NativeHud &target, double maxWidth) {
        for (double y = 20.; y < 1060.; y += 16.) {
            for (double x = 12.; x < maxWidth - 72.; x += 16.) {
                bool inside = false;
                for (const auto &value : target.hits) {
                    const auto hit = value.toObject();
                    const QRectF rect(hit["x"].toDouble(), hit["y"].toDouble(),
                                      hit["width"].toDouble(), hit["height"].toDouble());
                    if (rect.contains(QPointF(x, y))) {
                        inside = true;
                        break;
                    }
                }
                if (!inside) {
                    return QPointF(x, y);
                }
            }
        }
        return QPointF();
    };
    const auto hideControls = [&](double time) {
        app.hud.lyricsControlsVisible = false;
        app.hud.m_lyricsControlsMotion.set(false, time, true);
        app.hud.draw(frame, width, time);
    };
    if (!app.hud.compactLayout() || !app.hud.modal.isEmpty() || app.hud.lyricsMode) {
        qCritical() << "Compact pointer lyrics fixture was not in the expected detail state";
        return false;
    }
    auto point = freePoint(app.hud, width);
    if (point.isNull()) {
        qCritical() << "Could not find a non-hit point for compact pointer checks";
        return false;
    }
    const bool controlsBeforeNonLyrics = app.hud.lyricsControlsVisible;
    app.hud.action("mobile:lyrics-reveal");
    app.pointer("pointerdown", point.x(), point.y());
    app.pointer("pointerup", point.x(), point.y());
    if (app.hud.lyricsMode || app.hud.lyricsControlsVisible != controlsBeforeNonLyrics) {
        qCritical() << "Compact pointer interaction changed controls outside lyrics mode";
        return false;
    }
    app.hud.action("player:lyrics");
    app.hud.draw(frame, width, 100);
    if (!app.hud.compactLayout() || !app.hud.lyricsMode || !app.hud.lyricsControlsVisible ||
        getHit(app.hud.hits, "player:toggle").isEmpty()) {
        qCritical() << "Compact pointer fixture did not enter visible lyrics controls";
        return false;
    }
    const auto visiblePlayerBounds = app.hud.state()["playerBounds"].toObject();
    hideControls(100.5);
    point = freePoint(app.hud, width);
    if (point.isNull() || app.hud.state()["lyricsControlsOpacity"].toDouble() > .01 ||
        app.hud.state()["playerBounds"].toObject().isEmpty() ||
        hasAction(app.hud.hits, "player:toggle") || hasAction(app.hud.hits, "player:prev") ||
        hasAction(app.hud.hits, "player:next") || hasAction(app.hud.hits, "player:lyrics-follow")) {
        qCritical() << "Compact pointer fixture failed to hide lyrics controls";
        return false;
    }
    app.pointer("pointerdown", point.x(), point.y());
    app.pointer("pointerup", point.x(), point.y());
    if (!app.hud.lyricsControlsVisible) {
        qCritical() << "Compact lyrics click did not reveal hidden controls";
        return false;
    }
    app.hud.draw(frame, width, 101.5);
    const double revealedOpacity = app.hud.state()["lyricsControlsOpacity"].toDouble();
    const auto revealedPlayerBounds = app.hud.state()["playerBounds"].toObject();
    if (revealedOpacity <= 0. || revealedPlayerBounds != visiblePlayerBounds ||
        getHit(app.hud.hits, "player:toggle").isEmpty() ||
        getHit(app.hud.hits, "player:prev").isEmpty() ||
        getHit(app.hud.hits, "player:next").isEmpty()) {
        qCritical() << "Compact lyrics controls stayed hidden or lost player hits after a pointer click";
        return false;
    }
    app.hud.action(getHit(app.hud.hits, "player:toggle")["action"].toString());
    app.hud.draw(frame, width, 101.6);
    if (!app.hud.lyricsMode || !app.hud.lyricsControlsVisible) {
        qCritical() << "Visible lyrics player control action left the lyrics page";
        return false;
    }
    hideControls(102);
    point = freePoint(app.hud, width);
    if (point.isNull()) {
        return false;
    }
    app.pointer("pointerdown", point.x(), point.y());
    app.pointer("pointermove", point.x() + 6., point.y());
    app.pointer("pointerup", point.x() + 6., point.y());
    if (!app.hud.lyricsControlsVisible) {
        qCritical() << "Six-pixel compact lyric click did not reveal controls";
        return false;
    }
    app.hud.draw(frame, width, 102.5);
    if (app.hud.state()["lyricsControlsOpacity"].toDouble() <= 0. ||
        getHit(app.hud.hits, "player:toggle").isEmpty()) {
        qCritical() << "Compact lyrics controls remained hidden after a six-pixel click";
        return false;
    }
    hideControls(103);
    point = freePoint(app.hud, width);
    if (point.isNull()) {
        return false;
    }
    app.pointer("pointerdown", point.x(), point.y());
    app.pointer("pointermove", point.x() + 7., point.y());
    app.pointer("pointerup", point.x() + 7., point.y());
    if (app.hud.lyricsControlsVisible) {
        qCritical() << "Seven-pixel compact lyric drag was treated as a click";
        return false;
    }
    app.hud.draw(frame, width, 103.5);
    if (app.hud.state()["lyricsControlsOpacity"].toDouble() > .01 ||
        hasAction(app.hud.hits, "player:toggle")) {
        qCritical() << "Seven-pixel compact lyric drag left controls visible";
        return false;
    }
    app.pointer("pointerdown", point.x(), point.y());
    app.pointer("pointercancel", point.x(), point.y());
    if (app.hud.lyricsControlsVisible) {
        qCritical() << "Compact lyric pointercancel revealed hidden controls";
        return false;
    }
    app.pointer("pointerdown", point.x(), point.y());
    app.pointer("pointerleave", point.x(), point.y());
    if (app.hud.lyricsControlsVisible) {
        qCritical() << "Compact lyric pointerleave revealed hidden controls";
        return false;
    }
    hideControls(103.8);
    app.hud.wheel(200, 400, -120, 1);
    app.hud.draw(frame, width, 104.1);
    if (!app.hud.lyricsControlsVisible ||
        app.hud.state()["lyricsControlsOpacity"].toDouble() <= 0. ||
        getHit(app.hud.hits, "player:toggle").isEmpty()) {
        qCritical() << "Wheel did not reveal hidden compact lyrics controls";
        return false;
    }
    hideControls(104.2);
    app.hud.action("mobile:lyrics-reveal");
    app.hud.draw(frame, width, 104.4);
    if (!app.hud.lyricsControlsVisible ||
        app.hud.state()["lyricsControlsOpacity"].toDouble() <= 0. ||
        getHit(app.hud.hits, "player:toggle").isEmpty()) {
        qCritical() << "Compact lyrics reveal action did not show controls";
        return false;
    }
    hideControls(104.6);
    app.hud.openModal("player");
    app.hud.draw(frame, width, 105);
    if (app.hud.modal.isEmpty()) {
        qCritical() << "Compact lyric modal fixture did not open";
        return false;
    }
    point = freePoint(app.hud, width);
    if (point.isNull()) {
        return false;
    }
    app.pointer("pointerdown", point.x(), point.y());
    app.pointer("pointerup", point.x(), point.y());
    app.hud.action("mobile:lyrics-reveal");
    if (app.hud.lyricsControlsVisible) {
        qCritical() << "Compact lyric click revealed controls while a modal was open";
        return false;
    }
    return true;
}

bool checkResponsiveHud(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    ResponsiveHudLayout policy;
    for (const double aspect : {.54, .99, 1., 1.01, .999, 1.}) {
        policy.resize(1080 * aspect);
        if (policy.compact() != (aspect < 1)) {
            qCritical() << "Responsive layout must follow width < height" << aspect;
            return false;
        }
    }
    ResponsiveHudLayout onePagePolicy;
    onePagePolicy.resize(393. * 1080. / 852.);
    DiscoverMusicCard::Model onePageModel;
    onePageModel.onePage = true;
    for (const auto &id : {"featured", "daily", "recommended", "artists", "charts"}) {
        DiscoverMusicCard::Section section;
        section.id = id;
        section.featured = QString::fromLatin1(id) == "featured";
        for (int index = 0; index < 8; ++index) {
            DiscoverMusicCard::Entry entry;
            entry.section = id;
            entry.index = index;
            section.entries.append(entry);
        }
        onePageModel.sections.append(section);
    }
    const auto initialCoverEntries = onePagePolicy.discoverVisibleEntries(onePageModel);
    if (initialCoverEntries.isEmpty() || std::any_of(initialCoverEntries.cbegin(), initialCoverEntries.cend(),
                                                     [](const auto &entry) { return entry.first >= 3; })) {
        qCritical() << "Discovery one-page cover prefetch escaped the visible sections";
        return false;
    }

    Host host(root, true);
    std::unique_ptr<MusicLibrary> music(createTestMusicLibrary(&host, hudTestProvider(), content));
    auto discoverItems = music->discover->items;
    auto firstPlaylist = discoverItems.at(0).toObject();
    firstPlaylist["kind"] = "playlist";
    firstPlaylist["artist"] = "暂无创建者";
    discoverItems[0] = firstPlaylist;
    auto secondPlaylist = discoverItems.at(1).toObject();
    secondPlaylist["kind"] = "playlist";
    discoverItems[1] = secondPlaylist;
    music->discover->items = discoverItems;
    HudSceneActions scene;
    scene.mode = [](QString) {};
    scene.pointer = [](QString, double, double, double) {};
    NativeHud hud(&host, &glyphs, music.get(), scene);
    hud.reduced = true;
    const QJsonObject frame{{"mode", "archive"}, {"detail", 1}, {"selected", 0}};
    hud.draw(frame, 1920, 50);
    const auto desktopCommands = hud.commands;
    const auto desktopHits = hud.hits;
    constexpr double width = 393. * 1080 / 852;
    hud.draw(frame, width, 50);
    if (!hud.state()["compactLayout"].toBool() || !hasAction(hud.hits, "open") ||
        hasAction(hud.hits, "column-prev") || hasAction(hud.hits, "column-next") ||
        !hasAction(hud.hits, "player:next")) {
        return false;
    }
    const auto captureRoot = qEnvironmentVariable("RHINE_HUD_CAPTURE_DIR");
    const auto capture = [&](const QString &name) {
        if (captureRoot.isEmpty()) {
            return;
        }
        QDir().mkpath(captureRoot);
        QImage image(393, 852, QImage::Format_ARGB32_Premultiplied);
        image.fill(QColor("#eeece4"));
        QPainter painter(&image);
        painter.scale(852. / 1080, 852. / 1080);
        glyphs.commands(painter, hud.commands, [&host](QString key) { return host.image(key); });
        painter.end();
        image.save(captureRoot + "/" + name + ".png");
    };
    const auto validHits = [&] {
        for (const auto &value : hud.hits) {
            const auto target = value.toObject();
            const QRectF area(target["x"].toDouble(), target["y"].toDouble(), target["width"].toDouble(),
                              target["height"].toDouble());
            if (!QRectF(0, 0, width + .01, 1080.01).contains(area) || area.width() <= 0 ||
                area.height() <= 0 || !target["fixed"].toBool()) {
                return false;
            }
        }
        return true;
    };
    if (!validHits()) {
        return false;
    }
    // 四条槽位不覆盖底栏，选中行始终位于第二条。
    const double listTop = hud.state()["archiveListY"].toDouble();
    const auto selectedHit = getHit(hud.hits, "open");
    const double unit = width / 393.;
    const double playerTop = hud.state()["playerBounds"].toObject()["y"].toDouble();
    if (std::abs(selectedHit["y"].toDouble() - (listTop + 48 * unit)) > .01 ||
        std::abs(listTop - 516 * unit) > .01 ||
        listTop + 4 * 48 * unit > playerTop + .01 ||
        std::abs(playerTop - (1080 - 144 * unit)) > .01) {
        qCritical() << "Archive slots overlap the scene or player";
        return false;
    }
    // iPhone Duo 适配
    constexpr double shortWidth = 669. * 1080 / 951.;
    hud.draw(frame, shortWidth, 50.25);
    const double shortUnit = shortWidth / 393.;
    const double shortListTop = hud.state()["archiveListY"].toDouble();
    const double shortPlayerTop = hud.state()["playerBounds"].toObject()["y"].toDouble();
    const auto shortTab = getHit(hud.hits, "home");
    double shortMaskBottom = 0;
    int shortMaskCount = 0;
    for (const auto &value : hud.commands) {
        const auto command = value.toArray();
        if (command[0] == "vertical-mask" && command[2] == 0 && command[4] == 393) {
            ++shortMaskCount;
            shortMaskBottom = command[3].toDouble() + command[5].toDouble();
        }
    }
    if (std::abs(shortListTop + 4 * 48 * shortUnit - shortPlayerTop) > .01 ||
        std::abs(shortPlayerTop - (1080 - 144 * shortUnit)) > .01 ||
        shortMaskCount != 1 || std::abs(shortMaskBottom * shortUnit - shortPlayerTop) > .01 ||
        std::abs(shortTab["height"].toDouble() - 43 * shortUnit) > .01) {
        qCritical() << "Short portrait archive compressed the player or bottom navigation";
        return false;
    }
    // iPhone Duo 展开后右侧被系统状态栏和标签栏占用，内容列只能使用其左侧。
    constexpr double duoWindowWidth = 466.;
    constexpr double duoWindowHeight = 678.;
    constexpr double duoTrailingPoints = 84.;
    constexpr double duoStageWidth = duoWindowWidth * 1080. / duoWindowHeight;
    constexpr double duoTrailingInset = duoTrailingPoints * 1080. / duoWindowHeight;
    hud.draw(frame, duoStageWidth, 50.25, duoWindowWidth, duoTrailingInset);
    const double duoColumn = duoStageWidth - duoTrailingInset;
    const double duoUnit = duoColumn / 393.;
    const double duoPlayerTop = hud.state()["playerBounds"].toObject()["y"].toDouble();
    if (std::abs(hud.state()["compactUnit"].toDouble() - duoUnit) > .001 ||
        std::abs(duoPlayerTop - (1080 - 144 * duoUnit)) > .01) {
        qCritical() << "Duo layout did not use the column left of the system trailing area";
        return false;
    }
    for (const auto &value : hud.hits) {
        const auto target = value.toObject();
        if (target["x"].toDouble() + target["width"].toDouble() > duoColumn + .01) {
            qCritical() << "Duo control entered the system trailing area" << target;
            return false;
        }
    }
    bool duoMaskReachesEdge = false;
    for (const auto &value : hud.commands) {
        const auto command = value.toArray();
        if (command[0] == "vertical-mask" && command[2] == 0) {
            duoMaskReachesEdge = duoMaskReachesEdge ||
                                 std::abs(command[4].toDouble() * duoUnit - duoStageWidth) < .01;
        }
    }
    if (!duoMaskReachesEdge) {
        qCritical() << "Duo background mask left a seam beside the system trailing area";
        return false;
    }
    // 没有右侧占用时输出必须与原布局逐项一致。
    hud.draw(frame, shortWidth, 50.25, 393., 0.);
    const auto plainCommands = hud.commands;
    const auto plainHits = hud.hits;
    hud.draw(frame, shortWidth, 50.25);
    if (hud.commands != plainCommands || hud.hits != plainHits) {
        qCritical() << "Zero trailing inset changed the compact layout";
        return false;
    }
    hud.draw(frame, width, 50.5);
    capture("archive");
    bool brand = false;
    for (const auto &value : hud.commands) {
        const auto op = value.toArray();
        if (op[0] == "text" && op[1] == music->libraryName()) {
            brand = brand || (op[3] == 76 && op[4] == 23 && op[5] == "bold");
        }
    }
    const auto mini = hud.state()["playerBounds"].toObject();
    if (!brand || std::abs(mini["height"].toDouble() - 144 * width / 393) > 0.01) {
        return false;
    }
    // 底部保留 34 pt 手势区，导航命中不得进入系统的小白条区域。
    for (const auto &value : hud.hits) {
        const auto hit = value.toObject();
        if (hit["y"].toDouble() + hit["height"].toDouble() > (852 - 34) * width / 393 + .01) {
            qCritical() << "Mobile control entered the bottom gesture area" << hit;
            return false;
        }
    }
    for (const auto &route : {"player:toggle", "player:next", "player:detail"}) {
        if (!hasAction(hud.hits, route)) {
            return false;
        }
    }
    for (const auto &route :
         {"player:prev", "player:mode", "player:open", "music:like-current", "player:lyrics"}) {
        if (hasAction(hud.hits, route)) {
            qCritical() << "Mini player retained a full-page control" << route;
            return false;
        }
    }
    for (const auto &value : hud.hits) {
        const auto hit = value.toObject();
        const auto action = hit["action"].toString();
        // 页头操作按钮是固定控件，其余控件必须在 138 pt 以下。
        const bool headerControl = action == "mobile:play-archive" || action == "column-prev" ||
                                   action == "column-next" || action == "archive:overview:open" ||
                                   action == "archive:overview:cancel" || action == "archive:return-playing" ||
                                   action == "music:directory-info";
        if (hit["y"].toDouble() < 138 * width / 393 && !headerControl) {
            qCritical() << "Unexpected control above the mobile header" << action;
            return false;
        }
    }
    for (const auto &value : hud.commands) {
        const auto op = value.toArray();
        if (op[0] == "text" && (op[1].toString().startsWith("FILE NUMBER") || op[1] == "REFERENCE AREA")) {
            return false;
        }
        if (op[0] == "text" && op[1] == "资料库" && op[4] == 13) {
            const auto bounds = glyphs.bounds("资料库", 13, op[5].toString());
            const auto target = getHit(hud.hits, "home");
            const double center = op[2].toDouble() + bounds["x"].toDouble() + bounds["width"].toDouble() / 2;
            if (std::abs(center * width / 393 - target["x"].toDouble() - target["width"].toDouble() / 2) >
                .01) {
                return false;
            }
        }
    }
    hud.draw(frame, 1920, 50);
    if (hud.commands != desktopCommands || hud.hits != desktopHits || hud.state()["compactLayout"].toBool()) {
        qCritical() << "Responsive round trip changed desktop HUD";
        return false;
    }
    music->player.state["playing"] = false;
    hud.draw(frame, width, 50);
    if (getHit(hud.hits, "player:toggle")["label"] != "播放") {
        return false;
    }
    music->player.state["playing"] = true;
    // 主界面 tab 列表：滚动应切换固定槽位上的选中项。
    hud.draw(frame, width, 50);
    const int beforeScroll = hud.state()["archiveIndex"].toInt();
    const auto selectedTitle = music->libraryItems()[beforeScroll].toObject()["title"].toString();
    const auto selectedRowY = [&] {
        for (const auto &value : hud.commands) {
            const auto op = value.toArray();
            if (op[0] == "text" && op[1] == selectedTitle && op[4] == 18) {
                return op[3].toDouble();
            }
        }
        return -1.;
    };
    hud.action("mobile:archive-begin");
    const double originalY = selectedRowY();
    hud.wheel(width / 2, 700, -1, 0, 8);
    hud.draw(frame, width, 50.01);
    if (originalY < 0 || std::abs(selectedRowY() - originalY + 8 / (width / 393)) > .01) {
        qCritical() << "Archive drag rounded away sub-row finger movement";
        return false;
    }
    hud.action("mobile:archive-release");
    hud.draw(frame, width, 50.02);
    hud.draw(frame, width, 50.3);

    hud.wheel(width / 2, 700, -120, 1, 128);
    hud.draw(frame, width, 60);
    if (hud.state()["archiveIndex"].toInt() == beforeScroll) {
        qCritical() << "Mobile archive scroll did not move the fixed slot selection";
        return false;
    }
    // 重绘不能重复发出旧选择；慢速小幅拖动也必须能跨行，并保持栏目不变。
    const int movedIndex = music->libraryIndex();
    const int selectedLane = music->selectedLane;
    for (int repaint = 0; repaint < 6; ++repaint) {
        hud.draw(frame, width, 61 + repaint);
        if (music->libraryIndex() != movedIndex || music->selectedLane != selectedLane) {
            qCritical() << "Archive repaint changed the requested selection";
            return false;
        }
    }
    int requestedPhysical = -1;
    const auto request =
        QObject::connect(music.get(), &MusicLibrary::selectionRequested,
                         [&requestedPhysical](int physical, QJsonObject) { requestedPhysical = physical; });
    music->selectLibraryIndex(beforeScroll);
    QObject::disconnect(request);
    if (requestedPhysical != music->selectedPhysical) {
        qCritical() << "List selection was not committed to the scene";
        return false;
    }
    hud.draw(frame, width, 69);
    for (int drag = 0; drag < 20; ++drag) {
        hud.wheel(width / 2, 700, -1, 0, 4);
        hud.draw(frame, width, 70 + drag);
    }
    if (music->libraryIndex() == beforeScroll || music->selectedLane != selectedLane) {
        qCritical() << "Slow list drag stalled or switched columns";
        return false;
    }
    // 后续检查仍以原选中项为基准，滚动验证后恢复。
    music->selectLibraryIndex(beforeScroll);
    hud.draw(frame, width, 70);
    hud.reduced = false;
    hud.draw(frame, width, 90);
    const double flickDirection = beforeScroll < music->libraryItems().size() / 2 ? 1. : -1.;
    hud.action("mobile:archive-begin");
    hud.dragCompactScroll(flickDirection * 12. * unit, {});
    hud.action("mobile:archive-release");
    if (!hud.flickCompactScroll(flickDirection * 750. * unit, {})) {
        qCritical() << "Portrait archive list did not start coasting after release";
        return false;
    }
    hud.draw(frame, width, 90.08);
    const int coastedIndex = music->libraryIndex();
    hud.draw(frame, width, 90.16);
    if (coastedIndex == beforeScroll || music->libraryIndex() == coastedIndex ||
        music->selectedLane != selectedLane) {
        qCritical() << "Portrait archive list stopped coasting at a selection change";
        return false;
    }
    hud.draw(frame, width, 90.4);
    hud.draw(frame, width, 90.7);
    if (std::abs(getHit(hud.hits, "open")["y"].toDouble() - (listTop + 48. * unit)) > .01) {
        qCritical() << "Portrait archive list did not settle into the fixed slot";
        return false;
    }
    music->selectLibraryIndex(beforeScroll);
    hud.reduced = true;
    hud.draw(frame, width, 91);
    const QStringList discoverSectionIds = {"playlists",  "daily",   "charts", "albums",
                                            "categories", "artists", "history"};
    const auto seedDiscoverSections = [&] {
        music->discover->sections.clear();
        music->discover->sectionOrder = discoverSectionIds;
        for (const auto &id : discoverSectionIds) {
            MusicDiscover::SectionState section;
            const int count = id == "categories" ? 2 : discoverItems.size();
            for (int index = 0; index < count; ++index) {
                section.items.append(discoverItems.at(index));
            }
            section.status = QStringLiteral("已载入 %1 条").arg(section.items.size());
            section.attempted = true;
            section.more = id != "history";
            music->discover->sections.insert(id, section);
        }
    };
    for (const QString &page :
         {QString("search"), QString("settings"), QString("discover"), QString("player")}) {
        hud.openModal(page);
        if (page == "discover") {
            seedDiscoverSections();
        }
        hud.draw(frame, width, 50);
        if (!validHits()) {
            qCritical() << "Out-of-bounds mobile target" << page;
            return false;
        }
        capture(page);
        if (page == "search" || page == "settings" || page == "discover") {
            bool opaquePaper = false;
            for (const auto &value : hud.commands) {
                const auto op = value.toArray();
                if (op[0] == "fill" && op[2] == 0 && op[3] == 0 && op[4] == 393 &&
                    std::abs(op[5].toDouble() - 852) < .01 && op[1].toArray()[3].toDouble() == 1) {
                    opaquePaper = true;
                }
            }
            const auto settingsNav = getHit(hud.hits, "settings");
            if (!opaquePaper || settingsNav["label"] != "设置" || hasAction(hud.hits, "saved")) {
                qCritical() << "Terminal page lost its opaque paper or settings navigation" << page;
                return false;
            }
        }
        if (page == "discover") {
            seedDiscoverSections();
            hud.draw(frame, width, 50.1);
            const auto firstCard = getHit(hud.hits, "discover:item:featured:0");
            const auto nextCard = getHit(hud.hits, "discover:item:featured:1");
            const auto firstPlay = getHit(hud.hits, "mobile:play-discover:featured:0");
            const auto hasText = [&](const QString &value, double minimumX) {
                for (const auto &entry : hud.commands) {
                    const auto command = entry.toArray();
                    if (command.first() == "text" && command.at(1) == value &&
                        (minimumX < 0. || command.at(2).toDouble() >= minimumX)) {
                        return true;
                    }
                }
                return false;
            };
            const double featuredTitleY = [&] {
                for (const auto &entry : hud.commands) {
                    const auto command = entry.toArray();
                    if (command.first() == "text" && command.at(1) == QStringLiteral("精选推荐")) {
                        return command.at(3).toDouble();
                    }
                }
                return -1.;
            }();
            const double dailyTitleY = [&] {
                for (const auto &entry : hud.commands) {
                    const auto command = entry.toArray();
                    if (command.first() == "text" && command.at(1) == QStringLiteral("每日推荐")) {
                        return command.at(3).toDouble();
                    }
                }
                return -1.;
            }();
            bool tabOrCategoryControls = false;
            for (const auto &entry : hud.hits) {
                const auto action = entry.toObject()["action"].toString();
                tabOrCategoryControls =
                    tabOrCategoryControls || action.startsWith("discover:tab:") ||
                    action.startsWith("mobile:discover-step:tabs:") || action == "discover:categories" ||
                    action.startsWith("discover:category-page:") || action == "discover:more";
            }
            for (const auto &entry : hud.state()["discoverSwipeZones"].toArray()) {
                tabOrCategoryControls =
                    tabOrCategoryControls || entry.toObject()["group"].toString() == "tabs";
            }
            const double previewLeft = nextCard["x"].toDouble() / unit;
            const double previewWidth = nextCard["width"].toDouble() / unit;
            const double featuredWidth = firstCard["width"].toDouble() / unit;
            const QString firstTitle = music->discover->items[0].toObject()["title"].toString();
            const QString secondTitle = music->discover->items[1].toObject()["title"].toString();
            const QString secondArtist = music->discover->items[1].toObject()["artist"].toString();
            if (firstCard.isEmpty() || nextCard.isEmpty() || !firstPlay.isEmpty() || featuredTitleY < 0. ||
                dailyTitleY <= featuredTitleY || tabOrCategoryControls || previewWidth <= 0. ||
                previewWidth >= featuredWidth - .5 || firstCard["label"].toString() != "打开 " + firstTitle ||
                hasText("暂无创建者", -1.) || hasText(secondArtist, previewLeft + 10.) ||
                hasText("打开 ↗", -1.) || !hasText("PLAYLIST / 歌单", previewLeft + 10.) ||
                !hasText(secondTitle, previewLeft + 10.)) {
                qCritical() << "Discovery one-page layout lost its section order or card behavior";
                return false;
            }

            hud.action("mobile:discover-scroll:featured:-137.25");
            hud.action("mobile:discover-scroll:daily:-53.4");
            hud.action("mobile:discover-scroll:charts:-83.4");
            hud.draw(frame, width, 50.2);
            const auto draggedOffsets = hud.state()["discoverHorizontalOffsets"].toObject();
            hud.draw(frame, width, 50.3);
            const auto releasedOffsets = hud.state()["discoverHorizontalOffsets"].toObject();
            if (std::abs(draggedOffsets["featured"].toDouble() - 137.25) > .5 ||
                std::abs(draggedOffsets["daily"].toDouble() - 53.4) > .5 ||
                std::abs(draggedOffsets["charts"].toDouble() - 83.4) > .5 ||
                std::abs(releasedOffsets["featured"].toDouble() - draggedOffsets["featured"].toDouble()) >
                    .01 ||
                std::abs(releasedOffsets["daily"].toDouble() - draggedOffsets["daily"].toDouble()) > .01 ||
                std::abs(releasedOffsets["charts"].toDouble() - draggedOffsets["charts"].toDouble()) > .01) {
                qCritical() << "Discovery horizontal rails did not retain free scroll offsets";
                return false;
            }
            hud.action("mobile:discover-scroll:categories:-200");
            hud.draw(frame, width, 50.4);
            if (std::abs(hud.state()["discoverHorizontalOffsets"].toObject()["categories"].toDouble()) >
                .01) {
                qCritical() << "Discovery short category rail scrolled into empty space";
                return false;
            }

            hud.reduced = false;
            hud.draw(frame, width, 50.5);
            const auto firstCardY = [&] {
                return getHit(hud.hits, "discover:item:featured:0")["y"].toDouble();
            };
            const double beforeVerticalFlick = firstCardY();
            if (hud.flickCompactScroll(500. * unit, "categories") ||
                !hud.flickCompactScroll(-500. * unit, "featured")) {
                qCritical() << "Portrait discovery did not distinguish short and scrollable rails";
                return false;
            }
            hud.draw(frame, width, 50.57);
            const auto coastedOffsets = hud.state()["discoverHorizontalOffsets"].toObject();
            if (coastedOffsets["featured"].toDouble() >= releasedOffsets["featured"].toDouble() ||
                coastedOffsets["daily"] != releasedOffsets["daily"] || firstCardY() != beforeVerticalFlick ||
                !hud.stopCompactFlick()) {
                qCritical() << "Portrait discovery rail inertia affected another scroll target";
                return false;
            }
            hud.dragCompactScroll(20. * unit, {});
            hud.draw(frame, width, 50.6);
            const double afterDrag = firstCardY();
            if (afterDrag >= beforeVerticalFlick || !hud.flickCompactScroll(500. * unit, {})) {
                qCritical() << "Portrait discovery vertical drag did not start inertia";
                return false;
            }
            hud.draw(frame, width, 50.67);
            if (firstCardY() >= afterDrag ||
                hud.state()["discoverHorizontalOffsets"].toObject() != coastedOffsets) {
                qCritical() << "Portrait discovery vertical inertia changed the rail offsets";
                return false;
            }
            hud.reduced = true;
            hud.draw(frame, width, 50.7);
            if (hud.stopCompactFlick() || hud.flickCompactScroll(500. * unit, {})) {
                qCritical() << "Portrait discovery inertia ignored reduced motion";
                return false;
            }

            const QStringList expectedSections = {"featured", "daily",  "recommended", "artists",
                                                  "charts",   "albums", "categories",  "history"};
            QStringList seenSections;
            QJsonObject firstChart;
            QJsonObject secondChart;
            const auto collectSections = [&] {
                for (const auto &entry : hud.hits) {
                    const auto hit = entry.toObject();
                    const auto action = hit["action"].toString();
                    tabOrCategoryControls =
                        tabOrCategoryControls || action.startsWith("discover:tab:") ||
                        action.startsWith("mobile:discover-step:tabs:") || action == "discover:categories" ||
                        action.startsWith("discover:category-page:") || action == "discover:more";
                    if (!action.startsWith("discover:item:")) {
                        continue;
                    }
                    const auto parts = action.split(':');
                    const auto section = parts.value(2);
                    if (!seenSections.contains(section)) {
                        seenSections.append(section);
                    }
                    if (action == "discover:item:charts:0") {
                        firstChart = hit;
                    } else if (action == "discover:item:charts:1") {
                        secondChart = hit;
                    }
                }
            };
            for (int step = 0; step < 14 && !seenSections.contains("history"); ++step) {
                hud.draw(frame, width, 51 + step * .1);
                collectSections();
                hud.wheel(width / 2, 400, 0, 0, 220.);
            }
            if (!seenSections.contains("history")) {
                hud.wheel(width / 2, 400, 0, 0, 10000.);
                hud.draw(frame, width, 52.5);
                collectSections();
            }
            if (seenSections != expectedSections || firstChart.isEmpty() || secondChart.isEmpty() ||
                std::abs(firstChart["y"].toDouble() - secondChart["y"].toDouble()) > .01 ||
                firstChart["x"].toDouble() >= secondChart["x"].toDouble() || tabOrCategoryControls) {
                qCritical() << "Discovery single page missed a section or rendered charts vertically"
                            << seenSections;
                return false;
            }
            for (const auto &section : {QStringLiteral("history"), QStringLiteral("artists")}) {
                hud.action("mobile:" + section);
                seedDiscoverSections();
                hud.draw(frame, width, 52 + (section == "history" ? 0.1 : 0.2));
                if (!hasAction(hud.hits, "discover:item:" + section + ":0")) {
                    qCritical() << "Discovery entry did not focus its target section" << section;
                    return false;
                }
            }
            music->discover->sections.clear();
            hud.draw(frame, 1920, 53);
            hud.draw(frame, width, 53.1);
            if (music->discover->sections.isEmpty()) {
                qCritical() << "Discovery orientation switch did not load the compact sections";
                return false;
            }
            hud.wheel(width / 2, 400, 0, 0, -10000.);
            hud.draw(frame, width, 51.5);
            capture("discover-horizontal");
        }
        if (page == "search" &&
            (!hud.state()["compactInputVisible"].toBool() || hud.state()["inputWidth"].toDouble() <= 0)) {
            return false;
        }
        if (page == "player") {
            if (!hasAction(hud.hits, "mobile:queue-modes")) {
                return false;
            }
            hud.action("mobile:queue-modes");
            hud.draw(frame, width, 50);
            for (const QString &mode : {QString("off"), QString("all"), QString("one"), QString("shuffle")}) {
                if (!hasAction(hud.hits, "player:mode:" + mode)) {
                    return false;
                }
            }
            if (!hasAction(hud.hits, "player:clear") || !hasAction(hud.hits, "player:queue:0") ||
                !hasAction(hud.hits, "player:remove:1") || hasAction(hud.hits, "player:remove:0")) {
                return false;
            }
            const auto queueState = hud.state();
            if (!queueState["seek"].isNull() || !queueState["playerBounds"].isNull() ||
                hasAction(hud.hits, "player:prev") || hasAction(hud.hits, "player:toggle") ||
                hasAction(hud.hits, "player:next")) {
                return false;
            }
            const auto before = hud.commands;
            hud.wheel(width / 2, 1040, -120);
            hud.draw(frame, width, 50);
            if (hud.commands != before) {
                return false;
            }
            hud.wheel(width / 2, 650, -120, 1, 128);
            hud.draw(frame, width, 50);
            if (hud.commands == before || !validHits()) {
                return false;
            }
        }
        hud.closeModal();
        hud.draw(frame, 1920, 100);
    }
    hud.draw({{"mode", "detail"}, {"detail", 1}}, width, 100);
    capture("song");
    const auto queueSong = getHit(hud.hits, "player:open");
    hud.action("mobile:song-options");
    hud.draw({{"mode", "detail"}, {"detail", 1}}, width, 100);
    const auto enqueue = getHit(hud.hits, "music:enqueue");
    if (enqueue.isEmpty() || !hasAction(hud.hits, "viewer")) {
        qCritical() << "Compact song options lost the cover viewer entry";
        return false;
    }
    hud.action("viewer");
    hud.draw({{"mode", "detail"}, {"detail", 1}}, width, 100);
    if (hasAction(hud.hits, "music:enqueue") || hasAction(hud.hits, "viewer")) {
        qCritical() << "Opening the cover viewer left the compact options sheet open";
        return false;
    }
    hud.action("mobile:song-options");
    hud.draw({{"mode", "detail"}, {"detail", 1}}, width, 100);
    const auto queueItems = music->player.queue.items();
    const int queueIndex = music->player.queue.index();
    hud.action(enqueue["action"].toString());
    hud.draw({{"mode", "detail"}, {"detail", 1}}, width, 100);
    if (!hasHudText(hud, "已加入播放队列") || getHit(hud.hits, "player:open") != queueSong ||
        hasAction(hud.hits, "music:enqueue")) {
        qCritical() << "Compact song options did not confirm the queue action at the unchanged queue entry";
        return false;
    }
    capture("queue-feedback-mobile");
    music->player.queue.replace(queueItems);
    music->player.queue.select(queueIndex);
    const auto modeSong = getHit(hud.hits, "player:mode");
    const auto lyricsSong = getHit(hud.hits, "player:lyrics");
    const auto prevSong = getHit(hud.hits, "player:prev");
    const auto toggleSong = getHit(hud.hits, "player:toggle");
    const auto nextSong = getHit(hud.hits, "player:next");
    if (!validHits()) {
        return false;
    }
    for (const auto &route : {"player:prev", "player:toggle", "player:next", "player:mode", "player:open",
                              "player:lyrics", "music:like"}) {
        if (!hasAction(hud.hits, route)) {
            qCritical() << "Full player dropped a control" << route;
            return false;
        }
    }
    if (hud.state()["commentsAvailable"].toBool() && !hasAction(hud.hits, "music:comments")) {
        qCritical() << "Available comments entry was not exposed in the bottom function row";
        return false;
    }
    if (hasAction(hud.hits, "home") || hud.state()["seek"].toObject().isEmpty()) {
        return false;
    }
    if (!hud.state()["volume"].isNull()) {
        qCritical() << "Song HUD retained the removed volume slider";
        return false;
    }
    for (const auto &value : hud.commands) {
        const auto op = value.toArray();
        if (op[0] == "image") {
            return false;
        }
        if (op[0] == "fill" && op[3].toDouble() < 491.99 && op[5].toDouble() > 50) {
            qCritical() << "Full player obscured the live scene";
            return false;
        }
    }
    const auto originalPlaying = music->player.current;
    music->player.current = song(20);
    hud.draw({{"mode", "detail"}, {"detail", 1}}, width, 100);
    if (!hasAction(hud.hits, "music:play") || !hud.state()["seek"].isNull()) {
        return false;
    }
    music->player.current = originalPlaying;
    music->player.lyrics.applyPlaybackSnapshot(
        {{"document", QJsonObject{{"lines", QJsonArray{QJsonObject{{"text", "第一句测试歌词"},
                                                                   {"translation", "第一句译文"},
                                                                   {"startMs", 0}},
                                                       QJsonObject{{"text", "第二句测试歌词"},
                                                                   {"translation", "第二句译文"},
                                                                   {"startMs", 5000}}}}}},
         {"index", 0},
         {"status", "ready"}});
    hud.action("player:lyrics");
    hud.draw({{"mode", "detail"}, {"detail", 1}}, width, 100);
    capture("lyrics");
    bool opaqueLyricsBackground = false;
    for (const auto &value : hud.commands) {
        const auto op = value.toArray();
        if (op[0] == "fill" && op[2] == 0 && op[3] == 0 && op[4] == 393 &&
            std::abs(op[5].toDouble() - 852) < .01 && op[1].toArray()[3] == 1) {
            opaqueLyricsBackground = true;
        }
    }
    for (const auto &value : hud.hits) {
        if (value.toObject()["y"].toDouble() < 60 * width / 393 - .01) {
            qCritical() << "Lyrics control entered the Dynamic Island area";
            return false;
        }
    }
    const auto lyricsBack = getHit(hud.hits, "player:lyrics-close");
    if (opaqueLyricsBackground || lyricsBack.isEmpty() || hasAction(hud.hits, "back") ||
        !hasAction(hud.hits, "mobile:song-options") || hud.state()["playerBounds"].isNull() ||
        hud.state()["playerModeProgress"].toDouble() < .99 || !validHits()) {
        return false;
    }
    if (hud.state()["lyricsControlsTop"].toDouble() <= 0) {
        qCritical() << "Lyrics controls top was not published for the backdrop";
        return false;
    }
    bool firstLyricVisible = false;
    for (const auto &value : hud.commands) {
        const auto op = value.toArray();
        if (op[0] == "text" && op[1].toString() == "第一句测试歌词") {
            firstLyricVisible = true;
        }
    }
    if (!firstLyricVisible) {
        qCritical() << "Lyrics content missing after entering the shared player page";
        return false;
    }
    const auto sameHit = [](const QJsonObject &left, const QJsonObject &right) {
        return left["x"] == right["x"] && left["y"] == right["y"] && left["width"] == right["width"] &&
               left["height"] == right["height"];
    };
    if (!sameHit(prevSong, getHit(hud.hits, "player:prev")) ||
        !sameHit(toggleSong, getHit(hud.hits, "player:toggle")) ||
        !sameHit(nextSong, getHit(hud.hits, "player:next")) ||
        !sameHit(modeSong, getHit(hud.hits, "player:mode")) ||
        !sameHit(queueSong, getHit(hud.hits, "player:open")) ||
        !sameHit(lyricsSong, getHit(hud.hits, "player:lyrics"))) {
        qCritical() << "Shared player controls moved when entering lyrics";
        return false;
    }
    const auto lyricCommand = [&](const char *operation, const QString &line) {
        for (const auto &value : hud.commands) {
            const auto command = value.toArray();
            if (command[0] == QLatin1String(operation) && command[1] == line) {
                return command;
            }
        }
        return QJsonArray();
    };
    const auto followingLine = lyricCommand("blur-text", "第二句测试歌词");
    if (followingLine.isEmpty() || lyricCommand("blur-text", "第二句译文").isEmpty() ||
        hasAction(hud.hits, "player:lyrics-follow")) {
        qCritical() << "Compact lyrics did not blur upcoming lines while following";
        return false;
    }
    const auto lyricViewportTop = hud.state()["lyricsContentTop"].toDouble();
    hud.wheel(200, lyricViewportTop + 32 * unit, -120, 1);
    hud.draw({{"mode", "detail"}, {"detail", 1}}, width, 100.1);
    const auto browsingLine = lyricCommand("text", "第二句测试歌词");
    if (browsingLine.isEmpty() || lyricCommand("text", "第二句译文").isEmpty() ||
        browsingLine[7].toArray()[3].toDouble() <= followingLine[7].toArray()[3].toDouble() ||
        !hasAction(hud.hits, "player:lyric-line:1") || hasAction(hud.hits, "player:lyrics-follow")) {
        qCritical() << "Compact lyrics browsing should show legible, seekable lines without a follow button";
        return false;
    }
    hud.lyricsControlsVisible = false;
    hud.m_lyricsControlsMotion.set(false, 100.2, true);
    hud.draw({{"mode", "detail"}, {"detail", 1}}, width, 100.2);
    if (hud.state()["lyricsControlsOpacity"].toDouble() > .01 ||
        hasAction(hud.hits, "player:lyrics-follow") || !validHits()) {
        qCritical() << "Compact lyrics with controls hidden should not show a follow button";
        return false;
    }
    music->player.lyrics.index = 1;
    hud.draw({{"mode", "detail"}, {"detail", 1}}, width, 100.3);
    music->player.lyrics.index = 0;
    hud.draw({{"mode", "detail"}, {"detail", 1}}, width, 100.4);
    music->player.lyrics.index = 1;
    hud.draw({{"mode", "detail"}, {"detail", 1}}, width, 100.5);
    bool lastLineAtTop = false;
    const double lyricsTop = hud.state()["lyricsContentTop"].toDouble() * 393. / width;
    for (const auto &value : hud.commands) {
        const auto op = value.toArray();
        if (op[0] == "text" && op[1].toString() == "第二句测试歌词" &&
            std::abs(op[3].toDouble() - (lyricsTop + 32.)) < .5) {
            lastLineAtTop = true;
        }
    }
    if (!lastLineAtTop) {
        qCritical() << "Last active lyric did not stay near the lyric viewport top";
        return false;
    }
    hud.wheel(200, 400, -120, 1);
    hud.draw({{"mode", "detail"}, {"detail", 1}}, width, 102);
    if (!hasAction(hud.hits, "player:toggle") || !validHits()) {
        return false;
    }
    hud.action(lyricsBack["action"].toString());
    if (hud.lyricsMode || hud.frame.value("mode").toString() != "detail") {
        qCritical() << "Lyrics header back did not return to the current player page";
        return false;
    }
    for (const QString &kind : {QString("album"), QString("playlist"), QString("artist")}) {
        music->current =
            MusicData::item(kind, "42", kind == "artist" ? "塞壬唱片-MSR" : "音乐档案", "塞壬唱片-MSR");
        music->tracks = music->player.queue.items();
        hud.draw({{"mode", "detail"}, {"detail", 1}}, width, 100);
        capture(kind);
        if (!validHits()) {
            return false;
        }
        hud.wheel(width / 2, 700, -120, 1, 10000);
        hud.draw({{"mode", "detail"}, {"detail", 1}}, width, 101);
        if (!hasAction(hud.hits, "music:track:19")) {
            qCritical() << "Mobile collection lost tracks beyond the desktop viewport" << kind;
            return false;
        }
    }
    music->current = song(1);
    hud.openModal("saved");
    hud.draw(frame, width, 100);
    capture("mine");
    if (!hasAction(hud.hits, "music:collection:1")) {
        return false;
    }
    hud.action("music:collection:1");
    hud.draw(frame, width, 100);
    capture("liked");
    if (!hasAction(hud.hits, "mobile:play-liked")) {
        return false;
    }
    hud.action("mobile:mine");
    hud.draw(frame, width, 100);
    if (!hasAction(hud.hits, "music:collection:1")) {
        return false;
    }
    hud.openModal("player");
    music->player.current = music->player.queue.items().last().toObject();
    hud.draw(frame, width, 100);
    // 换页后当前尾曲也能作为第一条可见行，移除动作与播放动作保持分离。
    hud.closeModal();
    hud.draw(frame, width, 200);
    hud.openModal("player");
    hud.draw(frame, width, 200);
    if (!hasAction(hud.hits, "player:queue:19") || hasAction(hud.hits, "player:remove:19")) {
        return false;
    }
    hud.modal.clear();
    hud.draw({{"mode", "detail"}, {"viewer", true}, {"detail", 1}}, width, 200);
    if (!hasAction(hud.hits, "viewer:close") || !hasAction(hud.hits, "viewer:reset") || !validHits()) {
        return false;
    }
    hud.draw({{"mode", "boot"}}, width, 200);
    if (!hud.state()["playerBounds"].isNull()) {
        return false;
    }
    // 竖屏播放队列切歌只同步唱片选择，不强制进入详情；显式打开仍保留详情路由。
    music->frame = frame;
    hud.draw(frame, width, 210);
    QString requestedMode;
    const auto modeConnection =
        QObject::connect(music.get(), &MusicLibrary::modeRequested,
                         [&requestedMode](const QString &mode) { requestedMode = mode; });
    const auto nextTrack = music->player.queue.items().first().toObject();
    music->current = song(999);
    music->player.trackSelected(nextTrack, {});
    QObject::disconnect(modeConnection);
    if (music->current["id"] != nextTrack["id"] || requestedMode == "detail" ||
        music->frame["mode"] != "archive") {
        qCritical() << "Portrait track change unexpectedly opened song details";
        return false;
    }
    // 同一目录跨过八张唱片的物理列边界，页头仍须保持目录所属栏目。
    const int originLane = music->directory->parentLane;
    music->selectDirectory(9, "archive");
    hud.draw(frame, width, 220);
    bool sourceRetained = false;
    for (const auto &value : hud.commands) {
        const auto op = value.toArray();
        if (op[0] == "text" && op[3] == 76 && op[5] == "demibold") {
            sourceRetained = op[1] == music->columns.value(originLane);
        }
    }
    if (!sourceRetained || music->libraryIndex() != 9) {
        qCritical() << "Directory physical lane changed the active source tab";
        return false;
    }
    // 音乐来源属于设置，插件管理使用原有独立面板。
    hud.openModal("settings");
    hud.action("settings:category:sources");
    hud.draw(frame, width, 50);
    if (!validHits() || !hasAction(hud.hits, "provider:" + hudTestProvider()) ||
        !hasAction(hud.hits, "settings:index")) {
        qCritical() << "Portrait music sources lost provider cards or back";
        return false;
    }
    capture("provider");
    hud.openModal("plugins");
    hud.draw(frame, width, 50);
    if (!validHits()) {
        qCritical() << "Out-of-bounds mobile plugin target";
        return false;
    }
    capture("plugins");
    if (!hasAction(hud.hits, "plugin:refresh") || !hasAction(hud.hits, "close-modal")) {
        qCritical() << "Portrait plugin page lost refresh or back";
        return false;
    }
    qInfo()
        << "Responsive HUD design anchors, desktop round trip, mobile input, cards, queue and scroll passed";
    return true;
}
}

/** 验证普通切页保留内容与命中区，评论页拖动保留固定纸色底并按阈值关闭。 */
static bool checkResponsiveTransitions() {
    ResponsiveHudTransition transition;
    // 显式追加命令，避免单个嵌套数组的构造重载歧义。
    QJsonArray commands;
    commands.append(QJsonArray{"text", "archive"});
    QJsonArray hits{QJsonObject{{"action", "open"}}};
    transition.apply(commands, hits, "archive", 10, 1080, false);
    commands = {};
    commands.append(QJsonArray{"text", "detail"});
    const auto expectedCommands = commands;
    const auto expectedHits = hits;
    transition.apply(commands, hits, "detail", 11, 1080, false);
    if (commands != expectedCommands || hits != expectedHits) {
        qCritical() << "Tab switch lost its content or actions";
        return false;
    }
    commands = {};
    commands.append(QJsonArray{"text", "comments"});
    const QJsonArray background{"fill", "paper", 0, 0, 1080, 1080};
    transition.apply(commands, hits, "comments", 12, 1080, false, ResponsiveHudTransition::ScenePage::Other,
                     0, background);
    bool oldDetailVisible = false;
    bool newCommentsVisible = false;
    for (const auto &value : commands) {
        const auto op = value.toArray();
        if (op[0] != "text") {
            continue;
        }
        oldDetailVisible |= op[1].toString() == "detail";
        newCommentsVisible |= op[1].toString() == "comments";
    }
    if (oldDetailVisible || !newCommentsVisible || commands.first().toArray() != background) {
        qCritical() << "Opening comments lost its page content or fixed paper background";
        return false;
    }
    transition.drag(40);
    if (transition.release()) {
        qCritical() << "Short comments drag unexpectedly dismissed the page";
        return false;
    }
    transition.drag(120);
    if (!transition.release()) {
        qCritical() << "Long comments drag did not request dismissal";
        return false;
    }

    ResponsiveHudTransition glassTransition;
    const QJsonArray detail{QJsonArray{"text", "detail"}, QJsonArray{"restore"}};
    const QJsonArray comments{QJsonArray{"text", "comments"}, QJsonArray{"restore"}};
    const QJsonArray controls{QJsonArray{"text", "controls"}, QJsonArray{"restore"}};
    const HudGlassSurface mini{.bounds = {80., 940., 780., 90.}, .commands = controls};
    const HudGlassSurface tabs{.tabBar = HudGlassTabBar{.selectedIndex = 0}};
    QVector<HudGlassSurface> surfaces;
    using ScenePage = ResponsiveHudTransition::ScenePage;
    commands = detail;
    glassTransition.apply(commands, hits, "detail", 0., 1080., false, ScenePage::Song, 1., {}, &surfaces);
    commands = comments;
    surfaces = {mini, tabs};
    glassTransition.apply(commands, hits, "comments", 1., 1080., false, ScenePage::Other, 1., background,
                          &surfaces);
    if (hudTextOpacity(commands, "comments") != 0. || surfaces.front().opacity != 0. ||
        surfaces.front().offsetY != 0. || surfaces.back().acceptsInput) {
        return false;
    }
    commands = comments;
    surfaces = {mini, tabs};
    glassTransition.apply(commands, hits, "comments", 1.23, 1080., false, ScenePage::Other, 1., background,
                          &surfaces);
    const double entering = hudTextOpacity(commands, "comments");
    if (entering <= 0. || entering >= 1. || surfaces.front().opacity != entering ||
        surfaces.back().opacity != entering || surfaces.back().departing || surfaces.front().commands != controls ||
        surfaces.front().bounds != mini.bounds) {
        return false;
    }
    commands = detail;
    surfaces.clear();
    glassTransition.apply(commands, hits, "detail", 2., 1080., false, ScenePage::Song, 1., background,
                          &surfaces);
    if (surfaces.size() != 2 || !surfaces.back().departing || !surfaces.back().tabBar->presented) {
        return false;
    }
    commands = detail;
    surfaces.clear();
    glassTransition.apply(commands, hits, "detail", 2.23, 1080., false, ScenePage::Song, 1., background,
                          &surfaces);
    const double leaving = hudTextOpacity(commands, "comments");
    if (leaving <= 0. || leaving >= 1. || surfaces.size() != 2 || surfaces.front().opacity != leaving ||
        surfaces.back().opacity != leaving || surfaces.front().offsetY != 0. || surfaces.back().acceptsInput ||
        !surfaces.back().tabBar->presented || !surfaces.back().departing) {
        return false;
    }
    commands = detail;
    surfaces.clear();
    glassTransition.apply(commands, hits, "detail", 2.5, 1080., false, ScenePage::Song, 1., background,
                          &surfaces);
    if (!surfaces.isEmpty() || hasHudText(commands, "comments")) {
        return false;
    }
    return true;
}

namespace {
/** 评论页只读模型：验证两端入口、排序、展开、楼层与续载命中，不访问网络。 */
bool checkSongComments(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    const auto provider = CommentsController::commentsProvider("siren");
    if (provider.isEmpty()) {
        return true;
    }
    Host host(root, true);
    std::unique_ptr<MusicLibrary> music(createTestMusicLibrary(&host, provider, content));
    auto track = music->current;
    track["provider"] = provider;
    track["id"] = "186016";
    track["kind"] = "song";
    track["title"] = "晴天";
    track["artist"] = "周杰伦";
    music->current = track;
    music->provider = provider;
    music->api.provider = provider;
    HudSceneActions scene;
    scene.mode = [](QString) {};
    scene.pointer = [](QString, double, double, double) {};
    NativeHud hud(&host, &glyphs, music.get(), scene);
    hud.reduced = true;
    const QJsonObject frame{{"mode", "detail"}, {"detail", 1}, {"selected", 0}};
    hud.draw(frame, 1920, 49);
    const bool commentsEntry = hasAction(hud.hits, "tab:comments");
    hud.action("tab:comments");
    auto &comments = music->comments;
    comments.status = "ready";
    comments.sort = "hot";
    comments.total = 42;
    comments.hasMore = true;
    comments.sourceLabel = "生魂灵 / 塞壬唱片-MSR";
    const auto comment = [](QString id, QString nickname, QString text, int likes, int replyCount,
                            QJsonArray inlineReplies = QJsonArray{}) {
        return QJsonObject{{"id", id},
                           {"content", text},
                           {"nickname", nickname},
                           {"avatarUrl", ""},
                           {"time", double(QDateTime::currentMSecsSinceEpoch() - 2 * 86400000)},
                           {"likedCount", likes},
                           {"replyCount", replyCount},
                           {"expanded", false},
                           {"replies", QJsonArray{}},
                           {"repliesExpanded", false},
                           {"repliesHasMore", false},
                           {"repliesLoading", false},
                           {"repliesTime", ""},
                           {"inlineReplies", inlineReplies}};
    };
    QString longText;
    for (int index = 0; index < 18; ++index) {
        longText += QStringLiteral("这是一段用于验证换行与展开的评论内容。");
    }
    const QJsonArray inlineReply{QJsonObject{{"id", "r1"},
                                             {"nickname", "远航"},
                                             {"content", "像是把夜空慢慢点亮。"},
                                             {"time", 0.0}}};
    comments.items = {comment("1", "青空来信", longText, 128, 0),
                      comment("2", "夜航记录", "喜欢层层铺开的弦乐，也喜欢最后留下的那一点点余韵。", 76,
                              3, inlineReply),
                      comment("3", "四月的声音", "把这一首放进了夜晚的播放列表。", 23, 0),
                      comment("4", "远方", "第二段评论。", 8, 0),
                      comment("5", "信号", "第三段评论。", 5, 0),
                      comment("6", "档案", "第四段评论。", 2, 0)};
    hud.draw(frame, 1920, 50);
    bool ok = true;
    const auto require = [&](bool passed, const char *name) {
        if (!passed) {
            qCritical() << "Song comments check failed:" << name;
            ok = false;
        }
    };
    require(commentsEntry, "desktop comments entry");
    require(hud.commentsMode, "desktop mode");
    require(hasAction(hud.hits, "comments:close") == !PlatformFeatures::PagedSongDetail,
            "close hit");
    require(hasAction(hud.hits, "comments:sort:new"), "sort hit");
    require(hasAction(hud.hits, "comments:expand:1"), "expand hit");
    require(hasAction(hud.hits, "comments:replies:2"), "replies hit");
    if constexpr (PlatformFeatures::PagedSongDetail) {
        require(!hasAction(hud.hits, "comments:load-more"), "offscreen load more hit");
    } else {
        require(hasAction(hud.hits, "comments:load-more"), "more hit");
    }
    // 滚动只改变视口位置，不能反过来缩短内容总高度，否则续载时会反复夹回。
    const auto stableContentHeight = hud.commentsContentBottom;
    hud.wheel(1400, 500, 0, 2);
    hud.draw(frame, 1920, 51);
    require(hud.commentsScroll > 0 && hud.commentsContentBottom + 1 >= stableContentHeight,
            "stable scroll range");
    if constexpr (PlatformFeatures::PagedSongDetail) {
        hud.commentsScroll = hud.commentsContentBottom - NativeHud::CommentsListBottom;
        hud.draw(frame, 1920, 51.5);
        require(hasAction(hud.hits, "comments:load-more"), "desktop more hit");
    }
    hud.commentsScroll = 0;
    hud.draw(frame, 1920, 52);
    const auto captureRoot = qEnvironmentVariable("RHINE_HUD_CAPTURE_DIR");
    const auto capture = [&](const QString &name, int width, int height, double scale) {
        if (captureRoot.isEmpty()) {
            return;
        }
        QDir().mkpath(captureRoot);
        QImage image(width, height, QImage::Format_ARGB32_Premultiplied);
        image.fill(QColor("#eeece4"));
        QPainter painter(&image);
        if (scale != 1.) {
            painter.scale(scale, scale);
        }
        glyphs.commands(painter, hud.commands, [&host](QString key) { return host.image(key); });
        painter.end();
        image.save(captureRoot + "/" + name + ".png");
    };
    capture("comments-desktop", 1920, 1080, 1.);
    hud.draw(frame, 393. * 1080 / 852, 60);
    require(hud.state()["compactLayout"].toBool(), "mobile layout");
    require(hasAction(hud.hits, "music:comments-close"), "mobile close hit");
    require(hasAction(hud.hits, "comments:sort:new"), "mobile sort hit");
    require(hasAction(hud.hits, "comments:expand:1"), "mobile expand hit");
    require(hasAction(hud.hits, "comments:replies:2"), "mobile replies hit");
    capture("comments-mobile", 393, 852, 852. / 1080.);
    // 续载入口在评论列表末尾，滚到底后才会进入可点击视口。
    hud.wheel(196, 300, 0, std::nullopt, 4000.);
    hud.draw(frame, 393. * 1080 / 852, 61);
    require(hasAction(hud.hits, "comments:load-more"), "mobile more hit");
    capture("comments-mobile-bottom", 393, 852, 852. / 1080.);
    return ok;
}
}

namespace {
/** 固定回包覆盖塞壬匹配、热门/最新分页、楼层展开与去重，不访问网络。 */
bool checkCommentsController(const QString &root) {
    const auto provider = CommentsController::commentsProvider("siren");
    if (provider.isEmpty()) {
        return true;
    }
    Host host(root, true);
    host.interval = 1;
    int pages = 0;
    int floors = 0;
    int sortSeen = 0;
    QString idSeen;
    QString cursorSeen;
    const auto songCandidate = [](QString id, QString artist, QString album, int duration) {
        return QJsonObject{{"id", id},
                           {"title", "生魂灵"},
                           {"artist", artist},
                           {"artists", QJsonArray{QJsonObject{{"id", "1"}, {"name", artist}}}},
                           {"album", album},
                           {"duration", duration}};
    };
    const QJsonArray candidates{songCandidate("3457361994", "小心绪", "生魂灵", 162377),
                                songCandidate("3456704425", "塞壬唱片-MSR/Alec Justice", "时间啊，向前！OST",
                                              110561)};
    const auto comment = [](QString id, QString text) {
        return QJsonObject{{"id", id},
                           {"content", text},
                           {"nickname", "用户甲"},
                           {"time", 1700000000000.0},
                           {"likedCount", 7},
                           {"replyCount", 2},
                           {"inlineReplies", QJsonArray{}}};
    };
    host.fixture = [&](QString route, QJsonObject parameters) {
        const auto args = parameters["args"].toArray();
        if (route == "/native/" + provider + "/search") {
            return QJsonObject{
                {"body", QJsonObject{{"code", 200}, {"value", QJsonObject{{"items", candidates}}}}}};
        }
        if (route == "/native/" + provider + "/comments") {
            ++pages;
            idSeen = args.at(1).toString();
            sortSeen = args.at(2).toString() == "new" ? 3 : 2;
            cursorSeen = args.at(4).toString();
            const auto pageNo = args.at(3).toInt() + 1;
            const QJsonArray comments{pageNo == 1 ? comment("111", "第一页评论")
                                                  : comment("222", "第二页评论")};
            return QJsonObject{
                {"body", QJsonObject{{"code", 200},
                                     {"value", QJsonObject{{"comments", comments},
                                                           {"totalCount", 42},
                                                           {"hasMore", pageNo == 1},
                                                           {"cursor", "1700000000000"}}}}}};
        }
        if (route == "/native/" + provider + "/commentReplies") {
            ++floors;
            const QJsonArray replies{
                QJsonObject{{"id", "901"},
                            {"content", "楼层回复"},
                            {"nickname", "用户乙"},
                            {"time", 1700000000000.0},
                            {"replyTo", "用户甲"}}};
            return QJsonObject{
                {"body", QJsonObject{{"code", 200},
                                     {"value", QJsonObject{{"comments", replies},
                                                           {"hasMore", false},
                                                           {"time", "1700000000000"}}}}}};
        }
        return QJsonObject{{"body", QJsonObject{{"code", 200}}}};
    };
    CommentsController comments(&host);
    const auto wait = [](auto predicate) {
        QElapsedTimer elapsed;
        elapsed.start();
        while (!predicate() && elapsed.elapsed() < 6000) {
            QCoreApplication::processEvents();
            QThread::msleep(1);
        }
        return predicate();
    };
    const QJsonObject track{{"provider", "siren"},
                            {"kind", "song"},
                            {"id", "125025"},
                            {"title", "生魂灵"},
                            {"artist", "塞壬唱片-MSR"},
                            {"album", "时间啊，向前！"},
                            {"duration", 0}};
    comments.load(track);
    if (!wait([&] { return comments.status != "loading"; }) || comments.status != "ready" ||
        idSeen != "3456704425" || sortSeen != 2 || comments.items.size() != 1 || comments.total != 42 ||
        !comments.hasMore || !comments.sourceLabel.contains(QStringLiteral("塞壬"))) {
        qCritical() << "Comment controller failed siren matching or first page";
        return false;
    }
    comments.loadMore();
    if (!wait([&] { return comments.items.size() == 2; }) || comments.hasMore || comments.items.size() != 2) {
        qCritical() << "Comment controller failed hot pagination";
        return false;
    }
    comments.setSort("new");
    if (!wait([&] { return comments.status == "ready" && comments.items.size() == 1; }) || sortSeen != 3 ||
        comments.items.size() != 1) {
        qCritical() << "Comment controller failed newest sort";
        return false;
    }
    comments.loadMore();
    if (!wait([&] { return comments.items.size() == 2; }) || cursorSeen != "1700000000000") {
        qCritical() << "Comment controller failed cursor pagination";
        return false;
    }
    comments.toggleReplies("111");
    if (!wait([&] { return comments.items.at(0)["repliesExpanded"].toBool(); }) ||
        comments.items.at(0)["replies"].toArray().size() != 1 ||
        comments.items.at(0)["replies"].toArray().at(0).toObject()["replyTo"].toString() != "用户甲" ||
        floors != 1) {
        qCritical() << "Comment controller failed floor replies";
        return false;
    }
    comments.toggleReplies("111");
    comments.toggleReplies("111");
    if (comments.items.at(0)["replies"].toArray().size() != 1 || floors != 1 ||
        !comments.items.at(0)["repliesExpanded"].toBool()) {
        qCritical() << "Comment controller refetched an already loaded floor";
        return false;
    }
    comments.clear();
    return comments.status == "idle" && comments.items.isEmpty();
}

/** 桌面常驻列、发现和检索各自使用独立的浏览及播放上下文。 */
bool checkSearchStatusIsolation(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    MusicLibrary music(&host, content);
    music.provider = QStringLiteral("search-fixture");
    music.api.provider = music.provider;
    const auto accountNotice = QStringLiteral("账号验证暂不可用，已保留本机登录记录");
    const auto resultNotice = QStringLiteral("检索夹具结果");
    music.status = accountNotice;
    music.restoringAccount = true;

    QList<int> offsets;
    host.fixture = [&](QString route, QJsonObject parameters) {
        if (!route.endsWith("/search")) {
            return QJsonObject{{"body", QJsonObject{{"code", 404}}}};
        }
        const auto args = parameters["args"].toArray();
        const int start = args.at(2).toInt();
        offsets.append(start);
        if (args.at(0) == "fixture-failure") {
            return QJsonObject{{"body", QJsonObject{{"code", 500}, {"message", "fixture search failed"}}}};
        }
        QJsonArray items;
        for (int i = 1; i <= (start == 0 ? 8 : 1); ++i) {
            items.append(MusicData::item("song", QString::number(start + i), "Track", {}, music.provider));
        }
        return QJsonObject{{"body", QJsonObject{{"code", 200},
                         {"value", QJsonObject{{"items", items}, {"rawCount", items.size()}, {"total", 9},
                                               {"more", start == 0}, {"notice", resultNotice}}}}}};
    };
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    hud.openModal("search");
    const QJsonObject frame{{"mode", "archive"}, {"selected", 0}, {"viewer", false}};
    const auto containsText = [&](const QString &value) {
        return std::any_of(hud.commands.cbegin(), hud.commands.cend(), [&value](const auto &command) {
            const auto entries = command.toArray();
            return entries.at(0) == "text" && entries.at(1).toString().contains(value);
        });
    };
    for (const double width : {1920., 760.}) {
        hud.draw(frame, width, 10.);
        if (containsText(accountNotice) || hud.state()["searchStatus"] == accountNotice) {
            qCritical() << "Search empty state showed account verification status" << width;
            return false;
        }
    }

    hud.setQuery("fixture-query");
    hud.setQuery("fixture-query", true);
    if (music.keyword != "fixture-query") {
        qCritical() << "Search submit waited for the typing debounce";
        return false;
    }
    const auto waitFor = [](const auto &predicate) {
        QElapsedTimer timer;
        timer.start();
        while (!predicate() && timer.elapsed() < 2500) {
            QCoreApplication::processEvents();
            QThread::msleep(1);
        }
        return predicate();
    };
    if (!waitFor([&] { return offsets == QList<int>{0} && !music.searchLoading; }) ||
        music.lists[0].size() != 8) {
        qCritical() << "Public search did not run while account verification was pending"
                    << offsets << music.lists[0].size() << music.sourceMessage(0);
        return false;
    }
    hud.pageResults(1);
    if (!waitFor([&] { return offsets == QList<int>{0, 8} && !music.searchLoading; }) ||
        music.lists[0].size() != 9) {
        qCritical() << "Public search pagination was blocked by account verification";
        return false;
    }
    music.status = accountNotice;
    hud.draw(frame, 1920., 11.);
    if (music.sourceMessage(0) != resultNotice || containsText(accountNotice)) {
        qCritical() << "Account status overwrote completed search feedback";
        return false;
    }
    QElapsedTimer settle;
    settle.start();
    waitFor([&] { return settle.elapsed() >= 725; });
    if (offsets != QList<int>{0, 8}) {
        qCritical() << "Explicit search failed to cancel the queued typing submission" << offsets;
        return false;
    }

    hud.setQuery("fixture-failure", true);
    if (!waitFor([&] { return offsets.size() == 3 && !music.searchLoading; })) {
        return false;
    }
    music.status = accountNotice;
    hud.draw(frame, 1920., 12.);
    return containsText(QStringLiteral("检索失败")) && !containsText(accountNotice);
}

struct SearchProviderFixture {
    QString root;
    QJsonArray manifests;

    SearchProviderFixture(const QString &path, const QJsonObject &fixture) : root(path) {
        auto &registry = ProviderRegistry::instance();
        for (const auto &id : registry.ids()) {
            const auto manifest = registry.manifest(id);
            if (!manifest.isEmpty()) {
                manifests.append(QJsonObject{{"manifest", manifest}});
            }
        }
        registry.load(root, {QJsonObject{{"manifest", fixture}}});
    }

    ~SearchProviderFixture() {
        ProviderRegistry::instance().load(root, manifests);
    }
};

bool checkPortraitQuality(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    QJsonArray options;
    for (const auto *id : {"standard", "higher", "hq", "lossless", "hires", "master"}) {
        options.append(QJsonObject{{"id", id}, {"label", id}});
    }
    const QJsonObject descriptions{
        {"higher", QJsonObject{{"title", "较高"}, {"caption", "HIGH QUALITY"},
                               {"detail", "提升声音细节，保持轻量传输"}}},
        {"master", QJsonObject{{"title", "超清母带"}, {"caption", "MASTER AUDIO"},
                               {"detail", "聆听母带版本中的细腻质感与动态"}}}};
    const SearchProviderFixture providers(
        root, {{"id", "quality-test"}, {"display", QJsonObject{{"name", "测试音乐源"}}},
               {"capabilities", QJsonObject{}},
               {"quality", QJsonObject{{"options", options}, {"descriptions", descriptions}}}});
    std::unique_ptr<MusicLibrary> music(createTestMusicLibrary(&host, "quality-test", content));
    music->player.actualQuality = "lossless";
    music->player.quality = "hires";
    NativeHud hud(&host, &glyphs, music.get(), {});
    hud.reduced = true;
    constexpr double width = 393. * 1080. / 852.;
    const auto disc = host.image(":/hud/quality-disc.png");
    if (disc.isNull() || disc.width() < 256 || disc.height() < 256 ||
        disc.pixelColor(disc.width() / 2, disc.height() / 2).alpha() != 0 ||
        disc.pixelColor(0, 0).alpha() != 0) {
        qCritical() << "Missing portrait quality disc or invalid transparency";
        return false;
    }
    const auto grooveSample = disc.pixelColor(disc.width() / 4, disc.height() / 2);
    if (grooveSample.alpha() < 250 || grooveSample.red() > 90 ||
        grooveSample.red() - grooveSample.blue() > 20) {
        qCritical() << "Portrait quality disc must be a dark neutral vinyl record" << grooveSample;
        return false;
    }
    QJsonObject detail{{"mode", "detail"}, {"detail", 1.}};
    double time = 0.;
    for (const QString theme : {"light", "dark", "glass"}) {
        hud.dark = theme != "light";
        detail["glassCase"] = theme == "glass";
        hud.draw(detail, width, ++time);
        hud.action(getHit(hud.hits, "quality:open")["action"].toString());
        hud.draw(detail, width, ++time);
        const auto selected = getHit(hud.hits, "quality:set:hires");
        const bool hasDisc = std::any_of(hud.commands.cbegin(), hud.commands.cend(), [](const auto &item) {
            const auto command = item.toArray();
            return command.at(0) == "image" && command.at(1) == ":/hud/quality-disc.png";
        });
        if (!hasDisc || hud.modal != "quality" || !hasHudText(hud, "播放音质") || !hasHudText(hud, "SQ") ||
            !hasHudText(hud, "超清母带") || !selected["label"].toString().contains("已选择") ||
            !hud.state()["seek"].isNull() || hasAction(hud.hits, "player:toggle") ||
            !hasAction(hud.hits, "close-modal")) {
            qCritical() << "Portrait quality state mismatch" << theme << hud.hits;
            return false;
        }
        double bottom = 0.;
        for (qsizetype i = options.size() - 1; i >= 0; --i) {
            const auto hit = getHit(hud.hits, "quality:set:" + options.at(i).toObject()["id"].toString());
            if (hit["height"].toDouble() < 44. * width / 393. || hit["y"].toDouble() < bottom - .01) {
                qCritical() << "Quality option missing, clipped or overlapping" << theme << hit;
                return false;
            }
            bottom = hit["y"].toDouble() + hit["height"].toDouble();
        }
        const auto folder = qEnvironmentVariable("RHINE_HUD_CAPTURE_DIR");
        if (!folder.isEmpty()) {
            QDir().mkpath(folder);
            QImage image(786, 1704, QImage::Format_ARGB32_Premultiplied);
            image.fill(QColor("#324559"));
            QPainter painter(&image);
            painter.scale(1704. / 1080., 1704. / 1080.);
            glyphs.commands(painter, hud.commands, [&host](QString key) { return host.image(key); });
            painter.end();
            if (!image.save(folder + "/quality-" + theme + ".png")) {
                return false;
            }
        }
        if (theme == "glass") {
            // 透明主题音质页稳态必须是不透明深色底板，避免透出 3D 场景变成半透明页面。
            const auto bg = hud.commands.size() > 2 ? hud.commands.at(2).toArray() : QJsonArray{};
            bool hasOpaquePaper = false;
            for (const auto &item : hud.commands) {
                const auto cmd = item.toArray();
                if (cmd.size() >= 6 && cmd.at(0) == "fill" &&
                    cmd.at(1).toArray() == ResponsiveHudCanvas::paperColor(true, true)) {
                    hasOpaquePaper = true;
                    break;
                }
            }
            if (!hasOpaquePaper) {
                qCritical() << "Glass quality page steady state must fill opaque paper background" << bg;
                return false;
            }
        }
        hud.action("close-modal");
        hud.draw(detail, width, ++time);
        if (!hud.modal.isEmpty() || !hasAction(hud.hits, "quality:open")) {
            qCritical() << "Quality back action did not return to the player" << theme;
            return false;
        }
    }
    hud.reduced = false;
    const auto isOpaquePaperFill = [&](const QJsonArray &cmds, bool glassCase) {
        if (cmds.isEmpty()) {
            return false;
        }
        const auto first = cmds.at(0).toArray();
        return first.size() >= 6 && first.at(0) == "fill" &&
               first.at(1).toArray() == ResponsiveHudCanvas::paperColor(hud.dark, glassCase);
    };
    hud.action("quality:open");
    hud.draw(detail, width, ++time);
    hud.draw(detail, width, time + .23);
    if (hud.qualityFromSettings()) {
        qCritical() << "Quality page opened from player must not report qualityFromSettings";
        return false;
    }
    const double entering = hudTextOpacity(hud.commands, "播放音质");
    if (entering <= 0. || entering >= 1. || !hud.hits.isEmpty()) {
        qCritical() << "Portrait quality did not fade in" << entering;
        return false;
    }
    if (isOpaquePaperFill(hud.commands, false)) {
        qCritical() << "Quality page enter transition flashed opaque paper background";
        return false;
    }
    hud.draw(detail, width, time + .5);
    hud.action(getHit(hud.hits, "close-modal")["action"].toString());
    hud.draw(detail, width, time + .51);
    hud.draw(detail, width, time + .74);
    const double leaving = hudTextOpacity(hud.commands, "播放音质");
    if (leaving <= 0. || std::abs(entering + leaving - 1.) > .001 || !hud.hits.isEmpty()) {
        qCritical() << "Portrait quality did not fade out" << leaving;
        return false;
    }
    if (isOpaquePaperFill(hud.commands, false)) {
        qCritical() << "Quality page exit transition flashed opaque paper background";
        return false;
    }
    hud.draw(detail, width, ++time);
    if (hasHudText(hud, "播放音质") || !hasAction(hud.hits, "quality:open")) {
        qCritical() << "Quality transition did not restore player input";
        return false;
    }
    // 亮色主题音质页进出场期间同样不应铺设不透明纸白底，避免进入播放详情页时闪整面白光。
    hud.dark = false;
    detail["glassCase"] = false;
    hud.draw(detail, width, ++time);
    hud.action("quality:open");
    hud.draw(detail, width, time + .01);
    hud.draw(detail, width, time + .23);
    if (isOpaquePaperFill(hud.commands, false)) {
        qCritical() << "Light quality page enter transition flashed opaque white background";
        return false;
    }
    hud.draw(detail, width, time + .5);
    hud.action(getHit(hud.hits, "close-modal")["action"].toString());
    hud.draw(detail, width, time + .51);
    hud.draw(detail, width, time + .74);
    if (isOpaquePaperFill(hud.commands, false)) {
        qCritical() << "Light quality page exit transition flashed opaque white background";
        return false;
    }
    // 透明主题音质页进出场期间不应铺设不透明纸色底，避免动画结束后颜色闪烁。
    hud.dark = true;
    detail["glassCase"] = true;
    hud.draw(detail, width, ++time);
    hud.action("quality:open");
    hud.draw(detail, width, time + .01);
    hud.draw(detail, width, time + .23);
    if (isOpaquePaperFill(hud.commands, true)) {
        qCritical() << "Glass quality page enter transition flashed opaque paper background";
        return false;
    }
    hud.draw(detail, width, time + .5);
    hud.action(getHit(hud.hits, "close-modal")["action"].toString());
    hud.draw(detail, width, time + .51);
    hud.draw(detail, width, time + .74);
    if (isOpaquePaperFill(hud.commands, true)) {
        qCritical() << "Glass quality page exit transition flashed opaque paper background";
        return false;
    }
    detail["glassCase"] = false;
    hud.draw(detail, width, ++time);
    hud.reduced = true;
    hud.action("quality:open");
    hud.draw(detail, 900, ++time);
    if (hasAction(hud.hits, "quality:set:standard")) {
        qCritical() << "Short screen accepted an offscreen quality action";
        return false;
    }
    hud.wheel(450, 650, -120, 1, 1800);
    hud.draw(detail, 900, ++time);
    // 加载中只更新偏好，不请求真实音源。
    music->player.loading = true;
    hud.action(getHit(hud.hits, "quality:set:standard")["action"].toString());
    hud.draw(detail, width, ++time);
    if (music->player.quality != "standard" || music->player.actualQuality != "lossless" ||
        !getHit(hud.hits, "quality:set:standard")["label"].toString().contains("已选择") ||
        !hasHudText(hud, "正在获取音源…") || hasHudText(hud, "SQ")) {
        qCritical() << "Quality selection or loading state mismatch" << hud.hits;
        return false;
    }
    hud.draw(detail, 1920, ++time);
    if (!hasAction(hud.hits, "quality:set:standard") || hasHudText(hud, "音质偏好")) {
        qCritical() << "Portrait quality layout leaked into desktop";
        return false;
    }
    hud.closeModal();
    // 从设置页（播放与音频分类）进入音质页：使用设置页横向滑入动画，返回时回到原设置页而非资料库首页。
    hud.reduced = false;
    const QJsonObject archiveFrame{{"mode", "archive"}, {"detail", 0.}};
    hud.draw(archiveFrame, width, ++time);
    hud.action("settings");
    hud.draw(archiveFrame, width, ++time);
    hud.action("settings:category:playback");
    hud.draw(archiveFrame, width, time + .5);
    if (hud.modal != "settings") {
        qCritical() << "Settings playback category did not stay open" << hud.modal;
        return false;
    }
    hud.action("quality:open");
    hud.draw(archiveFrame, width, time + .51);
    hud.draw(archiveFrame, width, time + .63);
    if (!hud.qualityFromSettings()) {
        qCritical() << "Quality page opened from settings must report qualityFromSettings";
        return false;
    }
    const double qualitySlide = hudTextOpacity(hud.commands, "播放音质");
    if (qualitySlide <= 0. || qualitySlide >= 1. || !hasAction(hud.hits, "settings")) {
        qCritical() << "Quality page from settings did not use settings slide transition with bottom bar"
                    << qualitySlide << hud.hits;
        return false;
    }
    hud.draw(archiveFrame, width, time + .9);
    const auto backHit = getHit(hud.hits, "quality:back");
    if (backHit.isEmpty()) {
        qCritical() << "Quality page opened from settings must expose quality:back" << hud.hits;
        return false;
    }
    hud.action(backHit["action"].toString());
    hud.draw(archiveFrame, width, time + .95);
    if (hud.modal != "settings") {
        qCritical() << "Quality back from settings did not return to settings" << hud.modal;
        return false;
    }
    hud.closeModal();
    hud.reduced = true;
    music->provider = "local";
    music->api.provider = "local";
    hud.draw(detail, width, ++time);
    return !hasAction(hud.hits, "quality:open");
}

bool checkPlayerBarDragPreservesFocus(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    NativeScene scene(root);
    scene.review("archive");
    NativeApplication app(&host, &glyphs, &scene, content);
    scene.clearArchiveColumns();
    const auto track = MusicData::item("song", "1", "Drag Guard Track", {}, "netease");
    app.music.lists[0] = {track, MusicData::item("song", "2", "Drag Guard Track 2", {}, "netease")};
    app.music.player.current = track;
    scene.resize(1920, 1080);
    app.step(50., 1920.);
    if (scene.mode() != "archive" || !app.hud.playerBounds || app.hud.playerBounds->isEmpty()) {
        qCritical() << "Player-bar drag regression requires archive mode with visible playerBounds";
        return false;
    }
    const auto pb = *app.hud.playerBounds;

    // 从场景内按下并拖动经过底部播放条，拖动状态必须保持不中断（#136）。
    app.pointer("pointerdown", 960., 500.);
    app.pointer("pointermove", 860., 620.);
    app.step(50.05, 1920.);
    if (app.hud.frame["pointerCursor"].toString() != "grabbing") {
        qCritical() << "Archive scene drag did not enter grabbing state before crossing player bar";
        return false;
    }
    app.pointer("pointermove", pb.center().x(), pb.center().y());
    app.step(50.10, 1920.);
    if (app.hud.frame["pointerCursor"].toString() != "grabbing") {
        qCritical() << "Moving pointer onto player bar cancelled active archive drag (#136)";
        return false;
    }
    app.pointer("pointerup", pb.center().x(), pb.center().y());
    app.step(50.15, 1920.);

    // 直接在播放条留白上按下再拖出，仍必须被隔离，不能启动底层场景拖动。
    app.pointer("pointerdown", pb.center().x(), pb.center().y());
    app.pointer("pointermove", 760., 500.);
    app.step(50.20, 1920.);
    if (app.hud.frame["pointerCursor"].toString() == "grabbing") {
        qCritical() << "Pressing on player bar started an underlying archive drag";
        return false;
    }
    app.pointer("pointerup", 760., 500.);
    return true;
}

bool checkSpotlightSearch(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    const SearchProviderFixture providers(
        root,
        {{"id", "netease"},
         {"display", QJsonObject{{"name", "网易云音乐"}}},
         {"capabilities", QJsonObject{{"search", true},
                                      {"likedAlbums", true},
                                      {"playlistManagement", QJsonObject{{"renamePlaylist", true}}}}},
         {"operations",
          QJsonObject{{"search", true}, {"userPlaylists", true}, {"likedAlbums", true}, {"mutate", true}}}});

    QTemporaryDir artwork;
    const auto coverPath = artwork.filePath("cover.png");
    QImage cover(64, 64, QImage::Format_RGBA8888);
    cover.fill(QColor("darkcyan"));
    if (!cover.save(coverPath)) {
        return false;
    }

    const auto item = [](const QString &kind, const QString &id, const QString &title) {
        return MusicData::item(kind, id, title, {}, "netease");
    };
    auto first = item("song", "1", "Spotlight One");
    first["artist"] = "Test Artist";
    first["album"] = "Test Album";
    first["albumID"] = "44";
    first["cover"] = QUrl::fromLocalFile(coverPath).toString();
    first["duration"] = 180000;
    auto last = first;
    last["id"] = "2";
    last["key"] = item("song", "2", {})["key"];
    last["title"] = "Spotlight Two";
    auto delayed = first;
    delayed["id"] = "3";
    delayed["key"] = item("song", "3", {})["key"];
    delayed["title"] = "Delayed Track";
    auto playlist = item("playlist", "100", "Indexed Shelf");
    playlist["creatorID"] = "search-account";
    const auto album = item("album", "44", "Spotlight Album");
    const auto page = [](QJsonArray items) {
        return QJsonObject{
            {"items", items}, {"rawCount", items.size()}, {"total", items.size()}, {"more", false}};
    };
    QList<qint64> indexRequests;
    QList<int> retrySongOffsets;
    int retryAlbumRequests = 0;
    int pendingSongRequests = 0;
    QStringList playbackRequests;
    QElapsedTimer clock;
    clock.start();
    host.fixture = [&](QString route, QJsonObject parameters) {
        const auto args = parameters["args"].toArray();
        const auto operation = route.section('/', 3, 3);
        QJsonValue reply = QJsonObject{};
        if (operation == "search") {
            if (args.at(1) == "song" && args.at(0) == "Spotlight") {
                reply = page({first});
            } else if (args.at(1) == "song" && args.at(0) == "Delayed") {
                reply = page({delayed});
            } else if (args.at(1) == "song" && args.at(0) == "Pending") {
                ++pendingSongRequests;
                reply = page({delayed});
            } else if (args.at(1) == "album" && args.at(0) == "Spotlight") {
                reply = page({album});
            } else if (args.at(1) == "song" && args.at(0) == "Retry") {
                const auto offset = args.at(2).toInt();
                retrySongOffsets.append(offset);
                if (offset == 0) {
                    auto firstPage = page({first});
                    firstPage["more"] = true;
                    reply = firstPage;
                } else if (retrySongOffsets.size() == 2) {
                    return QJsonObject{
                        {"body", QJsonObject{{"code", 503}, {"message", "test search unavailable"}}}};
                } else {
                    reply = page({delayed});
                }
            } else if (args.at(1) == "album" && args.at(0) == "Retry") {
                ++retryAlbumRequests;
                reply = page({album});
            } else {
                reply = page({});
            }
        } else if (operation == "userPlaylists") {
            indexRequests.append(clock.elapsed());
            reply = page({playlist});
        } else if (operation == "likedAlbums") {
            indexRequests.append(clock.elapsed());
            reply = page({album});
        } else if (operation == "detail") {
            const auto request = args.at(0).toObject();
            if (request["kind"] == "playlist") {
                indexRequests.append(clock.elapsed());
                reply = QJsonArray{playlist, QJsonArray{first}, QJsonArray{"1", "2"}};
            } else if (request["kind"] == "album") {
                indexRequests.append(clock.elapsed());
                reply = QJsonArray{album, QJsonArray{last}, QJsonArray{"2"}};
            }
        } else if (operation == "songs") {
            indexRequests.append(clock.elapsed());
            reply = QJsonArray{last};
        } else if (operation == "playback") {
            playbackRequests.append(args.at(0).toObject()["id"].toString());
        } else if (operation == "mutate" && args.at(0) == "/playlist/name/update") {
            playlist["title"] = args.at(1).toObject()["name"];
            reply = QJsonObject{{"name", playlist["title"]}};
        }
        return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", reply}}}};
    };

    MusicLibrary music(&host, content);
    music.provider = music.api.provider = "netease";
    host.setProvider("netease");
    music.uid = "search-account";
    music.lists[1] = {first};
    music.hasMore.fill(false);
    music.refreshArchive();
    music.changed();

    const auto waitFor = [](const auto &predicate, int timeout = 3000) {
        QElapsedTimer elapsed;
        elapsed.start();
        while (!predicate() && elapsed.elapsed() < timeout) {
            QCoreApplication::processEvents();
            QThread::msleep(2);
        }
        return predicate();
    };

    HudSceneActions scene;
    scene.mode = [](QString) {};
    NativeHud hud(&host, &glyphs, &music, scene);
    hud.openModal("search");
    const QJsonObject frame{{"mode", "archive"}, {"selected", 0}, {"viewer", false}};
    hud.draw(frame, 1920, 8.);
    const auto collapsed = hud.modalBounds(1920);
#ifdef Q_OS_WIN
    const auto frosted = std::find_if(hud.commands.cbegin(), hud.commands.cend(), [&](const auto &command) {
        const auto panel = command.toArray();
        return panel.at(0) == "frosted-panel" && panel.at(2) == collapsed.x() &&
               panel.at(3) == collapsed.y() + hud.modalOffset() && panel.at(4) == collapsed.width() &&
               panel.at(5) == collapsed.height();
    });
    if (frosted == hud.commands.cend() || !hud.state()["glassPage"].toBool() ||
        std::abs(frosted->toArray().at(1).toArray().at(3).toDouble() - .70) > .001) {
        qCritical() << "Windows Spotlight should show a translucent frosted panel in the standard appearance";
        return false;
    }
#endif
    if (hud.state()["searchListHeight"].toDouble() != 0. || hasHudText(hud, QStringLiteral("正在索引")) ||
        hasAction(hud.hits, "music:result:0:0")) {
        qCritical() << "Spotlight showed content before typing";
        return false;
    }
    hud.setQuery("Spotlight");
    hud.draw(frame, 1920, 8.01);
    hud.draw(frame, 1920, 8.12);
    const auto opening = hud.modalBounds(1920);
    hud.draw(frame, 1920, 8.5);
    const auto opened = hud.modalBounds(1920);
    if (opening.height() <= collapsed.height() || opening.height() >= opened.height() ||
        opened.topLeft() != collapsed.topLeft()) {
        qCritical() << "Spotlight did not grow from a fixed input bar" << collapsed << opening << opened;
        return false;
    }
    hud.reduced = true;
    if (music.lists[0].size() != 1 || !music.lists[0].at(0).toObject()["searchLibrary"].toBool()) {
        qCritical() << "Spotlight typing did not immediately show the library match";
        return false;
    }
    if (!waitFor([&] { return !music.searchLoading && music.lists[0].size() == 2; }) ||
        !music.searchIndexProgress()["active"].toBool() ||
        !music.lists[0].at(0).toObject()["searchOnline"].toBool()) {
        qCritical() << "Spotlight search did not merge online and indexed results during indexing";
        return false;
    }
    const auto showsArtwork = [&] {
        hud.draw(frame, 1920, 10.);
        return std::any_of(hud.commands.cbegin(), hud.commands.cend(),
                           [](const auto &entry) { return entry.toArray().at(0) == "rounded-image"; });
    };
    if (!waitFor(showsArtwork)) {
        qCritical() << "Spotlight did not paint the matching track's artwork";
        return false;
    }
    const auto hasTag = [&](QString tag) { return hasAction(hud.hits, "music:search-tag:" + tag); };
    const auto paintsProgress = [&] {
        return std::any_of(hud.commands.cbegin(), hud.commands.cend(), [](const auto &entry) {
            const auto command = entry.toArray();
            return command.at(0) == "text" && command.at(1) == QStringLiteral("正在索引");
        });
    };
    if (!paintsProgress() || !hasTag("song") || !hasTag("album") || !hasTag("online") || hasTag("artist")) {
        qCritical() << "Spotlight did not paint indexing progress and the matching tags";
        return false;
    }
    if (hasAction(hud.hits, "music:search-playlist:0:100")) {
        qCritical() << "Spotlight displayed playlist membership before the playlist was cached";
        return false;
    }
    const auto keycap = std::find_if(hud.commands.cbegin(), hud.commands.cend(), [](const auto &entry) {
        return entry.toArray().at(1) == QStringLiteral("↵");
    });
    const auto row = getHit(hud.hits, "music:search-play:0:0");
    if (keycap == hud.commands.cend() || row.isEmpty() ||
        (*keycap).toArray().at(3).toDouble() < row["y"].toDouble() ||
        (*keycap).toArray().at(3).toDouble() > row["y"].toDouble() + row["height"].toDouble() ||
        hasHudText(hud, QStringLiteral("↵  播放第一首"))) {
        qCritical() << "Spotlight Enter hint was not attached to the highlighted row";
        return false;
    }
    hud.key("Backtab", false);
    hud.draw(frame, 1920, 10.1);
    if (!hasAction(hud.hits, "music:result:0:1")) {
        qCritical() << "Spotlight Backtab did not wrap to the online tag";
        return false;
    }
    hud.key("Tab", false);
    hud.key("Tab", false);
    hud.key("Tab", false);
    hud.draw(frame, 1920, 11.);
    if (hasAction(hud.hits, "music:search-play:0:0") || !hasAction(hud.hits, "music:result:0:1")) {
        qCritical() << "Spotlight album filtering did not preserve result actions";
        return false;
    }
    if (!waitFor([&] { return !music.searchIndexProgress()["active"].toBool(); }, 32000) ||
        music.lists[0].size() != 3 || indexRequests.size() != 5) {
        qCritical() << "Spotlight did not index playlist and album pages" << indexRequests << music.lists[0];
        return false;
    }
    for (int i = 1; i < indexRequests.size(); ++i) {
        if (indexRequests.at(i) - indexRequests.at(i - 1) < 4500) {
            qCritical() << "Spotlight indexing sent background requests too close together" << indexRequests;
            return false;
        }
    }
    bool indexCacheHit = false;
    auto cachedPlaylist = playlist;
    cachedPlaylist["title"] = "A different entry label for the same playlist";
    cachedPlaylist["archiveTrackLimit"] = 30;
    music.api.call("detail", {cachedPlaylist},
                   [&](const MusicReply &result) {
                       indexCacheHit = result.fromCache && result.value.toArray().at(0) == playlist;
                   },
                   [] { return true; }, false, MusicApi::Cache::SearchIndex);
    if (!waitFor([&] { return indexCacheHit; }) || indexRequests.size() != 5) {
        qCritical() << "An indexed playlist detail fetched the provider again instead of using its cache";
        return false;
    }
    hud.action("music:search-tag:song");
    hud.draw(frame, 520., 11.5);
    const auto checkMobilePage = [&](bool glass) {
        const auto state = hud.state();
        const auto footer = state["playerBounds"].toObject();
        const auto scroll = state["compactScrollRect"].toObject();
        return state["compactAggregateSearch"].toBool() && !state["spotlightSearch"].toBool() &&
#ifdef Q_OS_IOS
               !hasHudText(hud, QStringLiteral("RHINE LAB")) &&
#else
               hasHudText(hud, QStringLiteral("RHINE LAB")) &&
#endif
               hasHudText(hud, QStringLiteral("音乐检索")) &&
               (hasHudText(hud, QStringLiteral("SEARCH / 档案检索")) == !glass) &&
               hasAction(hud.hits, "home") && hasAction(hud.hits, "discover") &&
               hasAction(hud.hits, "search") && hasAction(hud.hits, "settings") &&
               !hasAction(hud.hits, "close-modal") && state["inputY"].toDouble() > 0. &&
               scroll["height"].toDouble() > 0. && !footer.isEmpty() &&
               scroll["y"].toDouble() + scroll["height"].toDouble() <= footer["y"].toDouble() + .5;
    };
    auto glassFrame = frame;
    glassFrame["glassCase"] = true;
    hud.dark = true;
    if (!checkMobilePage(false)) {
        qCritical() << "Rhine portrait search lost its terminal header or navigation";
        return false;
    }
    hud.draw(glassFrame, 520., 11.55);
    if (!checkMobilePage(true)) {
        qCritical() << "Transparent portrait search header or navigation mismatch";
        return false;
    }
    const auto secondTrack = getHit(hud.hits, "music:result:0:2");
    const auto playlistLink = getHit(hud.hits, "music:search-playlist:2:100");
    if (secondTrack.isEmpty() || playlistLink.isEmpty() ||
        playlistLink["x"].toDouble() <= secondTrack["x"].toDouble() ||
        playlistLink["y"].toDouble() < secondTrack["y"].toDouble() + secondTrack["height"].toDouble() ||
        hasAction(hud.hits, "music:search-playlist:2:44") || indexRequests.size() != 5) {
        qCritical() << "Spotlight did not indent the cached playlist immediately after its song";
        return false;
    }
    // 矮视口下只滚动结果区，终端页头、输入和底栏保持原位。
    hud.draw(glassFrame, 880., 11.56);
    const auto compactState = hud.state();
    hud.dragCompactScroll(900., {});
    hud.draw(glassFrame, 880., 11.57);
    if (!hasAction(hud.hits, "music:search-playlist:2:100") ||
        hasAction(hud.hits, "music:result:0:0") || hud.state()["inputY"] != compactState["inputY"] ||
        hud.state()["playerBounds"] != compactState["playerBounds"]) {
        qCritical() << "Portrait search did not scroll independently of the input and bottom navigation";
        return false;
    }
    hud.draw(frame, 520., 11.58);
    const auto playingBeforeJump = music.player.current;
    hud.submitSearchAndPlay("Spotlight");
    if (hud.closing || music.player.current != playingBeforeJump) {
        qCritical() << "Submitting a portrait search interrupted playback";
        return false;
    }
    hud.key("ArrowDown", false); // 第一首歌的歌单
    hud.key("ArrowDown", false); // 第二首歌
    hud.key("ArrowDown", false); // 第二首歌的歌单
    hud.key("ArrowUp", false);
    hud.key("ArrowDown", false);
    hud.draw(frame, 520., 11.6);
    const auto selectedPlaylist = getHit(hud.hits, "music:search-playlist:2:100");
    if (selectedPlaylist.isEmpty()) {
        qCritical() << "Portrait keyboard navigation did not keep the playlist result in view";
        return false;
    }
    hud.submitSearchAndPlay("Spotlight");
    if (!hud.closing || !music.directory || music.directory->item["id"] != playlist["id"] ||
        music.current["id"] != last["id"] || music.archiveTrackIndex() != 1 ||
        music.player.current != playingBeforeJump || indexRequests.size() != 5) {
        qCritical() << "Spotlight Enter did not jump to the cached song in the playlist without playing it";
        return false;
    }
    hud.openModal("search");
    hud.draw(frame, 520., 11.8);
    if (!hasAction(hud.hits, "music:search-playlist:0:100")) {
        qCritical() << "Spotlight did not restore the playlist link after opening search again";
        return false;
    }
    hud.action("music:search-playlist:0:100");
    if (!hud.closing || music.current["id"] != first["id"] || music.archiveTrackIndex() != 0 ||
        music.player.current != playingBeforeJump) {
        qCritical() << "Clicking the playlist link did not jump to the matching song";
        return false;
    }
    hud.openModal("search");
    hud.draw(frame, 1920., 11.9);
    hud.action("music:search-tag:song");
    hud.submitSearchAndPlay("Spotlight");
    if (music.player.current["id"] != "1" || !hud.closing) {
        qCritical() << "Spotlight Enter did not play the first visible song";
        return false;
    }
    const auto previousResults = music.lists[0];
    hud.openModal("search");
    hud.draw(frame, 520., 12.);
    if (hud.state()["query"] != "Spotlight" || hud.state()["searchListHeight"].toDouble() <= 0. ||
        music.lists[0] != previousResults || music.searchLoading ||
        !hasAction(hud.hits, "music:search-play:0:0")) {
        qCritical() << "Reopening Spotlight did not restore the input and existing results";
        return false;
    }
    hud.draw(frame, 1920., 12.1);
    hud.submitSearchAndPlay("Delayed");
    if (!waitFor([&] { return music.player.current["id"] == "3" && hud.closing; })) {
        qCritical() << "Spotlight Enter did not wait for the first online candidate" << playbackRequests;
        return false;
    }
    hud.openModal("search");
    hud.setQuery("Pending");
    hud.closeModal();
    hud.openModal("search");
    if (hud.state()["query"] != "Pending" ||
        !waitFor([&] { return !music.searchLoading && music.lists[0].size() == 1; }) ||
        pendingSongRequests != 1 || music.lists[0].first().toObject()["id"] != delayed["id"]) {
        qCritical() << "Reopening Spotlight did not finish an input closed before the debounce elapsed";
        return false;
    }
    hud.setQuery({});
    hud.closeModal();
    hud.openModal("search");
    hud.draw(frame, 520., 12.5);
    if (!hud.state()["query"].toString().isEmpty() || !music.lists[0].isEmpty() ||
        hud.state()["searchListHeight"].toDouble() != 0.) {
        qCritical() << "Reopening Spotlight restored a query after it was cleared";
        return false;
    }
    hud.setQuery("Retry", true);
    if (!waitFor([&] { return music.searchCanRetry(); }) || retrySongOffsets != QList<int>{0, 1}) {
        qCritical() << "Spotlight did not report the failed second song page" << retrySongOffsets;
        return false;
    }
    hud.draw(frame, 520., 13.);
    if (!hasAction(hud.hits, "music:search-retry") || music.lists[0].size() != 2) {
        qCritical() << "Spotlight did not retain partial results and expose retry";
        return false;
    }
    hud.action("music:search-retry");
    if (!waitFor([&] { return !music.searchLoading && music.lists[0].size() == 3; }) ||
        retrySongOffsets != QList<int>{0, 1, 1} || retryAlbumRequests != 1 || music.searchCanRetry()) {
        qCritical() << "Spotlight retry did not resume only the failed category at its original offset"
                    << retrySongOffsets << retryAlbumRequests;
        return false;
    }

    music.searchAll("Indexed Shelf", false);
    if (!music.lists[2].isEmpty() || music.lists[0].size() != 1 ||
        music.lists[0].first().toObject()["id"] != playlist["id"]) {
        qCritical() << "Search rename fixture requires a playlist known only to the index";
        return false;
    }
    music.enterDirectory(music.lists[0].first().toObject());
    if (!waitFor([&] { return music.directory && music.directory->item["id"] == playlist["id"]; })) {
        qCritical() << "Search rename fixture could not open the indexed playlist";
        return false;
    }
    bool renamed = false;
    music.playlistForm("rename", "Renamed Shelf", playlist["id"].toString(), [&](bool ok) { renamed = ok; });
    if (!waitFor([&] { return renamed; }) || !music.lists[0].isEmpty()) {
        qCritical() << "Spotlight kept the old playlist name after rename";
        return false;
    }
    music.searchAll("Renamed Shelf", false);
    if (music.lists[0].size() != 1 || music.lists[0].first().toObject()["title"] != playlist["title"]) {
        qCritical() << "Spotlight did not index the new name of a playlist opened from search";
        return false;
    }

    const auto playing = music.player.current;
    const auto queue = music.player.queue.items();
    const auto checkPortraitCollection = [&](const QJsonObject &item, const QJsonObject &firstTrack, double time) {
        QJsonObject pageFrame = frame;
        pageFrame["mode"] = music.frame["mode"];
        hud.draw(pageFrame, 520., time);
        hud.action("music:search-tag:" + item["kind"].toString());
        hud.draw(pageFrame, 520., time + .1);
        const int index = MusicData::indexOfId(music.lists[0], item["id"].toString());
        const auto action = QStringLiteral("music:result:0:%1").arg(index);
        if (!hasAction(hud.hits, action)) {
            qCritical() << "Portrait search did not expose its collection result" << item;
            return false;
        }
        hud.action(action);
        if (!hud.closing || music.frame["mode"] != "archive" || !music.archiveViewing() || music.directoryInfo ||
            !music.directory || music.directory->item["id"] != item["id"] ||
            !waitFor([&] { return music.libraryItems().at(0).toObject()["id"] == firstTrack["id"]; })) {
            qCritical() << "Portrait search did not open the collection in the archive" << item;
            return false;
        }
        hud.draw(frame, 520., time + .5);
        if (!hud.modal.isEmpty() || !hasAction(hud.hits, "archive:overview:open") ||
            hud.state()["archiveName"] != item["title"] || music.player.current != playing ||
            music.player.queue.items() != queue) {
            qCritical() << "Portrait navigation did not show the archive or preserve playback" << item;
            return false;
        }
        return true;
    };
    hud.openModal("search");
    if (!checkPortraitCollection(playlist, first, 14.)) {
        return false;
    }
    hud.openModal("search");
    hud.setQuery("Spotlight", true);
    if (!waitFor([&] { return !music.searchLoading; }) || !checkPortraitCollection(album, last, 15.)) {
        return false;
    }
    // 竖屏在歌单/专辑内无关键词打开歌单内搜索并切到横屏时，横屏应继续展示结果条目且可播放（#143）。
    music.lists[0] = {};
    music.keyword.clear();
    hud.draw(frame, 520., 16.);
    hud.action("mobile:playlist-search");
    hud.draw(frame, 520., 16.1);
    if (!hud.state()["playlistSearchScoped"].toBool() || !hasAction(hud.hits, "music:result:0:0")) {
        qCritical() << "Portrait playlist-scoped search did not expose rows with empty query";
        return false;
    }
    hud.draw(frame, 1920., 16.2);
    if (!hud.state()["playlistSearchScoped"].toBool() || !hud.state()["resultListHasRows"].toBool() ||
        hud.searchRowCount <= 0 || !hasAction(hud.hits, "music:result:0:0")) {
        qCritical() << "Landscape playlist-scoped search lost result rows after rotating from portrait (#143)";
        return false;
    }
    double queryLabelBottom = 0.;
    for (const auto &value : hud.commands) {
        const auto command = value.toArray();
        if (command.at(0) == "text" && command.at(1) == QStringLiteral("QUERY / 检索词")) {
            queryLabelBottom = command.at(3).toDouble() + command.at(4).toDouble();
            break;
        }
    }
    const auto scopedState = hud.state();
    const double scopedInputY = scopedState["inputY"].toDouble();
    const double scopedInputHeight = scopedState["inputHeight"].toDouble();
    if (!(queryLabelBottom > 0. && queryLabelBottom < scopedInputY && scopedInputHeight > 0.)) {
        qCritical() << "Search QUERY label overlapped search input (#239)" << queryLabelBottom
                    << scopedInputY << scopedInputHeight;
        return false;
    }
    hud.action("music:result:0:0");
    QCoreApplication::processEvents();
    if (!hud.closing || music.player.current["id"] != last["id"]) {
        qCritical() << "Landscape playlist-scoped search row action did not play selected track (#143)";
        return false;
    }

    // 搜索界面（以及其他弹窗）在输入框失去焦点后，空格键仍应触发播放/暂停（#151）。
    music.player.loading = false;
    music.player.failed = false;
    music.player.state["playing"] = false;
    music.player.state["requested"] = false;
    int spaceResumeCount = 0;
    const auto resumeConnection =
        QObject::connect(&music.player, &MusicPlayer::playbackStarting, [&] { ++spaceResumeCount; });
    hud.openModal("search");
    hud.draw(frame, 1920., 17.);
    hud.key(" ", false);
    QObject::disconnect(resumeConnection);
    if (spaceResumeCount != 1) {
        qCritical() << "Space key did not toggle playback while search modal was open (#151)";
        return false;
    }
    return checkPlayerBarDragPreservesFocus(root, glyphs, content);
}


bool checkSirenSpotlightSearch(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    QTemporaryDir storage;
    if (!storage.isValid()) {
        return false;
    }
    Host host(root, true);
    const SearchProviderFixture providers(root, {{"id", "netease"},
                                                 {"capabilities", QJsonObject{{"search", true}}},
                                                 {"operations", QJsonObject{{"search", true}}}});
    const auto query = QStringLiteral("Siren Spotlight");
    const auto artist = QJsonObject{{"id", "siren-spotlight-artist"}, {"name", query + " Ensemble"}};
    auto album = MusicData::item("album", "62001", query + " Album", artist["name"].toString(), "siren");
    auto first = MusicData::item("song", "62002", "First Movement", artist["name"].toString(), "siren");
    first["album"] = album["title"];
    first["albumID"] = album["id"];
    first["artists"] = QJsonArray{artist};
    first["duration"] = 120000;
    first["cover"] = "file:///rhine-offline/siren-spotlight.png";
    auto second = first;
    second["id"] = "62003";
    second["key"] = "siren:song:62003";
    second["title"] = "Second Movement";
    int catalogRequests = 0;
    int onlineRequests = 0;
    QStringList playbackRequests;
    host.fixture = [&](const QString &route, const QJsonObject &params) {
        QJsonValue value;
        if (route == "/native/siren/catalog") {
            if (++catalogRequests == 1) {
                return QJsonObject{{"body", QJsonObject{{"code", 503}, {"message", "test catalog unavailable"}}}};
            }
            value = QJsonObject{{"songs", QJsonArray{first, second}}, {"albums", QJsonArray{album}}};
        } else if (route == "/native/netease/search") {
            ++onlineRequests;
            const auto other = MusicData::item("song", "99999", query, {}, "netease");
            value = QJsonObject{{"items", QJsonArray{other}}, {"rawCount", 1}, {"more", false}};
        } else if (route == "/native/siren/playback") {
            playbackRequests.append(params["args"].toArray().at(0).toObject()["id"].toString());
        } else if (route == "/native/siren/detail") {
            value = QJsonArray{first, QJsonArray{first, second}, QJsonArray{first["id"], second["id"]}};
        } else if (route == "/native/siren/songs") {
            value = QJsonArray{first, second};
        }
        return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", value}}}};
    };

    const auto provider = host.preference("provider");
    host.setPreference("provider", "siren");
    MusicLibrary music(&host, content);
    host.setPreference("provider", provider);
    music.collections = std::make_unique<LocalCollections>("siren", storage.path(), &music);
    music.reloadSirenCollections();
    music.playlistForm("create", query + " Mix");
    music.refreshArchive();

    const auto waitFor = [](const auto &predicate) {
        QElapsedTimer elapsed;
        elapsed.start();
        while (!predicate() && elapsed.elapsed() < 3000) {
            QCoreApplication::processEvents();
            QThread::msleep(2);
        }
        return predicate();
    };
    const auto containsText = [](const NativeHud &hud, const QString &text) {
        return std::any_of(hud.commands.cbegin(), hud.commands.cend(), [&](const auto &entry) {
            const auto command = entry.toArray();
            return command.at(0) == "text" && command.at(1).toString().contains(text);
        });
    };
    HudSceneActions scene;
    scene.mode = [](QString) {};
    NativeHud hud(&host, &glyphs, &music, scene);
    hud.reduced = true;
    const QJsonObject frame{{"mode", "archive"}, {"selected", 0}, {"viewer", false}};

    hud.openModal("search");
    hud.setQuery(query);
    hud.draw(frame, 1920, 10.);
    if (!containsText(hud, QStringLiteral("正在索引")) ||
        !hasAction(hud.hits, "music:search-tag:playlist") ||
        hasAction(hud.hits, "music:search-tag:song")) {
        qCritical() << "Siren search did not show its saved playlist during catalog loading";
        return false;
    }
    if (!waitFor([&] { return !music.sirenCatalogLoading; }) || catalogRequests != 1) {
        qCritical() << "Siren search fixture did not surface the first catalog failure";
        return false;
    }

    hud.submitSearchAndPlay(query);
    if (!music.sirenCatalogLoading || !playbackRequests.isEmpty()) {
        qCritical() << "Siren Enter did not retry the unavailable catalog before playing";
        return false;
    }
    if (!waitFor([&] { return !playbackRequests.isEmpty(); }) || catalogRequests != 2 ||
        playbackRequests != QStringList{first["id"].toString()} ||
        music.player.current["id"] != first["id"] || !hud.closing || onlineRequests != 0 ||
        music.provider != "siren") {
        qCritical() << "Siren Enter did not play the first song after the catalog arrived" << playbackRequests;
        return false;
    }

    hud.openModal("search");
    hud.setQuery(query, true);
    hud.draw(frame, 1920, 11.);
    if (music.searchIndexProgress()["active"].toBool() ||
        !hasAction(hud.hits, "music:search-tag:song") ||
        !hasAction(hud.hits, "music:search-tag:album") ||
        !hasAction(hud.hits, "music:search-tag:artist") ||
        !hasAction(hud.hits, "music:search-tag:playlist") ||
        !containsText(hud, artist["name"].toString() + " / " + album["title"].toString())) {
        qCritical() << "Siren search lost a catalog tag or the track subtitle after indexing";
        return false;
    }
    hud.action("music:search-tag:album");
    hud.draw(frame, 1920, 12.);
    const auto resultAction = [&](const QJsonObject &item) {
        return QStringLiteral("music:result:0:%1")
            .arg(MusicData::indexOfId(music.lists[0], item["id"].toString()));
    };
    if (!hasAction(hud.hits, resultAction(album)) || hasAction(hud.hits, resultAction(first)) ||
        hasAction(hud.hits, resultAction(second))) {
        qCritical() << "Siren album tag did not filter the result list";
        return false;
    }
    // A stale action must not switch sources even if an old row is still present.
    const auto queue = music.player.queue.items();
    const auto foreign = MusicData::item("album", "99998", query, {}, "netease");
    music.lists[0].append(foreign);
    hud.action(resultAction(foreign));
    if (music.provider != "siren" || music.player.current["id"] != first["id"] ||
        music.player.queue.items() != queue) {
        qCritical() << "Spotlight stale result switched sources and interrupted playback";
        return false;
    }
    const auto playlistId = music.lists[2].first().toObject()["id"].toString();
    music.playlistTrack(playlistId, second);
    hud.action("music:search-tag:song");
    hud.draw(frame, 520., 13.);
    const auto playlistLink = QStringLiteral("music:search-playlist:%1:%2")
                                  .arg(MusicData::indexOfId(music.lists[0], second["id"].toString()))
                                  .arg(playlistId);
    if (!hasAction(hud.hits, playlistLink) || onlineRequests != 0) {
        qCritical() << "Spotlight did not show membership from the local Siren playlist";
        return false;
    }
    hud.action(playlistLink);
    if (!waitFor([&] { return music.current["id"] == second["id"]; }) || !hud.closing ||
        !music.directory || music.directory->item["id"] != playlistId || music.player.queue.items() != queue) {
        qCritical() << "Spotlight did not jump into the local Siren playlist";
        return false;
    }

    // 塞壬唱片等在线音源命中音频缓存时，横屏和竖屏应标注为「本地缓存」而非「本地」（#138）。
    music.player.current = second;
    music.player.loading = false;
    music.player.failed = false;
    music.player.cachedPlayback = true;
    music.player.actualQuality = "lossless";
    music.player.state["quality"] = "lossless";
    QJsonObject detailFrame = frame;
    detailFrame["mode"] = "detail";
    detailFrame["detail"] = 1.;
    hud.modal.clear();
    hud.closing = false;
    const auto collectText = [](const QJsonArray &commands) {
        QStringList texts;
        for (const auto &entry : commands) {
            const auto op = entry.toArray();
            if (op.size() >= 2 && (op.at(0) == "text" || op.at(0) == "text-center" || op.at(0) == "text-right")) {
                texts.append(op.at(1).toString());
            }
        }
        return texts;
    };
    // 塞壬唱片源无评论和发现能力，竖屏不应显示对应入口（#140）。
    hud.draw(frame, 520., 13.8);
    const auto navigationTexts = collectText(hud.commands);
    if (hud.state()["discoverAvailable"].toBool() || hasAction(hud.hits, "discover") ||
        navigationTexts.contains(QStringLiteral("发现")) || navigationTexts.contains(QStringLiteral("DISCOVER"))) {
        qCritical() << "Portrait Siren navigation exposed unavailable discover tab (#140)";
        return false;
    }
    hud.draw(detailFrame, 1920., 14.);
    const auto landscapeTexts = collectText(hud.commands);
    if (!landscapeTexts.contains(QStringLiteral("本地缓存")) || landscapeTexts.contains(QStringLiteral("本地"))) {
        qCritical() << "Landscape cached Siren track did not label badge as 本地缓存 (#138)" << landscapeTexts;
        return false;
    }
    hud.draw(detailFrame, 520., 14.2);
    const auto portraitTexts = collectText(hud.commands);
    if (hud.state()["commentsAvailable"].toBool() || hasAction(hud.hits, "music:comments") ||
        portraitTexts.contains(QStringLiteral("评论"))) {
        qCritical() << "Portrait Siren song detail exposed unavailable comments button (#140)";
        return false;
    }
    const bool hasPortraitCached = std::any_of(portraitTexts.cbegin(), portraitTexts.cend(), [](const QString &t) {
        return t.contains(QStringLiteral("· 本地缓存"));
    });
    const bool hasPortraitLegacyLocal = std::any_of(portraitTexts.cbegin(), portraitTexts.cend(), [](const QString &t) {
        return t.endsWith(QStringLiteral("· 本地"));
    });
    if (!hasPortraitCached || hasPortraitLegacyLocal) {
        qCritical() << "Portrait cached Siren track did not label quality as 本地缓存 (#138)" << portraitTexts;
        return false;
    }
    return true;
}

bool checkLegacyMusicSearch(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    const auto album = MusicData::item("album", "63001", "Legacy Search Album", {}, "siren");
    auto track = MusicData::item("song", "63002", "Legacy Search Song", {}, "siren");
    track["albumID"] = album["id"];
    track["duration"] = 120000;
    host.fixture = [&](const QString &route, const QJsonObject &) {
        const auto catalog = QJsonObject{{"songs", QJsonArray{track}}, {"albums", QJsonArray{album}}};
        const auto value = route == "/native/siren/catalog" ? catalog : QJsonObject{};
        return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", value}}}};
    };
    const auto provider = host.preference("provider");
    host.setPreference("provider", "siren");
    MusicLibrary music(&host, content);
    host.setPreference("provider", provider);
    music.refreshArchive();

    HudSceneActions scene;
    scene.mode = [](QString) {};
    NativeHud hud(&host, &glyphs, &music, scene);
    hud.reduced = true;
    const QJsonObject frame{{"mode", "archive"}, {"selected", 0}, {"viewer", false}};
    hud.draw(frame, 1920., 9.);
    hud.openModal("search");
    QElapsedTimer elapsed;
    elapsed.start();
    while (music.sirenCatalogLoading && elapsed.elapsed() < 3000) {
        QCoreApplication::processEvents();
        QThread::msleep(2);
    }

    hud.submitSearchAndPlay("Legacy Search");
    if (music.searchKind != "song" || music.lists[0] != QJsonArray{track} ||
        !music.player.current.isEmpty() || hud.closing) {
        qCritical() << "Legacy Enter did not submit a song search without playback";
        return false;
    }
    hud.draw(frame, 1920., 10.);
    if (hud.state()["aggregateSearch"].toBool() || !hasAction(hud.hits, "music:kind:1")) {
        qCritical() << "Legacy wide search did not show its category tabs";
        return false;
    }
    hud.action("music:kind:1");
    if (music.searchKind != "album" || music.lists[0] != QJsonArray{album}) {
        qCritical() << "Legacy search did not preserve its album search";
        return false;
    }
    return true;
}

bool checkArchiveDetailsAndSortedPagination(const QString &root, const QJsonObject &content) {
    Host host(root, true);
    MusicLibrary music(&host, content);
    const auto waitFor = [](const auto &predicate) {
        QElapsedTimer timer;
        timer.start();
        while (!predicate() && timer.elapsed() < 3000) {
            QCoreApplication::processEvents();
            QThread::msleep(1);
        }
        return predicate();
    };
    // The default provider can be Siren, whose asynchronous startup updates the playlist lane.
    if (!waitFor([&] { return !music.sourceLoading(); })) {
        qCritical() << "The default catalog did not settle before setting up the pagination fixture";
        return false;
    }
    music.provider = music.api.provider = "archive-pagination-fixture";
    music.uid = "pagination-fixture";
    music.hasMore.fill(false);
    music.frame["mode"] = "archive";
    const auto album = MusicData::item("album", "301", "倒序专辑", {}, music.provider);
    const auto track = [&](int id) {
        auto value = song(id);
        value["provider"] = music.provider;
        return value;
    };
    const auto playlist = MusicData::item("playlist", "302", "在线歌单", {}, music.provider);
    music.lists[1] = {track(1)};
    music.lists[2] = {playlist};
    int playlistRequests = 0;
    bool requestedTrackLyrics = false;
    QList<QJsonArray> requestedPages;
    host.fixture = [&](const QString &route, const QJsonObject &parameters) -> QJsonObject {
        const auto argument = parameters["args"].toArray().at(0);
        QJsonArray items;
        if (route.endsWith("/detail") && argument.toObject()["id"] == "301") {
            items = {album, QJsonArray{track(1), track(2)}, QJsonArray{"1", "2", "3", "4"}};
        } else if (route.endsWith("/detail") && argument.toObject()["id"] == "302") {
            ++playlistRequests;
            items = {playlist, QJsonArray{track(5)}, QJsonArray{"5"}};
        } else if (route.endsWith("/songs")) {
            requestedPages.append(argument.toArray());
            items = {track(3), track(4)};
        } else {
            if (route == "/native/archive-pagination-fixture/lyrics" && argument.toObject()["id"] == "5") {
                requestedTrackLyrics = true;
            }
            return {{"body", QJsonObject{{"code", 404}}}};
        }
        return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", items}}}};
    };
    const auto clearFixture = qScopeGuard([&host] { host.fixture = {}; });
    music.refreshArchive();
    if (music.archiveSourceLane() != 1 || !music.openArchiveCollection(playlist, false) ||
        !waitFor([&] { return music.current["id"] == "5"; }) || music.archiveSourceLane() != 2) {
        qCritical() << "Opening an online playlist did not select its track and source lane";
        return false;
    }
    if (!music.openArchiveCollection(album, false, true) || !music.directoryLoading) {
        qCritical() << "Opening a discovered album did not start loading its track list";
        return false;
    }
    music.showDirectoryInfo();
    if (!waitFor([&] { return !music.directoryLoading; }) || !music.directoryInfo ||
        music.current["kind"] != "album" || music.tracks.size() != 2) {
        qCritical() << "Album details were lost while the initial page was loading";
        return false;
    }
    music.returnToDirectory();
    music.setDirectorySort("none", true);
    if (!music.archiveSelectTrack(1, false) || music.current["id"] != "1" ||
        !music.archiveMoveTrack(1, false) || !waitFor([&] { return music.current["id"] == "4"; }) ||
        requestedPages != QList<QJsonArray>{QJsonArray{"3", "4"}}) {
        qCritical() << "Descending pagination did not consume the next source page and wrap in display order"
                    << requestedPages << music.current["id"];
        return false;
    }
    if (!music.openArchiveCollection(playlist, false) ||
        music.current["id"] != "5" || music.directoryLoading || playlistRequests != 1) {
        qCritical() << "Returning to the playlist did not restore its loaded track" << playlistRequests;
        return false;
    }
    music.setDirectorySort("title", true);
    Glyphs glyphs(root);
    NativeHud hud(&host, &glyphs, &music, {});
    hud.draw(QJsonObject{{"mode", "archive"}}, 500, 1.);
    if (getHit(hud.hits, "mobile:playlist-sort")["label"] != QStringLiteral("歌名↓") ||
        !music.archiveSelectColumnAtPosition(0)) {
        qCritical() << "The compact playlist did not expose the descending title sort";
        return false;
    }
    if (!music.openArchiveCollection(playlist, true) ||
        !waitFor([&] { return music.player.current["id"] == "5" && requestedTrackLyrics; }) ||
        playlistRequests != 2) {
        qCritical() << "Playing the restored playlist did not refresh and route lyrics through its own host";
        return false;
    }
    return true;
}

bool checkNeteasePlaylistLoadingAndRetry(const QString &root, Glyphs &glyphs) {
    Host host(root, true);
    const auto content = QJsonDocument::fromJson(host.read("slots.json").toUtf8()).object();
    MusicLibrary music(&host, content);
    music.provider = music.api.provider = "netease";
    music.uid = "playlist-fixture";
    music.frame["mode"] = "archive";
    music.hasMore.fill(false);
    const auto playlist = MusicData::item("playlist", "retry-playlist", "Fixture Playlist", {}, music.provider);
    auto track = song(1);
    track["provider"] = music.provider;
    music.lists[1] = {track};
    music.lists[2] = {playlist};
    int requests = 0;
    host.fixture = [&](const QString &route, const QJsonObject &) -> QJsonObject {
        if (!route.endsWith("/netease/detail")) {
            return {};
        }
        switch (++requests) {
        case 1:
            return {{"body", QJsonObject{{"code", 502}, {"message", "Bad Gateway"}}}};
        case 2:
            return {{"body", QJsonObject{{"code", 503}, {"message", "read ECONNRESET"}}}};
        default:
            return {{"body", QJsonObject{{"code", 200},
                                         {"value", QJsonArray{playlist, QJsonArray{track}, QJsonArray{"1"}}}}}};
        }
    };
    music.refreshArchive();
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    double time = 1.;
    const auto draw = [&](double width) {
        hud.draw(QJsonObject{{"mode", "archive"}, {"viewer", false}}, width, time++, width);
    };
    const auto waitFor = [](const auto &predicate) {
        QElapsedTimer timer;
        timer.start();
        while (!predicate() && timer.elapsed() < 4000) {
            QCoreApplication::processEvents();
            QThread::msleep(1);
        }
        return predicate();
    };
    using State = MusicLibrary::ArchivePlaylistState;
    const auto loading = [&] {
        return music.archivePlaylistState() == State::Loading &&
               hasHudText(hud, QStringLiteral("正在加载歌单…")) &&
               !hasAction(hud.hits, "music:directory-info") && !hasAction(hud.hits, "archive:retry-playlist");
    };
    if (!music.openArchiveCollection(playlist, false)) {
        return false;
    }
    for (const auto width : {1920., 720.}) {
        draw(width);
        if (!loading()) {
            qCritical() << "Cold NetEase playlist did not display only its loading state" << width;
            return false;
        }
    }
    for (const auto expectedRequests : {1, 2}) {
        if (!waitFor([&] { return music.archivePlaylistState() == State::RetryableFailure; }) ||
            requests != expectedRequests) {
            qCritical() << "NetEase gateway or connection-reset failure could not be retried" << requests;
            return false;
        }
        for (const auto width : {1920., 720.}) {
            draw(width);
            if (!hasAction(hud.hits, "archive:retry-playlist") || hasAction(hud.hits, "music:directory-info")) {
                qCritical() << "Retry did not replace the playlist details action" << width;
                return false;
            }
        }
        hud.action("archive:retry-playlist");
        // Repeated clicks on a stale hit must not issue another network request.
        hud.action("archive:retry-playlist");
        draw(1920.);
        if (!loading()) {
            qCritical() << "Retry did not restore the loading state";
            return false;
        }
    }
    if (!waitFor([&] { return music.libraryItems() == QJsonArray{track}; }) || requests != 3 ||
        music.archivePlaylistState() != State::None) {
        qCritical() << "Successful NetEase retry did not restore playlist browsing" << requests;
        return false;
    }
    draw(1920.);
    return hasAction(hud.hits, "music:directory-info") && !hasAction(hud.hits, "archive:retry-playlist");
}

bool checkArchivePlaylistCache(const QString &root, const QJsonObject &content) {
    const auto waitFor = [](const auto &predicate) {
        QElapsedTimer timer;
        timer.start();
        while (!predicate() && timer.elapsed() < 3000) {
            QCoreApplication::processEvents();
            QThread::msleep(1);
        }
        return predicate();
    };
    Host host(root, true);
    MusicLibrary music(&host, content);
    // Drain the default provider's initial catalog request before installing another provider's fixture.
    if (!waitFor([&] { return !music.sirenCatalogLoading; })) {
        qCritical() << "The default catalog request was still pending before archive cache setup";
        return false;
    }
    music.provider = music.api.provider = "archive-cache-fixture";
    music.uid = "cache-fixture";
    music.frame["mode"] = "archive";
    music.hasMore.fill(false);
    const auto track = [&](int id) {
        auto item = song(id);
        item["provider"] = music.provider;
        item["cover"] = "file:///rhine-offline/archive-cover.png";
        return item;
    };
    const auto playlist = [&](const QString &id) {
        auto item = MusicData::item("playlist", id, id, {}, music.provider);
        item["trackCount"] = 3;
        return item;
    };
    const auto fresh = playlist("fresh");
    const auto stale = playlist("stale");
    const auto paging = playlist("paging");
    const auto sameOrder = playlist("same-order");
    const auto coldFirst = playlist("cold-first");
    const auto coldSkipped = playlist("cold-skipped");
    const auto coldLast = playlist("cold-last");
    music.lists[1] = {track(1)};
    music.lists[2] = {fresh, stale, paging, sameOrder, coldFirst, coldSkipped, coldLast};
    auto session = music.sessionState();
    const auto now = QDateTime::currentMSecsSinceEpoch();
    const auto yesterday = now - 24 * 60 * 60 * 1000LL;
    session["archiveCollections"] = QJsonObject{
        {fresh["key"].toString(), QJsonObject{{"fetchedMs", now}, {"trackCount", 3}, {"detail", fresh},
                                              {"songs", QJsonArray{track(2)}}, {"ids", QJsonArray{"2"}}}},
        {stale["key"].toString(), QJsonObject{{"fetchedMs", yesterday}, {"trackCount", 1}, {"detail", stale},
                                              {"songs", QJsonArray{track(3)}}, {"ids", QJsonArray{"3"}}}},
        {paging["key"].toString(), QJsonObject{{"fetchedMs", yesterday}, {"trackCount", 3}, {"detail", paging},
                                               {"songs", QJsonArray{track(4), track(5)}},
                                               {"ids", QJsonArray{"4", "5", "6"}}}},
        {sameOrder["key"].toString(), QJsonObject{{"fetchedMs", yesterday}, {"trackCount", 3},
                                                  {"detail", sameOrder}, {"songs", QJsonArray{track(9)}},
                                                  {"ids", QJsonArray{"9", "10", "11"}}}}};
    if (!music.restoreSessionState(session)) {
        return false;
    }

    QStringList detailsRequested;
    QList<QJsonArray> pagesRequested;
    bool requestedTrackLyrics = false;
    int staleStatus = 503;
    int freshTrack = 8;
    host.fixture = [&](const QString &route, const QJsonObject &params) {
        const auto args = params["args"].toArray();
        QJsonArray result;
        if (route.endsWith("/detail")) {
            auto item = args.at(0).toObject();
            const auto id = item["id"].toString();
            detailsRequested.append(id);
            if (id == "stale") {
                return QJsonObject{{"body", QJsonObject{{"code", staleStatus}, {"message", "夹具读取失败"}}}};
            }
            if (id == "paging") {
                // 校验在途时允许按旧快照补页。新顺序生效后，旧页响应不得覆盖它。
                music.loadDirectoryPage();
                result = {item, QJsonArray{track(5)}, QJsonArray{"5", "7"}};
            } else if (id == "same-order") {
                music.loadDirectoryPage();
                result = {item, QJsonArray{track(9), track(10)}, QJsonArray{"9", "10", "11"}};
            } else if (id == "fresh") {
                result = {item, QJsonArray{track(freshTrack)}, QJsonArray{QString::number(freshTrack)}};
            } else {
                result = {item, QJsonArray{track(8)}, QJsonArray{"8"}};
            }
        } else if (route.endsWith("/songs")) {
            const auto ids = args.at(0).toArray();
            pagesRequested.append(ids);
            if (ids == QJsonArray{"6"}) {
                result = {track(6)};
            } else if (ids == QJsonArray{"7"}) {
                result = {track(7)};
            } else if (ids == QJsonArray{"10", "11"}) {
                result = {track(10), track(11)};
            }
        } else {
            if (route == "/native/archive-cache-fixture/lyrics" && args.at(0).toObject()["id"] == "3") {
                requestedTrackLyrics = true;
            }
            return QJsonObject{{"body", QJsonObject{{"code", 404}, {"message", "未配置测试响应"}}}};
        }
        return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", result}}}};
    };
    const auto clearFixture = qScopeGuard([&host] { host.fixture = {}; });
    music.refreshArchive();
    if (!music.sessionState()["archiveCollections"].toObject().contains(stale["key"].toString()) ||
        !music.openArchiveCollection(stale, true) || music.directoryLoading || music.current["id"] != "3" ||
        !waitFor([&] { return music.player.current["id"] == "3" && requestedTrackLyrics; }) ||
        !music.openArchiveCollection(fresh, false) || music.directoryLoading || music.current["id"] != "2" ||
        !music.openArchiveCollection(paging, false) || music.current["id"] != "4" ||
        music.directoryLoading || detailsRequested != QStringList{"stale"} || !music.archiveSelectTrack(1, false)) {
        qCritical() << "Archive snapshots did not restore while the explicitly played playlist refreshed"
                    << detailsRequested;
        return false;
    }
    const QJsonArray refreshedIds{"5", "7"};
    const QJsonArray refreshedTracks{track(5), track(7)};
    if (!waitFor([&] {
            return requestedTrackLyrics && !music.directoryLoading && music.directory->ids == refreshedIds &&
                   music.libraryItems() == refreshedTracks;
        }) ||
        detailsRequested != QStringList{"stale", "paging"} ||
        pagesRequested != QList<QJsonArray>{QJsonArray{"6"}, QJsonArray{"7"}} ||
        music.current["id"] != "5" || music.player.current["id"] != "3" ||
        !music.archiveSelectTrack(1, false) || !waitFor([&] { return music.current["id"] == "7"; })) {
        qCritical() << "Archive playlist refresh did not isolate the old page" << detailsRequested
                    << pagesRequested << music.directoryLoading << music.current["id"] << requestedTrackLyrics;
        return false;
    }

    if (!music.openArchiveCollection(sameOrder, false) ||
        !waitFor([&] { return detailsRequested.contains("same-order") && music.libraryItems().size() == 3; }) ||
        music.directoryLoading || music.directory->cursor != 3) {
        qCritical() << "Archive refresh advanced the pagination cursor twice" << pagesRequested;
        return false;
    }
    if (!music.openArchiveCollection(stale, false) || music.current["id"] != "3" ||
        !waitFor([&] { return music.status.startsWith("读取失败"); }) ||
        music.current["id"] != "3" || music.directoryLoading ||
        detailsRequested != QStringList{"stale", "paging", "same-order", "stale"}) {
        qCritical() << "A temporary refresh failure discarded the archive snapshot" << detailsRequested;
        return false;
    }
    staleStatus = 403;
    if (!music.openArchiveCollection(fresh, false) || !music.openArchiveCollection(stale, false) ||
        !waitFor([&] { return music.libraryItems().isEmpty(); }) ||
        music.sessionState()["archiveCollections"].toObject().contains(stale["key"].toString())) {
        qCritical() << "A denied playlist retained its archive snapshot" << detailsRequested;
        return false;
    }
    const bool loadedLatest = music.openArchiveCollection(coldFirst, false) && music.directoryLoading &&
        music.openArchiveCollection(coldSkipped, false) && music.directoryLoading &&
        music.openArchiveCollection(coldLast, false) && music.directoryLoading &&
        waitFor([&] { return music.current["id"] == "8" && !music.directoryLoading; });
    const QStringList expected{"stale", "paging", "same-order", "stale", "stale", "cold-first", "cold-last"};
    if (!loadedLatest || detailsRequested != expected) {
        qCritical() << "Archive loaded a superseded selection or missed the final selection"
                    << detailsRequested;
        return false;
    }
    if (!music.openArchiveCollection(fresh, false) || music.current["id"] != "2") {
        return false;
    }
    music.showDirectoryInfo();
    if (!music.directoryInfo || !waitFor([&] { return music.directory->ids == QJsonArray{"8"}; }) ||
        detailsRequested != expected + QStringList{"fresh"}) {
        qCritical() << "Viewing playlist details did not refresh an otherwise fresh snapshot";
        return false;
    }
    freshTrack = 12;
    music.playDirectory();
    if (!waitFor([&] { return music.player.current["id"] == "12"; }) ||
        detailsRequested != expected + QStringList{"fresh", "fresh"}) {
        qCritical() << "Playing a playlist did not use the newly refreshed tracks" << detailsRequested;
        return false;
    }
    if (!music.openArchiveCollection(sameOrder, false) || !music.archiveSelectTrack(1, false) ||
        music.current["id"] != "10" || !music.playSelectedArchiveTrack() ||
        !waitFor([&] { return music.player.current["id"] == "10"; }) ||
        detailsRequested != expected + QStringList{"fresh", "fresh", "same-order"}) {
        qCritical() << "Confirming another playlist did not refresh it and keep the selected track"
                    << detailsRequested;
        return false;
    }
    return true;
}

bool checkDesktopArchiveColumns(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    MusicLibrary music(&host, content);
    music.provider = hudTestProvider();
    music.api.provider = music.provider;
    music.uid = "archive-fixture";
    music.hasMore.fill(false);
    const auto makeTrack = [&](int id) {
        auto value = song(id);
        value["provider"] = music.provider;
        return value;
    };
    const QJsonArray tracks{makeTrack(1), makeTrack(2), makeTrack(3)};
    QJsonArray pagedTracks;
    for (int i = 1; i <= 13; ++i) {
        pagedTracks.append(makeTrack(i));
    }
    const auto saved = MusicData::item("playlist", "10", "常驻歌单", "", music.provider);
    const auto discovered = MusicData::item("playlist", "11", "发现歌单", "", music.provider);
    const auto nextDiscovery = MusicData::item("playlist", "12", "另一个发现歌单", "", music.provider);
    const auto emptyPlaylist = MusicData::item("playlist", "18", "空歌单", "", music.provider);
    const auto pagedPlaylist = MusicData::item("playlist", "19", "分页歌单", "", music.provider);
    music.lists[0] = tracks;
    music.lists[1] = tracks;
    music.lists[2] = {saved};
    music.lists[3] = {saved};
    music.lists[4] = {};
    music.player.current = tracks.first().toObject();
    music.player.queue.replace(tracks);
    music.frame["mode"] = "archive";
    int pageRequests = 0;
    QStringList overviewRequests;
    host.fixture = [&](QString route, QJsonObject parameters) {
        if (route.endsWith("/detail")) {
            const auto item = parameters["args"].toArray().first().toObject();
            const int id = item["id"].toString().toInt();
            if (item["kind"] == "playlist" && id >= 13 && id <= 17) {
                overviewRequests.append(item["id"].toString());
            }
            if (item["kind"] == "playlist" && item["id"] == "18") {
                const QJsonValue value = QJsonArray{item, QJsonArray{}, QJsonArray{}};
                return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", value}}}};
            }
            if (item["kind"] == "playlist" && item["id"] == "19") {
                QJsonArray ids;
                for (int i = 1; i <= 16; ++i) {
                    ids.append(QString::number(i));
                }
                const QJsonValue value = QJsonArray{item, pagedTracks, ids};
                return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", value}}}};
            }
            QJsonArray ids{"1", "2", "3"};
            if (item["id"] == "12") {
                ids.append("unavailable");
            }
            QJsonValue value = QJsonArray{item, tracks, ids};
            return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", value}}}};
        }
        if (route.endsWith("/songs")) {
            ++pageRequests;
            QJsonArray values;
            for (const auto &id : parameters["args"].toArray().at(0).toArray()) {
                const int index = id.toString().toInt();
                if (index >= 1 && index <= 16) {
                    values.append(makeTrack(index));
                }
            }
            return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", values}}}};
        }
        return QJsonObject{{"body", QJsonObject{{"code", 404}, {"message", "fixture"}}}};
    };
    int playRequests = 0;
    QObject::connect(&music.player, &MusicPlayer::playbackStarting, &music,
                     [&] { ++playRequests; });
    music.refreshArchive();
    const auto waitFor = [](const auto &predicate) {
        QElapsedTimer timer;
        timer.start();
        while (!predicate() && timer.elapsed() < 3000) {
            QCoreApplication::processEvents();
            QThread::msleep(1);
        }
        return predicate();
    };
    if (!waitFor([&] { return music.archiveColumns().size() == 2 && music.current["id"] == "1"; }) ||
        !music.archiveSelectTrack(1, false) || !music.archiveMoveColumn(1) ||
        !music.archiveSelectColumnAtPosition(0) || music.current["id"] != "2" || playRequests != 0) {
        qCritical() << "Permanent columns did not flatten or remember their selected tracks";
        return false;
    }
    music.frame["mode"] = "detail";
    music.current = makeTrack(91);
    music.wantsSongDetails = true;
    music.lists[1].append(makeTrack(91));
    music.changed();
    if (!waitFor([&] { return music.libraryItems().size() == 4; }) ||
        music.current["id"] != "91" || !music.wantsSongDetails) {
        qCritical() << "Refreshing favorites replaced the song being inspected";
        return false;
    }
    music.frame["mode"] = "archive";
    music.lists[1] = tracks;
    music.changed();
    if (!waitFor([&] { return music.libraryItems().size() == tracks.size(); })) {
        return false;
    }
    if (!music.openArchiveCollection(discovered, false, true) ||
        !music.openArchiveCollection(nextDiscovery, false, true) ||
        music.archiveColumns().size() != 3 || music.archiveColumnPosition() != 2 ||
        music.libraryName() != nextDiscovery["title"].toString() || !music.archiveHasReturn() ||
        playRequests != 0) {
        qCritical() << "Discovery did not replace its remote column without playing";
        return false;
    }
    const QJsonArray result{tracks.at(2), tracks.at(0), tracks.at(1)};
    if (!music.openArchiveSnapshot("检索 · 曲目", result, result.at(1).toObject(), true) ||
        music.archiveColumns().size() != 4 || music.archiveColumnPosition() != 3 ||
        music.libraryItems() != result || music.archiveTrackIndex() != 1 || playRequests != 1 ||
        music.player.current["id"] != "1" || !music.archiveBack() || music.archiveColumnPosition() != 2 ||
        !music.archiveSelectColumnAtPosition(0) || music.current["id"] != "2" || playRequests != 1 ||
        !music.sessionState()["directories"].toArray().isEmpty()) {
        qCritical() << "Search did not jump and play its ordered snapshot or restore the origin";
        return false;
    }
    HudSceneActions scene;
    scene.mode = [](QString) {};
    scene.theme = [](bool) {};
    NativeHud hud(&host, &glyphs, &music, scene);
    const QJsonObject archive{{"mode", "archive"}, {"selected", 0}, {"detail", 1}, {"viewer", false}};
    const QJsonObject lyricsFrame{{"mode", "detail"}, {"selected", 0}, {"detail", 1}, {"viewer", false}};
    music.keyword = "第二次检索";
    music.lists[0] = result;
    hud.action("player:lyrics");
    hud.openModal("search");
    hud.query = music.keyword;
    hud.reduced = true;
    hud.draw(lyricsFrame, 1920, 52.0);
    hud.action("music:result:0:-1");
    if (!hud.lyricsMode || !music.followPlaybackForLyrics || hud.closing) {
        qCritical() << "An unavailable search result exited the lyrics page";
        return false;
    }
    if (!hasAction(hud.hits, "music:search-play:0:0")) {
        qCritical() << "Desktop search row has no direct playback action";
        return false;
    }
    hud.action("music:search-play:0:0");
    if (hud.lyricsMode || music.followPlaybackForLyrics || !hud.closing ||
        music.archiveColumns().size() != 4 || music.archiveColumnPosition() != 3 ||
        music.current["id"] != "3" || playRequests != 2) {
        qCritical() << "Direct search playback did not exit lyrics and replace the search snapshot";
        return false;
    }
    hud.modal.clear();
    hud.closing = false;
    hud.action("player:lyrics");
    hud.openModal("search");
    hud.query = music.keyword;
    hud.reduced = true;
    hud.draw(lyricsFrame, 1920, 53.0);
    hud.action("music:result:0:2");
    music.player.changed();
    if (hud.lyricsMode || music.followPlaybackForLyrics || !hud.closing ||
        !music.archiveViewing() || music.archiveColumnPosition() != 3 ||
        music.libraryItems() != result || music.archiveTrackIndex() != 2 || music.current["id"] != "2" ||
        music.directory->item["title"] != QStringLiteral("检索 · 第二次检索") || playRequests != 2) {
        qCritical() << "Selecting a search result did not exit lyrics and keep the selected archive track";
        return false;
    }
    hud.modal.clear();
    hud.closing = false;
    hud.action("music:play");
    if (music.player.current["id"] != "2" || playRequests != 3) {
        qCritical() << "Playing from the search playlist selected the wrong track";
        return false;
    }
    const auto elsewhere = MusicData::item("album", "999", "未收藏的专辑", "", music.provider);
    music.enterDirectory(elsewhere);
    if (music.archiveViewing() || !music.directoryInfo || music.current["id"] != "999") {
        qCritical() << "An unfavorited album bypassed its detail view";
        return false;
    }
    music.returnToDirectory();
    if (!music.archiveViewing() || music.archiveColumnPosition() != 3 ||
        music.current["id"] != "2" || playRequests != 3) {
        qCritical() << "Returning from an unfavorited album lost the active search column";
        return false;
    }
    if (!music.archiveMoveColumn(1) || music.archiveColumnPosition() != 0 ||
        !music.archiveMoveColumn(-1) || music.archiveColumnPosition() != 3 || playRequests != 3) {
        qCritical() << "Archive columns did not wrap across the temporary column gap";
        return false;
    }
    if (!music.archiveCommitTrackTarget(3, false) || music.archiveTrackIndex() != 0 ||
        !music.archiveMoveTrack(-1, false) || music.archiveTrackIndex() != 2 ||
        music.archiveCommitTrackTarget(8, true) || playRequests != 3) {
        qCritical() << "Archive tracks did not wrap silently to the selected track";
        return false;
    }
    if (!music.archiveMoveColumn(-1) || music.archiveColumnPosition() != 2 ||
        !waitFor([&] { return music.libraryItems().size() == 3; }) || !music.archiveTrackHasMore() ||
        !music.archiveMoveTrack(-1, false) || music.archiveTrackIndex() != 2 || pageRequests != 0 ||
        !music.archiveMoveTrack(1, true) ||
        !waitFor([&] { return music.archiveTrackIndex() == 0 && playRequests == 4; }) ||
        music.archiveTrackHasMore() || pageRequests != 1) {
        qCritical() << "Archive track looping did not page and wrap exactly once at the forward edge";
        return false;
    }
    hud.draw(archive, 1920, 55.);
    const auto hasText = [&](const QString &name) {
        return std::any_of(hud.commands.cbegin(), hud.commands.cend(), [&](const QJsonValue &value) {
            const auto command = value.toArray();
            return command.at(0) == "text" && command.at(1) == name;
        });
    };
    const bool iPad = PlatformFeatures::isIPad();
    if (!hasText("孤星模式") || !hasText(iPad ? "显示列表" : "Tab") ||
        hasAction(hud.hits, "archive:tab-mode") != iPad ||
        hasAction(hud.hits, "column-next")) {
        qCritical() << "Archive mode control does not match the platform";
        return false;
    }
    if (iPad) {
        hud.action("archive:tab-mode");
        hud.draw(archive, 1920, 55.);
        if (!hud.trackListMode || !hasText("隐藏列表") || !hasAction(hud.hits, "archive:tab-mode")) {
            qCritical() << "Archive mode control did not show the track list";
            return false;
        }
        hud.action("archive:tab-mode");
        if (hud.trackListMode) {
            qCritical() << "Archive mode control did not restore the rack view";
            return false;
        }
    }
    const int started = playRequests;
    const auto nextTrackKey = RHINE_MOBILE ? "ArrowDown" : "ArrowRight";
    const auto previousTrackKey = RHINE_MOBILE ? "ArrowUp" : "ArrowLeft";
    const auto nextCollectionKey = RHINE_MOBILE ? "ArrowLeft" : "ArrowDown";
    const auto previousCollectionKey = RHINE_MOBILE ? "ArrowRight" : "ArrowUp";
    if (ArchiveKeyboard::collectionStep(u"ArrowUp", true, true) != 1 ||
        ArchiveKeyboard::collectionStep(u"ArrowDown", true, true) != -1) {
        qCritical() << "Gamepad collection navigation changed with the keyboard mapping";
        return false;
    }
    hud.key(nextTrackKey, false);
    if (music.archiveTrackIndex() != 1 || playRequests != started) {
        qCritical() << "Keyboard browsing started playback with the direct-play preference off";
        return false;
    }
    hud.key(previousTrackKey, false);
    hud.key("Enter", false);
    if (music.archiveTrackIndex() != 0 || playRequests != started) {
        qCritical() << "Enter did not respect the detail autoplay preference";
        return false;
    }
    hud.skipDetailOnSwitch = true;
    host.preferenceChanged("archive-track-key-action", "preview");
    hud.key("PageDown", false);
    const bool pageDown = music.archiveTrackIndex() == 2 && playRequests == started;
    hud.key("PageDown", false);
    const bool pageDownWrap = music.archiveTrackIndex() == 1 && playRequests == started;
    hud.key("PageUp", false);
    const bool pageUpWrap = music.archiveTrackIndex() == 2 && playRequests == started;
    hud.key("PageUp", false);
    const bool pageUp = music.archiveTrackIndex() == 0 && playRequests == started;
    host.preferenceChanged("archive-track-key-action", "play");
    hud.key("PageDown", false);
    hud.key("PageUp", false);
    const bool pagingIgnoredPlayPreset =
        music.archiveTrackIndex() == 0 && playRequests == started;
    hud.key(previousTrackKey, false);
    const bool previous = music.archiveTrackIndex() == 2 && playRequests == started + 1;
    hud.key(nextTrackKey, false);
    const bool next = music.archiveTrackIndex() == 0 && playRequests == started + 2;
    hud.key("Enter", false);
    const bool enterPlays = playRequests == started + 3;
    if (!pageDown || !pageDownWrap || !pageUpWrap || !pageUp || !pagingIgnoredPlayPreset || !previous ||
        !next || !enterPlays) {
        qCritical() << "Archive keyboard paging or single-track playback did not follow the key actions";
        return false;
    }
    hud.skipDetailOnSwitch = false;
    const int beforeHomePreview = playRequests;
    hud.key("PageDown", false);
    const bool homePreviewMoved =
        music.archiveTrackIndex() == 2 && playRequests == beforeHomePreview;
    hud.key("Home", false);
    const bool homePreview = homePreviewMoved && music.archiveTrackIndex() == 0 &&
                             playRequests == beforeHomePreview;
    hud.skipDetailOnSwitch = true;
    hud.key("PageDown", false);
    const int beforeHomePlay = playRequests;
    const bool homePlayFromSecond = music.archiveTrackIndex() == 2;
    hud.key("Home", false);
    const bool homePlaysFirst = homePlayFromSecond && music.archiveTrackIndex() == 0 &&
                                playRequests == beforeHomePlay + 1;
    hud.skipDetailOnSwitch = false;
    if (!homePreview || !homePlaysFirst) {
        qCritical() << "Home did not return to the first archive track";
        return false;
    }
    const auto items = music.libraryItems();
    if (items.isEmpty()) {
        qCritical() << "Archive fixture unexpectedly has no tracks";
        return false;
    }
    const int lastTrack = int(items.size()) - 1;
    const auto firstId = items.at(0).toObject()["id"].toString();
    const auto lastId = items.at(lastTrack).toObject()["id"].toString();
    const auto atTrack = [&](int index, const QString &id) {
        return music.archiveTrackIndex() == index && music.current["id"] == id;
    };
    // 每次按键前后分别记录播放请求数：预览不变、播放恰好 +1，确认单次按键只触发一次。
    const int afterHomePlay = playRequests;
    hud.key("Home", false);
    const bool homeAtFirst = atTrack(0, firstId) && playRequests == afterHomePlay;
    hud.key("End", false);
    const bool endPreview = atTrack(lastTrack, lastId) && playRequests == afterHomePlay;
    hud.key("End", false);
    const bool endAtLast = atTrack(lastTrack, lastId) && playRequests == afterHomePlay;
    hud.key("Home", false);
    const bool homeAgain = atTrack(0, firstId) && playRequests == afterHomePlay;
    hud.skipDetailOnSwitch = true;
    const int beforeEndPlay = playRequests;
    hud.key("End", false);
    const bool endPlaysLast = atTrack(lastTrack, lastId) && playRequests == beforeEndPlay + 1;
    const int beforeEndReplay = playRequests;
    hud.key("End", false);
    const bool endReplaysLast = atTrack(lastTrack, lastId) && playRequests == beforeEndReplay + 1;
    const int beforeHomePlayAgain = playRequests;
    hud.key("Home", false);
    const bool homePlaysFirstAgain = atTrack(0, firstId) && playRequests == beforeHomePlayAgain + 1;
    hud.skipDetailOnSwitch = false;
    if (!homeAtFirst || !endPreview || !endAtLast || !homeAgain || !endPlaysLast || !endReplaysLast ||
        !homePlaysFirstAgain) {
        qCritical() << "Home / End did not reach or stay at the archive boundaries";
        return false;
    }
    const int beforeRestoreHome = playRequests;
    hud.key("Home", false);
    if (!atTrack(0, firstId) || playRequests != beforeRestoreHome) {
        qCritical() << "Home did not restore the first archive track after End";
        return false;
    }
    auto zoom = archive;
    zoom["archiveOverview"] = .4;
    hud.draw(zoom, 1920, 55.1);
    const bool translated = std::any_of(hud.commands.cbegin(), hud.commands.cend(), [](const QJsonValue &value) {
        const auto command = value.toArray();
        return command.at(0) == "translate" && command.at(1).toDouble() < -1;
    });
    zoom["archiveOverview"] = 1.;
    hud.setArchiveOverviewSelection(music.archiveColumnPosition());
    hud.draw(zoom, 1920, 55.2);
    if (!translated || hasText("Tab") || hasText("选择歌单") || hasAction(hud.hits, "settings") ||
        !hasText("选择专辑") || !hasAction(hud.hits, "archive:overview:albums") ||
        !hasAction(hud.hits, "archive:overview:playlists") || !hasText("← 返回") || !hasAction(hud.hits, "archive:overview:cancel") ||
        !hasAction(hud.hits, "archive:overview:confirm") || hasAction(hud.hits, "archive:overview:panel") ||
        hasAction(hud.hits, "archive:overview:select:" + QString::number(music.archiveColumnPosition()))) {
        qCritical() << "Archive HUD did not remove the 2D right-hand index list or keep overview actions";
        return false;
    }
    hud.setArchiveOverviewSelection(std::nullopt);

    auto collections = music.lists[2];
    for (const auto id : {"13", "14", "15", "16", "17"}) {
        collections.append(MusicData::item("playlist", id, id, "", music.provider));
    }
    music.lists[2] = collections;
    music.changed();
    if (!waitFor([&] { return music.archiveColumns().size() == 9; })) {
        return false;
    }
    const auto coldColumn = [&](int position) {
        const auto column = music.archiveColumns().at(position);
        return !column.loading && column.songs.isEmpty();
    };
    for (int position = 2; position <= 6; ++position) {
        if (!coldColumn(position)) {
            qCritical() << "Idle archive fetched a collection without opening or previewing it";
            return false;
        }
    }
    const auto processFor = [&](int milliseconds) {
        QElapsedTimer timer;
        timer.start();
        waitFor([&] { return timer.elapsed() >= milliseconds; });
    };
    for (const int position : {2, 4, 5}) {
        music.prefetchArchiveOverview(position);
        music.changed();
        processFor(120);
    }
    if (!overviewRequests.isEmpty() || !coldColumn(2) || !coldColumn(3) || !coldColumn(4) ||
        !coldColumn(5) || !coldColumn(6)) {
        qCritical() << "Brief preview positions triggered archive fetches" << overviewRequests;
        return false;
    }
    const int originalPosition = music.archiveColumnPosition();
    if (!music.archiveSelectColumnAtPosition(6) || !music.archiveColumns().at(6).loading ||
        !waitFor([&] { return !music.archiveColumns().at(6).loading; }) ||
        !music.archiveSelectColumnAtPosition(originalPosition)) {
        qCritical() << "Confirming a column did not start its request without the preview dwell";
        return false;
    }
    // Cancel a new, unconfirmed preview as well. Neither old preview may enqueue any neighbours.
    music.prefetchArchiveOverview(5);
    music.prefetchArchiveOverview(std::nullopt);
    processFor(340);
    if (overviewRequests != QStringList{QStringLiteral("17")} || !coldColumn(5)) {
        qCritical() << "An abandoned preview still requested a collection" << overviewRequests;
        return false;
    }
    music.prefetchArchiveOverview(3);
    if (!waitFor([&] { return !coldColumn(2) && !coldColumn(3) && !coldColumn(4) &&
                             !music.archiveColumns().at(4).loading; }) ||
        !coldColumn(5) || overviewRequests != QStringList{"17", "14", "13", "15"}) {
        qCritical() << "Settled preview did not fetch only focus and adjacent columns" << overviewRequests;
        return false;
    }
    music.prefetchArchiveOverview(std::nullopt);

    const QJsonObject detail{{"mode", "detail"}, {"selected", 0}, {"detail", 1}, {"viewer", false}};
    music.frame = detail;
    hud.draw(detail, 1920, 56.);
    const int detailColumn = music.archiveColumnPosition();
    const int detailPlayRequests = playRequests;
    hud.key(nextTrackKey, false);
    if (music.current["id"] != "2" || music.player.current["id"] != "2" ||
        music.frame["mode"] != "detail" || playRequests != detailPlayRequests + 1) {
        qCritical() << "Next-track key did not select, play, and stay in song detail";
        return false;
    }
    hud.lyricsMode = true;
    hud.draw(detail, 1920, 56.1);
    hud.key(previousTrackKey, false);
    if (!hud.lyricsMode || music.current["id"] != "1" || music.player.current["id"] != "1" ||
        music.frame["mode"] != "detail" || playRequests != detailPlayRequests + 2) {
        qCritical() << "Previous-track key did not retain lyrics mode during playback";
        return false;
    }
    const auto playingFolder = music.directory;
    const auto otherSnapshot = makeTrack(97);
    if (!music.openArchiveSnapshot("Replaced discovery", {otherSnapshot}, otherSnapshot, false, true) ||
        !music.archiveCanReturnToPlaybackSource() || music.archiveSelectionIsPlaybackSource() ||
        !music.archiveReturnToPlaybackSource() || music.directory != playingFolder || music.current["id"] != "1") {
        qCritical() << "Returning to playback did not restore a replaced discovery column";
        return false;
    }

    music.frame = detail;
    hud.draw(detail, 1920, 56.2);
    hud.key(nextCollectionKey, false);
    if (hud.lyricsMode || music.frame["mode"] != "archive" ||
        music.archiveColumnPosition() != detailColumn + 1 || playRequests != detailPlayRequests + 2) {
        qCritical() << "Next-collection key did not leave lyrics and preserve playback";
        return false;
    }
    hud.draw(archive, 1920, 56.3);
    hud.key(previousCollectionKey, false);
    if (music.archiveColumnPosition() != detailColumn || playRequests != detailPlayRequests + 2) {
        qCritical() << "Previous-collection key did not move back and preserve playback";
        return false;
    }
    music.frame = detail;
    music.current = saved;
    music.directoryInfo = true;
    music.followPlayback(makeTrack(92), false);
    if (music.current != saved || !music.directoryInfo) {
        qCritical() << "Automatic track advance replaced a playlist detail";
        return false;
    }
    music.followPlayback(makeTrack(92), true);
    if (music.current["id"] != "92" || music.directoryInfo || !music.archiveViewing() ||
        !music.directory || music.directory->item["key"] != "playback:queue") {
        qCritical() << "Explicit song detail outside the archive did not use a playback queue slot";
        return false;
    }

    music.archiveSelectColumnAtPosition(4);
    hud.draw(archive, 1920, 57.);
    host.preferenceChanged("archive-column-key-action", "play");
    const int beforeAlbum = playRequests;
    hud.key(nextCollectionKey, false);
    if (!waitFor([&] { return playRequests == beforeAlbum + 1; }) ||
        music.archiveColumnPosition() != 5 || !music.archiveSelectionIsPlaybackSource() ||
        music.archiveTrackIndex() != 0 || music.player.current["id"] != "1") {
        qCritical() << "Album arrow did not start the first track of the newly loaded column";
        return false;
    }
    host.preferenceChanged("archive-track-key-action", "details");
    hud.key(nextTrackKey, false);
    if (music.frame["mode"] != "detail" || music.current["id"] != "2" || playRequests != beforeAlbum + 1) {
        qCritical() << "Track details implicitly started playback";
        return false;
    }
    hud.draw(detail, 1920, 58.);
    host.preferenceChanged("archive-track-key-action", "preview");
    hud.key(nextTrackKey, false);
    if (music.frame["mode"] != "archive" || music.current["id"] != "3" ||
        music.player.current["id"] != "1" || playRequests != beforeAlbum + 1) {
        qCritical() << "Track preview from details changed playback";
        return false;
    }
    // 切换方向键布局后，上下键应切歌、左右键应切换专辑/歌单。
    host.preferenceChanged("archive-arrow-keys", "vertical-tracks");
    host.preferenceChanged("archive-column-key-action", "preview");
    hud.draw(archive, 1920, 58.2);
    hud.key("ArrowUp", false);
    if (music.current["id"] != "2") {
        qCritical() << "ArrowUp did not move to previous track in vertical-tracks layout";
        return false;
    }
    const int swappedColumn = music.archiveColumnPosition();
    hud.key("ArrowRight", false);
    if (music.archiveColumnPosition() != swappedColumn - 1) {
        qCritical() << "ArrowRight did not move to previous collection in vertical-tracks layout";
        return false;
    }
    hud.key("ArrowLeft", false);
    if (music.archiveColumnPosition() != swappedColumn) {
        qCritical() << "ArrowLeft did not return to collection in vertical-tracks layout";
        return false;
    }
    hud.key("ArrowDown", false);
    if (music.current["id"] != "3") {
        qCritical() << "ArrowDown did not move to next track in vertical-tracks layout";
        return false;
    }
    host.preferenceChanged("archive-column-key-action", "play");
    host.preferenceChanged("archive-arrow-keys", "vertical-collections");
    const int originColumn = music.archiveColumnPosition();
    const auto discoveryPosition = int(music.archiveColumns().size()) - 3;
    const auto discovery = music.archiveColumns().at(discoveryPosition);
    const auto queue = music.player.queue.items();
    music.frame = detail;
    if (!waitFor([&] { return !music.detailLoading; })) {
        return false;
    }
    hud.draw(detail, 1920, 59.);
    if constexpr (PlatformFeatures::PagedSongDetail) {
        const auto albumTab = getHit(hud.hits, "tab:history");
        if (albumTab.isEmpty()) {
            qCritical() << "The song detail does not expose its album tab";
            return false;
        }
        hud.action(albumTab["action"].toString());
        hud.draw(detail, 1920, 59.25);
    }
    const auto openAlbum = getHit(hud.hits, "music:open-album");
    if (openAlbum.isEmpty() || openAlbum["width"].toDouble() <= 0 || openAlbum["height"].toDouble() <= 0) {
        qCritical() << "The song detail does not expose the action that opens the album in the library";
        return false;
    }
    hud.action(openAlbum["action"].toString());
    const auto albumColumn = music.archiveColumns().last();
    if (albumColumn.key != "archive:album" || albumColumn.kind != "album" ||
        albumColumn.position != music.archiveColumnPosition() || music.frame["mode"] != "archive" ||
        !waitFor([&] { return !music.directoryLoading && music.libraryItems() == tracks; }) ||
        music.directory->item["id"] != "42" || music.player.queue.items() != queue ||
        playRequests != beforeAlbum + 1 || music.archiveColumns().at(discoveryPosition).songs != discovery.songs) {
        qCritical() << "Opening a song album did not use a separate archive column with a return path";
        return false;
    }
    hud.draw(archive, 1920, 59.5);
    const auto albumInfo = getHit(hud.hits, "music:directory-info");
    if (albumInfo["x"] != 59 || albumInfo["label"] != "查看专辑详情" ||
        getHit(hud.hits, "archive:play-selection")["label"] != "播放该专辑") {
        return false;
    }
    hud.action(albumInfo["action"].toString());
    if (!music.directoryInfo || music.current["kind"] != "album" || music.current["id"] != "42" ||
        playRequests != beforeAlbum + 1 || music.player.queue.items() != queue) {
        qCritical() << "The archive album link should open its details without starting playback";
        return false;
    }
    music.returnToDirectory();
    if (!music.archiveBack() || music.archiveColumnPosition() != originColumn || music.current["id"] != "3") {
        return false;
    }
    const int beforeEmpty = playRequests;
    if (!music.openArchiveCollection(emptyPlaylist, false, true) ||
        !waitFor([&] {
            return !music.directoryLoading && music.directory && music.directory->item["id"] == "18" &&
                   music.libraryItems().isEmpty() && music.current.isEmpty();
        }) ||
        !music.archiveViewing() || music.archiveTrackIndex() != 0 ||
        music.archiveJumpTarget(false) != 0 || music.archiveJumpTarget(true) != 0) {
        qCritical() << "Empty archive playlist did not load at a stable first position";
        return false;
    }
    hud.draw(archive, 1920, 60.);
    hud.key("Home", false);
    hud.key("End", false);
    if (music.archiveTrackIndex() != 0 || playRequests != beforeEmpty || !music.current.isEmpty()) {
        qCritical() << "Home / End moved or played in an empty archive playlist";
        return false;
    }
    hud.skipDetailOnSwitch = true;
    hud.key("Home", false);
    hud.key("End", false);
    hud.skipDetailOnSwitch = false;
    if (music.archiveTrackIndex() != 0 || playRequests != beforeEmpty || !music.current.isEmpty()) {
        qCritical() << "Home / End started playback in an empty archive playlist";
        return false;
    }
    const int pagesBeforePaged = pageRequests;
    const bool pagedOpened = music.openArchiveCollection(pagedPlaylist, false, true);
    const bool pagedLoaded = waitFor([&] {
            return !music.directoryLoading && music.directory && music.directory->item["id"] == "19" &&
                   music.libraryItems().size() == 13 && music.archiveTrackHasMore() &&
                   music.archiveTrackIndex() == 0;
        });
    if (!pagedOpened || !pagedLoaded || music.archiveJumpTarget(false) != 0 ||
        music.archiveJumpTarget(true) != 15) {
        qCritical() << "Paged archive playlist did not start on its first loaded track"
                    << "opened" << pagedOpened << "loaded" << pagedLoaded
                    << "items" << music.libraryItems().size() << "more" << music.archiveTrackHasMore()
                    << "index" << music.archiveTrackIndex() << "target" << music.archiveJumpTarget(true)
                    << "loading" << music.directoryLoading
                    << "dir" << (music.directory ? music.directory->item["id"].toString() : QString{});
        return false;
    }
    hud.draw(archive, 1920, 60.1);
    const int beforePagedEnd = playRequests;
    hud.key("End", false);
    if (!waitFor([&] {
            return music.libraryItems().size() == 16 && !music.archiveTrackHasMore() &&
                   music.archiveTrackIndex() == 15 && music.current["id"] == "16" &&
                   !music.directoryLoading;
        }) ||
        pageRequests != pagesBeforePaged + 1 || playRequests != beforePagedEnd) {
        qCritical() << "End did not page to the declared last archive track";
        return false;
    }
    const int beforeRepeatedEnd = playRequests;
    hud.key("End", false);
    const bool endAtPagedLast = music.archiveTrackIndex() == 15 && music.current["id"] == "16" &&
                                playRequests == beforeRepeatedEnd &&
                                pageRequests == pagesBeforePaged + 1;
    hud.skipDetailOnSwitch = true;
    const int beforeEndPlays = playRequests;
    hud.key("End", false);
    const bool endPlaysPagedLast = music.archiveTrackIndex() == 15 && music.current["id"] == "16" &&
                                   playRequests == beforeEndPlays + 1;
    const int beforeHomePlays = playRequests;
    hud.key("Home", false);
    const bool homePlaysPagedFirst = music.archiveTrackIndex() == 0 && music.current["id"] == "1" &&
                                     playRequests == beforeHomePlays + 1;
    hud.skipDetailOnSwitch = false;
    const int beforePagedHomePreview = playRequests;
    hud.key("Home", false);
    const bool homePreviewPagedFirst = music.archiveTrackIndex() == 0 && music.current["id"] == "1" &&
                                       playRequests == beforePagedHomePreview;
    if (!endAtPagedLast || !endPlaysPagedLast || !homePlaysPagedFirst || !homePreviewPagedFirst) {
        qCritical() << "Home / End did not handle the paged archive boundaries";
        return false;
    }
    // 离开档案视图后 Home / End 目标与当前位置一致，不移动曲目也不播放。
    music.archiveMoveTrack(5, false);
    const int parkedIndex = music.archiveTrackIndex();
    const int beforeParked = playRequests;
    music.enterDirectory(elsewhere);
    const bool leftArchive = !music.archiveViewing() && music.current["id"] == "999";
    const bool parkedSymmetric = music.archiveJumpTarget(false) == parkedIndex &&
                                 music.archiveJumpTarget(true) == parkedIndex;
    hud.key("Home", false);
    hud.key("End", false);
    hud.skipDetailOnSwitch = true;
    hud.key("Home", false);
    hud.key("End", false);
    hud.skipDetailOnSwitch = false;
    const bool parkedStable = music.archiveTrackIndex() == parkedIndex &&
                              music.current["id"] == "999" && playRequests == beforeParked;
    music.returnToDirectory();
    if (!leftArchive || parkedIndex <= 0 || !parkedSymmetric || !parkedStable ||
        !music.archiveViewing() || music.archiveTrackIndex() != parkedIndex ||
        music.current["id"] != "6" || playRequests != beforeParked) {
        qCritical() << "Home / End did not stay put outside archive viewing"
                    << "left" << leftArchive << "index" << parkedIndex << "symmetric" << parkedSymmetric
                    << "stable" << parkedStable << "viewing" << music.archiveViewing()
                    << "now" << music.archiveTrackIndex() << "current" << music.current["id"].toString()
                    << "plays" << playRequests - beforeParked;
        return false;
    }

    // 播放中展开歌词页时，从“我的音乐”和“发现音乐”切歌应退出歌词跟随并切换到目标曲目。
    music.player.current = tracks.first().toObject();
    hud.modal.clear();
    hud.closing = false;
    hud.action("player:lyrics");
    hud.openModal("saved");
    hud.musicCollection = 1;
    hud.draw(lyricsFrame, 1920, 60.0);
    hud.action("music:result:1:1");
    music.player.changed();
    if (hud.lyricsMode || music.followPlaybackForLyrics || !hud.closing || music.current["id"] != "2") {
        qCritical() << "Selecting a track from My Music did not exit lyrics and switch tracks";
        return false;
    }

    hud.modal.clear();
    hud.closing = false;
    hud.action("player:lyrics");
    hud.openModal("discover");
    music.discover->items = {makeTrack(91), makeTrack(92)};
    hud.draw(lyricsFrame, 1920, 60.2);
    hud.action("discover:item:-1");
    if (!hud.lyricsMode || !music.followPlaybackForLyrics || hud.closing) {
        qCritical() << "An unavailable discover item exited the lyrics page";
        return false;
    }
    hud.action("discover:item:1");
    music.player.changed();
    if (hud.lyricsMode || music.followPlaybackForLyrics || !hud.closing || music.current["id"] != "92") {
        qCritical() << "Selecting a track from Discover did not exit lyrics and switch tracks";
        return false;
    }

    hud.modal.clear();
    hud.closing = false;
    hud.action("player:lyrics");
    hud.openModal("discover");
    music.discover->items = {};
    hud.draw(lyricsFrame, 1920, 60.4);
    hud.action("discover:open");
    if (!hud.lyricsMode || !music.followPlaybackForLyrics || hud.closing) {
        qCritical() << "Opening an empty daily discover list exited the lyrics page";
        return false;
    }
    music.discover->items = {makeTrack(93), makeTrack(94)};
    hud.action("discover:open");
    music.player.changed();
    if (hud.lyricsMode || music.followPlaybackForLyrics || !hud.closing || music.current["id"] != "93") {
        qCritical() << "Opening daily discover songs did not exit lyrics and switch tracks";
        return false;
    }
    return true;
}

/** 开启“切歌不打开详情”后不定位无关列表、回车直接播放；队列或已打开的列表仍定位。 */
bool checkSkipDetailOnSwitch(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    std::unique_ptr<MusicLibrary> music(createTestMusicLibrary(&host, hudTestProvider(), content));
    HudSceneActions scene;
    QString requestedMode;
    scene.mode = [&requestedMode](QString mode) { requestedMode = mode; };
    scene.theme = [](bool) {};
    const auto modeConnection =
        QObject::connect(music.get(), &MusicLibrary::modeRequested,
                         [&requestedMode](const QString &mode) { requestedMode = mode; });
    NativeHud hud(&host, &glyphs, music.get(), scene);
    const QJsonObject frame{{"mode", "archive"}, {"selected", 0}, {"detail", 1}, {"viewer", false}};
    music->frame = frame;
    hud.draw(frame, 1920, 50);
    hud.action("setting:skip-detail-on-switch:on");
    if (!hud.skipDetailOnSwitch || !music->skipDetailOnSwitch || !music->followPlaybackDetails ||
        !hud.enterPlaysSelection()) {
        qCritical() << "Skip-detail setting did not enable ENTER playback";
        return false;
    }

    // 没有打开曲目列表时，切歌不改变资料库选择，也不建立播放队列目录。
    const auto initialKey = music->current["key"].toString();
    music->player.trackSelected(music->player.queue.items().at(1).toObject(), {});
    if (music->current["key"] != initialKey || music->directory || requestedMode == "detail") {
        qCritical() << "Skip-detail setting moved the library selection";
        return false;
    }

    // 关闭设置后恢复原行为：建立播放队列目录、定位并进入详情。
    hud.skipDetailOnSwitch = false;
    music->skipDetailOnSwitch = false;
    music->player.trackSelected(music->player.queue.items().at(2).toObject(), {});
    if (requestedMode != "detail" || music->current["id"] != "3" || !music->directory) {
        qCritical() << "Default track change no longer located and opened song details";
        return false;
    }

    // 在播放队列目录中切歌：重新开启后仍定位，只是不进入详情。
    hud.skipDetailOnSwitch = true;
    music->skipDetailOnSwitch = true;
    music->frame["mode"] = "archive";
    requestedMode.clear();
    const auto queuedKey = music->player.queue.items().at(4).toObject()["key"].toString();
    music->player.trackSelected(music->player.queue.items().at(4).toObject(), {});
    if (requestedMode == "detail" || music->current["key"] != queuedKey) {
        qCritical() << "Skip-detail setting skipped locating inside the playback queue";
        return false;
    }

    const QJsonObject lyricFrame{{"mode", "detail"}, {"detail", 1}};
    music->player.current = music->player.queue.items().at(0).toObject();
    hud.action("player:lyrics");
    hud.draw(lyricFrame, 1920, 60);
    music->directory.reset();
    const auto advanced = music->player.queue.items().at(1).toObject();
    music->player.current = advanced;
    music->player.changed();
    hud.draw(lyricFrame, 1920, 61);
    music->player.trackSelected(advanced, {});
    hud.draw(lyricFrame, 1920, 62);
    if (!hud.lyricsMode || music->current["id"] != advanced["id"]) {
        qCritical() << "Lyrics page fell back to details when playback advanced with skip-detail enabled";
        return false;
    }
    QObject::disconnect(modeConnection);
    return true;
}

QString importPluginForCheck(Host &host, const QString &directory) {
    QFile manifest(directory + "/manifest.json");
    QFile entry(directory + "/plugin.cjs");
    const auto packagePath = directory + ".rhineplugin";
    if (!manifest.open(QIODevice::ReadOnly) || !entry.open(QIODevice::ReadOnly) ||
        !PluginTestPackage::write(packagePath, PluginTestPackage::encode(
            QJsonDocument::fromJson(manifest.readAll()).object(), entry.readAll()))) {
        return QStringLiteral("无法创建测试插件包");
    }

    QEventLoop wait;
    QString error;
    const auto confirmation = QObject::connect(&host, &Host::pluginInstallConfirmation,
                                               &wait, [&host] { host.confirmPluginInstall(); });
    const auto finished = QObject::connect(&host, &Host::pluginInstallFinished,
                                           &wait, [&](const QString &problem) {
        error = problem;
        wait.quit();
    });
    error = host.importPluginPackage(QUrl::fromLocalFile(packagePath));
    if (error.isEmpty()) {
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &wait, [&] {
            error = QStringLiteral("插件安装回归超时");
            wait.quit();
        });
        timeout.start(5000);
        wait.exec();
    }
    QObject::disconnect(confirmation);
    QObject::disconnect(finished);
    return error;
}

/** 更新当前来源后 descriptor 与歌词来源必须立即重建，且无需用户再次切换平台。 */
bool checkPluginReload(const QString &root, const QJsonObject &content) {
    const auto id = QStringLiteral("hud-plugin-reload-fixture");
    QTemporaryDir source;
    if (!source.isValid()) {
        return false;
    }
    const auto directory = source.path() + "/plugin";
    QDir().mkpath(directory);
    const auto writeFixture = [&](const QString &version, const QString &column) {
        const QJsonObject manifest{{"schemaVersion", 2},
                                   {"apiVersion", "2.0"},
                                   {"id", id},
                                   {"version", version},
                                   {"entry", QJsonObject{{"file", "plugin.cjs"}}},
                                   {"display", QJsonObject{{"name", "Plugin Reload Fixture"}}},
                                   {"capabilities", QJsonObject{{"lyrics", true}, {"search", true}}},
                                   {"operations", QJsonObject{{"lyrics", true}, {"search", true}}},
                                   {"library", QJsonObject{{"columns", QJsonArray{column}}, {"lanes", 1}}}};
        QFile manifestFile(directory + "/manifest.json");
        QFile entryFile(directory + "/plugin.cjs");
        return manifestFile.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
               manifestFile.write(QJsonDocument(manifest).toJson()) > 0 &&
               entryFile.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
               entryFile.write("module.exports = { create() { return { dispatchNative() {} }; } };\n") > 0;
    };
    bool ok = writeFixture("1.0.0", "旧列");
    if (!ok) {
        qCritical() << "Cannot prepare plugin reload fixture";
    }
    int lyricsRequests = 0;
    {
        Host host(root, true);
        host.fixture = [&](QString route, QJsonObject) {
            if (route == "/native/" + id + "/search") {
                ++lyricsRequests;
            }
            return QJsonObject{
                {"body", QJsonObject{{"code", 200}, {"value", QJsonObject{{"items", QJsonArray{}}}}}}};
        };
        MusicLibrary music(&host, content);
        const auto firstImport = importPluginForCheck(host, directory);
        if (!firstImport.isEmpty()) {
            qCritical() << "Initial plugin import failed" << firstImport;
            ok = false;
        }
        music.switchProvider(id);
        if (music.provider != id || music.columns != QStringList{"旧列"}) {
            qCritical() << "Initial plugin descriptor not active" << music.provider << music.columns;
            ok = false;
        }

        if (!writeFixture("2.0.0", "新列")) {
            qCritical() << "Cannot prepare plugin update fixture";
            ok = false;
        }
        const auto secondImport = importPluginForCheck(host, directory);
        if (!secondImport.isEmpty()) {
            qCritical() << "Plugin update import failed" << secondImport;
            ok = false;
        }
        const auto version = ProviderRegistry::instance().manifest(id)["version"].toString();
        if (version != "2.0.0") {
            qCritical() << "Plugin registry did not reload version" << version;
            ok = false;
        }
        if (music.columns != QStringList{"新列"} || music.status != QStringLiteral("插件已重新载入")) {
            qCritical() << "Current provider descriptor did not reload" << music.columns << music.status;
            ok = false;
        }

        const auto localTrack = MusicData::item("song", "42", "本地测试", "测试歌手", "local");
        music.player.lyrics.selectLocalSource(localTrack, id);
        QElapsedTimer elapsed;
        elapsed.start();
        while (lyricsRequests == 0 && elapsed.elapsed() < 2000) {
            QCoreApplication::processEvents();
            QThread::msleep(5);
        }
        if (lyricsRequests == 0) {
            qCritical() << "Lyrics controller did not use the updated plugin";
            ok = false;
        }
    }
    const auto pluginRoot = AppStorage::dataDirectory() + "/plugins";
    QDir(pluginRoot + "/.backup-" + id).removeRecursively();
    QDir(pluginRoot + "/" + id).removeRecursively();
    ProviderRegistry::instance().load(root);
    if (!ok) {
        qCritical() << "Plugin reload did not refresh the current provider or lyrics sources";
    }
    return ok;
}

/** 塞壬歌词源选择与评论联动：无网易云插件用官方源并提示安装，装网易云插件后免登录切网易云并启用评论。 */
bool checkSirenLyricsSourceAndComments(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    host.interval = 1;
    const auto pluginRoot = AppStorage::dataDirectory() + "/plugins";
    const auto neteaseDir = pluginRoot + "/netease";
    const bool hadNetease = ProviderRegistry::instance().contains("netease");
    const auto makeTimedDoc = [](QString source, QString lineText) {
        return QJsonObject{{"version", 1},
                           {"source", source},
                           {"timing", "line"},
                           {"offsetMs", 0.0},
                           {"plainText", ""},
                           {"lines",
                            QJsonArray{QJsonObject{{"startMs", 1000.0}, {"text", lineText}},
                                       QJsonObject{{"startMs", 3000.0}, {"text", lineText + " 2"}}}}};
    };
    const auto sirenTrack = MusicData::item("song", "953948", "奔赴", "塞壬唱片-MSR", "siren");
    bool ok = true;
    const auto require = [&](bool passed, const char *name) {
        if (!passed) {
            qCritical() << "Siren lyrics source check failed:" << name;
            ok = false;
        }
    };

    if (!hadNetease) {
        int sirenLyricCalls = 0;
        host.fixture = [&](QString route, QJsonObject) {
            if (route == "/native/siren/lyrics") {
                ++sirenLyricCalls;
                return QJsonObject{
                    {"body", QJsonObject{{"code", 200}, {"value", makeTimedDoc("siren", "官方歌词")}}}};
            }
            return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", QJsonObject{}}}}};
        };
        MusicLibrary music(&host, content);
        music.provider = "siren";
        music.api.provider = "siren";
        music.current = sirenTrack;
        music.player.current = sirenTrack;
        require(CommentsController::commentsProvider("siren").isEmpty(), "no netease disables siren comments");
        require(!music.commentsAvailable(), "commentsAvailable false without netease");
        require(music.player.lyrics.sirenSource == "siren", "default sirenSource is siren without netease");

        music.player.lyrics.load(sirenTrack, true);
        QElapsedTimer elapsed;
        elapsed.start();
        while (music.player.lyrics.status != "ready" && elapsed.elapsed() < 2000) {
            QCoreApplication::processEvents();
            QThread::msleep(5);
        }
        require(sirenLyricCalls > 0, "loads official siren lyrics");
        require(music.player.lyrics.document()["source"].toString() == "siren", "official siren source doc");

        HudSceneActions scene;
        scene.mode = [](QString) {};
        scene.pointer = [](QString, double, double, double) {};
        NativeHud hud(&host, &glyphs, &music, scene);
        hud.reduced = true;
        hud.lyricsMode = true;
        const QJsonObject frame{{"mode", "detail"}, {"detail", 1}, {"selected", 0}};
        hud.draw(frame, 1920, 10);
        require(hasAction(hud.hits, "player:lyrics-sources"), "desktop siren lyrics source button");

        hud.action("player:lyrics-sources");
        require(hud.modal == "lyrics-source", "opens lyrics-source modal for siren");
        hud.draw(frame, 1920, 11);
        require(hasAction(hud.hits, "player:lyrics-source:siren"), "siren option in modal");
        require(hasAction(hud.hits, "player:lyrics-source:netease"), "netease option in modal");

        hud.action("player:lyrics-source:netease");
        require(hud.modal == "lyrics-source", "keeps modal open when netease missing");
        require(hud.lyricsSourceNotice == QStringLiteral("需要安装网易云音乐插件"),
                "shows install prompt for netease");
        require(music.player.lyrics.sirenSource == "siren", "keeps sirenSource on siren when netease missing");
        host.fixture = {};
    }

    QTemporaryDir source;
    if (!hadNetease && source.isValid()) {
        const auto directory = source.path() + "/netease-plugin";
        QDir().mkpath(directory);
        const QJsonObject manifest{{"schemaVersion", 2},
                                   {"apiVersion", "2.0"},
                                   {"id", "netease"},
                                   {"version", "2.1.2"},
                                   {"entry", QJsonObject{{"file", "plugin.cjs"}}},
                                   {"display", QJsonObject{{"name", "网易云音乐"}}},
                                   {"login", QJsonObject{{"methods", QJsonArray{QJsonObject{
                                       {"id", "qr"}, {"type", "qr"}, {"label", "扫码登录"}}}}}},
                                   {"capabilities", QJsonObject{{"lyrics", true}, {"search", true}, {"resolveLink", true}}},
                                   {"operations",
                                    QJsonObject{{"lyrics", true}, {"search", true}, {"comments", true},
                                                {"resolveLink", true}, {"detail", true}}},
                                   {"library", QJsonObject{{"columns", QJsonArray{"搜索结果"}}, {"lanes", 1}}}};
        QFile manifestFile(directory + "/manifest.json");
        QFile entryFile(directory + "/plugin.cjs");
        const bool prepared =
            manifestFile.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
            manifestFile.write(QJsonDocument(manifest).toJson()) > 0 &&
            entryFile.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
            entryFile.write("module.exports = { create() { return { dispatchNative() {} }; } };\n") > 0;
        manifestFile.close();
        entryFile.close();
        require(prepared, "prepare netease fixture plugin");
        if (prepared) {
            int sirenLyricCalls = 0;
            int neteaseSearchCalls = 0;
            int neteaseLyricCalls = 0;
            host.fixture = [&](QString route, QJsonObject) {
                if (route == "/native/siren/lyrics") {
                    ++sirenLyricCalls;
                    return QJsonObject{
                        {"body", QJsonObject{{"code", 200}, {"value", makeTimedDoc("siren", "官网歌词")}}}};
                }
                if (route == "/native/netease/search") {
                    ++neteaseSearchCalls;
                    const QJsonObject candidate{{"id", "88001"},
                                                {"title", "奔赴"},
                                                {"artist", "塞壬唱片-MSR"},
                                                {"provider", "netease"},
                                                {"duration", 200000}};
                    return QJsonObject{
                        {"body", QJsonObject{{"code", 200},
                                             {"value", QJsonObject{{"items", QJsonArray{candidate}}}}}}};
                }
                if (route == "/native/netease/lyrics") {
                    ++neteaseLyricCalls;
                    return QJsonObject{
                        {"body", QJsonObject{{"code", 200}, {"value", makeTimedDoc("netease", "网易云歌词")}}}};
                }
                return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", QJsonObject{}}}}};
            };
            const auto importError = importPluginForCheck(host, directory);
            if (!importError.isEmpty()) {
                qCritical() << "Import netease fixture error:" << importError;
            }
            require(importError.isEmpty(), "import netease fixture plugin");

            MusicLibrary music(&host, content);
            music.provider = "siren";
            music.api.provider = "siren";
            music.player.current = sirenTrack;
            require(!host.hasCredential("netease"), "netease not logged in");
            require(CommentsController::commentsProvider("siren") == "netease",
                    "netease enables siren comments without login");
            require(music.commentsAvailable(), "commentsAvailable true with netease without login");
            require(music.player.lyrics.sirenSource == "netease",
                    "default sirenSource switches to netease when installed");

            music.player.lyrics.load(sirenTrack, true);
            QElapsedTimer elapsed;
            elapsed.start();
            while (music.player.lyrics.status != "ready" && elapsed.elapsed() < 2000) {
                QCoreApplication::processEvents();
                QThread::msleep(5);
            }
            require(neteaseSearchCalls > 0 && neteaseLyricCalls > 0, "loads netease lyrics without login");
            require(music.player.lyrics.document()["source"].toString() == "netease", "netease source doc");

            HudSceneActions scene;
            scene.mode = [](QString) {};
            scene.pointer = [](QString, double, double, double) {};
            NativeHud hud(&host, &glyphs, &music, scene);
            hud.reduced = true;
            hud.lyricsMode = true;
            hud.action("player:lyrics-sources");
            hud.action("player:lyrics-source:siren");
            elapsed.restart();
            while (sirenLyricCalls == 0 && elapsed.elapsed() < 2000) {
                QCoreApplication::processEvents();
                QThread::msleep(5);
            }
            require(sirenLyricCalls > 0, "manual switch to official siren lyrics");
            require(music.player.lyrics.sirenSource == "siren", "sirenSource updated to siren");
            hud.action("plugin:detail:netease");
            hud.draw({{"mode", "archive"}}, 1920, 12);
            require(hasAction(hud.hits, "music:login:netease"), "installed plugin offers account login");
            hud.action("music:login:missing");
            require(hud.modal == "plugin-detail" && music.provider == "siren", "unavailable login stays on detail");
            hud.action("music:login:netease");
            require(hud.modal == "login" && music.provider == "netease" && music.loginMethod == "qr",
                    "plugin opens its provider login from siren");
            hud.lyricsMode = false;
            hud.openModal("saved");
            hud.musicCollection = 4;
            music.restoringAccount = false;
            hud.draw({{"mode", "archive"}}, 1920, 13);
            const auto loginAction = getHit(hud.hits, "music:login");
            require(!loginAction.isEmpty() && !hud.state()["resultListHasRows"].toBool(),
                    "logged-out saved albums expose the login button without a list gesture overlay");
            hud.action(loginAction["action"].toString());
            require(hud.modal == "login" && music.provider == "netease", "saved albums open provider login");
            music.refreshArchive();
            const auto linkedSong = MusicData::item("song", "93", "链接歌曲", "作者", "netease");
            host.fixture = [linkedSong](QString route, QJsonObject) {
                QJsonValue value;
                if (route.endsWith("/resolveLink")) {
                    value = QJsonObject{{"kind", "song"}, {"id", "93"}};
                } else if (route.endsWith("/detail")) {
                    value = QJsonArray{linkedSong};
                }
                return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", value}}}};
            };
            music.search("https://example.invalid/song/93", "song");
            elapsed.restart();
            while (music.lists[0] != QJsonArray{linkedSong} && elapsed.elapsed() < 2000) {
                QCoreApplication::processEvents();
                QThread::msleep(1);
            }
            if (music.lists[0] != QJsonArray{linkedSong}) {
                qCritical() << "Resolved link result" << music.provider << music.status << music.lists[0];
            }
            require(music.lists[0] == QJsonArray{linkedSong} && !music.searchLoading,
                    "resolved link populates desktop search results without selecting a track");
            music.uid = "fixture-account";
            music.directory = std::make_shared<MusicDirectory>();
            auto privateList = MusicData::item("playlist", "94", "私人歌单", "", "netease");
            music.directory->item = privateList;
            music.details[privateList["key"].toString()] = privateList;
            music.current = linkedSong;
            music.logout();
            require(!music.directory && music.current.isEmpty() && music.details.isEmpty(),
                    "logout discards the inspected private playlist and its track");
            host.fixture = {};
        }
        QDir(pluginRoot + "/.backup-netease").removeRecursively();
        QDir(neteaseDir).removeRecursively();
        ProviderRegistry::instance().load(root);
    }
    return ok;
}
}

bool checkCantonesePronunciation(const QString &root) {
    if (!LyricPronunciation::Available) {
        return true;
    }
    Host host(root, true);
    LyricPronunciation::Display display(&host);
    const QJsonObject track{{"id", "same-id"}, {"provider", "local"}};
    const QJsonObject otherTrack{{"id", "same-id"}, {"provider", "another-provider"}};
    const QJsonObject original{{"startMs", 0}, {"text", QStringLiteral("你好")}};
    QJsonObject document{{"lines", QJsonArray{original}}, {"offsetMs", 0}};
    int requests = 0;
    host.fixture = [&](QString route, QJsonObject params) -> QJsonObject {
        if (route != "/local/cantonese" || params["lines"].toArray().size() != 1 ||
            params["lines"].toArray().first().toObject()["text"] != original["text"]) {
            return {};
        }
        ++requests;
        const bool yale = params["spelling"] == "yale";
        const auto syllable = yale ? QStringLiteral("néih") : QStringLiteral("nei⁵");
        QJsonArray rows;
        rows.append(QJsonArray{QJsonObject{{"start", 0}, {"length", 1}, {"reading", syllable}}});
        return {{"body", QJsonObject{{"code", 200},
                                     {"value", rows},
                                     {"lineReadings", QJsonArray{yale ? QStringLiteral("néih hóu")
                                                                      : QStringLiteral("nei⁵ hou²")}}}}};
    };
    display.sync(document, track);
    if (!display.canSetCantonese() || !display.controls().isEmpty()) {
        qCritical() << "Untagged Han lyrics were automatically treated as Cantonese";
        return false;
    }
    display.toggleCantoneseOverride();
    display.sync(document, track);
    QCoreApplication::processEvents();
    if (!display.cantoneseOverride() || display.annotations().at(0) != QStringLiteral("néih hóu") ||
        requests != 1) {
        qCritical() << "Manual Cantonese selection did not generate a Yale line";
        return false;
    }
    display.cyclePronunciation();
    display.sync(document, track);
    if (display.annotations().first().toArray().first().toObject()["reading"] != QStringLiteral("néih") ||
        requests != 1) {
        qCritical() << "Cantonese ruby did not reuse the line reading response";
        return false;
    }
    host.preferenceChanged("cantoneseSpelling", "jyutping");
    display.sync(document, track);
    QCoreApplication::processEvents();
    if (requests != 2 ||
        display.annotations().at(0).toArray().at(0).toObject()["reading"] != QStringLiteral("nei⁵")) {
        qCritical() << "Cantonese spelling preference did not refresh active ruby";
        return false;
    }
    display.sync(document, otherTrack);
    if (display.cantoneseOverride() || !display.controls().isEmpty()) {
        qCritical() << "Manual Cantonese language override escaped its track";
        return false;
    }
    display.sync(document, track);
    display.toggleCantoneseOverride();
    if (display.cantoneseOverride() || !display.controls().isEmpty()) {
        return false;
    }
    document["language"] = "yue-Hant-HK";
    display.sync(document, otherTrack);
    QCoreApplication::processEvents();
    if (display.canSetCantonese() || display.annotations().isEmpty()) {
        return false;
    }
    document.remove("language");
    const auto withSource = [&](const QString &source) {
        const QJsonObject cue{{"startMs", 0}, {"text", source}};
        document["romanization"] =
            QJsonObject{{"line", QJsonObject{{"offsetMs", 0}, {"lines", QJsonArray{cue}}}}};
        display.sync(document, otherTrack);
        QCoreApplication::processEvents();
    };
    withSource("nei5 hou2");
    if (display.canSetCantonese() ||
        display.annotations().at(0).toArray().at(0).toObject()["reading"] != QStringLiteral("nei⁵")) {
        qCritical() << "Untagged Jyutping for 你好 did not activate Cantonese spelling";
        return false;
    }
    withSource("ni3 hao3 ma5");
    if (!display.canSetCantonese() || display.annotations().at(0) != QStringLiteral("ni3 hao3 ma5")) {
        return false;
    }
    const QJsonObject plain{{"plainText", QStringLiteral("𠵱\r\nHello")}};
    const QJsonArray plainLines{QJsonObject{{"text", QStringLiteral("𠵱")}}, QJsonObject{{"text", "Hello"}}};
    const QJsonArray expectedReadings{QStringLiteral("ji¹"), QString()};
    host.fixture = [&](QString route, QJsonObject params) -> QJsonObject {
        if (route != "/local/cantonese" || params["lines"].toArray() != plainLines) {
            return {};
        }
        return {{"body",
                 QJsonObject{{"code", 200}, {"value", QJsonArray{}}, {"lineReadings", expectedReadings}}}};
    };
    display.sync(plain, otherTrack);
    if (!display.canSetCantonese() || !display.cantonesePlainLines().isEmpty()) {
        return false;
    }
    display.toggleCantoneseOverride();
    display.sync(plain, otherTrack);
    QCoreApplication::processEvents();
    display.cyclePronunciation(); // ruby -> off -> line
    display.cyclePronunciation();
    if (display.cantonesePlainLines() != plainLines || display.annotations() != expectedReadings) {
        qCritical() << "Untimed Cantonese lost line breaks, supplementary Han, or source positions";
        return false;
    }
    return true;
}

bool checkLyricPronunciation(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    using LyricPronunciation::Role;
    const auto cue = [](int start, const QString &text) {
        return QJsonObject{{"startMs", start}, {"text", text}};
    };
    auto first = cue(10120, QStringLiteral("今日、何を食べる？"));
    first["translation"] = QStringLiteral("今天吃什么？");
    auto next = cue(14120, QStringLiteral("夏の思い出を取り戻す"));
    next["translation"] = QStringLiteral("找回夏天的回忆");
    const QJsonArray lines{first, next, cue(18120, QStringLiteral("静かな夜に"))};
    const QJsonObject romanization{
        {"line", QJsonObject{{"offsetMs", 310},
                             {"lines", QJsonArray{cue(10310, "Kyō, nani o taberu?"), cue(12310, "Orphan"),
                                                  cue(18230, "ambiguous"), cue(18390, "also ambiguous")}}}},
        {"word", QJsonObject{{"offsetMs", -130}, {"lines", QJsonArray{cue(13890, "Natsu no omoide o torimodosu")}}}}};
    const QJsonObject document{{"offsetMs", 120}, {"lines", lines}, {"romanization", romanization}};
    if (LyricPronunciation::alignRomaji(document) !=
        QJsonArray{"Kyō, nani o taberu?", "Natsu no omoide o torimodosu", ""}) {
        qCritical() << "Romanization lost independent offsets, gap handling or word-track fallback";
        return false;
    }

    const auto ruby = [](int start, int length, const QString &reading) {
        return QJsonObject{{"start", start}, {"length", length}, {"reading", reading}};
    };
    const QJsonArray readings{ruby(0, 2, QStringLiteral("きょう")), ruby(3, 1, QStringLiteral("なに")),
                              ruby(5, 1, QStringLiteral("た"))};
    const auto width = std::max(glyphs.width(QStringLiteral("今日"), 34, "bold"),
                                glyphs.width(QStringLiteral("きょう"), 16)) + 1;
    const auto wrapped = LyricPronunciation::layoutRow(glyphs, cue(0, QStringLiteral("あ今日")),
                                                       QJsonArray{ruby(1, 2, QStringLiteral("きょう"))}, width,
                                                       false);
    if (wrapped.runs.size() != 3 || wrapped.runs.at(1).text != QStringLiteral("今日") ||
        wrapped.runs.at(2).role != Role::Ruby || wrapped.runs.at(2).y >= wrapped.runs.at(1).y) {
        qCritical() << "Ruby and its base split across lines";
        return false;
    }
    if (!LyricPronunciation::Available) {
        return true;
    }

    Host host(root, true);
    int requests = 0;
    host.fixture = [&](QString route, QJsonObject params) {
        if (route != "/local/furigana") {
            return QJsonObject{};
        }
        const auto received = params["lines"].toArray();
        if (received.size() != lines.size() ||
            received.first().toObject()["romaji"] != "Kyō, nani o taberu?") {
            return QJsonObject{};
        }
        ++requests;
        QJsonArray value;
        value.append(readings);
        value.append(QJsonArray{ruby(0, 1, QStringLiteral("なつ")), ruby(2, 1, QStringLiteral("おも")),
                                ruby(4, 1, QStringLiteral("で")), ruby(6, 1, QStringLiteral("と")),
                                ruby(8, 1, QStringLiteral("もど"))});
        value.append(QJsonArray{});
        return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", value}}}};
    };
    std::unique_ptr<MusicLibrary> music(createTestMusicLibrary(&host, "siren", content));
    auto track = song(1);
    track["provider"] = "siren";
    track["title"] = QStringLiteral("日语歌词注音");
    track["artist"] = QStringLiteral("预览示例");
    music->current = track;
    music->player.current = track;
    music->player.lyrics.applyPlaybackSnapshot({{"document", document}, {"index", 0}});
    HudSceneActions scene;
    scene.mode = [](QString) {};
    NativeHud hud(&host, &glyphs, music.get(), scene);
    hud.dark = true;
    hud.reduced = true;
    const QJsonObject frame{{"mode", "detail"}, {"detail", 1}};
    const auto textY = [&](const QString &text) {
        for (const auto &item : hud.commands) {
            const auto command = item.toArray();
            if ((command.at(0) == "text" || command.at(0) == "blur-text") && command.at(1) == text) {
                return command.at(3).toDouble();
            }
        }
        return -1.;
    };
    const auto capture = [&](const QString &name) {
        const auto folder = qEnvironmentVariable("RHINE_HUD_CAPTURE_DIR");
        if (!folder.isEmpty()) {
            QDir().mkpath(folder);
            QImage image(850, 660, QImage::Format_ARGB32_Premultiplied);
            image.fill(QColor("#141d22"));
            QPainter painter(&image);
            painter.translate(-1040, -260);
            glyphs.commands(painter, hud.commands, [&host](QString key) { return host.image(key); });
            painter.end();
            image.save(QDir(folder).filePath(name + ".png"));
        }
    };
    const DesktopLyrics::TextMetrics desktopMetrics{
        [&glyphs](const QString &text, double width, double size, const QString &weight) {
            return glyphs.wrapAtSize(text, width, size, weight);
        },
        [&glyphs](const QString &text, double size, const QString &weight) {
            return glyphs.widthAtSize(text, size, weight);
        },
    };
    const auto desktopFrame = [&] {
        const auto &display = hud.lyricDisplay();
        const auto current =
            DesktopLyrics::contentAt(document, 0, display.annotations().at(0), display.showTranslation());
        return DesktopLyrics::buildFrame(current.value(), desktopMetrics, 1920);
    };
    const auto desktopY = [&](Role role) {
        const auto desktop = desktopFrame();
        for (const auto &run : desktop.runs) {
            if (run.role == role) {
                return run.y;
            }
        }
        return -1.;
    };
    hud.action("player:lyrics");
    hud.draw(frame, 1920, 20);
    const auto originalY = textY(first["text"].toString());
    const auto romajiY = textY(QStringLiteral("Kyō, nani o taberu?"));
    const auto audioButton = getHit(hud.hits, "player:lyrics-pronunciation");
    const auto translationButton = getHit(hud.hits, "player:lyrics-translation");
    if (requests != 0 || audioButton.isEmpty() || translationButton.isEmpty() || originalY < 0 ||
        audioButton["y"].toDouble() <= originalY ||
        translationButton["y"].toDouble() <= audioButton["y"].toDouble() || romajiY <= originalY ||
        textY(first["translation"].toString()) <= romajiY ||
        desktopY(Role::Romaji) <= desktopY(Role::Original) ||
        desktopY(Role::Translation) <= desktopY(Role::Romaji)) {
        qCritical() << "Default desktop lyric layout did not place the Romanization under the lyric";
        return false;
    }
    capture("lyrics-romaji");
    hud.action("player:lyrics-pronunciation");
    hud.draw(frame, 1920, 21);
    QCoreApplication::processEvents();
    hud.draw(frame, 1920, 22);
    const auto readingY = textY(QStringLiteral("きょう"));
    if (requests != 1 || readingY < 0 || textY(QStringLiteral("今日")) <= readingY ||
        textY(QStringLiteral("あ")) < 0 || textY(QStringLiteral("Kyō, nani o taberu?")) >= 0 ||
        desktopY(Role::Ruby) < 0 || desktopY(Role::Ruby) >= desktopY(Role::Original) ||
        desktopY(Role::Romaji) >= 0) {
        qCritical() << "Experimental desktop lyrics did not switch from Romanization to Ruby";
        return false;
    }
    capture("lyrics-furigana");
    hud.draw(frame, 393. * 1080 / 852, 23);
    if (!hasAction(hud.hits, "player:lyrics-pronunciation") ||
        !hasAction(hud.hits, "player:lyrics-translation")) {
        qCritical() << "Compact lyrics lost one of the round display controls";
        return false;
    }
    hud.action("player:lyrics-translation");
    hud.draw(frame, 1920, 24);
    if (textY(first["translation"].toString()) >= 0 || desktopY(Role::Translation) >= 0 ||
        textY(QStringLiteral("きょう")) < 0 || desktopY(Role::Ruby) < 0) {
        qCritical() << "Translation toggle did not update both lyric surfaces independently of Ruby";
        return false;
    }
    hud.action("player:lyrics-pronunciation");
    hud.draw(frame, 1920, 25);
    if (requests != 1 || textY(first["text"].toString()) < 0 || textY(QStringLiteral("きょう")) >= 0 ||
        textY(QStringLiteral("Kyō, nani o taberu?")) >= 0 || desktopY(Role::Ruby) >= 0) {
        return false;
    }

    const QJsonObject korean{
        {"offsetMs", 0},
        {"lines", QJsonArray{cue(1000, QStringLiteral("안녕"))}},
        {"romanization",
         QJsonObject{{"line", QJsonObject{{"offsetMs", 0}, {"lines", QJsonArray{cue(1000, "annyeong")}}}}}}};
    music->player.lyrics.applyPlaybackSnapshot({{"document", korean}, {"index", 0}});
    hud.draw(frame, 1920, 26);
    if (!hasAction(hud.hits, "player:lyrics-pronunciation") ||
        hasAction(hud.hits, "player:lyrics-translation")) {
        return false;
    }
    hud.action("player:lyrics-pronunciation");
    hud.draw(frame, 1920, 27);
    if (textY("annyeong") < 0 || textY(QStringLiteral("あ")) >= 0) {
        return false;
    }
    hud.action("player:lyrics-pronunciation");
    hud.draw(frame, 1920, 28);
    return textY("annyeong") < 0 && requests == 1;
}

bool checkArchiveHudAtlas() {
    using namespace ArchiveHudLabel;
    std::array<Tile, TileCount> tiles;
    QList<Content> rows;
    for (int position = 0; position < TileCount - 1; ++position) {
        rows.append({QStringLiteral("测试专辑"), 20, position, QStringLiteral("album"), false});
    }
    const auto initial = assignTiles(tiles, rows, 1);
    const auto first = rows.takeFirst();
    rows.append({QStringLiteral("远处歌单"), 30, TileCount - 1, QStringLiteral("playlist"), false});
    const auto forward = assignTiles(tiles, rows, 2);
    rows.removeLast();
    rows.prepend(first);
    const auto backward = assignTiles(tiles, rows, 3);
    if (!forward.last().upload || forward.last().slot == initial.first().slot ||
        backward.first().slot != initial.first().slot ||
        std::any_of(backward.cbegin(), backward.cend(), [](const Assignment &tile) { return tile.upload; })) {
        return false;
    }

    rows[0].playing = true;
    const auto changed = assignTiles(tiles, rows, 4);
    if (!changed.first().upload || changed.first().slot != forward.last().slot ||
        changed.last().slot != backward.last().slot) {
        return false;
    }

    QImage coverage(Width, Height, QImage::Format_Alpha8);
    coverage.fill(0);
    coverage.scanLine(0)[0] = 255;
    coverage.scanLine(1)[1] = 127;
    coverage = nextMip(coverage);
    if (coverage.constScanLine(0)[0] != 96 || coverage.constScanLine(0)[1] != 0) {
        return false;
    }
    for (int level = 1; level < MaxMipLevel; ++level) {
        coverage = nextMip(coverage);
    }
    return coverage.size() == QSize(32, 3);
}

#if defined(Q_OS_WIN) || defined(Q_OS_MACOS) || (defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID))
static bool checkAcousticTuning(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    music.provider = music.api.provider = "netease";
    for (bool portrait : {false, true}) {
        for (QString theme : {"light", "dark", "glass"}) {
            NativeHud hud(&host, &glyphs, &music, {});
            hud.reduced = true;
            hud.dark = theme != "light";
            hud.themeMode = hud.dark ? "dark" : "light";
            hud.glassBackend = NativeHud::GlassBackend::Frosted;
            const QJsonObject frame{{"mode", "archive"}, {"glassCase", theme == "glass"}};
            const double width = portrait ? 393. * 1080. / 852. : 1920.;
            const auto draw = [&] { hud.draw(frame, width, 50., portrait ? 393. : 1920.); };
            draw();
            const auto entry = getHit(hud.hits, "tuning");
            const auto preferences = getHit(hud.hits, "settings");
            if (!portrait) {
                QStringList actions;
                double right = 0., gap = -1.;
                for (const auto &value : hud.hits) {
                    const auto button = value.toObject();
                    if (!button["toolbar"].toBool()) {
                        continue;
                    }
                    const double left = button["x"].toDouble();
                    if (actions.size() == 1) {
                        gap = left - right;
                    }
                    if (button["label"].toString().isEmpty() || button["height"].toDouble() < 44. ||
                        button["width"].toDouble() < 44. ||
                        (!actions.isEmpty() && (gap < 0. || std::abs(left - right - gap) > .01))) {
                        qCritical() << "Toolbar spacing" << button << right << gap;
                        return false;
                    }
                    right = left + button["width"].toDouble();
                    actions.append(button["action"].toString());
                }
                QStringList expected{"discover", "saved"};
#if RHINE_DSP
                expected.append("tuning");
#endif
                expected.append({"search", "settings"});
                if (actions != expected) {
                    qCritical() << "Toolbar order" << actions;
                    return false;
                }
                const auto path = qEnvironmentVariable("RHINE_HUD_CAPTURE_DIR");
                if (!path.isEmpty()) {
                    QDir().mkpath(path);
                    QImage image(1440, 160, QImage::Format_ARGB32_Premultiplied);
                    image.fill(theme == "light"   ? QColor("#f1f0e7")
                               : theme == "glass" ? QColor("#25364a")
                                                  : QColor("#131c18"));
                    QPainter painter(&image);
                    painter.scale(2, 2);
                    painter.translate(-1200., -105.);
                    glyphs.commands(painter, hud.commands, [&host](QString key) { return host.image(key); });
                    painter.end();
                    image.save(path + "/toolbar-" + theme + ".png");
                }
                host.preferenceChanged("text-scale", "130");
                draw();
                const auto saved = getHit(hud.hits, "saved");
                bool measured = false;
                for (const auto &command : hud.commands) {
                    const auto op = command.toArray();
                    if (op.first() == "text" && op.at(1) == saved["label"]) {
                        const double advance =
                            glyphs.widthAtSize(op.at(1).toString(), op.at(4).toDouble(), op.at(5).toString());
                        const auto searchHit = getHit(hud.hits, "search");
                        const double icon = theme == "glass" ? 56. : searchHit["width"].toDouble();
                        const bool circleOk = theme != "glass" || (searchHit["width"].toDouble() == 50. &&
                                                                   searchHit["height"].toDouble() == 50.);
                        measured =
                            circleOk && std::abs(saved["width"].toDouble() - icon - 9. - advance) < .01;
                    }
                }
                host.preferenceChanged("text-scale", "100");
                draw();
                if (!measured) {
                    qCritical() << "Toolbar label scale mismatch";
                    return false;
                }
            }
            hud.openModal("settings");
            draw();
            if (hasAction(hud.hits, "settings:category:tuning") || hasAction(hud.hits, "expand:dsp-eq") ||
                hasAction(hud.hits, "expand:audio-exclusive") ||
                hasAction(hud.hits, "settings:toggle:audio-exclusive")) {
                return false;
            }
            const auto path = qEnvironmentVariable("RHINE_HUD_CAPTURE_DIR");
            const auto capture = [&](QString tab) {
                if (path.isEmpty()) {
                    return;
                }
                QDir().mkpath(path);
                QImage image(qRound(width * 2), 2160, QImage::Format_ARGB32_Premultiplied);
                image.fill(QColor("#131c29"));
                QPainter painter(&image);
                painter.scale(2, 2);
                glyphs.commands(painter, hud.commands, [&host](QString key) { return host.image(key); });
                painter.end();
                image.save(path + (portrait ? "/portrait-" : "/desktop-") + theme + "-" + tab + ".png");
            };
            if (portrait) {
                capture("settings-index");
            }
#if RHINE_DSP
            if (portrait) {
                // 竖屏主界面与顶部栏不再放置独立调音入口，改为设置首页「播放与音频」下方等大卡片。
                if (!entry.isEmpty()) {
                    qCritical() << "Unexpected portrait main-HUD tuning entry" << theme << entry;
                    return false;
                }
                const auto playbackCard = getHit(hud.hits, "settings:category:playback");
                const auto tuningCard = getHit(hud.hits, "tuning");
                if (playbackCard.isEmpty() || tuningCard.isEmpty() ||
                    std::abs(tuningCard["width"].toDouble() - playbackCard["width"].toDouble()) > .01 ||
                    std::abs(tuningCard["height"].toDouble() - playbackCard["height"].toDouble()) > .01 ||
                    std::abs(tuningCard["x"].toDouble() - playbackCard["x"].toDouble()) > .01 ||
                    tuningCard["y"].toDouble() <= playbackCard["y"].toDouble()) {
                    qCritical() << "Portrait settings tuning card mismatch" << theme << playbackCard
                                << tuningCard;
                    return false;
                }
            } else {
                if (entry.isEmpty() || preferences.isEmpty() ||
                    entry["x"].toDouble() >= preferences["x"].toDouble()) {
                    qCritical() << "Missing tuning HUD entry" << portrait << theme << entry << preferences;
                    return false;
                }
            }
            // main 已把设置隔离到临时目录，离线 Host 默认忽略偏好读写。
            QScopedValueRollback<bool> online(host.offline, false);
            auto settings = AppStorage::settings();
            QVariantMap saved;
            for (const auto &key : settings.allKeys()) {
                if (key.startsWith("panel/dsp-") || key == "panel/audio-exclusive" ||
                    key == "panel/tuning-mode") {
                    saved.insert(key, settings.value(key));
                    settings.remove(key);
                }
            }
            const auto restore = qScopeGuard([&] {
                for (const auto &key : settings.allKeys()) {
                    if (key.startsWith("panel/dsp-") || key == "panel/audio-exclusive" ||
                        key == "panel/tuning-mode") {
                        settings.remove(key);
                    }
                }
                for (auto it = saved.cbegin(); it != saved.cend(); ++it) {
                    settings.setValue(it.key(), it.value());
                }
            });
            hud.action("tuning");
            draw();
            capture("choose");
            if (portrait && !hasAction(hud.hits, "settings")) {
                qCritical() << "Portrait tuning back button did not return to settings" << theme;
                return false;
            }
            if (hud.modal != "tuning" || !hasAction(hud.hits, "tuning:basic") ||
                !hasAction(hud.hits, "tuning:advanced") || hasAction(hud.hits, "settings:tuning:eq") ||
                hud.state()["settingsSearchRect"].isObject()) {
                qCritical() << "Mode selector" << portrait << theme << hud.modal;
                return false;
            }
            hud.action("tuning:basic");
            draw();
            capture("basic");
            hud.key("Tab", false);
            if (hud.state()["settingsSearchFocus"].toBool()) {
                qCritical() << "Hidden tuning search received focus";
                return false;
            }
            if (!hasAction(hud.hits, "settings:toggle:dsp-bypass") ||
                !hasAction(hud.hits, "setting:dsp-eq:gentle") ||
                hasAction(hud.hits, "setting:dsp-eq:custom") || hasAction(hud.hits, "settings:tuning:eq")) {
                qCritical() << "Basic controls" << portrait << theme;
                return false;
            }
            hud.action("setting:dsp-eq:gentle");
            hud.action("settings:autoeq");
            draw();
            if (!hasAction(hud.hits, "settings:found:0")) {
                return false;
            }
            hud.action("settings:clear-search");
            hud.settingsScroll = 10000;
            draw();
            capture("basic-end");
            if (hasAction(hud.hits, "setting:dsp-space:fx") ||
                !hasAction(hud.hits, "settings:toggle:dsp-protect")) {
                qCritical() << "Basic end" << portrait << theme;
                return false;
            }
            if (portrait) {
                hud.draw(frame, 1920., 50., 1920.);
                if (hud.settingsScroll != 0. || !hasAction(hud.hits, "settings:toggle:dsp-bypass")) {
                    qCritical() << "Tuning layout change" << theme << hud.settingsScroll;
                    return false;
                }
                draw();
            }
            hud.action("close-modal");
            draw();
            hud.action("tuning");
            draw();
            if (!hasAction(hud.hits, "settings:toggle:dsp-bypass")) {
                return false;
            }
            hud.action("tuning:advanced");
            draw();
            if (host.preference("dsp-eq") != "gentle" || !hasAction(hud.hits, "setting:dsp-eq:custom")) {
                return false;
            }
            hud.action("tuning:basic");
            draw();
            if (hasAction(hud.hits, "setting:dsp-eq:custom") || host.preference("dsp-eq") != "gentle") {
                return false;
            }
            hud.action("setting:dsp-eq:off");
            hud.action("setting:dsp-gain:2");
            if (host.preference("dsp-eq") != "flat") {
                return false;
            }
            hud.action("tuning:advanced");
            draw();
            hud.action("settings:reset-dsp:eq");
            draw();
            const auto reset = getHit(hud.hits, "settings:reset-dsp:eq");
            if (reset["label"] != "重置本页") {
                return false;
            }
            for (const QString tab : {"eq", "dynamics", "fx", "volume", "engine"}) {
                hud.action("settings:tuning:" + tab);
                draw();
                if (tab == "engine") {
                    capture(tab);
                }
                const auto button = getHit(hud.hits, "settings:reset-dsp:" + tab);
                for (auto key : {"x", "y", "width", "height"}) {
                    if (button[key] != reset[key]) {
                        return false;
                    }
                }
                if (tab == "dynamics") {
                    const auto track = getHit(hud.hits, "setting:dsp-threshold:-180");
                    if (!track["tuningTrack"].toBool() || track["step"].toInt() != 5) {
                        return false;
                    }
                }
            }
#ifdef Q_OS_WIN
            if (!hasAction(hud.hits, "settings:toggle:audio-exclusive")) {
                return false;
            }
            hud.action("settings:toggle:audio-exclusive");
            if (host.preference("audio-exclusive") != "on") {
                return false;
            }
            hud.action("settings:reset-dsp:engine");
            if (host.preference("audio-exclusive") != "off") {
                return false;
            }
#else
            if (hasAction(hud.hits, "settings:toggle:audio-exclusive")) {
                return false;
            }
#endif
            draw();
            if (!hasAction(hud.hits, "settings:toggle:dsp-432")) {
                return false;
            }
            hud.action("settings:toggle:dsp-432");
            auto pitch = DspSettings::read(settings);
            if (!pitch || !pitch->tuning432 || pitch->hasEffects()) {
                return false;
            }
            hud.action("settings:toggle:dsp-bypass");
            if (DspSettings::read(settings)) {
                return false;
            }
            hud.action("settings:toggle:dsp-bypass");
            if (!DspSettings::read(settings)) {
                return false;
            }
            hud.action("settings:tuning-reset");
            hud.action("settings:tuning-cancel");
            if (!DspSettings::read(settings)) {
                return false;
            }
            for (auto key : {"dsp-profile", "dsp-last-eq", "dsp-ir", "dsp-band-32", "dsp-fade"}) {
                host.setPreference(key, "5");
            }
            hud.action("settings:tuning-reset");
            hud.settingsScroll = 10000.;
            draw();
            if (!hasAction(hud.hits, "settings:tuning-confirm")) {
                return false;
            }
            hud.action("settings:tuning-confirm");
            hud.settingsScroll = 0.;
            if (!host.preference("dsp-profile").isEmpty() || !host.preference("dsp-last-eq").isEmpty() ||
                !host.preference("dsp-ir").isEmpty() || host.preference("dsp-band-32") != "0" ||
                host.preference("dsp-fade") != "240" || DspSettings::read(settings)) {
                return false;
            }
            if (!portrait && theme == "light") {
                QTemporaryDir dir;
                QFile file(dir.filePath("impulse.wav"));
                if (!file.open(QIODevice::WriteOnly)) {
                    return false;
                }
                file.write(QByteArray::fromHex("524946462800000057415645666d7420100000000100010080bb000000770"
                                               "10002001000646174610400000000400020"));
                file.close();
                hud.loadImpulse(QUrl::fromLocalFile(file.fileName()));
                QElapsedTimer timeout;
                timeout.start();
                while (host.preference("dsp-ir").isEmpty() && timeout.elapsed() < 5000) {
                    QCoreApplication::processEvents();
                    QThread::msleep(2);
                }
                const auto ir = DspSettings::read(settings);
                if (!ir || !ir->impulse || ir->irRate != 48000 || ir->irChannels != 1 ||
                    *ir->impulse != std::vector<float>{1, .5f}) {
                    qCritical() << "Impulse import failed";
                    return false;
                }
                hud.action("settings:ir-clear");
                if (DspSettings::read(settings)) {
                    return false;
                }
            }
            hud.action("settings:tuning:eq");
            for (const QString name : {"AKG K712", "Beats Pro"}) {
                hud.setSettingsSearch("AutoEQ " + name);
                draw();
                if (getHit(hud.hits, "settings:found:0").value("label") != name) {
                    return false;
                }
            }
            if (AutoEq::catalog().size() < 5000 ||
                !AutoEq::parse("Preamp: -1 dB\nFilter 1: ON PK Fc 100 Hz Gain 1.2 dB Q 0.7").contains("g") ||
                !AutoEq::parse("Preamp: 0 dB\nFilter 1: ON PK Fc 0 Hz Gain 3 dB Q 1").isEmpty()) {
                return false;
            }
            hud.setSettingsSearch("AutoEQ 64 Audio A12t");
            draw();
            hud.action("settings:found:0");
            draw();
            const auto autoEq = DspSettings::read(AppStorage::settings());
            if (!autoEq || !autoEq->autoEq || autoEq->count != 10 || autoEq->preampDb != -4.8f) {
                return false;
            }
            hud.action("setting:dsp-eq:off");
            hud.settingsScroll = 0.;
            draw();
            capture("restore");
            if (getHit(hud.hits, "settings:restore-eq")["label"] != "恢复上次 · AutoEQ") {
                return false;
            }
            hud.action("settings:restore-eq");
            const auto restored = DspSettings::read(settings);
            if (!restored || !restored->autoEq) {
                return false;
            }
            hud.action("setting:dsp-gain:3");
            hud.action("settings:autoeq-clear");
            const auto cleared = DspSettings::read(settings);
            if (!cleared || cleared->autoEq || cleared->preampDb != 3) {
                return false;
            }
            hud.action("setting:dsp-gain:0");
            hud.action("setting:dsp-eq:gentle");
            auto eq = DspSettings::read(AppStorage::settings());
            if (!eq || eq->autoEq || eq->count != 10 || eq->bands[1].db != -.2f) {
                return false;
            }
            hud.action("setting:dsp-eq:off");
            hud.action("settings:restore-eq");
            if (host.preference("dsp-eq") != "gentle") {
                return false;
            }
            hud.action("setting:dsp-band-32:5");
            hud.action("setting:dsp-low:3");
            eq = DspSettings::read(AppStorage::settings());
            if (!eq || eq->count != 11 || eq->bands[0].hz != 80 || eq->bands[2].db != -.2f) {
                return false;
            }
            hud.action("settings:reset-dsp:eq");
            hud.action("setting:dsp-eq:custom");
            hud.action("setting:dsp-band-32:5");
            hud.action("setting:dsp-band-16000:3");
            draw();
            capture("eq");
            hud.settingsScroll = 10000;
            draw();
            if (!hasAction(hud.hits, "setting:dsp-band-16000:4") || !hasAction(hud.hits, "settings:tuning:fx")) {
                qCritical() << "Last EQ band unreachable" << portrait << theme << hud.settingsScroll;
                return false;
            }
            capture("bands");
            hud.action("setting:dsp-band-16000:4");
            if (host.preference("dsp-band-16000") != "4") {
                return false;
            }
            for (const auto &tab : {"engine", "volume"}) {
                hud.action(QStringLiteral("settings:tuning:") + tab);
                draw();
                if (!hasAction(hud.hits, "settings:tuning:eq") || hasAction(hud.hits, "setting:dsp-eq:custom")) {
                    return false;
                }
            }

            hud.action("settings:tuning:fx");
            draw();
            capture("fx");
            hud.action("setting:dsp-space:fx");
            hud.action("setting:dsp-fx-mix:750");
            hud.action("setting:dsp-fx-width:50");
            auto effects = DspSettings::read(AppStorage::settings());
            if (!effects || effects->roomMix != .75f || effects->width != .5f) {
                return false;
            }
            hud.action("settings:reset-dsp:fx");
            hud.action("settings:tuning:volume");
            hud.action("setting:dsp-boost:150");
            hud.action("settings:toggle:dsp-protect");
            effects = DspSettings::read(AppStorage::settings());
            if (!effects || !effects->limiter || effects->boost != 1.5f) {
                return false;
            }
            hud.action("settings:reset-dsp:volume");
            if (host.preference("dsp-boost") != "100" || host.preference("dsp-protect") != "off" ||
                host.preference("dsp-band-16000") != "4") {
                return false;
            }
            hud.action("settings:tuning:fx");
            draw();
            if (!hasAction(hud.hits, "setting:dsp-space:wide") || hud.settingsScroll != 0.) {
                qCritical() << "FX tab did not reset the viewport";
                return false;
            }
            hud.setSettingsSearch("动态压缩");
            draw();
            hud.action("settings:found:0");
            draw();
            capture("dynamics");
            if (!hasAction(hud.hits, "settings:toggle:dsp-compressor")) {
                qCritical() << "Acoustic search did not reveal compressor" << portrait << theme;
                return false;
            }
            const auto before = host.preference("dsp-compressor");
            hud.key("Enter", false);
            draw();
            const bool toggled = host.preference("dsp-compressor") == (before == "on" ? "off" : "on");
            host.setPreference("dsp-compressor", before);
            if (!toggled) {
                qCritical() << "Acoustic search lost keyboard focus" << portrait << theme;
                return false;
            }
            if (portrait) {
                constexpr double smallWidth = 375. * 1080. / 667.;
                hud.draw(frame, smallWidth, 51., 375.);
                const auto hit = getHit(hud.hits, "settings:toggle:dsp-compressor");
                if (hit["height"].toDouble() * 375. / smallWidth < 43.99) {
                    qCritical() << "Small screen tuning touch area too short";
                    return false;
                }
            }
#else
            if (!entry.isEmpty() || hasAction(hud.hits, "tuning")) {
                return false;
            }
#endif
        }
    }
    return true;
}

// 独立列出产品约定，不从被测 PlaybackCapabilities 再推导预期。
static bool checkPlaybackSettings(const QString &backend) {
    const bool ffmpeg = backend == "ffmpeg";
    qputenv("QT_MEDIA_BACKEND", ffmpeg ? "ffmpeg" : "native");
#if defined(Q_OS_MACOS)
    const PlaybackCapabilities expected{.automaticTransition = true, .dsp = bool(RHINE_DSP)};
#elif defined(Q_OS_WIN)
    const PlaybackCapabilities expected{ffmpeg, ffmpeg, ffmpeg, ffmpeg && RHINE_DSP};
#else
    const PlaybackCapabilities expected{.qtPcmOutput = ffmpeg};
#endif
    const auto actual = PlaybackCapabilities::configured();
    const auto matches = [](const QString &id, bool capability, bool expected) {
        if (capability != expected || (SettingsSchema::find(id) != nullptr) != expected) {
            qCritical() << "Playback capability or settings registration mismatch" << id << expected;
            return false;
        }
        return true;
    };
    return matches("dsp-eq", actual.dsp, expected.dsp) &&
           matches("audio-output-policy", actual.qtPcmOutput, expected.qtPcmOutput) &&
           matches("audio-exclusive", actual.exclusiveOutput, expected.exclusiveOutput) &&
           matches("apple-smart-transition", actual.automaticTransition, expected.automaticTransition);
}

// 从实际命中区派发，拒绝被其他控件遮住的入口。坐标和装饰尺寸不属于功能契约。
static bool activateSetting(NativeHud &hud, const QString &action) {
    const auto bounds = hudHitRect(getHit(hud.hits, action));
    QString top;
    for (const auto &entry : hud.hits) {
        const auto hit = entry.toObject();
        if (hudHitRect(hit).contains(bounds.center())) {
            top = hit["action"].toString();
        }
    }
    if (bounds.isEmpty() || top != action) {
        qCritical() << "Settings action missing or obscured" << action << top;
        return false;
    }
    hud.action(top);
    return true;
}

static bool checkDistributionSettings(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    NativeHud hud(&host, &glyphs, &music, {});
    // 更新器已按离线模式构造。仅在独立进程的临时存储中开启偏好读写。
    QScopedValueRollback<bool> preferences(host.offline, false);
    const QJsonObject frame{{"mode", "archive"}};
    const auto draw = [&] { hud.draw(frame, 1920., 1.); };
    hud.reduced = true;
    hud.openModal("settings");
    draw();
    QSet<QString> actions;
    bool checked = false;
    bool toggled = false;
    for (const auto &category : {"storage", "graphics"}) {
        if (!activateSetting(hud, QStringLiteral("settings:category:") + category)) {
            return false;
        }
        draw();
        const auto maximum = hud.settingsScrollMaximum();
        for (double offset = 0.; offset < maximum + 400.; offset += 400.) {
            hud.settingsScroll = std::min(offset, maximum);
            draw();
            for (const auto &hit : hud.hits) {
                actions.insert(hit.toObject()["action"].toString());
            }
            if (!checked && hasAction(hud.hits, "update:check")) {
                if (!activateSetting(hud, "update:check")) {
                    return false;
                }
                draw();
                if (!hasHudText(hud, "离线模式不检查更新")) {
                    qCritical() << "Check for updates did not display the offline result";
                    return false;
                }
                checked = true;
            }
            if (!toggled && hasAction(hud.hits, "update:auto")) {
                for (const auto &value : {"off", "on"}) {
                    if (!activateSetting(hud, "update:auto") || host.preference("auto-update") != value) {
                        qCritical() << "Startup update preference did not switch to" << value;
                        return false;
                    }
                    draw();
                }
                toggled = true;
            }
        }
    }
    const bool updater = RHINE_UPDATER;
    if (Host::isPreferenceKey("auto-update") != updater || checked != updater || toggled != updater ||
        actions.contains("update:release") != updater || actions.contains("update:cancel")) {
        qCritical() << "Updater settings mismatch" << actions;
        return false;
    }
#if RHINE_SENTRY
    if (!actions.contains("sentry:diagnose") || !Host::isPreferenceKey("sentry-consent")) {
        return false;
    }
    host.setPreference("sentry-consent", "off");
    if (host.preference("sentry-consent") != "off") {
        return false;
    }
    hud.action("sentry:diagnose");
    return !hud.sentryDiagnosticBusy && hud.sentryDiagnosticMessage ==
        (RhineSentry::configured() ? QStringLiteral("遥测已关闭，请先开启遥测")
                                   : QStringLiteral("当前构建未配置有效的遥测端点"));
#else
    host.setPreference("sentry-consent", "off");
    return !actions.contains("sentry:diagnose") && !actions.contains("sentry-consent") &&
           !Host::isPreferenceKey("sentry-consent") && host.preference("sentry-consent").isEmpty();
#endif
}

static bool checkRehearsalSettings(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    music.player.current = song(1);
    music.player.current["title"] = QString(48, 'A');
    music.player.mode = "all";
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    hud.openModal("settings");
    const auto draw = [&] { hud.draw({{"mode", "archive"}}, 1920., 1.); };
    draw();
#if !RHINE_REHEARSAL
    return !hasAction(hud.hits, "settings:category:rehearsal");
#else
    const auto isMix = [&](const QString &mix) { return music.player.continuousMix == mix; };
    QStringList changes;
    QObject::connect(&hud, &NativeHud::rehearsalMixRequested, &hud, [&](const QString &mix) {
        changes.append(mix);
        music.player.continuousMix = mix;
    });
    QObject::connect(&hud, &NativeHud::rehearsalTermsAccepted, &hud, [&] {
        changes.append("accepted");
        hud.setRehearsalSettings({.termsAccepted = true});
    });
    int retries = 0, installs = 0, links = 0;
    QObject::connect(&hud, &NativeHud::rehearsalTermsRequested, &hud, [&] { ++links; });
    QObject::connect(&hud, &NativeHud::rehearsalRetryRequested, &hud, [&] { ++retries; });
    QObject::connect(&hud, &NativeHud::rehearsalInstallRequested, &hud, [&] { ++installs; });
    const auto select = [&](const QString &action) {
        const bool selected = activateSetting(hud, action);
        draw();
        return selected;
    };
    if (!isMix("off") || !hasHudText(hud, "音乐工作室") || !select("settings:category:rehearsal") ||
        !select("settings:rehearsal:off") || hud.modal != "settings" ||
        !select("settings:rehearsal:noDrums") || !hasHudText(hud, "MUSIC STUDIO") ||
        !hasHudText(hud, "音乐工作室 / 全部歌曲") || !hasHudText(hud, "为全部歌曲开启「去鼓点」？") ||
        !select("rehearsal-terms:view") || links != 1 || !select("rehearsal-terms:cancel") ||
        !select("settings:rehearsal:vocals")) {
        qCritical() << "Rehearsal first-use disclosure or terms link missing";
        return false;
    }
    hud.draw({{"mode", "archive"}}, 393. * 1080 / 852, 1., 393.);
    if (!hasAction(hud.hits, "rehearsal-terms:accept") || !hasAction(hud.hits, "rehearsal-terms:view")) {
        return false;
    }
    hud.key("Escape", false);
    hud.action("rehearsal-terms:accept");
    draw();
    if (hud.modal != "settings" || !isMix("off") || changes != QStringList{"off"} ||
        !select("settings:rehearsal:vocals") || !select("rehearsal-terms:accept") || !isMix("vocals") ||
        !select("settings:rehearsal:noDrums") || !isMix("noDrums") ||
        changes != QStringList{"off", "accepted", "vocals", "noDrums"}) {
        qCritical() << "Rehearsal settings or default mix missing";
        return false;
    }
    hud.setRehearsalSettings({.busy = true, .approvalRequired = true});
    draw();
    if (!select("settings:rehearsal:install") || installs != 1) {
        return false;
    }
    hud.setRehearsalSettings({.busy = true, .percent = 43, .status = "分轨"});
    draw();
    if (!hasHudText(hud, "43%  分轨") || hasAction(hud.hits, "settings:rehearsal:retry")) {
        return false;
    }
    hud.setRehearsalSettings(
        {.busy = true,
         .percent = 6,
         .status = "下载分轨模型",
         .download = {{"received", 20}, {"total", 80}, {"speed", "2 MB/s"}, {"eta", "预计剩余 00:30"}}});
    draw();
    if (!hasHudText(hud, "25%  下载分轨模型") || !hasHudText(hud, "2 MB/s    预计剩余 00:30")) {
        return false;
    }
    hud.setRehearsalSettings({.failed = true, .status = "分轨失败"});
    draw();
    if (!select("settings:rehearsal:retry") || retries != 1 || !select("settings:rehearsal:off") ||
        !isMix("off") || hasAction(hud.hits, "settings:rehearsal:retry")) {
        return false;
    }
    for (bool shuffle : {true, false}) {
        music.player.mode = shuffle ? "shuffle" : "all";
        hud.setRehearsalSettings({.locked = !shuffle});
        draw();
        hud.action("settings:rehearsal:vocals");
        if (music.player.continuousMix != "off" || hud.modal != "settings" ||
            hasAction(hud.hits, "settings:rehearsal:vocals") ||
            hasAction(hud.hits, "settings:rehearsal:noDrums")) {
            return false;
        }
    }
    return true;
#endif
}

static bool checkSettingsCategoryHighlight(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    NativeHud hud(&host, &glyphs, &music, {});
    const QJsonObject frame{{"mode", "archive"}};
    hud.reduced = true;
    hud.openModal("settings");
    double width = 1920.;
    const auto draw = [&] { hud.draw(frame, width, 1.); };
    // #124 要求只有当前分类有选中背景，允许调整边距、颜色和强调条宽度。
    const auto highlighted = [&](const QString &active) {
        for (const auto &entry : hud.hits) {
            const auto hit = entry.toObject();
            const auto action = hit["action"].toString();
            if (!action.startsWith("settings:category:")) {
                continue;
            }
            const auto row = hudHitRect(hit);
            const bool selected = std::any_of(hud.commands.cbegin(), hud.commands.cend(), [&](const auto &cmd) {
                const auto op = cmd.toArray();
                if (op[0] != "fill") {
                    return false;
                }
                const QRectF fill(op[2].toDouble(), op[3].toDouble(), op[4].toDouble(), op[5].toDouble());
                // 排除覆盖整块面板的背景，选中反馈应属于这一行。
                return row.contains(fill) && fill.contains(row.center());
            });
            if (selected != (action == "settings:category:" + active)) {
                qCritical() << "Wrong active settings category" << active << action;
                return false;
            }
        }
        return hasAction(hud.hits, "settings:category:" + active);
    };
    const auto select = [&](const QString &action) {
        if (!activateSetting(hud, action)) {
            return false;
        }
        draw();
        return true;
    };
    draw();
    if (!highlighted("playback") || !select("settings:category:graphics") || !highlighted("graphics") ||
        !select("expand:dynamic-resolution") ||
        !hasAction(hud.hits, "setting:dynamic-resolution:on") ||
        !hasAction(hud.hits, "setting:dynamic-resolution:off")) {
        return false;
    }
    hud.key("Escape", false);
    draw();
    if (!select("settings:category:interface") || hasAction(hud.hits, "expand:dynamic-resolution") ||
        !hasAction(hud.hits, "expand:theme")) {
        return false;
    }
    hud.setSettingsSearch("界面配色");
    draw();
    if (!highlighted("interface") || getHit(hud.hits, "settings:found:0")["label"] != "界面配色" ||
        !select("settings:found:0") || !select("expand:theme")) {
        return false;
    }
    const auto initial = hud.themeMode;
    const QString target = initial == "light" ? "dark" : "light";
    if (!select("setting:theme:" + target) || hud.themeMode != target) {
        return false;
    }
    hud.action("setting:theme:" + initial);
    width = 1160.;
    draw();
    if (!select("settings:index") || !highlighted("interface") || !select("settings:category:interface") ||
        !hasAction(hud.hits, "expand:theme")) {
        return false;
    }
    width = 500.;
    if (!select("settings:index")) {
        return false;
    }
    const auto hasFillPath = [&](const QString &svgPath) {
        return std::any_of(hud.commands.cbegin(), hud.commands.cend(), [&](const QJsonValue &entry) {
            const auto op = entry.toArray();
            return op.at(0) == "fill-path" && op.at(1).toString() == svgPath;
        });
    };
    return hasFillPath(ToolbarIcons::switchTwo) && hasFillPath(ToolbarIcons::musicNoteList) &&
           hasFillPath(ToolbarIcons::diagnosticsClipboard) && hasFillPath(ToolbarIcons::externalDrive);
}

static bool checkSettingsDropdown(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    NativeHud hud(&host, &glyphs, &music, {});
    const QJsonObject frame{{"mode", "archive"}, {"detail", 1}};
    hud.reduced = true;
    hud.openModal("settings");
    for (const double width : {1920., 1160.}) {
        const auto draw = [&] { hud.draw(frame, width, 1.); };
        draw();
        hud.action("settings:category:interface");
        draw();
        const auto below = getHit(hud.hits, "expand:case-appearance");
        const auto height = hud.settingsContentBottom;
        if (below.isEmpty() || !hasAction(hud.hits, "expand:theme")) {
            return false;
        }
        for (const QString dismiss : {QString("setting:theme:light"), QString("setting:theme:light"),
                                      QString("expand:theme"), QString("settings:dismiss-options"), QString("Escape")}) {
            hud.action("expand:theme");
            draw();
            const auto light = getHit(hud.hits, "setting:theme:light");
            if (light.isEmpty() || hud.settingsContentBottom != height ||
                getHit(hud.hits, "expand:case-appearance") != below) {
                return false;
            }
            const QPointF center(light["x"].toDouble() + light["width"].toDouble() / 2.,
                                 light["y"].toDouble() + light["height"].toDouble() / 2.);
            QString topAction;
            for (const auto &entry : hud.hits) {
                const auto hit = entry.toObject();
                if (QRectF(hit["x"].toDouble(), hit["y"].toDouble(), hit["width"].toDouble(),
                           hit["height"].toDouble()).contains(center)) {
                    topAction = hit["action"].toString();
                }
            }
            if (topAction != "setting:theme:light") {
                return false;
            }
            if (dismiss == "Escape") {
                hud.key(dismiss, false);
            } else {
                hud.action(dismiss);
            }
            draw();
            if (hasAction(hud.hits, topAction) || hud.modal != "settings" || hud.closing) {
                return false;
            }
        }
    }
    return true;
}

static bool checkPlaybackPresets(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    using namespace SettingsSchema;
    const auto *preset = find("playback-preset");
    const SettingsContext context{.host = &host};
    if (!preset || visible(*preset, context) != PlatformFeatures::desktopHudAvailable()) {
        return false;
    }
    if (!visible(*preset, context)) {
        return true;
    }
    MusicLibrary music(&host, content);
    NativeHud hud(&host, &glyphs, &music, {});
    // 复用测试进程的临时配置目录，验证真实偏好读写，无需启动播放服务。
    const QScopedValueRollback offline(host.offline, false);
    const auto hasPreset = [&](const QString &label) { return displayLabel(*preset, context) == label; };
    for (const bool mobile : {false, true}) {
        const auto presetId = SettingsSchema::defaultPlaybackPreset(mobile);
        if (presetId != (mobile ? QStringLiteral("browse-first") : QStringLiteral("playback-first"))) {
            return false;
        }
        const auto presetValues = SettingsSchema::playbackPresetValues(presetId, {});
        if (presetValues.size() != 8) {
            return false;
        }
        for (const auto &[id, expected] : presetValues) {
            if (SettingsSchema::defaultPlaybackPresetValue(id, mobile) != expected) {
                return false;
            }
        }
        if (SettingsSchema::defaultPlaybackPresetValue("archive-disc-double-click-action", mobile) !=
                (mobile ? QStringLiteral("play") : QStringLiteral("details")) ||
            SettingsSchema::defaultPlaybackPresetValue("archive-disc-action", mobile) !=
                (mobile ? QStringLiteral("preview") : QStringLiteral("play"))) {
            return false;
        }
    }
    const auto defaultPresetId = SettingsSchema::defaultPlaybackPreset(RHINE_MOBILE != 0);
    const auto defaultPresetLabel =
        RHINE_MOBILE ? QStringLiteral("浏览优先") : QStringLiteral("播放优先");
    if (resolvedDefault(*preset, context) != defaultPresetId || !hasPreset(defaultPresetLabel)) {
        return false;
    }

    hud.reduced = true;
    hud.openModal("settings");
    const QJsonObject frame{{"mode", "archive"}};
    const auto draw = [&] { hud.draw(frame, 1920., 1.); };
    draw();
    hud.setSettingsSearch(QStringLiteral("预设"));
    draw();
    if (!hasAction(hud.hits, "settings:found:0")) {
        return false;
    }
    hud.action("settings:found:0");
    draw();
    const auto presetHit = getHit(hud.hits, "expand:playback-preset");
    const auto firstPlaybackHit = getHit(hud.hits, "expand:single-play-mode");
    if (presetHit.isEmpty() || firstPlaybackHit.isEmpty() ||
        presetHit["y"].toDouble() >= firstPlaybackHit["y"].toDouble()) {
        return false;
    }
    hud.action("expand:playback-preset");
    draw();
    if (!hasAction(hud.hits, "setting:playback-preset:playback-first") ||
        !hasAction(hud.hits, "setting:playback-preset:browse-first") ||
        hasAction(hud.hits, "setting:playback-preset:custom")) {
        return false;
    }

    hud.action("setting:single-play-mode:append");
    hud.action("setting:playback-preset:browse-first");
    const QPair<const char *, const char *> browseValues[]{
        {"archive-disc-action", "preview"},
        {"archive-disc-double-click-action", "play"},
        {"archive-enter-action", "details"},
        {"archive-arrow-keys", "vertical-tracks"},
        {"archive-track-key-action", "preview"},
        {"archive-column-key-action", "preview"},
        {"archive-wheel-action", "preview"},
        {"archive-drag-action", "preview"},
    };
    for (const auto &[id, value] : browseValues) {
        if (host.preference(QLatin1String(id)) != QLatin1String(value) &&
            read(*find(QLatin1String(id)), context).canonical != QLatin1String(value)) {
            qCritical() << "浏览优先未应用设置" << id;
            return false;
        }
    }
    if (!hasPreset(QStringLiteral("浏览优先")) ||
        hud.archiveDragAction() != MusicLibrary::TrackAction::Preview ||
        enabled(*find("archive-disc-action"), context)) {
        return false;
    }
    hud.action("setting:archive-wheel-action:play");
    draw();
    if (!hasPreset(QStringLiteral("自定义")) || !hasHudText(hud.commands, QStringLiteral("自定义"))) {
        return false;
    }
    hud.action("setting:archive-wheel-action:preview");
    if (!hasPreset(QStringLiteral("浏览优先"))) {
        return false;
    }
    hud.action("setting:playback-preset:playback-first");
    const QPair<const char *, const char *> playbackValues[]{
        {"archive-disc-action", "play"},
        {"archive-disc-double-click-action", "details"},
        {"archive-enter-action", "play"},
        {"archive-arrow-keys", "vertical-collections"},
        {"archive-track-key-action", "preview"},
        {"archive-column-key-action", "preview"},
        {"archive-wheel-action", "play"},
        {"archive-drag-action", "play"},
    };
    for (const auto &[id, value] : playbackValues) {
        const auto &setting = *find(QLatin1String(id));
        if (read(setting, context).canonical != QLatin1String(value)) {
            qCritical() << "播放优先未应用统一预设" << id;
            return false;
        }
    }
    return hasPreset(QStringLiteral("播放优先")) && host.preference("single-play-mode") == "append" &&
           enabled(*find("archive-disc-action"), context);
}

static bool checkDesktopSettingsFade(Host &host, Glyphs &glyphs, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    NativeHud hud(&host, &glyphs, &music, {});
    const QJsonObject frame{{"mode", "archive"}, {"selected", 0}, {"detail", 1}, {"viewer", false}};
    const auto fading = [&] {
        const auto state = hud.state();
        const double opacity = state.value("modalOpacity").toDouble();
        return opacity > 0 && opacity < 1 && state.value("settingsSearchRect").isObject() &&
               hud.commands.contains(QJsonArray{"alpha", opacity});
    };
    hud.reduced = false;
    hud.draw(frame, 1920, 0.);
    hud.openModal("settings");
    hud.draw(frame, 1920, .08);
    if (!fading()) {
        return false;
    }
    hud.draw(frame, 1920, 1.);
    hud.closeModal();
    hud.draw(frame, 1920, 1.08);
    if (!fading()) {
        return false;
    }
    hud.draw(frame, 1920, 2.);
    return hud.modal.isEmpty() && hud.state().value("settingsSearchRect").isNull();
}
#endif

/** 从竖屏发现页点歌时，从该首开始播放，并保留推荐列表的原始顺序。 */
static bool checkDiscoverySinglePlayQueue(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    MusicLibrary music(&host, content);
    music.provider = music.api.provider = "netease";
    const auto first = MusicData::item("song", "701", "First recommendation", {}, music.provider);
    const auto selected = MusicData::item("song", "702", "Selected recommendation", {}, music.provider);
    const auto next = MusicData::item("song", "703", "Next recommendation", {}, music.provider);
    const auto previous = MusicData::item("song", "704", "Previous queue", {}, music.provider);
    const QJsonArray recommendations{first, selected, next};
    music.player.queue.replace({previous});

    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    const QJsonObject archive{{"mode", "archive"}, {"detail", 1}};
    constexpr double portraitWidth = 393. * 1080 / 852;
    hud.draw(archive, portraitWidth, 10.);
    hud.openModal("discover");
    music.discover->sections.clear();
    music.discover->sections["daily"].items = recommendations;
    hud.draw(archive, portraitWidth, 10.2);
    const auto play = getHit(hud.hits, "discover:item:daily:1");
    if (play.isEmpty()) {
        qCritical() << "Portrait discovery did not expose the second recommendation";
        return false;
    }
    hud.action(play["action"].toString());
    const auto &queue = music.player.queue;
    if (music.player.current["id"] != selected["id"] || queue.items() != recommendations || queue.index() != 1) {
        qCritical() << "Portrait discovery must replace the queue with the source list and select its second track"
                    << "size" << queue.size() << "index" << queue.index() << "current" << music.player.current["id"];
        return false;
    }
    hud.action("player:open");
    const QJsonObject detail{{"mode", "detail"}, {"detail", 1}};
    hud.draw(detail, portraitWidth, 10.4);
    if (!hasAction(hud.hits, "player:queue:1") || !hasAction(hud.hits, "player:queue:2")) {
        qCritical() << "Portrait queue panel did not expose the current and next recommendations";
        return false;
    }
    // 队列初次打开会定位当前曲目，向上滚动后仍应能访问上一首。
    hud.dragCompactScroll(-portraitWidth, {});
    hud.draw(detail, portraitWidth, 10.6);
    if (!hasAction(hud.hits, "player:queue:0")) {
        qCritical() << "Portrait queue panel lost the first recommendation after scrolling to the top";
        return false;
    }
    return true;
}

/** 进入详情自动播放时使用单曲播放设置，并从点开的曲目开始。 */
static bool checkDetailAutoplayQueue(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    const auto first = MusicData::item("song", "711", "First track", {}, "netease");
    const auto selected = MusicData::item("song", "712", "Selected track", {}, "netease");
    const auto next = MusicData::item("song", "713", "Next track", {}, "netease");
    const auto previous = MusicData::item("song", "714", "Previous queue", {}, "netease");
    const QJsonArray tracks{first, selected, next};
    const auto check = [&](bool compact, bool autoplay, const QString &singlePlayMode,
                           const QJsonArray &initialQueue, const QJsonArray &expectedQueue, int expectedIndex) {
        Host host(root, true);
        // 使用测试的隔离设置目录读取真实偏好，通过夹具阻止播放器发出外部请求。
        host.fixture = [](QString, QJsonObject) { return QJsonObject{{"body", QJsonObject{{"code", 404}}}}; };
        host.offline = false;
        host.setPreference("detail-autoplay", autoplay ? "on" : "off");
        host.setPreference("single-play-mode", singlePlayMode);
        host.setPreference("archive-disc-action", "details");
        MusicLibrary music(&host, content);
        music.provider = music.api.provider = "netease";
        if (!music.openArchiveSnapshot("Detail autoplay collection", tracks, selected, false)) {
            qCritical() << "Could not open the detail autoplay fixture";
            return false;
        }
        const QJsonObject archive{{"mode", "archive"}, {"detail", 1}};
        music.frame = archive;
        music.player.queue.replace(initialQueue);

        QString requestedMode;
        HudSceneActions actions;
        actions.mode = [&requestedMode](const QString &mode) { requestedMode = mode; };
        NativeHud hud(&host, &glyphs, &music, actions);
        QObject::connect(&music, &MusicLibrary::modeRequested, &hud,
                         [&requestedMode](const QString &mode) { requestedMode = mode; });
        hud.reduced = true;
        hud.draw(archive, compact ? 393. * 1080 / 852 : 1920., 10.);
        if (compact) {
            const auto open = getHit(hud.hits, "open");
            if (open.isEmpty() || open["label"] != selected["title"]) {
                qCritical() << "Portrait archive did not expose the selected track's detail action" << open;
                return false;
            }
            hud.action(open["action"].toString());
        } else {
            hud.clickArchiveDisc(1);
        }
        const auto &queue = music.player.queue;
        const bool correctTrack = autoplay ? music.player.current["id"] == selected["id"]
                                           : music.player.current.isEmpty();
        if (requestedMode != "detail" || !correctTrack || queue.items() != expectedQueue ||
            queue.index() != expectedIndex) {
            qCritical() << "Detail autoplay queue mismatch" << "compact" << compact << "autoplay" << autoplay
                        << "mode" << singlePlayMode << "page" << requestedMode << "size" << queue.size()
                        << "index" << queue.index() << "current" << music.player.current["id"];
            return false;
        }
        return true;
    };
    return check(true, true, "replace", {}, tracks, 1) &&
           check(false, true, "replace", {previous}, tracks, 1) &&
           check(true, true, "append", {previous}, {previous, selected}, 1) &&
           check(true, false, "replace", {previous}, {previous}, -1) &&
           // 当前播放曲目与目标歌曲一致时，开启“进入详情自动播放”也不得重播或覆盖既有队列。
           [&] {
               for (const bool compact : {true, false}) {
                   Host host(root, true);
                   host.fixture = [](QString, QJsonObject) {
                       return QJsonObject{{"body", QJsonObject{{"code", 404}}}};
                   };
                   host.offline = false;
                   host.setPreference("detail-autoplay", "on");
                   host.setPreference("single-play-mode", "replace");
                   host.setPreference("archive-disc-action", "details");
                   MusicLibrary music(&host, content);
                   music.provider = music.api.provider = "netease";
                   if (!music.openArchiveSnapshot("Detail autoplay current", tracks, selected, false)) {
                       return false;
                   }
                   const QJsonObject archive{{"mode", "archive"}, {"detail", 1}};
                   music.frame = archive;
                   const QJsonArray initialQueue{previous, selected};
                   music.player.queue.replace(initialQueue, selected);
                   music.player.current = selected;
                   QString requestedMode;
                   HudSceneActions actions;
                   actions.mode = [&requestedMode](const QString &mode) { requestedMode = mode; };
                   NativeHud hud(&host, &glyphs, &music, actions);
                   QObject::connect(&music, &MusicLibrary::modeRequested, &hud,
                                    [&requestedMode](const QString &mode) { requestedMode = mode; });
                   hud.reduced = true;
                   hud.draw(archive, compact ? 393. * 1080 / 852 : 1920., 10.);
                   if (compact) {
                       hud.action(getHit(hud.hits, "open")["action"].toString());
                   } else {
                       hud.clickArchiveDisc(1);
                   }
                   if (requestedMode != "detail" || music.player.queue.items() != initialQueue ||
                       music.player.queue.index() != 1) {
                       qCritical() << "Detail autoplay replayed or replaced queue for current track"
                                   << "compact" << compact << "queue" << music.player.queue.items();
                       return false;
                   }
               }
               return true;
           }();
}

/** 竖屏歌曲页要有「查看封面」入口，点开后操作面板收起。 */
static bool checkPortraitCoverViewer(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    MusicLibrary music(&host, content);
    music.refreshArchive();
    auto track = song(71);
    track["provider"] = music.provider;
    if (!music.openArchiveSnapshot("Portrait collection", {track}, track, true, true)) {
        qCritical() << "Portrait cover viewer could not open its collection";
        return false;
    }
    music.player.state["playing"] = true;
    music.frame["mode"] = "detail";
    music.choose(track, false, true);
    HudSceneActions actions;
    bool viewerOpened = false;
    actions.openViewer = [&viewerOpened] { viewerOpened = true; };
    NativeHud hud(&host, &glyphs, &music, actions);
    hud.reduced = true;
    const QJsonObject frame{{"mode", "detail"}, {"detail", 1}};
    hud.draw(frame, 393, 10.);
    if (!hasAction(hud.hits, "mobile:song-options")) {
        qCritical() << "Portrait song page lost its options entry";
        return false;
    }
    hud.action("mobile:song-options");
    hud.draw(frame, 393, 10.2);
    const auto viewerEntry = getHit(hud.hits, "viewer");
    // 入口要真能点：矩形得有正常尺寸、落在页面内，而不是一条零高度的占位。
    if (viewerEntry.isEmpty() || viewerEntry["width"].toDouble() < 80 ||
        viewerEntry["height"].toDouble() < 32 || viewerEntry["y"].toDouble() < 0) {
        qCritical() << "Portrait song options lost the cover viewer entry";
        return false;
    }
    hud.action("viewer");
    if (!viewerOpened) {
        qCritical() << "Portrait cover viewer entry did not open the viewer";
        return false;
    }
    hud.draw(frame, 393, 10.4);
    if (hasAction(hud.hits, "music:enqueue") || hasAction(hud.hits, "viewer")) {
        qCritical() << "Opening the portrait cover viewer left the options sheet open";
        return false;
    }
    return true;
}

static bool checkPersonalLikedCollection(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    const auto check = [&](const QString &provider, const QString &nativeMarker) {
        Host host(root, true);
        MusicLibrary music(&host, content);
        music.provider = music.api.provider = provider;
        music.uid = provider == "siren" ? QString{} : QStringLiteral("test-user");
        music.hasMore.fill(false);
        const auto track = MusicData::item("song", "1", "喜欢的歌曲", {}, provider);
        auto playlist = MusicData::item("playlist", "favorite-playlist", "我喜欢的音乐", {}, provider);
        if (!nativeMarker.isEmpty()) {
            playlist[nativeMarker] = true;
        }
        QTemporaryDir sirenStorage;
        if (music.isSiren()) {
            if (!sirenStorage.isValid()) {
                return false;
            }
            music.collections = std::make_unique<LocalCollections>(provider, sirenStorage.path());
            music.like(track);
            if (!music.collections->isLiked("1") || music.lists[1] != QJsonArray{track}) {
                return false;
            }
        } else {
            music.lists[1] = {track};
        }
        music.lists[2] = {playlist};
        const QJsonObject frame{{"mode", "archive"}};
        music.frame = frame;
        music.selectedLane = 1;
        music.changed();
        // 横竖屏共用同一份资料库，插件已提供喜欢歌单时不再生成重复入口。
        const bool showGenerated = nativeMarker.isEmpty();
        if (music.laneVisible(1) != showGenerated || music.sourceOrder().contains(1) != showGenerated ||
            !music.laneVisible(2) || music.selectedLane != 1) {
            qCritical() << "Unexpected favorites sources" << provider << nativeMarker;
            return false;
        }
        music.refreshArchive();
        const auto columns = music.archiveColumns();
        const auto hasColumn = [&](const QString &key) {
            return std::any_of(columns.cbegin(), columns.cend(), [&](const auto &column) {
                return column.key == key;
            });
        };
        if (hasColumn("archive:source:1") != showGenerated ||
            !hasColumn(provider + ":playlist:favorite-playlist")) {
            qCritical() << "Unexpected favorites columns" << provider << nativeMarker;
            return false;
        }
        constexpr double portrait = 393. * 1080 / 852;
        NativeHud hud(&host, &glyphs, &music, {});
        hud.reduced = true;
        hud.draw(frame, portrait, 1.);
        hud.action("saved");
        double time = 2.;
        for (const double width : {portrait, 1920., portrait}) {
            hud.draw(frame, width, time++);
            if (hasAction(hud.hits, "music:collection:1") != showGenerated ||
                !hasAction(hud.hits, "music:collection:2") || !music.laneVisible(hud.musicCollection)) {
                qCritical() << "Unexpected favorites navigation after layout change" << provider
                            << nativeMarker << width;
                return false;
            }
        }
        return true;
    };
    return check("netease", "special") && check("kugou", "isFavorite") &&
           check("netease", {}) && check("siren", {});
}

static bool checkLibraryCovers(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    QTemporaryDir directory;
    if (!directory.isValid()) {
        return false;
    }
    const auto coverPath = directory.filePath("cover.png");
    QImage art(24, 24, QImage::Format_RGB32);
    art.fill(Qt::red);
    if (!art.save(coverPath)) {
        return false;
    }
    const auto cover = QUrl::fromLocalFile(coverPath).toString();
    auto track = song(1);
    track["cover"] = cover;
    const auto uncovered = song(2);
    auto album = MusicData::item("album", "42", "测试专辑", {}, "siren");
    album["cover"] = cover;
    Host host(root, true);
    host.fixture = [&](QString route, QJsonObject) {
        QJsonObject value;
        if (route == "/native/siren/catalog") {
            value = {{"songs", QJsonArray{track, uncovered}}, {"albums", QJsonArray{album}}};
        }
        return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", value}}}};
    };
    MusicLibrary music(&host, content);
    music.provider = music.api.provider = "siren";
    music.columns = ProviderRegistry::instance().columns("siren");
    LocalCollections collections("siren", directory.path());
    const auto playlistId = collections.createPlaylist("测试歌单")["id"].toString();
    if (!collections.addTrack(playlistId, "1") || !collections.addTrack(playlistId, "2")) {
        return false;
    }
    music.collections = std::make_unique<LocalCollections>("siren", directory.path());
    music.reloadSirenCollections();
    music.loadMoreSource(3);
    const auto playlistCover = [&] {
        return music.lists[2].at(0).toObject()["cover"].toString();
    };
    QElapsedTimer wait;
    const auto waitFor = [&](const auto &ready) {
        wait.restart();
        while (!ready() && wait.elapsed() < 3000) {
            QCoreApplication::processEvents();
            QThread::msleep(5);
        }
        return ready();
    };
    if (!waitFor([&] { return playlistCover() == cover; })) {
        return false;
    }
    music.lists[1] = {track};
    const auto checkLists = [&] {
        const QJsonObject frame{{"mode", "archive"}};
        const double portrait = 393. * 1080 / 852;
        for (const auto width : {1920., portrait}) {
            NativeHud hud(&host, &glyphs, &music, {});
            hud.reduced = true;
            hud.draw(frame, width, 1.);
            hud.action("saved");
            for (const auto lane : {1, 2, 3, 4}) {
                hud.action("music:collection:" + QString::number(lane));
                const bool gallery = width == portrait && lane >= 2 &&
                                     music.lists[lane].first().toObject()["kind"] != "song";
                const auto coverWidth = gallery ? 169. : (width == portrait ? 44. : 48.);
                if (!waitFor([&] {
                        hud.draw(frame, width, 2.);
                        return std::any_of(hud.commands.cbegin(), hud.commands.cend(), [&](const auto &value) {
                            const auto op = value.toArray();
                            const auto imageKey = op[1].toString();
                            return op[0] == "image" && op[4].toDouble() == coverWidth &&
                                   (gallery ? imageKey == cover : imageKey.startsWith("cover-thumb:"));
                        });
                    }) ||
                    !hasAction(hud.hits, "music:result:" + QString::number(lane) + ":0")) {
                    qCritical() << "Missing library cover or row action" << music.provider << width << lane;
                    return false;
                }
            }
        }
        return true;
    };
    if (!checkLists()) {
        return false;
    }
    const auto playlist = music.lists[2].first().toObject();
    music.playlistTrack(playlistId, track, true, {});
    if (!playlistCover().isEmpty()) {
        return false;
    }

    // 插件未安装时也可用标准条目验证收藏歌曲、自建歌单、收藏歌单和收藏专辑。
    music.provider = music.api.provider = "netease";
    music.columns = {"搜索结果", "喜欢的歌曲", "我的歌单", "收藏歌单", "收藏专辑"};
    music.lists[2] = music.lists[3] = {playlist};
    return checkLists();
}

static bool checkDesktopHudRouting(Host &host, Glyphs &glyphs, const QString &root,
                                   const QJsonObject &content) {
    const bool desktopHud = PlatformFeatures::desktopHudAvailable();
    for (const bool mobile : {false, true}) {
        const auto presetId = SettingsSchema::defaultPlaybackPreset(mobile);
        if (presetId != (mobile ? QStringLiteral("browse-first") : QStringLiteral("playback-first"))) {
            return false;
        }
        const auto presetValues = SettingsSchema::playbackPresetValues(presetId, {});
        if (presetValues.size() != 8) {
            return false;
        }
        for (const auto &[id, expected] : presetValues) {
            if (SettingsSchema::defaultPlaybackPresetValue(id, mobile) != expected) {
                return false;
            }
        }
        if (SettingsSchema::defaultPlaybackPresetValue("archive-disc-double-click-action", mobile) !=
                (mobile ? QStringLiteral("play") : QStringLiteral("details")) ||
            SettingsSchema::defaultPlaybackPresetValue("archive-disc-action", mobile) !=
                (mobile ? QStringLiteral("preview") : QStringLiteral("play"))) {
            return false;
        }
    }
    const auto defaultPresetId = SettingsSchema::defaultPlaybackPreset(RHINE_MOBILE != 0);
    const auto *presetSetting = SettingsSchema::find("playback-preset");
    if (!presetSetting || SettingsSchema::resolvedDefault(*presetSetting, {}) != defaultPresetId) {
        return false;
    }
    const auto defaults = SettingsSchema::playbackPresetValues(defaultPresetId, {});
    if (defaults.size() != 8) {
        return false;
    }
    for (const auto &[id, expected] : defaults) {
        const auto *setting = SettingsSchema::find(id);
        const QString alt = id == QLatin1String("archive-arrow-keys")
                                ? QStringLiteral("vertical-tracks")
                                : QStringLiteral("play");
        if (!setting || SettingsSchema::resolvedDefault(*setting, {}) != expected ||
            SettingsSchema::normalize(*setting, {}, {}) != expected ||
            SettingsSchema::normalize(*setting, {}, alt) != alt) {
            return false;
        }
    }
    const auto *discClickSetting = SettingsSchema::find("archive-disc-action");
    if (!discClickSetting || SettingsSchema::enabled(*discClickSetting, {}) != (!RHINE_MOBILE)) {
        return false;
    }
    for (const auto *id : {"archive-disc-action", "archive-disc-double-click-action", "archive-drag-action",
                           "archive-shortcuts-settings", "archive-tutorial", "lyrics-font-scale", "lyrics-blur"}) {
        const auto *setting = SettingsSchema::find(id);
        if (!setting || !setting->visible || setting->visible({}) != desktopHud) {
            return false;
        }
    }

    NativeScene scene(root);
    NativeApplication app(&host, &glyphs, &scene, content);
    app.initialize();
    if (!app.music.archiveViewing()) {
        return false;
    }

    const QJsonObject frame{{"mode", "archive"}};
    app.hud.reduced = true;
    app.hud.openModal("settings");
    // 4:3 平板的横竖屏共用桌面宽度断点。
    app.hud.draw(frame, 1440., 1.);
    if (app.hud.compactLayout() ||
        app.hud.state()["settingsSearchRect"].isObject() != desktopHud) {
        return false;
    }
    app.hud.draw(frame, 810., 2.);
    return app.hud.compactLayout() && app.hud.state()["settingsScrollRect"].isObject();
}

static bool checkArchivePlaybackSourceAfterRestore(const QString &root, const QJsonObject &content) {
    const auto track = [](int id, const QString &provider) {
        return MusicData::item("song", QString::number(id), QStringLiteral("测试曲目"), {}, provider);
    };
    const auto waitFor = [](const auto &ready) {
        QElapsedTimer elapsed;
        elapsed.start();
        while (!ready() && elapsed.elapsed() < 3000) {
            QCoreApplication::processEvents();
            QThread::msleep(1);
        }
        return ready();
    };
    const auto temporaryAndEdits = [&] {
        Host host(root, true);
        MusicLibrary original(&host, content);
        original.refreshArchive();
        const auto first = track(1, original.provider);
        const auto second = track(2, original.provider);
        const auto removed = track(3, original.provider);
        const QJsonArray tracks{first, second, removed};
        if (!original.openArchiveSnapshot("发现结果", tracks, first, true, true)) {
            return false;
        }
        const auto saved = QJsonDocument::fromJson(QJsonDocument(original.player.sessionState()).toJson()).object();
        MusicLibrary music(&host, content);
        music.refreshArchive();
        if (!music.openArchiveSnapshot("发现结果", tracks, first, false, true)) {
            return false;
        }
        music.player.restoreSessionState(saved);
        music.restoreArchivePlaybackSelection();
        if (!saved["collectionTemporary"].toBool() || !music.player.queue.collectionTemporary() ||
            music.archivePlaybackKey() != "playback:queue" || music.current["id"] != first["id"]) {
            return false;
        }
        music.player.remove(2);
        if (!music.directory || music.directory->orderedSongs() != QJsonArray{first, second}) {
            return false;
        }
        music.player.play(second, std::nullopt, 1);
        music.followPlayback(second, true);
        return music.archivePlaybackKey() == "playback:queue" && music.current["id"] == second["id"] &&
               music.directory->orderedSongs() == QJsonArray{first, second};
    };

    const auto queueWithoutCurrent = [&](int row, int expectedRow) {
        Host host(root, true);
        MusicLibrary music(&host, content);
        music.provider = music.api.provider = "siren";
        const QJsonArray queue{track(1, music.provider), track(2, music.provider)};
        music.lists[1] = {track(3, music.provider)};
        music.hasMore.fill(false);
        music.refreshArchive();
        music.player.queue.syncSnapshot(queue, row, "playback:queue", true);
        music.restoreArchivePlaybackSelection();
        if (music.archivePlaybackKey() != "playback:queue" || music.archiveTrackIndex() != expectedRow ||
            music.current["id"] != queue.at(expectedRow).toObject()["id"] ||
            !music.player.current.isEmpty() || music.player.queue.items() != queue ||
            music.player.queue.index() != row) {
            qCritical() << "Restoring a queue without a current song did not preserve its playback state"
                        << row;
            return false;
        }
        return true;
    };

    const auto realPlaylist = [&](bool stillContainsSong, bool switchWhileLoading = false) {
        Host host(root, true);
        MusicLibrary music(&host, content);
        const QString provider = music.provider = music.api.provider = "netease";
        music.uid = "restore-fixture";
        music.hasMore.fill(false);
        const auto playlist = MusicData::item("playlist", "restored-playlist", "真实歌单", {}, provider);
        const auto first = track(1, provider);
        const auto playing = track(601, provider);
        QJsonArray loaded;
        QJsonArray ids;
        for (int id = 1; id <= 600; ++id) {
            loaded.append(track(id, provider));
            ids.append(QString::number(id));
        }
        ids.append(stillContainsSong ? playing["id"] : QJsonValue("602"));
        host.fixture = [&](const QString &route, const QJsonObject &) -> QJsonObject {
            if (route.endsWith("/detail")) {
                return {{"body", QJsonObject{{"code", 200}, {"value", QJsonArray{playlist, loaded, ids}}}}};
            }
            if (route.endsWith("/songs")) {
                return {{"body", QJsonObject{{"code", 200}, {"value", QJsonArray{playing}}}}};
            }
            return {};
        };
        music.lists[1] = {playing};
        music.lists[2] = {playlist};
        const QString key = "netease:playlist:restored-playlist";
        music.player.queue.syncSnapshot({first, playing}, 1, key);
        music.player.current = playing;
        music.refreshArchive();
        music.restoreArchivePlaybackSelection();
        if (switchWhileLoading) {
            music.player.current = first;
            music.player.queue.select(0);
        }
        const auto expected = stillContainsSong ? key : QStringLiteral("playback:queue");
        const auto expectedSong = switchWhileLoading ? first["id"] : playing["id"];
        return waitFor([&] {
            return music.archivePlaybackKey() == expected && music.current["id"] == expectedSong;
        }) && (!stillContainsSong || music.archiveTrackIndex() == (switchWhileLoading ? 0 : 600));
    };

    const auto favorites = [&](const QString &nativeMarker, bool expired) {
        Host host(root, true);
        MusicLibrary music(&host, content);
        const QString provider = music.provider = music.api.provider = "netease";
        music.uid = "restore-fixture";
        music.accountExpired = expired;
        music.hasMore.fill(false);
        const auto first = track(1, provider);
        const auto nativeFirst = track(2, provider);
        auto playlist = MusicData::item("playlist", "native-liked", "原生喜欢歌单", {}, provider);
        if (!nativeMarker.isEmpty()) {
            playlist[nativeMarker] = true;
            music.lists[2] = {playlist};
        }
        host.fixture = [&](const QString &route, const QJsonObject &) -> QJsonObject {
            if (route.endsWith("/detail")) {
                return {{"body", QJsonObject{{"code", 200},
                                             {"value", QJsonArray{playlist, QJsonArray{nativeFirst},
                                                                   QJsonArray{nativeFirst["id"]}}}}}};
            }
            return {};
        };
        music.lists[1] = {first};
        music.refreshArchive();
        music.restoreArchivePlaybackSelection();
        if (expired) {
            return music.current.isEmpty() && music.player.current.isEmpty();
        }
        const auto expected = nativeMarker.isEmpty() ? first["id"] : nativeFirst["id"];
        return waitFor([&] { return music.current["id"] == expected; }) && music.player.current.isEmpty() &&
               music.directory && music.directory->item["id"] ==
                   (nativeMarker.isEmpty() ? QJsonValue("archive:source:1") : playlist.value("id"));
    };

    const auto generatedSource = [&] {
        Host host(root, true);
        MusicLibrary original(&host, content);
        original.provider = original.api.provider = "siren";
        const auto first = track(1, original.provider);
        original.lists[1] = {first};
        original.refreshArchive();
        if (!original.archiveSelectTrack(0, true) || original.player.queue.collectionTemporary() ||
            original.player.queue.collectionKey() != "archive:source:1") {
            return false;
        }
        MusicLibrary music(&host, content);
        music.provider = music.api.provider = "siren";
        music.lists[1] = {first};
        music.player.queue.syncSnapshot({first}, 0, "siren:playlist:archive:source:1:喜欢的歌曲", true);
        music.player.current = first;
        music.refreshArchive();
        music.restoreArchivePlaybackSelection();
        return music.archivePlaybackKey() == "archive:source:1" && music.current["id"] == first["id"];
    };

    if (!temporaryAndEdits()) {
        qCritical() << "Temporary playback source did not survive saving, or its queue column became stale";
        return false;
    }
    if (!queueWithoutCurrent(1, 1) || !queueWithoutCurrent(-1, 0)) {
        return false;
    }
    if (!realPlaylist(true) || !realPlaylist(false) || !realPlaylist(true, true)) {
        qCritical() << "Restoring a real playlist did not load the target page or handle a removed song";
        return false;
    }
    if (!favorites("special", false) || !favorites("isFavorite", false) || !favorites({}, false) ||
        !favorites("special", true) || !generatedSource()) {
        qCritical() << "Favorites did not restore by native or generated identity";
        return false;
    }

    const auto likedTrackFromLibrary = [&]() {
        Host host(root, true);
        MusicLibrary music(&host, content);
        const QString provider = music.provider = music.api.provider = "qq";
        music.uid = "liked-switch-fixture";
        music.hasMore.fill(false);
        const auto playlist = MusicData::item("playlist", "other-playlist", "其他歌单", {}, provider);
        QJsonArray liked;
        for (int id = 1; id <= 5; ++id) {
            liked.append(track(id, provider));
        }
        music.lists[1] = liked;
        music.lists[2] = {playlist};
        music.refreshArchive();
        if (!music.openArchiveCollection(playlist, false)) {
            qCritical() << "Failed to open other playlist before switching to liked songs";
            return false;
        }
        music.selectResult(3, 1, true);
        if (!music.archiveViewing() || music.archiveSourceLane() != 1 || music.current["id"] != "4" ||
            music.archiveTrackIndex() != 3 || music.frame["mode"] != "detail") {
            qCritical() << "Selecting a liked song from another playlist did not keep archive selection"
                        << music.archiveViewing() << music.archiveSourceLane() << music.current["id"]
                        << music.archiveTrackIndex() << music.frame["mode"];
            return false;
        }
        music.selectResult(4, 1, false);
        if (!music.archiveViewing() || music.archiveSourceLane() != 1 || music.current["id"] != "5" ||
            music.archiveTrackIndex() != 4 || music.frame["mode"] != "archive") {
            qCritical() << "Previewing a liked song from library did not stay in archive mode"
                        << music.archiveViewing() << music.archiveSourceLane() << music.current["id"]
                        << music.archiveTrackIndex() << music.frame["mode"];
            return false;
        }
        return true;
    };
    if (!likedTrackFromLibrary()) {
        return false;
    }
    return true;
}

bool checkMusicGroupingSchema() {
    const auto local = MusicGrouping::modes(true);
    const auto remote = MusicGrouping::modes(false);
    const QStringList keys{"none", "artist", "album", "year", "genre", "track", "disc"};
    if (local.size() != keys.size() || remote.size() != 3) {
        qCritical() << "Music grouping mode counts differ" << local.size() << remote.size();
        return false;
    }
    for (int index = 0; index < keys.size(); ++index) {
        if (local.at(index).key != keys.at(index) || MusicGrouping::keyAt(index, true) != keys.at(index)) {
            qCritical() << "Local music grouping mode differs at" << index;
            return false;
        }
    }
    for (int index = 0; index < remote.size(); ++index) {
        if (remote.at(index).key != keys.at(index) || MusicGrouping::keyAt(index, false) != keys.at(index)) {
            qCritical() << "Remote music grouping mode differs at" << index;
            return false;
        }
    }
    if (MusicGrouping::normalize("year", false) != "none" || MusicGrouping::normalize("genre", false) != "none" ||
        MusicGrouping::normalize("track", false) != "none" || MusicGrouping::normalize("disc", false) != "none" ||
        MusicGrouping::normalize("none", true) != "none" || MusicGrouping::normalize("none", false) != "none" ||
        MusicGrouping::normalize("album", false) != "album" || MusicGrouping::normalize("album", true) != "album" ||
        MusicGrouping::normalize("year", true) != "year" ||
        MusicGrouping::normalize("artist", false) != "artist" ||
        MusicGrouping::normalize("unknown", true) != "none" || MusicGrouping::normalize("", false) != "none" ||
        MusicGrouping::keyAt(9, true) != "none" || MusicGrouping::keyAt(-1, false) != "none") {
        qCritical() << "Music grouping normalization or key lookup differs";
        return false;
    }
    return true;
}

bool checkLocalMusicGrouping(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    MusicLibrary music(&host, content);
    music.provider = "local";
    music.api.provider = "local";
    music.columns = {"搜索结果", "喜欢的歌曲", "本地歌曲", "歌单", "专辑"};
    auto first = song(1);
    first["title"] = "Alpha";
    first["artist"] = "歌手甲";
    first["artists"] = QJsonArray{QJsonObject{{"id", "artist-a"}, {"name", "歌手甲"}}};
    first["album"] = "Album A";
    first["albumID"] = "a1";
    first["date"] = "2019-05-01";
    first["genre"] = "Rock";
    first["trackNumber"] = "1/12";
    first["discNumber"] = "1/2";
    auto second = song(2);
    second["title"] = "Beta";
    second["artist"] = "歌手乙";
    second["artists"] = QJsonArray{QJsonObject{{"id", "artist-b"}, {"name", "歌手乙"}}};
    second["album"] = "Album B";
    second["albumID"] = "b1";
    second["date"] = "2020";
    second["genre"] = "Jazz";
    second["trackNumber"] = 10;
    second["discNumber"] = 2;
    auto third = song(3);
    third["title"] = "Gamma";
    third["artist"] = "歌手甲";
    third["artists"] =
        QJsonArray{QJsonObject{{"id", "artist-a"}, {"name", "歌手甲"}},
                   QJsonObject{{"id", "artist-a"}, {"name", "歌手甲"}}};
    third["album"] = "Album A";
    third["albumID"] = "a1";
    third["date"] = "abcd";
    third["genre"] = "";
    third["trackNumber"] = "0";
    third["discNumber"] = "-3";
    auto fourth = song(4);
    fourth["title"] = "Delta";
    fourth["artist"] = "歌手丙";
    fourth["artists"] = QJsonArray{};
    fourth["album"] = "Album C";
    fourth["albumID"] = "";
    fourth["date"] = "";
    fourth["genre"] = " JAZZ ";
    fourth["trackNumber"] = "3";
    fourth["discNumber"] = "";
    const QJsonArray songs{first, second, third, fourth};
    music.lists[2] = songs;
    music.totals[2] = songs.size();
    music.hasMore.fill(false);
    music.selectedLane = 2;
    music.refreshArchive();
    const QJsonObject frame{{"mode", "archive"}, {"selected", 0}, {"detail", 1}, {"viewer", false}};
    music.frame = frame;
    constexpr double width = 393. * 1080 / 852;
    double time = 1.;
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = true;
    hud.openModal("saved");
    // 紧凑模式由首次 draw 的宽度决定；先绘制再切换栏目，才能走紧凑页的 collection action。
    hud.draw(frame, width, time);
    hud.action("music:collection:2");
    const auto hasGroupAction = [](const QJsonArray &hits) {
        for (const auto &value : hits) {
            if (value.toObject()["action"].toString().startsWith("music:group:")) {
                return true;
            }
        }
        return false;
    };
    hud.draw(frame, width, ++time);
    for (int index = 0; index < 7; ++index) {
        if (!hasAction(hud.hits, "music:group:" + QString::number(index))) {
            qCritical() << "Missing local grouping hit" << index;
            return false;
        }
    }
    music.lists[3] = QJsonArray{MusicData::item("playlist", "hidden-playlist", "隐藏歌单")};
    hud.action("music:collection:3");
    hud.draw(frame, width, ++time);
    if (hasGroupAction(hud.hits)) {
        qCritical() << "Non-song saved collection still showed grouping";
        return false;
    }
    music.lists[4] = QJsonArray{};
    hud.action("music:collection:4");
    hud.draw(frame, width, ++time);
    if (hasGroupAction(hud.hits)) {
        qCritical() << "Empty saved collection still showed grouping";
        return false;
    }
    hud.action("music:collection:2");
    hud.draw(frame, width, ++time);
    const auto groupsMatch = [&](const QString &mode, int index, const QJsonObject &counts,
                                 const QJsonObject &titles) {
        hud.action("music:group:" + QString::number(index));
        hud.draw(frame, width, ++time);
        if (hud.groupBy != mode || !hud.activeGroup.isEmpty()) {
            qCritical() << "Grouping action changed the wrong mode" << mode << hud.groupBy << hud.activeGroup;
            return false;
        }
        QSet<QString> seen;
        for (const auto &row : hud.rows(2)) {
            const auto value = row.value;
            if (value["kind"].toString() != "group") {
                qCritical() << "Grouped rows contain a non-group entry" << mode << value;
                return false;
            }
            const auto key = value["key"].toString();
            const auto title = value["title"].toString();
            const int count = value["id"].toString().toInt();
            if (!counts.contains(key) || counts.value(key).toInt() != count ||
                !value["artist"].toString().contains(QString::number(count)) ||
                (titles.contains(key) && titles.value(key).toString() != title)) {
                qCritical() << "Grouped row metadata differs" << mode << key << title << count << value;
                return false;
            }
            if (seen.contains(key)) {
                qCritical() << "Grouped rows contain a duplicate key" << mode << key;
                return false;
            }
            seen.insert(key);
        }
        if (seen.size() != counts.size()) {
            qCritical() << "Grouped row set differs" << mode << seen.size() << counts.size();
            return false;
        }
        return true;
    };
    if (!groupsMatch("artist", 1,
                     QJsonObject{{"artist:artist-a", 2}, {"artist:artist-b", 1}, {"name:歌手丙", 1}},
                     QJsonObject{{"artist:artist-a", "歌手甲"}, {"artist:artist-b", "歌手乙"},
                                 {"name:歌手丙", "歌手丙"}}) ||
        !groupsMatch("album", 2,
                     QJsonObject{{"album:a1", 2}, {"album:b1", 1}, {"album-name:Album C", 1}},
                     QJsonObject{{"album-name:Album C", "Album C"}}) ||
        !groupsMatch("year", 3, QJsonObject{{"year:2019", 1}, {"year:2020", 1}, {"year:unknown", 2}},
                     QJsonObject{{"year:2019", "2019"}, {"year:unknown", "未知年份"}}) ||
        !groupsMatch("genre", 4,
                     QJsonObject{{"genre:Rock", 1}, {"genre:Jazz", 1}, {"genre:JAZZ", 1},
                                 {"genre:unknown", 1}},
                     QJsonObject{{"genre:Jazz", "Jazz"}, {"genre:JAZZ", "JAZZ"},
                                 {"genre:unknown", "未知流派"}}) ||
        !groupsMatch("track", 5,
                     QJsonObject{{"track:01", 1}, {"track:10", 1}, {"track:03", 1}, {"track:unknown", 1}},
                     QJsonObject{{"track:unknown", "未知音轨"}}) ||
        !groupsMatch("disc", 6, QJsonObject{{"disc:01", 1}, {"disc:02", 1}, {"disc:unknown", 2}},
                     QJsonObject{{"disc:unknown", "未知碟号"}})) {
        return false;
    }
    hud.action("music:group:3");
    hud.draw(frame, width, ++time);
    const QString yearKey = "year:2019";
    hud.action("music:expand:" + QString::fromUtf8(QUrl::toPercentEncoding(yearKey)));
    hud.draw(frame, width, ++time);
    if (hud.activeGroup != yearKey || hud.groupBy != "year" ||
        !hasAction(hud.hits, "music:group-back") || hud.rows(2).size() != 1 ||
        hud.rows(2).first().value["title"].toString() != "Alpha") {
        qCritical() << "Expanded year group did not narrow rows or expose back control" << hud.activeGroup
                    << hud.groupBy << hud.rows(2).size();
        return false;
    }
    int resultHits = 0;
    for (const auto &value : hud.hits) {
        if (value.toObject()["action"].toString().startsWith("music:result:2:")) {
            ++resultHits;
        }
    }
    if (resultHits != 1) {
        qCritical() << "Expanded group result hit count differs" << resultHits;
        return false;
    }
    hud.action("music:group-back");
    hud.draw(frame, width, ++time);
    if (!hud.activeGroup.isEmpty() || hud.rows(2).size() != 3) {
        qCritical() << "Returning from group expansion did not restore group rows";
        return false;
    }
    hud.action("music:group:3");
    hud.draw(frame, width, ++time);
    hud.action("music:expand:" + QString::fromUtf8(QUrl::toPercentEncoding(yearKey)));
    hud.draw(frame, width, ++time);
    hud.action("music:collection:2");
    hud.draw(frame, width, ++time);
    if (!hud.activeGroup.isEmpty()) {
        qCritical() << "Switching collected lane retained an active group";
        return false;
    }
    hud.action("music:group:3");
    hud.draw(frame, width, ++time);
    hud.action("music:expand:" + QString::fromUtf8(QUrl::toPercentEncoding(yearKey)));
    hud.draw(frame, width, ++time);
    hud.action("music:kind:0");
    hud.draw(frame, width, ++time);
    if (!hud.activeGroup.isEmpty()) {
        qCritical() << "Switching result kind retained an active group";
        return false;
    }
    hud.closeModal();
    hud.openModal("search");
    hud.draw(frame, width, ++time);
    if (hasGroupAction(hud.hits)) {
        qCritical() << "Aggregate compact search still showed grouping";
        return false;
    }
    auto directory = std::make_shared<MusicDirectory>();
    directory->item = MusicData::item("playlist", "local-playlist", "本地歌单");
    directory->item["trackCount"] = songs.size();
    directory->songs = songs;
    QJsonArray ids;
    for (const auto &value : songs) {
        ids.append(value.toObject()["id"]);
    }
    directory->ids = ids;
    directory->cursor = ids.size();
    directory->parentLane = 2;
    music.directory = directory;
    music.current = directory->item;
    music.selectedLane = 2;
    music.tracks = songs;
    music.trackIDs = ids;
    music.trackCursor = ids.size();
    music.frame = frame;
    hud.closeModal();
    hud.draw(frame, width, ++time);
    hud.action("mobile:playlist-search");
    hud.draw(frame, width, ++time);
    if (!hud.state()["playlistSearchScoped"].toBool() || !hud.state()["playlistSearchComplete"].toBool() ||
        hasGroupAction(hud.hits)) {
        qCritical() << "Scoped compact search still showed grouping controls"
                    << hud.state()["playlistSearchScoped"] << hud.state()["playlistSearchComplete"]
                    << hasGroupAction(hud.hits);
        return false;
    }
    hud.action("provider:" + hudTestProvider());
    hud.draw(frame, width, ++time);
    if (!hud.activeGroup.isEmpty() || hud.groupBy != "none") {
        qCritical() << "Provider switch did not clear active group and normalize to remote modes"
                    << hud.activeGroup << hud.groupBy;
        return false;
    }
    {
        music.provider = "local";
        music.api.provider = "local";
        music.lists[2] = songs;
        music.selectedLane = 2;
        NativeHud desktop(&host, &glyphs, &music, {});
        desktop.reduced = true;
        desktop.openModal("saved");
        desktop.draw(frame, 1920, ++time);
        desktop.action("music:collection:2");
        desktop.draw(frame, 1920, ++time);
        for (int index = 0; index < 7; ++index) {
            if (!hasAction(desktop.hits, "music:group:" + QString::number(index))) {
                qCritical() << "Desktop local library missing grouping hit" << index;
                return false;
            }
        }
        music.provider = "siren";
        music.api.provider = "siren";
        NativeHud online(&host, &glyphs, &music, {});
        online.reduced = true;
        online.openModal("saved");
        online.draw(frame, 1920, ++time);
        online.action("music:collection:2");
        online.draw(frame, 1920, ++time);
        for (int index = 0; index < 3; ++index) {
            if (!hasAction(online.hits, "music:group:" + QString::number(index))) {
                qCritical() << "Desktop online library missing grouping hit" << index;
                return false;
            }
        }
        for (int index = 3; index < 7; ++index) {
            if (hasAction(online.hits, "music:group:" + QString::number(index))) {
                qCritical() << "Desktop online library exposed local grouping hit" << index;
                return false;
            }
        }
    }
    {
        NativeScene scene(root);
        scene.resize(width, 1080);
        NativeApplication app(&host, &glyphs, &scene, content);
        app.music.provider = "local";
        app.music.api.provider = "local";
        const auto saved = app.sessionState();
        auto localSaved = saved;
        auto localView = localSaved["view"].toObject();
        localView["groupBy"] = "genre";
        localView["activeGroup"] = "genre:Rock";
        localSaved["view"] = localView;
        if (!app.restoreSessionState(localSaved) || app.hud.groupBy != "genre" ||
            app.hud.activeGroup != "genre:Rock") {
            qCritical() << "Session restore dropped a valid local grouping" << app.hud.groupBy
                        << app.hud.activeGroup;
            return false;
        }
        auto remoteSaved = saved;
        auto remoteLibrary = remoteSaved["library"].toObject();
        remoteLibrary["provider"] = "siren";
        remoteSaved["library"] = remoteLibrary;
        auto remoteView = remoteSaved["view"].toObject();
        remoteView["groupBy"] = "year";
        remoteView["activeGroup"] = "year:2019";
        remoteSaved["view"] = remoteView;
        app.music.provider = "siren";
        app.music.api.provider = "siren";
        if (!app.restoreSessionState(remoteSaved) || app.hud.groupBy != "none" || !app.hud.activeGroup.isEmpty()) {
            qCritical() << "Session restore kept an invalid remote grouping" << app.hud.groupBy
                        << app.hud.activeGroup;
            return false;
        }
    }
    return true;
}

bool checkArchiveGapAndTemporaryNumbering(const QString &root, const QJsonObject &content) {
    Host host(root, true);
    const SearchProviderFixture providers(
        root,
        {{"id", "netease"},
         {"display", QJsonObject{{"name", "网易云音乐"}}},
         {"capabilities", QJsonObject{{"search", true}, {"likedAlbums", true}}},
         {"operations",
          QJsonObject{{"search", true}, {"userPlaylists", true}, {"likedAlbums", true}}}});
    MusicLibrary music(&host, content);
    music.provider = "netease";
    music.api.provider = "netease";
    music.uid = "u-gap";
    music.lists[1] = QJsonArray{song(1)};
    music.totals[1] = 1;
    music.hasMore[1] = false;
    QJsonArray playlists;
    playlists.append(MusicData::item("playlist", "pl-1", "能量充电", "", music.provider));
    music.lists[2] = playlists;
    music.totals[2] = 1;
    music.hasMore[2] = false;
    QJsonArray albums;
    for (int i = 0; i < 198; ++i) {
        albums.append(MusicData::item("album", QStringLiteral("al-%1").arg(i),
                                      QStringLiteral("Album %1").arg(i), "", music.provider));
    }
    music.lists[4] = albums;
    music.totals[4] = 226;
    music.hasMore[4] = true;
    int albumPageRequests = 0;
    host.fixture = [&](QString route, QJsonObject parameters) -> QJsonObject {
        if (route.startsWith("/native/siren/")) {
            return QJsonObject{{"body", QJsonObject{{"code", 500}, {"message", "ignored"}}}};
        }
        const auto operation = route.section('/', 3, 3);
        if (operation == "likedAlbums" || route.endsWith("/likedAlbums")) {
            ++albumPageRequests;
            QJsonArray items;
            for (int i = 198; i < 226; ++i) {
                items.append(MusicData::item("album", QStringLiteral("al-%1").arg(i),
                                             QStringLiteral("Album %1").arg(i), "", music.provider));
            }
            return QJsonObject{
                {"body", QJsonObject{{"code", 200}, {"items", items}, {"total", 226}, {"more", false},
                                     {"rawCount", 28}}}};
        }
        if (operation == "detail" || route.endsWith("/detail")) {
            const auto item = parameters["args"].toArray().at(0).toObject();
            const QJsonArray songs{song(1)};
            const QJsonArray ids{song(1)["id"]};
            const QJsonValue value = QJsonArray{item, songs, ids};
            return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", value}}}};
        }
        return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", QJsonArray{}}}}};
    };
    const auto waitFor = [](const auto &predicate) {
        QElapsedTimer timer;
        timer.start();
        while (!predicate() && timer.elapsed() < 1500) {
            QCoreApplication::processEvents();
            QThread::msleep(1);
        }
        return predicate();
    };
    music.refreshArchive();
    const auto discovered = MusicData::item("playlist", "stranger-229", "陌生歌单", "", music.provider);
    if (!music.openArchiveCollection(discovered, false, true)) {
        qCritical() << "Gap check failed to open temporary discovery collection";
        return false;
    }
    const int discoverPosBeforeLoad = music.archiveColumnPosition();
    if (discoverPosBeforeLoad != 228) {
        qCritical() << "Temporary discovery column stole unloaded permanent positions:"
                    << discoverPosBeforeLoad << "expected 228 (display 229)";
        return false;
    }
    if (music.archiveColumnStepOffset(true) != -1 || music.archiveColumnStepOffset(false) != 1) {
        qCritical() << "Archive column step offset did not stay contiguous across unloaded gap:"
                    << music.archiveColumnStepOffset(true) << music.archiveColumnStepOffset(false);
        return false;
    }
    // 补齐剩余 28 张专辑后，常驻列占 0..227，临时列仍为 228（展示 229），全程无断号。
    QJsonArray fullAlbums = albums;
    for (int i = 198; i < 226; ++i) {
        fullAlbums.append(MusicData::item("album", QStringLiteral("al-%1").arg(i),
                                          QStringLiteral("Album %1").arg(i), "", music.provider));
    }
    music.lists[4] = fullAlbums;
    music.totals[4] = 226;
    music.hasMore[4] = false;
    music.refreshArchive();
    if (music.archiveColumnPosition() != 228) {
        qCritical() << "Temporary discovery column shifted after remaining albums loaded:"
                    << music.archiveColumnPosition();
        return false;
    }
    const auto searchPlaylist = MusicData::item("playlist", "search-only", "检索歌单", "", music.provider);
    if (!music.openSearchCollection(searchPlaylist) || music.archiveColumnPosition() != 229) {
        qCritical() << "Second active temporary column was not packed immediately after discovery:"
                    << music.archiveColumnPosition();
        return false;
    }
    // 验证仅有 SearchKey 时也紧跟常驻列末尾，无空槽。
    MusicLibrary searchOnly(&host, content);
    searchOnly.provider = "netease";
    searchOnly.api.provider = "netease";
    searchOnly.uid = "u-gap-2";
    searchOnly.lists[1] = QJsonArray{song(1)};
    searchOnly.totals[1] = 1;
    searchOnly.hasMore[1] = false;
    searchOnly.lists[2] = playlists;
    searchOnly.totals[2] = 1;
    searchOnly.hasMore[2] = false;
    searchOnly.lists[4] = fullAlbums;
    searchOnly.totals[4] = 226;
    searchOnly.hasMore[4] = false;
    searchOnly.refreshArchive();
    if (!searchOnly.openSearchCollection(searchPlaylist) || searchOnly.archiveColumnPosition() != 228) {
        qCritical() << "Search-only temporary column left a gap after permanent columns:"
                    << searchOnly.archiveColumnPosition();
        return false;
    }
    // 验证俯瞰模式停留到已加载末尾（position 199）时触发 loadMoreSource(4)。
    MusicLibrary paging(&host, content);
    paging.provider = "netease";
    paging.api.provider = "netease";
    paging.uid = "u-gap-3";
    // 先排空构造期异步事件，避免默认来源的初始化回调覆盖后续测试数据。
    QCoreApplication::processEvents();
    paging.lists[1] = QJsonArray{song(1)};
    paging.totals[1] = 1;
    paging.hasMore[1] = false;
    paging.lists[2] = playlists;
    paging.totals[2] = 1;
    paging.hasMore[2] = false;
    paging.lists[4] = albums;
    paging.totals[4] = 226;
    paging.hasMore[4] = true;
    paging.refreshArchive();
    if (paging.archiveColumns().size() != 200 || !paging.hasMore[4]) {
        qCritical() << "Paging fixture did not initialize expected 200 columns with more albums"
                    << paging.archiveColumns().size() << paging.hasMore[4];
        return false;
    }
    paging.prefetchArchiveOverview(199);
    if (!waitFor([&] { return albumPageRequests > 0; })) {
        qCritical() << "Overview dwell near loaded tail did not trigger loadMoreSource for albums";
        return false;
    }

    // 验证 3D 普通浏览模式下非连续 position 仍映射为连续物理架位，无空缺断层。
    NativeScene scene(root);
    if (!scene.ready()) {
        qCritical() << "NativeScene failed to initialize for gap check";
        return false;
    }
    scene.resize(1920, 1080);
    scene.reduced(true);
    scene.setMode("archive");
    QJsonArray tracks;
    for (int i = 0; i < 6; ++i) {
        tracks.append(song(i + 1));
    }
    QJsonArray sparseColumns;
    for (int pos = 0; pos < 200; ++pos) {
        sparseColumns.append(QJsonObject{{"position", pos},
                                         {"key", QStringLiteral("perm-%1").arg(pos)},
                                         {"title", QStringLiteral("Col %1").arg(pos)},
                                         {"songs", tracks},
                                         {"selected", 0}});
    }
    sparseColumns.append(QJsonObject{{"position", 228},
                                     {"key", "archive:discover"},
                                     {"title", "陌生歌单"},
                                     {"songs", tracks},
                                     {"selected", 0}});
    const auto checkNoDrawnLaneGap = [&](int focusPos) {
        scene.setArchiveColumns(sparseColumns, focusPos, 0);
        scene.sample(1.0);
        const auto ids = scene.drawBuffers.value(10).ids;
        QSet<int> drawnLanes;
        for (const auto id : ids) {
            const int lane = qint16(id >> 16);
            drawnLanes.insert(lane);
        }
        if (drawnLanes.size() < 2) {
            qCritical() << "Expected multiple visible lanes at focus" << focusPos << "got" << drawnLanes;
            return false;
        }
        const auto [minIt, maxIt] = std::minmax_element(drawnLanes.cbegin(), drawnLanes.cend());
        for (int lane = *minIt; lane <= *maxIt; ++lane) {
            if (!drawnLanes.contains(lane)) {
                qCritical() << "3D archive rack gap detected at focus" << focusPos
                            << "missing lane" << lane << "in range" << *minIt << ".." << *maxIt;
                return false;
            }
        }
        return true;
    };
    if (!checkNoDrawnLaneGap(0) || !checkNoDrawnLaneGap(199) || !checkNoDrawnLaneGap(228)) {
        return false;
    }
    // 俯瞰模式下临时列仍显示逻辑序号 228（code 229）。
    scene.setArchiveGesture(true);
    const auto overviewFrame = scene.sample(1.2);
    bool foundTempLabel = false;
    bool foundTempIndex = false;
    for (const auto &v : overviewFrame["archiveHudLabels"].toArray()) {
        const auto obj = v.toObject();
        if (obj["key"] == "archive:discover") {
            foundTempLabel = obj["position"].toInt(-1) == 228;
        }
    }
    for (const auto &v : overviewFrame["archiveIndexItems"].toArray()) {
        const auto obj = v.toObject();
        if (obj["position"].toInt(-1) == 228 && qRound(obj["code"].toDouble()) == 229) {
            foundTempIndex = true;
        }
    }
    if (!foundTempLabel || !foundTempIndex) {
        qCritical() << "Overview lost logical numbering 229 for sparse temporary column"
                    << foundTempLabel << foundTempIndex;
        return false;
    }
    // 在聚焦 228 时补齐 200..227，验证镜头水平偏移无跳变、当前列仍为 archive:discover。
    scene.setArchiveGesture(false);
    scene.sample(1.3);
    const double cameraOffsetBeforeFill = scene.archiveLaneCameraOffset();
    QJsonArray denseColumns;
    for (int pos = 0; pos < 228; ++pos) {
        denseColumns.append(QJsonObject{{"position", pos},
                                        {"key", QStringLiteral("perm-%1").arg(pos)},
                                        {"title", QStringLiteral("Col %1").arg(pos)},
                                        {"songs", tracks},
                                        {"selected", 0}});
    }
    denseColumns.append(QJsonObject{{"position", 228},
                                    {"key", "archive:discover"},
                                    {"title", "陌生歌单"},
                                    {"songs", tracks},
                                    {"selected", 0}});
    scene.setArchiveColumns(denseColumns, 228, 0);
    scene.sample(1.35);
    const double cameraOffsetAfterFill = scene.archiveLaneCameraOffset();
    if (std::abs(cameraOffsetAfterFill - cameraOffsetBeforeFill) > 0.05) {
        qCritical() << "Camera jumped horizontally when filling positions 200..227:"
                    << cameraOffsetBeforeFill << "->" << cameraOffsetAfterFill;
        return false;
    }
    return true;
}

static bool checkPortraitScrollToTop(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    MusicLibrary music(&host, content);
    QJsonArray tracks;
    for (int i = 1; i <= 12; ++i) {
        tracks.append(MusicData::item("song", QString::number(900 + i),
                                      QStringLiteral("Track %1").arg(i), {}, "netease"));
    }
    music.lists[0] = tracks;
    music.selectedLane = 0;
    music.selectLibraryIndex(6);
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = false;
    constexpr double width = 393. * 1080. / 852.;
    const QJsonObject archiveFrame{{"mode", "archive"}, {"detail", 0.}};
    double time = 10.;
    hud.draw(archiveFrame, width, time);
    if (!hud.scrollToTop()) {
        qCritical() << "Portrait archive scrollToTop should succeed when scrolled past top";
        return false;
    }
    hud.draw(archiveFrame, width, time + .16);
    hud.draw(archiveFrame, width, time + .40);
    if (hud.scrollToTop()) {
        qCritical() << "Portrait archive scrollToTop did not reach top after animation";
        return false;
    }
    if (music.libraryIndex() != 0) {
        qCritical() << "Portrait archive scrollToTop did not select first track" << music.libraryIndex();
        return false;
    }
    // 选择专辑模式：滚动到底部后调用 scrollToTop 应预览第 0 张专辑。
    QJsonArray overviewItems;
    for (int i = 0; i < 8; ++i) {
        overviewItems.append(QJsonObject{
            {"id", QString::number(i)},
            {"title", QStringLiteral("Album %1").arg(i)},
            {"kind", "album"},
            {"position", i},
        });
    }
    hud.setArchiveOverviewSelection(5, true, true, overviewItems);
    int previewed = -1;
    QObject::connect(&hud, &NativeHud::archiveOverviewPreviewRequested, &hud,
                     [&previewed](int pos) { previewed = pos; });
    time += 1.;
    hud.draw(archiveFrame, width, time);
    if (!hud.scrollToTop()) {
        qCritical() << "Archive overview scrollToTop should succeed when scrolled past top";
        return false;
    }
    hud.draw(archiveFrame, width, time + .40);
    if (previewed != 0) {
        qCritical() << "Archive overview scrollToTop did not preview index 0, got" << previewed;
        return false;
    }
    // 发现页面：滚动后调用 scrollToTop 应平滑回到顶部；中途手动滚动会取消自动回顶。
    music.provider = music.api.provider = "netease";
    hud.openModal("discover");
    if (hud.modal != "discover") {
        qCritical() << "Failed to open discover modal for scrollToTop test:" << hud.modal;
        return false;
    }
    QJsonArray discoverItems;
    for (int i = 0; i < 12; ++i) {
        discoverItems.append(MusicData::item("playlist", QString::number(500 + i),
                                             QStringLiteral("Discover %1").arg(i), {}, "netease"));
    }
    MusicDiscover::SectionState discoverState;
    discoverState.items = discoverItems;
    music.discover->sections.insert("recommend", discoverState);
    music.discover->sections.insert("daily", discoverState);
    music.discover->sections.insert("newSongs", discoverState);
    music.discover->sections.insert("history", discoverState);
    time += 2.;
    hud.draw(archiveFrame, width, time);
    hud.wheel(width * .5, 500., -600., std::nullopt, 600.);
    hud.draw(archiveFrame, width, time + .05);
    if (!hud.scrollToTop()) {
        qCritical() << "Discover page scrollToTop should succeed when scrolled past top";
        return false;
    }
    hud.draw(archiveFrame, width, time + .16);
    hud.draw(archiveFrame, width, time + .42);
    if (hud.scrollToTop()) {
        qCritical() << "Discover page scrollToTop did not reach top after animation";
        return false;
    }
    // 桌面宽屏不应响应竖屏返回顶部。
    hud.draw(archiveFrame, 1920., time + 1.);
    if (hud.scrollToTop()) {
        qCritical() << "Desktop layout must ignore portrait scrollToTop";
        return false;
    }
    return true;
}

static bool checkPortraitGpuTransitionComposition(const QString &root, Glyphs &glyphs,
                                                    const QJsonObject &content) {
    Host host(root, true);
    MusicLibrary music(&host, content);
    music.current = QJsonObject{{"key", "gpu-trans-track"},
                                {"id", "gpu-trans-track"},
                                {"kind", "song"},
                                {"title", "Test Song"},
                                {"artist", "Test Artist"},
                                {"album", "Test Album"}};
    music.player.current = music.current;
    music.player.state["playing"] = true;
    music.player.state["durationMs"] = 180000;
    music.player.state["positionMs"] = 30000;
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = false;
    hud.dark = true;
    const double stageWidth = 393. * 1080. / 852.;
    const auto draw = [&](const QString &mode, double detail, double time) {
        QJsonObject frame{{"mode", mode}, {"detail", detail}, {"viewer", false}, {"glassCase", false}};
        hud.draw(frame, stageWidth, time);
    };

    // 稳态资料库：不进入 GPU 过渡合成。
    draw("archive", 0.0, 0.1);
    if (hud.transitionComposition().active) {
        qCritical() << "Settled archive should not activate GPU transition composition";
        return false;
    }

    // 进入播放页过渡：两帧的旧/新页命令快照保持不变，仅透明度和位移变化。
    draw("detail", 0.25, 0.2);
    const auto enter1 = hud.transitionComposition();
    if (!enter1.active || enter1.outgoingCommands.isEmpty() || enter1.incomingCommands.isEmpty()) {
        qCritical() << "Archive->detail transition should activate GPU composition with both snapshots";
        return false;
    }
    draw("detail", 0.65, 0.3);
    const auto enter2 = hud.transitionComposition();
    if (!enter2.active || enter2.outgoingCommands != enter1.outgoingCommands ||
        enter2.incomingCommands != enter1.incomingCommands ||
        enter2.incomingOpacity <= enter1.incomingOpacity ||
        enter2.outgoingOpacity >= enter1.outgoingOpacity) {
        qCritical() << "Archive->detail transition snapshots should stay stable while opacity animates";
        return false;
    }

    // 返回资料库过渡：同样走 GPU 合成。
    draw("detail", 1.0, 0.4);
    draw("archive", 0.7, 0.5);
    const auto exit1 = hud.transitionComposition();
    draw("archive", 0.3, 0.6);
    const auto exit2 = hud.transitionComposition();
    if (!exit1.active || !exit2.active || exit2.outgoingCommands != exit1.outgoingCommands ||
        exit2.incomingCommands != exit1.incomingCommands ||
        exit2.incomingOpacity <= exit1.incomingOpacity) {
        qCritical() << "Detail->archive transition should use stable GPU composition snapshots";
        return false;
    }

    // 在转场中直接旋转，不能靠减弱动态预先清除快照。
    hud.draw(QJsonObject{{"mode", "archive"}, {"detail", 0.25}, {"viewer", false}, {"glassCase", false}},
             1920., 0.62);
    const auto &landscape = hud.transitionComposition();
    if (landscape.active || !landscape.outgoingCommands.isEmpty() || !landscape.incomingCommands.isEmpty() ||
        hud.commands.isEmpty() || hud.hits.isEmpty()) {
        qCritical() << "Rotating during transition should discard portrait snapshots and draw landscape HUD";
        return false;
    }
    draw("archive", 0.0, 0.65);
    if (hud.transitionComposition().active) {
        qCritical() << "Returning to portrait should not resume the old transition";
        return false;
    }

    // 减弱动态与桌面宽屏：不启用 GPU 过渡合成。
    hud.reduced = true;
    draw("detail", 1.0, 0.7);
    draw("archive", 0.5, 0.8);
    if (hud.transitionComposition().active) {
        qCritical() << "Reduced motion should not activate GPU transition composition";
        return false;
    }
    hud.reduced = false;
    QJsonObject desktopFrame{{"mode", "detail"}, {"detail", 1.0}, {"viewer", false}, {"glassCase", false}};
    hud.draw(desktopFrame, 1920., 0.9);
    desktopFrame["mode"] = "archive";
    desktopFrame["detail"] = 0.5;
    hud.draw(desktopFrame, 1920., 1.0);
    if (hud.transitionComposition().active) {
        qCritical() << "Desktop layout should not activate portrait GPU transition composition";
        return false;
    }
    return true;
}

static bool checkPortraitFrostRetain(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    MusicLibrary music(&host, content);
    music.current = QJsonObject{{"key", "frost-track"},
                                {"id", "frost-track"},
                                {"kind", "song"},
                                {"title", "Test Song"},
                                {"artist", "Test Artist"},
                                {"album", "Test Album"}};
    music.player.current = music.current;
    music.player.state["playing"] = true;
    music.player.state["durationMs"] = 180000;
    music.player.state["positionMs"] = 30000;
    NativeHud hud(&host, &glyphs, &music, {});
    hud.reduced = false;
    hud.dark = true;
    const double stageWidth = 393. * 1080. / 852.;
    const auto draw = [&](const QString &mode, double detail, double time) {
        QJsonObject frame{{"mode", mode}, {"detail", detail}, {"viewer", false}, {"glassCase", false}};
        hud.draw(frame, stageWidth, time);
    };

    // 1. 稳定停留在紧凑竖屏播放详情页：songPanelOpacity 为 1，无 retain。
    draw("detail", 1.0, 0.1);
    auto state = hud.state();
    if (state["songPanelRetain"].toBool() || std::abs(state["songPanelOpacity"].toDouble(-1.) - 1.0) > .01) {
        qCritical() << "Portrait detail should have songPanelOpacity=1 without retain" << state;
        return false;
    }

    // 2. 返回资料库途中（detail 从 0.85 -> 0.45）：保留磨砂蒙版，透明度随 detail 平滑下降。
    draw("archive", 0.85, 0.2);
    state = hud.state();
    const double op85 = state["songPanelOpacity"].toDouble(-1.);
    if (!state["songPanelRetain"].toBool() || std::abs(op85 - 0.85) > .02) {
        qCritical() << "Returning to archive at detail=0.85 should retain frost with opacity~0.85" << state;
        return false;
    }
    draw("archive", 0.45, 0.3);
    state = hud.state();
    const double op45 = state["songPanelOpacity"].toDouble(-1.);
    if (!state["songPanelRetain"].toBool() || std::abs(op45 - 0.45) > .02 || op45 >= op85) {
        qCritical() << "Returning to archive at detail=0.45 should fade frost monotonically" << state;
        return false;
    }

    // 3. 返回完成（detail=0）：清除 songPanelRetain，透明度归零（或字段移除）。
    draw("archive", 0.0, 0.4);
    state = hud.state();
    if (state["songPanelRetain"].toBool() || state["songPanelOpacity"].toDouble(0.) > .001) {
        qCritical() << "Settled archive should clear songPanelRetain and zero opacity" << state;
        return false;
    }

    // 4. 开启减弱动态：返回资料库时不残留 songPanelRetain。
    hud.reduced = true;
    draw("detail", 1.0, 0.5);
    draw("archive", 0.5, 0.6);
    state = hud.state();
    if (state["songPanelRetain"].toBool() || state["songPanelOpacity"].toDouble(0.) > .001) {
        qCritical() << "Reduced motion should not retain song panel frost" << state;
        return false;
    }

    // 5. 桌面宽屏不受影响。
    hud.reduced = false;
    QJsonObject desktopFrame{{"mode", "detail"}, {"detail", 1.0}, {"viewer", false}, {"glassCase", false}};
    hud.draw(desktopFrame, 1920., 0.7);
    desktopFrame["mode"] = "archive";
    desktopFrame["detail"] = 0.5;
    hud.draw(desktopFrame, 1920., 0.8);
    state = hud.state();
    if (state["songPanelRetain"].toBool() || state.contains("songPanelOpacity")) {
        qCritical() << "Desktop layout should not set songPanelRetain or songPanelOpacity" << state;
        return false;
    }
    return true;
}

bool runNativeHudChecks(const QString &root, Glyphs &glyphs) {
    Host host(root, true);
    const bool settingsSchemaOk = checkSettingsSchema();
    const auto content = QJsonDocument::fromJson(host.read("slots.json").toUtf8()).object();
    // 单项检查失败时输出名称，避免回归报告只剩总数而无法定位。
    const auto record = [](const char *name, bool passed) {
        if (!passed) {
            qCritical() << "Native HUD check failed:" << name;
        }
        return passed;
    };
    bool ok = settingsSchemaOk;
    ok &= record("music grouping schema", checkMusicGroupingSchema());
    ok &= record("local music tag grouping", checkLocalMusicGrouping(root, glyphs, content));
    ok &= record("desktop HUD routing", checkDesktopHudRouting(host, glyphs, root, content));
    ok &= record("desktop archive label atlas", checkArchiveHudAtlas());
    ok &= record("archive gap and temporary numbering", checkArchiveGapAndTemporaryNumbering(root, content));
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS) || (defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID))
    ok &= record("acoustic tuning", checkAcousticTuning(host, glyphs, content));
    ok &= record("settings category highlight", checkSettingsCategoryHighlight(host, glyphs, content));
    ok &= record("rehearsal settings and continuous mix", checkRehearsalSettings(host, glyphs, content));
    ok &= record("settings floating dropdown", checkSettingsDropdown(host, glyphs, content));
    ok &= record("desktop settings fade", checkDesktopSettingsFade(host, glyphs, content));
#endif
    ok &= record("portrait settings", checkPortraitSettings(host, glyphs, content));
    ok &= record("portrait scroll to top", checkPortraitScrollToTop(root, glyphs, content));
    ok &= record("portrait frost retain", checkPortraitFrostRetain(root, glyphs, content));
    ok &= record("portrait gpu transition composition",
                 checkPortraitGpuTransitionComposition(root, glyphs, content));
    ok &= record("supersampling settings", checkSupersamplingSettings(host, glyphs, content));
    ok &= record("render scale stepper labels", checkRenderScaleStepper(glyphs));
    ok &= record("play button styles", checkPlayButtonStyles(glyphs));
    ok &= record("desktop lyrics browsing", checkLyricsBrowsing(host, glyphs, content, 1920));
    ok &= record("compact lyrics browsing", checkLyricsBrowsing(host, glyphs, content, 393. * 1080 / 852));
    ok &= record("desktop untimed Cantonese lyrics", checkUntimedCantoneseHud(root, glyphs, content, 1920));
    ok &= record("compact untimed Cantonese lyrics",
                 checkUntimedCantoneseHud(root, glyphs, content, 393. * 1080 / 852));
    ok &= record("lyric pronunciation alignment and controls", checkLyricPronunciation(root, glyphs, content));
    ok &= record("Cantonese spelling and track language", checkCantonesePronunciation(root));
    {
        MusicLibrary music(&host, content);
        NativeHud hud(&host, &glyphs, &music, {});
        hud.openModal("plugins");
        hud.draw({}, 1920, 50);
        bool packageRequested = false;
        QObject::connect(&hud, &NativeHud::pluginPackageRequested, &hud,
                         [&] { packageRequested = true; });
        const auto action = getHit(hud.hits, "plugin:import-package")["action"].toString();
        hud.action(action);
        const auto immediate = packageRequested;
        QCoreApplication::processEvents();
        ok &= record("plugin package import action",
                     !immediate && packageRequested && !hasAction(hud.hits, "plugin:import") &&
                         hasAction(hud.hits, "plugin:refresh"));
    }
    ok &= record("plugin reload", checkPluginReload(root, content));
    ok &= record("siren lyrics source and comments", checkSirenLyricsSourceAndComments(root, glyphs, content));
    ok &= record("saved library covers", checkLibraryCovers(root, glyphs, content));
    ok &= record("mobile playlist actions", checkMobilePlaylistActions(root, glyphs, content));
    {
        // 快速切换可见页时，迟到的封面不能重新写回新页；只保留当前页的键。
        QTemporaryDir directory;
        QImage red(24, 24, QImage::Format_RGB32);
        red.fill(Qt::red);
        QImage green(24, 24, QImage::Format_RGB32);
        green.fill(Qt::green);
        const auto redPath = directory.path() + "/first.png";
        const auto greenPath = directory.path() + "/second.png";
        if (!directory.isValid() || !red.save(redPath) || !green.save(greenPath)) {
            qCritical() << "Cannot prepare discovery artwork fixture";
            return false;
        }
        DiscoverArtwork artwork(&host);
        const auto first = QUrl::fromLocalFile(redPath).toString();
        const auto second = QUrl::fromLocalFile(greenPath).toString();
        MusicLibrary library(&host, content);
        library.directory = std::make_shared<MusicDirectory>();
        auto illustrated = song(2);
        illustrated["cover"] = first;
        auto unillustrated = song(1);
        unillustrated.remove("cover");
        library.directory->songs = {unillustrated, illustrated};
        NativeHud detailHud(&host, &glyphs, &library, {});
        const QJsonObject detailFrame{{"mode", "detail"}, {"detail", 1}};
        const auto paintsHeader = [&](const QString &key) {
            detailHud.draw(detailFrame, 1920, 10.);
            return std::any_of(detailHud.commands.cbegin(), detailHud.commands.cend(), [&](const auto &value) {
                const auto cmd = value.toArray();
                return cmd[0] == "image" && cmd[1] == key && cmd[4].toDouble() > 100;
            });
        };
        for (const auto &kind : {"playlist", "album", "artist"}) {
            library.current = library.directory->item = MusicData::item(kind, "cover-test", "封面测试");
            library.coverImage.clear();
            QElapsedTimer wait;
            wait.start();
            while (!paintsHeader(first) && wait.elapsed() < 3000) {
                QCoreApplication::processEvents();
                QThread::msleep(5);
            }
            if (!paintsHeader(first)) {
                qCritical() << "Collection header missed its first illustrated track" << kind;
                ok = false;
            }
            library.coverImage = second;
            if (!paintsHeader(second)) {
                qCritical() << "Collection header lost its own artwork" << kind;
                ok = false;
            }
        }
        artwork.show("old-account", {first});
        artwork.show("new-account", {second});
        QElapsedTimer elapsed;
        elapsed.start();
        while (artwork.image(second).isEmpty() && elapsed.elapsed() < 3000) {
            QCoreApplication::processEvents();
            QThread::msleep(5);
        }
        if (artwork.hasCachedImage(first) || !artwork.hasCachedImage(second) ||
            host.image(artwork.image(second)).isNull()) {
            qCritical() << "Discovery artwork accepted stale data or lost the current image";
            ok = false;
        }
        artwork.show("new-account", {second, first});
        if (!artwork.hasCachedImage(second)) {
            qCritical() << "Discovery artwork discarded an image that remained visible";
            ok = false;
        }
        artwork.show("new-account", {});
        if (artwork.hasCachedImage(second)) {
            qCritical() << "Discovery artwork retained a hidden-page image";
            ok = false;
        }
        // 队列和详情页先传空可见列表，再通过 image() 惰性取图；
        // 成功回调必须能写回。
        DiscoverArtwork lazy(&host);
        lazy.show("lazy-account", {});
        const auto lazyKey = lazy.image(second);
        if (lazyKey.isEmpty() || host.image(lazyKey).isNull()) {
            qCritical() << "Discovery artwork dropped a lazy image result";
            ok = false;
        }
    }
    ok &= record("archive action outline", checkArchiveOutline(host, glyphs, content));
    ok &= record("reverse collection sorting", checkReverseCollectionSort(host, glyphs, content));
    ok &= record("archive playback shortcut guide", checkArchiveShortcutGuide(host, glyphs, content));
    ok &= record("desktop archive playback actions", checkDesktopArchivePlaybackActions(host, glyphs, content));
    ok &= record("collection playback and previous selection", checkCollectionPlaybackStatus(root, glyphs, content));
    ok &= record("desktop archive song list direct play", checkArchiveTrackListPlayback(host, glyphs, content));
    ok &= record("cover controls", checkCoverControls(host, glyphs, content));
    ok &= checkHudGlassMaterials(host, glyphs, content);
    ok &= record("detail ID reveal", checkDetailIdReveal(host, glyphs, content));
    ok &= record("one-pass title marquees", checkTitleMarquees(host, glyphs, content));
    ok &= record("search status and immediate submit", checkSearchStatusIsolation(root, glyphs, content));
    if constexpr (PlatformFeatures::DesktopMusicSearch) {
        ok &= record("Spotlight music search", checkSpotlightSearch(root, glyphs, content));
        ok &= record("Siren Spotlight music search", checkSirenSpotlightSearch(root, glyphs, content));
    } else {
        ok &= record("Legacy music search", checkLegacyMusicSearch(root, glyphs, content));
    }
    ok &= record("archive playback source after restore", checkArchivePlaybackSourceAfterRestore(root, content));
    ok &= record("archive details and descending pagination", checkArchiveDetailsAndSortedPagination(root, content));
    ok &= record("archive playlist cache and refresh", checkArchivePlaylistCache(root, content));
    ok &= record("desktop archive columns", checkDesktopArchiveColumns(root, glyphs, content));
    ok &= record("album track selection", checkAlbumTrackSelection(root, glyphs, content));
    ok &= record("song overview extras", checkSongOverviewExtras(root, glyphs, content));
    ok &= record("album scroll rail", checkAlbumScrollRail(root, glyphs, content));
    ok &= record("desktop archive startup and empty wave", checkDesktopArchiveStartup(root, host, glyphs, content));
    ok &= record("desktop archive scene", checkDesktopArchiveScene(root));
    ok &= record("archive overview detail levels", checkArchiveOverviewDetail(root));
    ok &= record("glass archive picking and blend order", checkGlassArchiveScene(root));
    ok &= record("archive pick rect lattice", checkArchivePickRectLattice(root));
    ok &= record("archive pick follows the drawn face", checkArchivePickBoundary(root));

    // 配色對比度不需要音樂來源外掛，註冊在 providers 空集合的提前 return 之前。
    ok &= record("portrait glass contrast", checkPortraitGlassContrast(host, glyphs, content));

    // #149 播放條控件排布（幾何檢查不需要音樂來源外掛）。
    ok &= record("player bar", checkPlayerBar(glyphs));
    ok &= record("modern player bar", checkModernPlayerBar(glyphs));
    ok &= record("player bar control layout", checkPlayerBarControlLayout(glyphs));
    ok &= record("rehearsal entry", checkRehearsalEntry(root, glyphs, content));
    ok &= record("lyrics pointer reveal", checkLyricsPointerReveal(root, glyphs, content));

    QStringList providers;
    for (const auto &id : ProviderRegistry::instance().ids()) {
        if (id != "local" && id != "siren") {
            providers.append(id);
        }
    }
    if (providers.isEmpty()) {
        qInfo() << "Native HUD checks skipped: no music source plugin installed";
        return ok;
    }
    {
        MusicLibrary qualityMusic(&host, content);
        qualityMusic.provider = providers.first();
        qualityMusic.api.provider = providers.first();
        SettingsSchema::SettingsContext context;
        context.music = &qualityMusic;
        const auto *quality = SettingsSchema::find("quality");
        const auto options = MusicPlayer::qualityOptions(providers.first());
        if (!quality || options.isEmpty() ||
            SettingsSchema::resolvedDefault(*quality, context) != options.last().first) {
            qCritical() << "Quality default is not the provider's highest option";
            ok = false;
        }
    }
    ok &= record("responsive transitions", checkResponsiveTransitions());
    ok &= record("playlist sorting", checkSorting(root, glyphs, content));
    ok &= record("responsive hud", checkResponsiveHud(root, glyphs, content));
    ok &= record("skip detail on switch", checkSkipDetailOnSwitch(root, glyphs, content));
    ok &= record("song comments", checkSongComments(root, glyphs, content));
    ok &= record("comments controller", checkCommentsController(root));
#ifdef Q_OS_DARWIN
    ok &= record("card material cache", checkCardMaterialCache());
#endif
    ok &= record("collection card", checkCollectionCard(root, glyphs, content));
    ok &= record("player input", checkPlayerInput(root, glyphs, content));
    ok &= record("scene archive drag", checkSceneArchiveDrag(root));
    int testCount = 0;

    for (const auto &provider : providers) {
        for (const bool dark : {false, true}) {
            testCount++;

            MusicLibrary *music = createTestMusicLibrary(&host, provider, content);
            HudSceneActions scene;
            QString requestedMode;
            scene.mode = [&](QString mode) { requestedMode = mode; };
            scene.theme = [](bool) {};
            NativeHud hud(&host, &glyphs, music, scene);
            hud.dark = dark;
            hud.themeMode = dark ? "dark" : "light";
            hud.motion.set(true, 0, true);
            const auto discoverTabs = ProviderRegistry::instance().discoverTabs(provider);
            const auto hasDiscoverTab = [&](const QString &id) {
                for (const auto &value : discoverTabs) {
                    if (value.toObject()["id"].toString() == id) {
                        return true;
                    }
                }
                return false;
            };

            // === 测试 1: 基础面板渲染 ===
            QJsonObject archiveFrame{{"mode", "archive"}, {"selected", 0}, {"detail", 1}, {"viewer", false}};
            hud.draw(archiveFrame, 1920, 50);

            // 封面与名称共享歌词入口，动作必须沿用现有页面迁移。
            const auto lyricsTarget = getHit(hud.hits, "player:lyrics");
            hud.action(lyricsTarget["action"].toString());
            if (lyricsTarget.isEmpty() || !hud.lyricsMode || requestedMode != "detail") {
                qCritical() << "Player song target failed to open lyrics";
                ok = false;
            }
            hud.lyricsMode = false;
            hud.draw(archiveFrame, 1920, 50);

            if (hud.commands.isEmpty()) {
                qCritical() << "Archive panel commands empty" << provider << (dark ? "dark" : "light");
                ok = false;
            }
            if (hud.hits.isEmpty()) {
                qCritical() << "Archive panel hits empty" << provider << (dark ? "dark" : "light");
                ok = false;
            }

            // 关闭遮罩必须恢复原绘制和命中；开启后只增加一个右侧遮罩。
            hud.action("archive-mask:0");
            hud.draw(archiveFrame, 1920, 50);
            const auto unmaskedCommands = hud.commands;
            const auto unmaskedHits = hud.hits;
            hud.action("archive-mask:100");
            hud.draw(archiveFrame, 1920, 50);
            int maskCount = 0;
            QJsonArray maskCommand;
            for (const auto &command : hud.commands) {
                const auto values = command.toArray();
                if (values.first() == "right-mask") {
                    ++maskCount;
                    maskCommand = values;
                }
            }
            if (maskCount == 1) {
                const auto maskStart = maskCommand.at(2).toDouble();
                const auto maskEnd = maskStart + maskCommand.at(3).toDouble();
                const auto discoverLeft = getHit(hud.hits, "discover")["x"].toDouble() + 10;
                // 遮罩从右侧资料区起点完全覆盖，工具栏根据内容宽度右对齐。
                const auto expectedEnd = 1920. - 789.;
                // 默认回归检查遮罩职责，不冻结渐变宽度、采样像素或渲染器的透明度舍入。
                const auto placed = maskStart >= 0 && maskStart < maskEnd &&
                                    std::abs(maskEnd - expectedEnd) <= 0.01 && maskEnd <= discoverLeft;
                const auto color = maskCommand.at(1).toArray();
                const auto valid = color.size() >= 4 && color.at(3).toDouble() == 1 &&
                                   maskCommand.at(4).toDouble() >= maskEnd &&
                                   maskCommand.at(5).toDouble() > 0;
                if (!placed || !valid) {
                    qCritical() << "Mask must cover the right side from the discover entry";
                    ok = false;
                }
            }
            hud.action("archive-mask:0");
            hud.draw(archiveFrame, 1920, 50);
            if (maskCount != 1 || hud.commands != unmaskedCommands || hud.hits != unmaskedHits) {
                qCritical() << "Information mask did not restore original HUD";
                ok = false;
            }
            hud.action("archive-mask:150");
            if (hud.archiveMaskStrength != 100) {
                qCritical() << "Mask strength exceeded upper bound";
                ok = false;
            }
            hud.action("archive-mask:-10");
            if (hud.archiveMaskStrength != 0) {
                qCritical() << "Mask strength exceeded lower bound";
                ok = false;
            }
            hud.action("archive-mask:50");
            const auto originalItem = music->current;
            for (const auto &kind : {"song", "playlist", "album", "artist"}) {
                music->current["kind"] = kind;
                hud.draw(archiveFrame, 1920, 50);
                int informationMasks = 0;
                for (const auto &command : hud.commands) {
                    if (command.toArray().first() == "right-mask") {
                        ++informationMasks;
                    }
                }
                if (informationMasks != 1) {
                    qCritical() << "Information mask missing for archive kind" << kind;
                    ok = false;
                }
            }
            music->current = originalItem;

            // === 测试 2: Settings 面板功能 ===
#ifdef Q_OS_DARWIN
            // Apple 的帧生成行只在 MetalFX 能力可用时出现；测试里先落一份可用快照。
            RhineFg::publishCapability(true, true, true);
#endif
            hud.openModal("settings");
            hud.draw(archiveFrame, 1920, 50);
            const auto settingsCloseHit = getHit(hud.hits, "close-modal");
            // 验证 settings 面板渲染
            if (!hasAction(hud.hits, "close-modal")) {
                qCritical() << "Settings panel missing close button" << provider << (dark ? "dark" : "light");
                ok = false;
            }

            if (!hasAction(hud.hits, "expand:quality") || hasAction(hud.hits, "music:project-home")) {
                qCritical() << "Settings section order failed" << provider << dark;
                ok = false;
            }

            // Schema 的 setting:<id>:<value> 路由必须真实更新 HUD 缓存与场景主题。
            const bool settingsInitialDark = hud.dark;
            hud.action("setting:theme:dark");
            if (!hud.dark) {
                qCritical() << "Schema theme setting did not switch to dark";
                ok = false;
            }
            hud.action("setting:theme:light");
            if (hud.dark) {
                qCritical() << "Schema theme setting did not switch to light";
                ok = false;
            }
            hud.action(settingsInitialDark ? "setting:theme:dark" : "setting:theme:light");
            hud.draw(archiveFrame, 1920, 50);

            const QStringList requiredSettings{"theme",
                                               "motion",
                                               "startup-animation",
                                               "detail-autoplay",
                                               "skip-detail-on-switch",
                                               "single-play-mode",
                                               "quality",
                                               "disc-rotation",
#if RHINE_UPDATER
                                               "update:check",
#endif
                                               "replay",
                                               "settings:restore-defaults"};
            QStringList reachableSettings = requiredSettings;
            reachableSettings.append("performance:toggle");
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
            // 关闭行为只在持有托盘入口的桌面平台出现。
            reachableSettings.append("close-behavior");
#endif
#ifdef Q_OS_DARWIN
            // 帧生成开关仅 Apple 可见；能力可用时标题区应能命中切换动作。
            reachableSettings.append("fg");
#endif
#if RHINE_SENTRY
            // 诊断行始终可点击，便于未配置或关闭遥测时在行内显示原因。
            reachableSettings.append("sentry:diagnose");
#endif
            QSet<QString> visibleSettings;
#if RHINE_SENTRY
            bool sentryDiagnosticLabelOk = false;
#endif
            QStringList categories{QString()};
            const bool desktopSettings = hasAction(hud.hits, "settings:category:playback");
            if (desktopSettings) {
                categories = {"playback", "lyrics", "interface", "sources", "graphics", "storage"};
                reachableSettings.append({"expand:lyrics-script", "expand:lyrics-font-scale", "expand:lyrics-blur", "plugins"});
                if constexpr (LyricPronunciation::Available) {
                    reachableSettings.append("expand:cantonese-spelling");
                }
                const auto targetLabel = hud.themeMode == "light" ? QStringLiteral("暗色") : QStringLiteral("亮色");
                hud.setSettingsSearch(QStringLiteral("界面配色 ") + targetLabel);
                hud.draw(archiveFrame, 1920, 50);
                if (getHit(hud.hits, "settings:found:0").value("label") != "界面配色" ||
                    hasAction(hud.hits, "expand:quality")) {
                    qCritical() << "Settings search did not match the setting title and option" << provider << dark;
                    ok = false;
                }
                hud.action("settings:found:0");
                hud.draw(archiveFrame, 1920, 50);
                if (!hasAction(hud.hits, "expand:theme") ||
                    !hud.state().value("settingsSearchText").toString().isEmpty()) {
                    qCritical() << "Settings search did not jump to the matching control" << provider << dark;
                    ok = false;
                }
                hud.action("settings:search");
                hud.key("Tab", false);
                if (hud.state().value("settingsSearchFocus").toBool()) {
                    qCritical() << "Tab did not leave the settings search" << provider << dark;
                    ok = false;
                }
                constexpr double narrowDesktopWidth = 1200.;
                hud.draw(archiveFrame, narrowDesktopWidth, 50);
                hud.action("settings:index");
                hud.draw(archiveFrame, narrowDesktopWidth, 50);
                if (!hasAction(hud.hits, "settings:category:lyrics") || hasAction(hud.hits, "expand:theme")) {
                    qCritical() << "Narrow desktop settings did not start at the categories" << provider << dark;
                    ok = false;
                }
                hud.action("settings:category:lyrics");
                hud.draw(archiveFrame, narrowDesktopWidth, 50);
                if (!hasAction(hud.hits, "expand:lyrics-blur") ||
                    hasAction(hud.hits, "settings:category:graphics")) {
                    qCritical() << "Narrow desktop settings did not open the category" << provider << dark;
                    ok = false;
                }
            }
            for (const auto &category : categories) {
                if (!category.isEmpty()) {
                    hud.action("settings:category:" + category);
                }
                hud.draw(archiveFrame, 1920, 50);
                for (double offset = 0;; offset += 400) {
                    hud.settingsScroll = std::min(offset, hud.settingsScrollMaximum());
                    hud.draw(archiveFrame, 1920, 50);
                    for (const auto &value : hud.hits) {
                        const auto hit = value.toObject();
                        visibleSettings.insert(hit["action"].toString());
#if RHINE_SENTRY
                        sentryDiagnosticLabelOk |= hit["action"].toString() == "sentry:diagnose" &&
                                                   hit["label"].toString() == "遥测诊断";
#endif
                    }
                    if (hud.settingsScroll == hud.settingsScrollMaximum()) {
                        break;
                    }
                }
            }
            for (const auto &setting : reachableSettings) {
                if (!visibleSettings.contains(setting)) {
                    qCritical() << "Missing reachable setting:" << setting << provider << dark;
                    ok = false;
                }
            }
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
            SettingsSchema::SettingsContext debugContext;
            debugContext.host = &host;
            const auto *debugSetting = SettingsSchema::find("debug-mode");
            const bool debugModeReachable =
                debugSetting && SettingsSchema::enabled(*debugSetting, debugContext);
            if (visibleSettings.contains("debug-mode") != debugModeReachable) {
                qCritical() << "Debug mode reachability does not match telemetry state" << provider << dark;
                ok = false;
            }
#endif
#if RHINE_SENTRY
            if (!sentryDiagnosticLabelOk) {
                qCritical() << "Telemetry diagnostic action lost its label" << provider << dark;
                ok = false;
            }
#endif
#ifdef Q_OS_DARWIN
            // Apple 默认同步呈现；设置页仍隐藏该行，诊断覆盖由启动配置负责。
            if (hud.vsync != RhineFg::metalVSyncEnabled() || visibleSettings.contains("vsync")) {
                qCritical() << "Apple platforms should hide the vsync setting" << provider << dark;
                ok = false;
            }
#endif

            const QStringList projectActions{"project-home", "project-rhine", "project-lyricsx",
                                             "project-lyricskit", "project-lyrimuse"};
            // 链接应可滚动到达；列数、按钮高度和间距属于可调整的视觉设计。
            for (const auto &action : projectActions) {
                if (!visibleSettings.contains("music:" + action)) {
                    qCritical() << "Missing reachable project link:" << action << provider << dark;
                    ok = false;
                }
            }

            // 滚动回顶部继续其他测试
            {
                const auto bounds = hud.modalBounds(1920);
                hud.wheel(bounds.center().x(), bounds.top() + 500, 120, -1, -10000.);
                hud.draw(archiveFrame, 1920, 50);
            }

#ifdef Q_OS_MACOS
            {
                const bool wasOffline = host.offline;
                host.offline = false;
                hud.action("menu-bar-lyrics:open");
                hud.draw(archiveFrame, 1920, 50);
                const auto translationOn = getHit(hud.hits, "menu-bar-lyrics:translation:on");
                const auto translationOff = getHit(hud.hits, "menu-bar-lyrics:translation:off");
                if (hud.modal != "menu-bar-lyrics" || translationOn.isEmpty() || translationOff.isEmpty() ||
                    translationOn["label"].toString() != QStringLiteral("歌词显示 翻译") ||
                    translationOff["label"].toString() != QStringLiteral("歌词显示 原文")) {
                    qCritical() << "Menu-bar lyric translation controls are missing or mislabeled";
                    ok = false;
                }

                hud.action("menu-bar-lyrics:translation:on");
                if (!MacMenuBar::usesTranslation(host.preference(MacMenuBar::TranslationPreference))) {
                    qCritical() << "Menu-bar lyric translation option was not persisted";
                    ok = false;
                }
                hud.action("menu-bar-lyrics:translation:off");
                if (MacMenuBar::usesTranslation(host.preference(MacMenuBar::TranslationPreference))) {
                    qCritical() << "Menu-bar lyric original option was not persisted";
                    ok = false;
                }

                host.setPreference(MacMenuBar::TranslationPreference, {});
                hud.action("menu-bar-lyrics:back");
                hud.draw(archiveFrame, 1920, 50);
                const bool translationAfterReset =
                    MacMenuBar::usesTranslation(host.preference(MacMenuBar::TranslationPreference));
                if (hud.modal != "settings" || translationAfterReset) {
                    qCritical() << "Menu-bar lyric settings did not restore the default original lyrics";
                    ok = false;
                }
                host.offline = wasOffline;
            }
#endif

            // === 测试 3: 设置项切换功能 ===
            const bool initialStartupAnim = hud.startupAnimation;
            hud.action("startup-animation");
            const bool toggledStartupAnim = hud.startupAnimation;
            hud.action("startup-animation");
            const bool restoredStartupAnim = hud.startupAnimation;

            if (initialStartupAnim == toggledStartupAnim || restoredStartupAnim != initialStartupAnim) {
                qCritical() << "Startup animation toggle failed" << provider << (dark ? "dark" : "light");
                ok = false;
            }

            const auto startupPreference = host.preference("startup-animation");
            hud.action("replay");
            if (requestedMode != "boot" || !hud.modal.isEmpty() || hud.closing ||
                hud.startupAnimation != initialStartupAnim ||
                host.preference("startup-animation") != startupPreference) {
                qCritical()
                    << "Manual initialization must close settings without changing startup preference";
                ok = false;
            }
            hud.draw({{"mode", "boot"}}, 1920, 50);
            hud.key("Enter", false);
            if (requestedMode != "archive" || !hud.modal.isEmpty()) {
                qCritical() << "Enter must dismiss the startup animation and open the archive";
                ok = false;
            }
            hud.openModal("settings");
            if (desktopSettings) {
                hud.action("settings:category:graphics");
            }
            hud.draw(archiveFrame, 1920, 50);

            // === 测试 4: 设置面板滚动功能 ===
            const auto bounds = hud.modalBounds(1920);

            // 向下滚动到底部
            hud.wheel(bounds.center().x(), bounds.top() + 500, -120, 1, 10000.);
            hud.draw(archiveFrame, 1920, 50);

            // 验证滚动到最大值
            const bool atEnd = hud.settingsScroll == hud.settingsScrollMaximum();
            if (!atEnd) {
                qCritical() << "Settings scroll to bottom failed" << provider << (dark ? "dark" : "light")
                            << "scroll:" << hud.settingsScroll << "max:" << hud.settingsScrollMaximum();
                ok = false;
            }

            // 验证标题固定、内容裁剪
            bool headerFixed = false;
            bool contentClipped = true;
            for (const auto &value : hud.hits) {
                const auto hit = value.toObject();
                const auto action = hit["action"].toString();
                if (action == "close-modal") {
                    headerFixed = hit == settingsCloseHit;
                } else if (!action.startsWith("settings:scroll-") && !hit["fixed"].toBool()) {
                    const double hitTop = hit["y"].toDouble();
                    const double hitBottom = hitTop + hit["height"].toDouble();
                    const double viewportTop = bounds.top() + NativeHud::SettingsViewportTop;
                    const double viewportBottom = bounds.top() + NativeHud::SettingsViewportBottom;
                    contentClipped &= (hitTop >= viewportTop && hitBottom <= viewportBottom);
                }
            }

            if (!headerFixed) {
                qCritical() << "Settings header not fixed" << provider << (dark ? "dark" : "light");
                ok = false;
            }
            if (!contentClipped) {
                qCritical() << "Settings content not clipped" << provider << (dark ? "dark" : "light");
                ok = false;
            }

            // 向上滚动回顶部
            hud.wheel(bounds.center().x(), bounds.top() + 500, 120, -1, -10000.);
            const bool atStart = hud.settingsScroll == 0;
            if (!atStart) {
                qCritical() << "Settings scroll to top failed" << provider << (dark ? "dark" : "light");
                ok = false;
            }

            // 平滑滚轮的后续帧只补送距离，不再带有角度增量，仍需继续滚动。
            hud.wheel(bounds.center().x(), bounds.top() + 500, 0, 0, 75.);
            if (hud.settingsScroll != 75.) {
                qCritical() << "Settings smoothed wheel frame failed" << provider << (dark ? "dark" : "light")
                            << "scroll:" << hud.settingsScroll;
                ok = false;
            }

            // 测试滚动按钮
            hud.action("settings:scroll-down");
            const bool scrolledDown = hud.settingsScroll > 0;
            if (!scrolledDown) {
                qCritical() << "Settings scroll-down action failed" << provider << (dark ? "dark" : "light");
                ok = false;
            }

            // 桌面恢复分类滚动位置，移动端维持原来的进入行为。
            const auto priorSettingsScroll = hud.settingsScroll;
            hud.openModal("settings");
            const bool reset = hud.settingsScroll == (desktopSettings ? priorSettingsScroll : 0.);
            if (!reset) {
                qCritical() << "Settings scroll restoration failed" << provider << (dark ? "dark" : "light");
                ok = false;
            }

            // === 测试 5: Detail 面板 ===
            QJsonObject detailFrame{{"mode", "detail"}, {"selected", 1}, {"detail", 1}, {"viewer", false}};
            hud.modal.clear();
            hud.draw(detailFrame, 1920, 50);

            // 在不同舞台宽度下验证歌曲和专辑的命中区域。
            for (const double stageWidth : {1280.0, 1920.0, 2560.0}) {
                const auto left = stageWidth * 0.56 - 24;
                const auto top = PlatformFeatures::PagedSongDetail ? 216 : 260;
                const QRectF expected(left, top, stageWidth - left - 35, 956 - top);
                if (hud.detailBounds(stageWidth) != expected) {
                    qCritical() << "Song card changed its external geometry" << stageWidth;
                    ok = false;
                }
                const QStringList detailTabs = PlatformFeatures::PagedSongDetail
                                                   ? QStringList{"overview", "history"}
                                                   : QStringList{"overview", "notes", "history"};
                for (const auto &detailTab : detailTabs) {
                    hud.tab = detailTab;
                    hud.draw(detailFrame, stageWidth, 50);
                    QStringList cardActions{"music:play", "music:enqueue", "music:play-next",
                                            "music:artist:0"};
                    if (PlatformFeatures::PagedSongDetail && detailTab == "history") {
                        cardActions = {"music:album-track:0"};
                    } else if (!PlatformFeatures::PagedSongDetail) {
                        cardActions.append({"music:open-album", "tab:overview", "tab:notes", "tab:history"});
                    }
                    for (const auto &action : cardActions) {
                        const auto target = getHit(hud.hits, action);
                        const QRectF rectangle(target["x"].toDouble(), target["y"].toDouble(),
                                               target["width"].toDouble(), target["height"].toDouble());
                        if (target.isEmpty() || !expected.contains(rectangle)) {
                            qCritical() << "Song card lost or moved an action outside its bounds" << action;
                            ok = false;
                        }
                    }
                    if (hud.tab == "history" && !hasAction(hud.hits, "music:album-track:0")) {
                        qCritical() << "Song card lost same-album navigation";
                        ok = false;
                    }
                    const auto playTarget = getHit(hud.hits, "music:play");
                    const auto queueTarget = getHit(hud.hits, "music:enqueue");
                    const auto tabTarget = getHit(hud.hits, "tab:overview");
                    if (playTarget["height"] != queueTarget["height"] ||
                        (!PlatformFeatures::PagedSongDetail &&
                         queueTarget["y"].toDouble() + queueTarget["height"].toDouble() >
                             tabTarget["y"].toDouble())) {
                        qCritical() << "Song button rows differ in height or overlap the album tabs";
                        ok = false;
                    }
                }
            }
            hud.tab = "overview";
            hud.draw(detailFrame, 1920, 50);

            // 入队反馈必须对应真实结果；下一首同时完成入队或移动，且不打断当前播放。
            const auto savedQueue = music->player.queue.items();
            const auto savedPlaying = music->player.current;
            const auto savedIndex = music->player.queue.index();
            const auto savedSelection = music->current;
            music->player.queue.replace(QJsonArray{song(1), song(2), song(3)});
            music->player.current = song(2);
            music->player.queue.select(1);
            music->current = song(4);
            const auto playbackState = music->player.state;
            const auto enqueueHit = getHit(hud.hits, "music:enqueue");
            const auto nextHit = getHit(hud.hits, "music:play-next");
            const auto queueHit = getHit(hud.hits, "player:open");
            hud.action("music:enqueue");
            hud.draw(detailFrame, 1920, 50);
            if (music->player.queue.at(music->player.queue.size() - 1)["id"] != "4" ||
                !hasHudText(hud, "已加入播放队列") || getHit(hud.hits, "music:enqueue") != enqueueHit ||
                getHit(hud.hits, "player:open") != queueHit) {
                qCritical() << "Queue append did not confirm the actual result";
                ok = false;
            }
            hud.action("music:play-next");
            hud.draw(detailFrame, 1920, 50);
            if (music->player.queue.size() != 4 || music->player.queue.at(2)["id"] != "4" ||
                !hasHudText(hud, "已设为下一首") || hasHudText(hud, "已加入播放队列") ||
                getHit(hud.hits, "music:play-next") != nextHit) {
                qCritical() << "Play-next did not move an existing item and confirm it";
                ok = false;
            }
            const auto feedbackCapture = qEnvironmentVariable("RHINE_HUD_CAPTURE_DIR");
            if (provider == providers.first() && !feedbackCapture.isEmpty()) {
                QDir().mkpath(feedbackCapture);
                QImage image(1920, 1080, QImage::Format_ARGB32_Premultiplied);
                image.fill(dark ? QColor("#11181B") : QColor("#EAE5E1"));
                QPainter painter(&image);
                glyphs.commands(painter, hud.commands, [&host](QString key) { return host.image(key); });
                painter.end();
                image.save(feedbackCapture +
                           (dark ? "/queue-feedback-dark.png" : "/queue-feedback-light.png"));
            }
            {
                const auto waitFeedback = [](int milliseconds) {
                    QElapsedTimer elapsed;
                    elapsed.start();
                    while (elapsed.elapsed() < milliseconds) {
                        QCoreApplication::processEvents();
                        QThread::msleep(5);
                    }
                    QCoreApplication::processEvents();
                };
                // 最近一次操作替换上一条确认并重新计时。
                waitFeedback(1200);
                hud.action("music:enqueue");
                waitFeedback(1100);
                hud.draw(detailFrame, 1920, 50);
                if (!hasHudText(hud, "已加入播放队列") || hasHudText(hud, "已设为下一首")) {
                    qCritical() << "Latest queue feedback did not restart its timer";
                    ok = false;
                }
                waitFeedback(1300);
                hud.draw(detailFrame, 1920, 50);
                if (hasHudText(hud, "已加入播放队列")) {
                    qCritical() << "Queue action feedback stayed visible after its timer expired";
                    ok = false;
                }
                // 恢复下一个队列断言的前置顺序。
                hud.action("music:play-next");
            }
            music->current = song(5);
            hud.action("music:play-next");
            music->current = song(1);
            hud.action("music:play-next");
            if (music->player.queue.size() != 5 || music->player.queue.index() != 0 ||
                music->player.queue.at(1)["id"] != "1" || music->player.queue.at(2)["id"] != "5" ||
                music->player.current["id"] != "2" || music->player.state != playbackState) {
                qCritical() << "Play-next failed new insertion or preserved-current semantics";
                ok = false;
            }
            music->current = song(1);
            music->current.remove("id");
            hud.action("music:enqueue");
            hud.draw(detailFrame, 1920, 50);
            if (!hasHudText(hud, "未能加入队列，请重试") || hasHudText(hud, "已设为下一首") ||
                music->player.queue.size() != 5) {
                qCritical() << "Rejected queue action did not replace the previous confirmation";
                ok = false;
            }
            music->player.queue.replace(savedQueue);
            music->player.queue.select(savedIndex);
            music->player.current = savedPlaying;
            music->current = savedSelection;

            if (hud.commands.isEmpty()) {
                qCritical() << "Detail panel commands empty" << provider << (dark ? "dark" : "light");
                ok = false;
            }

            // === 测试 6: 其他关键面板存在性检查 ===
            hud.openModal("settings");
            hud.action("settings:category:sources");
            hud.draw(archiveFrame, 1920, 50);
            if (hud.modal != "settings" || !hasAction(hud.hits, "provider:siren") ||
                !hasAction(hud.hits, "plugins") || hasAction(hud.hits, "provider") ||
                getHit(hud.hits, "provider:" + provider)["label"].toString() !=
                    ProviderRegistry::instance().name(provider)) {
                qCritical() << "Provider cards are not descriptor-driven" << provider
                            << (dark ? "dark" : "light");
                ok = false;
            }
            const auto sirenCard = getHit(hud.hits, "provider:siren");
            const auto pluginsCard = getHit(hud.hits, "plugins");
            if (desktopSettings && sirenCard["y"] != pluginsCard["y"]) {
                qCritical() << "Desktop music sources did not place the bundled cards in one row";
                ok = false;
            }
            if (desktopSettings && !music->isSiren() &&
                !hasAction(hud.hits, music->isLocal() ? "discover"
                                                     : (music->uid.isEmpty() ? "music:login" : "music:logout"))) {
                qCritical() << "Desktop music sources lost the current platform action" << provider;
                ok = false;
            }
            if (desktopSettings) {
                hud.setSettingsSearch(QStringLiteral("插件管理"));
                hud.draw(archiveFrame, 1920, 50);
                hud.action("settings:search-submit");
                hud.draw(archiveFrame, 1920, 50);
                if (!hasAction(hud.hits, "plugins") ||
                    !hud.state().value("settingsSearchText").toString().isEmpty()) {
                    qCritical() << "Plugin search did not reveal the card in music sources";
                    ok = false;
                }
            }
            hud.openModal("plugins");
            hud.draw(archiveFrame, 1920, 50);
            const auto pluginBounds = hud.modalBounds(1920);
            const auto pluginUsable = pluginBounds.width() - 106;
            const auto pluginColumn = (pluginUsable - NativeHud::PluginColumnGap) / 2;
            const QRectF marketViewport(pluginBounds.x() + 53, pluginBounds.y() + NativeHud::PluginListTop,
                                        pluginColumn - 18,
                                        NativeHud::PluginListBottom - NativeHud::PluginListTop);
            const QRectF installedViewport(pluginBounds.x() + 53 + pluginColumn + NativeHud::PluginColumnGap,
                                           pluginBounds.y() + NativeHud::PluginListTop, pluginColumn - 18,
                                           NativeHud::PluginListBottom - NativeHud::PluginListTop);
            if (marketViewport.intersects(installedViewport) ||
                marketViewport.right() >= installedViewport.left() || hud.pluginMarketScroll != 0 ||
                hud.pluginInstalledScroll != 0) {
                qCritical()
                    << "Plugin marketplace and installed lists did not split into independent columns";
                ok = false;
            }
            hud.pluginMarketScroll = 0;
            hud.pluginInstalledScroll = 0;
            hud.wheel(installedViewport.center().x(), installedViewport.center().y() + hud.motion.offset, -1,
                      1, std::nullopt);
            if (hud.pluginMarketScroll != 0) {
                qCritical() << "Installed plugin scrolling moved the marketplace list";
                ok = false;
            }
            hud.pluginMarketScroll = 0;
            hud.pluginInstalledScroll = 0;
            hud.wheel(marketViewport.center().x(), marketViewport.center().y() + hud.motion.offset, -1, 1,
                      std::nullopt);
            if (hud.pluginInstalledScroll != 0) {
                qCritical() << "Marketplace scrolling moved the installed plugin list";
                ok = false;
            }
            const QStringList criticalPanels = {"search", "login", "player", "confirm"};
            for (const auto &panel : criticalPanels) {
                hud.openModal(panel);
                hud.draw(archiveFrame, 1920, 50);

                QJsonObject smsMethod;
                for (const auto &value : ProviderRegistry::instance().loginMethods(provider)) {
                    const auto method = value.toObject();
                    if (method["type"].toString() == "sms") {
                        smsMethod = method;
                        break;
                    }
                }
                if (panel == "login" && !smsMethod.isEmpty()) {
                    const auto method = smsMethod["id"].toString();
                    if (!hasAction(hud.hits, "music:login-method:" + method)) {
                        qCritical() << "Descriptor SMS login method is missing" << provider;
                        ok = false;
                    }
                    hud.action("music:login-method:" + method);
                    if (music->loginMethod != method) {
                        qCritical() << "SMS login action was not accepted" << provider;
                        ok = false;
                    }
                }

                if (hud.commands.isEmpty()) {
                    qCritical() << "Panel commands empty:" << panel << provider << (dark ? "dark" : "light");
                    ok = false;
                }
                if (!hasAction(hud.hits, "close-modal") && panel != "player") {
                    qCritical() << "Panel missing close button:" << panel << provider
                                << (dark ? "dark" : "light");
                    ok = false;
                }
            }

            // === 测试 7: 每日推荐资料库入口 ===
            // 固定外框内连续滚动：首屏两个特殊卡加五列方形档案，底部可访问最后一项。
            music->discover->tab = "playlists";
            const auto originalMore = music->discover->more;
            music->discover->more = false;
            hud.openModal("discover");
            for (const double stageWidth : {1280.0, 1920.0, 2560.0}) {
                hud.discoverScroll = 0;
                hud.draw(archiveFrame, stageWidth, 50);
                const auto modalWidth = std::min(1260.0, stageWidth - 100);
                const QRectF expected((stageWidth - modalWidth) / 2, 122, modalWidth, 836);
                if (hud.modalBounds(stageWidth) != expected) {
                    qCritical() << "Discovery redesign changed its external bounds";
                    ok = false;
                }
                QVector<QRectF> cards;
                for (int index = 0; index < 7; ++index) {
                    const auto target = getHit(hud.hits, "discover:item:" + QString::number(index));
                    const QRectF rectangle(target["x"].toDouble(), target["y"].toDouble(),
                                           target["width"].toDouble(), target["height"].toDouble());
                    if (target.isEmpty() || !expected.contains(rectangle)) {
                        qCritical() << "Discovery card missing or outside panel" << index << stageWidth;
                        ok = false;
                    }
                    for (const auto &previous : cards) {
                        if (previous.intersects(rectangle)) {
                            qCritical() << "Discovery item hit targets overlap";
                            ok = false;
                        }
                    }
                    if (index >= 2 && (!cards.isEmpty() && index > 2) && rectangle.y() != cards.last().y()) {
                        qCritical() << "Discovery archive must have five cards per row";
                        ok = false;
                    }
                    cards.append(rectangle);
                }
                if (hasAction(hud.hits, "discover:next") || hasAction(hud.hits, "discover:prev")) {
                    qCritical() << "Discovery content still uses pagination controls";
                    ok = false;
                }
                const auto viewport =
                    DiscoverMusicCard::layout(expected, music->discover->items.size()).viewport;
                // 标题和面板之外的滚动不应移动档案，触控板的连续距离则应精确累计。
                hud.wheel(expected.center().x(), expected.top() + 150, -120, 1, 75.);
                if (hud.discoverScroll != 0) {
                    qCritical() << "Discovery header intercepted archive scrolling";
                    ok = false;
                }
                hud.wheel(viewport.center().x(), viewport.center().y(), 0, 0, 75.);
                if (hud.discoverScroll != 75) {
                    qCritical() << "Discovery lost continuous trackpad distance";
                    ok = false;
                }
                hud.wheel(viewport.center().x(), viewport.center().y(), -120, 1, 10000.);
                hud.draw(archiveFrame, stageWidth, 50);
                const auto last = music->discover->items.size() - 1;
                if (!hasAction(hud.hits, "discover:item:" + QString::number(last)) ||
                    hasAction(hud.hits, "discover:item:0") ||
                    hud.discoverScroll != hud.discoverScrollMaximum) {
                    qCritical() << "Discovery scrolling lost the last archive or retained special cards";
                    ok = false;
                }
                for (const auto &value : hud.hits) {
                    const auto target = value.toObject();
                    if (!target["action"].toString().startsWith("discover:item:")) {
                        continue;
                    }
                    const QRectF rectangle(target["x"].toDouble(), target["y"].toDouble(),
                                           target["width"].toDouble(), target["height"].toDouble());
                    if (!viewport.contains(rectangle)) {
                        qCritical() << "Scrolled archive hit target escaped its viewport";
                        ok = false;
                    }
                }
                hud.wheel(viewport.center().x(), viewport.center().y(), 120, -1, -10000.);
            }
            music->discover->more = originalMore;
            hud.categoryPicker = true;
            music->discover->tab = "categories";
            music->discover->categories = {};
            music->discover->categoriesLoading = false;
            music->discover->categoryStatus = QStringLiteral("网络不可用");
            hud.draw(archiveFrame, 1920, 51);
            bool desktopCategoryFailure = false;
            for (const auto &value : hud.commands) {
                const auto command = value.toArray();
                desktopCategoryFailure =
                    desktopCategoryFailure || (command.first() == "text" && command.at(1) == "分类读取失败");
            }
            if (!desktopCategoryFailure || !hasAction(hud.hits, "discover:categories-retry")) {
                qCritical() << "Desktop discovery category failure lost its status or retry entry";
                ok = false;
            }
            hud.categoryPicker = false;
            music->discover->categoryStatus.clear();
            music->discover->tab = "playlists";
            hud.draw(archiveFrame, 1920, 51.1);
            const auto originalFirst = music->discover->items.first();
            const auto originalThird = music->discover->items.at(2);
            const QString coverKey = "file:///rhine-offline/discovery-cover.png";
            QImage wideCover(200, 100, QImage::Format_RGB32);
            wideCover.fill(Qt::green);
            host.fixtureImage(coverKey, wideCover);
            auto covered = originalFirst.toObject();
            covered["cover"] = coverKey;
            music->discover->items[0] = covered;
            const QString squareKey = "file:///rhine-offline/discovery-square.png";
            QImage squareCover(100, 100, QImage::Format_RGB32);
            squareCover.fill(Qt::blue);
            host.fixtureImage(squareKey, squareCover);
            auto squareEntry = originalThird.toObject();
            squareEntry["cover"] = squareKey;
            music->discover->items[2] = squareEntry;
            hud.draw(archiveFrame, 1920, 50);
            bool aspectPreserved = false;
            bool squarePreserved = false;
            bool framedCover = false;
            bool centeredTab = false;
            const auto selectedTab = getHit(hud.hits, "discover:tab:playlists");
            const auto tabCenter = selectedTab["x"].toDouble() + selectedTab["width"].toDouble() / 2;
            for (const auto &value : hud.commands) {
                const auto command = value.toArray();
                if (command.first() == "rotate") {
                    framedCover = std::abs(command.at(1).toDouble() - 0.0872664626) < 0.00001;
                }
                if (command.first() == "text" && command.at(1) == "推荐歌单") {
                    const auto center = command.at(2).toDouble() + glyphs.width("推荐歌单", 12) / 2;
                    centeredTab = std::abs(center - tabCenter) < 0.01;
                }
                if (command.size() == 6 && command.first() == "image" && command.at(1) == squareKey) {
                    squarePreserved = std::abs(command.at(4).toDouble() - command.at(5).toDouble()) < 0.01;
                }
                if (command.size() == 6 && command.first() == "image" && command.at(1) == coverKey) {
                    aspectPreserved =
                        std::abs(command.at(4).toDouble() / command.at(5).toDouble() - 2) < 0.001;
                }
            }
            if (!aspectPreserved || !squarePreserved || !framedCover || !centeredTab) {
                qCritical() << "Discovery cover or centered tabs regressed" << aspectPreserved
                            << squarePreserved << framedCover << centeredTab;
                ok = false;
            }
            if (hasDiscoverTab("daily")) {
                music->discover->items[0] = originalFirst;
                music->discover->items[2] = originalThird;
                music->discover->tab = "daily";
                hud.openModal("discover");
                hud.draw(archiveFrame, 1920, 50);
                if (!hasAction(hud.hits, "discover:open")) {
                    qCritical() << provider << "daily discover missing library button"
                                << (dark ? "dark" : "light");
                    ok = false;
                }
                hud.action("discover:open");
                if (!music->directory || music->directory->songs.size() != music->discover->items.size()) {
                    qCritical() << provider << "daily discover did not open as playlist directory"
                                << (dark ? "dark" : "light");
                    ok = false;
                }
                music->leaveDirectory(false);
            }

            // === 测试 8: 分类歌单列表选择 ===
            if (hasDiscoverTab("categories")) {
                music->discover->tab = "categories";
            music->discover->category = "1";
            music->discover->categories = QJsonArray{
                QJsonObject{{"id", "1"}, {"name", "甲"}},
                QJsonObject{{"id", "2"}, {"name", "乙"}},
            };
            hud.openModal("discover");
            hud.draw(archiveFrame, 1920, 50);
            if (!hasAction(hud.hits, "discover:categories")) {
                qCritical() << provider << "category selector missing" << (dark ? "dark" : "light");
                ok = false;
            }
            hud.action("discover:categories");
            hud.draw(archiveFrame, 1920, 50);
            if (!hasAction(hud.hits, "discover:category:1") || !hasAction(hud.hits, "discover:category:2")) {
                qCritical() << provider << "category list missing choices" << (dark ? "dark" : "light");
                ok = false;
            }
            {
                music->discover->categories = {};
                for (int index = 0; index < NativeHud::CategoryPageSize; ++index) {
                    music->discover->categories.append(QJsonObject{{"id", "edge-" + QString::number(index)},
                                                                   {"name", QString::number(index)}});
                }
                hud.categoryPage = 0;
                hud.action("discover:category-page:next");
                hud.draw(archiveFrame, 1920, 50);
                if (!hasAction(hud.hits, "discover:category:edge-39")) {
                    qCritical() << "Discovery category pagination omitted the final entry after All";
                    ok = false;
                }
            }
            }

            // 队列卡片
            ++testCount;
            hud.openModal("player");
            const auto queueBounds = hud.modalBounds(1920);
            hud.draw(archiveFrame, 1920, 50);
            if (queueBounds != QRectF(330, 122, 1260, 836)) {
                qCritical() << "Queue card changed geometry or exposed transport controls";
                ok = false;
            }
            for (const auto &mode : {QString("off"), QString("all"), QString("one"), QString("shuffle")}) {
                const auto action = "player:mode:" + mode;
                if (!hasAction(hud.hits, action)) {
                    qCritical() << "Queue playback mode missing" << mode;
                    ok = false;
                }
                hud.action(action);
                if (music->player.mode != mode) {
                    qCritical() << "Queue mode selection did not reach player" << mode;
                    ok = false;
                }
            }
            for (const auto &value : hud.hits) {
                const auto hit = value.toObject();
                const QRectF rect(hit["x"].toDouble(), hit["y"].toDouble(), hit["width"].toDouble(),
                                  hit["height"].toDouble());
                // 底部全局播放栏仍保留，不能把它误判为卡片内部控件。
                if (rect.top() > queueBounds.bottom()) {
                    continue;
                }
                if (!queueBounds.contains(rect) || hit["action"] == "player:toggle" ||
                    hit["action"] == "player:seek") {
                    qCritical() << "Queue action escaped the original card or exposed transport";
                    ok = false;
                }
            }

            const auto captureDirectory = qEnvironmentVariable("RHINE_QUEUE_CAPTURE_DIR");
            if (!providers.isEmpty() && provider == providers.first() && !captureDirectory.isEmpty()) {
                // 等待原弹窗入场结束，截图不能把透明首帧误当成最终界面。
                hud.draw(archiveFrame, 1920, 1000);
                QImage queueImage(1920, 1080, QImage::Format_ARGB32_Premultiplied);
                queueImage.fill(Qt::transparent);
                QPainter painter(&queueImage);
                glyphs.commands(painter, hud.commands, [](QString) { return QImage(); });
                painter.end();
                queueImage.save(captureDirectory + "/queue-card-" + (dark ? "dark" : "light") + ".png");
            }

            // 尾曲也必须出现在首行，不能为了填满七行把它推回页尾。
            QJsonArray localQueue;
            for (const auto &value : music->player.queue.items()) {
                auto track = value.toObject();
                track["provider"] = "local";
                track["url"] = "file:///rhine-queue-test-missing.wav";
                localQueue.append(track);
            }
            music->provider = "local";
            music->api.provider = "local";
            music->player.queue.replace(localQueue);
            const auto lastIndex = music->player.queue.size() - 1;
            music->player.current = music->player.queue.at(lastIndex);
            music->player.queue.select(lastIndex);
            hud.openModal("player");
            hud.draw(archiveFrame, 1920, 1100);
            const auto tailHit = getHit(hud.hits, "player:queue:" + QString::number(lastIndex));
            if (hud.queueOffset != lastIndex || tailHit["y"].toDouble() != queueBounds.y() + 358) {
                qCritical() << "Opening queue did not put the current final track first";
                ok = false;
            }
            hud.queueOffset = 3;
            hud.draw(archiveFrame, 1920, 1150);
            if (hud.queueOffset != 3) {
                qCritical() << "Queue repaint stole manual scrolling";
                ok = false;
            }
            const auto selectedHit = getHit(hud.hits, "player:queue:4");
            const auto removeHit = getHit(hud.hits, "player:remove:4");
            if (selectedHit.isEmpty() || removeHit.isEmpty() ||
                selectedHit["x"].toDouble() + selectedHit["width"].toDouble() > removeHit["x"].toDouble()) {
                qCritical() << "Queue selection and removal targets overlap or are missing";
                ok = false;
            }
            const auto queueBeforeClick = music->player.queue.items();
            const auto modeBeforeClick = music->player.mode;
            // 无效本地文件只验证播放分发与索引，不发起真实音乐 API 请求。
            hud.action("player:queue:4");
            if (music->player.queue.index() != 4 ||
                music->player.current != queueBeforeClick.at(4).toObject() ||
                music->player.queue.items() != queueBeforeClick || music->player.mode != modeBeforeClick) {
                qCritical() << "Queue click changed order or did not start the selected track";
                ok = false;
            }
            hud.openModal("player");
            if (hud.queueOffset != 4) {
                qCritical() << "Reopening queue did not follow the new current track";
                ok = false;
            }
            music->player.queue.clear();
            music->player.current = {};
            hud.openModal("player");
            hud.draw(archiveFrame, 1920, 1200);
            if (hud.queueOffset != 0 || hasAction(hud.hits, "player:queue:0")) {
                qCritical() << "Empty queue retained a song target or invalid scroll offset";
                ok = false;
            }

            delete music;
        }
    }

    {
        // 插件包导入与卸载走同一套用户插件目录，测试后必须恢复现场。
        QTemporaryDir source;
        const auto id = QStringLiteral("hud-import-fixture");
        const auto directory = source.path() + "/plugin";
        QDir().mkpath(directory);
        QFile manifest(directory + "/manifest.json");
        QFile entry(directory + "/plugin.cjs");
        const auto manifestValue = QJsonObject{{"schemaVersion", 2},
                                               {"apiVersion", "2.0"},
                                               {"id", id},
                                               {"version", "1.0.0"},
                                               {"entry", QJsonObject{{"file", "plugin.cjs"}}},
                                               {"display", QJsonObject{{"name", "HUD Import Fixture"}}},
                                               {"capabilities", QJsonObject{{"search", true}}}};
        if (!source.isValid() || !manifest.open(QIODevice::WriteOnly) || !entry.open(QIODevice::WriteOnly)) {
            qCritical() << "Cannot prepare plugin import fixture";
            ok = false;
        } else {
            manifest.write(QJsonDocument(manifestValue).toJson());
            entry.write("module.exports = { create() { return { dispatchNative() {} }; } };\n");
            manifest.close();
            entry.close();
            const auto importError = importPluginForCheck(host, directory);
            const auto detail = host.pluginDetail(id);
            const auto uninstallError = host.uninstallPlugin(id);
            ok &= record("plugin package import and uninstall",
                         importError.isEmpty() && detail["installed"].toBool() &&
                             detail["userInstalled"].toBool() && uninstallError.isEmpty() &&
                             !QDir(AppStorage::dataDirectory() + "/plugins/" + id).exists());
            QDir(AppStorage::dataDirectory() + "/plugins/.backup-" + id).removeRecursively();
            host.reloadPlugins();
        }
    }

    {
        // 验证桌面歌词锁按钮几何、位置锚点持久化与设置页动作。
        const QRect available(0, 25, 1920, 1055);
        const QSizeF singleLine(720, 84);
        const QSizeF doubleLine(720, 148);
        const QRectF emptyLock = DesktopLyrics::lockButtonRect(QSizeF(1, 1));
        const QRectF normalLock = DesktopLyrics::lockButtonRect(singleLine);
        const bool lockRectOk =
            emptyLock.isEmpty() && !normalLock.isEmpty() &&
            qAbs(normalLock.right() - (singleLine.width() - DesktopLyrics::LockButtonMargin)) < 0.01 &&
            qAbs(normalLock.center().y() - singleLine.height() / 2.0) < 0.01;

        const QVector<QRect> lShapedScreens{QRect(0, 0, 1920, 1080), QRect(1920, 0, 1440, 900)};
        const QVector<QRect> lShapedAvailable{QRect(0, 25, 1920, 1055), QRect(1920, 0, 1440, 900)};
        // 贴住无任务栏副屏底边时 y == 900，仍应命中副屏而非回退主屏。
        const QPoint secondaryBottomAnchor(2500, 900);
        const bool bottomAnchorScreenOk =
            DesktopLyrics::screenIndexForAnchor(secondaryBottomAnchor, lShapedScreens) == 1 &&
            DesktopLyrics::screenIndexForAnchor(QPoint(5000, 500), lShapedScreens) == -1;
        // 拖拽进入 L 形屏幕左下死区时，应约束在副屏可用区域内。
        const QRect deadZoneTarget = DesktopLyrics::targetBoundsForDrag(
            QPoint(2500, 1020), QRect(2140, 960, 720, 84), lShapedScreens, lShapedAvailable);
        const QPoint clampedFromDeadZone =
            DesktopLyrics::clampTopLeft(QPoint(2140, 960), singleLine, deadZoneTarget);
        const bool dragBoundsOk =
            deadZoneTarget == lShapedAvailable.at(1) &&
            (clampedFromDeadZone.y() + qRound(singleLine.height())) == lShapedAvailable.at(1).height();

        const QPoint savedAnchor(520, 600);
        const auto parsedValid = DesktopLyrics::parsePosition(DesktopLyrics::formatPosition(savedAnchor));
        const auto parsedNegative = DesktopLyrics::parsePosition(QStringLiteral("-300,480"));
        const bool parseOk = parsedValid == savedAnchor && parsedNegative == QPoint(-300, 480) &&
                             !DesktopLyrics::parsePosition(QString()).has_value() &&
                             !DesktopLyrics::parsePosition(QStringLiteral("bad")).has_value() &&
                             !DesktopLyrics::parsePosition(QStringLiteral("1,2,3")).has_value();

        const QPoint placedSingle = DesktopLyrics::placeAtAnchor(singleLine, savedAnchor, available);
        const QPoint placedDouble = DesktopLyrics::placeAtAnchor(doubleLine, savedAnchor, available);
        const QPoint clamped = DesktopLyrics::placeAtAnchor(singleLine, QPoint(5000, -100), available);
        const bool anchorOk =
            DesktopLyrics::anchorFromTopLeft(placedSingle, singleLine) == savedAnchor &&
            placedDouble.x() == placedSingle.x() &&
            (placedDouble.y() + qRound(doubleLine.height())) ==
                (placedSingle.y() + qRound(singleLine.height())) &&
            clamped.x() == available.x() + available.width() - qRound(singleLine.width()) &&
            clamped.y() == available.y();

        bool settingsActionsOk = true;
        if constexpr (PlatformFeatures::DesktopLyrics) {
            MusicLibrary desktopLyricsMusic(&host, QJsonObject{});
            NativeHud desktopLyricsHud(&host, &glyphs, &desktopLyricsMusic, {});
            desktopLyricsHud.reduced = true;
            const QJsonObject frame{{"mode", "archive"}};
            desktopLyricsHud.action("desktop-lyrics:open");
            desktopLyricsHud.draw(frame, 1920, 50);
            const bool lockControls = hasAction(desktopLyricsHud.hits, "desktop-lyrics:locked:off") &&
                                      hasAction(desktopLyricsHud.hits, "desktop-lyrics:locked:on");
            for (int i = 0; i < 16; ++i) {
                desktopLyricsHud.action("desktop-lyrics:scroll-down");
            }
            desktopLyricsHud.draw(frame, 1920, 51);
            settingsActionsOk = lockControls && hasAction(desktopLyricsHud.hits, "desktop-lyrics:reset-position");
        }

        ok &= record("desktop lyrics lock button, anchor placement and settings actions",
                     lockRectOk && bottomAnchorScreenOk && dragBoundsOk && parseOk && anchorOk && settingsActionsOk);
    }

    qInfo() << "Native HUD core functionality tests:" << testCount << (ok ? "passed" : "FAILED");
    return ok;
}

/** 切歌不得抢走正在浏览的另一首歌；看着正在播放的那首时仍要跟随。 */
bool checkPlaybackFollowGuard(Host &host, const QJsonObject &content) {
    MusicLibrary music(&host, content);
    auto playing = song(61);
    auto browsed = song(62);
    auto next = song(63);
    for (auto *track : {&playing, &browsed, &next}) {
        (*track)["provider"] = music.provider;
    }
    if (!music.openArchiveSnapshot("Guard collection", {playing, browsed, next}, playing, true, true) ||
        music.player.current["id"] != playing["id"] ||
        !music.selectArchiveTrack(1, MusicLibrary::TrackAction::Details, false) ||
        music.current["id"] != browsed["id"] || music.frame["mode"] != "detail") {
        qCritical() << "Follow guard could not browse another track";
        return false;
    }
    // 从队列末尾回到开头，两次切歌都应保留正在浏览的第二首。
    music.player.next(-1, true);
    if (music.player.current["id"] != next["id"] || music.current["id"] != browsed["id"]) {
        qCritical() << "Switching tracks hijacked the song the user was browsing";
        return false;
    }
    music.skipDetailOnSwitch = true;
    music.player.next(1, true);
    if (music.player.current["id"] != playing["id"] || music.current["id"] != browsed["id"] ||
        music.frame["mode"] != "detail") {
        qCritical() << "Skip-detail setting replaced the song in the open detail page";
        return false;
    }
    music.skipDetailOnSwitch = false;
    // 播放推进到正在浏览的第二首后，即使没有重新选曲，下次切歌仍应跟随。
    music.player.next(1, true);
    if (music.player.current["id"] != browsed["id"] || music.current["id"] != browsed["id"]) {
        qCritical() << "Playback did not catch up to the browsed song";
        return false;
    }
    music.player.next(1, true);
    if (music.player.current["id"] != next["id"] || music.current["id"] != next["id"]) {
        qCritical() << "Playback stopped following after reaching the browsed song";
        return false;
    }
    // 歌词模式下即使正在浏览别的歌，视图仍要跟随播放。
    if (!music.archiveSelectTrack(1, false) || music.current["id"] != browsed["id"]) {
        qCritical() << "Follow guard could not browse away before the lyrics check";
        return false;
    }
    music.followPlaybackForLyrics = true;
    music.player.next(1, true);
    if (music.player.current["id"] != playing["id"] || music.current["id"] != playing["id"]) {
        qCritical() << "Lyrics mode stopped following playback while browsing another song";
        return false;
    }
    return true;
}

namespace {
/** #146：紧凑歌单内搜索页滚动时，state 输入层必须与搜索框同坐标，且离开视口后被裁剪。 */
bool checkSearchScrollFollow(const QString &root, Glyphs &glyphs, const QJsonObject &content) {
    Host host(root, true);
    std::unique_ptr<MusicLibrary> music(createTestMusicLibrary(&host, hudTestProvider(), content));
    const auto track = [](int id, QString title) {
        auto value = song(id);
        value["title"] = title;
        value["album"] = "Archive";
        value["artist"] = "Artist";
        value["provider"] = hudTestProvider();
        return value;
    };
    QJsonArray songs;
    for (int index = 1; index <= 60; ++index) {
        songs.append(track(index, QStringLiteral("Remote %1").arg(index, 3, 10, QLatin1Char('0'))));
    }
    QJsonArray ids;
    for (const auto &value : songs) {
        ids.append(value.toObject()["id"]);
    }
    auto directory = std::make_shared<MusicDirectory>();
    directory->item = MusicData::item("playlist", "88", "核心歌单");
    directory->item["trackCount"] = songs.size();
    directory->songs = songs;
    directory->ids = ids;
    directory->cursor = ids.size();
    directory->parentLane = 2;
    music->directory = directory;
    music->current = directory->item;
    music->tracks = songs;
    music->trackIDs = ids;
    music->trackCursor = ids.size();
    music->selectedLane = 2;
    music->player.queue.replace(songs);
    music->player.current = songs.first().toObject();
    music->player.queue.select(0);
    host.fixture = [songs](QString route, QJsonObject) {
        QJsonValue value;
        if (route.endsWith("/songs")) {
            value = songs;
        }
        return QJsonObject{{"body", QJsonObject{{"code", 200}, {"value", value}}}};
    };
    HudSceneActions scene;
    scene.mode = [](QString) {};
    scene.pointer = [](QString, double, double, double) {};
    NativeHud hud(&host, &glyphs, music.get(), scene);
    hud.reduced = true;
    const QJsonObject frame{{"mode", "archive"}, {"detail", 1}, {"selected", 0}};
    music->frame = frame;
    constexpr double width = 393. * 1080 / 852;
    hud.draw(frame, width, 1);
    const auto homeState = hud.state();
    const auto homeClip = homeState["inputClip"].toObject();
    const double homeUnit = homeState["compactUnit"].toDouble();
    if (!homeState["compactScrollRect"].isNull()
        && !homeState["compactScrollRect"].toObject().isEmpty()) {
        qCritical() << "Expected empty compactScrollRect on compact home:" << homeState["compactScrollRect"];
        return false;
    }
    if (homeClip["x"].toDouble() != 0. || homeClip["y"].toDouble() != 0.
        || std::abs(homeClip["width"].toDouble() - 393. * homeUnit) > 0.5
        || std::abs(homeClip["height"].toDouble() - 1080.) > 0.5) {
        qCritical() << "Fallback inputClip height must be full stage 1080:" << homeClip << "unit" << homeUnit;
        return false;
    }
    hud.action("mobile:playlist-search");
    hud.draw(frame, width, 2);
    hud.setQuery("Remote");
    hud.draw(frame, width, 3);
    const double unit = hud.state()["compactUnit"].toDouble();
    const auto input = [&] {
        const auto state = hud.state();
        return QRectF(state["inputX"].toDouble(), state["inputY"].toDouble(),
                      state["inputWidth"].toDouble(), state["inputHeight"].toDouble());
    };
    const QRectF start = input();
    if (!qFuzzyCompare(start.x() + 1, 58. * unit + 1) || !qFuzzyCompare(start.width() + 1, 277. * unit + 1) ||
        !qFuzzyCompare(start.height() + 1, 47. * unit + 1)) {
        qCritical() << "Search input rect no longer matches the drawn field:" << start << "unit" << unit;
        return false;
    }
    if (std::abs(start.y() - 130. * unit) > 0.5) {
        qCritical() << "Search input did not start at the content top:" << start << "unit" << unit;
        return false;
    }
    const auto viewport = hud.state()["inputClip"].toObject();
    if (std::abs(viewport["y"].toDouble() - 130. * unit) > 0.5 || viewport["height"].toDouble() <= 0) {
        qCritical() << "Search input clip window is not reported:" << viewport << "unit" << unit;
        return false;
    }
    if (hud.state()["modal"].toString() != "search" || !hud.state()["playlistSearchScoped"].toBool()
        || hud.state()["playlistSearchActive"].toBool()) {
        qWarning() << "Scoped search page no longer matches the reported user path:" << hud.state()["modal"]
                   << hud.state()["playlistSearchScoped"] << hud.state()["playlistSearchActive"];
    }
    hud.wheel(width / 2, 300, 0, std::nullopt, 40. * unit);
    hud.draw(frame, width, 4);
    const QRectF partial = input();
    const QRectF window(viewport["x"].toDouble(), viewport["y"].toDouble(), viewport["width"].toDouble(),
                        viewport["height"].toDouble());
    if (std::abs(partial.y() - (start.y() - 40. * unit)) > 0.5 || partial.height() != start.height()
        || hud.state()["compactInputVisible"].toBool() != true) {
        qCritical() << "Search input was shortened instead of scrolled:" << partial << "start" << start;
        return false;
    }
    if (std::abs(partial.intersected(window).height() - 7. * unit) > 0.5) {
        qCritical() << "Partial clip band is wrong:" << partial.intersected(window) << "unit" << unit;
        return false;
    }
    hud.wheel(width / 2, 300, 0, std::nullopt, 200. * unit);
    hud.draw(frame, width, 5);
    const QRectF outside = input();
    if (std::abs(outside.y() - (start.y() - 240. * unit)) > 0.5 || !outside.intersected(window).isEmpty()
        || hud.state()["compactInputVisible"].toBool()) {
        qCritical() << "Search input stayed visible after leaving the viewport:" << outside << "window" << window;
        return false;
    }
    hud.wheel(width / 2, 300, 0, std::nullopt, -500. * unit);
    hud.draw(frame, width, 6);
    const QRectF restored = input();
    if (std::abs(restored.y() - start.y()) > 0.5 || hud.state()["compactInputVisible"].toBool() != true) {
        qCritical() << "Search input did not come back after scrolling the field back:" << restored << "start" << start;
        return false;
    }
    hud.draw(frame, 1920., 7);
    const auto desktop = hud.state();
    if (desktop["compactLayout"].toBool() || desktop.contains("inputClip")
        || desktop["inputWidth"].toDouble() <= 0. || desktop["inputHeight"].toDouble() <= 0.) {
        qCritical() << "Desktop search input state is unexpected:" << desktop["compactLayout"]
                    << desktop.contains("inputClip") << desktop["inputWidth"] << desktop["inputHeight"];
        return false;
    }
    qInfo() << "Search scroll follow checks passed";
    return true;
}

}

#ifdef RHINE_HUD_REGRESSION_TEST_MAIN
/** 插件安装与同步阻塞链路：阻塞作用域仅主线程计数、解除后按最新值发布、动作延迟出输入栈。 */
bool checkPluginInstallDeferral(const QString &root, const QJsonObject &content) {
    if (PluginControl::synchronousBlockingDepth() != 0) {
        qCritical() << "阻塞深度初始值不是 0：" << PluginControl::synchronousBlockingDepth();
        return false;
    }
    int clearedCount = 0;
    auto disconnect = PluginControl::onSynchronousBlockingCleared([&] { ++clearedCount; });
    {
        PluginControl::BlockingScope outer;
        if (PluginControl::synchronousBlockingDepth() != 1 || clearedCount != 0) {
            qCritical() << "进入外层阻塞作用域后状态异常";
            return false;
        }
        {
            PluginControl::BlockingScope inner;
            if (PluginControl::synchronousBlockingDepth() != 2 || clearedCount != 0) {
                qCritical() << "嵌套阻塞作用域深度不是 2";
                return false;
            }
        }
        if (PluginControl::synchronousBlockingDepth() != 1 || clearedCount != 0) {
            qCritical() << "退出内层后不应触发归零回调";
            return false;
        }
    }
    if (PluginControl::synchronousBlockingDepth() != 0 || clearedCount != 1) {
        qCritical() << "退出外层后深度应归零并恰好触发一次归零回调：" << clearedCount;
        return false;
    }
    disconnect();
    {
        PluginControl::BlockingScope again;
    }
    if (clearedCount != 1) {
        qCritical() << "取消订阅后不应再收到归零回调";
        return false;
    }

    HitListModel model;
    model.publish({1, 2});
    const QPersistentModelIndex retained(model.index(0));
    int changes = 0;
    QObject::connect(&model, &QAbstractItemModel::dataChanged, [&changes] { ++changes; });
    model.publish({3, 2, 4});
    model.publish({3});
    if (!retained.isValid() || retained.data(Qt::UserRole).toInt() != 3 || changes != 1 ||
        model.rowCount() != 1) {
        qCritical() << "命中区局部更新不应重置已有行";
        return false;
    }

    model.publish({3, 4, 5, 6, 7});
    QList<QPair<int, int>> ranges;
    QObject::connect(&model, &QAbstractItemModel::dataChanged,
                     [&ranges](const QModelIndex &first, const QModelIndex &last) {
                         ranges.append({first.row(), last.row()});
                     });
    model.publish({8, 9, 5, 10, 11});
    if (ranges != QList<QPair<int, int>>{{0, 1}, {3, 4}} || retained.data(Qt::UserRole).toInt() != 8) {
        qCritical() << "滚动命中更新应合并连续行并保留未变行";
        return false;
    }

    HitsGate gate;
    if (!gate.submit(QVariantList{1}, false) || gate.value() != QVariantList{1}) {
        qCritical() << "空闲时首个命中应当立即发布";
        return false;
    }
    if (gate.submit(QVariantList{1}, false)) {
        qCritical() << "空闲时相同命中不应重复发布";
        return false;
    }
    if (!gate.submit(QVariantList{2}, false) || gate.value() != QVariantList{2}) {
        qCritical() << "空闲时新命中应当立即发布";
        return false;
    }

    // 阻塞期 A(2) -> B(3) -> C(4)，解除阻塞时传入新帧 D(5)：必须直接发布最新 D，而非过期 C。
    {
        PluginControl::BlockingScope blocking;
        if (gate.submit(QVariantList{3}, PluginControl::synchronousBlockingDepth() > 0) ||
            gate.submit(QVariantList{4}, PluginControl::synchronousBlockingDepth() > 0)) {
            qCritical() << "阻塞期间不得发布命中";
            return false;
        }
        if (!gate.pending() || gate.value() != QVariantList{2}) {
            qCritical() << "阻塞期间应暂存待发布命中且不改已发布值";
            return false;
        }
    }
    if (!gate.submit(QVariantList{5}, false) || gate.value() != QVariantList{5} || gate.pending()) {
        qCritical() << "解除阻塞并传入新命中时应发布最新入参而非过期暂存值";
        return false;
    }
    if (gate.submit(QVariantList{5}, false)) {
        qCritical() << "发布新值后相同命中不应重复发布";
        return false;
    }

    // 阻塞期 A(5) -> B(6) -> A(5)：回到已发布值后待发布项作废，flush() 不得补发。
    {
        PluginControl::BlockingScope blocking;
        if (gate.submit(QVariantList{6}, true) || gate.submit(QVariantList{5}, true)) {
            qCritical() << "A->B->A 阻塞期间不得发布";
            return false;
        }
        if (gate.pending()) {
            qCritical() << "回到已发布值后不应残留待发布项";
            return false;
        }
    }
    if (gate.flush() || gate.value() != QVariantList{5}) {
        qCritical() << "A->B->A 解除阻塞后 flush() 不得补发";
        return false;
    }

    // 阻塞期静帧场景 A(5) -> B(7)，无新帧步进时靠 flush() 补发一次。
    {
        PluginControl::BlockingScope blocking;
        if (gate.submit(QVariantList{7}, true)) {
            qCritical() << "A->B 阻塞期间不得发布";
            return false;
        }
    }
    if (!gate.flush() || gate.value() != QVariantList{7} || gate.pending()) {
        qCritical() << "静帧解除阻塞后 flush() 应补发阻塞期最新命中";
        return false;
    }
    if (gate.flush()) {
        qCritical() << "flush() 补发后再次 flush() 不得重复发布";
        return false;
    }

    // 验证插件管理与导入动作均脱离当前 action() 调用栈执行。
    Host host(root, true);
    MusicLibrary music(&host, content);
    Glyphs glyphs(root);
    NativeHud hud(&host, &glyphs, &music, {});
    bool packageRequested = false;
    QObject::connect(&hud, &NativeHud::pluginPackageRequested, &hud, [&] { packageRequested = true; });
    hud.action(QStringLiteral("plugin:import-package"));
    if (packageRequested) {
        qCritical() << "plugin:import-package 不得在 action() 内同步触发";
        return false;
    }
    hud.action(QStringLiteral("plugins"));
    if (hud.modal == QStringLiteral("plugins")) {
        qCritical() << "plugins 动作不得在 action() 内同步切模态";
        return false;
    }
    QCoreApplication::processEvents();
    if (!packageRequested || hud.modal != QStringLiteral("plugins")) {
        qCritical() << "事件循环轮转后应完成延迟的插件动作";
        return false;
    }
    const QJsonObject manifest{{"id", "fixture"}, {"publisher", "Rhine Lab"}, {"official", true}};
    for (const bool official : {false, true}) {
        emit host.pluginInstallConfirmation({{"manifest", manifest}, {"official", official}});
        for (const double width : {1920., 500.}) {
            hud.draw({}, width, 50., width);
            hud.draw({}, width, 51., width);
            const auto title =
                official ? QStringLiteral("【官方】fixture") : QStringLiteral("【第三方】fixture");
            const auto action =
                official ? QStringLiteral("确认安装") : QStringLiteral("我了解风险，继续安装");
            if (!hasHudText(hud, title) || !hasHudText(hud, action) ||
                !hasAction(hud.hits, "plugin:confirm-install")) {
                qCritical() << "插件安装标识或确认操作缺失" << width << title << action;
                return false;
            }
        }
    }
    return true;
}
int main(int argc, char **argv) {
    // Windows 的 Qt 日志可能只送到调试器，回归失败必须输出到 CTest 标准错误。
    qInstallMessageHandler([](QtMsgType type, const QMessageLogContext &context, const QString &message) {
        const auto text = qFormatLogMessage(type, context, message).toUtf8();
        std::fprintf(stderr, "%s\n", text.constData());
        std::fflush(stderr);
    });
    QGuiApplication application(argc, argv);
    QTemporaryDir storage;
    if (!storage.isValid() || !AppStorage::initializePortable(storage.path()).isEmpty()) {
        return 1;
    }
    if (application.arguments().value(1) == "--playback-settings") {
        return checkPlaybackSettings(application.arguments().value(2)) ? 0 : 1;
    }
    const auto root = application.arguments().value(1);
    Glyphs glyphs(root);
    if (application.arguments().contains("--playback-follow-guard")) {
        Host host(root, true);
        const auto content = QJsonDocument::fromJson(host.read("slots.json").toUtf8()).object();
        return checkPlaybackFollowGuard(host, content) ? 0 : 1;
    }
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS) || (defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID))
    if (application.arguments().contains("--rehearsal-entry")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkRehearsalEntry(root, glyphs, content) ? 0 : 1;
    }
    if (application.arguments().contains("--distribution-settings")) {
        Host host(root, true);
        const auto content = QJsonDocument::fromJson(host.read("slots.json").toUtf8()).object();
        return checkDistributionSettings(host, glyphs, content) ? 0 : 1;
    }
    if (application.arguments().contains("--settings-category-highlight")) {
        Host host(root, true);
        const auto content = QJsonDocument::fromJson(host.read("slots.json").toUtf8()).object();
        return checkSettingsCategoryHighlight(host, glyphs, content) && checkRehearsalSettings(host, glyphs, content) &&
                       checkAcousticTuning(host, glyphs, content)
                   ? 0
                   : 1;
    }
#endif
    if (application.arguments().contains("--legacy-music-search")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkLegacyMusicSearch(root, glyphs, content) ? 0 : 1;
    }
    if (application.arguments().contains("--siren-spotlight-search")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkSirenSpotlightSearch(root, glyphs, content) ? 0 : 1;
    }
    if (application.arguments().contains("--spotlight-search")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkSpotlightSearch(root, glyphs, content) ? 0 : 1;
    }
    if (application.arguments().contains("--portrait-quality")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkPortraitQuality(root, glyphs, content) ? 0 : 1;
    }
    if (application.arguments().contains("--portrait-cover-viewer")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkPortraitCoverViewer(root, glyphs, content) ? 0 : 1;
    }
    if (application.arguments().contains("--discovery-single-play-queue")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkDiscoverySinglePlayQueue(root, glyphs, content) ? 0 : 1;
    }
    if (application.arguments().contains("--detail-autoplay-queue")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkDetailAutoplayQueue(root, glyphs, content) ? 0 : 1;
    }
    if (application.arguments().contains("--archive-playback-source")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkArchivePlaybackSourceAfterRestore(root, content) ? 0 : 1;
    }
    if (application.arguments().contains("--archive-disc-actions")) {
        Host host(root, true);
        const auto content = QJsonDocument::fromJson(host.read("slots.json").toUtf8()).object();
        if (!checkPlaybackPresets(host, glyphs, content)) {
            qCritical() << "播放预设回归失败";
            return 1;
        }
        return checkArchiveTrackListPlayback(host, glyphs, content) ? 0 : 1;
    }
    if (application.arguments().contains("--archive-track-list")) {
        Host host(root, true);
        const auto content = QJsonDocument::fromJson(host.read("slots.json").toUtf8()).object();
        return checkArchiveTrackListUnification(host, glyphs, content) ? 0 : 1;
    }
    if (application.arguments().contains("--song-detail-themes")) {
        Host host(root, true);
        const auto content = QJsonDocument::fromJson(host.read("slots.json").toUtf8()).object();
        const bool album = checkAlbumTrackSelection(root, glyphs, content);
        const bool overview = checkSongOverviewExtras(root, glyphs, content);
        return album && overview ? 0 : 1;
    }
    if (application.arguments().contains("--glass")) {
        Host host(root, true);
        const auto content = QJsonDocument::fromJson(host.read("slots.json").toUtf8()).object();
        return checkHudGlassMaterials(host, glyphs, content) && checkResponsiveTransitions() ? 0 : 1;
    }
    if (application.arguments().contains("--modern-player-bar")) {
        // 独立入口：不依赖音乐源插件，也不受完整 HUD 套件中其他检查的影响。
        return checkSettingsSchema() && checkModernPlayerBar(glyphs) ? 0 : 1;
    }
    if (application.arguments().contains("--archive-overview-detail")) {
        return checkArchiveOverviewDetail(root) && checkGlassArchiveScene(root) ? 0 : 1;
    }
    if (application.arguments().contains("--plugin-initialization")) {
        return checkPluginInitialization(root, glyphs) ? 0 : 1;
    }
    if (application.arguments().contains("--netease-playlist-state")) {
        return checkNeteasePlaylistLoadingAndRetry(root, glyphs) ? 0 : 1;
    }
    if (application.arguments().contains("--personal-liked-collection")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkPersonalLikedCollection(root, glyphs, content) ? 0 : 1;
    }
    if (application.arguments().contains("--archive-scene-rebuild-policy")) {
        return !archiveSceneNeedsRebuild(true, true) && archiveSceneNeedsRebuild(false, true) &&
                       archiveSceneNeedsRebuild(true, false)
                   ? 0
                   : 1;
    }
    if (application.arguments().contains("--account-cache-scope")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkAccountCacheScope(root, content) ? 0 : 1;
    }
    if (application.arguments().contains("--plugin-reload-expired-account")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkPluginReloadExpiredAccount(root, content) ? 0 : 1;
    }
    if (application.arguments().contains("--plugin-reload-inflight-archive")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkPluginReloadClearsInflightArchiveLoad(root, content) ? 0 : 1;
    }
    if (application.arguments().contains("--archive-removed-while-open")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkArchiveRemovedWhileOpen(root, content) ? 0 : 1;
    }
    if (application.arguments().contains("--plugin-reload-account-requests")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkPluginReloadAccountRequests(root, content) ? 0 : 1;
    }
    if (application.arguments().contains("--plugin-reload-archive-preservation")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkPluginReloadArchivePreservation(root, content) ? 0 : 1;
    }
    if (application.arguments().contains("--plugin-install-deferral")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkPluginInstallDeferral(root, content) ? 0 : 1;
    }
    if (application.arguments().contains("--album-scroll-rail")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkAlbumScrollRail(root, glyphs, content) ? 0 : 1;
    }
    if (application.arguments().contains("--search-scroll-follow")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkSearchScrollFollow(root, glyphs, content) ? 0 : 1;
    }
    if (application.arguments().contains("--portrait-scroll-to-top")) {
        const auto content = QJsonDocument::fromJson(Host(root, true).read("slots.json").toUtf8()).object();
        return checkPortraitScrollToTop(root, glyphs, content) ? 0 : 1;
    }
    return runNativeHudChecks(root, glyphs) ? 0 : 1;
}
#endif
