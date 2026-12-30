cmake_minimum_required(VERSION 3.24)
if(CMAKE_HOST_APPLE AND (NOT CMAKE_SYSTEM_NAME OR CMAKE_SYSTEM_NAME STREQUAL "Darwin")
   AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "14.4")
endif()
# 正式版本在构建前注入；开发版仅保留系统资源所需的数字占位。
set(RHINE_VERSION
    "0.0.0"
    CACHE STRING "Application release version")
option(RHINE_RELEASE_BUILD "Build a versioned public release" OFF)
if(NOT RHINE_VERSION MATCHES "^(0|[1-9][0-9]*)[.](0|[1-9][0-9]*)[.](0|[1-9][0-9]*)$")
    message(FATAL_ERROR "RHINE_VERSION must use major.minor.patch")
endif()
project(
    RhineMusicDatabase
    VERSION ${RHINE_VERSION}
    # C is required by the vendored glslang/SPIRV-Tools that compiles the FidelityFX shader permutations at
    # build time.
    LANGUAGES CXX C)
include(cmake/Distribution.cmake)
option(RHINE_ECHO_SIREN_TEST "Enable the native Siren source in local Echo test builds" OFF)
if(RHINE_ECHO_SIREN_TEST AND (NOT IOS OR NOT RHINE_DISTRIBUTION STREQUAL "appstore" OR RHINE_RELEASE_BUILD))
    message(FATAL_ERROR "Siren test mode requires a non-release Echo build")
endif()
if(NOT RHINE_DISTRIBUTION STREQUAL "appstore")
    add_compile_definitions(RHINE_ENABLE_D3D12_BACKEND=$<BOOL:${RHINE_ENABLE_D3D12_BACKEND}>)
endif()
if(RHINE_DISTRIBUTION STREQUAL "appstore")
    if(IOS)
        set(RHINE_IOS_BUNDLE_ID "top.mikequ.rhinemusic" CACHE STRING "App Store bundle identifier")
        set(RHINE_APPLICATION_ID "${RHINE_IOS_BUNDLE_ID}")
    else()
        set(RHINE_MAC_BUNDLE_ID "top.mikequ.rhinemusic" CACHE STRING "Mac App Store bundle identifier")
        set(RHINE_APPLICATION_ID "${RHINE_MAC_BUNDLE_ID}")
    endif()
else()
    set(RHINE_APPLICATION_ID "rhine.music.database")
endif()
set(RHINE_IN_PROCESS_PLAYBACK OFF)
if(IOS OR RHINE_DISTRIBUTION STREQUAL "appstore")
    set(RHINE_IN_PROCESS_PLAYBACK ON)
endif()
if(IOS)
    set(RHINE_MOBILE_PLATFORM TRUE)
else()
    set(RHINE_MOBILE_PLATFORM FALSE)
endif()
find_package(Git QUIET)
set(RHINE_COMMIT_SHA "unknown")
set(RHINE_COMMIT_TITLE "未知提交")
if(GIT_FOUND)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" log -1 --format=%h --abbrev=12
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE commitSha
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" -c i18n.logOutputEncoding=UTF-8 log -1 --format=%s
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE commitTitle
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET ENCODING UTF-8)
    if(commitSha AND commitTitle)
        set(RHINE_COMMIT_SHA "${commitSha}")
        set(RHINE_COMMIT_TITLE "${commitTitle}")
    endif()
endif()
# 提交标题可能包含引号和反斜杠，写入生成头文件前先转义 C++ 字符串。
string(REPLACE "\\" "\\\\" RHINE_COMMIT_TITLE "${RHINE_COMMIT_TITLE}")
string(REPLACE "\"" "\\\"" RHINE_COMMIT_TITLE "${RHINE_COMMIT_TITLE}")
configure_file(Qt/BuildIdentity.h.in "${CMAKE_CURRENT_BINARY_DIR}/BuildIdentity.h" @ONLY)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
find_package(
    Qt6 6.12 REQUIRED
    COMPONENTS Core
               Gui
               Qml
               Quick
               Network
               Concurrent
               ShaderTools
               Multimedia)
if(WIN32 OR (APPLE AND NOT IOS) OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Qt6 6.12 REQUIRED COMPONENTS Widgets)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # MPRIS：Linux 桌面媒体控件通过会话 D-Bus 发现播放器。
    find_package(Qt6 6.12 REQUIRED COMPONENTS DBus)
endif()
if(NOT TARGET Qt6::GuiPrivate)
    find_package(Qt6GuiPrivate REQUIRED)
endif()
if(NOT TARGET Qt6::MultimediaPrivate)
    find_package(Qt6MultimediaPrivate REQUIRED)
endif()
if(RHINE_ENABLE_SQL_CACHE)
    find_package(Qt6Sql 6.12 QUIET)
endif()
set(RHINE_SQL_CACHE OFF)
if(RHINE_ENABLE_SQL_CACHE AND TARGET Qt6::Sql AND TARGET Qt6::QSQLiteDriverPlugin)
    set(RHINE_SQL_CACHE ON)
endif()
# 缓存升级可能早于插件发现，或发生在插件卸载后。与桥接层共用历史来源规则。
set(RHINE_PLAYBACK_MIGRATION "${CMAKE_CURRENT_SOURCE_DIR}/MusicBridge/plugins/sdk/legacy-playback.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${RHINE_PLAYBACK_MIGRATION}")
file(READ "${RHINE_PLAYBACK_MIGRATION}" RHINE_PLAYBACK_MIGRATION_JSON)
string(JSON RHINE_LEGACY_CACHE_PROVIDER GET "${RHINE_PLAYBACK_MIGRATION_JSON}" provider)
set_property(SOURCE Qt/src/storage/AudioCacheStore.cpp APPEND PROPERTY COMPILE_DEFINITIONS
             "RHINE_LEGACY_CACHE_PROVIDER=\"${RHINE_LEGACY_CACHE_PROVIDER}\"")
qt_policy(SET QTP0001 NEW)
qt_policy(SET QTP0004 NEW)
# 标签读取
include(FetchContent)
set(BUILD_TESTING
    OFF
    CACHE BOOL "" FORCE)
set(BUILD_BINDINGS
    OFF
    CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS
    OFF
    CACHE BOOL "" FORCE)
FetchContent_Declare(
    utfcpp
    URL "${CMAKE_CURRENT_SOURCE_DIR}/vendor/utfcpp/utfcpp-4.0.6.tar.gz"
    URL_HASH SHA256=6920a6a5d6a04b9a89b2a89af7132f8acefd46e0c2a7b190350539e9213816c0)
FetchContent_MakeAvailable(utfcpp)
set(utf8cpp_INCLUDE_DIR
    "${utfcpp_SOURCE_DIR}/source"
    CACHE PATH "" FORCE)
FetchContent_Declare(
    taglib
    URL "${CMAKE_CURRENT_SOURCE_DIR}/vendor/taglib/taglib-2.1.1.tar.gz"
    URL_HASH SHA256=bd57924496a272322d6f9252502da4e620b6ab9777992e8934779ebd64babd6e)
FetchContent_MakeAvailable(taglib)
# AMD FidelityFX（FSR3 组件 + Vulkan 后端，DX12 仅在 Windows 下接入）。 SDK 目标由 RhineMusicDatabase 链接，见文件末尾的
# FidelityFX::SDK 段。
if(RHINE_ENABLE_FIDELITYFX)
    include(cmake/FidelityFX.cmake)
endif()
# 仅需 Qt Core 的插件包、市场元数据和事务逻辑。
set(RHINE_PLUGIN_CORE_SOURCES
    Qt/src/PluginInstaller.cpp
    Qt/src/PluginInstaller.h
    Qt/src/PluginPackage.cpp
    Qt/src/PluginPackage.h
    Qt/src/PluginMarketRelease.h
    Qt/src/PluginMarketSource.cpp
    Qt/src/PluginMarketSource.h)
# 桌面播放服务与 iOS 进程内播放共用。此层不依赖 HUD、Qt Quick 或渲染资源。
if(RHINE_DISTRIBUTION STREQUAL "appstore")
    set(RHINE_INSTALL_SESSION_SOURCE Qt/src/HostPluginsDisabled.cpp)
else()
    set(RHINE_INSTALL_SESSION_SOURCE Qt/src/HostPlugins.cpp)
endif()

set(RHINE_PLAYBACK_SOURCES
    ${RHINE_PLUGIN_CORE_SOURCES}
    Qt/src/AppIdentity.cpp
    Qt/src/AppIdentity.h
    Qt/src/PlaybackCapabilities.h
    Qt/src/PlaybackSourcePolicy.h
    Qt/src/AudioPlayer.cpp
    Qt/src/AudioPlayer.h
    Qt/src/AudioSpectrum.cpp
    Qt/src/AudioSpectrum.h
    Qt/src/HttpAudioStream.cpp
    Qt/src/HttpAudioStream.h
    Qt/src/AudioCacheSession.cpp
    Qt/src/AudioCacheSession.h
    Qt/src/AudioCacheDevice.cpp
    Qt/src/AudioCacheDevice.h
    Qt/src/LocalAudioCacheProxy.cpp
    Qt/src/LocalAudioCacheProxy.h
    Qt/src/PlaybackDiagnostics.cpp
    Qt/src/PlaybackDiagnostics.h
    Qt/src/AppStorage.cpp
    Qt/src/AppStorage.h
    Qt/src/PlaybackConnection.cpp
    Qt/src/PlaybackConnection.h
    Qt/src/Host.cpp
    Qt/src/Host.h
    Qt/src/SearchArtwork.cpp
    Qt/src/SearchArtwork.h
    Qt/src/MusicApi.cpp
    Qt/src/MusicApi.h
    Qt/src/ProviderRegistry.cpp
    Qt/src/ProviderRegistry.h
    Qt/src/AccountService.cpp
    Qt/src/AccountService.h
    Qt/src/MusicProviders.cpp
    Qt/src/MusicProviders.h
    Qt/src/PluginService.cpp
    Qt/src/PluginService.h
    ${RHINE_INSTALL_SESSION_SOURCE}
    Qt/src/PluginControl.cpp
    Qt/src/PluginControl.h
    Qt/src/LyricsController.cpp
    Qt/src/LyricsController.h
    Qt/src/MusicPlayer.cpp
    Qt/src/MusicPlayer.h
    Qt/src/PlaybackQueue.cpp
    Qt/src/PlaybackQueue.h
    Qt/src/PlaybackReporter.cpp
    Qt/src/PlaybackReporter.h
    Qt/src/storage/StorageCoordinator.cpp
    Qt/src/storage/StorageCoordinator.h
    Qt/src/storage/AudioCacheStore.cpp
    Qt/src/storage/AudioCacheStore.h
    Qt/src/storage/CacheManager.cpp
    Qt/src/storage/CacheManager.h
    Qt/src/storage/CacheDatabase.cpp
    Qt/src/storage/CacheDatabase.h
    Qt/src/Platform.cpp
    vendor/qrcodegen/qrcodegen.cpp)
# 资料库、场景状态和原生 HUD 由应用及回归共用。
set(RHINE_CORE_SOURCES
    Qt/src/DiscGeometry.cpp
    Qt/src/DiscGeometry.h
    Qt/src/ProcessMetrics.cpp
    Qt/src/ProcessMetrics.h
    Qt/src/NativeCards.cpp
    Qt/src/NativeCards.h
    Qt/src/NativePicking.cpp
    Qt/src/NativePicking.h
    Qt/src/UiMotion.cpp
    Qt/src/UiMotion.h
    Qt/src/CommentsController.cpp
    Qt/src/CommentsController.h
    Qt/src/MusicSession.cpp
    Qt/src/storage/RenderCacheStorage.cpp
    Qt/src/storage/RenderCacheStorage.h
    Qt/src/MusicData.cpp
    Qt/src/MusicData.h
    Qt/src/LocalMusicLibrary.cpp
    Qt/src/LocalMusicLibrary.h
    Qt/src/LocalCollections.cpp
    Qt/src/LocalCollections.h
    Qt/src/MusicLocal.cpp
    Qt/src/MusicSiren.cpp
    Qt/src/NativeHudLocal.cpp
    Qt/src/MusicLibrary.cpp
    Qt/src/MusicSearch.cpp
    Qt/src/MusicArchive.cpp
    Qt/src/MusicLibrary.h
    Qt/src/MusicGrouping.h
    Qt/src/NativeHud.h
    Qt/src/ResponsiveHudCanvas.cpp
    Qt/src/ResponsiveHudCanvas.h
    Qt/src/ResponsiveLyrics.cpp
    Qt/src/LyricPronunciation.cpp
    Qt/src/LyricPronunciation.h
    Qt/src/ResponsiveComments.cpp
    Qt/src/ResponsiveHudPages.cpp
    Qt/src/ResponsiveHudQueue.cpp
    Qt/src/ResponsiveSettings.cpp
    Qt/src/ResponsiveHudContent.cpp
    Qt/src/ResponsiveHudContent.h
    Qt/src/ResponsiveHudLayout.cpp
    Qt/src/ResponsiveHudLayout.h
    Qt/src/NativeHud.cpp
    Qt/src/NativeHudController.cpp
    Qt/src/NativeHudOnboarding.cpp
    Qt/src/UiSoundFeedback.cpp
    Qt/src/UiSoundFeedback.h
    Qt/src/NativeHudMusic.cpp
    Qt/src/NativeHudPlaylist.cpp
    Qt/src/NativeHudInput.cpp
    Qt/src/NativeHudDetail.cpp
    Qt/src/NativeHudComments.cpp
    Qt/src/SongDetailCard.cpp
    Qt/src/hud/HudTheme.cpp
    Qt/src/hud/themes/rhine/RhineTheme.cpp
    Qt/src/hud/themes/glass/GlassTheme.cpp
    Qt/src/CollectionDetailCard.cpp
    Qt/src/NativeHudPlayer.cpp
    Qt/src/SleepTimerController.h
    Qt/src/SleepTimerController.cpp
    Qt/src/PlayerBar.h
    Qt/src/PlaybackQueueCard.h
    Qt/src/PlaybackQueueCard.cpp
    Qt/src/AudioCacheCard.h
    Qt/src/AudioCacheCard.cpp
    Qt/src/NativeHudAudioCache.cpp
    Qt/src/PlayerBar.cpp
    Qt/src/GlassPlayerBar.cpp
    Qt/src/NativeHudLibrary.cpp
    Qt/src/NativeHudSearch.cpp
    Qt/src/NativeHudSearchBrowse.cpp
    Qt/src/NativeHudDiscover.cpp
    Qt/src/SettingsSchema.cpp
    Qt/src/SettingsSchema.h
    Qt/src/SettingsCard.cpp
    Qt/src/SettingsCard.h
    Qt/src/NativeHudSettings.cpp
    Qt/src/NativeHudDesktopLyrics.cpp
    Qt/src/DesktopLyricsLayout.cpp
    Qt/src/DesktopLyricsLayout.h
    Qt/src/DesktopLyricsAppearance.cpp
    Qt/src/DesktopLyricsAppearance.h
    Qt/src/DesktopLyricsSettingsPage.cpp
    Qt/src/DesktopLyricsSettingsPage.h
    Qt/src/GlobalShortcuts.cpp
    Qt/src/GlobalShortcuts.h
    Qt/src/NativeHudShortcuts.cpp
    Qt/src/HudScroll.h
    Qt/src/DiscoverMusicCard.cpp
    Qt/src/DiscoverArtwork.cpp
    Qt/src/NativeHudModal.cpp
    Qt/src/NativeHudBoot.cpp
    Qt/src/SceneTypes.h
    Qt/src/SceneAppearance.h
    Qt/src/SceneAppearance.cpp
    Qt/src/NativeApplication.h
    Qt/src/NativeApplication.cpp
    Qt/src/NativeScene.h
    Qt/src/NativeScene.cpp
    Qt/src/NativeSceneUpdate.cpp
    Qt/src/NativeSceneCamera.cpp
    Qt/src/NativeSceneFrame.cpp
    Qt/src/NativeSceneInput.cpp
    Qt/src/NativeViewer.h
    Qt/src/NativeViewer.cpp
    Qt/src/SceneMath.h
    Qt/src/SceneMath.cpp
    Qt/src/SceneDrag.h
    Qt/src/SceneDrag.cpp
    Qt/src/SceneMotion.h
    Qt/src/SceneMotion.cpp
    Qt/src/BootTimeline.cpp
    Qt/src/MusicDirectory.cpp
    Qt/src/MusicAccount.cpp
    Qt/src/MusicMutation.cpp
    Qt/src/MusicSearchBrowse.cpp
    Qt/src/MusicSearchBrowse.h
    Qt/src/MusicDiscover.cpp
    Qt/src/MusicDiscover.h
    Qt/src/DeferredWindowTransition.cpp
    Qt/src/DeferredWindowTransition.h
    Qt/src/ArchiveTextureWorker.cpp
    Qt/src/ArchiveTextureWorker.h
    Qt/src/DiscLabelCache.cpp
    Qt/src/DiscLabelCache.h
    Qt/src/Glyphs.cpp
    Qt/src/Glyphs.h)
