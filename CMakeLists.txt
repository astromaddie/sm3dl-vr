cmake_minimum_required(VERSION 3.24)
if(POLICY CMP0141)
    cmake_policy(SET CMP0141 NEW)
endif()
set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "$<$<CONFIG:Debug,RelWithDebInfo>:Embedded>")
set(CMAKE_TRY_COMPILE_CONFIGURATION Release)
project(SuperMario3DLandRecompiled LANGUAGES C CXX)

if(WIN32)
    if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR
       (MSVC AND NOT MSVC_CXX_ARCHITECTURE_ID STREQUAL "x64") OR
       (NOT MSVC AND NOT (MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")))
        message(FATAL_ERROR "Use the Windows x64 MSVC or LLVM-MinGW toolchain")
    endif()
elseif(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR
       NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|aarch64)$" OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Supported targets are Windows x64, Linux x86-64 and Linux AArch64 (Steam Frame)")
endif()
set(SM3DL_AARCH64 OFF)
if(CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
    # The Steam Frame build: an AArch64 shader JIT (src/pica_shader_jit_arm64.cpp), NEON for the SSE
    # helpers (src/sm3dl_simd.h). x86 never fuses a*b+c and has a signed char, so
    # keep both here and the results match the x86 builds.
    set(SM3DL_AARCH64 ON)
    add_compile_options(-ffp-contract=off -fsigned-char
        "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/src/sniper_compat.h>")
endif()

set(CMAKE_C_STANDARD 17)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Keep standalone builds independent of the player's installed MSVC runtime.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(UPSTREAM "${CMAKE_CURRENT_SOURCE_DIR}/build/upstream")
set(RUNTIME "${CMAKE_CURRENT_BINARY_DIR}/runtime")
set(GENERATED "${CMAKE_CURRENT_SOURCE_DIR}/generated/sm3dl-eur")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
option(SM3DL_VR "Add the VR capture and replay hooks (desktop research builds) and, with OpenXR, the headset" OFF)
if(WIN32)
    set(SDL3_DIR "${UPSTREAM}/SDL3-3.4.0/cmake")
    find_package(SDL3 REQUIRED CONFIG COMPONENTS SDL3)
    set(DXC "${UPSTREAM}/dxc-1.8.2505.1/bin/x64/dxc.exe")
else()
    find_package(Threads REQUIRED)
    if(SM3DL_AARCH64)
        # Steam Linux Runtime 4 has no libcrypto.so.1.1, so link sniper's static one.
        set(OPENSSL_USE_STATIC_LIBS ON)
    endif()
    find_package(OpenSSL REQUIRED COMPONENTS Crypto)
    set(SDL_SHARED OFF)
    set(SDL_STATIC ON)
    set(SDL_TEST_LIBRARY OFF)
    set(SM3DL_SDL_SOURCE "${UPSTREAM}/SDL3-3.4.0-linux")
    if(SM3DL_VR)
        # OpenXR needs SDL's Vulkan instance and device made by the runtime: a patched copy of SDL
        # (tools/sdl_xr.py). The flat build uses SDL as it comes.
        set(SM3DL_SDL_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/sdl-xr-src")
        execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/sdl_xr.py"
                                "${UPSTREAM}/SDL3-3.4.0-linux" "${SM3DL_SDL_SOURCE}" COMMAND_ERROR_IS_FATAL ANY)
    endif()
    add_subdirectory("${SM3DL_SDL_SOURCE}" "${CMAKE_CURRENT_BINARY_DIR}/sdl" EXCLUDE_FROM_ALL)
    set(DXC "${UPSTREAM}/dxc-linux-1.8.2505.1/bin/dxc")
endif()
set(SM3DL_VR_ARGS)
if(SM3DL_VR)
    set(SM3DL_VR_ARGS --vr)
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    tools/prepare_runtime.py tools/alon_runtime.py tools/coherent_pica_fast.py tools/coherent_timer.py
    tools/vr_runtime.py tools/frame_speed.py tools/pica_spec.py tools/sdl_xr.py src/sm3dl_pica_variants.inc src/sm3dl_pica_spec.inc)
execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/alon_runtime.py"
            "${UPSTREAM}/clockwork-master/runtime" "${RUNTIME}" ${SM3DL_VR_ARGS}
    COMMAND_ERROR_IS_FATAL ANY
)

