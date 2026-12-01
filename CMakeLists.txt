cmake_minimum_required(VERSION 3.28)
project(Virela VERSION 1.0.4 LANGUAGES C CXX)

if(APPLE)
    enable_language(OBJCXX)
    set(CMAKE_OBJCXX_STANDARD 20)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
    option(VIRELA_MACOS_BUNDLE "Build macOS .app bundle" ON)
endif()

option(VIRELA_BUILD_TESTS "Build automated unit tests" ON)
option(VIRELA_ENABLE_ASAN "Enable AddressSanitizer/LeakSanitizer (Linux/Clang/GCC)" OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

find_package(Qt6 6.9 REQUIRED COMPONENTS
    Core
    Gui
    Network
    Qml
    Quick
    QuickControls2
    QuickDialogs2
    LinguistTools
)

if(VIRELA_BUILD_TESTS)
    find_package(Qt6 6.9 REQUIRED COMPONENTS Test)
endif()

if(APPLE)
    find_package(Iconv REQUIRED)
elseif(UNIX)
    find_package(Qt6 6.9 QUIET COMPONENTS DBus)
endif()

find_package(FFmpeg REQUIRED)

qt_standard_project_setup(
    REQUIRES 6.9
    I18N_SOURCE_LANGUAGE en
    I18N_TRANSLATED_LANGUAGES zh_CN en_US
)

if(VIRELA_ENABLE_ASAN AND NOT MSVC)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

# ---- Third-party lightweight static libraries ----
add_library(virela_miniaudio STATIC
    third_party/miniaudio/miniaudio_impl.c
)
target_include_directories(virela_miniaudio PUBLIC third_party/miniaudio)
if(UNIX AND NOT APPLE)
    target_link_libraries(virela_miniaudio PUBLIC dl pthread m)
elseif(APPLE)
    target_link_libraries(virela_miniaudio PUBLIC
        "-framework CoreFoundation" "-framework CoreAudio" "-framework AudioToolbox" pthread m
    )
elseif(WIN32)
    target_link_libraries(virela_miniaudio PUBLIC ole32 uuid)
endif()

add_library(virela_sqlite3 STATIC
    third_party/sqlite3/sqlite3.c
)
target_include_directories(virela_sqlite3 PUBLIC third_party/sqlite3)
target_compile_definitions(virela_sqlite3 PRIVATE
    SQLITE_ENABLE_FTS5=1
    SQLITE_THREADSAFE=1
    SQLITE_DEFAULT_MEMSTATUS=0
    SQLITE_OMIT_DEPRECATED=1
)
if(UNIX AND NOT APPLE)
    target_link_libraries(virela_sqlite3 PUBLIC dl pthread m)
elseif(APPLE)
    target_link_libraries(virela_sqlite3 PUBLIC dl pthread m)
endif()

# ---- Core C++ library (shared by app and automated unit tests) ----
set(VIRELA_CORE_SOURCES
    src/audio/AudioTypes.h
    src/audio/AudioRingBuffer.h
    src/audio/FFmpegDecoder.h
    src/audio/FFmpegDecoder.cpp
    src/audio/IAudioOutput.h
    src/audio/MiniAudioOutput.h
    src/audio/MiniAudioOutput.cpp
    src/audio/PlaybackEngine.h
    src/audio/PlaybackEngine.cpp
    src/audio/dsp/BiquadEq.h
    src/audio/dsp/BiquadEq.cpp
    src/audio/dsp/ReplayGainProcessor.h
    src/audio/dsp/FftAnalyzer.h
    src/audio/dsp/FftAnalyzer.cpp
    src/core/TextEncodingHelper.h
    src/core/TextEncodingHelper.cpp
    src/core/AppSettings.h
    src/core/AppSettings.cpp
    src/core/MemoryStats.h
    src/core/WindowLayout.h
    src/core/ThemeManager.h
    src/core/ThemeManager.cpp
    src/core/PlaybackController.h
    src/core/PlaybackController.cpp
    src/library/CueParser.h
    src/library/CueParser.cpp
    src/library/M3uPlaylistIO.h
    src/library/M3uPlaylistIO.cpp
    src/library/LibraryDatabase.h
    src/library/LibraryDatabase.cpp
    src/library/CoverArtProvider.h
    src/library/CoverArtProvider.cpp
    src/library/LibraryScanner.h
    src/library/LibraryScanner.cpp
    src/lyrics/LyricsParser.h
    src/lyrics/LyricsParser.cpp
    src/lyrics/LyricsController.h
    src/lyrics/LyricsController.cpp
    src/models/LibraryModels.h
    src/models/LibraryModels.cpp
    src/ui/SpectrumVisualizerItem.h
    src/ui/SpectrumVisualizerItem.cpp
    src/ui/EqCurveItem.h
    src/ui/EqCurveItem.cpp
    src/ui/FluidAuroraItem.h
    src/ui/FluidAuroraItem.cpp
    src/ui/IconImageProvider.h
    src/ui/IconImageProvider.cpp
    src/platform/PlatformBridge.h
    src/platform/PlatformBridge.cpp
    src/platform/ManagedProcess.h
    src/platform/ManagedProcess.cpp
    src/online/AudioMetadataWriter.h
    src/online/AudioMetadataWriter.cpp
    src/online/LocalBackendManager.h
    src/online/LocalBackendManager.cpp
    src/online/LxSourceBridge.h
    src/online/LxSourceBridge.cpp
    src/online/StreamCacheManager.h
    src/online/StreamCacheManager.cpp
    src/online/OnlineMusicService.h
    src/online/OnlineMusicService.cpp
    src/online/OnlineMusicController.h
    src/online/OnlineMusicController.cpp
)

if(WIN32)
    list(APPEND VIRELA_CORE_SOURCES
        src/platform/win32/Win32WindowHelper.h
        src/platform/win32/Win32WindowHelper.cpp
        src/platform/win32/Win32TrayIcon.h
        src/platform/win32/Win32TrayIcon.cpp
        src/platform/win32/Win32GlobalHotkey.h
        src/platform/win32/Win32GlobalHotkey.cpp
        src/platform/win32/Win32SmtcController.h
        src/platform/win32/Win32SmtcController.cpp
    )
endif()

if(APPLE)
    list(APPEND VIRELA_CORE_SOURCES
        src/platform/macos/MacWindowHelper.h
        src/platform/macos/MacWindowHelper.mm
    )
elseif(UNIX AND Qt6DBus_FOUND)
    list(APPEND VIRELA_CORE_SOURCES
        src/platform/linux/LinuxMprisController.h
        src/platform/linux/LinuxMprisController.cpp
    )
endif()

add_library(virela_core STATIC ${VIRELA_CORE_SOURCES})
qt_add_resources(virela_core "virela_lx_runner" PREFIX "/" FILES resources/lx_source_runner.mjs)
target_include_directories(virela_core PUBLIC src)
target_link_libraries(virela_core PUBLIC
    Qt6::Core
    Qt6::Gui
    Qt6::Network
    Qt6::Qml
    Qt6::Quick
    FFmpeg::avformat
    FFmpeg::avcodec
    FFmpeg::avutil
    FFmpeg::swresample
    virela_miniaudio
    virela_sqlite3
)

if(WIN32)
    target_link_libraries(virela_core PUBLIC
        dwmapi
        shell32
        user32
        psapi
        ole32
    )
    if(MSVC)
        target_link_libraries(virela_core PUBLIC runtimeobject)
    endif()
    target_compile_definitions(virela_core PUBLIC UNICODE _UNICODE NOMINMAX)
    set_target_properties(virela_core PROPERTIES AUTOMOC_MOC_OPTIONS "-D_WIN32")
elseif(APPLE)
    target_link_libraries(virela_core PRIVATE Iconv::Iconv "-framework AppKit" "-framework QuartzCore")
elseif(UNIX AND Qt6DBus_FOUND)
    target_link_libraries(virela_core PUBLIC Qt6::DBus)
    target_compile_definitions(virela_core PUBLIC VIRELA_HAS_DBUS_MPRIS=1)
endif()

if(MSVC)
    target_compile_options(virela_core PRIVATE /W4 /wd4324 /permissive- /utf-8)
else()
    target_compile_options(virela_core PRIVATE -Wall -Wextra)
endif()

# ---- Application executable + QML module ----
set(VIRELA_APP_SOURCES src/main.cpp)
if(WIN32)
    list(APPEND VIRELA_APP_SOURCES resources/virela.rc)
    set_property(SOURCE resources/virela.rc APPEND PROPERTY OBJECT_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/resources/virela.ico"
    )
endif()

qt_add_executable(virela
    ${VIRELA_APP_SOURCES}
)

qt_add_resources(virela "virela_app_icon"
    PREFIX "/"
    FILES resources/virela.ico resources/virela.png
)

set_source_files_properties(qml/theme/DesignTokens.qml PROPERTIES
    QT_QML_SINGLETON_TYPE TRUE
)

qt_add_qml_module(virela
    URI Virela.UI
    VERSION 1.0
    QML_FILES
        qml/Main.qml
        qml/theme/DesignTokens.qml
        qml/components/IconGlyph.qml
        qml/components/AmbientBackdrop.qml
        qml/components/FormatBadge.qml
        qml/components/GlassPanel.qml
        qml/components/ThemeTransitionOverlay.qml
        qml/components/HeroTransitionLayer.qml
        qml/components/NavigationRail.qml
        qml/components/VinylDiscItem.qml
        qml/components/VinylCoverMask.qml
        qml/components/VirelaButton.qml
        qml/components/VirelaSwitch.qml
        qml/components/VirelaSlider.qml
        qml/components/VirelaComboBox.qml
        qml/components/NowPlayingBars.qml
        qml/components/TitleBar.qml
        qml/components/SearchSuggestionsPopover.qml
        qml/components/AppDialogs.qml
        qml/components/Sidebar.qml
        qml/components/PlaybackBar.qml
        qml/components/QueueDrawer.qml
        qml/components/TrackInfoDialog.qml
        qml/components/VirelaConfirmDialog.qml
        qml/components/VirelaMenuItem.qml
        qml/components/TrackSelectionBar.qml
        qml/components/TrackSelectionCheck.qml
        qml/views/TracksView.qml
        qml/views/AlbumsView.qml
        qml/views/ArtistsView.qml
        qml/views/FoldersView.qml
        qml/views/LocalMusicHubView.qml
        qml/views/DownloadsView.qml
        qml/views/NowPlayingOverlay.qml
        qml/views/FocusStage.qml
        qml/views/EqDrawer.qml
        qml/views/SettingsView.qml
        qml/views/OnlineMusicView.qml
        qml/windows/MiniPlayerWindow.qml
)

qt_add_translations(virela
    TS_FILES
        translations/virela_zh_CN.ts
        translations/virela_en_US.ts
    RESOURCE_PREFIX "/i18n"
)

target_link_libraries(virela PRIVATE
    virela_core
    Qt6::Quick
    Qt6::QuickControls2
    Qt6::QuickDialogs2
)

set_target_properties(virela PROPERTIES
    WIN32_EXECUTABLE TRUE
    MACOSX_BUNDLE FALSE
)
if(WIN32)
    set_target_properties(virela PROPERTIES OUTPUT_NAME "Virela")
elseif(APPLE AND VIRELA_MACOS_BUNDLE)
    set_target_properties(virela PROPERTIES
        OUTPUT_NAME "Virela"
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/resources/Info.plist.in"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
    )
elseif(UNIX AND NOT APPLE)
    include(GNUInstallDirs)
    install(TARGETS virela RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
    install(FILES resources/virela.desktop DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
    install(FILES resources/virela.png DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/256x256/apps")
endif()

if(UNIX AND FFMPEG_ROOT)
    set_target_properties(virela PROPERTIES
        BUILD_RPATH "${FFMPEG_ROOT}/lib"
    )
endif()

if(WIN32 AND FFMPEG_RUNTIME_DLLS)
    foreach(_dll ${FFMPEG_RUNTIME_DLLS})
        add_custom_command(TARGET virela POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_dll}" "$<TARGET_FILE_DIR:virela>"
        )
    endforeach()
endif()

# ---- Automated Unit Tests ----
if(VIRELA_BUILD_TESTS)
    enable_testing()

    function(virela_add_test test_name test_src)
        add_executable(${test_name} ${test_src})
        target_link_libraries(${test_name} PRIVATE virela_core Qt6::Test)
        if(UNIX AND FFMPEG_ROOT)
            set_target_properties(${test_name} PROPERTIES BUILD_RPATH "${FFMPEG_ROOT}/lib")
        endif()
        add_test(NAME ${test_name} COMMAND ${test_name})
        if(WIN32)
            set(_test_path_mods "")
            if(FFMPEG_BIN_DIR)
                list(APPEND _test_path_mods "PATH=path_list_prepend:${FFMPEG_BIN_DIR}")
            endif()
            list(APPEND _test_path_mods "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")
            set_tests_properties(${test_name} PROPERTIES ENVIRONMENT_MODIFICATION "${_test_path_mods}")
        endif()
    endfunction()

    virela_add_test(test_ring_buffer tests/test_ring_buffer.cpp)
    virela_add_test(test_text_encoding tests/test_text_encoding.cpp)
    virela_add_test(test_ffmpeg_decoder tests/test_ffmpeg_decoder.cpp)
    if(FFMPEG_EXECUTABLE)
        target_compile_definitions(test_ffmpeg_decoder PRIVATE
            VIRELA_FFMPEG_EXECUTABLE="${FFMPEG_EXECUTABLE}"
        )
    endif()
    if(FFMPEG_BIN_DIR)
        target_compile_definitions(test_ffmpeg_decoder PRIVATE
            VIRELA_FFMPEG_BIN_DIR="${FFMPEG_BIN_DIR}"
        )
    endif()
    if(WIN32 AND FFMPEG_RUNTIME_DLLS)
        foreach(_dll ${FFMPEG_RUNTIME_DLLS})
            add_custom_command(TARGET test_ffmpeg_decoder POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_dll}" "$<TARGET_FILE_DIR:test_ffmpeg_decoder>"
            )
        endforeach()
    endif()
    virela_add_test(test_library_and_parsers tests/test_library_and_parsers.cpp)
    virela_add_test(test_dsp_and_fft tests/test_dsp_and_fft.cpp)
    virela_add_test(test_online_music tests/test_online_music.cpp)
    if(FFMPEG_EXECUTABLE)
        target_compile_definitions(test_online_music PRIVATE
            VIRELA_FFMPEG_EXECUTABLE="${FFMPEG_EXECUTABLE}"
        )
    endif()
    if(FFMPEG_BIN_DIR)
        target_compile_definitions(test_online_music PRIVATE
            VIRELA_FFMPEG_BIN_DIR="${FFMPEG_BIN_DIR}"
        )
    endif()
    if(WIN32 AND FFMPEG_RUNTIME_DLLS)
        foreach(_dll ${FFMPEG_RUNTIME_DLLS})
            add_custom_command(TARGET test_online_music POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_dll}" "$<TARGET_FILE_DIR:test_online_music>"
            )
        endforeach()
    endif()
endif()