if(RHINE_DISTRIBUTION STREQUAL "appstore")
    list(REMOVE_ITEM RHINE_CORE_SOURCES Qt/src/NativeHudBoot.cpp Qt/src/BootTimeline.cpp)
    list(APPEND RHINE_CORE_SOURCES Qt/src/BootDisabled.cpp)
endif()
# 只有窗口应用持有呈现后端、帧生成及应用自测入口。
set(RHINE_APP_SOURCES
    Qt/src/FrameProfiler.cpp
    Qt/src/FrameProfiler.h
    Qt/tests/NativeHostChecks.cpp
    Qt/tests/NativeMusicChecks.cpp
    Qt/tests/SessionChecks.cpp
    Qt/src/Icon.cpp
    Qt/src/main.cpp
    Qt/src/Engine.cpp
    Qt/src/Engine.h
    Qt/src/Hud.cpp
    Qt/src/Hud.h
    Qt/src/LyricsBackdrop.cpp
    Qt/src/LyricsBackdrop.h
    Qt/src/RhiScene.cpp
    Qt/src/RhiScene.h
    Qt/src/render/MotionPass.cpp
    Qt/src/render/MotionPass.h
    Qt/src/render/RenderModePolicy.h
    Qt/src/render/SceneLayerHost.cpp
    Qt/src/render/SceneLayerHost.h
    Qt/src/render/PresentationWindow.cpp
    Qt/src/render/PresentationWindow.h
    Qt/src/fg/FgBackend.cpp
    Qt/src/fg/FgBackend.h
    Qt/src/fg/FgConfig.h
    Qt/src/render/PresentationBackend.h
    Qt/src/render/RhiPresentationBackend.cpp
    Qt/src/render/PresentationShell.cpp
    Qt/src/render/PresentationShell.h
    Qt/src/render/ArchiveTextReveal.h)
if(APPLE)
    list(APPEND RHINE_APP_SOURCES Qt/src/render/SceneTransformHistory.h
         Qt/src/render/MetalFramePresentation.h Qt/src/render/MetalFrameQueue.h)
endif()
if(RHINE_SCENE_POST_PROCESS)
    list(APPEND RHINE_APP_SOURCES
         Qt/src/render/ScenePostProcess.cpp Qt/src/render/ScenePostProcess.h
         Qt/src/fsr/Fsr3Backend.cpp Qt/src/fsr/Fsr3Backend.h)
endif()
if(RHINE_ENABLE_REHEARSAL)
    if(RHINE_MOBILE_PLATFORM OR NOT CMAKE_SYSTEM_NAME MATCHES "^(Windows|Linux|Darwin)$")
        message(FATAL_ERROR "Music Studio is desktop-only")
    endif()
    # Only the desktop GUI and its regression tests carry the worker. No Python
    # interpreter, numerical libraries or models are required at build time.
    function(rhine_rehearsal_resources target)
        set(base "${CMAKE_CURRENT_SOURCE_DIR}/rehearsal")
        if(WIN32)
            target_sources(${target} PRIVATE Qt/src/RehearsalAdapters.h)
            target_link_libraries(${target} PRIVATE dxgi)
        endif()
        file(GLOB worker_files CONFIGURE_DEPENDS
            "${base}/polytrack/*.py" "${base}/requirements*.txt" "${base}/licenses/*.txt")
        qt_add_resources(${target} "${target}_worker"
            PREFIX "/rehearsal" BASE "${base}" FILES
            ${worker_files} "${base}/__init__.py" "${base}/worker.py" "${base}/runtime.py" "${base}/bootstrap.json"
            "${base}/THIRD_PARTY.md" "${base}/polytrack/player.html" "${base}/polytrack/demucs6.graph")
    endfunction()
    set(RHINE_REHEARSAL_SOURCES
        Qt/src/RehearsalAudio.h Qt/src/RehearsalAudio.cpp
        Qt/src/RehearsalBand.h Qt/src/RehearsalBand.cpp
        Qt/src/RehearsalController.h Qt/src/RehearsalController.cpp
        Qt/src/RehearsalEngine.h Qt/src/RehearsalEngine.cpp
        Qt/src/RehearsalFiles.h
        Qt/src/RehearsalQueue.h Qt/src/RehearsalQueue.cpp
        Qt/src/RehearsalSource.h Qt/src/RehearsalSource.cpp)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        list(APPEND RHINE_REHEARSAL_SOURCES Qt/src/AppleTransitionMedia.cpp)
    endif()
    list(APPEND RHINE_APP_SOURCES ${RHINE_REHEARSAL_SOURCES})
endif()
if(RHINE_DISTRIBUTION STREQUAL "appstore")
    list(REMOVE_ITEM RHINE_PLAYBACK_SOURCES ${RHINE_PLUGIN_CORE_SOURCES} Qt/src/PluginService.cpp Qt/src/PluginControl.cpp)
    list(REMOVE_ITEM RHINE_APP_SOURCES Qt/tests/NativeHostChecks.cpp Qt/tests/NativeMusicChecks.cpp Qt/tests/SessionChecks.cpp)
endif()
if(WIN32)
    list(APPEND RHINE_APP_SOURCES Qt/tests/Issue271ShellChecks.cpp)
