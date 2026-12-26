#include <QScopedValueRollback>
#include "NativeHud.h"
#include "AcousticTuning.h"
#include "DspSettings.h"
#include <QNetworkReply>
#include "TransitionPcm.h"
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>
#include <QNetworkAccessManager>
#include "ResponsiveHudCanvas.h"
#include "AudioCacheCard.h"
#if RHINE_SENTRY
#include "SentryTelemetry.h"
#endif
#include "AppIdentity.h"
#include "DesktopLyricsAppearance.h"
#include "Host.h"
#include "PoolTaskGuard.h"
#ifdef Q_OS_MACOS
#include "MacMenuBarSettings.h"
#endif
#include "MusicLibrary.h"
#include "ProviderRegistry.h"
#include "PluginSettings.h"
#include "MusicPlayer.h"
#include "PlatformFeatures.h"
#include "SettingsCard.h"
#include "UiSoundFeedback.h"
#include "SettingsSchema.h"
#include "render/RenderModePolicy.h"
#include <QHash>
#include <QMediaDevices>
#include <QAudioDevice>
#include <QPointer>
#include <QUrl>
#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>

namespace {
constexpr double SettingTitleSize = 17.;
constexpr double SettingNoteSize = SettingTitleSize;
constexpr double SettingsSidebarWidth = 250.;
constexpr double SettingsMinWide = 1320.;
constexpr double SettingsResultHeight = 68.;
constexpr double SettingsCompactItemHeight = 36.;
constexpr double ProviderCardHeight = 190.;
constexpr double ProviderCardGap = 12.;

QStringList availableProviderIds() {
    auto ids = ProviderRegistry::instance().ids();
    if (!PlatformFeatures::LocalMusic) {
        ids.removeAll("local");
    }
    return ids;
}

int providerColumns(int count, double width) {
    constexpr double minCardWidth = 168.;
    return std::clamp(int((width + ProviderCardGap) / (minCardWidth + ProviderCardGap)), 1, count);
}

struct SettingsCategory {
    const char *id;
    QString name;
    const char *icon;
};

const SettingsCategory SettingsCategories[]{
    {"playback", QStringLiteral("播放与音频"), "waveform"},
#if RHINE_REHEARSAL
    {"rehearsal", QStringLiteral("音乐工作室"), "music-note-list"},
#endif
    {"lyrics", QStringLiteral("歌词"), "waveform"},
    {"interface", QStringLiteral("外观与操作"), "switch-2"},
    {"sources", QStringLiteral("音乐来源"), "music-note-list"},
    {"graphics", QStringLiteral("渲染与诊断"), "diagnostics-clipboard"},
    {"storage", RHINE_UPDATER ? QStringLiteral("存储与更新") : QStringLiteral("存储"), "external-drive"},
};

const SettingsCategory *findCategory(const QString &id) {
    const auto it = std::find_if(std::begin(SettingsCategories), std::end(SettingsCategories),
                                 [&](const auto &category) { return category.id == id; });
    return it == std::end(SettingsCategories) ? nullptr : it;
}

QString settingsCategory(SettingsSchema::SectionId section, const QString &id = {}) {
    using SettingsSchema::SectionId;
    if (RHINE_DSP && (id.startsWith("dsp-") || id == "audio-exclusive")) {
        return "tuning";
    }
    if (id == "desktop-lyrics" || id == "menu-bar-lyrics" || id == "lyrics-blur" ||
        id == "lyrics-script" || id == "lyrics-font-scale" || id == "cantonese-spelling") {
        return "lyrics";
    }
    if (id == "global-shortcuts-settings" || id == "archive-shortcuts-settings" || id == "motion") {
        return "interface";
    }
    switch (section) {
    case SectionId::Provider:
        return "sources";
    case SectionId::Audio:
    case SectionId::Playback:
        return "playback";
    case SectionId::Rehearsal:
        return "rehearsal";
    case SectionId::Preferences:
        return "interface";
    case SectionId::Experimental:
    case SectionId::Rendering:
    case SectionId::Performance:
        return "graphics";
    default:
        return "storage";
    }
}

bool lyricsSettingsAvailable(const SettingsSchema::SettingsContext &context) {
    const auto &descriptors = SettingsSchema::descriptors();
    return std::any_of(descriptors.cbegin(), descriptors.cend(), [&](const auto &descriptor) {
        return settingsCategory(descriptor.section, descriptor.id) == "lyrics" &&
               SettingsSchema::visible(descriptor, context);
    });
}

bool settingsMatch(const QString &text, const QStringList &terms) {
    for (const auto &term : terms) {
        if (!text.contains(term, Qt::CaseInsensitive)) {
            return false;
        }
    }
    return true;
}

// The title cycles the value, but focus belongs to the visible dropdown.
QString settingsControlAction(const QString &action, bool selectedOption = false) {
    if (action.startsWith("setting:dsp-")) {
        return action;
    }
    for (const auto &descriptor : SettingsSchema::descriptors()) {
        if ((descriptor.kind == SettingsSchema::SettingKind::Choice ||
             descriptor.kind == SettingsSchema::SettingKind::Switch) &&
            !action.isEmpty() && (descriptor.binding.action == action ||
                (selectedOption && !descriptor.binding.actionPrefix.isEmpty() &&
                 action.startsWith(descriptor.binding.actionPrefix)))) {
            return "expand:" + descriptor.id;
        }
    }
    return action;
}

QString settingFocusAction(const SettingsCard::RowModel &row, bool compact = false) {
    using SettingsSchema::SettingKind;
    const auto &descriptor = *row.descriptor;
    if (descriptor.id.startsWith("dsp-") && descriptor.storage == SettingsSchema::StorageType::Enum) {
        return descriptor.binding.actionPrefix + row.value.canonical;
    }
    if ((compact || descriptor.id.startsWith("dsp-") || descriptor.id == "audio-exclusive") &&
        descriptor.storage == SettingsSchema::StorageType::OnOff) {
        return QStringLiteral("settings:toggle:") + descriptor.id;
    }
    switch (descriptor.kind) {
    case SettingKind::Choice:
    case SettingKind::Switch:
        return QStringLiteral("expand:") + descriptor.id;
    case SettingKind::Stepper:
    case SettingKind::Slider:
        return descriptor.binding.actionPrefix +
               (row.incrementValue.isEmpty() ? row.decrementValue : row.incrementValue);
    default:
        return descriptor.binding.action;
    }
}

QJsonArray fade(const QJsonArray &color, double alpha) {
    auto value = color;
    value[3] = alpha;
    return value;
}

QVector<int> numericValues(const SettingsSchema::SettingDescriptor &descriptor) {
    if (!descriptor.steps.isEmpty()) {
        return descriptor.steps;
    }
    QVector<int> values;
    if (descriptor.step > 0) {
        for (int value = descriptor.minimum; value <= descriptor.maximum; value += descriptor.step) {
            values.append(value);
        }
    }
    return values;
}

double providerCardExtraHeight(const QJsonArray &settings, int hiddenCount) {
    double height = 4.;
    if (!settings.isEmpty()) {
        height += 30.;
        for (const auto &value : settings) {
            height += value.toObject().value("type").toString() == "select" ? 78. : 50.;
            if (!value.toObject().value("description").toString().isEmpty()) {
                height += 22.;
            }
        }
    }
    height += 30. + (hiddenCount > 0 ? hiddenCount * 44. : 32.);
    return height;
}

QString pluginOptionLabel(const QJsonObject &definition, const QString &value) {
    for (const auto &entry : definition.value("options").toArray()) {
        const auto option = entry.toObject();
        if (option.value("value").toString() == value) {
            return option.value("label").toString(value);
        }
    }
    return value;
}

QString pluginSettingAction(const QString &provider, const QString &id, const QString &value) {
    return QStringLiteral("plugin-setting:") + provider + ':' + id + ':' + value;
}

SettingsCard::Model buildSettingsModel(const SettingsSchema::SettingsContext &context, const QRectF &viewport,
                                       double scroll, const QString &expandedId, double textScale) {
    SettingsCard::Model model;
    model.viewport = viewport;
    model.scroll = scroll;
    model.textScale = textScale;
    for (const auto &section : SettingsSchema::sections()) {
        if (section.visible && !section.visible(context)) {
            continue;
        }
        SettingsCard::SectionModel sectionModel;
        sectionModel.meta = &section;
        if (section.customRenderer == "provider-card") {
            const auto scale = std::max(1., model.textScale);
            const int count = int(availableProviderIds().size()) + int(PlatformFeatures::ExternalPlugins);
            if (!count) {
                sectionModel.customHeight = 100.;
                model.sections.append(sectionModel);
                continue;
            }
            const int columns = providerColumns(count, (viewport.width() - 28.) / scale);
            const int rows = (count + columns - 1) / columns;
            sectionModel.customHeight = rows * (ProviderCardHeight + ProviderCardGap) - ProviderCardGap + 154.;
        } else if (section.customRenderer.isEmpty()) {
            for (const auto &descriptor : SettingsSchema::descriptors()) {
                if (descriptor.section != section.id || !SettingsSchema::visible(descriptor, context)) {
                    continue;
                }
                SettingsCard::RowModel row;
                row.descriptor = &descriptor;
                row.value = SettingsSchema::read(descriptor, context);
                row.title = SettingsSchema::displayTitle(descriptor, context);
                row.label = SettingsSchema::displayLabel(descriptor, context, row.value);
                row.choices = SettingsSchema::choices(descriptor, context);
                if (descriptor.kind == SettingsSchema::SettingKind::Stepper ||
                    descriptor.kind == SettingsSchema::SettingKind::Slider) {
                    row.decrementValue = SettingsSchema::nextValue(descriptor, context, -1);
                    row.incrementValue = SettingsSchema::nextValue(descriptor, context, 1);
                }
                row.numericValues = numericValues(descriptor);
                row.enabled = SettingsSchema::enabled(descriptor, context);
                row.expanded = expandedId == descriptor.id && row.enabled;
                sectionModel.rows.append(row);
            }
            std::sort(sectionModel.rows.begin(), sectionModel.rows.end(),
                      [](const SettingsCard::RowModel &left, const SettingsCard::RowModel &right) {
                          return left.descriptor->order < right.descriptor->order;
                      });
        }
        model.sections.append(sectionModel);
    }
    return model;
}
}

SettingsSchema::SettingsContext NativeHud::settingsContext() const {
    SettingsSchema::SettingsContext context;
    context.host = m_host;
    context.music = m_music;
    context.dark = dark;
    context.themeMode = themeMode;
    context.reduced = reduced;
    context.startupAnimation = startupAnimation;
    context.vsync = vsync;
    context.archiveMaskStrength = archiveMaskStrength;
    context.expandedId = expandedPreference;
    context.cacheMessage = cacheMessage;
    return context;
}

void NativeHud::refreshSettingsLayout() {
    if (modal != "settings" || compactSettingsOpen()) {
        return;
    }
    const auto bounds = modalBounds(width);
    const QRectF viewport(bounds.x() + 40, bounds.y() + SettingsViewportTop, bounds.width() - 80,
                          SettingsViewportBottom - SettingsViewportTop);
    auto model = desktopSettingsOpen() ? categorizedSettingsModel()
                                       : buildSettingsModel(settingsContext(), viewport, settingsScroll,
                                                            expandedPreference, textScale());
    if (!desktopSettingsOpen()) {
        const auto providerSettings = ProviderRegistry::instance().pluginSettings(m_music->provider);
        const auto hiddenCount = int(m_music->hiddenPlaylists().size());
        for (auto &section : model.sections) {
            if (section.meta->customRenderer == "provider-card") {
                section.customHeight += providerCardExtraHeight(providerSettings, hiddenCount);
            }
        }
    }
    const auto layout = SettingsCard::layout(model);
    settingsContentBottom = SettingsViewportTop + layout.contentHeight;
    settingsScroll = HudScroll::clampOffset(settingsScroll, layout.contentHeight, model.viewport.height());
}

void NativeHud::settingsPanel(double x, double y, double width) {
    const QRectF viewport(x + 40, y + SettingsViewportTop, width - 80,
                          SettingsViewportBottom - SettingsViewportTop);
    auto model =
        buildSettingsModel(settingsContext(), viewport, settingsScroll, expandedPreference, textScale());
    const auto providerSettings = ProviderRegistry::instance().pluginSettings(m_music->provider);
    const auto hiddenCount = int(m_music->hiddenPlaylists().size());
    for (auto &section : model.sections) {
        if (section.meta->customRenderer == "provider-card") {
            section.customHeight += providerCardExtraHeight(providerSettings, hiddenCount);
        }
    }
    model.optionOffset = settingsOptionOffset;
    const auto layout = SettingsCard::layout(model);
    settingsContentBottom = SettingsViewportTop + layout.contentHeight;
    settingsScroll = HudScroll::clampOffset(SettingsCard::revealExpandedControl(layout, settingsScroll),
                                            layout.contentHeight, viewport.height());
    model.scroll = settingsScroll;

    paintSettingsCards(model, layout);
}

