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
    message(FATAL_ERROR "Qt6 GuiPrivate headers (rhi/qrhi.h) are required for the embedded video pipeline")
endif()
find_package(PkgConfig REQUIRED)
find_library(LUMA_EGL_LIBRARY NAMES EGL REQUIRED)
find_library(LUMA_GL_LIBRARY NAMES GL REQUIRED)
find_package(Vulkan REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_library(luma-vulkan-lifecycle STATIC src/gpu/VulkanRingLifecycle.cpp src/gpu/VulkanRingLifecycle.hpp)
target_include_directories(luma-vulkan-lifecycle PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(luma-vulkan-lifecycle PUBLIC Qt6::Core)

pkg_check_modules(MPV REQUIRED IMPORTED_TARGET mpv>=2.0)
# LNX-12: mpv.pc Version is libmpv client API version (2.0≈mpv 0.35, 2.2≈0.37, 2.5≈0.40/0.41, 2.6≈0.42),
# NOT the mpv release version. Log clearly so packagers know what runtime capabilities are present.
message(STATUS "LumaCinema libmpv client API version: ${MPV_VERSION} (2.0≈mpv 0.35, 2.2≈0.37, 2.5≈0.40/0.41, 2.6≈0.42)")
if(MPV_VERSION VERSION_LESS "2.2")
    message(STATUS "LumaCinema notice: libmpv API ${MPV_VERSION} (<2.2 / mpv 0.37) detected; Direct HDR & newer subtitle/HDR options will adapt at runtime")
endif()
pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
pkg_check_modules(ALSA QUIET IMPORTED_TARGET alsa)
pkg_check_modules(X11_RANDR QUIET IMPORTED_TARGET x11 xrandr)
pkg_check_modules(WAYLAND_CLIENT IMPORTED_TARGET wayland-client)
pkg_check_modules(WAYLAND_SERVER QUIET IMPORTED_TARGET wayland-server)
find_program(WAYLAND_SCANNER_EXECUTABLE wayland-scanner)
option(ENABLE_NATIVE_PLACEBO_ENGINE "Build the frozen Route A opt-in legacy FFmpeg/libplacebo experimental engine when dependencies exist" OFF)
option(LUMA_REQUIRE_NATIVE_PLACEBO_ENGINE "Fail configuration when experimental native dependencies are missing" OFF)
set(LUMA_HAS_NATIVE_PLACEBO 0)
if(ENABLE_NATIVE_PLACEBO_ENGINE)
    pkg_check_modules(NATIVE_PLACEBO QUIET IMPORTED_TARGET libplacebo>=6.338.2)
    pkg_check_modules(NATIVE_FFMPEG QUIET IMPORTED_TARGET libavcodec>=60 libavformat>=60 libavutil>=58 libswresample>=4)
    pkg_check_modules(NATIVE_ASS QUIET IMPORTED_TARGET libass>=0.17)
    if(NATIVE_PLACEBO_FOUND AND NATIVE_FFMPEG_FOUND AND NATIVE_ASS_FOUND)
        set(LUMA_HAS_NATIVE_PLACEBO 1)
        enable_language(C)
        add_library(luma-placebo-libav SHARED src/video/native/NativeLibav.c)
        set_target_properties(luma-placebo-libav PROPERTIES
            OUTPUT_NAME luma-placebo-libav
            VERSION 1.0.0
            SOVERSION 1
        )
        set_property(TARGET luma-placebo-libav APPEND PROPERTY INSTALL_RPATH
            "$ORIGIN/..")
        target_link_libraries(luma-placebo-libav PRIVATE PkgConfig::NATIVE_PLACEBO PkgConfig::NATIVE_FFMPEG)
        target_link_options(luma-placebo-libav PRIVATE
            "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/video/native/NativeLibav.map")
        set_property(TARGET luma-placebo-libav APPEND PROPERTY LINK_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/src/video/native/NativeLibav.map")
        add_library(luma-native-video STATIC
            src/video/native/NativeMediaDecoder.hpp
            src/video/native/NativeMediaDecoder.cpp
            src/video/native/NativePlaybackBuffers.hpp
            src/video/native/NativeAudioOutput.hpp
            src/video/native/NativeAudioOutput.cpp
            src/video/native/NativeVideoEngine.hpp
            src/video/native/NativeVideoEngine.cpp
            src/video/native/NativeVulkanContext.hpp
            src/video/native/NativeVulkanContext.cpp
            src/video/native/NativePlaceboRenderer.hpp
            src/video/native/NativePlaceboRenderer.cpp
            src/video/native/NativeVulkanRing.hpp
            src/video/native/NativeVulkanRing.cpp
        )
        set_target_properties(luma-native-video PROPERTIES AUTOMOC ON)
        target_include_directories(luma-native-video PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(luma-native-video PUBLIC luma-placebo-libav)
        target_link_libraries(luma-native-video PUBLIC Qt6::Core Qt6::Gui Qt6::Quick Qt6::OpenGL Qt6::Multimedia
            Vulkan::Vulkan luma-vulkan-lifecycle PkgConfig::NATIVE_PLACEBO PkgConfig::NATIVE_FFMPEG PkgConfig::NATIVE_ASS PkgConfig::PIPEWIRE)
        if(BUILD_TESTING)
            add_executable(luma_native_engine_tests tests/native_engine_tests.cpp)
            target_link_libraries(luma_native_engine_tests PRIVATE luma-native-video Qt6::Network)
            add_test(NAME luma_native_engine_tests COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tests/run_pipewire_test.py --output ${CMAKE_BINARY_DIR}/native-engine-evidence
                --timeout 100 -- $<TARGET_FILE:luma_native_engine_tests>)
            set_tests_properties(luma_native_engine_tests PROPERTIES TIMEOUT 120)
            add_test(NAME luma_native_controller_fallback COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tests/run_pipewire_test.py --output ${CMAKE_BINARY_DIR}/native-controller-fallback-evidence
                --timeout 120 -- ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/native_controller_fallback.py
                --player $<TARGET_FILE:luma-cinema>)
            set_tests_properties(luma_native_controller_fallback PROPERTIES TIMEOUT 140)
            add_executable(luma_native_audio_integration tests/native_audio_integration.cpp)
            target_link_libraries(luma_native_audio_integration PRIVATE luma-native-video)
            add_test(NAME luma_native_audio_integration COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tests/test_native_audio.py --driver $<TARGET_FILE:luma_native_audio_integration>
                --output ${CMAKE_BINARY_DIR}/native-audio-evidence)
            set_tests_properties(luma_native_audio_integration PROPERTIES TIMEOUT 90)
            add_executable(luma_native_buffer_tests tests/native_buffer_tests.cpp)
            target_link_libraries(luma_native_buffer_tests PRIVATE luma-native-video)
            add_test(NAME luma_native_buffer_tests COMMAND luma_native_buffer_tests)
            set_tests_properties(luma_native_buffer_tests PROPERTIES TIMEOUT 30)
            add_executable(luma_native_decoder_tests tests/native_decoder_tests.cpp)
            target_link_libraries(luma_native_decoder_tests PRIVATE luma-native-video)
            add_test(NAME luma_native_decoder_tests COMMAND luma_native_decoder_tests)
            set_tests_properties(luma_native_decoder_tests PROPERTIES TIMEOUT 60)
            find_program(LUMA_XVFB_EXECUTABLE Xvfb REQUIRED)
            add_executable(luma_native_render_tests tests/native_render_tests.cpp)
            target_link_libraries(luma_native_render_tests PRIVATE luma-native-video)
            add_test(NAME luma_native_render_tests COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tests/run_xvfb_test.py --xvfb ${LUMA_XVFB_EXECUTABLE}
                --timeout 80 -- $<TARGET_FILE:luma_native_render_tests>)
            set_tests_properties(luma_native_render_tests PROPERTIES TIMEOUT 90
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;QT_QPA_PLATFORM=xcb")
            add_test(NAME luma_native_color_controls COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tests/run_xvfb_test.py --xvfb ${LUMA_XVFB_EXECUTABLE}
                --timeout 140 -- ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/native_color_controls.py
                --player $<TARGET_FILE:luma-cinema> --output ${CMAKE_BINARY_DIR}/native-color-evidence)
            set_tests_properties(luma_native_color_controls PROPERTIES TIMEOUT 160)
        endif()
        message(STATUS "Native FFmpeg/libplacebo dependencies found; runtime experiment remains default off")
    else()
        message(STATUS "Native FFmpeg/libplacebo dependencies unavailable; retaining mpv with explicit diagnostics")
    endif()
endif()
if(LUMA_REQUIRE_NATIVE_PLACEBO_ENGINE AND NOT LUMA_HAS_NATIVE_PLACEBO)
    message(FATAL_ERROR "Native engine verification requires -DENABLE_NATIVE_PLACEBO_ENGINE=ON and FFmpeg >=6, libplacebo >=6.338.2 and libass >=0.17")
endif()

option(ENABLE_SANITIZERS "Enable AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
set(LUMA_SANITIZER_FLAGS "")
if(ENABLE_SANITIZERS)
    set(LUMA_SANITIZER_FLAGS -fsanitize=address,undefined -fno-omit-frame-pointer)
    message(STATUS "LumaCinema sanitizers enabled: ASan + UBSan")
endif()
if(TARGET luma-native-video AND ENABLE_SANITIZERS)
    target_compile_options(luma-native-video PUBLIC ${LUMA_SANITIZER_FLAGS})
    target_link_options(luma-native-video PUBLIC ${LUMA_SANITIZER_FLAGS})
endif()
if(ENABLE_SANITIZERS)
    target_compile_options(luma-vulkan-lifecycle PUBLIC ${LUMA_SANITIZER_FLAGS})
    target_link_options(luma-vulkan-lifecycle PUBLIC ${LUMA_SANITIZER_FLAGS})
endif()

# Qt svgtoqml (6.7+): precompile VectorIcon SVGs into native QtQuick.Shapes curve-renderer components at build time
find_program(SVGTOQML_EXECUTABLE NAMES svgtoqml svgtoqml6
    HINTS "${Qt6_DIR}/../../../bin" "${Qt6_DIR}/../../../libexec"
        /usr/lib/qt6/bin /usr/lib/qt6/libexec /usr/lib64/qt6/bin /usr/libexec)
if(NOT SVGTOQML_EXECUTABLE)
    set(SVGTOQML_EXECUTABLE "")
    message(STATUS "svgtoqml unavailable; compiling in-tree SVG geometry to QtQuick.Shapes")
endif()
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
add_custom_target(luma_vector_icons DEPENDS "${LUMA_VECTOR_ICON_QML}")

set(LUMA_WL_PROTO_SRCS "")
set(LUMA_WL_PROTO_DEFS "")
set(LUMA_WL_PROTO_DIR "${CMAKE_CURRENT_BINARY_DIR}/wayland_protocols")
set(LUMA_HAS_WAYLAND_NATIVE FALSE)

if(WAYLAND_CLIENT_FOUND AND WAYLAND_SCANNER_EXECUTABLE AND TARGET Qt6::GuiPrivate)
    pkg_get_variable(_wl_proto_datadir wayland-protocols pkgdatadir)
    if(NOT _wl_proto_datadir)
        set(_wl_proto_datadir "/usr/share/wayland-protocols")
    endif()

    set(_wl_cm_xml "${_wl_proto_datadir}/staging/color-management/color-management-v1.xml")
    set(_wl_cr_xml "${_wl_proto_datadir}/staging/color-representation/color-representation-v1.xml")
    set(_wl_pres_xml "${_wl_proto_datadir}/stable/presentation-time/presentation-time.xml")
    set(_wl_dmabuf_xml "${_wl_proto_datadir}/stable/linux-dmabuf/linux-dmabuf-v1.xml")
    set(_wl_bg_xml "${_wl_proto_datadir}/staging/ext-background-effect/ext-background-effect-v1.xml")
    set(_wl_idle_xml "${_wl_proto_datadir}/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml")
    set(_wl_ct_xml "${_wl_proto_datadir}/staging/content-type/content-type-v1.xml")
    set(_wl_fs_xml "${_wl_proto_datadir}/staging/fractional-scale/fractional-scale-v1.xml")
    set(_wl_vp_xml "${_wl_proto_datadir}/stable/viewporter/viewporter.xml")
    set(_wl_xdg_xml "${_wl_proto_datadir}/stable/xdg-shell/xdg-shell.xml")
    set(_wl_syncobj_xml "${_wl_proto_datadir}/staging/linux-drm-syncobj/linux-drm-syncobj-v1.xml")

    enable_language(C)
    file(MAKE_DIRECTORY "${LUMA_WL_PROTO_DIR}")
    function(luma_gen_wl_proto XML_FILE OUT_STEM DEF_MACRO)
        if(NOT EXISTS "${XML_FILE}")
            return()
        endif()
        set(_hdr "${LUMA_WL_PROTO_DIR}/wayland-${OUT_STEM}-client-protocol.h")
        set(_src "${LUMA_WL_PROTO_DIR}/wayland-${OUT_STEM}-protocol.c")
        if(WAYLAND_SERVER_FOUND)
            set(_srv_hdr "${LUMA_WL_PROTO_DIR}/wayland-${OUT_STEM}-server-protocol.h")
            add_custom_command(
                OUTPUT "${_hdr}" "${_srv_hdr}" "${_src}"
                COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" client-header "${XML_FILE}" "${_hdr}"
                COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" server-header "${XML_FILE}" "${_srv_hdr}"
                COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" private-code "${XML_FILE}" "${_src}"
                DEPENDS "${XML_FILE}"
                COMMENT "Generating Wayland client/server protocol ${OUT_STEM}"
            )
            list(APPEND LUMA_WL_PROTO_SRCS "${_hdr}" "${_srv_hdr}" "${_src}")
        else()
            add_custom_command(
                OUTPUT "${_hdr}" "${_src}"
                COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" client-header "${XML_FILE}" "${_hdr}"
                COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" private-code "${XML_FILE}" "${_src}"
                DEPENDS "${XML_FILE}"
                COMMENT "Generating Wayland client protocol ${OUT_STEM}"
            )
            list(APPEND LUMA_WL_PROTO_SRCS "${_hdr}" "${_src}")
        endif()
        list(APPEND LUMA_WL_PROTO_DEFS "${DEF_MACRO}=1")
        foreach(_extra ${ARGN})
            list(APPEND LUMA_WL_PROTO_DEFS "${_extra}=1")
        endforeach()
        set(LUMA_WL_PROTO_SRCS "${LUMA_WL_PROTO_SRCS}" PARENT_SCOPE)
        set(LUMA_WL_PROTO_DEFS "${LUMA_WL_PROTO_DEFS}" PARENT_SCOPE)
    endfunction()

    # Probe all standard Wayland protocol XMLs independently (graceful skip on older LTS distros!)
    luma_gen_wl_proto("${_wl_xdg_xml}" "xdg-shell" "LUMA_HAS_WL_XDG_SHELL")
    luma_gen_wl_proto("${_wl_vp_xml}" "viewporter" "LUMA_HAS_WL_VIEWPORTER")
    luma_gen_wl_proto("${_wl_fs_xml}" "fractional-scale-v1" "LUMA_HAS_WL_FRACTIONAL_SCALE")
    luma_gen_wl_proto("${_wl_syncobj_xml}" "linux-drm-syncobj-v1" "LUMA_HAS_WL_LINUX_DRM_SYNCOBJ")
    luma_gen_wl_proto("${_wl_cm_xml}" "color-management-v1" "LUMA_HAS_WL_COLOR_MANAGEMENT")
    luma_gen_wl_proto("${_wl_cr_xml}" "color-representation-v1" "LUMA_HAS_WL_COLOR_REPRESENTATION")
    luma_gen_wl_proto("${_wl_dmabuf_xml}" "linux-dmabuf-v1" "LUMA_HAS_WL_LINUX_DMABUF" "LUMA_HAS_WL_DMABUF")
    luma_gen_wl_proto("${_wl_pres_xml}" "presentation-time" "LUMA_HAS_WL_PRESENTATION_TIME" "LUMA_HAS_WL_PRESENTATION")
    luma_gen_wl_proto("${_wl_idle_xml}" "idle-inhibit-unstable-v1" "LUMA_HAS_WL_IDLE_INHIBIT")
    luma_gen_wl_proto("${_wl_ct_xml}" "content-type-v1" "LUMA_HAS_WL_CONTENT_TYPE")
    luma_gen_wl_proto("${_wl_bg_xml}" "ext-background-effect-v1" "LUMA_HAS_WL_BG_EFFECT" "LUMA_HAS_WL_EXT_BACKGROUND_EFFECT")

    if(LUMA_WL_PROTO_SRCS)
        set(LUMA_HAS_WAYLAND_NATIVE TRUE)
        message(STATUS "LumaCinema native Wayland protocols enabled: ${LUMA_WL_PROTO_DEFS}")
    endif()
endif()

qt_standard_project_setup(REQUIRES 6.7)

# Shared bottom-layer core library (compiled ONCE and linked by luma-cinema & all CTest binaries —
# zero duplicate compilation and zero duplicate QML-singleton MOC symbols!)
add_library(luma-core STATIC
    src/platform/CapabilityProbe.hpp
    src/platform/CapabilityProbePrivate.hpp
    src/platform/CapabilityProbe.cpp
    src/platform/CapabilityProbeCodec.cpp
    src/platform/CapabilityProbeJson.cpp
    src/platform/PortalAdapter.hpp
    src/platform/PortalAdapter.cpp
    src/platform/IdleInhibitCoordinator.hpp
    src/platform/IdleInhibitCoordinator.cpp
    src/platform/Mpris2Adapter.hpp
    src/platform/Mpris2Adapter.cpp
    src/display/IDisplayAdapter.hpp
    src/display/IVideoSurfaceHost.hpp
    src/display/HeadlessDisplayAdapter.hpp
    src/display/HeadlessDisplayAdapter.cpp
    src/display/X11DisplayAdapter.hpp
    src/display/X11DisplayAdapter.cpp
    src/display/X11VideoChildWindow.hpp
    src/display/X11VideoChildWindow.cpp
    src/display/WaylandDisplayAdapter.hpp
    src/display/WaylandDisplayAdapter.cpp
    src/display/WaylandSubsurfaceMpvHost.hpp
    src/display/WaylandSubsurfaceMpvHostPrivate.hpp
    src/display/WaylandSubsurfaceMpvHost.cpp
    src/display/WaylandSubsurfaceMpvHostProxy.cpp
    src/display/WaylandSubsurfaceHostClient.hpp
    src/display/WaylandSubsurfaceHostClient.cpp
    src/backend/IMpvTransport.hpp
    src/backend/MpvIpcTransport.hpp
    src/backend/MpvIpcTransport.cpp
    src/backend/MpvOpenGlFallbackAdapter.hpp
    src/backend/MpvOpenGlFallbackAdapter.cpp
    ${LUMA_WL_PROTO_SRCS}
    src/video/IVideoEngine.hpp
    src/video/DecodePolicyEngine.hpp
    src/video/DecodePolicyEngine.cpp
    src/video/ColorPipelineController.hpp
    src/video/ColorPipelineController.cpp
    src/video/FramePacer.hpp
    src/video/FramePacer.cpp
    src/video/FrameCallback.hpp
    src/video/ShaderChainManager.hpp
    src/video/ShaderChainManager.cpp
    src/audio/AudioTypes.hpp
    src/audio/AudioCapabilityProbe.hpp
    src/audio/AudioCapabilityProbe.cpp
    src/audio/AlsaDeviceReserver.hpp
    src/audio/AlsaDeviceReserver.cpp
    src/audio/AudioMeterTap.hpp
    src/audio/AudioMeterTap.cpp
    src/audio/AudioOutputArbiter.hpp
    src/audio/AudioOutputArbiter.cpp
    src/audio/dsp/DspConfig.hpp
    src/audio/dsp/AudioDspPipeline.hpp
    src/audio/dsp/AudioDspPipeline.cpp
    src/audio/dsp/CamillaDspManager.hpp
    src/audio/dsp/CamillaDspManager.cpp
    src/audio/dsp/CamillaDspConfig.cpp
    src/audio/dsp/CamillaDspWebSocket.cpp
    src/audio/dsp/CamillaPipeWireRoute.hpp
    src/audio/dsp/CamillaPipeWireRoute.cpp
    src/sync/AvSyncArbiter.hpp
    src/sync/AvSyncArbiter.cpp
    src/sync/CacheBudgetPolicy.hpp
    src/sync/CacheBudgetPolicy.cpp
    src/core/HomeLibraryFilterModel.hpp
    src/core/HomeLibraryFilterModel.cpp
    src/core/HwDecRouter.hpp
    src/core/HwDecRouter.cpp
    src/core/MediaHelpers.hpp
    src/core/MediaLibraryModel.hpp
    src/core/MediaLibraryModel.cpp
    src/core/PipelineDiagnostics.hpp
    src/core/PipelineDiagnostics.cpp
    src/core/QueueTraversalPolicy.hpp
    src/core/QueueTraversalPolicy.cpp
    src/core/SafeDispatch.hpp
    src/core/SingleInstanceGuard.hpp
    src/core/SingleInstanceGuard.cpp
    src/core/UrlSanitizer.hpp
    src/core/UrlSanitizer.cpp
    src/gpu/VramBudgetPolicy.hpp
    src/gpu/VramBudgetPolicy.cpp
    src/gpu/VulkanWsiProbe.hpp
    src/gpu/VulkanWsiProbe.cpp
)
target_include_directories(luma-core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(luma-core PUBLIC LUMA_HAS_NATIVE_PLACEBO=${LUMA_HAS_NATIVE_PLACEBO})
if(LUMA_HAS_NATIVE_PLACEBO)
    target_link_libraries(luma-core PUBLIC luma-native-video)
endif()
target_link_libraries(luma-core PUBLIC
    luma-vulkan-lifecycle
    Qt6::Core
    Qt6::Gui
    Qt6::Quick
    Qt6::Network
    Qt6::DBus
    Qt6::Qml
    Vulkan::Vulkan
    PkgConfig::PIPEWIRE
    PkgConfig::MPV
)
if(LUMA_HAS_WAYLAND_NATIVE)
    target_include_directories(luma-core PUBLIC "${LUMA_WL_PROTO_DIR}")
    target_compile_definitions(luma-core PUBLIC LUMA_HAS_WAYLAND_NATIVE=1 ${LUMA_WL_PROTO_DEFS})
    target_link_libraries(luma-core PUBLIC PkgConfig::WAYLAND_CLIENT Qt6::GuiPrivate)
    if(WAYLAND_SERVER_FOUND)
        target_compile_definitions(luma-core PUBLIC LUMA_HAS_WAYLAND_SERVER=1)
        target_link_libraries(luma-core PUBLIC PkgConfig::WAYLAND_SERVER)
        message(STATUS "LumaCinema Wayland subsurface proxy server enabled (wayland-server ${WAYLAND_SERVER_VERSION})")
    endif()
endif()
if(ALSA_FOUND)
    target_compile_definitions(luma-core PUBLIC LUMA_HAS_ALSA=1)
    target_link_libraries(luma-core PUBLIC PkgConfig::ALSA)
    message(STATUS "LumaCinema ALSA exclusive backend enabled (${ALSA_VERSION})")
else()
    message(STATUS "LumaCinema ALSA dev headers not found: using /proc/asound/pcm fallback")
endif()
if(X11_RANDR_FOUND)
    target_compile_definitions(luma-core PUBLIC LUMA_HAS_X11=1)
    target_link_libraries(luma-core PUBLIC PkgConfig::X11_RANDR)
    message(STATUS "LumaCinema isolated X11DisplayAdapter enabled")
else()
    message(STATUS "LumaCinema X11/XRandR headers not found: X11DisplayAdapter using Qt screen fallback")
endif()
target_compile_options(luma-core PRIVATE -Wall -Wextra -Wno-unused-parameter ${LUMA_SANITIZER_FLAGS})
if(LUMA_SANITIZER_FLAGS)
    target_link_options(luma-core PUBLIC ${LUMA_SANITIZER_FLAGS})
endif()

set(LUMA_VIDEO_VIEWPORT_SRCS
    src/display/VideoPostMaterial.hpp
    src/display/VideoPostMaterial.cpp
    src/display/VideoStageNode.hpp
    src/display/VideoStageNodePrivate.hpp
    src/display/VideoStageNode.cpp
    src/display/VideoStageNativePath.cpp
    src/display/VideoViewportItem.hpp
    src/display/VideoViewportItem.cpp
)

set(LUMA_HUB_CLIENT_SRCS
    src/ipc/HubClient.hpp
    src/ipc/HubClient.cpp
    src/ipc/HubClientLibrary.cpp
    src/ipc/HubClientTickets.cpp
    src/ipc/HubClientRemote.cpp
    src/ipc/HubClientMediaTools.cpp
)

set(LUMA_VULKAN_RING_SRCS
    src/gpu/VulkanRingInterop.hpp
    src/gpu/VulkanRingInteropPrivate.hpp
    src/gpu/VulkanRingInterop.cpp
    src/gpu/VulkanRingEgl.cpp
)

set(LUMA_DIRECT_HDR_SRCS
    src/backend/DirectHdrLauncher.hpp
    src/backend/DirectHdrLauncher.cpp
    src/backend/MpvIpcBackendAdapter.hpp
    src/backend/MpvIpcBackendAdapter.cpp
)

set(LUMA_MPV_CONTROLLER_SRCS
    src/backend/MpvPlayerController.hpp
    src/backend/MpvPlayerController.cpp
    src/backend/MpvPlayerPlayback.cpp
    src/backend/MpvPlayerTracks.cpp
    src/backend/MpvPlayerShaders.cpp
    src/backend/MpvPlayerAudio.cpp
    src/backend/MpvPlayerEvents.cpp
    src/backend/MpvPlayerNative.hpp
    src/backend/MpvPlayerNative.cpp
)

qt_add_executable(luma-cinema
    src/main.cpp
    src/app/StartupBootstrap.hpp
    src/app/StartupBootstrap.cpp
    src/core/AppFonts.hpp
    src/core/DesktopBridge.hpp
    src/core/DesktopBridge.cpp
    src/core/DisplayColorProbe.hpp
    src/core/DisplayColorProbe.cpp
    src/core/RoundedImageProvider.hpp
    src/core/WaylandNativeBridge.hpp
    src/core/WaylandNativeBridge.cpp
    ${LUMA_HUB_CLIENT_SRCS}
    src/gpu/VulkanTelemetry.hpp
    src/gpu/VulkanTelemetry.cpp
    ${LUMA_VULKAN_RING_SRCS}
    ${LUMA_VIDEO_VIEWPORT_SRCS}
    ${LUMA_DIRECT_HDR_SRCS}
    ${LUMA_MPV_CONTROLLER_SRCS}
    src/ui/RhineArchiveItem.hpp
    src/ui/RhineArchivePrivate.hpp
    src/ui/RhineArchiveItem.cpp
    src/ui/RhineArchiveGeometry.cpp
    src/audio/PipeWireController.hpp
    src/audio/PipeWireController.cpp
    src/audio/TicketAudioPlayer.hpp
    src/audio/TicketAudioPlayer.cpp
    src/verify/VerificationServer.hpp
    src/verify/VerificationServer.cpp
    src/verify/VerificationTransport.hpp
    src/verify/VerificationTransport.cpp
)
set_target_properties(luma-cinema PROPERTIES INSTALL_RPATH "")

set_source_files_properties(qml/theme/Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
add_dependencies(luma-cinema luma_vector_icons)

qt_add_qml_module(luma-cinema
    URI LumaCinema
    VERSION 1.0
    DEPENDENCIES QtQuick
    SOURCES
        src/core/AppFonts.hpp
        src/core/DisplayColorProbe.hpp
        src/core/DesktopBridge.hpp
        src/core/HomeLibraryFilterModelQml.hpp
        src/core/WaylandNativeBridge.hpp
        src/gpu/VulkanTelemetry.hpp
        src/audio/PipeWireController.hpp
        src/audio/TicketAudioPlayer.hpp
        src/ipc/HubClient.hpp
        src/backend/MpvPlayerController.hpp
        src/display/VideoViewportItem.hpp
        src/ui/RhineArchiveItem.hpp
        src/verify/VerificationServer.hpp
    QML_FILES
        qml/Main.qml
        qml/theme/Theme.qml
        ${LUMA_VECTOR_ICON_QML}
        qml/components/RoundedImage.qml
        qml/components/BentoMotion.qml
        qml/components/BentoTile.qml
        qml/components/BentoDrawerFrame.qml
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
# Bake SPIR-V + Desktop GLSL (120/150) + OpenGL ES (100es/300es) so Vulkan, Desktop GL, and Wayland/ARM GLES3 all succeed!
qt_add_shaders(luma-cinema "luma_post_vert_shader"
    PREFIX "/luma"
    BASE "shaders"
    BATCHABLE
    GLSL "100es,300es,120,150"
    FILES
        shaders/luma_post.vert
)
qt_add_shaders(luma-cinema "luma_shaders"
    PREFIX "/luma"
    BASE "shaders"
    GLSL "100es,300es,120,150"
    FILES
        shaders/luma_post.frag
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
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
    ${CMAKE_CURRENT_SOURCE_DIR}/src/display
    ${CMAKE_CURRENT_SOURCE_DIR}/src/video
    ${CMAKE_CURRENT_SOURCE_DIR}/src/sync
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gpu
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio
    ${CMAKE_CURRENT_SOURCE_DIR}/src/backend
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ipc
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/src/verify
)
target_compile_definitions(luma-cinema PRIVATE LUMA_APP_VERSION="${PROJECT_VERSION}")

target_link_libraries(luma-cinema PRIVATE
    luma-core
    Qt6::QuickControls2
    Qt6::OpenGL
    Qt6::GuiPrivate
    ${LUMA_EGL_LIBRARY}
    ${LUMA_GL_LIBRARY}
    Qt6::Multimedia
)

target_compile_options(luma-cinema PRIVATE -Wall -Wextra -Wno-unused-parameter ${LUMA_SANITIZER_FLAGS})
if(LUMA_SANITIZER_FLAGS)
    target_link_options(luma-cinema PRIVATE ${LUMA_SANITIZER_FLAGS})
endif()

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
        target_compile_options(luma_nvof PRIVATE -Wall -Wextra -Wno-unused-parameter ${LUMA_SANITIZER_FLAGS})
        if(LUMA_SANITIZER_FLAGS)
            target_link_options(luma_nvof PRIVATE ${LUMA_SANITIZER_FLAGS})
        endif()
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
if(TARGET luma-placebo-libav)
    install(TARGETS luma-placebo-libav
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/lumacinema NAMELINK_SKIP)
    cmake_path(ABSOLUTE_PATH CMAKE_INSTALL_BINDIR
        BASE_DIRECTORY "${CMAKE_INSTALL_PREFIX}" NORMALIZE
        OUTPUT_VARIABLE LUMA_NATIVE_BINDIR_ABSOLUTE)
    cmake_path(ABSOLUTE_PATH CMAKE_INSTALL_LIBDIR
        BASE_DIRECTORY "${CMAKE_INSTALL_PREFIX}" NORMALIZE
        OUTPUT_VARIABLE LUMA_NATIVE_LIBDIR_ABSOLUTE)
    file(RELATIVE_PATH LUMA_NATIVE_HELPER_RELATIVE_DIR
        "${LUMA_NATIVE_BINDIR_ABSOLUTE}"
        "${LUMA_NATIVE_LIBDIR_ABSOLUTE}/lumacinema")
    set_property(TARGET luma-cinema APPEND PROPERTY INSTALL_RPATH
        "$ORIGIN/${LUMA_NATIVE_HELPER_RELATIVE_DIR}")
endif()
install(FILES
        "${CMAKE_SOURCE_DIR}/shaders/luma_direct_pipeline.glsl"
        "${CMAKE_SOURCE_DIR}/shaders/luma_mvtools_interp.vpy"
        "${CMAKE_SOURCE_DIR}/shaders/luma_rife_interp.vpy"
        "${CMAKE_SOURCE_DIR}/shaders/luma_nvof_interp.vpy"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/lumacinema/shaders")
install(DIRECTORY "${CMAKE_SOURCE_DIR}/shaders/presets"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/lumacinema/shaders"
        FILES_MATCHING PATTERN "*.glsl" PATTERN "*.md")
install(FILES "${CMAKE_SOURCE_DIR}/packaging/io.github.buguj23.LumaCinema.desktop"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
install(FILES "${CMAKE_SOURCE_DIR}/packaging/io.github.buguj23.LumaCinema.svg"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps")
install(FILES "${CMAKE_SOURCE_DIR}/packaging/io.github.buguj23.LumaCinema.metainfo.xml"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/metainfo")
install(FILES
        "${CMAKE_SOURCE_DIR}/LICENSE"
        "${CMAKE_SOURCE_DIR}/LICENSES/LGPL-2.1-or-later.txt"
        "${CMAKE_SOURCE_DIR}/LICENSES/LGPL-3.0-or-later.txt"
        "${CMAKE_SOURCE_DIR}/shaders/presets/UPSTREAM_LICENSES.md"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/lumacinema")
install(FILES
        "${CMAKE_SOURCE_DIR}/LICENSES/THIRD_PARTY/libplacebo-LGPL-2.1-or-later.txt"
        "${CMAKE_SOURCE_DIR}/LICENSES/THIRD_PARTY/libass-ISC.txt"
        "${CMAKE_SOURCE_DIR}/LICENSES/THIRD_PARTY/FFmpeg-LGPL-2.1-n6.1.1.txt"
        "${CMAKE_SOURCE_DIR}/LICENSES/THIRD_PARTY/mpv-Copyright-0.42.0.txt"
        "${CMAKE_SOURCE_DIR}/LICENSES/THIRD_PARTY/RUST_CRATES.txt"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/lumacinema/third-party")

# C++ Unit Tests (CTest)
option(LUMA_BUILD_AUDIO_PROBE "Build the managed audio integration test driver" OFF)
if(BUILD_TESTING OR LUMA_BUILD_AUDIO_PROBE)
    add_executable(luma_camilladsp_integration tests/camilladsp_integration.cpp)
    target_link_libraries(luma_camilladsp_integration PRIVATE luma-core)
    if(LUMA_SANITIZER_FLAGS)
        target_compile_options(luma_camilladsp_integration PRIVATE ${LUMA_SANITIZER_FLAGS})
        target_link_options(luma_camilladsp_integration PRIVATE ${LUMA_SANITIZER_FLAGS})
    endif()
endif()

if(BUILD_TESTING)
    add_test(NAME luma_camilladsp_live_reload
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_camilladsp_live_reload.py
            --driver $<TARGET_FILE:luma_camilladsp_integration>)
    set_tests_properties(luma_camilladsp_live_reload PROPERTIES TIMEOUT 60)

    if(LUMA_HAS_NATIVE_PLACEBO)
        add_executable(luma_native_surface_integration
            tests/native_surface_integration.cpp
            ${LUMA_VIDEO_VIEWPORT_SRCS}
            ${LUMA_VULKAN_RING_SRCS})
        target_link_libraries(luma_native_surface_integration PRIVATE
            luma-core Qt6::OpenGL Qt6::GuiPrivate ${LUMA_EGL_LIBRARY} ${LUMA_GL_LIBRARY})
        target_compile_options(luma_native_surface_integration PRIVATE
            -Wall -Wextra -Wno-unused-parameter ${LUMA_SANITIZER_FLAGS})
        if(LUMA_SANITIZER_FLAGS)
            target_link_options(luma_native_surface_integration PRIVATE ${LUMA_SANITIZER_FLAGS})
        endif()
        qt_add_shaders(luma_native_surface_integration "native_surface_vertex_shader"
            PREFIX "/luma" BASE "shaders" BATCHABLE GLSL "100es,300es,120,150"
            FILES shaders/luma_post.vert)
        qt_add_shaders(luma_native_surface_integration "native_surface_fragment_shader"
            PREFIX "/luma" BASE "shaders" GLSL "100es,300es,120,150"
            FILES shaders/luma_post.frag)
        foreach(native_backend IN ITEMS opengl vulkan)
            add_test(NAME luma_native_surface_${native_backend} COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tests/run_xvfb_test.py --xvfb ${LUMA_XVFB_EXECUTABLE}
                --timeout 170 -- $<TARGET_FILE:luma_native_surface_integration> ${native_backend}
                ${CMAKE_BINARY_DIR}/native-surface-${native_backend}-evidence)
            set_tests_properties(luma_native_surface_${native_backend} PROPERTIES TIMEOUT 180
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;QT_QPA_PLATFORM=xcb;MALLOC_PERTURB_=1")
        endforeach()
    endif()
    add_executable(luma_verification_transport_tests
        tests/verification_transport_tests.cpp
        src/verify/VerificationTransport.cpp)
    target_include_directories(luma_verification_transport_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(luma_verification_transport_tests PRIVATE Qt6::Core Qt6::Network)
    target_compile_options(luma_verification_transport_tests PRIVATE -Wall -Wextra ${LUMA_SANITIZER_FLAGS})
    if(LUMA_SANITIZER_FLAGS)
        target_link_options(luma_verification_transport_tests PRIVATE ${LUMA_SANITIZER_FLAGS})
    endif()
    add_test(NAME luma_verification_transport_tests COMMAND luma_verification_transport_tests)

    add_executable(luma_video_surface_integration
        tests/video_surface_integration.cpp
        ${LUMA_VIDEO_VIEWPORT_SRCS}
        ${LUMA_VULKAN_RING_SRCS}
    )
    target_link_libraries(luma_video_surface_integration PRIVATE
        luma-core Qt6::OpenGL Qt6::GuiPrivate ${LUMA_EGL_LIBRARY} ${LUMA_GL_LIBRARY})
    target_compile_options(luma_video_surface_integration PRIVATE
        -Wall -Wextra -Wno-unused-parameter ${LUMA_SANITIZER_FLAGS})
    if(LUMA_SANITIZER_FLAGS)
        target_link_options(luma_video_surface_integration PRIVATE ${LUMA_SANITIZER_FLAGS})
    endif()
    qt_add_shaders(luma_video_surface_integration "surface_test_vertex_shader"
        PREFIX "/luma" BASE "shaders" BATCHABLE GLSL "100es,300es,120,150"
        FILES shaders/luma_post.vert)
    qt_add_shaders(luma_video_surface_integration "surface_test_fragment_shader"
        PREFIX "/luma" BASE "shaders" GLSL "100es,300es,120,150"
        FILES shaders/luma_post.frag)

    add_executable(luma_unit_tests
        tests/unit_tests.cpp
        src/core/DesktopBridge.hpp
        src/core/DesktopBridge.cpp
        src/core/DisplayColorProbe.hpp
        src/core/DisplayColorProbe.cpp
        ${LUMA_DIRECT_HDR_SRCS}
        ${LUMA_HUB_CLIENT_SRCS}
        src/gpu/VulkanTelemetry.hpp
        src/gpu/VulkanTelemetry.cpp
        src/audio/PipeWireController.hpp
        src/audio/PipeWireController.cpp
        src/audio/TicketAudioPlayer.hpp
        src/audio/TicketAudioPlayer.cpp
    )
    target_link_libraries(luma_unit_tests PRIVATE luma-core Qt6::Multimedia)
    target_compile_options(luma_unit_tests PRIVATE -Wall -Wextra -Wno-unused-parameter ${LUMA_SANITIZER_FLAGS})
    if(LUMA_SANITIZER_FLAGS)
        target_link_options(luma_unit_tests PRIVATE ${LUMA_SANITIZER_FLAGS})
    endif()
    add_test(NAME luma_unit_tests COMMAND luma_unit_tests)

    add_executable(luma_mpv_controller_tests
        tests/mpv_controller_tests.cpp
        src/core/DisplayColorProbe.hpp
        src/core/DisplayColorProbe.cpp
        src/core/WaylandNativeBridge.hpp
        src/core/WaylandNativeBridge.cpp
        ${LUMA_HUB_CLIENT_SRCS}
        src/gpu/VulkanTelemetry.hpp
        src/gpu/VulkanTelemetry.cpp
        ${LUMA_VULKAN_RING_SRCS}
        ${LUMA_VIDEO_VIEWPORT_SRCS}
        ${LUMA_DIRECT_HDR_SRCS}
        ${LUMA_MPV_CONTROLLER_SRCS}
        src/audio/PipeWireController.hpp
        src/audio/PipeWireController.cpp
    )
    target_link_libraries(luma_mpv_controller_tests PRIVATE
        luma-core Qt6::OpenGL Qt6::GuiPrivate ${LUMA_EGL_LIBRARY} ${LUMA_GL_LIBRARY})
    target_compile_options(luma_mpv_controller_tests PRIVATE
        -Wall -Wextra -Wno-unused-parameter ${LUMA_SANITIZER_FLAGS})
    if(LUMA_SANITIZER_FLAGS)
        target_link_options(luma_mpv_controller_tests PRIVATE ${LUMA_SANITIZER_FLAGS})
    endif()
    add_test(NAME luma_mpv_controller_tests COMMAND luma_mpv_controller_tests)
    set_tests_properties(luma_mpv_controller_tests PROPERTIES
                         TIMEOUT 60
                         ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

    add_executable(luma_bottom_layer_tests
        tests/bottom_layer_tests.cpp
        tests/bottom_layer_wayland_tests.cpp
        src/core/DisplayColorProbe.hpp
        src/core/DisplayColorProbe.cpp
        src/core/WaylandNativeBridge.hpp
        src/core/WaylandNativeBridge.cpp
        src/gpu/VulkanTelemetry.hpp
        src/gpu/VulkanTelemetry.cpp
    )
    target_link_libraries(luma_bottom_layer_tests PRIVATE luma-core)
    target_compile_options(luma_bottom_layer_tests PRIVATE -Wall -Wextra -Wno-unused-parameter ${LUMA_SANITIZER_FLAGS})
    if(LUMA_SANITIZER_FLAGS)
        target_link_options(luma_bottom_layer_tests PRIVATE ${LUMA_SANITIZER_FLAGS})
    endif()
    add_test(NAME luma_bottom_layer_tests COMMAND luma_bottom_layer_tests)

    if(LUMA_HAS_WAYLAND_NATIVE AND WAYLAND_SERVER_FOUND)
        add_executable(wayland_subsurface_tests
            tests/wayland_subsurface_tests.cpp
        )
        target_link_libraries(wayland_subsurface_tests PRIVATE
            luma-core
            PkgConfig::WAYLAND_SERVER
        )
        target_compile_options(wayland_subsurface_tests PRIVATE
            -Wall -Wextra -Wno-unused-parameter ${LUMA_SANITIZER_FLAGS})
        if(LUMA_SANITIZER_FLAGS)
            target_link_options(wayland_subsurface_tests PRIVATE ${LUMA_SANITIZER_FLAGS})
        endif()
        add_test(NAME wayland_subsurface_tests COMMAND wayland_subsurface_tests)
        set_tests_properties(wayland_subsurface_tests PROPERTIES
                             TIMEOUT 60
                             ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    endif()

    add_executable(luma_decode_probe_tests
        tests/decode_probe_tests.cpp
        src/gpu/VulkanTelemetry.hpp
        src/gpu/VulkanTelemetry.cpp
    )
    target_link_libraries(luma_decode_probe_tests PRIVATE luma-core)
    target_compile_options(luma_decode_probe_tests PRIVATE -Wall -Wextra -Wno-unused-parameter ${LUMA_SANITIZER_FLAGS})
    if(LUMA_SANITIZER_FLAGS)
        target_link_options(luma_decode_probe_tests PRIVATE ${LUMA_SANITIZER_FLAGS})
    endif()
    add_test(NAME luma_decode_probe_tests COMMAND luma_decode_probe_tests)

    add_executable(luma_vulkan_ring_tests
        tests/vulkan_ring_tests.cpp
        ${LUMA_VIDEO_VIEWPORT_SRCS}
        ${LUMA_VULKAN_RING_SRCS}
    )
    target_link_libraries(luma_vulkan_ring_tests PRIVATE
        luma-core Qt6::OpenGL Qt6::GuiPrivate ${LUMA_EGL_LIBRARY} ${LUMA_GL_LIBRARY})
    target_compile_options(luma_vulkan_ring_tests PRIVATE
        -Wall -Wextra -Wno-unused-parameter ${LUMA_SANITIZER_FLAGS})
    if(LUMA_SANITIZER_FLAGS)
        target_link_options(luma_vulkan_ring_tests PRIVATE ${LUMA_SANITIZER_FLAGS})
    endif()
    add_test(NAME luma_vulkan_ring_tests COMMAND luma_vulkan_ring_tests)
    set_tests_properties(luma_vulkan_ring_tests PROPERTIES
                         ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

    add_executable(luma_frame_pacer_benchmark tests/frame_pacer_benchmark.cpp)
    target_link_libraries(luma_frame_pacer_benchmark PRIVATE luma-core)
    target_compile_options(luma_frame_pacer_benchmark PRIVATE -Wall -Wextra ${LUMA_SANITIZER_FLAGS})
    if(LUMA_SANITIZER_FLAGS)
        target_link_options(luma_frame_pacer_benchmark PRIVATE ${LUMA_SANITIZER_FLAGS})
    endif()
    add_test(NAME luma_frame_pacer_benchmark COMMAND luma_frame_pacer_benchmark)

    add_executable(luma_startup_tests
        tests/startup_tests.cpp
        src/core/AppFonts.hpp
    )
    target_include_directories(luma_startup_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(luma_startup_tests PRIVATE luma-core Qt6::Core Qt6::Gui Qt6::Qml Qt6::Network)
    target_compile_options(luma_startup_tests PRIVATE -Wall -Wextra -Wno-unused-parameter ${LUMA_SANITIZER_FLAGS})
    if(LUMA_SANITIZER_FLAGS)
        target_link_options(luma_startup_tests PRIVATE ${LUMA_SANITIZER_FLAGS})
    endif()
    add_test(NAME luma_startup_tests
             COMMAND luma_startup_tests $<TARGET_FILE:luma-cinema>)
    set_tests_properties(luma_startup_tests PROPERTIES
                         TIMEOUT 60
                         ENVIRONMENT "QT_QPA_PLATFORM=offscreen;LIBGL_ALWAYS_SOFTWARE=1;QSG_RHI_BACKEND=opengl")

    set(LUMA_REQUIRE_QML_TESTS_DEFAULT OFF)
    if(DEFINED ENV{CI} AND NOT "$ENV{CI}" STREQUAL "" AND NOT "$ENV{CI}" STREQUAL "0" AND NOT "$ENV{CI}" STREQUAL "false")
        set(LUMA_REQUIRE_QML_TESTS_DEFAULT ON)
    endif()
    option(LUMA_REQUIRE_QML_TESTS "Fail configuration when Qt6QuickTest is unavailable during testing" ${LUMA_REQUIRE_QML_TESTS_DEFAULT})
    if(LUMA_REQUIRE_QML_TESTS)
        find_package(Qt6 6.7 REQUIRED COMPONENTS QuickTest)
    else()
        find_package(Qt6 6.7 QUIET COMPONENTS QuickTest)
    endif()
    if(Qt6QuickTest_FOUND)
        add_executable(luma_qml_tests
            tests/qml_test_main.cpp
            src/core/AppFonts.hpp
            src/core/DesktopBridge.hpp
            src/core/DesktopBridge.cpp
            src/core/RoundedImageProvider.hpp)
        target_include_directories(luma_qml_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_definitions(luma_qml_tests PRIVATE
            LUMA_QML_SRC_DIR="${CMAKE_CURRENT_SOURCE_DIR}/qml"
            LUMA_GENERATED_QML_DIR="${CMAKE_CURRENT_BINARY_DIR}/generated")
        if(TARGET luma_vector_icons)
            add_dependencies(luma_qml_tests luma_vector_icons)
        endif()
        target_link_libraries(luma_qml_tests PRIVATE luma-core Qt6::QuickTest Qt6::Quick Qt6::Qml Qt6::Gui Qt6::Core)
        add_test(NAME luma_qml_tests
                 COMMAND luma_qml_tests -input ${CMAKE_CURRENT_SOURCE_DIR}/tests/qml)
        set_tests_properties(luma_qml_tests PROPERTIES
                             ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    elseif(LUMA_REQUIRE_QML_TESTS)
        message(FATAL_ERROR "Qt6QuickTest is required when LUMA_REQUIRE_QML_TESTS is enabled")
    else()
        message(STATUS "Qt6QuickTest unavailable; skipping luma_qml_tests registration")
    endif()
endif()
