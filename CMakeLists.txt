cmake_minimum_required(VERSION 3.20)
project(crossyloader C CXX ASM OBJC OBJCXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(IS_64BIT TRUE)
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-delete-null-pointer-checks -Wno-deprecated-declarations")
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(DEPS ${CMAKE_SOURCE_DIR}/deps)
set(CMAKE_OSX_DEPLOYMENT_TARGET 15.0)

add_subdirectory(${DEPS}/osx-elf-header osx-elf-header)
add_subdirectory(${DEPS}/epoll-shim epoll-shim)
add_subdirectory(${DEPS}/logger logger)
add_subdirectory(${DEPS}/mcpelauncher-linker linker)
target_link_libraries(linker PUBLIC osx-elf-header)
add_subdirectory(${DEPS}/libc-shim libc-shim)
target_link_libraries(libc-shim PRIVATE osx-elf-header)
set(JNIVM_ENABLE_DEBUG ON CACHE BOOL "" FORCE)
add_subdirectory(${DEPS}/libjnivm libjnivm)
add_subdirectory(${DEPS}/minecraft-imported-symbols imported-symbols)

find_package(SDL3 REQUIRED CONFIG)

add_executable(crossyloader
    loader/main.cpp
    loader/android_libs.cpp
    loader/egl_gles.cpp
    loader/window.mm
    loader/jni_unity.cpp
    loader/jni_android.cpp
    loader/jni_runtime.cpp
    loader/audio.cpp
    loader/libc_extra.cpp
    loader/zip.cpp
    loader/crash.cpp
    loader/il2cpp_patches.cpp
    loader/remote_config.cpp
)
target_include_directories(crossyloader PRIVATE loader)
target_link_libraries(crossyloader PRIVATE linker libc-shim logger baron jnivm minecraft-imported-symbols SDL3::SDL3 z curl
    "-framework Cocoa" "-framework Security" "-framework CoreFoundation" "-framework QuartzCore" "-framework Metal")
target_compile_definitions(crossyloader PRIVATE GAME_ROOT="${CMAKE_SOURCE_DIR}/game")