void NativeHud::paintSettingsCards(const SettingsCard::Model &model, const SettingsCard::Layout &layout) {
    const auto viewport = model.viewport;
    SettingsCard::Colors colors;
    colors.ink = ink();
    colors.muted = fade(colors.ink, 0.55);
    colors.timingHint = dark ? QJsonArray{0.74, 0.70, 0.57, 1} : QJsonArray{0.41, 0.37, 0.26, 1};
    colors.faint = fade(colors.ink, 0.12);
    colors.line = fade(colors.ink, 0.25);
    colors.soft = dark ? QJsonArray{1, 1, 1, 0.05} : QJsonArray{0, 0, 0, 0.04};
    colors.gold = glassAccent({0.835, 0.639, 0.282, 1});
    colors.panel = dark ? QJsonArray{0.15, 0.15, 0.15, 1} : QJsonArray{0.929, 0.922, 0.894, 1};

    SettingsCard::Canvas canvas;
    if (glassDesign()) {
        canvas.design = HudUi::Design::Glass;
        colors.panel = HudUi::Glass.palette(dark).surface;
        colors.soft = fade(ink(), .10);
        canvas.control = [this](QRectF bounds, QJsonArray color) { fillCapsule(bounds, color); };
        canvas.roundedBox = [this](QRectF rect, double radius, QJsonArray fillColor, QJsonArray strokeColor) {
            if (!fillColor.isEmpty()) {
                op({"fill-path", HudUi::roundedRectPath(rect, radius), fillColor});
            }
            if (!strokeColor.isEmpty()) {
                op({"path", HudUi::roundedRectPath(rect, radius), 1., strokeColor});
            }
        };
        canvas.vCenteredText = [this](double x, QRectF box, QString value, double size, QString weight,
                                      QJsonArray color) {
            const auto glyph = m_glyphs->bounds(value, size, weight);
            const auto y = box.center().y() - glyph["y"].toDouble() - glyph["height"].toDouble() / 2.;
            text(value, x, y, size, weight, 0, color);
        };
    }
    canvas.fill = [this](double left, double top, double width, double height, QJsonArray color) {
        fill(left, top, width, height, color);
    };
    canvas.text = [this](QString value, double left, double top, double size, QString weight, double tracking,
                         QJsonArray color) { text(value, left, top, size, weight, tracking, color); };
    canvas.fit = [this](QString value, double size, double width, QString weight) {
        return fit(value, size, width, weight);
    };
    canvas.hit = [this](double left, double top, double width, double height, QString action, QString label) {
        hit(left, top, width, height, action, label);
    };
    canvas.centered = [this](QString value, double x, double cy, double size, QString weight,
                             bool horizontal) { centeredText(value, x, cy, size, weight, horizontal); };
    canvas.stroke = [this](const QRectF &rect, QJsonArray color) {
        if (glassDesign()) {
            op({"path", HudUi::roundedRectPath(rect, rect.height() / 2), 1., color});
            return;
        }
        fill(rect.left(), rect.top(), rect.width(), 1, color);
        fill(rect.left(), rect.bottom() - 1, rect.width(), 1, color);
        fill(rect.left(), rect.top(), 1, rect.height(), color);
        fill(rect.right() - 1, rect.top(), 1, rect.height(), color);
    };
    canvas.custom = [this, desktop = model.desktop](QString renderer, const QRectF &body, double scroll) {
        if (desktop && body.width() < 650. && renderer != "provider-card") {
            paintNarrowSettingsCustomSection(renderer, body);
        } else {
            paintSettingsCustomSection(renderer, body, scroll);
        }
    };

    const auto firstHit = hits.size();
    save();
    clip(viewport.x(), viewport.y(), viewport.width(), viewport.height());
    const auto expanded = SettingsCard::paint(model, layout, colors, canvas);
    restore();
    HudScroll::clipHits(hits, int(firstHit), viewport);

    const auto railX = viewport.right() + 12;
    const auto railTop = viewport.top() + 30;
    const auto railHeight = viewport.height() - 60;
    const auto track = QRectF(railX, railTop, 3, railHeight);
    const auto rail = HudScroll::rail(track, layout.contentHeight, viewport.height(), settingsScroll);
    fill(track.x(), track.y(), track.width(), track.height(),
         dark ? QJsonArray{1, 1, 1, 0.1} : QJsonArray{0, 0, 0, 0.1});
    if (rail.visible) {
        fill(rail.thumb.x(), rail.thumb.y(), rail.thumb.width(), rail.thumb.height(),
             dark ? QJsonArray{1, 1, 1, 0.45} : QJsonArray{0, 0, 0, 0.4});
    }
    if (rail.visible || !model.desktop) {
        button("↑", railX - 10, viewport.top(), 23, 25, "settings:scroll-up", 14);
        button("↓", railX - 10, viewport.bottom() - 25, 23, 25, "settings:scroll-down", 14);
    }
    if (!expanded.cells.isEmpty()) {
        // 遮罩放在全部设置行、侧边栏、返回按钮与滚动条之后，确保点击周围只会收起菜单而不会误改设置。
        hit(0, 0, m_settingsStageWidth, desktopPlayerTop(), "settings:dismiss-options", "收起选项");
        // 遮罩覆盖面板外侧，但菜单与触发器不能侵入页头和底栏。
        const auto menuHit = hits.size();
        save();
        clip(viewport.x(), viewport.y(), viewport.width(), viewport.height());
        hit(expanded.trigger.x(), expanded.trigger.y(), expanded.trigger.width(), expanded.trigger.height(),
            expanded.triggerAction, expanded.triggerLabel);
        SettingsCard::paintMenu(expanded, model.textScale, colors, canvas);
        restore();
        HudScroll::clipHits(hits, int(menuHit), viewport);
    }
}

bool NativeHud::desktopSettingsOpen() const {
    return !m_responsive.compact() &&
           (modal == "tuning" || (modal == "settings" && PlatformFeatures::desktopHudAvailable()));
}

bool NativeHud::compactSettingsOpen() const {
    return (modal == "settings" || modal == "tuning") && m_responsive.compact();
}

bool NativeHud::stopSettingsFlick() {
    return std::exchange(m_settingsFlick, std::nullopt).has_value();
}

void NativeHud::dragSettings(double stageDistance) {
    if (!compactSettingsOpen() || closing || shortcutSettingsVisible() || !std::isfinite(stageDistance) ||
        stageDistance == 0.) {
        return;
    }
    stopSettingsFlick();
    if (m_settingsFocus == "settings:search") {
        m_settingsFocus.clear();
    }
    const double unit = m_responsive.unit();
    settingsScroll = std::clamp(settingsScroll + stageDistance / unit, 0., settingsScrollMaximum());
}

bool NativeHud::flickSettings(double stageVelocity) {
    if (!compactSettingsOpen() || closing || reduced || shortcutSettingsVisible()) {
        return false;
    }
    const double unit = m_responsive.unit();
    m_settingsFlick = HudScroll::Flick::begin(settingsScroll, settingsScrollMaximum(),
                                            stageVelocity / unit, lastTime);
    return m_settingsFlick.has_value();
}

void NativeHud::advanceSettingsFlick(double time) {
    if (!m_settingsFlick || reduced || closing) {
        stopSettingsFlick();
        return;
    }
    const auto &flick = *m_settingsFlick;
    const double next = flick.sample(time);
    const double maximum = settingsScrollMaximum();
    settingsScroll = std::clamp(next, 0., maximum);
    if (flick.finished(time, next, maximum)) {
        stopSettingsFlick();
    }
}

bool NativeHud::categorizedSettingsOpen() const {
    return compactSettingsOpen() || desktopSettingsOpen();
}

double NativeHud::lyricsFontScale() const {
    bool valid = false;
    const auto percent = m_host->preference("lyrics-font-scale").toDouble(&valid);
    return valid && std::isfinite(percent) ? std::clamp(percent, 85., 130.) / 100. : 1.;
}

bool NativeHud::desktopSettingsWide() const {
    return modal != "tuning" && m_settingsStageWidth >= SettingsMinWide;
}

QRectF NativeHud::desktopSettingsViewport() const {
    const auto bounds = modalBounds(m_settingsStageWidth);
    const double sidebar = desktopSettingsWide() ? SettingsSidebarWidth : 0.;
    const double top = showSettingsSearch() ? SettingsViewportTop : 92.;
    return {bounds.x() + 24. + sidebar, bounds.y() + top, bounds.width() - 52. - sidebar,
            bounds.height() - top};
}

QRectF NativeHud::desktopSettingsSearchRect() const {
    const auto bounds = modalBounds(m_settingsStageWidth);
    return {bounds.left() + 24., bounds.top() + 93., bounds.width() - 48., 48.};
}

QVector<ResponsiveHudContent::Item> NativeHud::settingsCustomContent(const QString &renderer, double width) {
    ResponsiveHudContent::Model content;
    QScopedValueRollback<ResponsiveHudContent::Model *> sink(m_contentSink, &content);
    paintSettingsCustomSection(renderer, {0., 0., width, 0.}, 0.);
    return content.items;
}

void NativeHud::paintNarrowSettingsCustomSection(const QString &renderer, const QRectF &body) {
    double y = body.top();
    const auto height = SettingsCompactItemHeight * textScale();
    const auto items = settingsCustomContent(renderer, body.width());
    for (const auto &item : items) {
        if (!item.action.isEmpty()) {
            button(item.title, body.left(), y, body.width(), height - 4., item.action, 14);
        } else if (!item.title.isEmpty()) {
            limited(item.title, body.left() + 8, y + 8., 13., body.width() - 16., "regular");
        }
        y += height;
    }
}

SettingsCard::Model NativeHud::categorizedSettingsModel() {
    const bool desktop = desktopSettingsOpen();
    const auto viewport = desktop ? desktopSettingsViewport() : m_responsive.settingsViewport();
    auto model = buildSettingsModel(settingsContext(), viewport, settingsScroll, expandedPreference, textScale());
    const auto providerSettings = ProviderRegistry::instance().pluginSettings(m_music->provider);
    const auto hiddenCount = int(m_music->hiddenPlaylists().size());
    for (auto &section : model.sections) {
        if (section.meta->customRenderer == "provider-card") {
            section.customHeight += providerCardExtraHeight(providerSettings, hiddenCount);
        }
    }
    if (modal == "tuning") {
        model.confirmTuningReset = m_confirmTuningReset;
        const auto profile = QJsonDocument::fromJson(m_host->preference("dsp-profile").toUtf8()).object();
        if (!profile.isEmpty()) {
            model.autoEqName = profile["name"].toString();
            if (m_host->preference("dsp-eq") == "custom") {
                model.autoEqGain = profile["pa"].toDouble();
                model.autoEqDetails = QStringLiteral("%1 段 · %2")
                                          .arg(profile["g"].toArray().size())
                                          .arg(profile["source"].toString());
            }
        }
        if (m_tuningTab == "fx") {
            const auto data = m_host->preference("dsp-ir");
            if (data != m_irCache) {
                m_irCache = data;
                m_irName = QJsonDocument::fromJson(data.toUtf8()).object()["name"].toString();
            }
            model.impulseName = m_irStatus + m_irName;
        }
        model.lastEq = m_host->preference("dsp-last-eq");
    }
    model.desktop = desktop;
    model.optionOffset = settingsOptionOffset;
    // 输出状态与插件入口直接复用后端快照和既有动作。
    static const SettingsSchema::SettingsSection output{
        SettingsSchema::SectionId::Audio, 0, 0, QString(), QStringLiteral("音频设备"), "output-status", 82};
    model.sections.prepend(SettingsCard::SectionModel{&output});
    const bool searching = !m_settingsSearch.trimmed().isEmpty();
    for (auto &section : model.sections) {
        if (desktop && !searching && !section.meta->customRenderer.isEmpty() &&
            section.meta->customRenderer != "provider-card" && model.viewport.width() < 678.) {
            section.customHeight =
                settingsCustomContent(section.meta->customRenderer, model.viewport.width() - 28.).size() *
                SettingsCompactItemHeight;
        }
        section.rows.removeIf([&](const auto &row) {
            const auto category = settingsCategory(section.meta->id, row.descriptor->id);
            if (modal == "tuning") {
                return category != "tuning";
            }
            return category == "tuning" || (!searching && category != m_settingsCategory);
        });
    }
    model.sections.removeIf([&](const auto &section) {
        if (section.meta->customRenderer.isEmpty()) {
            return section.rows.isEmpty();
        }
        return modal == "tuning" || (!searching && settingsCategory(section.meta->id) != m_settingsCategory);
    });
    return model;
}

QHash<QString, double> &NativeHud::settingsOffsets() {
    return compactSettingsOpen() ? m_compactSettingsOffsets : m_settingsOffsets;
}

