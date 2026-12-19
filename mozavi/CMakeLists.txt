cmake_minimum_required(VERSION 3.21)
project(MozaVI CXX C)

# Built from this repository alone: MinHook 1.3.3 and ViceHook's SDK headers are in third_party/ (see its README),
# and ViceHook's import library is made from third_party/vicehook-sdk/ViceHook.def with MSVC's lib.exe.
# Windows x64, MSVC only (the game and ViceHook are x64).
if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "MozaVI builds with MSVC for x64 only (cmake -A x64 with Visual Studio 2022)")
endif()

set(MINHOOK_DIR "${CMAKE_CURRENT_LIST_DIR}/third_party/minhook" CACHE PATH "MinHook 1.3.3 source")
set(VICEHOOK_SDK "${CMAKE_CURRENT_LIST_DIR}/third_party/vicehook-sdk" CACHE PATH "ViceHook SDK headers and .def")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(mozavi_minhook STATIC
  ${MINHOOK_DIR}/src/buffer.c ${MINHOOK_DIR}/src/hook.c ${MINHOOK_DIR}/src/trampoline.c ${MINHOOK_DIR}/src/hde/hde64.c)
target_include_directories(mozavi_minhook PUBLIC ${MINHOOK_DIR}/include)

# ViceHook.lib (import library only) from the export list.
set(VICEHOOK_LIB "${CMAKE_CURRENT_BINARY_DIR}/ViceHook.lib")
add_custom_command(OUTPUT ${VICEHOOK_LIB}
  COMMAND ${CMAKE_AR} /nologo /machine:x64 /def:${VICEHOOK_SDK}/ViceHook.def /out:${VICEHOOK_LIB}
  DEPENDS ${VICEHOOK_SDK}/ViceHook.def
  COMMENT "ViceHook.lib from ViceHook.def")
add_custom_target(vicehook_implib DEPENDS ${VICEHOOK_LIB})

add_library(MozaVI SHARED MozaVI.cpp hud.cpp hud_paint.cpp)
add_dependencies(MozaVI vicehook_implib)
target_include_directories(MozaVI PRIVATE ${VICEHOOK_SDK})
target_link_libraries(MozaVI PRIVATE mozavi_minhook ${VICEHOOK_LIB} ws2_32 d2d1 dwrite)
target_compile_options(MozaVI PRIVATE /W4 /EHa)
set_target_properties(MozaVI PROPERTIES SUFFIX ".asi")

# mozavi/dist: what the app's installer ships (MozaVI.asi and the starting MozaVI.ini).
add_custom_command(TARGET MozaVI POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_LIST_DIR}/dist
  COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:MozaVI> ${CMAKE_CURRENT_LIST_DIR}/dist/MozaVI.asi
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_LIST_DIR}/MozaVI.default.ini
          ${CMAKE_CURRENT_LIST_DIR}/dist/MozaVI.default.ini)

# Development tool: renders the HUD to a PNG (not installed, not loaded by the game).
add_executable(hud_preview EXCLUDE_FROM_ALL hud_preview.cpp hud_paint.cpp)
target_link_libraries(hud_preview PRIVATE d2d1 dwrite windowscodecs ole32)
target_compile_options(hud_preview PRIVATE /W4)