endif()
list(TRANSFORM RHINE_APP_SOURCES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
if(APPLE)
    enable_language(OBJCXX)
    set(CMAKE_OBJCXX_STANDARD 20)
endif()
if(RHINE_ENABLE_DSP)
    include(cmake/RhineDsp.cmake)
endif()
# PCM output is shared by the playback service and hardware-independent regressions.
add_library(
    RhineAudioOutput STATIC Qt/src/AudioOutputFormat.cpp Qt/src/AudioOutputFormat.h Qt/src/AudioResampler.cpp
                            Qt/src/AudioResampler.h Qt/src/AudioPcmOutput.cpp Qt/src/AudioPcmOutput.h)
target_include_directories(RhineAudioOutput PUBLIC Qt/src)
target_compile_definitions(RhineAudioOutput PUBLIC RHINE_DSP=$<BOOL:${RHINE_ENABLE_DSP}>)
target_link_libraries(RhineAudioOutput PUBLIC Qt6::Core Qt6::Multimedia)
if(IOS)
    target_sources(RhineAudioOutput PRIVATE Qt/src/AudioOutputFormatIOS.mm)
    target_link_libraries(RhineAudioOutput PRIVATE "-framework AVFAudio")
elseif(APPLE)
    target_link_libraries(RhineAudioOutput PRIVATE "-framework CoreAudio")
elseif(WIN32)
    target_sources(RhineAudioOutput PRIVATE Qt/src/WindowsAudioOutput.cpp)
    target_link_libraries(RhineAudioOutput PRIVATE ole32 uuid avrt)
    if(RHINE_ENABLE_DSP)
        target_sources(RhineAudioOutput PRIVATE Qt/src/WindowsDsp.cpp)
        target_link_libraries(RhineAudioOutput PRIVATE RhineDsp)
    endif()
endif()
if(MSVC)
    target_compile_options(RhineAudioOutput PRIVATE /utf-8)
endif()
set(RHINE_SYSTEM_CORE RhineCore)
if(RHINE_IN_PROCESS_PLAYBACK)
    list(APPEND RHINE_CORE_SOURCES ${RHINE_PLAYBACK_SOURCES})
else()
    add_library(RhinePlaybackCore STATIC ${RHINE_PLAYBACK_SOURCES})
    target_include_directories(
        RhinePlaybackCore
        PUBLIC Qt/src
        PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" vendor/qrcodegen)
    target_compile_definitions(
        RhinePlaybackCore
        PUBLIC RHINE_APPLICATION_ID="${RHINE_APPLICATION_ID}" RHINE_VERSION="${PROJECT_VERSION}"
               RHINE_RELEASE_BUILD=$<BOOL:${RHINE_RELEASE_BUILD}>)
    target_link_libraries(
        RhinePlaybackCore
        PUBLIC RhineAudioOutput Qt6::Core Qt6::Gui Qt6::Network Qt6::Concurrent Qt6::Multimedia
               $<$<PLATFORM_ID:Linux>:Qt6::DBus>
        PRIVATE Qt6::MultimediaPrivate)
    if(MSVC)
        target_compile_options(RhinePlaybackCore PRIVATE /utf-8)
    endif()
    set(RHINE_SYSTEM_CORE RhinePlaybackCore)
endif()
add_library(RhineCore STATIC ${RHINE_CORE_SOURCES})
if(RHINE_DISTRIBUTION STREQUAL "appstore")
    target_compile_definitions(RhineCore PUBLIC RHINE_APP_STORE=1)
    if(RHINE_ECHO_SIREN_TEST)
        target_sources(RhineCore PRIVATE Qt/src/EchoSiren.cpp)
        target_compile_definitions(RhineCore PUBLIC RHINE_ECHO_SIREN_TEST=1)
    endif()
endif()
if(RHINE_ENABLE_DSP)
    target_sources(RhineCore PRIVATE Qt/src/AcousticTuning.cpp Qt/src/AcousticTuning.h
                                    Qt/src/AutoEq.cpp Qt/src/AutoEq.h)
    qt_add_resources(RhineCore "rhine_autoeq" PREFIX "/autoeq" BASE "vendor/flick/autoeq"
        FILES vendor/flick/autoeq/autoeq_catalog.json vendor/flick/autoeq/index.md vendor/flick/autoeq/LICENSE)
endif()
target_compile_definitions(${RHINE_SYSTEM_CORE} PUBLIC RHINE_REHEARSAL=$<BOOL:${RHINE_ENABLE_REHEARSAL}>)
if(RHINE_ENABLE_SENTRY)
    target_sources(${RHINE_SYSTEM_CORE} PRIVATE Qt/src/MusicPlayerTelemetry.cpp)
endif()
target_compile_definitions(${RHINE_SYSTEM_CORE} PUBLIC RHINE_UPDATER=$<BOOL:${RHINE_ENABLE_UPDATER}>)
if(RHINE_ENABLE_UPDATER)
    target_sources(RhineCore PRIVATE Qt/src/AppUpdater.cpp Qt/src/AppUpdater.h)
endif()
qt_add_resources(RhineCore "rhine_avatar" PREFIX "/icons" BASE "Assets/icons" FILES Assets/icons/icon-256.png)
qt_add_resources(RhineCore "rhine_hud" PREFIX "/hud" BASE "Assets/hud" FILES
    Assets/hud/quality-disc.png Assets/hud/search-genres.png Assets/hud/search-genres-extra.png
    Assets/hud/search-scenes.png Assets/hud/search-podcasts.png)
if(APPLE AND NOT IOS)
    target_sources(RhineCore PRIVATE Qt/src/MacMenuBar.cpp Qt/src/MacMenuBar.h
                                     Qt/src/MacMenuBarSettings.h Qt/src/NativeHudMenuBarLyrics.cpp)
endif()
target_include_directories(
    RhineCore
    PUBLIC Qt/src
    PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" vendor/qrcodegen "${taglib_SOURCE_DIR}/taglib"
            "${taglib_SOURCE_DIR}/taglib/toolkit" "${taglib_BINARY_DIR}")
target_compile_definitions(
    RhineCore PUBLIC RHINE_APPLICATION_ID="${RHINE_APPLICATION_ID}" RHINE_VERSION="${PROJECT_VERSION}"
                     RHINE_RELEASE_BUILD=$<BOOL:${RHINE_RELEASE_BUILD}>)
target_link_libraries(
    RhineCore
    PUBLIC RhineAudioOutput Qt6::Core Qt6::Gui Qt6::Network Qt6::Concurrent Qt6::Multimedia
           $<$<PLATFORM_ID:Linux>:Qt6::DBus>
    PRIVATE Qt6::MultimediaPrivate tag)
if(NOT RHINE_IN_PROCESS_PLAYBACK)
    target_link_libraries(RhineCore PUBLIC RhinePlaybackCore)
endif()
target_compile_definitions(${RHINE_SYSTEM_CORE} PUBLIC RHINE_SQL_CACHE=$<BOOL:${RHINE_SQL_CACHE}>)
if(RHINE_SQL_CACHE)
    target_link_libraries(${RHINE_SYSTEM_CORE} PRIVATE Qt6::Sql)
endif()
add_subdirectory(Qt)
if(RHINE_ENABLE_REHEARSAL)
    rhine_rehearsal_resources(RhineMusicDatabase)
endif()
target_link_libraries(RhineMusicDatabase PRIVATE RhineCore)
if(RHINE_SQL_CACHE AND IOS)
    qt_import_plugins(RhineMusicDatabase INCLUDE Qt6::QSQLiteDriverPlugin)
endif()
# 体积优化：随包的 97 个库都是 Qt 与发行版的 strip 二进制，编译参数无从下手，能自定义的只有这两个 目标。Release 开 LTO，让链接期做跨翻译单元内联与死代码消除。 刻意不加
# -fvisibility=hidden：可执行文件本来就不导出符号，省不到 50 KB，却可能挡住 dlsym 一类的自省路径，收益与风险倒挂。
#
# LTO 要三样东西同时在位：编译器插件（GCC 的 liblto_plugin.so）、带插件的归档器 （gcc-ar/gcc-ranlib——RhineCore 是静态库，CMake
# 建库时会强制换成这两个），以及能加载插件的 链接器。缺任一项 check_ipo_supported 只返回 NO，产物悄悄大 1.5 MB 而构建照常成功，因此这里
# 默认打警告把降级暴露出来；RHINE_REQUIRE_LTO=1 把它升级为配置期错误，CI 的 Linux 任务用这个开关。
set(RHINE_REQUIRE_LTO OFF)
if(DEFINED ENV{RHINE_REQUIRE_LTO} AND "$ENV{RHINE_REQUIRE_LTO}" MATCHES
                                      "^(1|[Oo][Nn]|[Tt][Rr][Uu][Ee]|[Yy][Ee][Ss])$")
    set(RHINE_REQUIRE_LTO ON)
endif()
include(CheckIPOSupported)
check_ipo_supported(
    RESULT RHINE_IPO_SUPPORTED
    OUTPUT RHINE_IPO_ERROR
    LANGUAGES CXX)
if(RHINE_IPO_SUPPORTED)
    set_target_properties(RhineCore RhineMusicDatabase PROPERTIES INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    message(STATUS "IPO/LTO enabled for Release (${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION})")
elseif(RHINE_REQUIRE_LTO)
    message(
        FATAL_ERROR
            "RHINE_REQUIRE_LTO is set but IPO/LTO is unavailable.\n"
            "Install a plugin-capable toolchain (GCC: gcc/g++/binutils provide liblto_plugin.so and"
            " gcc-ar), or unset RHINE_REQUIRE_LTO to accept a larger Release binary.\n${RHINE_IPO_ERROR}")
else()
    message(WARNING "IPO/LTO unavailable, Release builds are not optimized across translation units"
                    " (expect ~1.5 MB larger binaries).\n${RHINE_IPO_ERROR}")
endif()
# Linux 再按函数/数据切段，配合 --gc-sections 回收主程序里真正到不了的部分。
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_options(RhineCore PRIVATE -ffunction-sections -fdata-sections)
    target_compile_options(RhineMusicDatabase PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(RhineMusicDatabase PRIVATE -Wl,--gc-sections)
endif()
# FSR 只挂在应用目标上：设置页要按编译期能力置灰，所以把可用性也传成宏。 FSR1 是纯着色器（EASU+RCAS），任何后端都能用；FSR3 需要 Vulkan 或 D3D12。
if(TARGET FidelityFX::SDK)
    target_link_libraries(RhineMusicDatabase PRIVATE FidelityFX::SDK)
endif()
if(RHINE_FFX_VK_AVAILABLE AND RHINE_FFX_SHADER_BLOBS_AVAILABLE)
    target_compile_definitions(RhineMusicDatabase PRIVATE RHINE_FSR3_VULKAN=1)
    # 设置页编在 RhineCore 里，只凭"后端名"猜不出构建是否真编进了 FSR3：同一个后端 在不同构建配置下可能可用也可能不可用。把能力宏一并传给 RhineCore，让置灰逻辑
    # 按实际编译结果判断。这里只传宏，不链接 FidelityFX。
    target_compile_definitions(RhineCore PRIVATE RHINE_FSR3_VULKAN=1)
    # 保持 Vulkan 呈现原有的构建门控，只把设备/交换链操作移入适配器。
    target_compile_definitions(RhineMusicDatabase PRIVATE RHINE_VULKAN_PRESENTATION=1)
    target_sources(RhineMusicDatabase PRIVATE Qt/src/fg/VulkanPresenter.cpp Qt/src/fg/VulkanPresenter.h
                                              Qt/src/render/VulkanPresentationBackend.cpp)
endif()
if(RHINE_FFX_DX12_AVAILABLE)
    target_compile_definitions(RhineMusicDatabase PRIVATE RHINE_FSR3_DX12=1)
    target_compile_definitions(RhineCore PRIVATE RHINE_FSR3_DX12=1)
endif()
# 没有 Vulkan SDK 的开发机也要把 Vulkan 后端编进来，否则 main.cpp 的 __has_include
# 判负、vulkanUsable() 恒假，程序会静默回退到平台默认后端。子模块只提供头文件；
# 系统装了 SDK 时优先用系统版本，避免两套头文件混用。运行期是否有可用设备仍由
# vulkanDeviceAvailable() 探测决定。
if(NOT APPLE AND NOT Vulkan_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/vulkan-headers/include/vulkan/vulkan.h")
    target_include_directories(RhineMusicDatabase PRIVATE third_party/vulkan-headers/include)
endif()
set_source_files_properties(Qt/qml/Main.qml TARGET_DIRECTORY RhineMusicDatabase PROPERTIES QT_RESOURCE_ALIAS
                                                                                           Main.qml)
target_include_directories(RhineMusicDatabase PRIVATE vendor/qrcodegen Qt/src)
target_sources(RhineMusicDatabase PRIVATE Qt/src/MvController.cpp Qt/src/MvController.h
                                          Qt/src/DesktopWallpaper.cpp Qt/src/DesktopWallpaper.h)
if(RHINE_DISTRIBUTION STREQUAL "appstore")
    qt_add_resources(RhineMusicDatabase "echo_ui_audio" PREFIX "/ui-audio" BASE "Assets/audio/ui"
                     FILES Assets/audio/ui/archive-select.wav Assets/audio/ui/window-transition.wav)
elseif(WIN32 OR IOS OR (APPLE AND NOT RHINE_MOBILE_PLATFORM))
    qt_add_resources(
        RhineMusicDatabase
        "rhine_ui_audio"
        PREFIX
        "/ui-audio"
        BASE
        "Assets/audio/ui"
        FILES
        Assets/audio/ui/archive-select.wav
        Assets/audio/ui/startup-voice-1.wav
        Assets/audio/ui/startup-voice-2.wav
        Assets/audio/ui/startup-voice-3.wav
        Assets/audio/ui/startup-voice-4.wav
        Assets/audio/ui/startup-voice-5.wav
        Assets/audio/ui/startup-voice-6.wav
        Assets/audio/ui/startup-voice-7.wav
        Assets/audio/ui/startup-voice-8.wav
        Assets/audio/ui/window-transition.wav)
endif()
if(NOT RHINE_DISTRIBUTION STREQUAL "appstore")
    qt_add_resources(RhineMusicDatabase "rhine_animation" PREFIX "/animation" BASE "Assets/animation"
                     FILES Assets/animation/boot-tracks.json)
endif()
qt_add_resources(RhineMusicDatabase "rhine_case" PREFIX "/models" BASE "Assets/models"
                 FILES Assets/models/glass-surface.png)
set(RHINE_PLATFORM_ICONS)
if(RHINE_MAC_MENU_BAR)
    list(APPEND RHINE_PLATFORM_ICONS Assets/icons/menubar-infinity.png Assets/icons/menubar-infinity.svg)
endif()
qt_add_resources(
    RhineMusicDatabase
    "rhine_icons"
    PREFIX
    "/icons"
    BASE
    "Assets/icons"
    FILES
    Assets/icons/icon-16.png
    Assets/icons/icon-32.png
    Assets/icons/icon-64.png
    Assets/icons/icon-128.png
    Assets/icons/icon-512.png
    Assets/icons/icon-1024.png
    ${RHINE_PLATFORM_ICONS})
# 首次引导的外壳预览是引擎离线渲染的画面。商店版经典外壳不含铭文，使用单独的两张。
set(RHINE_ONBOARDING_IMAGES Assets/onboarding/case-glass.png)
if(RHINE_DISTRIBUTION STREQUAL "appstore")
    list(APPEND RHINE_ONBOARDING_IMAGES Assets/onboarding/echo-light.png Assets/onboarding/echo-dark.png)
else()
    list(APPEND RHINE_ONBOARDING_IMAGES Assets/onboarding/case-light.png Assets/onboarding/case-dark.png)
    foreach(platform siren local netease qq kugou bodian bilibili)
        list(APPEND RHINE_ONBOARDING_IMAGES
             "Assets/onboarding/platforms/${platform}-light.png"
             "Assets/onboarding/platforms/${platform}-dark.png")
    endforeach()
endif()
qt_add_resources(
    RhineMusicDatabase
    "rhine_onboarding"
    PREFIX
    "/onboarding"
    BASE
    "Assets/onboarding"
    FILES
    ${RHINE_ONBOARDING_IMAGES})
# Darwin 独立使用 MetalFX 和 MetalTemporalResolve。保留共享运动、合成与光学资源。
set(RHINE_POST_SHADERS)
if(RHINE_SCENE_POST_PROCESS)
    list(APPEND RHINE_POST_SHADERS Qt/shaders/quad.vert Qt/shaders/copyColor.frag
         Qt/shaders/aaFragment.frag Qt/shaders/taa.frag
         Qt/shaders/fsr1_easu.frag Qt/shaders/fsr1_rcas.frag)
endif()
# GLSL 130 兼容 Windows 随包的软件 OpenGL，其他后端仍保留原有版本。
qt_add_shaders(
    RhineMusicDatabase
    "rhine_shaders"
    PREFIX
    "/shaders"
    BASE
    "Qt/shaders"
    GLSL
    "130,150,300es"
    HLSL
    50
    MSL
    12
    FILES
    ${RHINE_POST_SHADERS}
    Qt/shaders/lyricsBackdrop.vert
    Qt/shaders/lyricsBackdrop.frag
    Qt/shaders/motion.vert
    Qt/shaders/velocity.frag
    Qt/shaders/fgComposite.vert
    Qt/shaders/fgComposite.frag)
# 唯一场景的烘焙材质与最终合成着色器
set(RHINE_WARP_SHADERS)
if(RHINE_WARP_PROBE)
    list(APPEND RHINE_WARP_SHADERS
         Qt/shaders/enhancement/opticalWarp.frag
         Qt/shaders/enhancement/opticalWarpEarly.frag
         Qt/shaders/enhancement/opticalWarpLate.frag
         Qt/shaders/enhancement/opticalWarpDebug.frag)
endif()
set(RHINE_OPTICAL_SHADER_DEFINES)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR APPLE)
    list(APPEND RHINE_OPTICAL_SHADER_DEFINES RHINE_SINGLE_PASS_MOTION=1)
endif()
if(APPLE)
    list(APPEND RHINE_OPTICAL_SHADER_DEFINES RHINE_METAL_MOTION=1)
endif()
# E05a：紧凑实例（80 字节）的第二套着色器烘焙放在独立子目录： qt_add_shaders 把 .qsb 写到当前二进制目录的 .qsb/ 下，同一目录对同一份源码烘两次会撞规则。
add_subdirectory(Qt/shaders/compact)
if(APPLE)
    add_subdirectory(Qt/shaders/metal-temporal)
endif()
qt_add_shaders(
    RhineMusicDatabase
    "rhine_enhancement_shaders"
    PREFIX
    "/optical"
    BASE
    "Qt/shaders/enhancement"
    DEFINES
    ${RHINE_OPTICAL_SHADER_DEFINES}
    GLSL
    "130,150,300es"
    HLSL
    50
    MSL
    12
    FILES
    Qt/shaders/enhancement/opticalGeometry.vert
    Qt/shaders/enhancement/opticalQuad.vert
    Qt/shaders/enhancement/opticalSurface.frag
    Qt/shaders/enhancement/opticalFinalFragment.frag
    Qt/shaders/enhancement/opticalFrostDownsample.frag
    Qt/shaders/enhancement/opticalFrostHorizontal.frag
    Qt/shaders/enhancement/opticalFrostVertical.frag
    ${RHINE_WARP_SHADERS}
    Qt/shaders/enhancement/opticalSurfaceNoMrt.frag)
qt_add_shaders(
    RhineMusicDatabase
    "rhine_glass_shaders"
    PREFIX
    "/glass"
    BASE
    "Qt/shaders/enhancement"
    DEFINES
    ${RHINE_OPTICAL_SHADER_DEFINES}
    GLSL
    "130,150,300es"
    HLSL
    50
    MSL
    12
    FILES
    Qt/shaders/enhancement/glassGeometry.vert
    Qt/shaders/enhancement/glassSurface.frag
    Qt/shaders/enhancement/glassSurfaceNoMrt.frag
    Qt/shaders/enhancement/glassFinalFragment.frag)
if(APPLE)
    qt_add_shaders(
        RhineMusicDatabase
        "rhine_motion_clear_shader"
        PREFIX
        "/optical"
        BASE
        "Qt/shaders/enhancement"
        GLSL
        "130,150,300es"
        HLSL
        50
        MSL
        12
        FILES
        Qt/shaders/enhancement/opticalClearMotion.frag)
endif()

target_compile_definitions(RhineMusicDatabase PRIVATE RHINE_APPLICATION_ID="${RHINE_APPLICATION_ID}"
                                                      $<$<CONFIG:Debug>:QT_QML_DEBUG>)
target_link_libraries(
    RhineMusicDatabase
    PRIVATE Qt6::Core
            Qt6::Gui
            Qt6::GuiPrivate
            Qt6::Qml
            Qt6::Quick
            Qt6::Network
            Qt6::Concurrent
            Qt6::Multimedia)
# 平台分支只处理原生能力、部署身份及链接依赖。
if(NOT RHINE_MOBILE_PLATFORM)
    if(WIN32 OR (APPLE AND NOT IOS) OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
        find_package(Qt6 6.12 REQUIRED COMPONENTS Widgets)
        target_sources(RhineMusicDatabase PRIVATE Qt/src/DesktopTray.cpp Qt/src/DesktopTray.h)
        target_link_libraries(RhineMusicDatabase PRIVATE Qt6::Widgets)
    endif()
    if(APPLE OR WIN32)
        target_sources(
            RhineMusicDatabase
            PRIVATE Qt/src/DesktopLyricsView.cpp
                    Qt/src/DesktopLyricsView.h
                    Qt/src/DesktopLyricsWindow.cpp
                    Qt/src/DesktopLyricsWindow.h
                    Qt/src/DesktopLyricsSettings.cpp
                    Qt/src/DesktopLyricsSettings.h
                    Qt/src/DesktopLyricsController.cpp
                    Qt/src/DesktopLyricsController.h)
    endif()
    if(WIN32)
        target_sources(RhineMusicDatabase PRIVATE Qt/src/DesktopLyricsWindowWindows.cpp)
        target_link_libraries(RhineMusicDatabase PRIVATE user32)
    endif()
    if(APPLE)
        target_sources(RhineMusicDatabase PRIVATE Qt/src/InterfaceWindowMac.mm
                                                  Qt/src/DesktopLyricsWindowMac.mm)
    endif()
endif()
if(NOT RHINE_IN_PROCESS_PLAYBACK)
    target_sources(RhineMusicDatabase PRIVATE Qt/tests/PlaybackServiceChecks.cpp Qt/tests/WindowTransitionChecks.cpp)
    # 后台可执行文件不链接 Qt Quick、QML 或任何渲染资源。
    qt_add_executable(
        RhinePlaybackService
        WIN32
        Qt/src/playback_main.cpp
        Qt/src/PlaybackService.cpp
        Qt/src/PlaybackService.h
        Qt/src/InterfaceSession.cpp
        Qt/src/InterfaceSession.h)
    target_link_libraries(RhinePlaybackService PRIVATE RhinePlaybackCore)
    target_include_directories(RhinePlaybackService PRIVATE Qt/src)
    if(APPLE)
        target_sources(RhinePlaybackService PRIVATE Qt/src/MacSpatialAudioProbe.mm)
        target_compile_options(RhinePlaybackService PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
        target_link_libraries(RhinePlaybackService PRIVATE "-framework AppKit" "-framework AVFoundation"
                                                           "-framework CoreMedia")
    endif()
    qt_add_resources(
        RhinePlaybackService
        "service_icons"
        PREFIX
        "/icons"
        BASE
        "Assets/icons"
        FILES
        Assets/icons/icon-256.png)
    if(MSVC)
        target_compile_options(RhinePlaybackService PRIVATE /utf-8)
    endif()
    if(APPLE)
        # helper 跟随主包一起签名和部署；主目标的打包钩子执行前必须已完成构建。
        set_target_properties(
            RhinePlaybackService
            PROPERTIES MACOSX_BUNDLE TRUE
                       MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Qt/PlaybackServiceInfo.plist.in"
                       RUNTIME_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:RhineMusicDatabase>/../Helpers")
    elseif(UNIX)
        set_target_properties(RhinePlaybackService PROPERTIES INSTALL_RPATH "\$ORIGIN/../lib")
        install(TARGETS RhinePlaybackService RUNTIME DESTINATION bin)
    endif()
    add_dependencies(RhineMusicDatabase RhinePlaybackService)
    if(WIN32 OR APPLE)
        include(cmake/SentryTelemetry.cmake)
    endif()
endif()
if(APPLE)
    target_sources(
        RhineMusicDatabase
        PRIVATE Qt/src/render/MetalFxBackend.mm Qt/src/render/MetalFxBackend.h
                Qt/src/render/MetalRenderDiagnostics.mm Qt/src/render/MetalRenderDiagnostics.h
                Qt/src/render/MetalTemporalResolve.cpp Qt/src/render/MetalTemporalResolve.h
                Qt/src/render/FrameGenerator.h Qt/src/render/SceneResources.h)
    if(RHINE_MAC_MENU_BAR)
        target_sources(RhineMusicDatabase PRIVATE Qt/src/MacMenuBar.mm)
    endif()
    target_link_libraries(RhineMusicDatabase PRIVATE "-framework Metal")
    if(NOT IOS)
        find_library(RHINE_METALFX_FRAMEWORK MetalFX)
        if(RHINE_METALFX_FRAMEWORK)
            target_link_libraries(RhineMusicDatabase PRIVATE "-weak_framework MetalFX")
        endif()
    endif()
    target_compile_options(RhineMusicDatabase PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
endif()
if(WIN32)
    target_sources(RhineCore PRIVATE Qt/src/GlobalShortcutsWindows.cpp)
    target_link_libraries(RhineCore PRIVATE user32 winmm)
    add_library(
        RhineWindowsTransition STATIC
        Qt/src/TransitionPcm.cpp Qt/src/WindowsTransitionPlan.cpp Qt/src/WindowsTransitionAudio.cpp
        Qt/src/WindowsTransitionPlayer.cpp Qt/src/AppleTransitionMedia.cpp)
    target_include_directories(RhineWindowsTransition PUBLIC Qt/src)
    target_link_libraries(RhineWindowsTransition PUBLIC Qt6::Core Qt6::Network Qt6::Multimedia
                                                        RhineAudioOutput)
    target_compile_options(RhineWindowsTransition PRIVATE /utf-8)
    target_link_libraries(${RHINE_SYSTEM_CORE} PRIVATE RhineWindowsTransition)
endif()
if(APPLE)
    target_sources(RhineCore PRIVATE Qt/src/UiSoundOutputApple.mm Qt/src/UiSoundOutputApple.h
                                     Qt/src/AppleHudGlass.mm Qt/src/AppleHudGlass.h)
    target_link_libraries(RhineCore PRIVATE "-framework AVFAudio" "-framework QuartzCore")
    target_compile_options(RhineCore PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
    add_library(
        RhineApplePlayback STATIC
        Qt/src/AppleAudioPlayer.mm Qt/src/AppleTransitionPlan.mm Qt/src/TransitionPcm.cpp
        Qt/src/AppleTransitionMedia.cpp Qt/src/AppleTransitionAudio.mm)
    target_compile_definitions(RhineApplePlayback PUBLIC RHINE_DSP=$<BOOL:${RHINE_ENABLE_DSP}>)
    if(RHINE_ENABLE_DSP)
        target_sources(RhineApplePlayback PRIVATE Qt/src/AppleDsp.mm)
        target_link_libraries(RhineApplePlayback PRIVATE RhineDsp "-framework MediaToolbox")
    endif()
    target_link_libraries(
        RhineApplePlayback
        PRIVATE
                Qt6::Core
                Qt6::Network
                Qt6::Multimedia
                "-framework AVFoundation"
                "-framework CoreMedia"
                "-framework Foundation"
                "-framework AVFAudio")
    target_compile_options(RhineApplePlayback PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
    set_target_properties(RhineApplePlayback PROPERTIES XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC YES)
    if(NOT IOS)
        target_sources(RhineCore PRIVATE Qt/src/GlobalShortcutsMac.mm)
        target_link_libraries(RhineCore PRIVATE "-framework Carbon")
        target_link_libraries(RhineApplePlayback PRIVATE "-framework CoreAudio")
    endif()
    target_link_libraries(${RHINE_SYSTEM_CORE} PRIVATE RhineApplePlayback)
endif()
if(RHINE_DISTRIBUTION STREQUAL "appstore")
    include(Qt/MusicKit.cmake)
endif()
if(IOS)
    target_sources(RhineCore PRIVATE Qt/src/IOSDisplayLink.mm Qt/src/IOSDisplayLink.h Qt/src/PlatformIOS.mm
                                     Qt/src/BridgeProcess.h)
    target_link_libraries(RhineCore PRIVATE "-framework Security" "-framework UIKit" "-framework QuartzCore"
                                            "-framework MediaPlayer")
    # Xcode 不会把混合目标的 OBJCXX 专用编译选项传给 .mm 文件。
    set_target_properties(RhineCore RhineMusicDatabase PROPERTIES XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC YES)
    include(Qt/IOS.cmake)
    include(cmake/SentryTelemetryIOS.cmake)
elseif(APPLE)
    target_sources(${RHINE_SYSTEM_CORE} PRIVATE Qt/src/Platform.mm)
    target_link_libraries(${RHINE_SYSTEM_CORE} PRIVATE "-framework Security" "-framework AppKit"
                                                       "-framework MediaPlayer")
    target_compile_options(${RHINE_SYSTEM_CORE} PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
    if(RHINE_DISTRIBUTION STREQUAL "appstore")
        include(Qt/MacAppStore.cmake)
    else()
        set(RHINE_MAC_BUNDLE_VERSION "${PROJECT_VERSION}")
        file(READ "${CMAKE_SOURCE_DIR}/Qt/CommunityMac.plist.in" documents)
        string(CONFIGURE "${documents}" RHINE_MAC_DOCUMENTS @ONLY)
    endif()
    if(RHINE_ENABLE_REHEARSAL)
        set(RHINE_REHEARSAL_PERMISSION "<key>NSMicrophoneUsageDescription</key>
        <string>在音乐工作室显示实时音高并提供可选耳返。麦克风音频仅在本机处理。</string>")
    endif()
    set_target_properties(
        RhineMusicDatabase
        PROPERTIES MACOSX_BUNDLE_GUI_IDENTIFIER ${RHINE_APPLICATION_ID}
                   MACOSX_BUNDLE_BUNDLE_NAME "RHINE MUSIC DATABASE"
                   MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Qt/Info.plist.in")
elseif(WIN32)
    target_sources(
        RhineMusicDatabase PRIVATE Qt/src/WindowsGraphics.cpp Qt/src/WindowsTaskbar.cpp
                                   Qt/src/WindowsRoundedCorners.cpp Qt/src/WindowsWindowSize.cpp
                                   Qt/tests/WindowsTaskbarChecks.cpp)
    target_link_libraries(RhineMusicDatabase PRIVATE dxgi ole32 uuid gdi32 dwmapi)
    if(RHINE_ENABLE_D3D12_BACKEND)
        target_link_libraries(RhineMusicDatabase PRIVATE d3d12)
    endif()
    # ffx_backend_vk 链接了 Vulkan 导入库，而该依赖 PUBLIC 传播到本目标，于是 vulkan-1.dll 成了加载期依赖。这与 README 承诺的「Vulkan
    # 不可用时回退平台默认」 直接矛盾：缺少 Vulkan 运行库的机器（CI runner、虚拟机、远程桌面）会在进程启动 阶段就拿到 0xc0000135，main.cpp 里的
    # vulkanDeviceAvailable() 探测和回退逻辑 根本没机会执行。改成延迟加载：不调用 Vulkan 就不加载，探测失败就正常回退。
    if(MSVC AND RHINE_FFX_VK_AVAILABLE)
        target_link_options(RhineMusicDatabase PRIVATE "/DELAYLOAD:vulkan-1.dll")
        target_link_libraries(RhineMusicDatabase PRIVATE delayimp)
    endif()
    configure_file(Qt/WindowsIcon.rc.in "${CMAKE_CURRENT_BINARY_DIR}/WindowsIcon.rc" @ONLY)
    target_sources(RhineMusicDatabase PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/WindowsIcon.rc")
    target_sources(RhinePlaybackService PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/WindowsIcon.rc")
    target_link_libraries(RhineCore PRIVATE psapi)
    target_sources(${RHINE_SYSTEM_CORE} PRIVATE Qt/src/PlatformWindows.cpp)
    target_link_libraries(${RHINE_SYSTEM_CORE} PRIVATE crypt32 ole32 propsys shcore shell32 user32 uuid windowsapp
                                                       runtimeobject Qt6::MultimediaPrivate)
    target_compile_options(RhineMusicDatabase PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
    target_compile_options(RhineCore PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
elseif(UNIX)
    # Linux 复用同一份原生场景实现；凭据、协议交付和媒体集成由本平台文件补齐。
    target_sources(${RHINE_SYSTEM_CORE} PRIVATE Qt/src/PlatformLinux.cpp)
    # 显卡选择：Windows 那条直路是 DXGI + QT_D3D_ADAPTER_INDEX，Linux 只能把序号翻译成 驱动认识的环境变量，且必须在 QGuiApplication
    # 之前完成，所以单独成文件、只挂主程序。
    target_sources(RhineMusicDatabase PRIVATE Qt/src/LinuxGraphics.cpp)
    # Vulkan 呈现能力探测（DRI3）：只挂主程序，X11 相关逻辑不进入播放服务。
    target_sources(RhineMusicDatabase PRIVATE Qt/src/LinuxX11.cpp Qt/src/LinuxX11.h)
    # 安装后的程序按 AppImage 前缀查找同级 Qt 运行时；构建树仍用 CMake 生成的 kit 路径， 否则 CI 中装在独立目录的 Qt 会在运行测试时找不到。
    set_target_properties(RhineMusicDatabase PROPERTIES INSTALL_RPATH "\$ORIGIN/../lib")
    install(TARGETS RhineMusicDatabase RUNTIME DESTINATION bin)
else()
    message(FATAL_ERROR "Supported desktop platforms are macOS, Linux and Windows")
endif()
qt_finalize_executable(RhineMusicDatabase)
# 模拟器可单独构建静音回归，真机归档不包含测试程序。
if(RHINE_ENABLE_DSP AND APPLE AND (NOT IOS OR CMAKE_OSX_SYSROOT MATCHES "[Ss]imulator"))
    add_executable(RhineAppleDspRegression Qt/tests/AppleDspChecks.mm)
    target_link_libraries(RhineAppleDspRegression PRIVATE Qt6::Core RhineApplePlayback)
    target_compile_options(RhineAppleDspRegression PRIVATE -fobjc-arc)
    if(IOS)
        # 模拟器回归只用 AVFoundation，避免导入桌面或真机 FFmpeg 插件。
        set_target_properties(RhineAppleDspRegression PROPERTIES
                              MACOSX_BUNDLE_GUI_IDENTIFIER "org.rhine.tests.AppleDsp"
                              XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "org.rhine.tests.AppleDsp")
        qt_import_plugins(RhineAppleDspRegression EXCLUDE Qt6::QFFmpegMediaPlugin)
    endif()
    set_target_properties(RhineAppleDspRegression PROPERTIES XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC YES)
endif()
# 其余回归依赖桌面路径。
if(RHINE_IN_PROCESS_PLAYBACK)
    return()
endif()
enable_testing()
include(cmake/RhineTesting.cmake)
if(RHINE_ENABLE_DSP)
    add_executable(RhineDspRegression Qt/tests/DspChecks.cpp)
    target_link_libraries(RhineDspRegression PRIVATE RhineDsp)
    rhine_add_test(qt_dsp_regression audio.dsp.process_samples unit
                   "DSP 处理音频采样"
                   COMMAND RhineDspRegression)
endif()
if(TARGET RhineAppleDspRegression)
    rhine_add_test(qt_apple_dsp_regression audio.dsp.process_apple_buffers component
                   "Apple 音频缓冲区处理"
                   COMMAND RhineAppleDspRegression)
endif()
qt_add_executable(RhineProviderRegression Qt/tests/ProviderChecks.cpp
                  Qt/src/ProviderRegistry.cpp Qt/src/AccountService.cpp)
target_include_directories(RhineProviderRegression PRIVATE Qt/src)
target_link_libraries(RhineProviderRegression PRIVATE Qt6::Core)
if(MSVC)
    target_compile_options(RhineProviderRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_provider_regression plugin.registry.resolve_providers component
               "注册音源与解析账号"
               COMMAND RhineProviderRegression)

# 独立链接保证市场解析和安装事务不依赖 Host、网络或 Node。
qt_add_executable(RhinePluginMarketRegression Qt/tests/PluginMarketChecks.cpp ${RHINE_PLUGIN_CORE_SOURCES})
target_include_directories(RhinePluginMarketRegression PRIVATE Qt/src)
target_link_libraries(RhinePluginMarketRegression PRIVATE Qt6::Core)
if(MSVC)
    target_compile_options(RhinePluginMarketRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_plugin_market_regression plugin.market.validate_installation component
               "解析市场数据与验证安装事务"
               COMMAND RhinePluginMarketRegression)

qt_add_executable(RhineFailureDiagnosticsRegression
                  Qt/tests/FailureDiagnosticsChecks.cpp
                  Qt/src/MusicApi.cpp
                  Qt/src/ProviderRegistry.cpp)
target_include_directories(RhineFailureDiagnosticsRegression PRIVATE Qt/src)
target_link_libraries(RhineFailureDiagnosticsRegression PRIVATE Qt6::Core Qt6::Gui Qt6::Multimedia)
if(MSVC)
    target_compile_options(RhineFailureDiagnosticsRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_failure_diagnostics_regression playback.diagnostics.preserve_failure_reason unit
               "保留播放失败原因、发生层与遥测脱敏" ISSUE 266
               COMMAND RhineFailureDiagnosticsRegression)
if(RHINE_ENABLE_REHEARSAL)
    qt_add_executable(RhineRehearsalAudioRegression Qt/tests/RehearsalAudioChecks.cpp
                      Qt/src/RehearsalAudio.cpp Qt/src/RehearsalAudio.h)
    target_include_directories(RhineRehearsalAudioRegression PRIVATE Qt/src)
    target_link_libraries(RhineRehearsalAudioRegression PRIVATE Qt6::Core Qt6::Multimedia)
    if(MSVC)
        target_compile_options(RhineRehearsalAudioRegression PRIVATE /utf-8)
    endif()
    rhine_add_test(qt_rehearsal_audio rehearsal.audio.process_tracks component
                   "排练音轨处理"
                   COMMAND RhineRehearsalAudioRegression)
    qt_add_executable(RhineRehearsalEngineRegression Qt/tests/RehearsalEngineChecks.cpp
                      Qt/src/RehearsalEngine.cpp Qt/src/RehearsalEngine.h)
    target_include_directories(RhineRehearsalEngineRegression PRIVATE Qt/src)
    rhine_rehearsal_resources(RhineRehearsalEngineRegression)
    target_link_libraries(RhineRehearsalEngineRegression PRIVATE Qt6::Core Qt6::Gui Qt6::Network)
    if(MSVC)
        target_compile_options(RhineRehearsalEngineRegression PRIVATE /utf-8)
    endif()
    rhine_add_test(qt_rehearsal_engine rehearsal.engine.control_playback integration
                   "排练引擎播放控制"
                   COMMAND RhineRehearsalEngineRegression)
    set_tests_properties(qt_rehearsal_engine PROPERTIES TIMEOUT 30)
    qt_add_executable(RhineRehearsalRegression Qt/tests/RehearsalChecks.cpp ${RHINE_REHEARSAL_SOURCES}
                      Qt/src/MvController.cpp Qt/src/MvController.h Qt/src/DesktopWallpaper.cpp Qt/src/DesktopWallpaper.h)
    target_include_directories(RhineRehearsalRegression PRIVATE Qt/src)
    target_compile_definitions(RhineRehearsalRegression PRIVATE RHINE_REHEARSAL_TEST=1)
    rhine_rehearsal_resources(RhineRehearsalRegression)
    target_link_libraries(RhineRehearsalRegression PRIVATE RhineCore)
    if(APPLE)
        target_link_libraries(RhineRehearsalRegression PRIVATE "-framework CoreFoundation")
    endif()
    if(MSVC)
        target_compile_options(RhineRehearsalRegression PRIVATE /utf-8)
    endif()
    rhine_add_test(qt_rehearsal_session rehearsal.session.restore_state integration
                   "排练会话与状态恢复"
                   COMMAND RhineRehearsalRegression "${CMAKE_CURRENT_SOURCE_DIR}/output/resources")
    set_tests_properties(qt_rehearsal_session
                         PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_FORCE_STDERR_LOGGING=1" TIMEOUT 45)
endif()

qt_add_executable(
    RhinePlatformRegression
    Qt/tests/PlatformRegression.cpp
    Qt/src/AppStorage.cpp
    Qt/src/AudioPlayer.cpp
    Qt/src/AudioSpectrum.cpp
    Qt/src/HttpAudioStream.cpp
    Qt/src/AudioCacheSession.cpp
    Qt/src/AudioCacheDevice.cpp
    Qt/src/LocalAudioCacheProxy.cpp
    Qt/src/storage/AudioCacheStore.cpp
    Qt/src/ProcessMetrics.cpp
    Qt/src/ProviderRegistry.cpp)
target_include_directories(RhinePlatformRegression PRIVATE Qt/src)
target_compile_definitions(RhinePlatformRegression PRIVATE RHINE_SQL_CACHE=$<BOOL:${RHINE_SQL_CACHE}>)
target_link_libraries(RhinePlatformRegression PRIVATE RhineAudioOutput Qt6::Core Qt6::Gui Qt6::Multimedia
                                                      Qt6::Network Qt6::MultimediaPrivate)
if(RHINE_SQL_CACHE)
    target_link_libraries(RhinePlatformRegression PRIVATE Qt6::Sql)
endif()
if(WIN32)
    target_sources(RhinePlatformRegression PRIVATE Qt/src/PlatformWindows.cpp)
    qt_add_executable(RhineWindowsBridgeProxyRegression Qt/tests/WindowsBridgeProxyChecks.cpp)
    target_include_directories(RhineWindowsBridgeProxyRegression PRIVATE Qt/src)
    target_link_libraries(RhineWindowsBridgeProxyRegression PRIVATE Qt6::Network)
    rhine_add_test(qt_windows_bridge_proxy_regression platform.windows.proxy_bridge_requests integration
                   "Windows 桥接代理转发"
                   COMMAND RhineWindowsBridgeProxyRegression)
    qt_add_executable(RhineWindowsWindowSizeRegression Qt/tests/WindowsWindowSizeChecks.cpp
                      Qt/src/WindowsWindowSize.cpp Qt/src/AppStorage.cpp)
    target_include_directories(RhineWindowsWindowSizeRegression PRIVATE Qt/src)
    target_compile_options(RhineWindowsWindowSizeRegression PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
    target_link_libraries(RhineWindowsWindowSizeRegression PRIVATE Qt6::Gui user32)
    # QTemporaryDir 在 initializePortable() 之前读取 TEMP。
    function(rhine_window_size_test name scale)
        set(test_temp "${CMAKE_CURRENT_BINARY_DIR}/test-temp/${name}")
        file(MAKE_DIRECTORY "${test_temp}")
        string(REPLACE "." "_" scaleId "${scale}")
        rhine_add_test(${name} platform.windows.restore_window_${scaleId} ui
                       "Windows 窗口尺寸与缩放 ${scale}"
                       COMMAND RhineWindowsWindowSizeRegression)
        set_tests_properties(${name} PROPERTIES ENVIRONMENT
            "QT_QPA_PLATFORM=windows;QT_SCALE_FACTOR=${scale};TEMP=${test_temp};TMP=${test_temp}")
    endfunction()
    rhine_window_size_test(qt_windows_window_size_regression 1)
    rhine_window_size_test(qt_windows_window_size_scaled_regression 1.25)
    rhine_window_size_test(qt_windows_window_size_scaled_down_08_regression 0.8)
    rhine_window_size_test(qt_windows_window_size_scaled_down_075_regression 0.75)
    rhine_add_test(qt_windows_screen_switch_regression platform.windows.switch_screens ui
                   "Windows 跨屏窗口位置与尺寸"
                   COMMAND RhineWindowsWindowSizeRegression --screen-switch)
    set_tests_properties(qt_windows_screen_switch_regression
                         PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/Qt/tests/fixtures"
                                    ENVIRONMENT "QT_QPA_PLATFORM=offscreen:configfile=windows-screens.json")
    target_link_libraries(
        RhinePlatformRegression
        PRIVATE Qt6::Qml
                Qt6::Network
                crypt32
                ole32
                propsys
                shcore
                shell32
                user32
                uuid
                windowsapp
                runtimeobject)
    target_compile_definitions(RhinePlatformRegression PRIVATE RHINE_APPLICATION_ID="${RHINE_APPLICATION_ID}")
    target_compile_options(RhinePlatformRegression PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
elseif(UNIX)
    # 凭据文件的位置和权限随平台不同，回归测试直接使用真实实现而不是桩。
    target_sources(RhinePlatformRegression PRIVATE Qt/src/PlatformLinux.cpp)
endif()
rhine_add_test(qt_platform_regression platform.desktop.verify_services integration
               "桌面存储、音频与系统服务"
               COMMAND RhinePlatformRegression "${CMAKE_CURRENT_BINARY_DIR}/platform-regression")
set_tests_properties(qt_platform_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
qt_add_executable(RhineInputMethodRegression Qt/tests/InputMethodChecks.cpp
                  Qt/src/render/PresentationWindow.cpp Qt/src/render/PresentationWindow.h)
# 测试在内存中创建 QML；动态 Qt kit 直接加载插件，无需递归扫描仓库和部署产物。
set_target_properties(RhineInputMethodRegression PROPERTIES QT_QML_MODULE_NO_IMPORT_SCAN TRUE)
target_include_directories(RhineInputMethodRegression PRIVATE Qt/src)
target_link_libraries(RhineInputMethodRegression PRIVATE Qt6::Quick)
if(MSVC)
    target_compile_options(RhineInputMethodRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_input_method_regression ui.input.handle_composition ui
               "输入法组合文本与提交"
               COMMAND RhineInputMethodRegression)
set_tests_properties(qt_input_method_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
qt_add_executable(RhineSearchCaretChecks Qt/tests/SearchCaretChecks.cpp)
set_target_properties(RhineSearchCaretChecks PROPERTIES QT_QML_MODULE_NO_IMPORT_SCAN TRUE)
target_include_directories(RhineSearchCaretChecks PRIVATE Qt/src)
target_link_libraries(RhineSearchCaretChecks PRIVATE Qt6::Quick)
if(MSVC)
    target_compile_options(RhineSearchCaretChecks PRIVATE /utf-8)
endif()
rhine_add_test(qt_search_caret_regression ui.search.position_caret ui
               "搜索框光标定位"
               COMMAND RhineSearchCaretChecks "${CMAKE_CURRENT_SOURCE_DIR}/Qt/qml/Overlay.qml")
set_tests_properties(qt_search_caret_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_player_seek_gesture_regression ui.player.preview_seek ui
               "拖动播放进度预览、取消与松手提交"
               COMMAND RhineSearchCaretChecks "${CMAKE_CURRENT_SOURCE_DIR}/Qt/qml/Overlay.qml" --seek)
set_tests_properties(qt_player_seek_gesture_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
qt_add_executable(RhineAudioPlaybackRegression Qt/tests/AudioPlaybackChecks.cpp)
target_link_libraries(RhineAudioPlaybackRegression PRIVATE Qt6::Core Qt6::Multimedia)
if(MSVC)
    target_compile_options(RhineAudioPlaybackRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_audio_playback_regression audio.playback.decode_stream integration
               "音频解码与播放"
               COMMAND RhineAudioPlaybackRegression)
rhine_add_test(qt_audio_endpoint audio.output.consume_pcm integration
               "默认音频设备实际消耗静音 PCM" REQUIRES audio-output
               COMMAND RhineAudioPlaybackRegression --device)
# 帧生成的纯逻辑（环境变量解析、能力快照、设置页三态、帧输入投递）不碰 GPU， 所以全平台都编、都跑：门控写错的后果是"该置灰的放开了"，只有用例拦得住。
qt_add_executable(RhineFgCapabilityRegression Qt/tests/FgCapabilityChecks.cpp)
target_include_directories(RhineFgCapabilityRegression PRIVATE Qt/src)
target_link_libraries(RhineFgCapabilityRegression PRIVATE Qt6::Core)
if(MSVC)
    target_compile_options(RhineFgCapabilityRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_fg_capability_regression render.interpolation.check_capability unit
               "帧生成可用性判定"
               COMMAND RhineFgCapabilityRegression)

# 渲染策略里能离线判定的那一半（GPU 计时四态、时间戳登记、AA 模式是否需要运动矢量）是 header-only 纯逻辑， 不碰
# QRhi/窗口，所以三平台都编、都跑：真值表写错不会崩，只会让面板把"没请求"说成"没样本"，只有用例拦得住。
qt_add_executable(RhineRenderPolicyRegression Qt/tests/RenderChecks.cpp)
target_include_directories(RhineRenderPolicyRegression PRIVATE Qt/src)
target_link_libraries(RhineRenderPolicyRegression PRIVATE Qt6::Core)
if(MSVC)
    target_compile_options(RhineRenderPolicyRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_render_policy_regression render.policy.choose_mode unit
               "渲染模式与画质策略"
               COMMAND RhineRenderPolicyRegression)

# 渲染帧历史不依赖窗口，覆盖稳定 ID 重排、集合增删、矩阵截断与重置。
qt_add_executable(RhineSceneTransformHistoryRegression Qt/tests/SceneTransformHistoryChecks.cpp)
target_include_directories(RhineSceneTransformHistoryRegression PRIVATE Qt/src)
target_link_libraries(RhineSceneTransformHistoryRegression PRIVATE Qt6::Core Qt6::Gui)
if(MSVC)
    target_compile_options(RhineSceneTransformHistoryRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_scene_transform_history_regression render.scene.track_transforms unit
               "场景变换历史"
               COMMAND RhineSceneTransformHistoryRegression)

if(APPLE)
    qt_add_executable(RhineMacMenuBarRegression Qt/tests/MacMenuBarChecks.cpp Qt/src/MacMenuBar.cpp)
    target_include_directories(RhineMacMenuBarRegression PRIVATE Qt/src)
    target_link_libraries(RhineMacMenuBarRegression PRIVATE Qt6::Core)
    rhine_add_test(qt_mac_menu_bar_regression platform.macos.control_menu_bar ui
                   "macOS 菜单栏控制"
                   COMMAND RhineMacMenuBarRegression)
endif()

# 快速滚动的冷纹理准入（B01）与封面需求账本（B03）是 header-only 纯逻辑，不碰 QRhi/窗口： 边界差 1ms、逻辑取消提前归还名额都不会崩，只会让界面变慢或并发慢慢失控，只能靠用例拦。
# 计时器用例需要事件循环，所以在 main 里建 QCoreApplication（不建 GUI）。
qt_add_executable(RhineMusicTextureAdmissionRegression Qt/tests/MusicTextureAdmissionChecks.cpp)
target_include_directories(RhineMusicTextureAdmissionRegression PRIVATE Qt/src)
target_link_libraries(RhineMusicTextureAdmissionRegression PRIVATE Qt6::Core)
if(MSVC)
    target_compile_options(RhineMusicTextureAdmissionRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_music_texture_admission_regression render.texture.admit_artwork unit
               "封面纹理准入与资源记账"
               COMMAND RhineMusicTextureAdmissionRegression)

# C04：用"发布／消费"序号合并过量完整 step 是 header-only 纯策略，不读时钟、不接事件循环。 写错的后果不是崩溃：要么白白多算一份会被覆盖的中间状态，要么动画停在半路，只能靠用例拦。
qt_add_executable(RhineFramePacingRegression Qt/tests/FramePacingChecks.cpp)
target_include_directories(RhineFramePacingRegression PRIVATE Qt/src)
target_link_libraries(RhineFramePacingRegression PRIVATE Qt6::Core)
if(MSVC)
    target_compile_options(RhineFramePacingRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_frame_pacing_regression render.pacing.schedule_frames unit
               "渲染帧节奏与调度"
               COMMAND RhineFramePacingRegression)

# D06：Vulkan 资源策略的纯用例（arena 步长/动态偏移/实例池/深度消费者/缓存代号）。 只依赖 Qt6::Core，不建 QGuiApplication，也不碰 VkDevice——离线就能跑。
qt_add_executable(RhineVulkanResourceRegression Qt/tests/VulkanResourceChecks.cpp)
target_include_directories(RhineVulkanResourceRegression PRIVATE Qt/src)
target_link_libraries(RhineVulkanResourceRegression PRIVATE Qt6::Core)
if(MSVC)
    target_compile_options(RhineVulkanResourceRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_vulkan_resource_regression render.vulkan.manage_resources unit
               "Vulkan 资源管理"
               COMMAND RhineVulkanResourceRegression)

qt_add_executable(RhineSceneLifetimeRegression Qt/tests/SceneLifetimeChecks.cpp)
target_include_directories(RhineSceneLifetimeRegression PRIVATE Qt/src)
target_link_libraries(RhineSceneLifetimeRegression PRIVATE Qt6::Core)
rhine_add_test(qt_scene_lifetime_regression render.scene.manage_lifetime unit
               "场景资源生命周期"
               COMMAND RhineSceneLifetimeRegression)

# Linux 显卡选择里能离线验证的部分：PCI 地址解析、序号 → 环境变量的映射、序号失效时的回退。 写错的后果是"选错卡"或"配置失效后仍注入变量"，只能靠用例拦。三平台都编， sysfs
# 相关用例在源码里按平台裁剪。
qt_add_executable(RhineGpuChoiceRegression Qt/tests/LinuxGpuChecks.cpp Qt/src/LinuxGraphics.cpp
                  Qt/src/AppStorage.cpp)
target_include_directories(RhineGpuChoiceRegression PRIVATE Qt/src)
target_link_libraries(RhineGpuChoiceRegression PRIVATE Qt6::Core)
if(MSVC)
    target_compile_options(RhineGpuChoiceRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_gpu_choice_regression render.device.select_gpu unit
               "图形设备选择"
               COMMAND RhineGpuChoiceRegression)

# X11 呈现能力判定：缺 DRI3 时不能上 Vulkan（否则 Qt 创建交换链失败后直接 abort）。 纯函数 + 无 DISPLAY 的探测冒烟，不需要 X 服务器，三平台都编。
qt_add_executable(RhineLinuxDisplayRegression Qt/tests/LinuxDisplayChecks.cpp Qt/src/LinuxX11.cpp)
target_include_directories(RhineLinuxDisplayRegression PRIVATE Qt/src)
target_link_libraries(RhineLinuxDisplayRegression PRIVATE Qt6::Core)
if(MSVC)
    target_compile_options(RhineLinuxDisplayRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_linux_display_regression platform.linux.select_display unit
               "Linux 显示环境判定"
               COMMAND RhineLinuxDisplayRegression)

qt_add_executable(
    RhineAudioStreamRegression
    Qt/tests/AudioStreamChecks.cpp
    Qt/src/AudioPlayer.cpp
    Qt/src/AudioSpectrum.cpp
    Qt/src/HttpAudioStream.cpp
    Qt/src/AudioCacheSession.cpp
    Qt/src/AudioCacheDevice.cpp
    Qt/src/LocalAudioCacheProxy.cpp
    Qt/src/storage/AudioCacheStore.cpp
    Qt/src/ProviderRegistry.cpp)
target_include_directories(RhineAudioStreamRegression PRIVATE Qt/src)
target_compile_definitions(RhineAudioStreamRegression PRIVATE RHINE_SQL_CACHE=$<BOOL:${RHINE_SQL_CACHE}>)
target_link_libraries(RhineAudioStreamRegression PRIVATE RhineAudioOutput Qt6::Core Qt6::Multimedia
                                                         Qt6::Network)
if(RHINE_SQL_CACHE)
    target_link_libraries(RhineAudioStreamRegression PRIVATE Qt6::Sql)
endif()
if(MSVC)
    target_compile_options(RhineAudioStreamRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_audio_stream_regression audio.stream.recover_truncation integration
               "流式音频读取与截断恢复"
               COMMAND RhineAudioStreamRegression)

qt_add_executable(
    RhineAudioCacheRegression
    Qt/tests/AudioCacheChecks.cpp
    Qt/src/storage/AudioCacheStore.cpp
    Qt/src/AudioCacheSession.cpp
    Qt/src/AudioCacheDevice.cpp
    Qt/src/LocalAudioCacheProxy.cpp)
target_include_directories(RhineAudioCacheRegression PRIVATE Qt/src)
target_compile_definitions(RhineAudioCacheRegression PRIVATE RHINE_SQL_CACHE=$<BOOL:${RHINE_SQL_CACHE}>)
target_link_libraries(RhineAudioCacheRegression PRIVATE Qt6::Core Qt6::Network)
if(RHINE_SQL_CACHE)
    target_link_libraries(RhineAudioCacheRegression PRIVATE Qt6::Sql)
endif()
if(MSVC)
    target_compile_options(RhineAudioCacheRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_audio_cache_regression audio.cache.manage_stream_data integration
               "音频缓存读写与复用"
               COMMAND RhineAudioCacheRegression)
if(WIN32 OR (APPLE AND NOT IOS))
    qt_add_executable(RhineGlobalShortcutRegression Qt/tests/GlobalShortcutChecks.cpp)
    target_link_libraries(RhineGlobalShortcutRegression PRIVATE RhineCore)
    if(MSVC)
        target_compile_options(RhineGlobalShortcutRegression PRIVATE /utf-8)
    endif()
    rhine_add_test(qt_global_shortcut_regression platform.shortcuts.register_hotkeys component
                   "全局快捷键注册与冲突处理"
                   COMMAND RhineGlobalShortcutRegression)
endif()
qt_add_executable(RhineTransitionAnalysisRegression Qt/tests/AudioTransitionAnalysisChecks.cpp)
target_include_directories(RhineTransitionAnalysisRegression PRIVATE Qt/src)
target_link_libraries(RhineTransitionAnalysisRegression PRIVATE Qt6::Core)
if(MSVC)
    target_compile_options(RhineTransitionAnalysisRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_transition_analysis_regression audio.transition.analyze_tracks unit
               "曲目过渡分析"
               COMMAND RhineTransitionAnalysisRegression)
qt_add_executable(
    RhineAudioOutputRegression
    Qt/tests/AudioOutputChecks.cpp
    Qt/src/AudioPlayer.cpp
    Qt/src/AudioSpectrum.cpp
    Qt/src/HttpAudioStream.cpp
    Qt/src/AudioCacheSession.cpp
    Qt/src/AudioCacheDevice.cpp
    Qt/src/LocalAudioCacheProxy.cpp
    Qt/src/storage/AudioCacheStore.cpp
    Qt/src/PlaybackDiagnostics.cpp
    Qt/src/ProviderRegistry.cpp)
target_include_directories(RhineAudioOutputRegression PRIVATE Qt/src)
target_compile_definitions(RhineAudioOutputRegression PRIVATE RHINE_SQL_CACHE=$<BOOL:${RHINE_SQL_CACHE}>)
target_link_libraries(RhineAudioOutputRegression PRIVATE RhineAudioOutput Qt6::Network)
if(RHINE_SQL_CACHE)
    target_link_libraries(RhineAudioOutputRegression PRIVATE Qt6::Sql)
endif()
if(MSVC)
    target_compile_options(RhineAudioOutputRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_audio_output_regression audio.output.negotiate_format integration
               "音频输出格式与信号处理" SERIAL
               COMMAND RhineAudioOutputRegression)
if(WIN32)
    foreach(target RhinePlatformRegression RhineAudioStreamRegression RhineAudioOutputRegression)
        target_link_libraries(${target} PRIVATE RhineWindowsTransition)
    endforeach()
    qt_add_executable(RhineWindowsTransitionRegression Qt/tests/AppleTransitionChecks.cpp
                      Qt/tests/WindowsTransitionAudioChecks.cpp)
    target_link_libraries(RhineWindowsTransitionRegression PRIVATE RhineWindowsTransition)
    target_compile_options(RhineWindowsTransitionRegression PRIVATE /utf-8)
    rhine_add_test(qt_windows_transition_regression audio.windows.transition_tracks integration
                   "Windows 音频过渡处理"
                   COMMAND RhineWindowsTransitionRegression)
    set_tests_properties(qt_windows_transition_regression PROPERTIES TIMEOUT 90)
    qt_add_executable(RhineWindowsPlaybackTransitionRegression Qt/tests/WindowsPlaybackTransitionChecks.cpp)
    target_link_libraries(RhineWindowsPlaybackTransitionRegression PRIVATE RhineCore)
    target_compile_options(RhineWindowsPlaybackTransitionRegression PRIVATE /utf-8)
    rhine_add_test(qt_windows_playback_transition_regression playback.windows.transition_on_device integration
                   "Windows 真实输出端点切歌" REQUIRES audio-output
                   COMMAND RhineWindowsPlaybackTransitionRegression)
    # Exercises a real audio endpoint; avoid contention with other device regressions.
    set_tests_properties(qt_windows_playback_transition_regression PROPERTIES TIMEOUT 70)
endif()
if(APPLE)
    foreach(target RhinePlatformRegression RhineAudioStreamRegression RhineAudioOutputRegression)
        target_link_libraries(${target} PRIVATE RhineApplePlayback)
    endforeach()
    if(NOT IOS)
        qt_add_executable(RhineAppleTransitionRegression Qt/tests/AppleTransitionChecks.cpp
                          Qt/tests/AppleTransitionAudioChecks.mm)
        target_link_libraries(RhineAppleTransitionRegression PRIVATE Qt6::Core RhineApplePlayback)
        target_compile_options(RhineAppleTransitionRegression
                               PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
        rhine_add_test(qt_apple_transition_regression audio.apple.transition_tracks integration
                       "Apple 音频过渡处理"
                       COMMAND RhineAppleTransitionRegression)
    endif()
endif()

rhine_add_test(qt_offline app.desktop.start_offline e2e
               "启动主程序并执行离线自检"
               COMMAND RhineMusicDatabase --self-test)
if(NOT IOS)
    target_sources(RhineMusicDatabase PRIVATE Qt/tests/LoginInputChecks.cpp)
    rhine_add_test(qt_login_input_regression ui.login.edit_credentials ui
                   "登录框文本输入"
                   COMMAND RhineMusicDatabase --self-test --login-input)
    rhine_add_test(qt_playlist_name_rotation_regression ui.playlist.rotate_name ui
                   "歌单名称跨屏幕方向编辑与提交"
                   COMMAND RhineMusicDatabase --self-test --playlist-input)
    set_tests_properties(qt_login_input_regression qt_playlist_name_rotation_regression PROPERTIES ENVIRONMENT
        "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software;RHINE_RESOURCES=${CMAKE_CURRENT_SOURCE_DIR}/output/resources")
endif()
set(RHINE_OFFLINE_QPA offscreen)
if(APPLE)
    # AVFoundation 的状态和跳转回调依赖 Cocoa 主事件循环。
    set(RHINE_OFFLINE_QPA cocoa)
endif()
if(NOT IOS)
    set(RHINE_PORTRAIT_FROST_BLUR_QPA ${RHINE_OFFLINE_QPA})
    if(WIN32)
        # 参考渲染需要原生 Windows QPA 才能建立 Vulkan 实例；offscreen 插件不支持 Vulkan。
        set(RHINE_PORTRAIT_FROST_BLUR_QPA windows)
    endif()
    rhine_add_test(qt_portrait_frost_blur_regression ui.portrait.render_frost_blur ui
                   "竖屏磨砂模糊渲染"
                   REQUIRES gpu
                   COMMAND RhineMusicDatabase --self-test --portrait-frost-blur)
    set_tests_properties(
        qt_portrait_frost_blur_regression
        PROPERTIES
            ENVIRONMENT
            "QT_QPA_PLATFORM=${RHINE_PORTRAIT_FROST_BLUR_QPA};RHINE_RESOURCES=${CMAKE_CURRENT_SOURCE_DIR}/output/resources")
endif()
set_tests_properties(
    qt_offline
    PROPERTIES
        ENVIRONMENT
        "QT_QPA_PLATFORM=${RHINE_OFFLINE_QPA};RHINE_RESOURCES=${CMAKE_CURRENT_SOURCE_DIR}/output/resources")

qt_add_executable(RhineGlyphsRegression Qt/tests/GlyphsChecks.cpp)
qt_add_executable(RhineDiscLabelCacheRegression Qt/tests/DiscLabelCacheChecks.cpp)
target_link_libraries(RhineDiscLabelCacheRegression PRIVATE RhineCore)
target_link_libraries(RhineGlyphsRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhineDiscLabelCacheRegression PRIVATE /utf-8)
    target_compile_options(RhineGlyphsRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_glyphs_regression render.text.resolve_glyphs component
               "字形查找与字体回退"
               COMMAND RhineGlyphsRegression "${CMAKE_CURRENT_SOURCE_DIR}/output/resources")
rhine_add_test(qt_disc_label_cache_regression render.disc.cache_labels component
               "唱片标签缓存"
               COMMAND RhineDiscLabelCacheRegression "${CMAKE_CURRENT_SOURCE_DIR}/output/resources")
if(WIN32)
    # offscreen 插件不使用 Windows 字体库，缺字回退需要原生平台插件；测试本身不创建窗口。
    set_tests_properties(qt_glyphs_regression qt_disc_label_cache_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=windows")
else()
    set_tests_properties(qt_glyphs_regression qt_disc_label_cache_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

qt_add_executable(RhineLocalFavoritesRegression Qt/tests/library/LocalFavoritesChecks.cpp)
target_link_libraries(RhineLocalFavoritesRegression PRIVATE RhineCore)
target_include_directories(RhineLocalFavoritesRegression PRIVATE Qt/src)
if(MSVC)
    target_compile_options(RhineLocalFavoritesRegression PRIVATE /utf-8)
endif()
find_package(Qt6 REQUIRED COMPONENTS Test)
rhine_discover_qt_tests(RhineLocalFavoritesRegression qt_local_favorites_regression library favorites integration ISSUE 244)

qt_add_executable(RhineLocalMetadataRegression Qt/tests/library/LocalMetadataChecks.cpp Qt/tests/library/LocalMetadataAudioFixtures.h)
target_link_libraries(RhineLocalMetadataRegression PRIVATE RhineCore)
target_include_directories(RhineLocalMetadataRegression PRIVATE Qt/src)
if(MSVC)
    target_compile_options(RhineLocalMetadataRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_local_metadata_regression library.metadata.parse_and_upgrade integration
               "本地音频标签、缓存升级与详情展示" ISSUE 241
               COMMAND RhineLocalMetadataRegression "${CMAKE_CURRENT_SOURCE_DIR}/output/resources")
set_tests_properties(qt_local_metadata_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

qt_add_executable(RhineSongIdVisibilityRegression Qt/tests/ui/SongIdVisibilityChecks.cpp)
target_link_libraries(RhineSongIdVisibilityRegression PRIVATE RhineCore)
target_include_directories(RhineSongIdVisibilityRegression PRIVATE Qt/src)
if(MSVC)
    target_compile_options(RhineSongIdVisibilityRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_song_id_visibility_regression ui.song_id.apply_visibility ui
               "歌曲 ID 开关持久化与档案、详情显示" ISSUE 240
               COMMAND RhineSongIdVisibilityRegression "${CMAKE_CURRENT_SOURCE_DIR}/output/resources")
set_tests_properties(qt_song_id_visibility_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

qt_add_executable(RhinePlaylistVisibilityRegression Qt/tests/library/PlaylistVisibilityChecks.cpp)
target_link_libraries(RhinePlaylistVisibilityRegression PRIVATE RhineCore)
target_include_directories(RhinePlaylistVisibilityRegression PRIVATE Qt/src)
if(MSVC)
    target_compile_options(RhinePlaylistVisibilityRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_playlist_visibility_regression library.playlist.hide_and_restore ui
               "歌单隐藏与恢复、插件设置" ISSUE 231
               COMMAND RhinePlaylistVisibilityRegression "${CMAKE_CURRENT_SOURCE_DIR}/output/resources")
set_tests_properties(qt_playlist_visibility_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

qt_add_executable(RhineNativeHudRegression Qt/tests/NativeHudChecks.cpp
                  Qt/tests/plugins/AccountReloadChecks.cpp)
# 每次启动均在初始化 Host 前建立独立 QTemporaryDir。
set_property(TARGET RhineNativeHudRegression PROPERTY RHINE_TEST_ISOLATED TRUE)
target_compile_definitions(RhineNativeHudRegression PRIVATE RHINE_HUD_REGRESSION_TEST_MAIN)
target_link_libraries(RhineNativeHudRegression PRIVATE RhineCore)
qt_add_resources(RhineNativeHudRegression "rhine_hud_test_animation" PREFIX "/animation"
                 BASE "Assets/animation" FILES Assets/animation/boot-tracks.json)
if(MSVC)
    target_compile_options(RhineNativeHudRegression PRIVATE /utf-8 /bigobj)
endif()
rhine_add_test(qt_native_hud_regression ui.hud.verify_navigation ui
               "原生面板布局、导航与交互"
               COMMAND RhineNativeHudRegression "${CMAKE_CURRENT_SOURCE_DIR}/output/resources")
set_tests_properties(qt_native_hud_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
if(WIN32 OR (APPLE AND NOT IOS) OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    rhine_add_test(qt_spotlight_search_regression ui.search.show_spotlight_results ui
                   "聚焦搜索与结果交互"
                   COMMAND RhineNativeHudRegression
                           "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --spotlight-search)
    rhine_add_test(qt_siren_spotlight_search_regression ui.search.show_siren_results ui
                   "塞壬音源聚焦搜索"
                   COMMAND RhineNativeHudRegression
                           "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --siren-spotlight-search)
    set_tests_properties(qt_spotlight_search_regression qt_siren_spotlight_search_regression
                         PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()
if(WIN32 OR APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_program(RHINE_QMLTESTRUNNER qmltestrunner HINTS "${Qt6_DIR}/../../../bin" NO_DEFAULT_PATH)
    if(NOT RHINE_QMLTESTRUNNER AND TARGET Qt6::qmltestrunner)
        set(RHINE_QMLTESTRUNNER "$<TARGET_FILE:Qt6::qmltestrunner>")
    endif()
    if(NOT RHINE_QMLTESTRUNNER)
        message(FATAL_ERROR "Desktop UI tests require qmltestrunner in this Qt kit")
    endif()
    rhine_discover_qml_tests("${CMAKE_CURRENT_SOURCE_DIR}/Qt/tests")
    # 设置表按进程缓存，各后端使用独立进程，无需打开音频设备。
    foreach(backend ffmpeg fallback)
        rhine_add_test(qt_playback_settings_${backend} playback.settings.select_${backend} component
                       "播放设置与 ${backend} 后端匹配"
                       COMMAND RhineNativeHudRegression --playback-settings ${backend})
        set_tests_properties(qt_playback_settings_${backend} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    endforeach()
    # 关闭音乐工作室时也要验证横屏和竖屏均不显示入口。
    rhine_add_test(qt_rehearsal_entry rehearsal.entry.follow_feature_flag ui
                   "横竖屏排练入口响应功能开关"
                   COMMAND RhineNativeHudRegression
                           "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --rehearsal-entry)
    set_tests_properties(qt_rehearsal_entry PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    rhine_add_test(qt_distribution_settings_regression ui.settings.follow_distribution ui
                   "设置项响应发行渠道"
                   COMMAND RhineNativeHudRegression
                           "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --distribution-settings)
    rhine_add_test(qt_settings_category_highlight_regression ui.settings.highlight_category ui
                   "设置分类高亮跟随选中项"
                   COMMAND RhineNativeHudRegression
                           "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --settings-category-highlight)
    set_tests_properties(qt_settings_category_highlight_regression qt_distribution_settings_regression
                         PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()
rhine_add_test(qt_archive_playback_source_regression ui.archive.resolve_playback_source ui
               "档案播放来源解析"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --archive-playback-source)
set_tests_properties(qt_archive_playback_source_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_playback_follow_guard_regression playback.follow.preserve_manual_selection ui
               "播放跟随保护手动选择"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --playback-follow-guard)
set_tests_properties(qt_playback_follow_guard_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_archive_disc_actions_regression ui.archive.handle_disc_actions ui
               "点击唱片执行配置的操作"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --archive-disc-actions)
set_tests_properties(qt_archive_disc_actions_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_archive_track_list_regression ui.archive.browse_tracks ui
               "档案曲目列表交互"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --archive-track-list)
set_tests_properties(qt_archive_track_list_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_portrait_cover_viewer_regression ui.portrait.view_cover ui
               "竖屏封面查看器交互"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --portrait-cover-viewer)
set_tests_properties(qt_portrait_cover_viewer_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_discovery_single_play_queue_regression playback.discovery.queue_single_track ui
               "发现页单曲播放队列"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --discovery-single-play-queue)
set_tests_properties(qt_discovery_single_play_queue_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_detail_autoplay_queue_regression playback.detail.queue_autoplay ui
               "详情页自动播放队列"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --detail-autoplay-queue)
set_tests_properties(qt_detail_autoplay_queue_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_portrait_quality_regression ui.portrait.select_quality ui
               "竖屏音质选择"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --portrait-quality)
set_tests_properties(qt_portrait_quality_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_song_detail_themes_regression ui.song_detail.switch_themes ui
               "歌曲详情主题切换"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --song-detail-themes)
set_tests_properties(qt_song_detail_themes_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_hud_glass_regression ui.hud.place_glass_surfaces ui
               "面板玻璃层数量与位置"
               COMMAND RhineNativeHudRegression "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --glass)
set_tests_properties(qt_hud_glass_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_modern_player_bar_regression ui.player.control_modern_bar ui
               "现代播放栏布局与控制"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --modern-player-bar)
set_tests_properties(qt_modern_player_bar_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_archive_overview_detail_regression ui.archive.navigate_overview_detail ui
               "档案总览与详情切换"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --archive-overview-detail)
set_tests_properties(qt_archive_overview_detail_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_plugin_initialization_regression plugin.lifecycle.initialize_provider integration
               "插件初始化与界面状态"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --plugin-initialization)
set_tests_properties(qt_plugin_initialization_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_plugin_install_deferral_regression plugin.install.defer_activation integration
               "插件安装延迟生效"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --plugin-install-deferral)
set_tests_properties(qt_plugin_install_deferral_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_netease_playlist_state_regression library.netease.track_playlist_state integration
               "网易云歌单状态同步"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --netease-playlist-state)
set_tests_properties(qt_netease_playlist_state_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_personal_liked_collection_regression library.favorites.show_personal_collection ui
               "我的音乐中展示喜欢的歌曲"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --personal-liked-collection)
set_tests_properties(qt_personal_liked_collection_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_hud_scroll_rails_regression ui.hud.scroll_with_rails ui
               "面板滚动条交互"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --hud-scroll-rails)
set_tests_properties(qt_hud_scroll_rails_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_album_scroll_rail_regression ui.album.scroll_with_rail ui
               "专辑滚动条交互"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --album-scroll-rail)
set_tests_properties(qt_album_scroll_rail_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_archive_scene_rebuild_policy_regression ui.archive.rebuild_scene ui
               "档案场景重建条件"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --archive-scene-rebuild-policy)
set_tests_properties(qt_archive_scene_rebuild_policy_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_account_cache_scope_regression account.cache.isolate_accounts integration
               "缓存按账号隔离"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --account-cache-scope)
set_tests_properties(qt_account_cache_scope_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_plugin_reload_expired_account_regression plugin.reload.handle_expired_account integration
               "插件重载处理过期账号"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --plugin-reload-expired-account)
set_tests_properties(qt_plugin_reload_expired_account_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_plugin_reload_inflight_archive_regression plugin.reload.clear_inflight_archive integration
               "插件重载清理未完成的档案请求"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --plugin-reload-inflight-archive)
set_tests_properties(qt_plugin_reload_inflight_archive_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_archive_removed_while_open_regression library.archive.handle_open_removal integration
               "当前打开的档案被删除"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --archive-removed-while-open)
set_tests_properties(qt_archive_removed_while_open_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_plugin_reload_account_requests_regression plugin.reload.isolate_account_requests integration
               "插件重载隔离账号请求"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --plugin-reload-account-requests)
set_tests_properties(qt_plugin_reload_account_requests_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_plugin_reload_archive_preservation_regression plugin.reload.preserve_archive integration
               "插件重载保留有效档案"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --plugin-reload-archive-preservation)
set_tests_properties(qt_plugin_reload_archive_preservation_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
rhine_add_test(qt_search_scroll_follow_regression ui.search.follow_selection ui
               "搜索结果滚动跟随选择"
               COMMAND RhineNativeHudRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" --search-scroll-follow)
set_tests_properties(qt_search_scroll_follow_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

if(RHINE_ENABLE_UPDATER)
    qt_add_executable(RhineUpdaterRegression Qt/tests/AppUpdaterChecks.cpp)
    target_link_libraries(RhineUpdaterRegression PRIVATE RhineCore)
    if(MSVC)
        target_compile_options(RhineUpdaterRegression PRIVATE /utf-8)
    endif()
    rhine_add_test(qt_updater_regression app.updater.check_release component
                   "更新检查与版本处理"
                   COMMAND RhineUpdaterRegression)
    set_tests_properties(qt_updater_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

qt_add_executable(RhineLocalMusicRegression Qt/tests/LocalMusicChecks.cpp)
target_link_libraries(RhineLocalMusicRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhineLocalMusicRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_local_music_regression library.local.manage_tracks integration
               "本地音乐索引与曲目管理"
               COMMAND RhineLocalMusicRegression "${CMAKE_CURRENT_SOURCE_DIR}/output/resources")
set_tests_properties(qt_local_music_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

qt_add_executable(RhineStorageRegression Qt/tests/StorageChecks.cpp)
target_link_libraries(RhineStorageRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhineStorageRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_storage_regression storage.cache.persist_data integration
               "存储持久化与缓存管理"
               COMMAND RhineStorageRegression "${CMAKE_CURRENT_SOURCE_DIR}/output/resources")
set_tests_properties(qt_storage_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

qt_add_executable(RhinePlaybackQueueRegression Qt/tests/PlaybackQueueChecks.cpp)
target_link_libraries(RhinePlaybackQueueRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhinePlaybackQueueRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_playback_queue_regression playback.queue.navigate_tracks component
               "播放队列与曲目切换"
               COMMAND RhinePlaybackQueueRegression)

qt_add_executable(RhinePlaybackReportRegression Qt/tests/PlaybackReportChecks.cpp)
target_link_libraries(RhinePlaybackReportRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhinePlaybackReportRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_playback_report_regression playback.report.record_progress component
               "播放记录与进度上报"
               COMMAND RhinePlaybackReportRegression)

qt_add_executable(RhineSleepTimerRegression Qt/tests/SleepTimerChecks.cpp)
target_include_directories(RhineSleepTimerRegression PRIVATE Qt/src)
target_link_libraries(RhineSleepTimerRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhineSleepTimerRegression PRIVATE /utf-8)
endif()
rhine_discover_qt_tests(RhineSleepTimerRegression qt_sleep_timer_regression playback timer unit)

qt_add_executable(RhineSettingsSchemaRegression Qt/tests/settings/SettingsSchemaChecks.cpp)
target_include_directories(RhineSettingsSchemaRegression PRIVATE Qt/src)
target_link_libraries(RhineSettingsSchemaRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhineSettingsSchemaRegression PRIVATE /utf-8)
endif()
rhine_discover_qt_tests(RhineSettingsSchemaRegression qt_settings_schema_regression settings schema unit)

if(APPLE OR WIN32)
    qt_add_executable(
        RhineDesktopLyricsSettingsRegression
        Qt/tests/lyrics/DesktopLyricsSettingsChecks.cpp
        Qt/src/DesktopLyricsSettings.cpp
        Qt/src/DesktopLyricsSettings.h)
    target_include_directories(RhineDesktopLyricsSettingsRegression PRIVATE Qt/src)
    target_link_libraries(RhineDesktopLyricsSettingsRegression PRIVATE RhineCore)
    if(MSVC)
        target_compile_options(RhineDesktopLyricsSettingsRegression PRIVATE /utf-8)
    endif()
    rhine_discover_qt_tests(RhineDesktopLyricsSettingsRegression qt_desktop_lyrics_settings_regression lyrics desktop unit)
endif()

qt_add_executable(RhinePlaybackQueueBoundaryRegression Qt/tests/playback/PlaybackQueueBoundaryChecks.cpp)
target_include_directories(RhinePlaybackQueueBoundaryRegression PRIVATE Qt/src)
target_link_libraries(RhinePlaybackQueueBoundaryRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhinePlaybackQueueBoundaryRegression PRIVATE /utf-8)
endif()
rhine_discover_qt_tests(RhinePlaybackQueueBoundaryRegression qt_playback_queue_boundary_regression playback queue unit)

qt_add_executable(RhineLyricsControllerRegression Qt/tests/lyrics/LyricsControllerChecks.cpp)
target_include_directories(RhineLyricsControllerRegression PRIVATE Qt/src)
target_link_libraries(RhineLyricsControllerRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhineLyricsControllerRegression PRIVATE /utf-8)
endif()
rhine_discover_qt_tests(RhineLyricsControllerRegression qt_lyrics_controller_regression lyrics controller unit)

qt_add_executable(RhineCommentsControllerRegression Qt/tests/comments/CommentsControllerChecks.cpp)
target_include_directories(RhineCommentsControllerRegression PRIVATE Qt/src)
target_link_libraries(RhineCommentsControllerRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhineCommentsControllerRegression PRIVATE /utf-8)
endif()
rhine_discover_qt_tests(RhineCommentsControllerRegression qt_comments_controller_regression social comments component)

qt_add_executable(RhineSourcePolicyRegression Qt/tests/source/SourcePolicyChecks.cpp)
target_include_directories(RhineSourcePolicyRegression PRIVATE Qt/src)
target_link_libraries(RhineSourcePolicyRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhineSourcePolicyRegression PRIVATE /utf-8)
endif()
rhine_discover_qt_tests(RhineSourcePolicyRegression qt_source_policy_regression source policy unit)

qt_add_executable(RhineLocalCollectionsRegression Qt/tests/library/LocalCollectionsChecks.cpp)
target_include_directories(RhineLocalCollectionsRegression PRIVATE Qt/src)
target_link_libraries(RhineLocalCollectionsRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhineLocalCollectionsRegression PRIVATE /utf-8)
endif()
rhine_discover_qt_tests(RhineLocalCollectionsRegression qt_local_collections_regression library collections unit)

if(RHINE_ENABLE_DSP)
    qt_add_executable(RhineAutoEqRegression Qt/tests/audio/AutoEqChecks.cpp)
    target_include_directories(RhineAutoEqRegression PRIVATE Qt/src)
    target_link_libraries(RhineAutoEqRegression PRIVATE RhineCore)
    if(MSVC)
        target_compile_options(RhineAutoEqRegression PRIVATE /utf-8)
    endif()
    rhine_discover_qt_tests(RhineAutoEqRegression qt_autoeq_regression audio autoeq unit)
endif()

qt_add_executable(RhineDesktopLyricsLayoutRegression Qt/tests/lyrics/DesktopLyricsLayoutChecks.cpp)
target_include_directories(RhineDesktopLyricsLayoutRegression PRIVATE Qt/src)
target_link_libraries(RhineDesktopLyricsLayoutRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhineDesktopLyricsLayoutRegression PRIVATE /utf-8)
endif()
rhine_discover_qt_tests(RhineDesktopLyricsLayoutRegression qt_desktop_lyrics_layout_regression lyrics layout unit)

qt_add_executable(RhineHudScrollRegression Qt/tests/ui/HudScrollChecks.cpp)
target_include_directories(RhineHudScrollRegression PRIVATE Qt/src)
target_link_libraries(RhineHudScrollRegression PRIVATE Qt6::Core)
if(MSVC)
    target_compile_options(RhineHudScrollRegression PRIVATE /utf-8)
endif()
rhine_discover_qt_tests(RhineHudScrollRegression qt_hud_scroll_regression ui scroll unit)

qt_add_executable(RhinePluginPackageRegression Qt/tests/plugins/PluginPackageChecks.cpp)
target_include_directories(RhinePluginPackageRegression PRIVATE Qt/src)
target_link_libraries(RhinePluginPackageRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhinePluginPackageRegression PRIVATE /utf-8)
endif()
rhine_discover_qt_tests(RhinePluginPackageRegression qt_plugin_package_regression plugin package unit)

qt_add_executable(RhineStorageBoundaryRegression Qt/tests/storage/StorageBoundaryChecks.cpp)
target_include_directories(RhineStorageBoundaryRegression PRIVATE Qt/src)
target_link_libraries(RhineStorageBoundaryRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhineStorageBoundaryRegression PRIVATE /utf-8)
endif()
rhine_discover_qt_tests(RhineStorageBoundaryRegression qt_storage_boundary_regression storage portable unit)

if(RHINE_ENABLE_SENTRY AND (WIN32 OR APPLE) AND NOT RHINE_IN_PROCESS_PLAYBACK)
    qt_add_executable(RhineDiagnosticsSafetyRegression Qt/tests/diagnostics/DiagnosticsSafetyChecks.cpp)
    target_include_directories(RhineDiagnosticsSafetyRegression PRIVATE Qt/src)
    target_link_libraries(RhineDiagnosticsSafetyRegression PRIVATE RhineCore)
    if(MSVC)
        target_compile_options(RhineDiagnosticsSafetyRegression PRIVATE /utf-8)
    endif()
    rhine_discover_qt_tests(RhineDiagnosticsSafetyRegression qt_diagnostics_safety_regression diagnostics safety unit)
endif()

qt_add_executable(RhineResponsiveLayoutRegression Qt/tests/ui/ResponsiveLayoutChecks.cpp)
target_include_directories(RhineResponsiveLayoutRegression PRIVATE Qt/src)
target_link_libraries(RhineResponsiveLayoutRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhineResponsiveLayoutRegression PRIVATE /utf-8)
endif()
rhine_discover_qt_tests(RhineResponsiveLayoutRegression qt_responsive_layout_regression mobile layout unit)

qt_add_executable(RhineArchiveDoubleClickRegression Qt/tests/ArchiveDoubleClickChecks.cpp)
target_include_directories(RhineArchiveDoubleClickRegression PRIVATE Qt/src)
target_link_libraries(RhineArchiveDoubleClickRegression PRIVATE Qt6::Core)
if(MSVC)
    target_compile_options(RhineArchiveDoubleClickRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_archive_double_click_regression ui.archive.preview_then_play component
               "单击预览与双击播放"
               COMMAND RhineArchiveDoubleClickRegression)

qt_add_executable(RhineMvRegression Qt/tests/MvChecks.cpp Qt/src/MvController.cpp Qt/src/MvController.h
                  Qt/src/DesktopWallpaper.cpp Qt/src/DesktopWallpaper.h)
target_include_directories(RhineMvRegression PRIVATE Qt/src)
target_link_libraries(RhineMvRegression PRIVATE RhineCore)
if(MSVC)
    target_compile_options(RhineMvRegression PRIVATE /utf-8)
endif()
rhine_add_test(qt_mv_regression playback.mv.control_video integration
               "音乐视频播放控制"
               COMMAND RhineMvRegression
                       "${CMAKE_CURRENT_SOURCE_DIR}/output/resources" "${CMAKE_CURRENT_SOURCE_DIR}/Qt/tests/fixtures/mv-sample.json")
set_tests_properties(qt_mv_regression
                     PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_FORCE_STDERR_LOGGING=1" TIMEOUT 45)
qt_add_executable(RhineSpectrumRegression Qt/tests/SpectrumChecks.cpp)
target_include_directories(RhineSpectrumRegression PRIVATE Qt/src)
target_link_libraries(RhineSpectrumRegression PRIVATE RhineCore)
rhine_add_test(qt_spectrum_regression audio.spectrum.analyze_samples unit
               "音频频谱分析"
               COMMAND RhineSpectrumRegression)
rhine_add_test(qt_spectrum_benchmark audio.spectrum.measure_fft benchmark
               "固定双声道采样的 FFT 耗时" COMMAND RhineSpectrumRegression --benchmark)

# Fence-only acquire 純狀態機回歸（header-only，不需要 GPU 或顯示視窗）。
find_package(Vulkan QUIET)
if(TARGET Vulkan::Vulkan OR Vulkan_INCLUDE_DIR)
    qt_add_executable(RhineVulkanAcquireStateTests Qt/tests/VulkanAcquireStateTests.cpp)
    target_include_directories(RhineVulkanAcquireStateTests PRIVATE Qt/src)
    if(Vulkan_INCLUDE_DIR)
        target_include_directories(RhineVulkanAcquireStateTests PRIVATE "${Vulkan_INCLUDE_DIR}")
    endif()
    target_link_libraries(RhineVulkanAcquireStateTests PRIVATE Qt6::Core)
    if(TARGET Vulkan::Vulkan)
        target_link_libraries(RhineVulkanAcquireStateTests PRIVATE Vulkan::Vulkan)
    endif()
    if(MSVC)
        target_compile_options(RhineVulkanAcquireStateTests PRIVATE /utf-8)
    endif()
    rhine_add_test(qt_vulkan_acquire_state_regression render.vulkan.acquire_state unit
                   "Vulkan acquire 状态机"
                   COMMAND RhineVulkanAcquireStateTests)
endif()
if(WIN32)
    # Explicit desktop integration probe; default CTest must never alter the user's desktop.
    qt_add_executable(RhineWallpaperProbe Qt/tests/WallpaperChecks.cpp Qt/src/DesktopWallpaper.cpp
                      Qt/src/DesktopWallpaper.h)
    set_target_properties(RhineWallpaperProbe PROPERTIES EXCLUDE_FROM_ALL TRUE)
    target_include_directories(RhineWallpaperProbe PRIVATE Qt/src)
    target_link_libraries(RhineWallpaperProbe PRIVATE Qt6::Quick Qt6::Multimedia user32)
    if(MSVC)
        target_compile_options(RhineWallpaperProbe PRIVATE /utf-8)
    endif()
endif()

# FG 闸门探针：验证「setQueueSubmitParams 对离屏帧生效」与「共享 device 上能建交换链」。 需要真实 GPU + 显示服务（或 xvfb + lavapipe），CI runner 没有
# GPU，所以**不进默认 CTest 集合**：构建后用 `output/qt-build/RhineFgGateProbe` 手动运行，用它给出 "FG 架构成不成立"的硬结论。
if(RHINE_FFX_VK_AVAILABLE AND TARGET Qt6::GuiPrivate)
    # EXCLUDE_FROM_ALL：这是排障用的一次性探针，不该占用默认构建与 CI 的时间。 需要时显式 cmake --build output/qt-build --target
    # RhineFgGateProbe。
    qt_add_executable(RhineFgGateProbe Qt/tests/FgGateProbe.cpp)
    set_target_properties(RhineFgGateProbe PROPERTIES EXCLUDE_FROM_ALL TRUE)
    target_include_directories(RhineFgGateProbe PRIVATE Qt/src)
    target_sources(RhineFgGateProbe PRIVATE Qt/src/fg/VulkanPresenter.cpp Qt/src/fg/VulkanPresenter.h)
    target_compile_definitions(RhineFgGateProbe PRIVATE RHINE_FFX_VK_AVAILABLE=1)
    target_link_libraries(RhineFgGateProbe PRIVATE Qt6::Quick Qt6::GuiPrivate)
    if(MSVC)
        target_compile_options(RhineFgGateProbe PRIVATE /utf-8)
    else()
        # 保留符号：探针崩在 Qt 内部时，只有带 -g 才能看出是哪一步。
        target_compile_options(RhineFgGateProbe PRIVATE -g)
        target_link_options(RhineFgGateProbe PRIVATE -g)
    endif()
endif()

# Issue #271 回饋 R2：以假 Vulkan 回呼驅動 VulkanPresenter 的有界空閒探針、held
# 延後重建與 present fallback；不需要 GPU，僅供回歸測試。
if(RHINE_FFX_VK_AVAILABLE AND TARGET Qt6::GuiPrivate AND TARGET Qt6::Gui)
    qt_add_executable(RhineIssue271R2Regression Qt/tests/Issue271R2Checks.cpp)
    target_include_directories(RhineIssue271R2Regression PRIVATE Qt/src)
    target_link_libraries(RhineIssue271R2Regression PRIVATE Qt6::Gui Qt6::GuiPrivate)
    if(MSVC)
        target_compile_options(RhineIssue271R2Regression PRIVATE /utf-8)
    endif()
    rhine_add_test(qt_vulkan_presenter_regression render.vulkan.presenter_idle unit
                   "VulkanPresenter 空闲探针与延迟重建"
                   COMMAND RhineIssue271R2Regression)
endif()

# Issue #271 R3：FgBackend 有界 GPU 空閒探針與 resize/release 延後路徑回歸。
if(RHINE_FFX_VK_AVAILABLE AND TARGET FidelityFX::SDK AND TARGET Qt6::GuiPrivate AND TARGET Qt6::Gui)
    qt_add_executable(RhineIssue271R2FaultRegression Qt/tests/Issue271FgBackendChecks.cpp)
    target_include_directories(RhineIssue271R2FaultRegression PRIVATE Qt/src)
    target_compile_definitions(RhineIssue271R2FaultRegression PRIVATE RHINE_FSR3_VULKAN=1)
    target_link_libraries(RhineIssue271R2FaultRegression PRIVATE Qt6::Gui Qt6::GuiPrivate FidelityFX::SDK)
    # FidelityFX::SDK 的 Vulkan 依赖 PUBLIC 传播，使 vulkan-1.dll 成为加载期依赖；无 Vulkan 运行库时会在 main() 的 return 77 跳过逻辑前以 0xc0000135 退出，故改为延迟加载。
    if(MSVC)
        target_compile_options(RhineIssue271R2FaultRegression PRIVATE /utf-8)
        target_link_options(RhineIssue271R2FaultRegression PRIVATE "/DELAYLOAD:vulkan-1.dll")
        target_link_libraries(RhineIssue271R2FaultRegression PRIVATE delayimp)
    endif()
    rhine_add_test(qt_fg_backend_idle_regression render.vulkan.fg_backend_idle integration
                   "FgBackend 空闲探针与延迟释放" REQUIRES vulkan
                   COMMAND RhineIssue271R2FaultRegression)
    if(WIN32)
        set_tests_properties(qt_fg_backend_idle_regression PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=windows")
    endif()
endif()

if(WIN32 OR APPLE)
    target_sources(RhineAudioStreamRegression PRIVATE Qt/src/AppStorage.cpp)
    target_sources(RhineAudioOutputRegression PRIVATE Qt/src/AppStorage.cpp)
endif()
if(WIN32)
    target_include_directories(RhineAudioPlaybackRegression PRIVATE Qt/src)
    target_link_libraries(RhineAudioPlaybackRegression PRIVATE RhineAudioOutput)
endif()

if(WIN32 AND RHINE_ENABLE_D3D12_BACKEND)
    qt_add_executable(
        RhinePresentationBackendRegression Qt/tests/PresentationBackendChecks.cpp
        Qt/src/CrashDiagnostics.cpp Qt/src/render/RhiPresentationBackend.cpp
        Qt/src/render/PresentationWindow.cpp Qt/src/render/SceneLayerHost.cpp
        Qt/src/WindowsRoundedCorners.cpp)
    if(RHINE_FFX_VK_AVAILABLE AND TARGET Qt6::GuiPrivate)
        target_sources(RhinePresentationBackendRegression PRIVATE
            Qt/src/AppStorage.cpp Qt/src/fg/VulkanPresenter.cpp
            Qt/src/render/VulkanPresentationBackend.cpp)
        target_compile_definitions(RhinePresentationBackendRegression PRIVATE
            RHINE_ISSUE271_VULKAN_BACKEND_TEST=1
            RHINE_VULKAN_PRESENTATION=1)
    endif()
    set_target_properties(RhinePresentationBackendRegression PROPERTIES QT_QML_MODULE_NO_IMPORT_SCAN TRUE)
    target_include_directories(RhinePresentationBackendRegression PRIVATE Qt/src)
    target_link_libraries(RhinePresentationBackendRegression PRIVATE Qt6::Quick Qt6::GuiPrivate dwmapi)
    target_compile_options(RhinePresentationBackendRegression PRIVATE /utf-8)
    rhine_add_test(qt_d3d12_presentation_regression render.d3d12.present_frames integration
                   "D3D12 画面提交" REQUIRES d3d12
                   COMMAND RhinePresentationBackendRegression)
    rhine_add_test(qt_windows_vulkan_overlay_regression render.vulkan.present_overlay integration
                   "Windows Vulkan 叠加层呈现" REQUIRES vulkan
                   COMMAND RhinePresentationBackendRegression --vulkan)
    rhine_add_test(qt_windows_vulkan_backend_regression render.vulkan.present_backend integration
                   "Windows Vulkan 后端呈现" REQUIRES vulkan
                   COMMAND RhinePresentationBackendRegression --vulkan-backend)
endif()

# 所有桌面 CTest 及其子进程都禁止 Host 访问平台凭据，包括走正式启动路径的用例。
get_property(rhine_regression_tests DIRECTORY PROPERTY TESTS)
set_property(TEST ${rhine_regression_tests} APPEND PROPERTY ENVIRONMENT "RHINE_DISABLE_PLATFORM_CREDENTIALS=1")
