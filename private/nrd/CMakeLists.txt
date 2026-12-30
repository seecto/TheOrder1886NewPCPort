cmake_minimum_required(VERSION 3.22)
project(OrderShadowBridge LANGUAGES CXX)
if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "Use MSVC x64")
endif()
set(LAB "" CACHE PATH "Read-only RTX SDK lab")
set(NRD "${LAB}/sdk/RTXDI/External/NRD")
set(GEN "${LAB}/build/RTXDI")
set(MAKE "${LAB}/sdk/RTXDI/External/donut/ShaderMake")
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
add_library(order_sigma SHARED bridge.cpp
  ${NRD}/Source/InstanceImpl.cpp ${NRD}/Source/Reblur.cpp ${NRD}/Source/Reference.cpp
  ${NRD}/Source/Relax.cpp ${NRD}/Source/Sigma.cpp ${NRD}/Source/Timer.cpp
  ${NRD}/Source/Wrapper.cpp ${MAKE}/ShaderMake/ShaderBlob.cpp)
target_compile_features(order_sigma PRIVATE cxx_std_20)
target_compile_options(order_sigma PRIVATE /arch:AVX2 /bigobj)
target_include_directories(order_sigma PRIVATE ${NRD}/Include ${GEN}/NRD_Shaders
  ${GEN}/_deps/mathlib-src ${MAKE})
target_compile_definitions(order_sigma PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
  NRD_STATIC_LIBRARY=1 NRD_EMBEDS_SPIRV_SHADERS=1 NRD_EMBEDS_DXBC_SHADERS=0 NRD_EMBEDS_DXIL_SHADERS=0
  SPIRV_SREG_OFFSET=0 SPIRV_BREG_OFFSET=2 SPIRV_UREG_OFFSET=3 SPIRV_TREG_OFFSET=20)
add_executable(check_sigma check.cpp)
target_link_libraries(check_sigma PRIVATE order_sigma)
