#include "SettingsSchema.h"
#include "PlaybackCapabilities.h"
#include "ArchiveKeyboard.h"
#include "GraphicsBackend.h"
#include "Host.h"
#include "MobileTarget.h"
#if RHINE_DSP
#include "DspSettings.h"
#endif
#include "MusicLibrary.h"
#include "MusicPlayer.h"
#include "PlatformFeatures.h"
#include "ProviderRegistry.h"
#if RHINE_SENTRY
#include "SentryTelemetry.h"
#endif
#include "render/RenderModePolicy.h"
#include "fg/FgCapability.h"
#include "fg/FgConfig.h"
#include <QHash>
#include <QSet>
#include <algorithm>
#include <cmath>
#include <iterator>

namespace SettingsSchema {
namespace {
constexpr const char *On = "on";
constexpr const char *Off = "off";
constexpr auto PlaybackFirst = "playback-first";
constexpr auto BrowseFirst = "browse-first";

struct PlaybackPresetEntry {
    const char *id;
    const char *playbackValue;
    const char *browseValue;
};

// 两个预设全平台统一；各平台仅通过默认预设选择播放优先或浏览优先。
constexpr PlaybackPresetEntry PlaybackPresetEntries[]{
    {"archive-disc-double-click-action", "details", "play"},
    {"archive-disc-action", "play", "preview"},
    {"archive-enter-action", "play", "details"},
    {ArchiveKeyboard::PreferenceKey, ArchiveKeyboard::VerticalCollectionsValue,
     ArchiveKeyboard::VerticalTracksValue},
    {"archive-track-key-action", "preview", "preview"},
    {"archive-column-key-action", "preview", "preview"},
    {"archive-wheel-action", "play", "preview"},
    {"archive-drag-action", "play", "preview"},
};

// 桌面端默认播放优先，iOS / iPadOS 默认浏览优先。
constexpr bool DefaultBrowseFirst = RHINE_MOBILE != 0;
constexpr const char *DefaultPlaybackPreset = DefaultBrowseFirst ? BrowseFirst : PlaybackFirst;
// iOS / iPadOS 默认使用透明主题，桌面端保持莱茵主题。
#if defined(Q_OS_IOS)
constexpr bool DefaultGlassCase = true;
#else
constexpr bool DefaultGlassCase = false;
#endif

QString detailAutoplayDefault(const SettingsContext &) {
    return defaultDetailAutoplay(PlatformFeatures::isIPhone());
}

QString defaultPresetSettingValue(QLatin1String settingId) {
    return defaultPlaybackPresetValue(settingId, DefaultBrowseFirst);
}

QString currentPlaybackPreset(const SettingsContext &context) {
    bool matchesPlayback = true;
    bool matchesBrowse = true;
    for (const auto &entry : PlaybackPresetEntries) {
        const auto &setting = *find(QLatin1String(entry.id));
        const auto current = read(setting, context).canonical;
        matchesPlayback &= current == QLatin1String(entry.playbackValue);
        matchesBrowse &= current == QLatin1String(entry.browseValue);
        if (!matchesPlayback && !matchesBrowse) {
            return QStringLiteral("custom");
        }
    }
    return QLatin1String(matchesPlayback ? PlaybackFirst : BrowseFirst);
}

QVector<SettingChoice> onOffChoices() {
    return {{Off, QStringLiteral("关闭")}, {On, QStringLiteral("开启")}};
}

QVector<SettingChoice> themeChoices() {
    return {{"light", QStringLiteral("亮色")},
            {"dark", QStringLiteral("暗色")},
            {"system", QStringLiteral("跟随系统")}};
}

QVector<SettingChoice> motionChoices() {
    return {{"full", QStringLiteral("完整动效")}, {"reduced", QStringLiteral("减少动效")}};
}

QVector<SettingChoice> trayQuitChoices() {
    return {{"quit", QStringLiteral("退出播放器")}, {"tray", QStringLiteral("最小化到托盘")}};
}

QVector<SettingChoice> archiveTrackChoices() {
    return {{"play", QStringLiteral("直接播放")},
            {"preview", QStringLiteral("查看下首歌名")},
            {"details", QStringLiteral("展示详情")}};
}

bool archiveDiscClickEnabled(const SettingsContext &context) {
    const auto *setting = find(QStringLiteral("archive-disc-double-click-action"));
    if (!setting) {
        return true;
    }
    return read(*setting, context).canonical != QLatin1String("play");
}

bool archiveVerticalCollections(const SettingsContext &context) {
    return ArchiveKeyboard::verticalCollections(
        context.host ? context.host->preference(QLatin1String(ArchiveKeyboard::PreferenceKey)) : QString());
}

QString archiveTrackKeyTitle(const SettingsContext &context) {
    return archiveVerticalCollections(context) ? QStringLiteral("左右方向键操作")
                                               : QStringLiteral("上下方向键操作");
}

QString archiveColumnKeyTitle(const SettingsContext &context) {
    return archiveVerticalCollections(context) ? QStringLiteral("上下方向键操作")
                                               : QStringLiteral("左右方向键操作");
}

QVector<SettingChoice> appendReplaceChoices() {
    return {{"replace", QStringLiteral("替换为所在列表")}, {"append", QStringLiteral("仅添加当前单曲")}};
}

QVector<SettingChoice> alternativeChoices() {
    return {{Off, QStringLiteral("关闭（使用平台默认音质）")},
            {On, QStringLiteral("开启（音质由来源决定）")}};
}

QVector<SettingChoice> fsrChoices() {
    return {{"native", QStringLiteral("原生 AA")},
            {"quality", QStringLiteral("高质量")},
            {"balanced", QStringLiteral("平衡")},
            {"performance", QStringLiteral("性能")},
            {"super", QStringLiteral("超级性能")}};
}

bool alwaysVisible(const SettingsContext &) {
    return true;
}

bool discRotationVisible(const SettingsContext &) {
    return PlatformFeatures::discRotationAvailable();
}

bool textScaleVisible(const SettingsContext &) {
    return PlatformFeatures::textScaleAvailable();
}

bool desktopWindowVisible(const SettingsContext &) {
    return PlatformFeatures::DesktopWindowControls;
}

bool desktopHudVisible(const SettingsContext &) {
    return PlatformFeatures::desktopHudAvailable();
}

bool desktopLyricsVisible(const SettingsContext &) {
    return PlatformFeatures::DesktopLyrics;
}

bool closeVisible(const SettingsContext &) {
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN) || defined(Q_OS_LINUX)
    return true;
#else
    return false;
#endif
}

bool debugModeVisible(const SettingsContext &) {
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
    return true;
#else
    return false;
#endif
}

bool debugModeEnabled(const SettingsContext &context) {
#if RHINE_SENTRY
    // 遥测开启时由远端诊断接管，本地调试模式必须保持关闭。
    if (!context.host) {
        return !RhineSentry::enabled();
    }
    const auto consent = context.host->preference(QLatin1String(RhineSentry::ConsentKey));
    return !RhineSentry::preferenceEnabled(consent);
#else
    Q_UNUSED(context)
    return true;
#endif
}

bool qualityVisible(const SettingsContext &context) {
    return context.music && !context.music->isLocal();
}

bool alternativeVisible(const SettingsContext &context) {
    return context.music && !context.music->isLocal() &&
           ProviderRegistry::instance().capability(context.music->provider, "alternativeSource", false);
}

bool officialVisible(const SettingsContext &context) {
    return PlatformFeatures::OfficialPlayback && context.music && !context.music->isLocal();
}

bool vsyncVisible(const SettingsContext &) {
#if defined(Q_OS_DARWIN)
    return false;
#else
    return true;
#endif
}

bool gpuVisible(const SettingsContext &) {
#if defined(Q_OS_LINUX)
    return RhineGraphics::gpuDeviceCount() > 1;
#else
    return false;
#endif
}

bool graphicsEnabled(const SettingsContext &) {
#if defined(Q_OS_DARWIN)
    return false;
#else
    return true;
#endif
}

QString aaMode(const SettingsContext &context) {
    const auto environment = qgetenv("RHINE_AA_MODE");
    return environment.isEmpty() ? (context.host ? context.host->preference("aa-mode") : QString())
                                 : QString::fromUtf8(environment);
}

int renderPercent(const SettingsContext &context) {
    const auto environment = qgetenv("RHINE_RENDER_SCALE");
    const auto raw = environment.isEmpty()
                         ? (context.host ? context.host->preference("render-scale") : QString())
                         : QString::fromUtf8(environment);
    bool valid = false;
    const int value = raw.toInt(&valid);
    return RhineRender::normalizedRenderPercent(valid ? value : 0);
}

int supersample(const SettingsContext &context) {
    const auto environment = qgetenv("RHINE_SUPERSAMPLE");
    const auto raw = environment.isEmpty()
                         ? (context.host ? context.host->preference("supersample") : QString())
                         : QString::fromUtf8(environment);
    bool valid = false;
    const int value = raw.toInt(&valid);
    return RhineRender::normalizedSupersample(valid ? value : 0);
}

bool usesSupersampling(const SettingsContext &context) {
    return RhineRender::supersamplingEnabled(renderPercent(context), supersample(context));
}

QString effectiveAaMode(const SettingsContext &context) {
    return RhineRender::resolveRenderMode(renderPercent(context), supersample(context), aaMode(context),
                                          false)
        .aaMode;
}

bool nonDarwinVisible(const SettingsContext &) {
#if defined(Q_OS_DARWIN)
    return false;
#else
    return true;
#endif
}

bool aaScaleVisible(const SettingsContext &context) {
    return nonDarwinVisible(context) && effectiveAaMode(context) == "ssaa";
}

bool msaaVisible(const SettingsContext &context) {
    return nonDarwinVisible(context) && effectiveAaMode(context) == "msaa";
}

bool fsrVisible(const SettingsContext &context) {
    const auto mode = effectiveAaMode(context);
    return nonDarwinVisible(context) && (mode == "fsr" || mode == "fsr1" || mode == "fsr3");
}

bool aaVisible(const SettingsContext &) {
    return RhineRender::SupportsRenderUpscaling;
}

bool aaEnabled(const SettingsContext &context) {
    if (usesSupersampling(context)) {
        return false;
    }
#if defined(Q_OS_DARWIN)
    return RhineFg::capability().temporalAvailable;
#else
    return true;
#endif
}

bool fgVisible(const SettingsContext &) {
#if defined(Q_OS_DARWIN)
    return RhineRender::SupportsFrameGeneration;
#else
    return false;
#endif
}

bool frameGenerationRequested(const SettingsContext &context) {
#ifdef Q_OS_DARWIN
    const QByteArray environment = qgetenv("RHINE_FG");
    return environment.isEmpty() ? context.host && context.host->preference("fg") == On
                                 : RhineFg::parseBool(environment, false);
#else
    return context.host && context.host->preference("fg") == On;
#endif
}

RhineFg::FrameGenerationUi frameGenerationState(const SettingsContext &context) {
    if (usesSupersampling(context)) {
        return {false, QStringLiteral("超采样模式下关闭")};
    }
    // 排障用的 RHINE_FG 会覆盖偏好；开关标签必须反映真正生效的状态。
    const bool preferenceOn = frameGenerationRequested(context);
    const auto &capability = RhineFg::capability();
    const auto active = RhineGraphics::activeBackend();
    const bool backendCapable = active.isEmpty()
                                    ? context.host && context.host->preference("graphics-backend") != "opengl"
                                    : active == QLatin1String("vulkan")
#ifdef Q_OS_DARWIN
                                          || active == QLatin1String("metal")
#endif
        ;
    return RhineFg::frameGenerationUi(capability.compiledIn, capability.presentLayerActive,
                                      capability.interpolationAvailable, capability.reason, backendCapable,
                                      preferenceOn);
}

bool fgEnabled(const SettingsContext &context) {
    return frameGenerationState(context).clickable;
}

QVector<SettingChoice> qualityChoices(const SettingsContext &context) {
    QVector<SettingChoice> values;
    if (!context.music) {
        return values;
    }
    for (const auto &option : MusicPlayer::qualityOptions(context.music->provider)) {
        values.append({option.first, option.second});
    }
    return values;
}

QString qualityDefault(const SettingsContext &context) {
    const auto values = qualityChoices(context);
    return values.isEmpty() ? QString() : values.last().value;
}

QVector<SettingChoice> graphicsChoices(const SettingsContext &) {
#if defined(Q_OS_DARWIN)
    // macOS 只有 Metal 后端；不再暴露 Vulkan/OpenGL 等无效选项。
    return {{"metal", "Metal"}};
#else
    // Windows 为 Vulkan → Direct3D 12 → OpenGL，Linux 为 Vulkan → OpenGL。
    QVector<SettingChoice> values{{"", QStringLiteral("默认 / 自动探测")}, {"vulkan", "Vulkan"}};
#if defined(Q_OS_WIN) && RHINE_ENABLE_D3D12_BACKEND
    values.append(SettingChoice{"d3d12", "Direct3D 12"});
#endif
    values.append(SettingChoice{"opengl", "OpenGL"});
    return values;
#endif
}

QVector<SettingChoice> gpuChoices(const SettingsContext &) {
    QVector<SettingChoice> values{{"", QStringLiteral("默认")}};
    for (int index = 0; index < RhineGraphics::gpuDeviceCount(); ++index) {
        values.append({QString::number(index), QStringLiteral("显卡 ") + QString::number(index)});
    }
    return values;
}

QVector<SettingChoice> aaChoices(const SettingsContext &) {
#if defined(Q_OS_IOS)
    return {{"off", QStringLiteral("关闭")}};
#elif defined(Q_OS_DARWIN)
    return {{"off", QStringLiteral("关闭")}, {"metalfx", "MetalFX Temporal"}};
#else
    return {{"off", QStringLiteral("关闭")},
            {"fxaa", "FXAA"},
            {"ssaa", "SSAA"},
            {"msaa", "MSAA"},
            {"taa", "TAA"},
            {"fsr", "FSR"}};
#endif
}

bool colorThemeEnabled(const SettingsContext &context) {
    const auto raw = context.host ? context.host->preference("case-appearance") : QString();
    return !isGlassCaseAppearance(raw);
}

QString themeLabel(const SettingsContext &, const SettingsValue &value) {
    for (const auto &choice : themeChoices()) {
        if (choice.value == value.canonical) {
            return choice.label;
        }
    }
    return value.canonical;
}

QString archiveMaskLabel(const SettingsContext &, const SettingsValue &value) {
    return value.integer == 0 ? QStringLiteral("0 · 关闭") : QString::number(value.integer) + "%";
}

QString renderScaleLabel(const SettingsContext &context, const SettingsValue &value) {
    const int factor = supersample(context);
    if (factor > 1) {
        const auto label = QStringLiteral("%1% · %2×").arg(value.integer).arg(factor);
        return RhineRender::supersamplingEnabled(value.integer, factor) ? label + QStringLiteral(" 超采样")
                                                                        : label;
    }
    if (value.integer == 100) {
        return QStringLiteral("100% · 原生");
    }
    if (value.integer > 100) {
        return QString::number(value.integer) + QStringLiteral("% · 超采样");
    }
    return QString::number(value.integer) + "%";
}

QString percentLabel(const SettingsContext &, const SettingsValue &value) {
    return QString::number(value.integer) + "%";
}

QString msaaLabel(const SettingsContext &, const SettingsValue &value) {
    return QString::number(value.integer) + "x";
}

QString graphicsBackendLabel(const SettingsContext &context) {
#if defined(Q_OS_DARWIN)
    Q_UNUSED(context);
    return QStringLiteral("Metal");
#else
    const auto saved = context.host ? context.host->preference("graphics-backend") : QString();
    static const QHash<QString, QString> names{
        {"vulkan", "Vulkan"}, {"opengl", "OpenGL"}, {"d3d12", "Direct3D 12"}};
    const auto pending = saved.isEmpty() ? QStringLiteral("默认 / 自动探测") : names.value(saved, saved);
    const auto applied = RhineGraphics::activeBackend();
    if (applied.isEmpty()) {
        return pending;
    }
    const auto appliedName = names.value(applied, applied);
    if (saved.isEmpty()) {
        return appliedName + QStringLiteral("（自动）");
    }
    if (applied != saved) {
        return appliedName + QStringLiteral("（下次启动：") + pending + QStringLiteral("）");
    }
    return appliedName;
#endif
}

QString gpuIndexLabel(const SettingsContext &context) {
    const auto saved = context.host ? context.host->preference("gpu-index").trimmed() : QString();
    bool numeric = false;
    const auto index = saved.toInt(&numeric);
    if (numeric && index >= 0 && index < RhineGraphics::gpuDeviceCount()) {
        return QStringLiteral("显卡 ") + QString::number(index);
    }
    if (!saved.isEmpty()) {
        return QStringLiteral("默认（序号 ") + saved + QStringLiteral(" 不存在）");
    }
    if (RhineGraphics::gpuAppliedIndex() >= 0) {
        return QStringLiteral("显卡 ") + QString::number(RhineGraphics::gpuAppliedIndex()) +
               QStringLiteral("（RHINE_GPU_INDEX）");
    }
    return QStringLiteral("默认");
}

QString aaModeLabel(const SettingsContext &context, const SettingsValue &value) {
    if (usesSupersampling(context)) {
        return QStringLiteral("关闭 · 超采样模式");
    }
#if defined(Q_OS_DARWIN)
    if (!aaEnabled(context)) {
        return QStringLiteral("系统或设备不支持");
    }
#endif
    for (const auto &choice : aaChoices(context)) {
        if (choice.value == value.canonical) {
            return choice.label;
        }
    }
    return value.canonical;
}

QString fgLabel(const SettingsContext &context, const SettingsValue &) {
    return frameGenerationState(context).value;
}

QString choiceLabel(const SettingDescriptor &descriptor, const SettingsContext &context,
                    const SettingsValue &value) {
    if (descriptor.label) {
        return descriptor.label(context, value);
    }
    for (const auto &choice : choices(descriptor, context)) {
        if (choice.value == value.canonical) {
            return choice.label;
        }
    }
    if (descriptor.binding.kind == BindingKind::PlaybackPreset) {
        return QStringLiteral("自定义");
    }
    return value.canonical;
}

QString descriptorAction(const SettingDescriptor &descriptor) {
    return descriptor.binding.actionPrefix.isEmpty() ? descriptor.binding.action
                                                     : descriptor.binding.actionPrefix;
}

QString defaultFor(const SettingDescriptor &descriptor, const SettingsContext &context,
                   const QString &fallback) {
    if (descriptor.defaultTarget) {
        const auto value = descriptor.defaultTarget(context);
        if (!value.isEmpty()) {
            return value;
        }
    }
    return descriptor.defaultValue.isEmpty() ? fallback : descriptor.defaultValue;
}

QString nearestStep(const QVector<int> &steps, int value) {
    if (steps.isEmpty()) {
        return QString::number(value);
    }
    auto nearest = steps.first();
    for (const auto step : steps) {
        if (std::abs(step - value) < std::abs(nearest - value)) {
            nearest = step;
        }
    }
    return QString::number(nearest);
}
}

