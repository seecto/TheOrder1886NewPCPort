cmake_minimum_required(VERSION 3.24)
project(order1886_dlss LANGUAGES CXX)
if(NOT WIN32 OR NOT MSVC)
    message(FATAL_ERROR "Build this optional DLL separately with x64 MSVC; the host may use MinGW")
endif()
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(ORDER_DLSS_SDK "" CACHE PATH "Official NVIDIA DLSS SDK 310.9.16 root (outside tracked sources)")
find_path(ORDER_VULKAN_INCLUDE vulkan/vulkan.h REQUIRED)
include(CTest)
add_executable(order_dlss_contract_tests tests/contracts.cpp)
target_include_directories(order_dlss_contract_tests PRIVATE "${ORDER_VULKAN_INCLUDE}" .)
target_compile_definitions(order_dlss_contract_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
add_test(NAME order_dlss_contracts COMMAND order_dlss_contract_tests)
if(NOT EXISTS "${ORDER_DLSS_SDK}/include/nvsdk_ngx_vk.h")
    message(FATAL_ERROR "ORDER_DLSS_SDK must name the separately downloaded official SDK 310.9.16")
endif()
add_library(order1886_dlss SHARED order1886_dlss.cpp order1886_nr.cpp order1886_fg.cpp order1886_warp.cpp
    nr_compat.cpp int8.cpp mfg.cpp gpu_query.cpp)
target_include_directories(order1886_dlss PRIVATE "${ORDER_VULKAN_INCLUDE}" "${ORDER_DLSS_SDK}/include")
target_compile_definitions(order1886_dlss PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(order1886_dlss PRIVATE
    "${ORDER_DLSS_SDK}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib" Version Shlwapi Advapi32 Bcrypt)
target_compile_options(order1886_dlss PRIVATE /W4 /EHsc)
# The caller of the openNR library (nvngx_helper.h); its name is part of the contract.
add_library(order1886_nvngx SHARED order1886_nvngx.cpp)
target_include_directories(order1886_nvngx PRIVATE "${ORDER_VULKAN_INCLUDE}" "${ORDER_DLSS_SDK}/include")
target_compile_definitions(order1886_nvngx PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(order1886_nvngx PRIVATE /W4 /EHsc)
add_dependencies(order1886_dlss order1886_nvngx)
# Which sources the two DLLs were built from, written on every build: a release candidate refuses
# DLLs whose record does not match them (packaging/order1886_candidate.py).
add_custom_target(order_dlss_receipt ALL
    COMMAND "${CMAKE_COMMAND}" "-DPLUGIN=$<TARGET_FILE:order1886_dlss>" "-DHELPER=$<TARGET_FILE:order1886_nvngx>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/receipt.cmake"
    VERBATIM)
add_dependencies(order_dlss_receipt order1886_dlss order1886_nvngx)
add_executable(order_dlss_abi_tests tests/abi.cpp)
target_include_directories(order_dlss_abi_tests PRIVATE "${ORDER_VULKAN_INCLUDE}")
target_compile_definitions(order_dlss_abi_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
add_test(NAME order_dlss_abi COMMAND order_dlss_abi_tests "$<TARGET_FILE:order1886_dlss>")
add_executable(order_dlss_lifecycle_tests tests/lifecycle.cpp order1886_dlss.cpp order1886_nr.cpp
    nr_compat.cpp int8.cpp mfg.cpp gpu_query.cpp)
target_link_libraries(order_dlss_lifecycle_tests PRIVATE Bcrypt)
target_include_directories(order_dlss_lifecycle_tests PRIVATE "${ORDER_VULKAN_INCLUDE}" "${ORDER_DLSS_SDK}/include")
target_compile_definitions(order_dlss_lifecycle_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
# The test supplies NGX and Vulkan entry points; it never links the NVIDIA runtime/library.
add_test(NAME order_dlss_lifecycle COMMAND order_dlss_lifecycle_tests)
# Simulated cards against the real helper and two fake libraries of our own (tests/fake_*.cpp).
add_library(order_fake_nr SHARED tests/fake_nr.cpp)
target_include_directories(order_fake_nr PRIVATE "${ORDER_VULKAN_INCLUDE}" "${ORDER_DLSS_SDK}/include")
set_target_properties(order_fake_nr PROPERTIES OUTPUT_NAME nvngx_dlssnr
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake-nr"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake-nr")
add_library(order_fake_int8 SHARED tests/fake_int8.cpp)
set_target_properties(order_fake_int8 PROPERTIES OUTPUT_NAME dlssg_sm86
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake-int8"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake-int8")
add_executable(order_dlss_multihardware_tests tests/multihardware.cpp order1886_dlss.cpp order1886_nr.cpp
    nr_compat.cpp int8.cpp mfg.cpp gpu_query.cpp)
target_link_libraries(order_dlss_multihardware_tests PRIVATE Bcrypt)
target_include_directories(order_dlss_multihardware_tests PRIVATE "${ORDER_VULKAN_INCLUDE}" "${ORDER_DLSS_SDK}/include" .)
target_compile_definitions(order_dlss_multihardware_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
add_dependencies(order_dlss_multihardware_tests order1886_nvngx order_fake_nr order_fake_int8)
add_test(NAME order_dlss_multihardware COMMAND order_dlss_multihardware_tests
    "$<TARGET_FILE_DIR:order_fake_nr>" "$<TARGET_FILE_DIR:order_fake_int8>")
add_executable(order_dlss_gpu_smoke EXCLUDE_FROM_ALL tests/gpu_smoke.cpp)
add_dependencies(order_dlss_gpu_smoke order1886_dlss)
target_include_directories(order_dlss_gpu_smoke PRIVATE "${ORDER_VULKAN_INCLUDE}" "../shim")
target_compile_definitions(order_dlss_gpu_smoke PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN VK_NO_PROTOTYPES)
target_link_libraries(order_dlss_gpu_smoke PRIVATE Bcrypt Version)
# Deliberately absent from CTest/default builds: requires --run-gpu and an explicit plugin path.
add_executable(order_nr_probe EXCLUDE_FROM_ALL tests/nr_probe.cpp)
add_dependencies(order_nr_probe order1886_dlss)
target_include_directories(order_nr_probe PRIVATE "${ORDER_VULKAN_INCLUDE}")
target_compile_definitions(order_nr_probe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN VK_NO_PROTOTYPES)
# Also opt-in: order_nr_probe --run-gpu <plugin> <width> <height>, with ORDER1886_NR_DIR set.
add_executable(order_fg_probe EXCLUDE_FROM_ALL tests/fg_probe.cpp)
add_dependencies(order_fg_probe order1886_dlss)
target_include_directories(order_fg_probe PRIVATE "${ORDER_VULKAN_INCLUDE}")
target_compile_definitions(order_fg_probe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN VK_NO_PROTOTYPES)
# Also opt-in: order_fg_probe --run-gpu <plugin> <width> <height> [<dir for the images>].
add_executable(order_warp_probe EXCLUDE_FROM_ALL tests/warp_probe.cpp)
add_dependencies(order_warp_probe order1886_dlss)
target_include_directories(order_warp_probe PRIVATE "${ORDER_VULKAN_INCLUDE}")
target_compile_definitions(order_warp_probe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN VK_NO_PROTOTYPES)
# Also opt-in: order_warp_probe --run-gpu <plugin> [<width> <height>], with ORDER1886_NR_DIR set.