void NativeHud::rememberSettingsPage() {
    if (modal != "tuning" && categorizedSettingsOpen() && m_settingsSearch.trimmed().isEmpty() &&
        (desktopSettingsWide() || !m_settingsShowCategories)) {
        settingsOffsets()[m_settingsCategory] = settingsScroll;
        if (m_settingsFocus != "settings:search") {
            m_settingsFocusByCategory[m_settingsCategory] = m_settingsFocus;
        }
    }
}

void NativeHud::setExpandedPreference(const QString &id) {
    if (expandedPreference == id) {
        return;
    }
    expandedPreference = id;
    settingsOptionOffset = 0;
    if (m_uiSounds) {
        m_uiSounds->playSurface(!id.isEmpty());
    }
}

void NativeHud::setSettingsSearch(const QString &text) {
    if (!categorizedSettingsOpen() || closing || shortcutSettingsVisible() || m_settingsSearch == text) {
        return;
    }
    stopSettingsFlick();
    rememberSettingsPage();
    m_settingsSearch = text;
    m_settingsMatches.clear();
    m_settingsFocus = showSettingsSearch() ? QStringLiteral("settings:search") : QString();
    settingsScroll =
        modal != "tuning" && text.trimmed().isEmpty() && (desktopSettingsWide() || !m_settingsShowCategories)
            ? settingsOffsets().value(m_settingsCategory)
            : 0.;
    setExpandedPreference({});
    m_host->invalidate();
}

#if RHINE_REHEARSAL
void NativeHud::setRehearsalSettings(RehearsalSettings settings) {
    if (m_rehearsalSettings != settings) {
        m_rehearsalSettings = std::move(settings);
        if (modal == "settings") {
            m_host->invalidate();
        }
    }
}
#endif

bool NativeHud::categorizedSettingsAction(const QString &value) {
#if RHINE_REHEARSAL
    const auto mixPrefix = QStringLiteral("settings:rehearsal:");
    if (modal == "settings" && m_settingsCategory == "rehearsal" && value.startsWith(mixPrefix)) {
        const auto target = value.sliced(mixPrefix.size());
        const auto &player = m_music->player;
        const auto &settings = m_rehearsalSettings;
        if (target == "off") {
            emit rehearsalMixRequested(target);
        } else if (!settings.locked && player.preferredMode() != "shuffle") {
            if (target == "vocals" || target == "noDrums") {
                if (settings.termsAccepted) {
                    emit rehearsalMixRequested(target);
                } else {
                    m_pendingRehearsalMix = target;
                    openModal("rehearsal-terms");
                }
            } else if (player.continuousMix != "off") {
                if (target == "retry" && settings.failed && !settings.busy) {
                    emit rehearsalRetryRequested();
                } else if (target == "install" && settings.approvalRequired) {
                    emit rehearsalInstallRequested();
                }
            }
        }
        return true;
    }
#endif
#if RHINE_DSP
    if (modal == "tuning" && (value == "tuning:basic" || value == "tuning:advanced")) {
        if (m_tuningMode == value.sliced(7)) {
            return true;
        }
        m_tuningMode = value.sliced(7);
        m_host->setPreference("tuning-mode", m_tuningMode);
        settingsScroll = 0;
        m_settingsFocus = value;
        m_confirmTuningReset = false;
        m_host->invalidate();
        return true;
    }
    if (modal == "tuning" && m_tuningTab == "engine" && value == "settings:tuning-reset") {
        m_confirmTuningReset = true;
        m_host->invalidate();
        return true;
    }
    const bool confirm = std::exchange(m_confirmTuningReset, false);
    if (confirm && modal == "tuning" && m_tuningTab == "engine" && value == "settings:tuning-confirm") {
        ++m_irGeneration;
        m_irStatus.clear();
        for (auto key : {"dsp-ir", "dsp-profile", "dsp-last-eq"}) {
            m_host->setPreference(key, {});
        }
        for (const auto &d : SettingsSchema::descriptors()) {
            if (d.id.startsWith("dsp-")) {
                m_host->setPreference(d.id, d.defaultValue);
            }
        }
        m_host->invalidate();
        return true;
    }
    if (value == "settings:tuning-cancel" || value == "settings:autoeq-clear") {
        if (value == "settings:autoeq-clear") {
            m_host->setPreference("dsp-profile", {});
        }
        m_host->invalidate();
        return true;
    }
    if (value == "settings:ir-select") {
        emit impulseRequested();
        return true;
    }
    if (value == "settings:ir-clear") {
        ++m_irGeneration;
        m_irStatus.clear();
        m_host->setPreference("dsp-ir", {});
        m_host->setPreference("dsp-convolver", "off");
        m_host->invalidate();
        return true;
    }
    if (value == "settings:autoeq") {
        setSettingsSearch("AutoEQ ");
        return true;
    }
    if (value == "settings:restore-eq" && modal == "tuning" && m_tuningTab == "eq") {
        const auto last = m_host->preference("dsp-last-eq");
        if (m_host->preference("dsp-eq") == "off" && (last == "custom" || DspSettings::preset(last))) {
            m_host->setPreference("dsp-eq", last);
            m_host->invalidate();
        }
        return true;
    }
    if (modal == "tuning" && value == "settings:reset-dsp:" + m_tuningTab) {
        if (m_tuningTab == "eq") {
            m_host->setPreference("dsp-profile", {});
            m_host->setPreference("dsp-last-eq", {});
        }
        if (m_tuningTab == "fx") {
            ++m_irGeneration;
            m_irStatus.clear();
        }
        for (const auto &d : SettingsSchema::descriptors()) {
            if ((d.id.startsWith("dsp-") || d.id == "audio-exclusive") &&
                AcousticTuning::tabFor(d.id) == m_tuningTab) {
                m_host->setPreference(d.id, d.defaultValue);
            }
        }
        m_host->invalidate();
        return true;
    }
    const auto tabPrefix = QStringLiteral("settings:tuning:");
    if (value.startsWith(tabPrefix)) {
        const auto tab = value.sliced(tabPrefix.size());
        if (modal == "tuning" && AcousticTuning::validTab(tab)) {
            m_tuningTab = tab;
            m_settingsFocus = value;
            stopSettingsFlick();
            settingsScroll = 0.;
        }
        return true;
    }
#endif
    if (value == "settings:search") {
        rememberSettingsPage();
        m_settingsFocus = value;
        return true;
    }
    if (value == "settings:clear-search") {
        setSettingsSearch({});
        return true;
    }
    if (value == "settings:search-submit") {
        return categorizedSettingsAction("settings:found:0");
    }
    const auto togglePrefix = QStringLiteral("settings:toggle:");
    if (value.startsWith(togglePrefix) &&
        (compactSettingsOpen() || value.startsWith("settings:toggle:dsp-") ||
         value == "settings:toggle:audio-exclusive")) {
        const auto id = value.sliced(togglePrefix.size());
        const auto *descriptor = SettingsSchema::find(id);
        const auto context = settingsContext();
        if (descriptor && descriptor->storage == SettingsSchema::StorageType::OnOff &&
            SettingsSchema::visible(*descriptor, context) && SettingsSchema::enabled(*descriptor, context)) {
            m_settingsFocus = value;
            if (id == "dsp-limiter" && m_host->preference("dsp-protect") == "on") {
                applySettingValue("dsp-protect", "off");
                applySettingValue(id, "off");
            } else {
                applySettingValue(id, SettingsSchema::switchTarget(*descriptor, context));
            }
        }
        return true;
    }
    if (value == "settings:index") {
        rememberSettingsPage();
        m_settingsShowCategories = true;
        m_settingsSearch.clear();
        m_settingsMatches.clear();
        m_settingsFocus = "settings:category:" + m_settingsCategory;
        settingsScroll = 0.;
        expandedPreference.clear();
        return true;
    }
    if (value.startsWith("settings:category:")) {
        const auto id = value.mid(18);
        if (compactSettingsOpen() && id == "lyrics" && !lyricsSettingsAvailable(settingsContext())) {
            return true;
        }
        if (findCategory(id)) {
            rememberSettingsPage();
            m_settingsCategory = id;
            m_settingsShowCategories = false;
            m_settingsSearch.clear();
            m_settingsMatches.clear();
            m_settingsFocus = m_settingsFocusByCategory.value(id, value);
            settingsScroll = settingsOffsets().value(id);
            expandedPreference.clear();
            refreshSettingsLayout();
        }
        return true;
    }
    if (value.startsWith("settings:found:")) {
        bool valid = false;
        const int index = value.mid(15).toInt(&valid);
        if (valid && index >= 0 && index < m_settingsMatches.size()) {
            const auto match = m_settingsMatches.at(index);
#if RHINE_DSP
            if (match.settingId == "dsp-profile") {
                const auto i = match.action.toInt();
                const auto &entry = AutoEq::catalog().at(i);
                auto profile = entry.profile.isEmpty() ? m_autoEqDownloaded.value(i) : entry.profile;
                if (profile.isEmpty()) {
                    if (m_autoEqPending >= 0) {
                        return true;
                    }
                    m_autoEqPending = i;
                    auto *manager = new QNetworkAccessManager(this);
                    QNetworkRequest request(entry.url);
                    request.setTransferTimeout(15000);
                    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                                         QNetworkRequest::ManualRedirectPolicy);
                    auto *reply = manager->get(request);
                    connect(reply, &QNetworkReply::finished, this, [this, manager, reply, i] {
                        m_autoEqPending = -1;
                        const auto profile = reply->error() == QNetworkReply::NoError
                                                 ? AutoEq::parse(reply->read(65537))
                                                 : QJsonObject{};
                        m_autoEqFailed = profile.isEmpty() ? i : -1;
                        if (!profile.isEmpty()) {
                            m_autoEqDownloaded.insert(i, profile);
                        }
                        manager->deleteLater();
                        m_host->invalidate();
                    });
                    m_host->invalidate();
                    return true;
                }
                profile["name"] = entry.name;
                profile["source"] = entry.source;
                for (int hz : DspSettings::frequencies) {
                    m_host->setPreference(DspSettings::bandKey(hz), "0");
                }
                for (auto key : {"dsp-gain", "dsp-low", "dsp-mid", "dsp-high"}) {
                    m_host->setPreference(key, "0");
                }
                m_host->setPreference(
                    "dsp-profile", QString::fromUtf8(QJsonDocument(profile).toJson(QJsonDocument::Compact)));
                m_host->setPreference("dsp-eq", "custom");
            }
#endif
            if (modal == "tuning") {
                setSettingsSearch({});
            } else {
                categorizedSettingsAction("settings:category:" + match.category);
            }
            if (categorizedSettingsOpen()) {
#if RHINE_DSP
                if (match.category == "tuning") {
                    m_tuningTab = AcousticTuning::tabFor(match.settingId);
                }
#endif
                m_settingsTarget = match.settingId;
                m_settingsTargetRenderer = match.renderer;
                m_settingsTargetAction = match.action;
                m_settingsFocus = match.action;
            }
        }
        return true;
    }
    const auto found = std::find_if(hits.cbegin(), hits.cend(), [&](const auto &hit) {
        return hit.toObject().value("action").toString() == value;
    });
    if (found != hits.cend() && !value.startsWith("settings:scroll-") && value != "close-modal") {
        m_settingsFocus = settingsControlAction(value, true);
    }
    return false;
}

bool NativeHud::categorizedSettingsKey(const QString &value, bool command) {
    if (command) {
        return false;
    }
    if (value == "Tab" || value == "Backtab") {
        QStringList actions;
        if (showSettingsSearch()) {
            actions.append("settings:search");
        }
        const auto bounds = compactSettingsOpen()
                                ? QRectF(0., 0., m_settingsStageWidth, m_responsive.settingsViewport().bottom())
                                : modalBounds(m_settingsStageWidth);
        for (const auto &entry : hits) {
            const auto hit = entry.toObject();
            const auto route = settingsControlAction(hit.value("action").toString());
            if (hit["tuningTrack"].toBool() || route == "settings:dismiss-options") {
                continue;
            }
            if (bounds.contains(hit.value("x").toDouble(), hit.value("y").toDouble()) && !route.isEmpty() &&
                !actions.contains(route)) {
                actions.append(route);
            }
        }
        if (actions.isEmpty()) {
            return true;
        }
        const auto current = actions.indexOf(m_settingsFocus);
        const auto step = value == "Backtab" ? -1 : 1;
        const auto index = current < 0 ? (step > 0 ? 0 : actions.size() - 1)
                                       : (current + step + actions.size()) % actions.size();
        m_settingsFocus = actions.at(index);
        return true;
    }
    if (value == "Enter" && m_settingsFocus == "settings:search") {
        if (!m_settingsMatches.isEmpty()) {
            action("settings:found:0");
        }
        return true;
    }
    if (value == "Enter" && !m_settingsFocus.isEmpty()) {
        const auto focused = m_settingsFocus;
        if (std::any_of(hits.cbegin(), hits.cend(), [&](const auto &hit) {
                return hit.toObject().value("action").toString() == focused;
            })) {
            action(focused);
            return true;
        }
    }
    if (value == "Escape" && !m_settingsSearch.isEmpty()) {
        setSettingsSearch({});
        if (compactSettingsOpen()) {
            m_settingsFocus.clear();
        }
        return true;
    }
    if (value == "Escape" && compactSettingsOpen() && m_settingsFocus == "settings:search") {
        m_settingsFocus.clear();
        return true;
    }
    if (modal != "tuning" && value == "Escape" && !desktopSettingsWide() && !m_settingsShowCategories) {
        action("settings:index");
        return true;
    }
    if (modal == "tuning" && value == "Escape" && compactSettingsOpen()) {
        action("settings");
        return true;
    }
    return false;
}

