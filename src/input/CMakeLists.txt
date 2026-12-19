# rexinput - Input system library
# Input system and drivers for Xbox 360 controller emulation

add_library(rexinput OBJECT
    input_system.cpp
    active_device.cpp
    input_script.cpp
    device_assignment.cpp
    state_merge.cpp
    mnk/mnk_input_driver.cpp
    nop/nop_input_driver.cpp
)
add_library(rex::input ALIAS rexinput)

rex_target_pch(rexinput
    <mutex>
    <rex/math.h>
    <rex/string.h>
    <rex/memory.h>
    <rex/filesystem.h>
    <rex/thread.h>
    <rex/thread/mutex.h>
    <rex/ppc/context.h>
    <rex/system/kernel_state.h>
    <rex/system/xthread.h>
    <rex/ui/window.h>
    <rex/ui/presenter.h>
)

target_include_directories(rexinput PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
if(WIN32)
    target_sources(rexinput PRIVATE sdl/sdl_input_driver.cpp sdl/virtual_pad.cpp
        sdl/dualsense_haptics.cpp xinput/xinput_input_driver.cpp)
    # DualSense HD haptics: the RenHDrum bridge (C, MIT), which loads the optional renhdrum.dll.
    # SDL is static here, so the bridge gets SDL's functions from a table (RH_SDL_STATIC).
    set(REX_RENHDRUM_DIR ${PROJECT_SOURCE_DIR}/thirdparty/renhdrum)
    target_sources(rexinput PRIVATE
        ${REX_RENHDRUM_DIR}/renhdrum_recomp_bridge.c
        ${REX_RENHDRUM_DIR}/rh_sdl_static.c)
    set_source_files_properties(
        ${REX_RENHDRUM_DIR}/renhdrum_recomp_bridge.c
        ${REX_RENHDRUM_DIR}/rh_sdl_static.c
        PROPERTIES SKIP_PRECOMPILE_HEADERS ON COMPILE_DEFINITIONS RH_SDL_STATIC=1)
    target_include_directories(rexinput PRIVATE ${REX_RENHDRUM_DIR})
else()
    target_sources(rexinput PRIVATE sdl/sdl_input_driver.cpp sdl/virtual_pad.cpp
        sdl/dualsense_haptics.cpp)
endif()

target_link_libraries(rexinput PUBLIC rexcore rexui SDL3::SDL3)
