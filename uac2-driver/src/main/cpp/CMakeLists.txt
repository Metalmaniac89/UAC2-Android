cmake_minimum_required(VERSION 3.22.1)
project(uac2_driver LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(UAC2_BUILD_TESTS "Build host-side C++ unit tests for uac2_core" OFF)

# Pure C++17 UAC2 descriptor parser & JSON serializer (no libusb / JNI dependency)
add_library(uac2_core STATIC
    uac2_descriptors.cpp
    uac2_descriptors.h
)

target_include_directories(uac2_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_compile_options(uac2_core PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)

if(ANDROID)
    # Vendored libusb v1.0.30 (LGPL-2.1) built statically for Android NDK
    set(LIBUSB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libusb")

    add_library(libusb_static STATIC
        ${LIBUSB_DIR}/libusb/core.c
        ${LIBUSB_DIR}/libusb/descriptor.c
        ${LIBUSB_DIR}/libusb/hotplug.c
        ${LIBUSB_DIR}/libusb/io.c
        ${LIBUSB_DIR}/libusb/sync.c
        ${LIBUSB_DIR}/libusb/strerror.c
        ${LIBUSB_DIR}/libusb/os/linux_usbfs.c
        ${LIBUSB_DIR}/libusb/os/events_posix.c
        ${LIBUSB_DIR}/libusb/os/threads_posix.c
        ${LIBUSB_DIR}/libusb/os/linux_netlink.c
    )

    target_include_directories(libusb_static
        PRIVATE
            ${LIBUSB_DIR}/android
            ${LIBUSB_DIR}/libusb/os
        SYSTEM PUBLIC
            ${LIBUSB_DIR}/libusb
    )

    target_compile_options(libusb_static PRIVATE
        -fvisibility=hidden
        -pthread
    )

    find_library(ANDROID_LOG_LIB log REQUIRED)
    target_link_libraries(libusb_static PUBLIC ${ANDROID_LOG_LIB})

    add_library(uac2_driver SHARED
        usb_context.cpp
        usb_context.h
        uac2_probe.cpp
        uac2_probe.h
        jni_bridge.cpp
    )

    target_compile_options(uac2_driver PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -fvisibility=hidden
    )

    # Ensure 16 KB ELF page alignment for Android 15+ devices
    target_link_options(uac2_driver PRIVATE
        "-Wl,-z,max-page-size=16384"
    )

    target_link_libraries(uac2_driver PRIVATE
        uac2_core
        libusb_static
        ${ANDROID_LOG_LIB}
    )
endif()

if(UAC2_BUILD_TESTS)
    enable_testing()
    add_executable(test_uac2_descriptors
        tests/test_uac2_descriptors.cpp
    )
    target_compile_options(test_uac2_descriptors PRIVATE
        -Wall
        -Wextra
        -Wpedantic
    )
    target_link_libraries(test_uac2_descriptors PRIVATE uac2_core)
    add_test(NAME uac2_descriptor_tests COMMAND test_uac2_descriptors)
endif()