void NativeHud::findSettingsMatches(const SettingsCard::Model &model, const QString &search) {
    m_settingsMatches.clear();
    if (search.isEmpty()) {
        return;
    }
#if RHINE_DSP
    if (modal == "tuning" && (search.startsWith("AutoEQ", Qt::CaseInsensitive) || m_tuningMode == "basic")) {
        const auto query =
            AutoEq::normalize(search.startsWith("AutoEQ", Qt::CaseInsensitive) ? search.mid(6) : search);
        const auto &all = AutoEq::catalog();
        for (int i = 0; i < all.size(); ++i) {
            const auto &entry = all.at(i);
            if (!entry.normalized.contains(query)) {
                continue;
            }
            const auto note = !entry.profile.isEmpty()         ? "本地 · 应用"
                              : m_autoEqPending == i           ? "下载中"
                              : m_autoEqFailed == i            ? "下载失败 · 重试"
                              : m_autoEqDownloaded.contains(i) ? "已下载 · 应用"
                                                               : "在线 · 下载";
            const bool exact = !query.isEmpty() && AutoEq::normalize(entry.name) == query;
            if (!exact && m_settingsMatches.size() >= 100) {
                continue;
            }
            m_settingsMatches.insert(
                exact ? 0 : m_settingsMatches.size(),
                {"tuning", entry.name, entry.source + " · " + note, "dsp-profile", {}, QString::number(i)});
            if (m_settingsMatches.size() > 100) {
                m_settingsMatches.removeLast();
            }
            if (query.isEmpty() && m_settingsMatches.size() == 100) {
                break;
            }
        }
        return;
    }
#endif
    const auto terms = search.split(' ', Qt::SkipEmptyParts);
    if (terms.isEmpty()) {
        return;
    }
    for (const auto &section : model.sections) {
        for (const auto &row : section.rows) {
            const auto &descriptor = *row.descriptor;
            const auto &title = row.title.isEmpty() ? descriptor.titleZh : row.title;
            const auto text = title + ' ' + descriptor.titleEn + ' ' +
                              descriptor.description + ' ' + descriptor.help;
            auto note = descriptor.description;
            if (!settingsMatch(text, terms)) {
                QStringList matchingOptions;
                for (const auto &choice : row.choices) {
                    if (settingsMatch(text + ' ' + choice.label, terms)) {
                        matchingOptions.append(choice.label);
                    }
                }
                if (matchingOptions.isEmpty()) {
                    continue;
                }
                note = QStringLiteral("选项 · ") + matchingOptions.join(QStringLiteral("、"));
            }
            m_settingsMatches.append({settingsCategory(descriptor.section, descriptor.id),
                                      title,
                                      note,
                                      descriptor.id,
                                      {},
                                      settingFocusAction(row, compactSettingsOpen())});
        }
        if (section.meta->customRenderer.isEmpty()) {
            continue;
        }
        const auto items = settingsCustomContent(section.meta->customRenderer, model.viewport.width());
        const auto matchCount = m_settingsMatches.size();
        for (const auto &item : items) {
            auto keywords = section.meta->titleZh + ' ' + section.meta->titleEn + ' ' + item.title;
            if (item.action == "plugins") {
                keywords += QStringLiteral(" 插件管理 插件市场");
            }
            if (!item.action.isEmpty() && settingsMatch(keywords, terms)) {
                m_settingsMatches.append({settingsCategory(section.meta->id),
                                          item.title,
                                          {},
                                          {},
                                          section.meta->customRenderer,
                                          item.action});
            }
        }
        const bool providerSection = section.meta->customRenderer == "provider-card";
        auto resultTitle = section.meta->titleZh;
        auto title = section.meta->titleZh + ' ' + section.meta->titleEn;
        if (providerSection) {
            resultTitle = findCategory("sources")->name;
            title += ' ' + resultTitle;
        }
        if (m_settingsMatches.size() == matchCount && settingsMatch(title, terms)) {
            m_settingsMatches.append({settingsCategory(section.meta->id),
                                      resultTitle,
                                      {},
                                      {},
                                      section.meta->customRenderer,
                                      {}});
        }
    }
}

void NativeHud::prepareCompactSettings() {
    ResponsiveHudLayout::SettingsPage page;
    const auto search = m_settingsSearch.simplified();
    page.searching = !search.isEmpty();
    page.showCategories = modal != "tuning" && m_settingsShowCategories && !page.searching;
    page.focus = m_settingsFocus;
    if (!page.showCategories) {
        page.model = categorizedSettingsModel();
    } else {
        page.model.scroll = settingsScroll;
    }
    if (page.searching) {
        findSettingsMatches(page.model, search);
        page.matches = m_settingsMatches;
    } else if (!page.showCategories) {
        const auto *category = findCategory(m_settingsCategory);
        if (modal == "tuning") {
            page.tuningTab = tuningPage();
        }
        page.title = modal == "tuning" ? QStringLiteral("声学调音") : category ? category->name : QString();
        page.target = std::exchange(m_settingsTarget, {});
        page.targetRenderer = std::exchange(m_settingsTargetRenderer, {});
        page.targetAction = std::exchange(m_settingsTargetAction, {});
        for (const auto &section : page.model.sections) {
            const auto &renderer = section.meta->customRenderer;
            if (!renderer.isEmpty()) {
                page.custom.insert(renderer, settingsCustomContent(renderer, page.model.viewport.width()));
            }
        }
    }
    if (page.searching || page.showCategories) {
        const bool showLyrics = lyricsSettingsAvailable(settingsContext());
        for (const auto &category : SettingsCategories) {
            if (!showLyrics && QLatin1String(category.id) == "lyrics") {
                continue;
            }
            page.categories.append({QString::fromLatin1(category.id), category.name,
                                    QString::fromLatin1(category.icon)});
        }
    }
    m_responsive.setSettings(std::move(page));
}

void NativeHud::desktopSettingsPanel(bool glass) {
    const auto bounds = modalBounds(m_settingsStageWidth);
    const auto viewport = desktopSettingsViewport();
    const auto accent = glassAccent({0.835, 0.639, 0.282, 1});
    const auto color = ink();
    const auto soft = fade(color, .065);
    const auto line = fade(color, .23);
    if (!glass) {
        fill(0, 0, m_settingsStageWidth, 1080,
             dark ? QJsonArray{.07, .09, .09, 1} : QJsonArray{.89, .88, .85, 1});
        fill(bounds.x(), bounds.y(), bounds.width(), bounds.height(),
             dark ? QJsonArray{.12, .14, .13, 1} : QJsonArray{.96, .95, .92, 1});
    }
    if (!glassDesign()) {
        fill(bounds.left(), bounds.top(), bounds.width(), 2, accent);
    }
    QScopedValueRollback<bool> controls(m_modalControls, true);
    const auto wide = desktopSettingsWide();
    if (wide) {
        m_settingsShowCategories = false;
    }
    const auto search = m_settingsSearch.simplified();
    const auto *category = findCategory(m_settingsCategory);
    const auto title = modal == "tuning" ? QStringLiteral("声学调音")
                       : !wide && !m_settingsShowCategories && search.isEmpty() && category
                           ? category->name
                           : QStringLiteral("设置");
    const double left = bounds.left() + 24.;
    limited(title, left, bounds.top() + 29., 32., bounds.width() - 172., "demibold");
    const bool categoryBack = modal != "tuning" && !wide && (!m_settingsShowCategories || !search.isEmpty());
    button(categoryBack ? QStringLiteral("← 分类") : QStringLiteral("← 返回"), bounds.right() - 122.,
           bounds.top() + 28., 98., 48.,
           modal == "tuning" && !search.isEmpty() ? "settings:clear-search"
           : categoryBack ? (search.isEmpty() ? "settings:index" : "settings:clear-search")
                          : "close-modal",
           16, "demibold");
    fill(left, viewport.top() - 10., bounds.width() - 48., 1., line);

    if (modal != "tuning" && (wide || (m_settingsShowCategories && search.isEmpty()))) {
        const auto width = wide ? SettingsSidebarWidth - 18. : viewport.width();
        double y = viewport.top();
        for (const auto &item : SettingsCategories) {
            // 所有分类走同一套画法，唯一区别是"是不是当前分类"。原来这里叠加了
            // m_settingsShowCategories 与搜索态两个条件，非当前分类根本画不到底色块，
            // 于是靠另一层画的焦点描边来区分，看起来就和「播放与音频」不一致（#124）。
            const bool active = item.id == m_settingsCategory;
            if (active) {
                fillSurface({left, y, width, 56}, fade(color, .16), HudUi::Shape::Selection);
                if (!glassDesign()) {
                    fill(left, y, 3, 56, accent);
                }
            }
            const auto route = "settings:category:" + QString::fromLatin1(item.id);
            hit(left, y, width, 56, route, item.name);
            limited(item.name, left + 17., y + 16., 18., width - 42, active ? "demibold" : "regular");
            text("›", left + width - 24., y + 15., 18., "regular", 0, fade(color, .56));
            y += 66.;
        }
    }

    auto model = categorizedSettingsModel();
    findSettingsMatches(model, search);
    std::optional<QRectF> settingsFocusControl;
    if (!search.isEmpty()) {
        const double height = m_settingsMatches.size() * SettingsResultHeight;
        settingsContentBottom = SettingsViewportTop + height;
        settingsScroll = HudScroll::clampOffset(settingsScroll, height, viewport.height());
        const auto first = hits.size();
        save();
        clip(viewport.left(), viewport.top(), viewport.width(), viewport.height());
        if (m_settingsMatches.isEmpty()) {
            text(QStringLiteral("没有符合的设置项"), viewport.left() + 14., viewport.top() + 18., 17.);
        }
        for (qsizetype i = 0; i < m_settingsMatches.size(); ++i) {
            const auto &match = m_settingsMatches.at(i);
            const double y = viewport.top() + i * SettingsResultHeight - settingsScroll;
            if (y >= viewport.bottom() || y + SettingsResultHeight <= viewport.top()) {
                continue;
            }
            const auto *group = findCategory(match.category);
            limited(match.title, viewport.left() + 14., y + 8., 18., viewport.width() - 28., "demibold");
            const auto detail = (group ? group->name : QString()) +
                                (match.note.isEmpty() ? QString() : QStringLiteral(" · ") + match.note);
            limited(detail, viewport.left() + 14., y + 36., 13., viewport.width() - 28., "regular");
            fill(viewport.left(), y + SettingsResultHeight - 1, viewport.width(), 1., line);
            hit(viewport.left(), y, viewport.width(), SettingsResultHeight,
                "settings:found:" + QString::number(i), match.title);
        }
        restore();
        HudScroll::clipHits(hits, int(first), viewport);
#if RHINE_DSP
    } else if (modal == "tuning") {
        ResponsiveHudCanvas canvas(*m_glyphs, 1., 1080., dark, glassDesign());
        const auto maximum = AcousticTuning::paint(canvas, model, viewport, tuningPage(), m_settingsFocus,
                                                   std::exchange(m_settingsTarget, {}));
        m_settingsTargetAction.clear();
        m_settingsTargetRenderer.clear();
        settingsScroll = model.scroll;
        settingsContentBottom = SettingsViewportTop + viewport.height() + maximum;
        canvas.finish();
        for (const auto &command : std::as_const(canvas.commands)) {
            commands.append(command);
        }
        for (const auto &entry : std::as_const(canvas.hits)) {
            hits.append(entry);
        }
#endif
    } else if (wide || !m_settingsShowCategories) {
        const auto layout = SettingsCard::layout(model);
        settingsContentBottom = SettingsViewportTop + layout.contentHeight;
        if (!m_settingsTarget.isEmpty() || !m_settingsTargetRenderer.isEmpty()) {
            for (const auto &section : layout.sections) {
                if (!m_settingsTargetRenderer.isEmpty() &&
                    section.section->meta->customRenderer == m_settingsTargetRenderer) {
                    settingsScroll = section.header.top() - viewport.top();
                    break;
                }
                for (const auto &row : section.rows) {
                    if (row.row->descriptor->id == m_settingsTarget) {
                        settingsScroll = row.bounds.top() - viewport.top() - 16.;
                        m_settingsFocus = settingFocusAction(*row.row);
                        break;
                    }
                }
            }
            m_settingsTarget.clear();
            m_settingsTargetRenderer.clear();
            m_settingsTargetAction.clear();
        }
        model.scroll = settingsScroll =
            HudScroll::clampOffset(SettingsCard::revealExpandedControl(layout, settingsScroll),
                                   layout.contentHeight, viewport.height());
        paintSettingsCards(model, layout);
        // 数值步进器的焦点动作落在“+”按钮上；直接按命中区画描边会只圈住右侧按钮，
        // 看起来像强调圈整体偏移。这里记录整块控件，焦点圈统一贴住滑块外框。
        for (const auto &section : layout.sections) {
            for (const auto &row : section.rows) {
                const auto &descriptor = *row.row->descriptor;
                const auto kind = descriptor.kind;
                if (kind != SettingsSchema::SettingKind::Stepper &&
                    kind != SettingsSchema::SettingKind::Slider) {
                    continue;
                }
                // 滑块的焦点可能落在轨道上的任意一档、减号或加号；它们共用
                // actionPrefix，只要前缀匹配就把强调圈画在整块控件上。
                const auto prefix = descriptor.binding.actionPrefix;
                if ((!prefix.isEmpty() && m_settingsFocus.startsWith(prefix)) ||
                    settingFocusAction(*row.row) == m_settingsFocus) {
                    // layout 里的控件坐标尚未扣滚动量；焦点圈必须与 paint 使用同一坐标系。
                    settingsFocusControl = row.control.translated(0., -model.scroll);
                    break;
                }
            }
            if (settingsFocusControl) {
                break;
            }
        }
    } else {
        settingsContentBottom = SettingsViewportTop;
        settingsScroll = 0.;
    }
}