const QVector<SettingDescriptor> &descriptors() {
    static const QVector<SettingDescriptor> values = [] {
        QVector<SettingDescriptor> list;
        auto add = [&list](SettingDescriptor descriptor) { list.append(std::move(descriptor)); };

        add({.id = "window",
             .section = SectionId::Preferences,
             .kind = SettingKind::Action,
             .binding = {.kind = BindingKind::Action, .action = "window:fullscreen"},
             .storage = StorageType::None,
             .order = 120,
             .titleEn = "WINDOW",
             .titleZh = "窗口显示",
             .actionLabel = "切换全屏 / F11",
             .visible = desktopWindowVisible});
        add({.id = "onboarding",
             .section = SectionId::Preferences,
             .kind = SettingKind::Action,
             .binding = {.kind = BindingKind::Action, .action = "onboarding:open"},
             .storage = StorageType::None,
             .order = 119,
             .titleEn = "GET STARTED",
             .titleZh = "初次启动引导",
             .actionLabel = "重新打开引导"});
        add({.id = "archive-tutorial",
             .section = SectionId::Preferences,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "archive-tutorial",
                         .actionPrefix = "setting:archive-tutorial:"},
             .storage = StorageType::OnOff,
             .order = 118,
             .titleEn = "ARCHIVE TUTORIAL",
             .titleZh = "新手教程",
             .defaultValue = On,
             .choices = {{On, "显示"}, {Off, "隐藏"}},
             .visible = desktopHudVisible});
        add({.id = "close-behavior",
             .section = SectionId::Preferences,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "close-behavior",
                         .action = "close-behavior",
                         .actionPrefix = "setting:close-behavior:"},
             .storage = StorageType::TrayQuit,
             .order = 130,
             .titleEn = "CLOSE WINDOW",
             .titleZh = "点击关闭窗口",
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN) || defined(Q_OS_LINUX)
             .defaultValue = "tray",
#else
             .defaultValue = "quit",
#endif
             .choices = trayQuitChoices(),
             .visible = closeVisible});
        add({.id = "theme",
             .section = SectionId::Preferences,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::HudState, .action = "theme", .actionPrefix = "setting:theme:"},
             .storage = StorageType::Theme,
             .order = 100,
             .titleEn = "COLOR THEME",
             .titleZh = "界面配色",
             .defaultValue = "system",
             .choices = themeChoices(),
             .enabled = colorThemeEnabled,
             .label = themeLabel});
        add({.id = "case-appearance",
             .section = SectionId::Preferences,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "case-appearance",
                         .actionPrefix = "setting:case-appearance:"},
             .storage = StorageType::Enum,
             .order = 103,
             .titleEn = "THEME",
             .titleZh = "主题",
             .defaultValue = defaultCaseAppearance(DefaultGlassCase),
             .choices = {{"classic", "莱茵"}, {"glass", "透明"}}});
        add({.id = "text-scale",
             .section = SectionId::Preferences,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "text-scale",
                         .actionPrefix = "setting:text-scale:"},
             .storage = StorageType::Enum,
             .order = 105,
             .titleEn = "TEXT SCALE",
             .titleZh = "文本缩放",
             .defaultValue = "100",
             .choices = {{"100", "100%"}, {"110", "110%"}, {"120", "120%"}, {"130", "130%"}},
             .visible = textScaleVisible});
        add({.id = "modern-player-bar",
             .section = SectionId::Preferences,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "modern-player-bar",
                         .actionPrefix = "setting:modern-player-bar:"},
             .storage = StorageType::OnOff,
             .order = 106,
             .titleEn = "MODERN PLAYER BAR",
             .titleZh = "现代底栏布局",
             .description = "开启后，底栏使用两行歌曲信息并显示音质，简化输出与队列文字。",
             .showDescription = true,
             .defaultValue = Off,
             .choices = {{Off, QStringLiteral("关闭（经典）")}, {On, QStringLiteral("开启（两行）")}},
             // 紧凑布局（iPhone）的底栏不读取该偏好，隐藏开关避免用户切换后没有任何变化。
             .visible = desktopHudVisible});
        add({.id = "play-button-style",
             .section = SectionId::Preferences,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "play-button-style",
                         .actionPrefix = "setting:play-button-style:"},
             .storage = StorageType::Enum,
             .order = 115,
             .titleEn = "PLAY BUTTON",
             .titleZh = "播放键样式",
             .defaultValue = "plain",
             .choices = {{"boxed", QStringLiteral("方块")}, {"plain", QStringLiteral("无方块")}}});
