cmake_minimum_required(VERSION 3.22.1)
project(bigscreen C CXX)

set(TP ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
if(NOT EXISTS ${TP}/libusb/libusb/core.c OR NOT EXISTS ${TP}/libuvc/src/stream.c)
    message(FATAL_ERROR "Third-party sources missing: run android/app/src/main/cpp/fetch_deps.sh first")
endif()

# libusb (LGPL-2.1): kept as its own shared library
add_library(usb1.0 SHARED
    ${TP}/libusb/libusb/core.c
    ${TP}/libusb/libusb/descriptor.c
    ${TP}/libusb/libusb/hotplug.c
    ${TP}/libusb/libusb/io.c
    ${TP}/libusb/libusb/sync.c
    ${TP}/libusb/libusb/strerror.c
    ${TP}/libusb/libusb/os/linux_usbfs.c
    ${TP}/libusb/libusb/os/events_posix.c
    ${TP}/libusb/libusb/os/threads_posix.c
    ${TP}/libusb/libusb/os/linux_netlink.c)
target_include_directories(usb1.0
    PRIVATE ${TP}/libusb/android ${TP}/libusb/libusb/os
    PUBLIC ${TP}/libusb/libusb)
target_compile_options(usb1.0 PRIVATE -fvisibility=hidden -pthread -w)
target_link_libraries(usb1.0 log)

# libuvc (BSD), without MJPEG decoding
add_library(uvc STATIC
    ${TP}/libuvc/src/ctrl.c
    ${TP}/libuvc/src/ctrl-gen.c
    ${TP}/libuvc/src/device.c
    ${TP}/libuvc/src/diag.c
    ${TP}/libuvc/src/frame.c
    ${TP}/libuvc/src/init.c
    ${TP}/libuvc/src/misc.c
    ${TP}/libuvc/src/stream.c)
target_include_directories(uvc PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/gen ${TP}/libuvc/include)
target_compile_options(uvc PRIVATE -w)
target_link_libraries(uvc PUBLIC usb1.0 log)

add_library(native_app_glue STATIC ${ANDROID_NDK}/sources/android/native_app_glue/android_native_app_glue.c)
target_include_directories(native_app_glue PUBLIC ${ANDROID_NDK}/sources/android/native_app_glue)

# libjpeg-turbo, prebuilt by build_jpeg.sh
if(NOT EXISTS ${TP}/ljt-install/lib/libturbojpeg.a)
    message(FATAL_ERROR "libjpeg-turbo missing: run android/app/src/main/cpp/build_jpeg.sh first")
endif()
add_library(turbojpeg STATIC IMPORTED)
set_target_properties(turbojpeg PROPERTIES
    IMPORTED_LOCATION ${TP}/ljt-install/lib/libturbojpeg.a
    INTERFACE_INCLUDE_DIRECTORIES ${TP}/ljt-install/include)

find_package(OpenXR REQUIRED CONFIG)

add_library(bigscreen SHARED main.cpp uvc_source.cpp)
set_target_properties(bigscreen PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
target_link_libraries(bigscreen native_app_glue uvc turbojpeg OpenXR::openxr_loader EGL GLESv3 android log dl)
target_link_options(bigscreen PRIVATE -u ANativeActivity_onCreate)