QStringList NativeHud::providerPlaylistEditors() const {
    QStringList names;
    const auto &registry = ProviderRegistry::instance();
    for (const auto &id : registry.ids()) {
        if (id == "local" || id == "siren") {
            continue;
        }
        const auto methods =
            registry.descriptor(id)["capabilities"].toObject()["playlistManagement"].toObject();
        for (auto it = methods.begin(); it != methods.end(); ++it) {
            if (it.value().toBool()) {
                names.append(registry.name(id));
                break;
            }
        }
    }
    return names;
}

double NativeHud::paintProviderCards(double x, double y, double width) {
    const double scale = std::max(1., textScale());
    const double gap = ProviderCardGap * scale;
    const double height = ProviderCardHeight * scale;
    const auto ids = availableProviderIds();
    const auto &registry = ProviderRegistry::instance();
    const int cardCount = int(ids.size()) + int(PlatformFeatures::ExternalPlugins);
    const int columns = providerColumns(cardCount, width / scale);
    const auto top = [=](int index) { return y + (index / columns) * (height + gap); };
    const auto cardWidth = (width - gap * (columns - 1)) / columns;
    for (int index = 0; index < ids.size(); ++index) {
        const auto &id = ids.at(index);
        const auto name = registry.name(id);
        const auto left = x + (index % columns) * (cardWidth + gap);
        const auto cardTop = top(index);
        const auto detail = registry.detail(id);
        const bool selected = m_music->provider == id;
        auto note = m_host->hasCredential(id) ? QStringLiteral("本机已保存登录")
                                                        : QStringLiteral("未登录 / 可选择后扫码");
        if (m_music->isAppleMusic()) {
            note = m_host->authenticated() ? QStringLiteral("已获系统授权") : QStringLiteral("需要系统授权");
        } else if (id == "local") {
            note = QStringLiteral("独立本地库 / 无需登录");
        } else if (id == "siren") {
            note = QStringLiteral("官网曲库 / 无需登录");
        }
        const auto label = registry.label(id);
        if (m_contentSink) {
            const auto status = selected && !m_music->uid.isEmpty() && id != "siren" && id != "local"
                                    ? QStringLiteral("已登录")
                                    : note;
            m_contentSink->items.append({.title = name,
                                         .action = "provider:" + id,
                                         .card = ResponsiveHudContent::Card{label, detail, status, selected}});
            continue;
        }
        const auto glass = glassDesign();
        const auto accent =
            glassAccent(dark ? QJsonArray{0.7, 0.75, 0.53, 1} : QJsonArray{0.44, 0.49, 0.36, 1});
        if (glass) {
            const auto radius = HudUi::Glass.radius(HudUi::Shape::Group, {left, cardTop, cardWidth, height});
            auto cardFill = selected ? accent : ink();
            cardFill[3] = selected ? 0.22 : 0.075;
            op({"fill-path", HudUi::roundedRectPath({left, cardTop, cardWidth, height}, radius), cardFill});
            auto border = selected ? accent : ink();
            border[3] = selected ? 0.85 : 0.14;
            op({"path", HudUi::roundedRectPath({left, cardTop, cardWidth, height}, radius),
                selected ? 1.5 : 1., border});
        } else {
            const auto tint = dark ? QJsonArray{0.55, 0.59, 0.46, selected ? 0.3 : 0.12}
                                   : QJsonArray{0.44, 0.49, 0.36, selected ? 0.23 : 0.09};
            fillSurface({left, cardTop, cardWidth, height}, tint, HudUi::Shape::Group);
        }
        hit(left, cardTop, cardWidth, height, "provider:" + id, name);
        if (selected && !glass) {
            fill(left, cardTop, 3, height, accent);
        }
        if (glass && selected) {
            const QString badge = QStringLiteral("✓ 当前平台");
            const double badgeWidth = m_glyphs->width(badge, 10, "demibold") + 18.;
            const QRectF badgeRect(left + cardWidth - badgeWidth - 12., cardTop + 10. * scale, badgeWidth,
                                   22. * scale);
            fillCapsule(badgeRect, accent);
            controlLabel(badgeRect, badge, 10, "demibold", HudUi::Glass.palette(dark).surface);
            limited(label, left + 16, cardTop + 12 * scale, 10, cardWidth - badgeWidth - 36, "demibold");
        } else {
            limited(label + (selected ? " / ACTIVE" : ""), left + 16, cardTop + 10 * scale, 10,
                    cardWidth - 32);
        }
        limited(name, left + 16, cardTop + 29 * scale, 22, cardWidth - 32, "demibold");
        const auto lines = m_glyphs->wrap(detail, cardWidth - 32, 14);
        for (int row = 0; row < std::min(3, int(lines.size())); ++row) {
            limited(lines.at(row), left + 16, cardTop + (75 + row * 21) * scale, 14, cardWidth - 32);
        }
        limited(note, left + 16, cardTop + 150 * scale, 12, cardWidth - 32);
    }
    if (!PlatformFeatures::ExternalPlugins) {
        return top(cardCount - 1) + height;
    }
    const int pluginIndex = cardCount - 1;
    const auto cardTop = top(pluginIndex);
    if (m_contentSink) {
        m_contentSink->items.append({.title = "第三方平台插件",
                                     .action = "plugins",
                                     .card = ResponsiveHudContent::Card{
                                         .detail = "插件市场 / 安装与管理", .fullWidth = true}});
    } else {
        const auto left = x + (pluginIndex % columns) * (cardWidth + gap);
        if (glassDesign()) {
            const auto radius = HudUi::Glass.radius(HudUi::Shape::Group, {left, cardTop, cardWidth, height});
            op({"fill-path", HudUi::roundedRectPath({left, cardTop, cardWidth, height}, radius),
                fade(ink(), 0.075)});
            op({"path", HudUi::roundedRectPath({left, cardTop, cardWidth, height}, radius), 1.,
                fade(ink(), 0.14)});
        } else {
            const auto tint = dark ? QJsonArray{0.55, 0.59, 0.46, 0.12} : QJsonArray{0.44, 0.49, 0.36, 0.09};
            fillSurface({left, cardTop, cardWidth, height}, tint, HudUi::Shape::Group);
        }
        hit(left, cardTop, cardWidth, height, "plugins", "第三方平台插件");
        limited("THIRD-PARTY / PLUGINS", left + 16, cardTop + 10 * scale, 10, cardWidth - 32);
        centeredText("+", left + cardWidth / 2, cardTop + 84 * scale, 54, "light", true);
        limited("第三方平台插件", left + 16, cardTop + 118 * scale, 22, cardWidth - 32, "demibold");
        limited("插件市场 / 安装与启用", left + 16, cardTop + 154 * scale, 12, cardWidth - 32);
    }
    return cardTop + height;
}

