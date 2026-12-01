cmake_minimum_required(VERSION 3.22.1)
project(uac2_driver LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(UAC2_BUILD_TESTS "Build host-side C++ unit tests for uac2_core" OFF)

# Pure C++17 UAC2 core: descriptor parser, lock-free SPSC ring buffer, PCM codecs, feedback pacer, WAV writer
# (no libusb / JNI dependency; 100% host-testable via ctest)
add_library(uac2_core STATIC
    uac2_descriptors.cpp
    uac2_descriptors.h
    spsc_ring_buffer.h
    pcm_decoder.cpp
    pcm_decoder.h
    pcm_encoder.cpp
    pcm_encoder.h
    uac2_feedback_pacer.cpp
    uac2_feedback_pacer.h
    wav_writer.cpp
    wav_writer.h
    asrc_resampler.cpp
    asrc_resampler.h
    uac2_mixer.cpp
    uac2_mixer.h
)

target_include_directories(uac2_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_compile_options(uac2_core PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -fvisibility=hidden
    -fvisibility-inlines-hidden
)

if(ANDROID)
    # Vendored libusb v1.0.30 (LGPL-2.1) built as a SHARED library (libusb1.0.so)
    # to satisfy LGPL-2.1 §6(b) dynamic-relinking compliance for downstream apps.
    set(LIBUSB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libusb")

    add_library(usb1.0 SHARED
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

    target_include_directories(usb1.0 PRIVATE
        ${LIBUSB_DIR}/android
        ${LIBUSB_DIR}/libusb/os
    )
    target_include_directories(usb1.0 SYSTEM PUBLIC
        ${LIBUSB_DIR}/libusb
    )

    # Modern Android Bionic (API 21+, minSdk=26) provides eventfd, timerfd, and
    # CLOCK_MONOTONIC condvars; enable them without modifying upstream android/config.h.
    target_compile_definitions(usb1.0 PRIVATE
        HAVE_EVENTFD=1
        HAVE_TIMERFD=1
        HAVE_PTHREAD_CONDATTR_SETCLOCK=1
    )

    target_compile_options(usb1.0 PRIVATE
        -fvisibility=hidden
        -pthread
    )

    # Ensure 16 KB ELF page alignment for Android 15+ devices
    target_link_options(usb1.0 PRIVATE
        "-Wl,-z,max-page-size=16384"
    )

    find_library(ANDROID_LOG_LIB log REQUIRED)
    find_library(ANDROID_AAUDIO_LIB aaudio REQUIRED)
    target_link_libraries(usb1.0 PUBLIC ${ANDROID_LOG_LIB})

    add_library(uac2_driver SHARED
        usb_context.cpp
        usb_context.h
        uac2_probe.cpp
        uac2_probe.h
        aaudio_monitor.cpp
        aaudio_monitor.h
        uac2_capture.cpp
        uac2_capture.h
        jni_bridge.cpp
    )

    target_compile_options(uac2_driver PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -fvisibility=hidden
        -fvisibility-inlines-hidden
    )

    # Force C++ driver mode even if Windows CMake shortens clang++.exe to 8.3 CLANG_~1.EXE
    # (when Android SDK path contains spaces), hide static archive symbols (uac2_core, c++_static),
    # and enforce 16 KB ELF page alignment.
    target_link_options(uac2_driver PRIVATE
        "--driver-mode=g++"
        "-Wl,--exclude-libs,ALL"
        "-Wl,-z,max-page-size=16384"
    )

    target_link_libraries(uac2_driver PRIVATE
        uac2_core
        usb1.0
        ${ANDROID_AAUDIO_LIB}
        ${ANDROID_LOG_LIB}
    )
endif()

if(UAC2_BUILD_TESTS)
    enable_testing()
    find_package(Threads REQUIRED)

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

    add_executable(test_uac2_audio_pipeline
        tests/test_uac2_audio_pipeline.cpp
    )
    target_compile_options(test_uac2_audio_pipeline PRIVATE
        -Wall
        -Wextra
        -Wpedantic
    )
    target_link_libraries(test_uac2_audio_pipeline PRIVATE uac2_core Threads::Threads)
    add_test(NAME uac2_audio_pipeline_tests COMMAND test_uac2_audio_pipeline)

    add_executable(test_uac2_asrc_mixer
        tests/test_uac2_asrc_mixer.cpp
    )
    target_compile_options(test_uac2_asrc_mixer PRIVATE
        -Wall
        -Wextra
        -Wpedantic
    )
    target_link_libraries(test_uac2_asrc_mixer PRIVATE uac2_core)
    add_test(NAME uac2_asrc_mixer_tests COMMAND test_uac2_asrc_mixer)
endif()
