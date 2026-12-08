cmake_minimum_required(VERSION 3.22.1)
project("x32uac2")
include(FetchContent)
FetchContent_Declare(libusb GIT_REPOSITORY https://github.com/libusb/libusb.git GIT_TAG v1.0.27)
FetchContent_MakeAvailable(libusb)
add_library(usb-1.0 STATIC
    ${libusb_SOURCE_DIR}/libusb/core.c
    ${libusb_SOURCE_DIR}/libusb/descriptor.c
    ${libusb_SOURCE_DIR}/libusb/hotplug.c
    ${libusb_SOURCE_DIR}/libusb/io.c
    ${libusb_SOURCE_DIR}/libusb/strerror.c
    ${libusb_SOURCE_DIR}/libusb/sync.c
    ${libusb_SOURCE_DIR}/libusb/os/linux_usbfs.c
    ${libusb_SOURCE_DIR}/libusb/os/events_posix.c
    ${libusb_SOURCE_DIR}/libusb/os/threads_posix.c
    ${libusb_SOURCE_DIR}/libusb/os/linux_netlink.c
)
target_include_directories(usb-1.0 PUBLIC ${libusb_SOURCE_DIR}/libusb PRIVATE ${libusb_SOURCE_DIR}/android ${libusb_SOURCE_DIR}/libusb/os)
target_compile_options(usb-1.0 PRIVATE -fvisibility=hidden)
target_link_libraries(usb-1.0 PRIVATE android log)
add_library(x32uac2 SHARED x32_uac2.cpp)
target_link_libraries(x32uac2 PRIVATE usb-1.0 aaudio log)