void NativeHud::paintSettingsCustomSection(const QString &renderer, const QRectF &body, double scroll) {
    Q_UNUSED(scroll);
    const auto baseInk = ink();
    const auto vertical = [textScale = textScale()](double value) { return value * textScale; };
    const auto muted = fade(baseInk, 0.55);
    const auto line = fade(baseInk, 0.25);
    const auto soft = dark ? QJsonArray{1, 1, 1, 0.05} : QJsonArray{0, 0, 0, 0.04};
    const bool compactContent = m_contentSink && compactSettingsOpen();

    auto stroke = [this](const QRectF &rect, QJsonArray color) {
        if (glassDesign()) {
            op({"path", HudUi::roundedRectPath(rect, rect.height() / 2), 1., color});
            return;
        }
        fill(rect.left(), rect.top(), rect.width(), 1, color);
        fill(rect.left(), rect.bottom() - 1, rect.width(), 1, color);
        fill(rect.left(), rect.top(), 1, rect.height(), color);
        fill(rect.right() - 1, rect.top(), 1, rect.height(), color);
    };
    auto actionBlock = [this, &stroke, &soft, &line, &baseInk, &muted, compactContent,
                        &vertical](const QRectF &rect, const QString &label, const QString &action,
                                   const QString &hitLabel, bool centeredLabel = false, bool enabled = true) {
        if (m_contentSink) {
            const auto title = compactContent && label.startsWith(hitLabel) ? label : hitLabel + " / " + label;
            m_contentSink->action(title, enabled ? action : QString());
            return;
        }
        fillCapsule(rect, soft);
        stroke(rect, line);
        const auto shown = fit(label, 14, rect.width() - 26, "regular");
        if (centeredLabel) {
            centeredText(shown, rect.center().x(), rect.center().y(), 14, "regular", true);
        } else {
            text(shown, rect.left() + 12, rect.top() + vertical(15), 14, "regular", 0,
                 enabled ? baseInk : muted);
        }
        if (enabled) {
            hit(rect.left(), rect.top(), rect.width(), rect.height(), action, hitLabel);
        }
    };

#if RHINE_REHEARSAL
    if (renderer == "rehearsal") {
        const auto &player = m_music->player;
        const auto &settings = m_rehearsalSettings;
        const bool shuffle = player.preferredMode() == "shuffle";
        const bool active = player.continuousMix != "off";
        const double width = (body.width() - 16.) / 3.;
        const auto choice = [&](int column, const QString &label, const QString &mix) {
            const auto action = "settings:rehearsal:" + mix;
            const bool selected = player.continuousMix == mix;
            const bool enabled = mix == "off" || (!shuffle && !settings.locked);
            const double x = body.left() + column * (width + 8.);
            const double y = body.top() + vertical(12.);
            if (m_contentSink) {
                m_contentSink->action(selected ? label + QStringLiteral(" · 当前") : label,
                                      enabled ? action : QString());
            } else if (enabled) {
                pluginButton(label, x, y, width, vertical(48.), action, 16., selected);
            } else {
                stroke({x, y, width, vertical(48.)}, line);
                text(label, x + 8., y + vertical(12.), 16., "demibold", 0, muted);
            }
        };
        choice(0, QStringLiteral("原声"), "off");
        choice(1, QStringLiteral("清唱（含和声）"), "vocals");
        choice(2, QStringLiteral("去鼓点"), "noDrums");

        QString note;
        if (shuffle) {
            note = QStringLiteral("退出随机播放后，可开启清唱或去鼓点。");
        } else if (settings.locked) {
            note = QStringLiteral("单曲处理完成后可在音乐工作室切换播放模式。");
        } else if (active && settings.approvalRequired) {
            note = QStringLiteral("首次分轨需下载分析组件和基础模型，约 375 MiB。音频在本机处理。");
        } else {
            note = QStringLiteral("清唱和去鼓点会自动预处理下一首。切回原声可停止自动分轨。");
        }
        text(fit(note, 15, body.width(), "regular"), body.left(), body.top() + vertical(78.), 15.,
             "regular", 0, muted);
        if (active) {
            const auto &download = settings.download;
            const auto total = download.value("total").toDouble();
            const auto fraction =
                total > 0 ? std::clamp(download.value("received").toDouble() / total, 0., 1.) : 0.;
            QString percent;
            if (total > 0) {
                percent = QString::number(int(fraction * 100)) + "%  ";
            } else if (settings.busy && !settings.approvalRequired && download.isEmpty()) {
                percent = QString::number(settings.percent) + "%  ";
            }
            limited(percent + settings.status, body.left(), body.top() + vertical(114.), 16., body.width(),
                    "demibold");
            if (!download.isEmpty()) {
                if (total > 0 && !m_contentSink) {
                    const auto accent = glassAccent({0.835, 0.639, 0.282, 1});
                    fill(body.left(), body.top() + vertical(148.), body.width(), vertical(4.), line);
                    fill(body.left(), body.top() + vertical(148.), body.width() * fraction, vertical(4.),
                         accent);
                }
                limited(download.value("speed").toString() + "    " + download.value("eta").toString(),
                        body.left(), body.top() + vertical(164.), 15., body.width(), "regular");
            } else if (settings.approvalRequired) {
                button(QStringLiteral("安装分析组件"), body.left(), body.top() + vertical(152.), 180.,
                       vertical(44.), "settings:rehearsal:install", 15);
            } else if (settings.failed && !settings.busy) {
                button(QStringLiteral("重试"), body.left(), body.top() + vertical(152.), 112.,
                       vertical(44.), "settings:rehearsal:retry", 15);
            }
        }
        return;
    }
#endif

    if (renderer == "output-status") {
        const auto diagnostics = m_host->playbackSnapshot();
        const auto device = QMediaDevices::defaultAudioOutput();
        const auto deviceText = device.isNull() ? QStringLiteral("无可用的系统输出设备")
                                                : QStringLiteral("系统默认 · %1").arg(device.description());
        limited(deviceText, body.left() + 8, body.top() + vertical(9.), 17, body.width() - 16., "demibold");
        QStringList format;
        switch (diagnostics.value("outputShareMode").toInt()) {
        case 1:
            format.append(QStringLiteral("共享模式"));
            break;
        case 2:
            format.append(QStringLiteral("独占模式"));
            break;
        default:
            if (diagnostics.value("outputClientFormatStatus").toInt() == 1 &&
                diagnostics.value("outputBackend").toInt() == 1) {
                format.append(QStringLiteral("系统音频输出"));
            }
            break;
        }
        const int actualRate = diagnostics.value("outputSampleRateHz").toInt();
        const int routeRate = diagnostics.value("routeSampleRateHz").toInt();
        if (actualRate > 0) {
            format.append(QStringLiteral("%1 Hz").arg(actualRate));
        } else if (routeRate > 0) {
            format.append(QStringLiteral("设备路由 %1 Hz").arg(routeRate));
        }
        if (!format.isEmpty()) {
            limited(format.join(QStringLiteral(" · ")), body.left() + 8, body.top() + vertical(45.), 14,
                    body.width() - 16., "regular");
        }
        return;
    }

    if (renderer == "provider-card") {
        if (!PlatformFeatures::ExternalPlugins && availableProviderIds().isEmpty()) {
            const auto notice = QStringLiteral("当前版本暂无可用音源");
            if (m_contentSink) {
                m_contentSink->items.append({.title = notice});
            } else {
                text(notice, body.left(), body.top() + vertical(12), SettingTitleSize, "demibold");
            }
            return;
        }
        const auto cardsBottom = paintProviderCards(body.left(), body.top() + vertical(4.), body.width());
        rule(body.left(), cardsBottom + vertical(20.), body.width(), .2);
        const auto warning = m_music->isAppleMusic()
            ? QStringLiteral("可在设置 → App → 音乐 → 音频质量中调整，音乐不会下载至应用缓存。")
            : QStringLiteral("切换平台会停止当前播放，各平台账号与个人音乐独立保存。");
        text(fit(warning, 15, body.width(), "regular"),
             body.left(), cardsBottom + vertical(34.), 15);
        const auto editors = providerPlaylistEditors();
        const auto editing = m_music->isAppleMusic() ? QStringLiteral("仅本应用创建的歌单支持改名和移除歌曲。")
                             : editors.isEmpty() ? QStringLiteral("平台能力由插件声明。")
                                               : QStringLiteral("支持歌单编辑：") + editors.join("、");
        text(fit(editing, 15, body.width(), "regular"),
             body.left(), cardsBottom + vertical(60.), 15);

        QString accountLabel;
        QString accountAction;
        if (m_music->isAppleMusic()) {
            const bool connected = !m_music->uid.isEmpty();
            accountLabel = connected ? QStringLiteral("断开 Apple Music") : QStringLiteral("连接 Apple Music");
            accountAction = connected ? "music:logout" : "music:login";
        } else if (m_music->isLocal()) {
            accountLabel = QStringLiteral("文件夹管理 / 导入与索引");
            accountAction = "discover";
        } else if (m_music->isSiren()) {
            // 塞壬唱片使用官网曲库，没有账号登录入口。
            accountLabel = ProviderRegistry::instance().name("siren");
        } else if (m_music->uid.isEmpty()) {
            accountLabel = QStringLiteral("登录 / ") + m_music->providerName();
            accountAction = "music:login";
        } else {
            accountLabel = QStringLiteral("退出登录 / ") + m_music->nickname;
            accountAction = "music:logout";
        }
        const auto account = QRectF(body.left(), cardsBottom + vertical(92.),
                                    std::min(body.width(), 320.), vertical(46.));
        if (accountAction.isEmpty()) {
            text(accountLabel, account.left() + 2,
                 account.top() + vertical(15), 15, "regular", 0, baseInk);
        } else if (m_contentSink) {
            m_contentSink->action(accountLabel, accountAction);
        } else {
            actionBlock(account, accountLabel, accountAction, accountLabel);
        }
#if defined(RHINE_MUSICKIT) && !defined(USE_MUSICKIT_MOCK)
        if (m_music->isAppleMusic()) {
            const bool settings = m_music->uid.isEmpty() && m_music->loginPhase == "failed";
            const bool offer = m_music->canOfferAppleSubscription();
            if (settings || offer) {
                const auto label = settings ? QStringLiteral("打开系统设置") : QStringLiteral("查看订阅方案");
                const auto route = settings ? QStringLiteral("music:apple-settings") : QStringLiteral("music:apple-offer");
                if (m_contentSink) {
                    m_contentSink->action(label, route);
                } else {
                    actionBlock({body.left(), cardsBottom + vertical(154.), account.width(), vertical(46.)},
                                label, route, label);
                }
            }
#if !defined(USE_MUSICKIT_LOCAL)
            if (!m_music->uid.isEmpty()) {
                const auto importLabel = QStringLiteral("导入外部歌单");
                const auto importRoute = QStringLiteral("music:apple-import-netease");
                if (m_contentSink) {
                    m_contentSink->action(importLabel, importRoute);
                } else {
                    const double importX = (settings || offer) ? body.left() + account.width() + 16. : body.left();
                    actionBlock({importX, cardsBottom + vertical(154.), account.width(), vertical(46.)},
                                importLabel, importRoute, importLabel);
                }
            }
#endif
        }
#endif
        const auto &registry = ProviderRegistry::instance();
        static const QHash<QString, QString> vipKeys{
            {"free", "vipFree"}, {"green", "vipGreen"}, {"super", "vipSuper"}, {"unknown", "vipUnknown"}};
        const auto vipLabel = m_music->isAppleMusic()
            ? registry.text(m_music->provider, m_music->vipLevel)
            : registry.text(m_music->provider, vipKeys.value(m_music->vipLevel));
        const auto accountNote = m_music->isAppleMusic() && m_music->loginPhase == "failed"
            ? m_music->loginStatus : registry.text(m_music->provider, "accountNote");
        const auto note =
            m_music->isSiren()
                ? (accountNote.isEmpty() ? registry.text("siren", "loginHint") : accountNote)
                : (!m_music->uid.isEmpty() && !vipLabel.isEmpty()
                       ? vipLabel
                       : (accountNote.isEmpty() ? QStringLiteral("各平台账号独立保存") : accountNote));
        if (m_contentSink) {
            if (note != QStringLiteral("各平台账号独立保存")) {
                m_contentSink->text(note);
            }
            const auto settings = registry.pluginSettings(m_music->provider);
            const auto hidden = m_music->hiddenPlaylists();
            if (!settings.isEmpty()) {
                m_contentSink->items.append({.title = QStringLiteral("插件设置"), .heading = true});
                for (const auto &entry : settings) {
                    const auto definition = entry.toObject();
                    const auto id = definition.value("id").toString();
                    const auto type = definition.value("type").toString();
                    const auto label = definition.value("label").toString(id);
                    const auto saved = m_host->preference(
                        PluginSettings::preferenceKey(m_music->provider, id));
                    const auto current = PluginSettings::effectiveValue(definition, saved);
                    if (type == "boolean") {
                        const bool on = current == QLatin1String("true");
                        m_contentSink->action(
                            label + (on ? QStringLiteral("：开启") : QStringLiteral("：关闭")),
                            pluginSettingAction(m_music->provider, id,
                                                on ? QStringLiteral("false") : QStringLiteral("true")));
                    } else {
                        m_contentSink->text(label + QStringLiteral("：") +
                                            pluginOptionLabel(definition, current));
                        for (const auto &option : definition.value("options").toArray()) {
                            const auto value = option.toObject().value("value").toString();
                            const auto optionLabel = option.toObject().value("label").toString(value);
                            m_contentSink->action(
                                (value == current ? QStringLiteral("✓ ") : QString()) + optionLabel,
                                pluginSettingAction(m_music->provider, id, value));
                        }
                    }
                    if (!definition.value("description").toString().isEmpty()) {
                        m_contentSink->text(definition.value("description").toString());
                    }
                }
            }
            m_contentSink->items.append({.title = QStringLiteral("管理已隐藏歌单"), .heading = true});
            if (hidden.isEmpty()) {
                m_contentSink->text(QStringLiteral("暂无已隐藏歌单"));
            } else {
                for (const auto &entry : hidden) {
                    const auto record = entry.toObject();
                    const auto id = record.value("id").toString();
                    const auto title = record.value("title").toString(id);
                    m_contentSink->action(
                        QStringLiteral("恢复：") + title,
                        QStringLiteral("music:restore-hidden-playlist:") +
                            QString::fromLatin1(QUrl::toPercentEncoding(id)));
                }
            }
            return;
        }
        if (body.right() - account.right() > 20.) {
            text(fit(note, 15, body.right() - account.right() - 20., "regular"), account.right() + 16.,
                 account.top() + vertical(14.), 15, "regular", 0, muted);
        }
        const auto provider = m_music->provider;
        const auto settings = registry.pluginSettings(provider);
        const auto hidden = m_music->hiddenPlaylists();
        double settingsY = cardsBottom + vertical(154.);
#ifdef RHINE_MUSICKIT
        if (m_music->loginPhase == "failed" || m_music->canOfferAppleSubscription()
#if !defined(USE_MUSICKIT_MOCK) && !defined(USE_MUSICKIT_LOCAL)
            || (m_music->isAppleMusic() && !m_music->uid.isEmpty())
#endif
        ) {
            settingsY += vertical(58.);
        }
#endif
        if (!settings.isEmpty()) {
            text(QStringLiteral("插件设置"), body.left(), settingsY, 15, "demibold");
            settingsY += vertical(30.);
            for (const auto &entry : settings) {
                const auto definition = entry.toObject();
                const auto id = definition.value("id").toString();
                const auto type = definition.value("type").toString();
                const auto label = definition.value("label").toString(id);
                const auto saved = m_host->preference(PluginSettings::preferenceKey(provider, id));
                const auto current = PluginSettings::effectiveValue(definition, saved);
                const auto rowTop = settingsY;
                if (type == "boolean") {
                    text(fit(label, 14, body.width() - 190., "demibold"), body.left(), rowTop, 14,
                         "demibold");
                    const bool on = current == QLatin1String("true");
                    actionBlock(QRectF(body.right() - 180., rowTop - vertical(8.), 180., vertical(36.)),
                                on ? QStringLiteral("开启 / 点击关闭") : QStringLiteral("关闭 / 点击开启"),
                                pluginSettingAction(provider, id,
                                                    on ? QStringLiteral("false") : QStringLiteral("true")),
                                label);
                    settingsY = rowTop + vertical(50.);
                } else {
                    text(fit(label + QStringLiteral("：") + pluginOptionLabel(definition, current), 14,
                             body.width(), "demibold"),
                         body.left(), rowTop, 14, "demibold");
                    const auto options = definition.value("options").toArray();
                    const int count = std::max(1, int(options.size()));
                    const double gap = 8.;
                    const double optionWidth = std::max(56., (body.width() - gap * (count - 1)) / count);
                    double optionX = body.left();
                    for (const auto &option : options) {
                        const auto value = option.toObject().value("value").toString();
                        const auto optionLabel = option.toObject().value("label").toString(value);
                        actionBlock(QRectF(optionX, rowTop + vertical(22.), optionWidth, vertical(36.)),
                                    (value == current ? QStringLiteral("✓ ") : QString()) + optionLabel,
                                    pluginSettingAction(provider, id, value),
                                    label + QStringLiteral("：") + optionLabel);
                        optionX += optionWidth + gap;
                    }
                    settingsY = rowTop + vertical(78.);
                }
                const auto description = definition.value("description").toString();
                if (!description.isEmpty()) {
                    text(fit(description, 13, body.width(), "regular"), body.left(), settingsY, 13, "regular",
                         0, muted);
                    settingsY += vertical(22.);
                }
            }
        }
        text(QStringLiteral("管理已隐藏歌单"), body.left(), settingsY, 15, "demibold");
        settingsY += vertical(30.);
        if (hidden.isEmpty()) {
            text(QStringLiteral("暂无已隐藏歌单"), body.left(), settingsY, 14, "regular", 0, muted);
        } else {
            for (const auto &entry : hidden) {
                const auto record = entry.toObject();
                const auto id = record.value("id").toString();
                const auto title = record.value("title").toString(id);
                text(fit(title, 14, body.width() - 120., "regular"), body.left(), settingsY, 14, "regular",
                     0, baseInk);
                actionBlock(QRectF(body.right() - 100., settingsY - vertical(8.), 100., vertical(36.)),
                            QStringLiteral("恢复"),
                            QStringLiteral("music:restore-hidden-playlist:") +
                                QString::fromLatin1(QUrl::toPercentEncoding(id)),
                            QStringLiteral("恢复 ") + title);
                settingsY += vertical(44.);
            }
        }
        return;
    }

    const auto sectionRow = [this, &body, &muted, &baseInk, &line, &actionBlock, compactContent,
                             &vertical](double top, const QString &en, const QString &zh,
                                        const QString &label, const QString &action, const QString &hitLabel,
                                        const QString &note, bool enabled = true) {
        const auto control = QRectF(body.right() - 300, body.top() + vertical(top + 8), 300, vertical(48));
        if (!compactContent) {
            text(en, body.left(), body.top() + vertical(top + 10), 11, "regular", 0.08, muted);
            text(zh, body.left(), body.top() + vertical(top + 25), SettingTitleSize, "demibold", -0.01,
                 enabled ? baseInk : muted);
        }
        actionBlock(control, label, action, hitLabel, false, enabled);
        if (!note.isEmpty()) {
            text(note, body.left(), body.top() + vertical(top + 78), SettingNoteSize, "regular", 0, muted);
        }
        fill(body.left(), body.top() + vertical(top + 100), body.width(), 1, line);
    };

    if (renderer == "experimental") {
        sectionRow(4, "DISC ROTATION", QStringLiteral("唱片旋转"),
                   discRotation ? QStringLiteral("开启 / 点击关闭") : QStringLiteral("关闭 / 点击了解风险"),
                   "disc-rotation", QStringLiteral("唱片旋转"),
                   QStringLiteral("默认关闭；开启会增加持续渲染、耗电和发热。"));
        return;
    }

    if (renderer == "performance") {
        sectionRow(4, "PERFORMANCE", QStringLiteral("性能面板"), QStringLiteral("显示 / 隐藏 · F10"),
                   "performance:toggle", QStringLiteral("性能面板"),
                   QStringLiteral("在性能面板内手动收集、导出诊断文件。"));
        // main 新增：调试模式（原生崩溃诊断），仅桌面平台编译。
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
        const auto *debugSetting = SettingsSchema::find("debug-mode");
        const bool debugModeEnabled =
            debugSetting && SettingsSchema::enabled(*debugSetting, settingsContext());
        const bool debugMode = debugModeEnabled && m_host->preference("debug-mode") == "on";
        QString debugLabel;
        if (!debugModeEnabled) {
            debugLabel = QStringLiteral("关闭 · 遥测开启");
        } else if (debugMode) {
            debugLabel = QStringLiteral("开启 / 点击关闭");
        } else {
            debugLabel = QStringLiteral("关闭 / 点击开启");
        }
        QString debugNote = QStringLiteral("遥测开启时强制关闭本地调试。");
        if (debugModeEnabled) {
#if RHINE_SENTRY
            debugNote = QStringLiteral("仅保存本地诊断；从 Sentry 切换到本地调试需重启。");
#else
            debugNote = QStringLiteral("仅用于排查闪退与卡死；关闭后清空诊断数据，完全停止采集需重启。");
#endif
        }
        sectionRow(112, "DEBUG MODE", QStringLiteral("调试模式（原生崩溃诊断）"), debugLabel,
                   debugModeEnabled ? QStringLiteral("debug-mode") : QString(), QStringLiteral("调试模式"),
                   debugNote, debugModeEnabled);
#endif
#if RHINE_SENTRY
        const auto consent = m_host->preference(QLatin1String(RhineSentry::ConsentKey));
        const bool configured = RhineSentry::configured();
        const bool sentryDisabled = consent == QLatin1String(RhineSentry::DisabledPreference);
        auto status = QStringLiteral("未配置服务");
        if (configured) {
            if (sentryDisabled) {
                status = QStringLiteral("关闭 / 点击开启");
            } else if (!RhineSentry::preferenceEnabled(consent)) {
                status = QStringLiteral("端点已变更 / 运行诊断");
            } else {
                status = QStringLiteral("开启 / 点击关闭");
                if (!RhineSentry::active()) {
                    status = QStringLiteral("已开启 / 等待重启");
                }
            }
        }
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
        const int sentryTop = 220;
#else
        const int sentryTop = 112;
#endif
        sectionRow(sentryTop, "SENTRY", QStringLiteral("发送使用与诊断数据"), status,
                   configured ? QString::fromLatin1(RhineSentry::ConsentKey) : QString(),
                   QStringLiteral("Sentry 遥测"),
                   QStringLiteral("默认开启，可随时关闭。发送崩溃栈、启动耗时和白名单操作。"));
        auto diagnosticLabel = QStringLiteral("测试连接并激活端点");
        auto diagnosticNote = QStringLiteral("发送最小诊断事件；随后重新绑定当前 DSN，"
                                             "并在可能时立即恢复采集。");
        if (!configured) {
            diagnosticLabel = QStringLiteral("未配置端点");
            diagnosticNote = QStringLiteral("当前构建未配置有效的遥测服务地址。");
        } else if (sentryDisabled) {
            diagnosticLabel = QStringLiteral("请先开启遥测");
            diagnosticNote = QStringLiteral("遥测关闭时不会发送诊断事件。");
        } else if (sentryDiagnosticBusy) {
            diagnosticLabel = QStringLiteral("正在诊断…");
        } else if (!sentryDiagnosticMessage.isEmpty()) {
            diagnosticNote = sentryDiagnosticMessage;
        }
        sectionRow(sentryTop + 108, "TELEMETRY DIAGNOSTICS", QStringLiteral("遥测诊断"), diagnosticLabel,
                   QStringLiteral("sentry:diagnose"), QStringLiteral("遥测诊断"), diagnosticNote);
#endif
        return;
    }

    if (renderer == "storage") {
        // 三行共用同一組偏移：標題/說明/分隔線都相對控件頂端定位，避免各行節奏漂移。
        const auto storageRow = [&](double top, const QString &en, const QString &zh, const QString &label,
                                    const QString &action, const QString &hitLabel, const QString &note) {
            const auto control = QRectF(body.right() - 300, body.top() + vertical(top), 300, vertical(48));
            if (!compactContent) {
                if (!en.isEmpty()) {
                    text(en, body.left(), body.top() + vertical(top + 2), 11, "regular", 0.08, muted);
                }
                text(zh, body.left(), body.top() + vertical(top + 17), SettingTitleSize, "demibold", -0.01,
                     baseInk);
            }
            actionBlock(control, label, action, hitLabel);
            if (!note.isEmpty()) {
                text(note, body.left(), body.top() + vertical(top + 64), SettingNoteSize, "regular", 0, muted);
            }
            fill(body.left(), body.top() + vertical(top + 92), body.width(), 1, line);
        };
#ifdef RHINE_PRIVACY_URL
        storageRow(8, "PRIVACY", QStringLiteral("隐私政策"), QStringLiteral("查看隐私政策 ↗"),
                   "privacy:open", QStringLiteral("隐私政策"), {});
#else
        storageRow(8, "LOCAL AUDIO CACHE", QStringLiteral("本地缓存"), QStringLiteral("管理本地缓存 ↗"),
                   "audio-cache:open", QStringLiteral("本地缓存"),
                   audioCacheUsage.isEmpty() ? QStringLiteral("远程音频边下边播自动缓存到本地") : audioCacheUsage);
#endif
        storageRow(110, "STORAGE", QStringLiteral("结构化与图片缓存"), QStringLiteral("清除缓存"), "cache:clear",
                   QStringLiteral("清除缓存"), cacheMessage.isEmpty() ? storageUsage : cacheMessage);
#ifdef RHINE_MUSICKIT
        if (m_contentSink) {
            m_contentSink->text(QStringLiteral("歌词、曲目信息与歌单详情会暂存在本机，方便再次打开。"));
        }
        text(m_host->appleResponses.summary(), body.left(), body.top() + vertical(276), 14, "regular", 0, muted);
#endif
        storageRow(212, {}, QStringLiteral("搜索与播放历史"), QStringLiteral("清除历史"), "history:clear",
                   QStringLiteral("清除历史"), {});
        return;
    }

#if RHINE_UPDATER
    if (renderer == "update") {
        const auto buildLabel = RHINE_RELEASE_BUILD ? QString() : QStringLiteral(" · 开发版");
        text(QStringLiteral("当前版本 / ") + AppIdentity::currentVersion() + buildLabel, body.left(),
             body.top() + vertical(4), 18, "demibold", 0, baseInk);
        if (!RHINE_RELEASE_BUILD) {
            text(AppIdentity::commitTitle(), body.left(), body.top() + vertical(32), 12, "regular", 0, muted);
        }
        const auto autoUpdate = QRectF(body.right() - 300, body.top() + vertical(50), 300, vertical(48));
        actionBlock(autoUpdate,
                    m_host->preference("auto-update") == "off" ? QStringLiteral("启动检查 / 关闭")
                                                               : QStringLiteral("启动检查 / 开启"),
                    "update:auto", QStringLiteral("启动检查"));
        const auto status = m_updater.status();
        text(compactContent ? status : fit(status, SettingNoteSize, body.width() - 340, "regular"), body.left(),
             body.top() + vertical(68), SettingNoteSize, "regular", 0, muted);
        // 同一组动作统一从左侧起排：check / 前往更新 / 发布说明 三者在同一行连续左对齐。
        const auto check = QRectF(body.left(), body.top() + vertical(112), 170, vertical(46));
        actionBlock(check, m_updater.busy() ? QStringLiteral("取消") : QStringLiteral("检查更新"),
                    m_updater.busy() ? "update:cancel" : "update:check", QStringLiteral("检查更新"));
        if (!m_updater.busy() && m_updater.available()) {
            actionBlock(QRectF(body.left() + 186., body.top() + vertical(112), 210, vertical(46)),
                        QStringLiteral("前往更新 ↗"), "update:release", QStringLiteral("前往更新"));
        }
        actionBlock(QRectF(body.left() + 412., body.top() + vertical(112), 210, vertical(46)),
                    QStringLiteral("发布说明 ↗"), "update:release", QStringLiteral("发布说明"));
        text(QStringLiteral("更新将打开 GitHub 发布页面，请在浏览器中下载并安装。"), body.left(),
             body.top() + vertical(176), SettingNoteSize, "regular", 0, muted);
        return;
    }
#endif

    if (renderer == "defaults") {
        const auto restore = QRectF(body.right() - 300, body.top() + vertical(19), 300, vertical(46));
        actionBlock(restore, QStringLiteral("恢复默认设置"), "settings:restore-defaults",
                    QStringLiteral("恢复默认设置"));
        text(RHINE_UPDATER ? QStringLiteral("仅重置终端偏好，平台、账号与更新状态保持不变。")
                           : QStringLiteral("仅重置终端偏好，平台与账号保持不变。"),
             body.left() + 18.,
             body.top() + vertical(33), 14, "regular", 0, muted);
        return;
    }
}