#ifdef Q_OS_WIN
        add({.id = "taskbar-title",
             .section = SectionId::Preferences,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "taskbar-title",
                         .actionPrefix = "setting:taskbar-title:"},
             .storage = StorageType::Enum,
             .order = 116,
             .titleEn = "TASKBAR TITLE",
             .titleZh = "任务栏标题",
             .description = "标题显示当前歌曲；悬停任务栏缩略图可播放、暂停或切歌。",
             .showDescription = true,
             .defaultValue = "track",
             .choices = {{"track", QStringLiteral("歌名 - 歌手 - 软件名")},
                         {"app", QStringLiteral("软件名称")}}});
#endif
        add({.id = "song-id",
             .section = SectionId::Preferences,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "song-id",
                         .actionPrefix = "setting:song-id:"},
             .storage = StorageType::OnOff,
             .order = 121,
             .titleEn = "SONG ID",
             .titleZh = "歌曲 ID",
             .description = "控制专辑、歌曲及播放页中内部歌曲标识的显示。默认隐藏，可即时切换，无需重启。",
             .showDescription = true,
             .defaultValue = Off,
             .choices = {{On, QStringLiteral("显示")}, {Off, QStringLiteral("隐藏")}}});
        if constexpr (PlatformFeatures::InterfaceSounds) {
            add({.id = "ui-sounds",
                 .section = SectionId::Preferences,
                 .kind = SettingKind::Choice,
                 .binding = {.kind = BindingKind::Preference,
                             .preferenceKey = "ui-sounds",
                             .actionPrefix = "setting:ui-sounds:"},
                 .storage = StorageType::OnOff,
                 .order = 117,
                 .titleEn = "INTERFACE SOUNDS",
                 .titleZh = "界面音效",
                 .description = "在音乐未播放时，为资料库唱片切换提供反馈。",
                 .showDescription = true,
                 .defaultValue = On,
                 .choices = onOffChoices()});
        }
        add({.id = "motion",
             .section = SectionId::Rendering,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::HudState,
                         .action = "motion",
                         .actionPrefix = "setting:motion:"},
             .storage = StorageType::ReducedFull,
             .order = 200,
             .titleEn = "REDUCED MOTION",
             .titleZh = "动态效果",
             .defaultValue = "full",
             .choices = motionChoices()});
#ifndef RHINE_APP_STORE
        add({.id = "startup-animation",
             .section = SectionId::Preferences,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::HudState,
                         .action = "startup-animation",
                         .actionPrefix = "setting:startup-animation:"},
             .storage = StorageType::OnOff,
             .order = 140,
             .titleEn = "STARTUP ANIMATION",
             .titleZh = "初始化动画",
             .defaultValue = Off,
             .choices = onOffChoices()});
        add({.id = "replay",
             .section = SectionId::Preferences,
             .kind = SettingKind::Action,
             .binding = {.kind = BindingKind::Action, .action = "replay"},
             .storage = StorageType::None,
             .order = 150,
             .titleEn = "INITIALIZATION",
             .titleZh = "手动显示初始化页面",
             .actionLabel = "Reinitialize"});
#endif
        add({.id = "mv-auto",
             .section = SectionId::Audio,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "mv-auto",
                         .action = "mv-auto",
                         .actionPrefix = "setting:mv-auto:"},
             .storage = StorageType::OnOff,
             .order = 130,
             .titleEn = "MUSIC VIDEO",
             .titleZh = "自动播放关联 MV",
             .description = "静音跟随音乐，支持独立窗口、全屏与透明度；Windows 可设为桌面壁纸。",
             .defaultValue = Off,
             .choices = onOffChoices(),
             .visible = desktopWindowVisible});
        const auto playback = PlaybackCapabilities::configured();
        if (playback.exclusiveOutput) {
            add({.id = "audio-exclusive",
                 .section = SectionId::Audio,
                 .kind = SettingKind::Choice,
                 .binding = {.kind = BindingKind::Preference,
                             .preferenceKey = "audio-exclusive",
                             .action = "audio-exclusive",
                             .actionPrefix = "setting:audio-exclusive:"},
                 .storage = StorageType::OnOff,
                 .order = 140,
                 .titleEn = "EXCLUSIVE AUDIO",
                 .titleZh = "音频独占输出",
                 .description = "独占系统默认音频设备，其他应用可能无法发声；设备不允许独占时请关闭此选项。",
                 .restartHint = QStringLiteral("下一次播放生效"),
                 .defaultValue = Off,
                 .choices = onOffChoices()});
        }
#ifdef RHINE_MUSICKIT
        add({.id = "quality",
             .section = SectionId::Audio,
             .kind = SettingKind::Action,
             .binding = {.kind = BindingKind::Action, .action = "quality:open"},
             .storage = StorageType::None,
             .order = 100,
             .titleEn = "AUDIO QUALITY",
             .titleZh = "音质",
             .description = "设置 → App → 音乐 → 音频质量",
             .showDescription = true,
             .actionLabel = "查看音质",
             .visible = qualityVisible});
#else
        add({.id = "quality",
             .section = SectionId::Audio,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Player, .action = "quality", .actionPrefix = "quality:set:"},
             .storage = StorageType::PlayerQuality,
             .order = 100,
             .titleEn = "AUDIO QUALITY",
             .titleZh = "音质",
             .defaultTarget = qualityDefault,
             .choicesFor = qualityChoices,
             .visible = qualityVisible});
