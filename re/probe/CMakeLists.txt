cmake_minimum_required(VERSION 3.21)
project(MozaProbe CXX C)

# MinHook and ViceHook's SDK from mozavi/third_party; ViceHook.lib made from its .def (as MozaVI's build).
set(MINHOOK_DIR "${CMAKE_CURRENT_LIST_DIR}/../../mozavi/third_party/minhook" CACHE PATH "MinHook 1.3.3 source")
set(VICEHOOK_SDK "${CMAKE_CURRENT_LIST_DIR}/../../mozavi/third_party/vicehook-sdk" CACHE PATH "ViceHook SDK headers")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(probe_minhook STATIC
  ${MINHOOK_DIR}/src/buffer.c ${MINHOOK_DIR}/src/hook.c ${MINHOOK_DIR}/src/trampoline.c ${MINHOOK_DIR}/src/hde/hde64.c)
target_include_directories(probe_minhook PUBLIC ${MINHOOK_DIR}/include)

set(VICEHOOK_LIB "${CMAKE_CURRENT_BINARY_DIR}/ViceHook.lib")
add_custom_command(OUTPUT ${VICEHOOK_LIB}
  COMMAND ${CMAKE_AR} /nologo /machine:x64 /def:${VICEHOOK_SDK}/ViceHook.def /out:${VICEHOOK_LIB}
  DEPENDS ${VICEHOOK_SDK}/ViceHook.def)
add_custom_target(vicehook_implib DEPENDS ${VICEHOOK_LIB})
add_library(MozaProbe SHARED MozaProbe.cpp)
add_dependencies(MozaProbe vicehook_implib)
target_include_directories(MozaProbe PRIVATE ${VICEHOOK_SDK})
target_link_libraries(MozaProbe PRIVATE probe_minhook ${VICEHOOK_LIB})
target_compile_options(MozaProbe PRIVATE /W4 /EHa)
set_target_properties(MozaProbe PROPERTIES SUFFIX ".asi")