void NativeHud::applySettingValue(const QString &id, const QString &value) {
    const auto *descriptor = SettingsSchema::find(id);
    if (!descriptor) {
        return;
    }
    const auto context = settingsContext();
    if (!SettingsSchema::visible(*descriptor, context)) {
        return;
    }
    if (id == "debug-mode" && !SettingsSchema::enabled(*descriptor, context)) {
        m_host->setPreference("debug-mode", QStringLiteral("off"));
        return;
    }
    const auto current = SettingsSchema::read(*descriptor, context);
    const auto target = SettingsSchema::normalize(*descriptor, context, value);
#if RHINE_DSP
    if (id == "dsp-convolver" && target == "off") {
        ++m_irGeneration;
        m_irStatus.clear();
    }
    if (id == "dsp-eq" && target == "off" && current.canonical != "off") {
        m_host->setPreference("dsp-last-eq", current.canonical);
    }
    if ((id == "dsp-eq" && target != "off") || id.startsWith("dsp-band-") || id == "dsp-low" ||
        id == "dsp-mid" || id == "dsp-high") {
        if (!m_host->preference("dsp-profile").isEmpty()) {
            m_host->setPreference("dsp-profile", {});
            m_host->invalidate();
        }
    }
    if (id.startsWith("dsp-band-") || (id == "dsp-eq" && target == "custom")) {
        if (const auto *preset = DspSettings::preset(m_host->preference("dsp-eq"))) {
            for (size_t i = 0; i < DspSettings::frequencies.size(); ++i) {
                m_host->setPreference(DspSettings::bandKey(DspSettings::frequencies[i]),
                                      QString::number(preset->db[i]));
            }
            m_host->setPreference("dsp-eq", "custom");
        }
    }
    if ((id.startsWith("dsp-band-") ||
         ((id == "dsp-low" || id == "dsp-mid" || id == "dsp-high" || id == "dsp-gain") && target != "0")) &&
        (m_host->preference("dsp-eq").isEmpty() || m_host->preference("dsp-eq") == "off")) {
        // 基础页调整前级时，不重新启用已关闭的高级曲线。
        if (modal == "tuning" && m_tuningMode == "basic" && id == "dsp-gain") {
            applySettingValue("dsp-eq", "flat");
        } else {
            m_host->setPreference("dsp-eq", "custom");
        }
    }
#endif
    if (target == current.canonical && !id.startsWith("dsp-band-")) {
        return;
    }
    if (descriptor->binding.kind == SettingsSchema::BindingKind::PlaybackPreset) {
        for (const auto &[settingId, settingValue] : SettingsSchema::playbackPresetValues(value, context)) {
            applySettingValue(settingId, settingValue);
        }
        return;
    }

    // 主题需要同时更新缓存、磁盘与场景波形，不能只写偏好。
    if (id == "theme") {
        if (!SettingsSchema::enabled(*descriptor, context)) {
            return;
        }
        themeMode = target;
        dark = target == "dark" || (target == "system" && m_host->systemDark());
        m_host->setPreference("theme", target);
        if (m_scene.theme) {
            m_scene.theme(dark);
        }
        m_host->invalidate();
        return;
    }
    if (id == "case-appearance") {
        if (target == "glass") {
            // 透明主题仅支持深色界面，先切到深色再切换场景外壳，避免出现浅色过渡帧。
            themeMode = QStringLiteral("dark");
            dark = true;
            if (expandedPreference == QLatin1String("theme")) {
                expandedPreference.clear();
            }
            m_host->setPreference("theme", themeMode);
            if (m_scene.theme) {
                m_scene.theme(true);
            }
        }
        m_host->setPreference(descriptor->binding.preferenceKey, target);
        m_host->invalidate();
        return;
    }
    if (id == "graphics-backend") {
        m_host->setPreference("graphics-backend", target);
        m_host->invalidate();
        return;
    }
    // 二元项复用旧动作，保持托盘、播放器、场景与偏好写入的原顺序。
    if (id == "motion") {
        action("motion");
        return;
    }
    if (id == "startup-animation") {
        action("startup-animation");
        return;
    }
    if (id == "vsync") {
        action("vsync");
        return;
    }
    if (id == "detail-autoplay") {
        action("detail-autoplay");
        return;
    }
    if (id == "single-play-mode") {
        action("single-play-mode");
        return;
    }
    if (id == "close-behavior") {
        action("close-behavior");
        return;
    }
    if (id == "alternative") {
        action("alternative");
        return;
    }
    if (id == "official-player") {
        action("music:activate");
        return;
    }
    if (id == "fg") {
#ifdef Q_OS_MACOS
        if (RhineRender::currentRenderMode(qEnvironmentVariable("RHINE_AA_MODE"), false).supersampling) {
            return;
        }
        m_host->setPreference("fg", target);
#endif
        return;
    }
    if (id == "archive-mask") {
        action("archive-mask:" + target);
        return;
    }
    if (id == "render-scale") {
        action("render-scale:" + target);
        return;
    }
    if (id == "aa-mode") {
        action("aa-mode:" + target);
        return;
    }
    if (id == "aa-scale") {
        action("aa-scale:" + target);
        return;
    }
    if (id == "msaa") {
        action("msaa:" + target);
        return;
    }
    if (id == "fsr-quality") {
        action("fsr-quality:" + target);
        return;
    }
    if (id == "fsr-sharpness") {
        action("fsr-sharpness:" + target);
        return;
    }
    if (id == "gpu-index") {
        action("gpu-index:" + target);
        return;
    }
    if (id == "quality") {
        action("quality:set:" + target);
        return;
    }
    // 新加入的普通偏好只需 descriptor + Host key，通用路径即可持久化。
    if (descriptor->binding.kind == SettingsSchema::BindingKind::Preference) {
        m_host->setPreference(descriptor->binding.preferenceKey, target);
        // 切歌行为即时生效，不依赖下一帧重读偏好。
        if (id == "skip-detail-on-switch") {
            skipDetailOnSwitch = target == "on";
            m_music->skipDetailOnSwitch = skipDetailOnSwitch;
        }
        m_host->invalidate();
    }
}