#endif
        if (playback.qtPcmOutput) {
            add({.id = "audio-output-policy",
                 .section = SectionId::Audio,
                 .kind = SettingKind::Choice,
                 .binding = {.kind = BindingKind::Preference,
                             .preferenceKey = "audio-output-policy",
                             .action = "audio-output-policy",
                             .actionPrefix = "setting:audio-output-policy:"},
                 .storage = StorageType::Enum,
                 .order = 120,
                 .titleEn = "AUDIO OUTPUT",
                 .titleZh = "输出格式",
                 .description = "跟随系统按当前输出设备的混音格式提交，通常转换最少、兼容性最好；保留源格式仅在设"
                                "备直接支持时生效，否则自动回退。",
                 .defaultValue = "system",
                 .choices = {{"system", QStringLiteral("跟随系统（推荐）")},
                             {"source", QStringLiteral("保留源格式")}}});
        }
        if (playback.automaticTransition) {
            add({.id = "apple-smart-transition",
                 .section = SectionId::Audio,
                 .kind = SettingKind::Choice,
                 .binding = {.kind = BindingKind::Preference,
                             .preferenceKey = "apple-smart-transition",
                             .action = "apple-smart-transition",
                             .actionPrefix = "setting:apple-smart-transition:"},
                 .storage = StorageType::OnOff,
                 .order = 110,
#ifdef RHINE_MUSICKIT
                 .titleEn = "CROSSFADE",
                 .titleZh = "歌曲交叉淡化",
                 .description = "由 Apple Music 自动衔接相邻歌曲。同一专辑的连续曲目可能跳过淡化。更改后从下次加载歌曲起生效。",
#else
                 .titleEn = "AUTO TRANSITION",
                 .titleZh = "自动过渡",
                 .description = "根据音乐调性和拍速，在合适的时间点衔接相邻歌曲",
#endif
                 .showDescription = true,
                 .defaultValue = On,
                 .choices = onOffChoices()});
        }
        add({.id = "alternative",
             .section = SectionId::Audio,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Player,
                         .action = "alternative",
                         .actionPrefix = "setting:alternative:"},
             .storage = StorageType::PlayerAlternative,
             .order = 150,
             .titleEn = "ALTERNATE SOURCE",
             .titleZh = "替代音源",
             .defaultValue = Off,
             .choices = alternativeChoices(),
             .visible = alternativeVisible});
#if RHINE_DSP
        if (playback.dsp) {
            int dspOrder = 160;
            const auto dspChoice = [&](const QString &key, const QString &title, const QString &zh,
                                       const QString &description, QVector<SettingChoice> choices = {}) {
                const bool toggle = choices.isEmpty();
                add({.id = key,
                     .section = SectionId::Audio,
                     .kind = SettingKind::Choice,
                     .binding = {.kind = BindingKind::Preference,
                                 .preferenceKey = key,
                                 .action = key,
                                 .actionPrefix = "setting:" + key + ":"},
                     .storage = toggle ? StorageType::OnOff : StorageType::Enum,
                     .order = dspOrder++,
                     .titleEn = title,
                     .titleZh = zh,
                     .description = description,
                     .showDescription = true,
                     .restartHint = QStringLiteral("播放中自动应用"),
                     .defaultValue = Off,
                     .choices = toggle ? onOffChoices() : std::move(choices)});
            };
            QVector<SettingChoice> presets{{Off, "关闭"}, {"custom", "自定义"}};
            for (const auto &p : DspSettings::presets)
                presets.append(SettingChoice{p.key, p.name});
            dspChoice("dsp-eq", "EQUALIZER", "均衡器", "突出低音或人声，也可逐段调整音色。",
                      std::move(presets));
            const auto dspGain = [&](const QString &key, const QString &title, const QString &zh,
                                     const QString &description) {
                add({.id = key,
                     .section = SectionId::Audio,
                     .kind = SettingKind::Stepper,
                     .binding = {.kind = BindingKind::Preference,
                                 .preferenceKey = key,
                                 .actionPrefix = "setting:" + key + ":"},
                     .storage = StorageType::Integer,
                     .order = dspOrder++,
                     .titleEn = title,
                     .titleZh = zh,
                     .description = description,
                     .showDescription = true,
                     .restartHint = QStringLiteral("播放中自动应用"),
                     .defaultValue = "0",
                     .minimum = key == "dsp-gain" ? -24 : -20,
                     .maximum = key == "dsp-gain" ? 24 : 20,
                     .step = 1,
                     .label = [](const SettingsContext &, const SettingsValue &value) {
                         return QString::number(value.integer) + " dB";
                     }});
            };
            constexpr std::array bandDescriptions{"调整超低音的下潜感。",   "调整底鼓和贝斯的力度。",
                                                  "调整低音的饱满度。",     "调整人声和乐器的厚度。",
                                                  "调整中低频的温暖感。",   "调整人声的突出程度。",
                                                  "调整人声咬字的清晰度。", "调整吉他拨弦的锐利感。",
                                                  "调整齿音和镲片的亮度。", "调整高频的空气感。"};
            static_assert(bandDescriptions.size() == DspSettings::frequencies.size());
            for (size_t i = 0; i < bandDescriptions.size(); ++i) {
                const int hz = DspSettings::frequencies[i];
                dspGain(DspSettings::bandKey(hz), "EQ BAND", QString::number(hz) + " Hz",
                        bandDescriptions[i]);
            }
            dspGain("dsp-gain", "PREAMP", "前级增益（正增益自动限幅）", "整体调高或调低音量。");
            dspGain("dsp-low", "BASS", "低音", "调整低频的量感。");
            dspGain("dsp-mid", "MID", "中音", "调整人声与乐器的厚度。");
            dspGain("dsp-high", "TREBLE", "高音", "调整高频亮度。");
            dspChoice("dsp-crossfeed", "CROSSFEED", "耳机串馈", "左右耳混入少量对侧声音，减轻左右分离感。");
            dspChoice("dsp-space", "STEREO FX", "立体声音效", "拓宽左右声场，或加入房间混响。",
                      {{Off, "关闭"}, {"wide", "加宽"}, {"room", "房间混响"}, {"fx", "自定义"}});
            dspChoice("dsp-compressor", "COMPRESSOR", "动态压缩", "压低较响的片段，缩小强弱差距。");
            dspChoice("dsp-limiter", "LIMITER", "限幅器", "抑制突发音量峰值，减少破音。");
            dspChoice("dsp-432", "REFERENCE PITCH", "432 Hz 调音",
                      "将速度降至 432/440，音高随之降低，退出比特完美直通。");
            dspChoice("dsp-bypass", "BYPASS", "旁路处理", "保留设置，暂停全部软件音效。");
#ifndef RHINE_APP_STORE
            add({.id = "dsp-fade",
                 .section = SectionId::Audio,
                 .kind = SettingKind::Stepper,
                 .binding = {.kind = BindingKind::Preference,
                             .preferenceKey = "dsp-fade",
                             .actionPrefix = "setting:dsp-fade:"},
                 .storage = StorageType::Integer,
                 .order = dspOrder++,
                 .titleEn = "FADE",
                 .titleZh = "淡入淡出时长",
                 .description = "调整手动暂停和恢复播放的过渡时长。",
                 .showDescription = true,
                 .restartHint = "下次手动暂停或恢复时生效",
                 .defaultValue = "240",
                 .minimum = 0,
                 .maximum = 1000,
                 .step = 25});
#endif
            dspChoice("dsp-convolver", "CONVOLVER", "启用卷积", "用导入的脉冲响应模拟空间声学特性。");
            add({.id = "dsp-ir-mix",
                 .section = SectionId::Audio,
                 .kind = SettingKind::Stepper,
                 .binding = {.kind = BindingKind::Preference,
                             .preferenceKey = "dsp-ir-mix",
                             .actionPrefix = "setting:dsp-ir-mix:"},
                 .storage = StorageType::Integer,
                 .order = dspOrder++,
                 .titleEn = "IR MIX",
                 .titleZh = "卷积混合",
                 .description = "改变脉冲响应与原声的比例。",
                 .showDescription = true,
                 .restartHint = "播放中自动应用",
                 .defaultValue = "1000",
                 .minimum = 0,
                 .maximum = 1000,
                 .step = 25});
            dspChoice("dsp-protect", "ANTI-CLIPPING", "防止削波", "强制开启限幅器，抑制输出峰值。");
            for (const auto &p : DspSettings::parameters) {
                const QString key = p.key;
                add({.id = key,
                     .section = SectionId::Audio,
                     .kind = SettingKind::Stepper,
                     .binding = {.kind = BindingKind::Preference,
                                 .preferenceKey = key,
                                 .actionPrefix = "setting:" + key + ":"},
                     .storage = StorageType::Integer,
                     .order = dspOrder++,
                     .titleEn = key.mid(4).toUpper(),
                     .titleZh = p.title,
                     .description = p.description,
                     .showDescription = true,
                     .restartHint = QStringLiteral("播放中自动应用"),
                     .defaultValue = QString::number(p.initial),
                     .minimum = p.minimum,
                     .maximum = p.maximum,
                     .step = p.step});
            }
        }
