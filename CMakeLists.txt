cmake_minimum_required(VERSION 3.25)

# Static CRT everywhere: the ASIO DLL is loaded into arbitrary DAWs and must
# not depend on a particular VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(VCPKG_TARGET_TRIPLET "x64-windows-static" CACHE STRING "")

project(pod_hd500x_open LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "Build x64 only (ASIO driver must be 64-bit).")
endif()

add_compile_options(/W4 /permissive- /utf-8)
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)

# libusb from vcpkg (static). The port ships no CMake config, so import the
# release and debug libraries explicitly to keep the CRT variants matched.
find_path(LIBUSB_INCLUDE_DIR libusb.h PATH_SUFFIXES libusb-1.0 REQUIRED)
find_library(LIBUSB_LIBRARY_RELEASE NAMES libusb-1.0 usb-1.0
  PATHS "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/lib" NO_DEFAULT_PATH REQUIRED)
find_library(LIBUSB_LIBRARY_DEBUG NAMES libusb-1.0 usb-1.0
  PATHS "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/debug/lib" NO_DEFAULT_PATH REQUIRED)
add_library(libusb::libusb STATIC IMPORTED)
set_target_properties(libusb::libusb PROPERTIES
  IMPORTED_CONFIGURATIONS "RELEASE;DEBUG"
  IMPORTED_LOCATION_RELEASE "${LIBUSB_LIBRARY_RELEASE}"
  IMPORTED_LOCATION_DEBUG "${LIBUSB_LIBRARY_DEBUG}"
  MAP_IMPORTED_CONFIG_RELWITHDEBINFO RELEASE
  MAP_IMPORTED_CONFIG_MINSIZEREL RELEASE
  INTERFACE_INCLUDE_DIRECTORIES "${LIBUSB_INCLUDE_DIR}")

# USB streaming engine, shared by pod-host and (later) the ASIO driver.
add_library(pod_usb STATIC
  engine/src/pod_device.cpp
  engine/src/usb_engine.cpp
  engine/src/libusb_engine.cpp
  engine/src/usbk_engine.cpp)
target_include_directories(pod_usb PUBLIC engine/include)
target_link_libraries(pod_usb PUBLIC libusb::libusb avrt)

# Control channel: framing, reassembly and hub JSON (pure C++, no Windows).
add_library(pod_ctl_core STATIC
  ctl/src/control_framing.cpp
  ctl/src/hub_protocol.cpp)
target_include_directories(pod_ctl_core PUBLIC ctl/include)

# ControlHub: owner of the control interface, named-pipe relay (Windows).
add_library(pod_ctl STATIC
  ctl/src/control_hub.cpp
  ctl/src/pipe_server.cpp)
target_include_directories(pod_ctl PRIVATE engine/src)
target_link_libraries(pod_ctl PUBLIC pod_ctl_core PRIVATE advapi32)

add_executable(pod-hub hub/pod_hub.cpp)
target_link_libraries(pod-hub PRIVATE pod_ctl)

enable_testing()
add_executable(control-framing-test tests/control_framing_test.cpp)
target_link_libraries(control-framing-test PRIVATE pod_ctl_core)
add_test(NAME control_framing COMMAND control-framing-test)

# Step 1: console full-duplex host.
add_executable(pod-host host/pod_host.cpp)
target_link_libraries(pod-host PRIVATE pod_usb)

# Step 0 smoke test: libusb links statically and sees the POD.
add_executable(usb-smoke tools/usb_smoke.cpp)
target_link_libraries(usb-smoke PRIVATE libusb::libusb)

# Step 2: ASIO driver (in-process COM server). Needs the Steinberg ASIO SDK
# in ASIOSDK/ (not committed; GPLv3 licensing option).
set(ASIOSDK_DIR "${CMAKE_SOURCE_DIR}/ASIOSDK" CACHE PATH "Steinberg ASIO SDK root")
if(EXISTS "${ASIOSDK_DIR}/common/asio.h")
  add_library(pod_hd500x_asio SHARED
    asio/dll_main.cpp
    asio/pod_asio.cpp
    asio/pod_asio.def)
  target_include_directories(pod_hd500x_asio PRIVATE "${ASIOSDK_DIR}/common" asio)
  target_link_libraries(pod_hd500x_asio PRIVATE pod_usb winmm ole32 advapi32 shell32 user32)

  add_executable(asio-test tools/asio_test.cpp)
  target_include_directories(asio-test PRIVATE "${ASIOSDK_DIR}/common")
  target_link_libraries(asio-test PRIVATE ole32)
  add_dependencies(asio-test pod_hd500x_asio)
else()
  message(WARNING "ASIO SDK not found in ${ASIOSDK_DIR}; skipping the ASIO driver")
endif()