void NativeHud::restoreSettingsDefaults() {
#if RHINE_DSP
    ++m_irGeneration;
    m_irStatus.clear();
    m_host->setPreference("dsp-ir", {});
#endif
    expandedPreference.clear();
    // 透明主题会锁死界面配色，恢复默认前仅在默认不是透明主题时先切回莱茵主题解锁。
    if (!SettingsSchema::isGlassCaseAppearance(QString()) &&
        SettingsSchema::isGlassCaseAppearance(m_host->preference("case-appearance"))) {
        applySettingValue(QStringLiteral("case-appearance"), QStringLiteral("classic"));
    }
    const auto context = settingsContext();
    for (const auto &descriptor : SettingsSchema::descriptors()) {
#if RHINE_DSP
        if (descriptor.id == "dsp-eq") {
            m_host->setPreference("dsp-profile", {});
            m_host->setPreference("dsp-last-eq", {});
            m_host->setPreference("dsp-eq", "off");
            continue;
        }
        // 均衡器先恢复关闭，仍需清空被隐藏的自定义频段。
        if (descriptor.id.startsWith("dsp-band-")) {
            m_host->setPreference(descriptor.binding.preferenceKey, descriptor.defaultValue);
            continue;
        }
#endif
        if (descriptor.kind == SettingsSchema::SettingKind::Action ||
            descriptor.kind == SettingsSchema::SettingKind::Link ||
            descriptor.kind == SettingsSchema::SettingKind::Custom ||
            descriptor.binding.kind == SettingsSchema::BindingKind::CustomSection ||
            descriptor.binding.kind == SettingsSchema::BindingKind::PlaybackPreset ||
            !SettingsSchema::visible(descriptor, context)) {
            continue;
        }
        // GPU 的默认值是清空偏好，不经过数值动作。
        if (descriptor.id == "gpu-index") {
            m_host->setPreference("gpu-index", QString());
            continue;
        }
        const auto defaultValue = SettingsSchema::resolvedDefault(descriptor, context);
        // 超采样只临时屏蔽 AA 和帧生成。恢复默认须同时重置保留的请求值。
        if (descriptor.id == "aa-mode") {
            m_host->setPreference(descriptor.binding.preferenceKey, defaultValue);
            qputenv("RHINE_AA_MODE", defaultValue.toUtf8());
        } else if (descriptor.id == "fg") {
            m_host->setPreference(descriptor.binding.preferenceKey, defaultValue);
        } else if (descriptor.id == "render-scale") {
            action("render-scale:" + defaultValue);
        } else {
            applySettingValue(descriptor.id, defaultValue);
        }
    }
    // 唱片旋转与自动更新由自定义区块绘制，不在 descriptor 表中，单独恢复默认。
    if (discRotation) {
        action("disc-rotation");
    }
#if RHINE_UPDATER
    m_host->setPreference("auto-update", QString());
#endif
    // 调试模式仍是内部诊断偏好，但设置项已隐藏，恢复默认时必须显式关闭。
    m_host->setPreference("debug-mode", "off");
    if (PlatformFeatures::desktopHudAvailable() && shortcuts) {
        if (PlatformFeatures::GlobalShortcuts) {
            shortcuts->setEnabled(false);
        }
        shortcuts->restoreDefaults();
    }
    // 桌面歌词的样式行不在主表中，整组恢复到新的默认值并关闭悬浮层。
    if (PlatformFeatures::DesktopLyrics) {
        m_host->setPreference(QString::fromLatin1(DesktopLyrics::EnabledKey), QStringLiteral("off"));
        DesktopLyrics::resetAppearance(m_host);
        desktopLyricsAppearanceLoaded = false;
    }
#ifdef Q_OS_MACOS
    m_host->setPreference(MacMenuBar::EnabledPreference, {});
    m_host->setPreference(MacMenuBar::ControlsPreference, {});
    m_host->setPreference(MacMenuBar::IconPreference, {});
    m_host->setPreference(MacMenuBar::WidthPreference, {});
    m_host->setPreference(MacMenuBar::TranslationPreference, {});
#endif
    settingsScroll = 0;
    refreshSettingsLayout();
    m_music->status = QStringLiteral("已恢复默认设置");
    m_host->invalidate();
}

void NativeHud::refreshStorageUsage() {
    m_music->storageStats([owner = QPointer(this)](QJsonArray items) {
        if (!owner || owner->modal != "settings") {
            return;
        }
        owner->storageUsage = QStringLiteral("结构化磁盘缓存暂不可用");
        owner->audioCacheUsage = QStringLiteral("本地音频缓存暂不可用");
        for (const auto &item : items) {
            const auto result = item.toObject();
            if (result["category"] == "cache.sqlite" && result["status"] == "available") {
                owner->storageUsage = QStringLiteral("结构化缓存占用 %1 MiB")
                                          .arg(result["fileBytes"].toDouble() / 1048576., 0, 'f', 1);
            } else if (result["category"] == "audio.cache" && result["status"] == "available") {
                const auto count = result["entryCount"].toInteger();
                const auto bytes = result["totalBytes"].toInteger();
                const auto limit = result["limitMiB"].toInteger(AudioCacheStore::DefaultLimitMiB);
                if (limit == 0) {
                    owner->audioCacheUsage = QStringLiteral("已关闭自动缓存 · 现有 %1 首（%2）")
                                                 .arg(count)
                                                 .arg(AudioCacheCard::formatBytes(bytes));
                } else if (count == 0) {
                    owner->audioCacheUsage =
                        QStringLiteral("暂无已缓存曲目 · 上限 ") + AudioCacheCard::formatLimit(limit);
                } else {
                    owner->audioCacheUsage = QStringLiteral("已缓存 %1 首 · 共 %2 / 上限 %3")
                                                 .arg(count)
                                                 .arg(AudioCacheCard::formatBytes(bytes))
                                                 .arg(AudioCacheCard::formatLimit(limit));
                }
            }
        }
        owner->m_host->invalidate();
    });
}

void NativeHud::loadImpulse(const QUrl &url) {
#if RHINE_DSP
    if (!url.isLocalFile()) {
        return;
    }
    const int generation = ++m_irGeneration;
    m_irStatus = "正在解码…";
    auto *watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher, generation] {
        watcher->deleteLater();
        if (generation != m_irGeneration) {
            return;
        }
        const auto data = watcher->result();
        if (data.isEmpty()) {
            m_irStatus = "导入失败，保留原设置 · ";
        } else {
            m_irStatus.clear();
            m_host->setPreference("dsp-ir", data);
            m_host->setPreference("dsp-convolver", "on");
        }
        m_host->invalidate();
    });
    watcher->setFuture(QtConcurrent::run([url]() -> QString {
        return Rhine::runPoolTaskValue("dsp-ir-decode", [&]() -> QString {
            const std::atomic_bool cancelled{false};
            int rate = 0, channels = 0;
            std::vector<float> samples, block;
            float peak = 0;
            const bool decoded = TransitionPcm::decode(url, cancelled, [&](const QAudioBuffer &buffer, qint64) {
                using Action = TransitionPcm::Action;
                const auto format = buffer.format();
                if (!channels) {
                    rate = format.sampleRate();
                    channels = format.channelCount();
                }
                if (channels < 1 || channels > 2 || rate < 8000 || rate > 192000 ||
                    channels != format.channelCount() || rate != format.sampleRate() ||
                    !TransitionPcm::floats(buffer, block)) {
                    return Action::Fail;
                }
                const size_t limit = 16384 * channels;
                for (float value : block) {
                    if (!std::isfinite(value)) {
                        return Action::Fail;
                    }
                    peak = std::max(peak, std::abs(value));
                    samples.push_back(value);
                    if (samples.size() == limit) {
                        return Action::Complete;
                    }
                }
                return Action::Continue;
            });
            if (!decoded || peak == 0) {
                return {};
            }
            for (auto &sample : samples) {
                sample /= peak;
            }
            const auto data = QByteArray::fromRawData(reinterpret_cast<const char *>(samples.data()),
                                                      samples.size() * sizeof(float));
            QJsonObject entry{{"name", url.fileName().left(150)},
                              {"rate", rate},
                              {"channels", channels},
                              {"samples", QString::fromLatin1(data.toBase64())}};
            return QString::fromUtf8(QJsonDocument(entry).toJson(QJsonDocument::Compact));
        }, QString());
    }));
#else
    Q_UNUSED(url)
#endif
}