#endif
        add({.id = "official-player",
             .section = SectionId::Preferences,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::External,
                         .action = "music:activate",
                         .actionPrefix = "setting:official-player:"},
             .storage = StorageType::ExternalBool,
             .order = 160,
             .titleEn = "OFFICIAL PLAYER",
             .titleZh = "官方窗口",
             .defaultValue = Off,
             .choices = {{Off, QStringLiteral("尽量保持后台")}, {On, QStringLiteral("播放时显示")}},
             .visible = officialVisible});
        add({.id = "detail-autoplay",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "detail-autoplay",
                         .action = "detail-autoplay",
                         .actionPrefix = "setting:detail-autoplay:"},
             .storage = StorageType::OnOff,
             .order = 130,
             .titleEn = "ENTER AUTOPLAY",
             .titleZh = "进入详情自动播放",
             .defaultValue = Off,
             .defaultTarget = detailAutoplayDefault,
             .choices = onOffChoices()});
        add({.id = "resume-playback",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "resume-playback",
                         .actionPrefix = "setting:resume-playback:"},
             .storage = StorageType::OnOff,
             .order = 135,
             .titleEn = "RESUME PLAYBACK",
             .titleZh = "记住播放进度与状态",
             .description = "退出应用时记录当前播放位置与播放状态，下次启动自动恢复。",
             .showDescription = true,
             .defaultValue = Off,
             .choices = onOffChoices()});
        add({.id = "skip-detail-on-switch",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "skip-detail-on-switch",
                         .action = "skip-detail-on-switch",
                         .actionPrefix = "setting:skip-detail-on-switch:"},
             .storage = StorageType::OnOff,
             .order = 140,
             .titleEn = "KEEP LIST ON SWITCH",
             .titleZh = "切歌不打开详情",
             .description = "播放器切歌时保持在当前列表。",
             .defaultValue = Off,
             .choices = onOffChoices()});
#ifdef RHINE_MUSICKIT
        add({.id = "apple-add-playlist-songs",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "apple-add-playlist-songs",
                         .action = "apple-add-playlist-songs",
                         .actionPrefix = "setting:apple-add-playlist-songs:"},
             .storage = StorageType::OnOff,
             .order = 145,
             .titleEn = "ADD PLAYLIST SONGS",
             .titleZh = "添加播放列表歌曲到资料库",
             .description = "添加到你创建的播放列表的歌曲也将添加到资料库。关闭时不再主动写入资料库"
                            "（REST 追加时仍可能受 Apple Music 服务端策略影响）。",
             .showDescription = true,
             .defaultValue = Off,
             .choices = onOffChoices(),
             .visible = qualityVisible});
        add({.id = "apple-add-favorite-songs",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "apple-add-favorite-songs",
                         .action = "apple-add-favorite-songs",
                         .actionPrefix = "setting:apple-add-favorite-songs:"},
             .storage = StorageType::OnOff,
             .order = 150,
             .titleEn = "ADD FAVORITE SONGS",
             .titleZh = "添加喜爱歌曲到资料库",
             .description = "你喜爱的歌曲也将自动添加到资料库。关闭时仅设为喜爱，不额外写入资料库。",
             .showDescription = true,
             .defaultValue = Off,
             .choices = onOffChoices(),
             .visible = qualityVisible});
#endif
        add({.id = "playback-preset",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::PlaybackPreset, .actionPrefix = "setting:playback-preset:"},
             .order = 80,
             .titleEn = "PRESET",
             .titleZh = "预设",
             .defaultValue = DefaultPlaybackPreset,
             .choices = {{PlaybackFirst, QStringLiteral("播放优先")}, {BrowseFirst, QStringLiteral("浏览优先")}},
             .visible = desktopHudVisible});
        add({.id = "single-play-mode",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "single-play-mode",
                         .action = "single-play-mode",
                         .actionPrefix = "setting:single-play-mode:"},
             .storage = StorageType::AppendReplace,
             .order = 120,
             .titleEn = "PLAYLIST ON PLAY",
             .titleZh = "点击播放单曲",
             .defaultValue = "replace",
             .choices = appendReplaceChoices()});
        add({.id = "archive-disc-action",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "archive-disc-action",
                         .actionPrefix = "setting:archive-disc-action:"},
             .storage = StorageType::Enum,
             .order = 121,
             .titleEn = "DISC CLICK",
             .titleZh = "点唱片的操作",
             .defaultValue = defaultPresetSettingValue(QLatin1String("archive-disc-action")),
             .choices = archiveTrackChoices(),
             .visible = desktopHudVisible,
             .enabled = archiveDiscClickEnabled});
        add({.id = "archive-disc-double-click-action",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "archive-disc-double-click-action",
                         .actionPrefix = "setting:archive-disc-double-click-action:"},
             .storage = StorageType::Enum,
             .order = 122,
             .titleEn = "DISC DOUBLE CLICK",
             .titleZh = "双击唱片的操作",
             .defaultValue = defaultPresetSettingValue(QLatin1String("archive-disc-double-click-action")),
             .choices = {{Off, QStringLiteral("关闭")},
                         {"play", QStringLiteral("播放歌曲")},
                         {"details", QStringLiteral("打开歌曲详情")}},
             .visible = desktopHudVisible});
        add({.id = "archive-enter-action",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "archive-enter-action",
                         .actionPrefix = "setting:archive-enter-action:"},
             .storage = StorageType::Enum,
             .order = 123,
             .titleEn = "ENTER KEY ACTION",
             .titleZh = "Enter 键操作",
             .defaultValue = defaultPresetSettingValue(QLatin1String("archive-enter-action")),
             .choices = {{"details", "打开歌曲详情"}, {"play", "播放歌曲"}},
             .visible = desktopHudVisible});
        add({.id = "archive-arrow-keys",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = ArchiveKeyboard::PreferenceKey,
                         .actionPrefix = "setting:archive-arrow-keys:"},
             .storage = StorageType::Enum,
             .order = 124,
             .titleEn = "ARROW KEY LAYOUT",
             .titleZh = "方向键布局",
             .defaultValue = defaultPresetSettingValue(QLatin1String(ArchiveKeyboard::PreferenceKey)),
             .choices = {{ArchiveKeyboard::VerticalCollectionsValue, QStringLiteral("左右选曲 / 上下换专辑")},
                         {ArchiveKeyboard::VerticalTracksValue, QStringLiteral("上下选曲 / 左右换专辑")}},
             .visible = desktopHudVisible});
        add({.id = "archive-track-key-action",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "archive-track-key-action",
                         .actionPrefix = "setting:archive-track-key-action:"},
             .storage = StorageType::Enum,
             .order = 125,
             .titleEn = "TRACK ARROW KEYS",
             .titleZh = ArchiveKeyboard::DefaultVerticalCollections ? "左右方向键操作" : "上下方向键操作",
             .defaultValue = defaultPresetSettingValue(QLatin1String("archive-track-key-action")),
             .choices = archiveTrackChoices(),
             .visible = desktopHudVisible,
             .title = archiveTrackKeyTitle});
        add({.id = "archive-column-key-action",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "archive-column-key-action",
                         .actionPrefix = "setting:archive-column-key-action:"},
             .storage = StorageType::Enum,
             .order = 126,
             .titleEn = "ALBUM ARROW KEYS",
             .titleZh = ArchiveKeyboard::DefaultVerticalCollections ? "上下方向键操作" : "左右方向键操作",
             .defaultValue = defaultPresetSettingValue(QLatin1String("archive-column-key-action")),
             .choices = {{"preview", QStringLiteral("预览专辑")}, {"play", QStringLiteral("直接切换播放")}},
             .visible = desktopHudVisible,
             .title = archiveColumnKeyTitle});
        add({.id = "archive-wheel-action",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "archive-wheel-action",
                         .actionPrefix = "setting:archive-wheel-action:"},
             .storage = StorageType::Enum,
             .order = 127,
             .titleEn = "MOUSE WHEEL",
             .titleZh = "鼠标滚轮操作",
             .defaultValue = defaultPresetSettingValue(QLatin1String("archive-wheel-action")),
             .choices = archiveTrackChoices(),
             .visible = desktopHudVisible});
        add({.id = "archive-drag-action",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "archive-drag-action",
                         .actionPrefix = "setting:archive-drag-action:"},
             .storage = StorageType::Enum,
             .order = 128,
             .titleEn = "DISC DRAG",
             .titleZh = "拖动唱片的操作",
             .defaultValue = defaultPresetSettingValue(QLatin1String("archive-drag-action")),
             .choices = archiveTrackChoices(),
             .visible = desktopHudVisible});
        add({.id = "lyrics-script",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "lyrics-script",
                         .actionPrefix = "setting:lyrics-script:"},
             .storage = StorageType::Enum,
             .order = 88,
             .titleEn = "LYRIC SCRIPT",
             .titleZh = "歌词字形",
             .description = "统一转换歌词正文与翻译的繁简字形，歌曲信息保持不变。",
             .defaultValue = "original",
             .choices = {{"original", "保持原文"}, {"simplified", "简体"}, {"traditional", "繁体"}}});
        add({.id = "lyrics-font-scale",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "lyrics-font-scale",
                         .actionPrefix = "setting:lyrics-font-scale:"},
             .storage = StorageType::Enum,
             .order = 89,
             .titleEn = "LYRIC FONT SIZE",
             .titleZh = "主歌词字号",
             .description = "调整主歌词页正文与翻译的文字大小。",
             .defaultValue = "100",
             .choices = {{"85", "85%"}, {"100", "100%"}, {"115", "115%"}, {"130", "130%"}},
             .visible = desktopHudVisible});
        add({.id = "lyrics-blur",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "lyrics-blur",
                         .actionPrefix = "setting:lyrics-blur:"},
             .storage = StorageType::OnOff,
             .order = 90,
             .titleEn = "LYRIC BLUR",
             .titleZh = "模糊后续歌词",
             .description = "跟随播放时弱化后续歌词，手动浏览时显示清晰文本。",
             .defaultValue = On,
             .choices = onOffChoices(),
             .visible = desktopHudVisible});
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
        add({.id = "cantonese-spelling",
             .section = SectionId::Playback,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "cantoneseSpelling",
                         .actionPrefix = "setting:cantonese-spelling:"},
             .storage = StorageType::Enum,
             .order = 95,
             .titleEn = "CANTONESE ROMANIZATION",
             .titleZh = "粤语注音拼法",
             .description = "用于主歌词和桌面歌词，例如「你好」可显示为 néih hóu 或 nei⁵ hou²。",
             .defaultValue = "yale",
             .choices = {{"yale", "耶鲁拼音"}, {"jyutping", "粤拼"}}});
