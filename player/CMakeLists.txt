include(GNUInstallDirs)

find_package(Qt6 6.7 REQUIRED COMPONENTS
    Core
    Gui
    Qml
    Quick
    QuickControls2
    OpenGL
    ShaderTools
    Network
    DBus
    Multimedia
)
find_package(Qt6 6.7 OPTIONAL_COMPONENTS GuiPrivate)
if(NOT TARGET Qt6::GuiPrivate)
    message(FATAL_ERROR "Qt6 GuiPrivate headers (rhi/qrhi.h) are required for the QQuickRhiItem video pipeline")
endif()
find_package(PkgConfig REQUIRED)
find_library(LUMA_EGL_LIBRARY NAMES EGL REQUIRED)
find_library(LUMA_GL_LIBRARY NAMES GL REQUIRED)
find_package(Vulkan REQUIRED)

pkg_check_modules(MPV REQUIRED IMPORTED_TARGET mpv>=2.0)
# LNX-12: mpv.pc Version is libmpv client API version (2.0≈mpv 0.35, 2.2≈0.37, 2.5≈0.40/0.41, 2.6≈0.42),
# NOT the mpv release version. Log clearly so packagers know what runtime capabilities are present.
message(STATUS "LumaCinema libmpv client API version: ${MPV_VERSION} (2.0≈mpv 0.35, 2.2≈0.37, 2.5≈0.40/0.41, 2.6≈0.42)")
if(MPV_VERSION VERSION_LESS "2.2")
    message(STATUS "LumaCinema notice: libmpv API ${MPV_VERSION} (<2.2 / mpv 0.37) detected; Direct HDR & newer subtitle/HDR options will adapt at runtime")
endif()
pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
pkg_check_modules(WAYLAND_CLIENT IMPORTED_TARGET wayland-client)
find_program(WAYLAND_SCANNER_EXECUTABLE wayland-scanner)

# Qt svgtoqml (6.7+): precompile VectorIcon SVGs into native QtQuick.Shapes curve-renderer components at build time
find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_program(SVGTOQML_EXECUTABLE svgtoqml
    HINTS "${Qt6_DIR}/../../../bin" /usr/lib/qt6/bin /usr/lib/x86_64-linux-gnu/qt6/bin)
