find_package(Qt6 6.8 REQUIRED COMPONENTS
    Core
    Gui
    Qml
    Quick
    QuickControls2
    OpenGL
    ShaderTools
    Network
    DBus
)
find_package(PkgConfig REQUIRED)
find_package(Vulkan REQUIRED)

pkg_check_modules(MPV REQUIRED IMPORTED_TARGET mpv)
pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)

qt_standard_project_setup(REQUIRES 6.8)

qt_add_executable(luma-cinema
    src/main.cpp
    src/core/HwDecRouter.hpp
    src/core/HwDecRouter.cpp
    src/gpu/VulkanTelemetry.hpp
    src/gpu/VulkanTelemetry.cpp
    src/backend/MpvVideoItem.hpp
    src/backend/MpvVideoItem.cpp
    src/backend/MpvPlayerController.hpp
    src/backend/MpvPlayerController.cpp
    src/audio/PipeWireController.hpp
    src/audio/PipeWireController.cpp
    src/ipc/MprisService.hpp
    src/ipc/MprisService.cpp
    src/ipc/HubClient.hpp
    src/ipc/HubClient.cpp
    src/verify/VerificationServer.hpp
    src/verify/VerificationServer.cpp
)

set_source_files_properties(qml/theme/Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)

qt_add_qml_module(luma-cinema
    URI LumaCinema
    VERSION 1.0
    QML_FILES
        qml/Main.qml
        qml/theme/Theme.qml
        qml/components/VectorIcon.qml
        qml/components/GlassIsland.qml
        qml/components/IconButton.qml
        qml/components/Sidebar.qml
        qml/components/ToggleSwitch.qml
        qml/components/SegmentedControl.qml
        qml/components/ConfirmDialog.qml
        qml/components/TicketModal.qml
        qml/components/ProgressiveTopBar.qml
        qml/components/PosterCard.qml
        qml/components/TicketCard.qml
        qml/player/PlayerView.qml
        qml/player/PlayerControlBar.qml
        qml/player/HdrEnhanceDrawer.qml
        qml/player/MediaInfoSheet.qml
        qml/player/TrackDrawer.qml
        qml/views/LibraryView.qml
        qml/views/ServersView.qml
        qml/views/HistoryView.qml
        qml/views/FavoritesView.qml
        qml/views/IptvView.qml
        qml/views/DetailSheet.qml
        qml/views/TicketWalletView.qml
        qml/views/SettingsView.qml
)

# Pre-compile real-time Qt RHI post-processing shader (ZERO runtime GLSL compiles, ZERO /tmp writes!)
qt_add_shaders(luma-cinema "luma_shaders"
    PREFIX "/luma"
    BASE "shaders"
    FILES
        shaders/luma_post.frag
)

# Copy Direct HDR libplacebo shader alongside the binary so deployment is self-contained
add_custom_command(TARGET luma-cinema POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:luma-cinema>/shaders"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/shaders/luma_direct_pipeline.glsl"
        "$<TARGET_FILE_DIR:luma-cinema>/shaders/luma_direct_pipeline.glsl"
)

target_include_directories(luma-cinema PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(luma-cinema PRIVATE
    LUMA_SHADER_DIR="${CMAKE_SOURCE_DIR}/shaders"
    LUMA_APP_VERSION="${PROJECT_VERSION}"
)

target_link_libraries(luma-cinema PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Qml
    Qt6::Quick
    Qt6::QuickControls2
    Qt6::OpenGL
    Qt6::Network
    Qt6::DBus
    Vulkan::Vulkan
    PkgConfig::MPV
    PkgConfig::PIPEWIRE
)

target_compile_options(luma-cinema PRIVATE
    -Wall -Wextra -Wno-unused-parameter
)