#endif
        add({.id = "desktop-lyrics",
             .section = SectionId::Playback,
             .kind = SettingKind::Action,
             .binding = {.kind = BindingKind::Action, .action = "desktop-lyrics:open"},
             .order = 100,
             .titleEn = "DESKTOP LYRICS",
             .titleZh = "桌面歌词",
             .actionLabel = "样式与同步",
             .visible = desktopLyricsVisible});
#ifdef Q_OS_MACOS
        add({.id = "menu-bar-lyrics",
             .section = SectionId::Playback,
             .kind = SettingKind::Action,
             .binding = {.kind = BindingKind::Action, .action = "menu-bar-lyrics:open"},
             .order = 105,
             .titleEn = "MENU BAR LYRICS",
             .titleZh = "菜单栏歌词",
             .actionLabel = "显示与布局"});
#endif
        add({.id = "global-shortcuts-settings",
             .section = SectionId::Playback,
             .kind = SettingKind::Action,
             .binding = {.kind = BindingKind::Action, .action = "shortcuts:open"},
             .order = 110,
             .titleEn = "GLOBAL SHORTCUTS",
             .titleZh = "全局快捷键",
             .description = "自定义后台播放、音量、桌面歌词与主窗口快捷键",
             .showDescription = true,
             .actionLabel = "设置快捷键",
             .visible = [](const SettingsContext &) { return PlatformFeatures::GlobalShortcuts; }});
        add({.id = "archive-shortcuts-settings",
             .section = SectionId::Playback,
             .kind = SettingKind::Action,
             .binding = {.kind = BindingKind::Action, .action = "shortcuts:archive"},
             .order = 111,
             .titleEn = "ARCHIVE SHORTCUTS",
             .titleZh = "资料库快捷键",
             .description = "在资料库中播放选中歌曲、追加到播放队列或设为下一首。",
             .showDescription = true,
             .actionLabel = "设置快捷键",
             .visible = desktopHudVisible});
        add({.id = "debug-mode",
             .section = SectionId::Performance,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "debug-mode",
                         .action = "debug-mode",
                         .actionPrefix = "setting:debug-mode:"},
             .storage = StorageType::OnOff,
             .order = 215,
             .titleEn = "DEBUG MODE",
             .titleZh = "调试模式（原生崩溃诊断）",
             .description = "仅用于排查闪退与卡死；关闭后清空已保存的诊断数据。",
             .restartHint = QStringLiteral("关闭后完全停止底层采集需重启应用"),
             .defaultValue = Off,
             .choices = onOffChoices(),
             .visible = debugModeVisible,
             .enabled = debugModeEnabled});
        add({.id = "archive-mask",
             .section = SectionId::Preferences,
             .kind = SettingKind::Stepper,
             .binding = {.kind = BindingKind::HudState, .actionPrefix = "archive-mask:"},
             .storage = StorageType::HudCachedInt,
             .order = 110,
             .titleEn = "RIGHT MASK",
             .titleZh = "右侧画面遮罩",
             // 出厂默认 0（关闭）：曲库页不压暗右侧画面。
             .defaultValue = "0",
             .minimum = 0,
             .maximum = 100,
             .step = 10,
             .label = archiveMaskLabel});
        add({.id = "graphics-backend",
             .section = SectionId::Rendering,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "graphics-backend",
                         .action = "graphics-backend",
                         .actionPrefix = "setting:graphics-backend:"},
             .storage = StorageType::Enum,
             .order = 100,
#if defined(Q_OS_DARWIN)
             .titleEn = "METAL RENDERER",
             .titleZh = "渲染模式",
#else
             .titleEn = "GRAPHICS BACKEND",
             .titleZh = "图形后端",
             .restartHint = QStringLiteral("重启生效"),
#endif
             .choicesFor = graphicsChoices,
             .enabled = graphicsEnabled,
             .label = [](const SettingsContext &context, const SettingsValue &) {
                 return graphicsBackendLabel(context);
             }});
        add({.id = "gpu-index",
             .section = SectionId::Rendering,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "gpu-index",
                         .actionPrefix = "gpu-index:"},
             .storage = StorageType::Enum,
             .order = 110,
             .titleEn = "GPU",
             .titleZh = "显卡",
             .restartHint = QStringLiteral("重启生效"),
             .choicesFor = gpuChoices,
             .visible = gpuVisible,
             .label = [](const SettingsContext &context, const SettingsValue &) {
                 return gpuIndexLabel(context);
             }});
        add({.id = "vsync",
             .section = SectionId::Rendering,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::HudState, .action = "vsync", .actionPrefix = "setting:vsync:"},
             .storage = StorageType::HudCachedBool,
             .order = 120,
             .titleEn = "V-SYNC",
             .titleZh = "垂直同步",
             .restartHint = QStringLiteral("重启生效"),
             .defaultValue = RhineFg::DefaultVSyncEnabled ? On : Off,
             .choices = onOffChoices(),
             .visible = vsyncVisible});
        add({.id = "render-scale",
             .section = SectionId::Rendering,
             .kind = SettingKind::Stepper,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "render-scale",
                         .actionPrefix = "render-scale:"},
             .storage = StorageType::Integer,
             .order = 130,
             .titleEn = "RENDER SCALE",
             .titleZh = "渲染分辨率",
             .description = QStringLiteral("设定 3D 渲染比例的上限。"),
             .showDescription = true,
             .defaultValue = QString::number(RhineRender::defaultRenderPercent()),
             .steps = {50, 60, 75, 90, 100, 125, 150, 200},
             .label = renderScaleLabel});
        add({.id = "dynamic-resolution",
             .section = SectionId::Rendering,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "dynamic-resolution",
                         .actionPrefix = "setting:dynamic-resolution:"},
             .storage = StorageType::OnOff,
             .order = 135,
             .titleEn = "DYNAMIC RESOLUTION",
             .titleZh = "可变分辨率",
             .description = QStringLiteral("开启后可在运动中降低 3D 渲染分辨率，停稳后恢复上限。"),
             .showDescription = true,
             .defaultValue = On,
             .choices = onOffChoices()});
        add({.id = "aa-mode",
             .section = SectionId::Rendering,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "aa-mode",
                         .actionPrefix = "aa-mode:"},
             .storage = StorageType::Enum,
             .order = 140,
#if defined(Q_OS_DARWIN)
             .titleEn = "METALFX",
             .titleZh = "时域抗锯齿与超分辨率",
#else
             .titleEn = "AA & UPSCALING",
             .titleZh = "抗锯齿与超分辨率",
#endif
             .defaultValue = "off",
             .choicesFor = aaChoices,
             .visible = aaVisible,
             .enabled = aaEnabled,
             .label = aaModeLabel});
        add({.id = "aa-scale",
             .section = SectionId::Rendering,
             .kind = SettingKind::Stepper,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "aa-scale",
                         .actionPrefix = "aa-scale:"},
             .storage = StorageType::Integer,
             .order = 150,
             .titleEn = "AA SCALE",
             .titleZh = "抗锯齿倍率",
             .defaultValue = "125",
             .minimum = 100,
             .maximum = 200,
             .step = 25,
             .visible = aaScaleVisible,
             .label = percentLabel});
        add({.id = "msaa",
             .section = SectionId::Rendering,
             .kind = SettingKind::Stepper,
             .binding = {.kind = BindingKind::Preference, .preferenceKey = "msaa", .actionPrefix = "msaa:"},
             .storage = StorageType::Integer,
             .order = 160,
             .titleEn = "MSAA SAMPLES",
             .titleZh = "多重采样倍率",
             .defaultValue = "4",
             .steps = {2, 4, 8},
             .wrap = true,
             .visible = msaaVisible,
             .label = msaaLabel});
        add({.id = "fsr-quality",
             .section = SectionId::Rendering,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "fsr-quality",
                         .actionPrefix = "fsr-quality:"},
             .storage = StorageType::Enum,
             .order = 170,
             .titleEn = "FSR QUALITY",
             .titleZh = "FSR 档位",
             .defaultValue = "native",
             .choices = fsrChoices(),
             .visible = fsrVisible});
        add({.id = "fsr-sharpness",
             .section = SectionId::Rendering,
             .kind = SettingKind::Stepper,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "fsr-sharpness",
                         .actionPrefix = "fsr-sharpness:"},
             .storage = StorageType::Integer,
             .order = 180,
             .titleEn = "FSR SHARPNESS",
             .titleZh = "FSR 锐化",
             .defaultValue = "50",
             .minimum = 0,
             .maximum = 100,
             .step = 10,
             .visible = fsrVisible,
             .label = percentLabel});

        add({.id = "fg",
             .section = SectionId::Rendering,
             .kind = SettingKind::Choice,
             .binding = {.kind = BindingKind::Preference,
                         .preferenceKey = "fg",
                         .action = "fg",
                         .actionPrefix = "setting:fg:"},
             .storage = StorageType::OnOff,
             .order = 190,
             .titleEn = "FRAME GENERATION",
             .titleZh = "帧生成",
             .defaultValue = Off,
             .choices = onOffChoices(),
             .visible = fgVisible,
             .enabled = fgEnabled,
             .label = fgLabel});

        const struct {
            const char *id;
            const char *action;
            const char *label;
        } projects[] = {
                        {"project-home", "music:project-home", "本项目 / Rhine Music Database"},
#ifdef RHINE_APP_STORE
                        {"project-font", "music:project-font", "本应用使用 HarmonyOS Sans 字体"},
#endif
                        {"project-rhine", "music:project-rhine", "界面原项目 / RhineLabUI"},
                        {"project-lyricsx", "music:project-lyricsx", "歌词参考 / LyricsX"},
                        {"project-lyricskit", "music:project-lyricskit", "格式移植 / LyricsKit"},
                        {"project-lyrimuse", "music:project-lyrimuse", "同步与匹配参考 / Lyrimuse"},
                        {"project-playlistout", "music:project-playlistout", "歌单解析服务 / Playlist Out"}};
        for (int index = 0; index < int(std::size(projects)); ++index) {
            const auto &project = projects[index];
            add({.id = project.id,
                 .section = SectionId::Project,
                 .kind = SettingKind::Link,
                 .binding = {.kind = BindingKind::Action, .action = project.action},
                 .storage = StorageType::None,
                 .order = 10 + index,
                 .titleEn = project.label,
                 .titleZh = project.label,
                 .actionLabel = project.label});
        }
        return list;
    }();
    return values;
}

