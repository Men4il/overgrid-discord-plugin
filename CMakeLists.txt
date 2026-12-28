cmake_minimum_required(VERSION 3.24)
project(OvergridDiscordPlugin VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(discord_plugin SHARED
    src/plugin_main.cpp
    src/core/config_store.cpp
    src/audio/wasapi_controller.cpp
    src/discord/oauth_pkce.cpp
    src/discord/rpc_client.cpp
    src/discord/ws_bridge.cpp
    src/discord/discord_hub.cpp
    src/discord/avatar_cache.cpp
    src/capture/source_enum.cpp
    src/capture/uia_screenshare.cpp
    src/ui/bubble_window.cpp
    src/ui/rpc_setup_dialog.cpp
    src/ui/widget_view.cpp
    src/ui/dock_tab.cpp
)

target_include_directories(discord_plugin PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/sdk
)

target_compile_definitions(discord_plugin PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _WIN32_WINNT=0x0A00
    OVERGRID_DISCORD_VERSION="1.0.0"
)

if(MSVC)
    target_compile_options(discord_plugin PRIVATE
        /W4
        /permissive-
        /utf-8
        /EHsc
        /Zc:__cplusplus
        $<$<CONFIG:Release>:/O2 /Oi /GL /Gy /Gw /GS- /DNDEBUG>
    )
    target_link_options(discord_plugin PRIVATE
        $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF /INCREMENTAL:NO>
    )
    # Static CRT keeps the DLL completely self-contained without VCRUNTIME mismatch
    set_property(TARGET discord_plugin PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

target_link_libraries(discord_plugin PRIVATE
    d2d1
    d3d11
    dxgi
    dcomp
    dwrite
    dwmapi
    windowscodecs
    winhttp
    ws2_32
    bcrypt
    crypt32
    ole32
    oleaut32
    shell32
    user32
    gdi32
    comctl32
    mmdevapi
    uiautomationcore
)

set_target_properties(discord_plugin PROPERTIES
    PREFIX ""
    OUTPUT_NAME "discord_plugin"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
