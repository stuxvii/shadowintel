cmake_minimum_required(VERSION 3.23)
project(shadowintel VERSION 0.2.0 LANGUAGES CXX)

# Use the static MSVC CRT; MinGW targets get static compiler runtimes below.
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

option(SHADOWINTEL_BUILD_TESTS "Build portable core tests" ON)

add_executable(shadowintel
    src/main.cpp
    src/config.cpp
    src/recorder.cpp
    src/video_backend.cpp
    src/packet_ring.cpp
    src/audio_capture.cpp
)
target_include_directories(shadowintel PRIVATE include)
target_compile_features(shadowintel PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(shadowintel PRIVATE /W4 /permissive- /EHsc)
elseif(MINGW OR CMAKE_CXX_COMPILER MATCHES "mingw")
    target_compile_options(shadowintel PRIVATE -Wall -Wextra -Wpedantic)
    target_link_options(shadowintel PRIVATE -static -static-libgcc -static-libstdc++)
else()
    target_compile_options(shadowintel PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(WIN32 OR MINGW OR CMAKE_CXX_COMPILER MATCHES "mingw")
    target_link_libraries(shadowintel PRIVATE d3d11 dxgi mfplat mfreadwrite mfuuid ole32 oleaut32 avrt user32)
    target_compile_definitions(shadowintel PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()

if(SHADOWINTEL_BUILD_TESTS)
    enable_testing()
    add_executable(shadowintel_core_tests
        tests/core_tests.cpp
        src/config.cpp
        src/packet_ring.cpp
        src/audio_capture.cpp
    )
    target_include_directories(shadowintel_core_tests PRIVATE include)
    target_compile_features(shadowintel_core_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(shadowintel_core_tests PRIVATE /W4 /permissive- /EHsc)
    endif()
    if(WIN32 OR MINGW OR CMAKE_CXX_COMPILER MATCHES "mingw")
        target_link_libraries(shadowintel_core_tests PRIVATE ole32 avrt)
        target_compile_definitions(shadowintel_core_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    endif()
    add_test(NAME shadowintel_core_tests COMMAND shadowintel_core_tests)
endif()