const QVector<SettingsSection> &sections() {
    static const QVector<SettingsSection> values{
        {SectionId::Provider, 1, 10, "PROVIDER ACCESS", "音乐平台", "provider-card", 160, alwaysVisible},
        {SectionId::Audio, 2, 20, "AUDIO", "音频", {}, 0, alwaysVisible},
        {SectionId::Playback, 3, 30, "PLAYBACK", "播放", {}, 0, alwaysVisible},
        {SectionId::Preferences, 4, 40, "TERMINAL PREFERENCES", "终端偏好", {}, 0, alwaysVisible},
        {SectionId::Rendering, 5, 50, "RENDERING SETTINGS", "渲染设置", {}, 0, alwaysVisible},
        {SectionId::Experimental, 6, 60, "EXPERIMENTAL FEATURES", "实验性功能", "experimental", 120,
         discRotationVisible},
        {SectionId::Storage, 7, 70, "STORAGE", "存储与缓存", "storage", 312, alwaysVisible},
#if RHINE_SENTRY && (defined(Q_OS_MACOS) || defined(Q_OS_WIN))
        {SectionId::Performance, 8, 80, "PERFORMANCE", "性能与诊断", "performance", 436, alwaysVisible},
#elif RHINE_SENTRY
        {SectionId::Performance, 8, 80, "PERFORMANCE", "性能与诊断", "performance", 328, alwaysVisible},
#elif defined(Q_OS_MACOS) || defined(Q_OS_WIN)
        {SectionId::Performance, 8, 80, "PERFORMANCE", "性能与诊断", "performance", 220, alwaysVisible},
#else
        {SectionId::Performance, 8, 80, "PERFORMANCE", "性能与诊断", "performance", 120, alwaysVisible},
#endif
        {SectionId::Footer, 9, 90, "CONFIG", "配置管理", "defaults", 84, alwaysVisible},
#if RHINE_UPDATER
        {SectionId::Update, 10, 100, "SOFTWARE UPDATE", "软件更新", "update", 220, alwaysVisible},
#endif
        {SectionId::Project, 11, 110, "PROJECT", "项目与开源参考", {}, 0, alwaysVisible},
#if RHINE_REHEARSAL
        {SectionId::Rehearsal, 12, 120, "MUSIC STUDIO", "音乐工作室 · 全部歌曲", "rehearsal", 208,
         alwaysVisible},
#endif
    };
    return values;
}

const SettingDescriptor *find(const QString &id) {
    for (const auto &descriptor : descriptors()) {
        if (descriptor.id == id) {
            return &descriptor;
        }
    }
    return nullptr;
}

QVector<SettingChoice> choices(const SettingDescriptor &descriptor, const SettingsContext &context) {
    return descriptor.choicesFor ? descriptor.choicesFor(context) : descriptor.choices;
}

QString resolvedDefault(const SettingDescriptor &descriptor, const SettingsContext &context) {
    return defaultFor(descriptor, context, {});
}

QString defaultPlaybackPreset(bool mobile) {
    return QString::fromLatin1(mobile ? BrowseFirst : PlaybackFirst);
}

QString defaultCaseAppearance(bool ios) {
    return ios ? QStringLiteral("glass") : QStringLiteral("classic");
}

bool isGlassCaseAppearance(const QString &raw) {
    if (raw == QLatin1String("glass")) {
        return true;
    }
    if (raw == QLatin1String("classic")) {
        return false;
    }
    return DefaultGlassCase;
}

QString defaultDetailAutoplay(bool phone) {
    return QString::fromLatin1(phone ? On : Off);
}

bool isDetailAutoplayEnabled(const QString &raw) {
    if (raw == QLatin1String(On)) {
        return true;
    }
    if (raw == QLatin1String(Off)) {
        return false;
    }
    return PlatformFeatures::isIPhone();
}

QString defaultPlaybackPresetValue(const QString &settingId, bool mobile) {
    for (const auto &entry : PlaybackPresetEntries) {
        if (settingId == QLatin1String(entry.id)) {
            return QString::fromLatin1(mobile ? entry.browseValue : entry.playbackValue);
        }
    }
    return {};
}

QVector<QPair<QString, QString>> playbackPresetValues(const QString &preset, const SettingsContext &) {
    const bool browse = preset == QLatin1String(BrowseFirst);
    if (!browse && preset != QLatin1String(PlaybackFirst)) {
        return {};
    }
    QVector<QPair<QString, QString>> values;
    values.reserve(std::size(PlaybackPresetEntries));
    for (const auto &entry : PlaybackPresetEntries) {
        const auto id = QLatin1String(entry.id);
        const auto value = QString::fromLatin1(browse ? entry.browseValue : entry.playbackValue);
        values.append({id, value});
    }
    return values;
}

QString normalize(const SettingDescriptor &descriptor, const SettingsContext &context, const QString &raw) {
    const auto options = choices(descriptor, context);
    const auto fallback = defaultFor(descriptor, context, {});
    const auto firstChoice = options.isEmpty() ? QString() : options.first().value;
    auto hasChoice = [&options](const QString &value) {
        return std::any_of(options.cbegin(), options.cend(),
                           [&value](const SettingChoice &choice) { return choice.value == value; });
    };

    switch (descriptor.storage) {
    case StorageType::OnOff:
        return raw == On || raw == Off ? raw : (fallback.isEmpty() ? QString(Off) : fallback);
    case StorageType::ReducedFull:
        return raw == "reduced" || raw == "full" ? raw : defaultFor(descriptor, context, "full");
    case StorageType::Theme: {
        const bool valid = raw == "light" || raw == "dark" || raw == "system";
        return valid ? raw : defaultFor(descriptor, context, "system");
    }
    case StorageType::TrayQuit:
        return raw == "tray" || raw == "quit" ? raw : defaultFor(descriptor, context, "quit");
    case StorageType::AppendReplace:
        return raw == "append" || raw == "replace" ? raw : defaultFor(descriptor, context, "replace");
    case StorageType::PlayerQuality: {
        if (hasChoice(raw)) {
            return raw;
        }
        return hasChoice(fallback) ? fallback : firstChoice;
    }
    case StorageType::PlayerAlternative:
    case StorageType::ExternalBool:
    case StorageType::HudCachedBool:
    case StorageType::Capability:
    case StorageType::Updater:
        return raw == On || raw == Off ? raw : (fallback.isEmpty() ? QString(Off) : fallback);
    case StorageType::Integer:
    case StorageType::HudCachedInt: {
        bool ok = false;
        auto value = raw.toInt(&ok);
        if (!ok && descriptor.id.startsWith("dsp-band-")) {
            const auto db = raw.toDouble(&ok);
            if (ok && std::isfinite(db)) {
                value = qRound(std::clamp(db, -20., 20.));
            }
        }
        if (descriptor.id == "render-scale") {
            return QString::number(RhineRender::normalizedRenderPercent(ok ? value : 0, 100));
        }
        if (!ok) {
            value = fallback.toInt(&ok);
        }
        if (!ok) {
            value = descriptor.minimum;
        }
        // 只接受固定档位的设置取最近档位。
        if (!descriptor.steps.isEmpty()) {
            return nearestStep(descriptor.steps, value);
        }
        value = std::clamp(value, descriptor.minimum, descriptor.maximum);
        return QString::number(value);
    }
    case StorageType::Enum: {
        auto value = raw;
        // 旧版放大档位沿用 130%，其中 125% 在相邻两档之间取较高档。
        if (descriptor.id == "text-scale" &&
            (value == "125" || value == "150" || value == "175" || value == "200")) {
            value = "130";
        }
        if (descriptor.id == "aa-mode" && (value == "fsr1" || value == "fsr3")) {
            value = "fsr";
        }
        if (descriptor.id == "graphics-backend" && value == "d3d11") {
            value.clear();
        }
        if (hasChoice(value)) {
            return value;
        }
        if (hasChoice(fallback)) {
            return fallback;
        }
        return firstChoice;
    }
    case StorageType::None:
        return raw.isEmpty() ? descriptor.defaultValue : raw;
    }
    return raw;
}