file(GLOB TRANSLATED_CODE CONFIGURE_DEPENDS "${GENERATED}/*.c")
if(NOT TRANSLATED_CODE OR NOT EXISTS "${GENERATED}/alon_eur_payload.inc")
    message(FATAL_ERROR "Prepare the game with build.cmd on Windows or build.sh on Linux")
endif()
if(SM3DL_VR)
    # The capture camera, the RNG check and the clipping probe (src/vr_camera.cpp) take over the
    # 60 fps patch's camera_entry, the xorshift RNG and the actor clipping judge's two range tests
    # (0x330134 is 0x33013c with the judge's far distance; the recompiler inlined it).
    # The frozen-draw rule takes the draw disconnect and reconnect requests (0x250f94, 0x250f7c),
    # and the frozen-actor cache the class draw (0x32fcec), the shape draw inside it (0x190f58) and
    # the single-instance draw (0x335704).
    foreach(wrap "recomp_003a.c:f_003a19bc" "recomp_0024.c:f_0024b12c" "recomp_0033.c:f_00330134,f_0033013c,f_00335704"
            "recomp_0025.c:f_00250f94,f_00250f7c" "recomp_0032.c:f_0032fcec"
            "recomp_0019.c:f_00190f58")
        string(REPLACE ":" ";" wrap "${wrap}")
        list(GET wrap 0 file)
        list(GET wrap 1 function)
        string(REPLACE "," ";" function "${function}")
        set(wrapped "${CMAKE_CURRENT_BINARY_DIR}/vr_wrapped/${file}")
        add_custom_command(OUTPUT "${wrapped}"
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/vr_wrap.py"
                    "${GENERATED}/${file}" "${wrapped}" ${function}
            DEPENDS tools/vr_wrap.py "${GENERATED}/${file}"
            VERBATIM)
        list(REMOVE_ITEM TRANSLATED_CODE "${GENERATED}/${file}")
        list(APPEND TRANSLATED_CODE "${wrapped}")
    endforeach()
endif()
add_library(game_code OBJECT ${TRANSLATED_CODE})
target_include_directories(game_code PRIVATE "${RUNTIME}/include" "${GENERATED}")
target_compile_definitions(game_code PRIVATE RECOMP_TRACE_CALLS)
option(SM3DL_FAST_BUILD "Disable optimization for shorter iteration builds" ON)
if(MSVC)
    target_compile_options(game_code PRIVATE /bigobj /fp:precise /w
        $<IF:$<BOOL:${SM3DL_FAST_BUILD}>,/Od,/O1>)
else()
    # The Frame's game thread is short of time at 60 game frames in VR, and -O2 costs the build
    # about a fifth more than -O1 per file.
    if(SM3DL_AARCH64)
        set(SM3DL_GAME_CODE_OPT -O2)
    else()
        set(SM3DL_GAME_CODE_OPT -O1)
    endif()
    target_compile_options(game_code PRIVATE -ffp-contract=off -fwrapv -w
        $<IF:$<BOOL:${SM3DL_FAST_BUILD}>,-O0,${SM3DL_GAME_CODE_OPT}>)
endif()

set(RUNTIME_FILES
    arm_ops.c
    audio/bcstm.cpp audio/dsp_hle.cpp
    dump.cpp frontend/sdl.cpp frontend/settings.cpp
    hle/apt.cpp hle/cfg.cpp hle/dsp.cpp hle/err.cpp hle/frd.cpp hle/fs.cpp
    hle/gsp.cpp hle/hid.cpp hle/offline.cpp hle/ptm.cpp hle/service.cpp hle/srv.cpp
    hle/stubs.cpp hle/uds.cpp hle/y2r.cpp
    kernel/kernel.cpp kernel/svc.cpp
    level5.cpp loader.cpp log.cpp memory.cpp mods.cpp net/air.cpp net/relay.cpp platform.cpp
    video/gpu/gpu.cpp video/lighting.cpp video/pica.cpp video/raster.cpp video/shader.cpp
    video/texture.cpp video/transfer.cpp video/upscale.cpp video/widescreen.cpp
)
list(TRANSFORM RUNTIME_FILES PREPEND "${RUNTIME}/src/")

