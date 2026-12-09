# Windows 11 x64 host build (llvm-mingw x86_64-w64-mingw32 + lioncash/dynarmic 0BSD).
# Reuses shared dm/host, dm/gfx/nvn, dm/gfx/tex, libvpx, and (in W2.2) dm/android/gfx_vk.c.
#
# Configure:
#   cmake -G Ninja -S dm/windows_x64 -B <build> \
#     -DCMAKE_C_COMPILER=.../x86_64-w64-mingw32-clang.exe \
#     -DCMAKE_CXX_COMPILER=.../x86_64-w64-mingw32-clang++.exe \
#     -DDYNARMIC_DIR=<toolchains>/dynarmic-install \
#     -DDYNARMIC_BUILD_DIR=<toolchains>/dynarmic-build \
#     -DGAME=0100ABF008968000 -DDM_GFX=null
cmake_minimum_required(VERSION 3.22)
project(dmhost_windows_x64 C CXX)

if(NOT GAME)
  message(FATAL_ERROR "GAME is not set: -DGAME=<base game title ID> (dm/games/<id>)")
endif()
if(NOT DYNARMIC_DIR)
  message(FATAL_ERROR "DYNARMIC_DIR is not set: path to installed dynarmic prefix (include/ + lib/)")
endif()

find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(DM ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(ANDROID_DIR ${DM}/android)
set(GEN ${CMAKE_CURRENT_BINARY_DIR}/gen)
file(MAKE_DIRECTORY ${GEN}/${GAME} ${GEN}/x64 ${GEN}/shaders)

# 1. Game profile header (dm/games/game.py header)
set(GAME_H ${GEN}/${GAME}/game_profile.h)
set(GAME_ENV ${CMAKE_COMMAND} -E env PYTHONUTF8=1)
if(DM_GAMES_DIR)
  set(GAME_ENV ${CMAKE_COMMAND} -E env PYTHONUTF8=1 DM_GAMES_DIR=${DM_GAMES_DIR})
endif()
add_custom_target(game_profile ALL
  COMMAND ${GAME_ENV} ${Python3_EXECUTABLE} ${DM}/games/game.py header ${GAME} ${GAME_H}
  BYPRODUCTS ${GAME_H} COMMENT "game profile ${GAME}")
execute_process(COMMAND ${GAME_ENV} ${Python3_EXECUTABLE} ${DM}/games/game.py header ${GAME} ${GAME_H} RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "game.py header ${GAME} failed")
endif()

# 2. Build stamp header
set(STAMP_H ${GEN}/build_stamp.h)
add_custom_target(build_stamp ALL
  COMMAND ${Python3_EXECUTABLE} ${ANDROID_DIR}/tools/build_stamp.py ${STAMP_H}
  BYPRODUCTS ${STAMP_H} COMMENT "build stamp")
execute_process(COMMAND ${Python3_EXECUTABLE} ${ANDROID_DIR}/tools/build_stamp.py ${STAMP_H})

# 3. Generated NVN x64 bridge adapters & nvn_names table
set(NVN_ADAPT_C ${GEN}/x64/x64_nvn_adapters.c)
add_custom_command(OUTPUT ${NVN_ADAPT_C}
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_x64_adapters.py
          ${DM}/gfx/nvn/nvn_thunks.S ${DM}/gfx/nvn/nvn_protos.h ${NVN_ADAPT_C}
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_x64_adapters.py
          ${DM}/gfx/nvn/nvn_thunks.S ${DM}/gfx/nvn/nvn_protos.h)

# 4. Shared host & graphics sources (identical wildcard as dm/android/CMakeLists.txt)
file(GLOB HOST_C ${DM}/host/*.c)
list(REMOVE_ITEM HOST_C
  ${DM}/host/hle_movie_avc.c
  ${DM}/host/hle_movie_av1.c
  ${DM}/host/hle_cheats.c)
file(GLOB GFX_C ${DM}/gfx/*.c ${DM}/gfx/nvn/*.c ${DM}/gfx/tex/*.c)
file(GLOB_RECURSE VPX_C ${DM}/third_party/libvpx/*.c)
list(FILTER VPX_C EXCLUDE REGEX "/arm/|arm_cpudetect\\.c$")

set(VPX_CFG ${GEN}/vpx_config)
execute_process(COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_vpx_x64_config.py
  ${DM}/third_party/libvpx/config ${VPX_CFG} RESULT_VARIABLE vpx_rc)
if(NOT vpx_rc EQUAL 0)
  message(FATAL_ERROR "gen_vpx_x64_config.py failed")
endif()

set(DM_GFX null CACHE STRING "NVN replay backend: null or vk")

add_library(vpx STATIC ${VPX_C})
target_include_directories(vpx PRIVATE ${VPX_CFG} ${DM}/third_party/libvpx ${DM}/third_party/libvpx/config)
target_compile_options(vpx PRIVATE -O2 -w -fsigned-char)

set(WIN_C
  ${CMAKE_CURRENT_SOURCE_DIR}/plat_windows.c
  ${CMAKE_CURRENT_SOURCE_DIR}/x64_bridge.c
  ${CMAKE_CURRENT_SOURCE_DIR}/media_null_win.c
  ${CMAKE_CURRENT_SOURCE_DIR}/apple_stubs_win.c
  ${NVN_ADAPT_C})

set(SHADER_INC)
if(DM_GFX STREQUAL "vk")
  if(NOT GLSLC_EXE)
    find_program(GLSLC_EXE glslc REQUIRED)
  endif()
  foreach(s ds_copy.vert ds_copy_export.frag ds_copy_bits.frag bc_decode.comp gmem_test.comp gmem_test_noptr.comp gmem_probe.comp upscale_square.comp)
    add_custom_command(OUTPUT ${GEN}/shaders/${s}.inc
      COMMAND ${GLSLC_EXE} --target-env=vulkan1.1 -O -mfmt=c ${ANDROID_DIR}/shaders/${s} -o ${GEN}/shaders/${s}.inc
      DEPENDS ${ANDROID_DIR}/shaders/${s})
    list(APPEND SHADER_INC ${GEN}/shaders/${s}.inc)
  endforeach()
  list(APPEND WIN_C
    ${CMAKE_CURRENT_SOURCE_DIR}/vk_driver_win.c
    ${CMAKE_CURRENT_SOURCE_DIR}/front_windows.c
    ${CMAKE_CURRENT_SOURCE_DIR}/audio_wasapi.c
    ${ANDROID_DIR}/gfx_vk.c)
  set_source_files_properties(${ANDROID_DIR}/gfx_vk.c PROPERTIES COMPILE_OPTIONS "-O2" OBJECT_DEPENDS "${SHADER_INC}")
else()
  list(APPEND WIN_C
    ${CMAKE_CURRENT_SOURCE_DIR}/front_cli_win.c
    ${CMAKE_CURRENT_SOURCE_DIR}/audio_null_win.c
    ${ANDROID_DIR}/gfx_null.c)
endif()

add_library(dmcore_c OBJECT ${HOST_C} ${GFX_C} ${WIN_C} ${SHADER_INC})
add_dependencies(dmcore_c game_profile build_stamp)
target_include_directories(dmcore_c PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/compat
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${DM}/host
  ${DM}/gfx/nvn/include
  ${DM}/gfx/nvn
  ${DM}/gfx/tex
  ${DM}/third_party/vulkan-headers/include
  ${ANDROID_DIR}
  ${GEN}/${GAME}
  ${GEN}
  ${DM}/third_party/libvpx
  ${DM}/third_party/stb_vorbis)
target_compile_options(dmcore_c PRIVATE
  -include dm_windows_x64.h -std=gnu11 -fsigned-char -O1 -g -Wall
  -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable
  -Wno-format -Wno-deprecated-declarations -Wno-gnu-folding-constant
  -Wno-multichar -Wno-four-char-constants -Wno-unknown-pragmas -Wno-missing-braces
  -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast)
target_compile_definitions(dmcore_c PRIVATE DM_X64=1 DM_WINDOWS_X64=1 _WIN32_WINNT=0x0A00)

# C++20 dynarmic JIT bridge
add_library(dmcore_jit OBJECT ${CMAKE_CURRENT_SOURCE_DIR}/x64_jit.cpp)
target_include_directories(dmcore_jit PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${DYNARMIC_DIR}/include)
target_compile_options(dmcore_jit PRIVATE -std=c++20 -O2 -g -Wall -Wextra -Wno-unused-parameter)

# Locate static dynarmic libraries
set(DYN_LIBS
  ${DYNARMIC_DIR}/lib/libdynarmic.a
  ${DYNARMIC_DIR}/lib/libmcl.a
  ${DYNARMIC_DIR}/lib/libfmt.a
  ${DYNARMIC_DIR}/lib/libZydis.a)
if(EXISTS "${DYNARMIC_BUILD_DIR}/externals/zydis/zycore/libZycore.a")
  list(APPEND DYN_LIBS ${DYNARMIC_BUILD_DIR}/externals/zydis/zycore/libZycore.a)
elseif(EXISTS "${DYNARMIC_DIR}/lib/libZycore.a")
  list(APPEND DYN_LIBS ${DYNARMIC_DIR}/lib/libZycore.a)
endif()

add_executable(dmhost_x64 $<TARGET_OBJECTS:dmcore_c> $<TARGET_OBJECTS:dmcore_jit>)
set_target_properties(dmhost_x64 PROPERTIES OUTPUT_NAME dmhost_x64_${GAME})
target_link_libraries(dmhost_x64 PRIVATE vpx ${DYN_LIBS} pthread psapi bcrypt winmm)
if(DM_GFX STREQUAL "vk")
  target_link_libraries(dmhost_x64 PRIVATE user32 gdi32 ole32 avrt)
endif()
target_link_options(dmhost_x64 PRIVATE -static-libgcc -static-libstdc++ -Wl,--stack,8388608)