if(SVGTOQML_EXECUTABLE)
    set(LUMA_VECTOR_ICON_QML "${CMAKE_CURRENT_BINARY_DIR}/generated/components/VectorIcon.qml")
    file(GLOB LUMA_VECTOR_ICON_SVGS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/icons/*.svg")
    add_custom_command(
        OUTPUT "${LUMA_VECTOR_ICON_QML}"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_vector_icons.py"
            --svgtoqml "${SVGTOQML_EXECUTABLE}"
            --icons-dir "${CMAKE_CURRENT_SOURCE_DIR}/icons"
            --output "${LUMA_VECTOR_ICON_QML}"
            --tmp-dir "${CMAKE_CURRENT_BINARY_DIR}/generated/vector_icon_tmp"
        DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_vector_icons.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/icons/icons.json"
            ${LUMA_VECTOR_ICON_SVGS}
        COMMENT "Precompiling VectorIcon SVGs with svgtoqml"
        VERBATIM
    )
    set_source_files_properties("${LUMA_VECTOR_ICON_QML}" PROPERTIES
        QT_RESOURCE_ALIAS "components/VectorIcon.qml"
        GENERATED TRUE
    )
    set(LUMA_VECTOR_ICON_QML_FILES "${LUMA_VECTOR_ICON_QML}")
    add_custom_target(luma_vector_icons DEPENDS "${LUMA_VECTOR_ICON_QML}")
else()
    message(WARNING "svgtoqml not found: falling back to in-tree VectorIcon.qml")
    set(LUMA_VECTOR_ICON_QML_FILES qml/components/VectorIcon.qml)
endif()

set(LUMA_WL_PROTO_SRCS "")
set(LUMA_WL_PROTO_DEFS "")
set(LUMA_WL_PROTO_DIR "${CMAKE_CURRENT_BINARY_DIR}/wayland_protocols")
set(LUMA_HAS_WAYLAND_NATIVE FALSE)

if(WAYLAND_CLIENT_FOUND AND WAYLAND_SCANNER_EXECUTABLE AND TARGET Qt6::GuiPrivate)
    pkg_get_variable(_wl_proto_datadir wayland-protocols pkgdatadir)
    if(NOT _wl_proto_datadir)
        set(_wl_proto_datadir "/usr/share/wayland-protocols")
    endif()
    pkg_get_variable(_plasma_wl_datadir plasma-wayland-protocols pkgdatadir)
    if(NOT _plasma_wl_datadir)
        set(_plasma_wl_datadir "/usr/share/plasma-wayland-protocols")
    endif()

    set(_wl_bg_xml "${_wl_proto_datadir}/staging/ext-background-effect/ext-background-effect-v1.xml")
    set(_wl_idle_xml "${_wl_proto_datadir}/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml")
    set(_wl_ct_xml "${_wl_proto_datadir}/staging/content-type/content-type-v1.xml")
    set(_wl_kblur_xml "${_plasma_wl_datadir}/blur.xml")

    enable_language(C)
    file(MAKE_DIRECTORY "${LUMA_WL_PROTO_DIR}")
    function(luma_gen_wl_proto XML_FILE OUT_STEM DEF_MACRO)
        if(NOT EXISTS "${XML_FILE}")
            return()
        endif()
        set(_hdr "${LUMA_WL_PROTO_DIR}/wayland-${OUT_STEM}-client-protocol.h")
        set(_src "${LUMA_WL_PROTO_DIR}/wayland-${OUT_STEM}-protocol.c")
        add_custom_command(
            OUTPUT "${_hdr}" "${_src}"
            COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" client-header "${XML_FILE}" "${_hdr}"
            COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" private-code "${XML_FILE}" "${_src}"
            DEPENDS "${XML_FILE}"
            COMMENT "Generating Wayland client protocol ${OUT_STEM}"
        )
        list(APPEND LUMA_WL_PROTO_SRCS "${_hdr}" "${_src}")
        list(APPEND LUMA_WL_PROTO_DEFS "${DEF_MACRO}=1")
        set(LUMA_WL_PROTO_SRCS "${LUMA_WL_PROTO_SRCS}" PARENT_SCOPE)
        set(LUMA_WL_PROTO_DEFS "${LUMA_WL_PROTO_DEFS}" PARENT_SCOPE)
    endfunction()

    # Probe each Wayland protocol XML independently (LNX-08 / LNX-09):
    # Hyprland / Niri / Sway / GNOME / Debian / Ubuntu / NixOS keep native idle-inhibit
    # & content-type even when KDE's plasma-wayland-protocols or ext-background-effect are absent!
    luma_gen_wl_proto("${_wl_idle_xml}" "idle-inhibit-unstable-v1" "LUMA_HAS_WL_IDLE_INHIBIT")
    luma_gen_wl_proto("${_wl_ct_xml}" "content-type-v1" "LUMA_HAS_WL_CONTENT_TYPE")
    luma_gen_wl_proto("${_wl_bg_xml}" "ext-background-effect-v1" "LUMA_HAS_WL_BG_EFFECT")
    luma_gen_wl_proto("${_wl_kblur_xml}" "kwin-blur" "LUMA_HAS_WL_KWIN_BLUR")

    if(LUMA_WL_PROTO_SRCS)
        set(LUMA_HAS_WAYLAND_NATIVE TRUE)
        message(STATUS "LumaCinema native Wayland protocols enabled: ${LUMA_WL_PROTO_DEFS}")
    endif()
endif()

qt_standard_project_setup(REQUIRES 6.7)

# Shared core library so both luma-cinema and CTest unit tests link cleanly
add_library(luma-core STATIC
    src/core/DisplayColorProbe.hpp
    src/core/DisplayColorProbe.cpp
    src/core/HwDecRouter.hpp
    src/core/HwDecRouter.cpp
    src/core/MediaHelpers.hpp
    src/core/MediaLibraryModel.hpp
    src/core/MediaLibraryModel.cpp
    src/core/SafeDispatch.hpp
    src/core/SingleInstanceGuard.hpp
    src/core/SingleInstanceGuard.cpp
    src/core/UrlSanitizer.hpp
    src/core/UrlSanitizer.cpp
    src/ipc/HubClient.hpp
    src/ipc/HubClient.cpp
    src/ipc/HubClientLibrary.cpp
)
target_include_directories(luma-core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(luma-core PUBLIC Qt6::Core Qt6::Gui Qt6::Network Qt6::Qml)
target_compile_options(luma-core PRIVATE -Wall -Wextra -Wno-unused-parameter)

qt_add_executable(luma-cinema
    src/main.cpp
    src/core/AppFonts.hpp
    src/core/DesktopBridge.hpp
    src/core/DisplayColorProbe.hpp
    src/core/DisplayColorProbe.cpp
    src/core/HwDecRouter.hpp
    src/core/HwDecRouter.cpp
    src/core/MediaLibraryModel.hpp
    src/core/MediaLibraryModel.cpp
    src/core/SafeDispatch.hpp
    src/core/SingleInstanceGuard.hpp
    src/core/SingleInstanceGuard.cpp
    src/core/UrlSanitizer.hpp
    src/core/UrlSanitizer.cpp
    src/ipc/HubClient.hpp
    src/ipc/HubClient.cpp
    src/ipc/HubClientLibrary.cpp
    src/core/RoundedImageProvider.hpp
    src/core/WaylandNativeBridge.hpp
    src/core/WaylandNativeBridge.cpp
    ${LUMA_WL_PROTO_SRCS}
    src/gpu/VulkanTelemetry.hpp
    src/gpu/VulkanTelemetry.cpp
    src/gpu/VulkanExternalVideo.hpp
    src/gpu/VulkanExternalVideo.cpp
    src/backend/DirectHdrLauncher.hpp
    src/backend/DirectHdrLauncher.cpp
    src/backend/MpvVideoItem.hpp
    src/backend/MpvVideoItem.cpp
    src/backend/MpvPlayerController.hpp
    src/backend/MpvPlayerController.cpp
    src/ui/RhineArchiveItem.hpp
    src/ui/RhineArchiveItem.cpp
    src/audio/PipeWireController.hpp
    src/audio/PipeWireController.cpp
    src/audio/TicketAudioPlayer.hpp
    src/audio/TicketAudioPlayer.cpp
    src/ipc/MprisService.hpp
    src/ipc/MprisService.cpp
    src/verify/VerificationServer.hpp
    src/verify/VerificationServer.cpp
)

set_source_files_properties(qml/theme/Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
if(TARGET luma_vector_icons)
    add_dependencies(luma-cinema luma_vector_icons)
endif()

qt_add_qml_module(luma-cinema
    URI LumaCinema
    VERSION 1.0
    SOURCES
        src/core/AppFonts.hpp
        src/core/DisplayColorProbe.hpp
        src/core/DesktopBridge.hpp
        src/core/WaylandNativeBridge.hpp
        src/gpu/VulkanTelemetry.hpp
        src/audio/PipeWireController.hpp
        src/audio/TicketAudioPlayer.hpp
        src/ipc/HubClient.hpp
        src/backend/MpvPlayerController.hpp
        src/backend/MpvVideoItem.hpp
        src/ui/RhineArchiveItem.hpp
        src/verify/VerificationServer.hpp
    QML_FILES
        qml/Main.qml
        qml/theme/Theme.qml
        ${LUMA_VECTOR_ICON_QML_FILES}
        qml/components/RoundedImage.qml
        qml/components/GlassIsland.qml
        qml/components/IconButton.qml
        qml/components/ToggleSwitch.qml
        qml/components/SegmentedControl.qml
        qml/components/ConfirmDialog.qml
        qml/components/DropGuide.qml
        qml/components/OpenUrlModal.qml
        qml/components/ContextMenu.qml
        qml/components/SearchDropdown.qml
        qml/components/ProgressiveTopBar.qml
        qml/components/PosterCard.qml
        qml/components/TicketCard.qml
        qml/components/TicketPokerFanOverlay.qml
        qml/components/FoliaStoryboardWall.qml
        qml/components/TicketTearOverlay.qml
        qml/components/TicketForgeOverlay.qml
        qml/components/RhineRollingText.qml
        qml/components/AtelierPageHeader.qml
        qml/player/PlayerView.qml
        qml/player/PlayerControlBar.qml
        qml/player/HdrEnhanceDrawer.qml
        qml/player/MediaInfoSheet.qml
        qml/player/TrackDrawer.qml
        qml/player/HdrSplash.qml
        qml/player/MusicStage.qml
        qml/player/StatsOverlay.qml
        qml/player/ChannelsCard.qml
        qml/player/QueueCard.qml
        qml/player/SkipButton.qml
        qml/views/LibraryView.qml
        qml/views/LibraryHomeView.qml
        qml/views/home/ArtImage.qml
        qml/views/home/ArchiveResumeCard.qml
        qml/views/home/ArchiveUncover.qml
        qml/views/home/FilterPillsRow.qml
        qml/views/home/HomeScrollController.qml
        qml/views/home/PhotoWallHero.qml
        qml/views/ServersView.qml
        qml/views/HistoryView.qml
        qml/views/FavoritesView.qml
        qml/views/IptvView.qml
        qml/views/DetailSheet.qml
        qml/views/TicketWalletView.qml
        qml/views/SettingsView.qml
)

# Pre-compile real-time Qt RHI post-processing & Cinema Atelier material shaders (ZERO runtime GLSL compiles!)
qt_add_shaders(luma-cinema "luma_shaders"
    PREFIX "/luma"
    BASE "shaders"
    FILES
        shaders/luma_post.frag
        shaders/ui_grain.frag
        shaders/poster_sheen.frag
        shaders/ticket_material.frag
        shaders/icon_tint.frag
        shaders/mpv_present.vert
        shaders/mpv_present.frag
)

# Copy Direct HDR libplacebo shader, 2026 neural GLSL presets & VapourSynth scripts alongside the binary
add_custom_command(TARGET luma-cinema POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:luma-cinema>/shaders/presets"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/shaders/luma_direct_pipeline.glsl"
        "$<TARGET_FILE_DIR:luma-cinema>/shaders/luma_direct_pipeline.glsl"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/shaders/luma_mvtools_interp.vpy"
        "$<TARGET_FILE_DIR:luma-cinema>/shaders/luma_mvtools_interp.vpy"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/shaders/luma_rife_interp.vpy"
        "$<TARGET_FILE_DIR:luma-cinema>/shaders/luma_rife_interp.vpy"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/shaders/luma_nvof_interp.vpy"
        "$<TARGET_FILE_DIR:luma-cinema>/shaders/luma_nvof_interp.vpy"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_SOURCE_DIR}/shaders/presets"
        "$<TARGET_FILE_DIR:luma-cinema>/shaders/presets"
)

target_include_directories(luma-cinema PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gpu
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio
    ${CMAKE_CURRENT_SOURCE_DIR}/src/backend
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ipc
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/src/verify
)
if(LUMA_HAS_WAYLAND_NATIVE)
    target_include_directories(luma-cinema PRIVATE "${LUMA_WL_PROTO_DIR}")
    target_compile_definitions(luma-cinema PRIVATE LUMA_HAS_WAYLAND_NATIVE=1 ${LUMA_WL_PROTO_DEFS})
    target_link_libraries(luma-cinema PRIVATE PkgConfig::WAYLAND_CLIENT Qt6::GuiPrivate)
endif()
target_compile_definitions(luma-cinema PRIVATE LUMA_APP_VERSION="${PROJECT_VERSION}")

target_link_libraries(luma-cinema PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Qml
    Qt6::Quick
    Qt6::QuickControls2
    Qt6::OpenGL
    Qt6::GuiPrivate
    ${LUMA_EGL_LIBRARY}
    ${LUMA_GL_LIBRARY}
    Qt6::Network
    Qt6::DBus
    Qt6::Multimedia
    Vulkan::Vulkan
    PkgConfig::MPV
    PkgConfig::PIPEWIRE
)

target_compile_options(luma-cinema PRIVATE -Wall -Wextra -Wno-unused-parameter)

# Optional VK_NV_optical_flow VapourSynth plugin (LNX-02):
# Gracefully skipped on distros/hardware without VapourSynth4 headers (e.g. Debian/Ubuntu official repos,
# AMD/Intel/ARM systems) so luma-cinema always configures and builds cleanly everywhere!
option(ENABLE_NVOF_PLUGIN "Build optional VK_NV_optical_flow VapourSynth plugin" ON)
if(ENABLE_NVOF_PLUGIN)
    pkg_check_modules(VAPOURSYNTH QUIET IMPORTED_TARGET vapoursynth)
    find_path(VAPOURSYNTH_INCLUDE_DIR vapoursynth/VapourSynth4.h
        HINTS ${VAPOURSYNTH_INCLUDE_DIRS} /usr/include /usr/local/include)
    if(VAPOURSYNTH_INCLUDE_DIR)
        add_library(luma_nvof SHARED
            src/nvof/NvOpticalFlow.hpp
            src/nvof/NvOpticalFlow.cpp
            src/nvof/VsNvOfPlugin.cpp
        )
        target_include_directories(luma_nvof PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${VAPOURSYNTH_INCLUDE_DIR}
        )
        target_link_libraries(luma_nvof PRIVATE Vulkan::Vulkan)
        find_package(OpenMP)
        if(OpenMP_CXX_FOUND)
            target_link_libraries(luma_nvof PRIVATE OpenMP::OpenMP_CXX)
        endif()
        target_compile_options(luma_nvof PRIVATE -Wall -Wextra -Wno-unused-parameter)
        set_target_properties(luma_nvof PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN OFF)
        add_custom_command(TARGET luma-cinema POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:luma_nvof>"
                "$<TARGET_FILE_DIR:luma-cinema>/$<TARGET_FILE_NAME:luma_nvof>"
        )
        install(TARGETS luma_nvof LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/lumacinema)
    else()
        message(STATUS "VapourSynth4 headers not found: skipping optional luma_nvof plugin (main player builds normally)")
    endif()
endif()

# Relocatable standard GNUInstallDirs install rules
install(TARGETS luma-cinema RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES
        "${CMAKE_SOURCE_DIR}/shaders/luma_direct_pipeline.glsl"
        "${CMAKE_SOURCE_DIR}/shaders/luma_mvtools_interp.vpy"
        "${CMAKE_SOURCE_DIR}/shaders/luma_rife_interp.vpy"
        "${CMAKE_SOURCE_DIR}/shaders/luma_nvof_interp.vpy"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/lumacinema/shaders")
install(DIRECTORY "${CMAKE_SOURCE_DIR}/shaders/presets"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/lumacinema/shaders"
        FILES_MATCHING PATTERN "*.glsl" PATTERN "*.md")
install(FILES "${CMAKE_SOURCE_DIR}/packaging/io.lumacinema.LumaCinema.desktop"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
install(FILES "${CMAKE_SOURCE_DIR}/packaging/io.lumacinema.LumaCinema.svg"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps")
install(FILES "${CMAKE_SOURCE_DIR}/packaging/io.lumacinema.LumaCinema.metainfo.xml"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/metainfo")
install(FILES
        "${CMAKE_SOURCE_DIR}/LICENSE"
        "${CMAKE_SOURCE_DIR}/LICENSES/LGPL-3.0-or-later.txt"
        "${CMAKE_SOURCE_DIR}/shaders/presets/UPSTREAM_LICENSES.md"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/lumacinema")

# C++ Unit Tests (CTest)
if(BUILD_TESTING)
    add_executable(luma_unit_tests
        tests/unit_tests.cpp
        src/gpu/VulkanTelemetry.hpp
        src/gpu/VulkanTelemetry.cpp
        src/audio/PipeWireController.hpp
        src/audio/PipeWireController.cpp
    )
    target_link_libraries(luma_unit_tests PRIVATE luma-core Qt6::Quick Vulkan::Vulkan PkgConfig::PIPEWIRE)
    target_compile_options(luma_unit_tests PRIVATE -Wall -Wextra -Wno-unused-parameter)
    add_test(NAME luma_unit_tests COMMAND luma_unit_tests)

    find_package(Qt6 6.7 QUIET COMPONENTS QuickTest)
    if(Qt6QuickTest_FOUND)
        add_executable(luma_qml_tests tests/qml_test_main.cpp src/core/AppFonts.hpp)
        target_include_directories(luma_qml_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_definitions(luma_qml_tests PRIVATE
            LUMA_QML_SRC_DIR="${CMAKE_CURRENT_SOURCE_DIR}/qml"
            LUMA_GENERATED_QML_DIR="${CMAKE_CURRENT_BINARY_DIR}/generated")
        if(TARGET luma_vector_icons)
            add_dependencies(luma_qml_tests luma_vector_icons)
        endif()
        target_link_libraries(luma_qml_tests PRIVATE Qt6::QuickTest Qt6::Quick Qt6::Qml Qt6::Gui Qt6::Core)
        add_test(NAME luma_qml_tests
                 COMMAND luma_qml_tests -input ${CMAKE_CURRENT_SOURCE_DIR}/tests/qml)
        set_tests_properties(luma_qml_tests PROPERTIES
                             ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    endif()
endif()
