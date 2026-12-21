# The pause menu (include/rex/ui/overlay/pause_menu.h) without a game, a window or a GPU: unit checks
# of its behaviour, and pictures of it in a style. Not part of the SDK's build:
#
#   cmake -S tests/pause_menu -B <build> -G Ninja -DSTYLES_DIR=<folder with the games' style headers>
#         [-DTHIRDPARTY_DIR=<folder with imgui, fmt, spdlog, stb>]
#   <build>/pause_menu_test                       the checks
#   <build>/pause_menu_test --pictures <folder>   and the pictures (--help: fonts, backgrounds)
cmake_minimum_required(VERSION 3.20)
project(pause_menu_test CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

get_filename_component(SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(THIRDPARTY_DIR "${SDK_DIR}/thirdparty" CACHE PATH "The SDK's thirdparty folder")
set(STYLES_DIR "" CACHE PATH "Folder with top_spin_3.h, forza3.h, knights_contract.h, graw.h, graw2.h")

add_executable(pause_menu_test
    main.cpp
    checks.cpp
    scenes.cpp
    picture.cpp
    stubs.cpp
    ${SDK_DIR}/src/ui/fonts_inter.cpp
    ${SDK_DIR}/src/ui/overlay/overlay_text.cpp
    ${SDK_DIR}/src/ui/overlay/pause_menu_draw.cpp
    ${SDK_DIR}/src/ui/overlay/pause_menu_state.cpp
    ${THIRDPARTY_DIR}/imgui/imgui.cpp
    ${THIRDPARTY_DIR}/imgui/imgui_draw.cpp
    ${THIRDPARTY_DIR}/imgui/imgui_tables.cpp
    ${THIRDPARTY_DIR}/imgui/imgui_widgets.cpp
)
target_include_directories(pause_menu_test PRIVATE
    ${SDK_DIR}/include
    ${SDK_DIR}/src
    ${THIRDPARTY_DIR}/imgui
    ${THIRDPARTY_DIR}/fmt/include
    ${THIRDPARTY_DIR}/spdlog/include
    ${THIRDPARTY_DIR}/stb
)
target_compile_definitions(pause_menu_test PRIVATE FMT_HEADER_ONLY SPDLOG_FMT_EXTERNAL
    _CRT_SECURE_NO_WARNINGS)
if(STYLES_DIR)
    target_include_directories(pause_menu_test PRIVATE ${STYLES_DIR})
    target_compile_definitions(pause_menu_test PRIVATE HAS_GAME_STYLES)
endif()
