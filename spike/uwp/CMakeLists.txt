cmake_minimum_required(VERSION 3.21)
project(OpenRAXboxSpike CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")

set(ANGLE_INCLUDE "" CACHE PATH "ANGLE include directory (contains EGL/ and GLES3/)")
set(ANGLE_LIB "" CACHE PATH "ANGLE import library directory (UAP x64)")

add_executable(spike WIN32 src/App.cpp)
target_compile_definitions(spike PRIVATE WINAPI_FAMILY=WINAPI_FAMILY_APP _WIN32_WINNT=0x0A00 UNICODE _UNICODE)
target_compile_options(spike PRIVATE /EHsc /await /permissive-)
target_include_directories(spike PRIVATE "${ANGLE_INCLUDE}")
target_link_directories(spike PRIVATE "${ANGLE_LIB}")
target_link_options(spike PRIVATE /APPCONTAINER /SUBSYSTEM:WINDOWS)
target_link_libraries(spike PRIVATE WindowsApp libEGL libGLESv2)

# SDL2 ABI shim: replaces the desktop SDL2.dll that OpenRA's NuGet package ships.
add_library(SDL2 SHARED shim/sdl2_shim.cpp)
target_compile_definitions(SDL2 PRIVATE WINAPI_FAMILY=WINAPI_FAMILY_APP _WIN32_WINNT=0x0A00 UNICODE _UNICODE)
target_compile_options(SDL2 PRIVATE /EHsc /permissive- /std:c++17)
target_include_directories(SDL2 PRIVATE "${ANGLE_INCLUDE}")
target_link_directories(SDL2 PRIVATE "${ANGLE_LIB}")
target_link_options(SDL2 PRIVATE /APPCONTAINER)
target_link_libraries(SDL2 PRIVATE WindowsApp libEGL libGLESv2)