add_executable(SuperMario3DLand src/main.cpp src/shared_font.cpp src/save_storage.cpp src/pica_shader_jit.cpp src/pica_shader_jit_arm64.cpp src/pica_shader_jit_check.cpp
    src/cecd.cpp src/microphone.cpp src/local_mii.cpp src/apt_wrap.cpp src/hd_texture_pack.cpp src/cityhash64.cpp ${RUNTIME_FILES})
set_target_properties(SuperMario3DLand PROPERTIES OUTPUT_NAME SuperMario3DLandRecompiled)
target_include_directories(SuperMario3DLand PRIVATE "${RUNTIME}/include" "${RUNTIME}/src" "${GENERATED}" src)
if(NOT SM3DL_AARCH64)
    target_include_directories(SuperMario3DLand PRIVATE "${UPSTREAM}/xbyak-df112862583c2d327c1d9782fd28f53aa675f11d")
endif()
target_link_libraries(SuperMario3DLand PRIVATE game_code SDL3::SDL3)
if(WIN32)
    target_compile_definitions(SuperMario3DLand PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(SuperMario3DLand PRIVATE ws2_32 bcrypt)
    if(MSVC)
        target_compile_options(SuperMario3DLand PRIVATE /W3 /utf-8)
    else()
        target_compile_definitions(SuperMario3DLand PRIVATE WINVER=0x0A00 _WIN32_WINNT=0x0A00 NTDDI_VERSION=0x0A000002)
        target_link_options(SuperMario3DLand PRIVATE -static -municode)
        target_link_libraries(SuperMario3DLand PRIVATE comctl32 dwmapi)
    endif()
    add_custom_command(TARGET SuperMario3DLand POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:SDL3::SDL3>" "$<TARGET_FILE_DIR:SuperMario3DLand>"
    )
else()
    target_link_libraries(SuperMario3DLand PRIVATE OpenSSL::Crypto Threads::Threads)
endif()

enable_testing()
add_test(NAME cartridge_integrity
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/verify_extraction.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/extracted/SM3DL-EUR.cxi")



add_test(NAME native_startup_routine
    COMMAND SuperMario3DLand --verify-startup "${CMAKE_CURRENT_SOURCE_DIR}/extracted/SM3DL-EUR.cxi")

add_test(NAME etc1a4_texture_updates COMMAND SuperMario3DLand --verify-textures)
add_test(NAME native_display_colors COMMAND SuperMario3DLand --verify-display-colors)
add_test(NAME gamepad_mapping COMMAND SuperMario3DLand --verify-gamepad)
add_test(NAME display_aspect_ratios COMMAND SuperMario3DLand --verify-aspect-ratio)
add_test(NAME mystery_box_applet_wrap COMMAND SuperMario3DLand --verify-apt-wrap)
add_test(NAME vertex_shader_jit COMMAND SuperMario3DLand --verify-shader-jit)

set(LCD_HEADER "${CMAKE_CURRENT_BINARY_DIR}/sm3dl_lcd.inc")
add_custom_command(OUTPUT "${LCD_HEADER}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_lcd.py"
            "${DXC}" "${CMAKE_CURRENT_SOURCE_DIR}/src/lcd_blit.hlsl" "${LCD_HEADER}"
    DEPENDS tools/compile_lcd.py src/lcd_blit.hlsl "${DXC}"
    VERBATIM)
target_sources(SuperMario3DLand PRIVATE "${LCD_HEADER}")
foreach(entry estimate screen_motion interpolate)
    set(profile ps_6_0)
    if(entry STREQUAL "screen_motion")
        set(profile vs_6_0)
    endif()
    set(header "${CMAKE_CURRENT_BINARY_DIR}/sm3dl_${entry}.inc")
    add_custom_command(OUTPUT "${header}"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_lcd.py"
                "${DXC}" "${CMAKE_CURRENT_SOURCE_DIR}/src/lcd_interpolation.hlsl" "${header}"
                --entry "${entry}" --symbol "sm3dl_${entry}" --profile "${profile}"
        DEPENDS tools/compile_lcd.py src/lcd_interpolation.hlsl "${DXC}"
        VERBATIM)
    target_sources(SuperMario3DLand PRIVATE "${header}")
endforeach()
target_include_directories(SuperMario3DLand PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
if(SM3DL_VR)
    set(VR_HEADER "${CMAKE_CURRENT_BINARY_DIR}/sm3dl_vr_replay.inc")
    add_custom_command(OUTPUT "${VR_HEADER}"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_lcd.py"
                "${DXC}" "${CMAKE_CURRENT_SOURCE_DIR}/src/vr_replay.hlsl" "${VR_HEADER}"
                --symbol sm3dl_vr_replay --profile vs_6_0
        DEPENDS tools/compile_lcd.py src/vr_replay.hlsl "${DXC}"
        VERBATIM)
    foreach(entry vs ps)
        set(header "${CMAKE_CURRENT_BINARY_DIR}/sm3dl_vr_panel_${entry}.inc")
        add_custom_command(OUTPUT "${header}"
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_lcd.py"
                    "${DXC}" "${CMAKE_CURRENT_SOURCE_DIR}/src/vr_panel.hlsl" "${header}"
                    --entry "${entry}_main" --symbol "sm3dl_vr_panel_${entry}" --profile "${entry}_6_0"
            DEPENDS tools/compile_lcd.py src/vr_panel.hlsl "${DXC}"
            VERBATIM)
        target_sources(SuperMario3DLand PRIVATE "${header}")
    endforeach()
    foreach(entry vs ps)
        set(header "${CMAKE_CURRENT_BINARY_DIR}/sm3dl_vr_fade_${entry}.inc")
        add_custom_command(OUTPUT "${header}"
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_lcd.py"
                    "${DXC}" "${CMAKE_CURRENT_SOURCE_DIR}/src/vr_fade.hlsl" "${header}"
                    --entry "${entry}_main" --symbol "sm3dl_vr_fade_${entry}" --profile "${entry}_6_0"
            DEPENDS tools/compile_lcd.py src/vr_fade.hlsl "${DXC}"
            VERBATIM)
        target_sources(SuperMario3DLand PRIVATE "${header}")
    endforeach()
    target_sources(SuperMario3DLand PRIVATE "${VR_HEADER}" src/vr_camera.cpp src/vr_xr.cpp)
    set_source_files_properties("${RUNTIME}/src/video/gpu/gpu.cpp" PROPERTIES OBJECT_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/vr_replay_gpu.inc;${CMAKE_CURRENT_SOURCE_DIR}/src/vr_live_gpu.inc;${CMAKE_CURRENT_SOURCE_DIR}/src/vr_live.h")
    # The headset (src/vr_xr.cpp): Linux with the OpenXR loader (the Frame build passes OpenXR_DIR)
    if(NOT WIN32)
        find_package(OpenXR CONFIG QUIET)
    endif()
    if(OpenXR_FOUND)
        set_source_files_properties(src/vr_xr.cpp PROPERTIES COMPILE_DEFINITIONS SM3DL_VR_XR=1
            INCLUDE_DIRECTORIES "${SM3DL_SDL_SOURCE}/src/video/khronos")
        target_link_libraries(SuperMario3DLand PRIVATE OpenXR::openxr_loader ${CMAKE_DL_LIBS})
        message(STATUS "VR: OpenXR headset support")
    else()
        set_source_files_properties(src/vr_xr.cpp PROPERTIES COMPILE_DEFINITIONS SM3DL_VR_XR=0)
    endif()
endif()