SettingsValue read(const SettingDescriptor &descriptor, const SettingsContext &context) {
    SettingsValue value;
    value.type = descriptor.storage;
    switch (descriptor.binding.kind) {
    case BindingKind::Preference:
        if (context.host) {
            value.raw = context.host->preference(descriptor.binding.preferenceKey);
        }
        // 排障用环境变量覆盖偏好时，开关的“当前值”也要跟着它，否则选“关闭”会被判成无变化。
        if (descriptor.id == QLatin1String("aa-mode") && !qEnvironmentVariableIsEmpty("RHINE_AA_MODE")) {
            value.raw = qEnvironmentVariable("RHINE_AA_MODE");
        } else if (descriptor.id == QLatin1String("render-scale") &&
                   !qEnvironmentVariableIsEmpty("RHINE_RENDER_SCALE")) {
            value.raw = qEnvironmentVariable("RHINE_RENDER_SCALE");
        } else if (descriptor.id == QLatin1String("supersample") &&
                   !qEnvironmentVariableIsEmpty("RHINE_SUPERSAMPLE")) {
            value.raw = qEnvironmentVariable("RHINE_SUPERSAMPLE");
        }
#ifdef Q_OS_DARWIN
        if (descriptor.id == QLatin1String("fg") && !qEnvironmentVariableIsEmpty("RHINE_FG")) {
            value.raw = RhineFg::parseBool(qgetenv("RHINE_FG"), false) ? On : Off;
        }
#endif
        break;
    case BindingKind::HudState:
        if (descriptor.storage == StorageType::Theme) {
            value.raw = context.themeMode;
        } else if (descriptor.storage == StorageType::ReducedFull) {
            value.raw = context.reduced ? "reduced" : "full";
        } else if (descriptor.id == "startup-animation") {
            value.raw = context.startupAnimation ? On : Off;
        } else if (descriptor.id == "vsync") {
            value.raw = context.vsync ? On : Off;
        } else if (descriptor.storage == StorageType::HudCachedInt) {
            value.raw = QString::number(context.archiveMaskStrength);
        }
        break;
    case BindingKind::Player:
        if (context.music) {
            if (descriptor.storage == StorageType::PlayerQuality) {
                value.raw = context.music->player.quality;
            } else if (descriptor.storage == StorageType::PlayerAlternative) {
                value.raw = context.music->player.alternative ? On : Off;
            }
        }
        break;
    case BindingKind::External:
        if (context.host) {
            value.raw = context.host->activates() ? On : Off;
        }
        break;
    case BindingKind::Capability:
    case BindingKind::Updater:
        if (context.host) {
            value.raw = context.host->preference(descriptor.binding.preferenceKey);
        }
        break;
    case BindingKind::PlaybackPreset:
        value.raw = currentPlaybackPreset(context);
        break;
    case BindingKind::Action:
    case BindingKind::CustomSection:
        return value;
    }
#if RHINE_DSP
    if (context.host && descriptor.id.startsWith("dsp-band-")) {
        if (const auto *preset = DspSettings::preset(context.host->preference("dsp-eq"))) {
            for (size_t i = 0; i < DspSettings::frequencies.size(); ++i) {
                if (descriptor.id == DspSettings::bandKey(DspSettings::frequencies[i])) {
                    value.raw = QString::number(preset->db[i]);
                }
            }
        }
    }
#endif
    value.isDefault = value.raw.isEmpty();
    value.canonical = normalize(descriptor, context, value.raw);
    if ((descriptor.id == "aa-mode" && !RhineRender::SupportsRenderUpscaling) ||
        (descriptor.id == "fg" && !RhineRender::SupportsFrameGeneration) ||
        ((descriptor.id == "aa-mode" || descriptor.id == "fg") && usesSupersampling(context))) {
        value.canonical = Off;
    }
    value.boolean = value.canonical == On || value.canonical == "reduced" || value.canonical == "tray" ||
                    value.canonical == "append";
    bool ok = false;
    value.integer = value.canonical.toInt(&ok);
    value.valid = ok || !value.canonical.isEmpty();
    return value;
}

QString displayTitle(const SettingDescriptor &descriptor, const SettingsContext &context) {
    if (descriptor.title) {
        return descriptor.title(context);
    }
    return descriptor.titleZh;
}

QString displayLabel(const SettingDescriptor &descriptor, const SettingsContext &context) {
    return displayLabel(descriptor, context, read(descriptor, context));
}

QString displayLabel(const SettingDescriptor &descriptor, const SettingsContext &context, SettingsValue value) {
    if (descriptor.kind == SettingKind::Action || descriptor.kind == SettingKind::Link) {
        return descriptor.actionLabel;
    }
    if (descriptor.id == "archive-disc-action" && !archiveDiscClickEnabled(context)) {
        value.canonical = QStringLiteral("preview");
    }
    return choiceLabel(descriptor, context, value);
}

bool visible(const SettingDescriptor &descriptor, const SettingsContext &context) {
    return descriptor.visible ? descriptor.visible(context) : true;
}

bool enabled(const SettingDescriptor &descriptor, const SettingsContext &context) {
    return descriptor.enabled ? descriptor.enabled(context) : true;
}

QString switchTarget(const SettingDescriptor &descriptor, const SettingsContext &context) {
    const auto value = read(descriptor, context);
    const auto options = choices(descriptor, context);
    if (options.size() >= 2) {
        int index = 0;
        for (int choice = 0; choice < options.size(); ++choice) {
            if (options.at(choice).value == value.canonical) {
                index = choice;
                break;
            }
        }
        return options.at((index + 1) % options.size()).value;
    }
    switch (descriptor.storage) {
    case StorageType::ReducedFull:
        return value.canonical == "reduced" ? "full" : "reduced";
    case StorageType::TrayQuit:
        return value.canonical == "tray" ? "quit" : "tray";
    case StorageType::AppendReplace:
        return value.canonical == "append" ? "replace" : "append";
    default:
        return value.canonical == On ? Off : On;
    }
}

QString nextValue(const SettingDescriptor &descriptor, const SettingsContext &context, int direction) {
    const auto value = read(descriptor, context);
    if (descriptor.kind == SettingKind::Choice) {
        const auto options = choices(descriptor, context);
        if (options.isEmpty()) {
            return value.canonical;
        }
        int index = 0;
        for (int choice = 0; choice < options.size(); ++choice) {
            if (options.at(choice).value == value.canonical) {
                index = choice;
                break;
            }
        }
        index = std::clamp(index + direction, 0, int(options.size()) - 1);
        return options.at(index).value;
    }
    if (descriptor.kind == SettingKind::Stepper || descriptor.kind == SettingKind::Slider) {
        if (!descriptor.steps.isEmpty()) {
            const auto first = descriptor.steps.cbegin();
            const auto last = descriptor.steps.cend();
            const auto current = std::lower_bound(first, last, value.integer);
            int index = int(current - first);
            // 自定义渲染比例可能落在两档之间，增加时选上档，减少时选下档。
            if (direction > 0 && current != last && *current != value.integer) {
                --index;
            }
            const auto count = int(descriptor.steps.size());
            index = descriptor.wrap ? (index + direction + count) % count
                                    : std::clamp(index + direction, 0, count - 1);
            return QString::number(descriptor.steps.at(index));
        }
        const auto next = value.integer + direction * std::max(1, descriptor.step);
        return QString::number(std::clamp(next, descriptor.minimum, descriptor.maximum));
    }
    return value.canonical;
}

QStringList validateRegistry() {
    QStringList errors;
    QSet<QString> ids;
    QSet<QString> actions;
    QSet<int> sectionIds;
    for (const auto &section : sections()) {
        if (sectionIds.contains(int(section.id))) {
            errors.append("重复的分区 id: " + QString::number(int(section.id)));
        }
        sectionIds.insert(int(section.id));
        if (section.titleEn.isEmpty() || section.number <= 0) {
            errors.append("分区缺少标题或编号: " + section.titleEn);
        }
    }
    for (const auto &descriptor : descriptors()) {
        const auto prefix = descriptor.id + ": ";
        if (descriptor.id.isEmpty() || ids.contains(descriptor.id)) {
            errors.append("空或重复的 descriptor id: " + descriptor.id);
        }
        ids.insert(descriptor.id);
        if (!sectionIds.contains(int(descriptor.section))) {
            errors.append(prefix + "引用了不存在的分区");
        }
        if (descriptor.titleEn.isEmpty() || descriptor.titleZh.isEmpty()) {
            errors.append(prefix + "缺少标题");
        }
        if (descriptor.binding.kind == BindingKind::Preference &&
            !Host::isPreferenceKey(descriptor.binding.preferenceKey)) {
            errors.append(prefix +
                          "偏好 key 不在 Host::preferenceKeys() 中: " + descriptor.binding.preferenceKey);
        }
        if (descriptor.binding.kind == BindingKind::Action && descriptor.binding.action.isEmpty()) {
            errors.append(prefix + "Action 缺少 action");
        }
        if ((descriptor.kind == SettingKind::Choice || descriptor.kind == SettingKind::Stepper ||
             descriptor.kind == SettingKind::Slider) &&
            descriptorAction(descriptor).isEmpty()) {
            errors.append(prefix + "可编辑控件缺少 action/actionPrefix");
        }
        const auto action = descriptorAction(descriptor);
        if (!action.isEmpty()) {
            if (actions.contains(action)) {
                errors.append(prefix + "重复的 action: " + action);
            }
            actions.insert(action);
        }
        QSet<QString> choiceValues;
        for (const auto &choice : descriptor.choices) {
            if (choice.value.isEmpty() || choiceValues.contains(choice.value)) {
                errors.append(prefix + "选项值为空或重复: " + choice.value);
            }
            choiceValues.insert(choice.value);
        }
        if (!descriptor.choices.isEmpty() && !descriptor.defaultValue.isEmpty() &&
            !choiceValues.contains(descriptor.defaultValue)) {
            errors.append(prefix + "默认值不在静态选项中: " + descriptor.defaultValue);
        }
        if (descriptor.minimum > descriptor.maximum) {
            errors.append(prefix + "minimum 大于 maximum");
        }
        if (descriptor.step < 0) {
            errors.append(prefix + "step 为负数");
        }
        if (!descriptor.steps.isEmpty()) {
            auto steps = descriptor.steps;
            if (!std::is_sorted(steps.cbegin(), steps.cend())) {
                errors.append(prefix + "steps 未排序");
            }
            if (!descriptor.defaultValue.isEmpty() &&
                !std::any_of(steps.cbegin(), steps.cend(), [&descriptor](int step) {
                    return QString::number(step) == descriptor.defaultValue;
                })) {
                errors.append(prefix + "默认值不在 steps 中");
            }
        }
    }
    return errors;
}
}
