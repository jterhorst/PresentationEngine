# PresentationEngine
# SPDX-License-Identifier: MPL-2.0
cmake_minimum_required(VERSION 3.25)
project(PresentationEngine LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(APPLE)
  enable_language(OBJCXX)
  set(CMAKE_OSX_DEPLOYMENT_TARGET 27.0 CACHE STRING "")
endif()

option(ENGINE_BUILD_METAL "Build the Metal backend, text/media seams and engined" ${APPLE})
option(ENGINE_BUILD_TESTS "Build engine_tests" ON)

add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
find_package(Threads REQUIRED)

find_package(Protobuf CONFIG QUIET)
if(NOT Protobuf_FOUND)
  find_package(Protobuf REQUIRED)
endif()

# ---- Protocol: generate C++ from proto/ at build time ----------------------
file(GLOB ENGINE_PROTOS CONFIGURE_DEPENDS
  ${CMAKE_SOURCE_DIR}/proto/engine/v1/*.proto
  ${CMAKE_SOURCE_DIR}/proto/library/v1/*.proto
  ${CMAKE_SOURCE_DIR}/proto/importer/v1/*.proto
  ${CMAKE_SOURCE_DIR}/tests/scenes/reference_scene.proto)
add_library(engine_proto STATIC)
target_link_libraries(engine_proto PUBLIC protobuf::libprotobuf)
target_include_directories(engine_proto PUBLIC ${CMAKE_BINARY_DIR}/proto_gen)
protobuf_generate(TARGET engine_proto LANGUAGE cpp PROTOS ${ENGINE_PROTOS}
  IMPORT_DIRS ${CMAKE_SOURCE_DIR}/proto ${CMAKE_SOURCE_DIR}/tests/scenes
  PROTOC_OUT_DIR ${CMAKE_BINARY_DIR}/proto_gen)
target_compile_options(engine_proto PRIVATE -w)

# ---- engine_core: portable C++, no Apple headers ---------------------------
add_library(engine_core STATIC
  src/core/clock.cpp
  src/core/projection.cpp
  src/core/document_index.cpp
  src/core/live_state.cpp
  src/core/resolve.cpp
  src/core/frames_in_flight.cpp
  src/core/reference_scene.cpp
  src/core/bindings.cpp
  src/text/rtf.cpp
  src/text/hand_drawn.cpp)
target_include_directories(engine_core PUBLIC ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(engine_core PUBLIC engine_proto)

# Allocation and lock-wait counters. Linked into executables (it replaces
# global operator new), never into libraries other programs might load.
add_library(engine_alloc_tracking OBJECT src/core/alloc_tracking.cpp)
target_include_directories(engine_alloc_tracking PUBLIC ${CMAKE_SOURCE_DIR}/src)

# ---- engine_rhi: the GPU seam (interface only) ------------------------------
add_library(engine_rhi INTERFACE)
target_include_directories(engine_rhi INTERFACE ${CMAKE_SOURCE_DIR}/src)

# ---- engine_render: render list -> RHI calls (portable) ---------------------
add_library(engine_render STATIC src/render/compositor.cpp src/render/resources.cpp)
target_link_libraries(engine_render PUBLIC engine_core engine_rhi)

if(ENGINE_BUILD_METAL)
  include(cmake/MetalCpp.cmake)
  include(cmake/SlangShaders.cmake)

  engine_slang_to_msl(ENGINE_CORE_SHADERS
    shaders/core/composite.slang vs_quad
    shaders/core/composite.slang fs_composite
    shaders/core/convert.slang cs_to_bgra8
    shaders/core/convert.slang cs_to_uyvy
    shaders/core/convert.slang cs_to_v210
    shaders/core/convert.slang cs_to_bgra8_keyed
    shaders/core/convert.slang cs_scale_to_bgra8)

  # Platform seams for text layout (Core Text) and still-image decode (ImageIO).
  add_library(engine_text_apple STATIC src/text/coretext_layout.cpp src/media/image_decode_apple.cpp)
  target_link_libraries(engine_text_apple PUBLIC engine_core
    "-framework CoreText" "-framework CoreGraphics" "-framework CoreFoundation" "-framework ImageIO")

  add_library(rhi_metal STATIC src/rhi_metal/metal_device.cpp src/rhi_metal/metal_cpp_impl.cpp ${ENGINE_CORE_SHADERS})
  target_link_libraries(rhi_metal PUBLIC engine_rhi engine_core metal_cpp
    "-framework Metal" "-framework QuartzCore" "-framework Foundation")

  add_executable(engined src/engined/main.cpp src/engined/scene_runner.cpp src/engined/png_writer.cpp
    src/engined/preview_window.mm src/engined/serve.mm src/engined/engine.cpp src/engined/output.cpp
    src/engined/screen_output.mm src/engined/monitor_window.mm src/engined/module_output.cpp
    src/engined/module_host.cpp src/engined/socket_server.cpp src/engined/sessions.cpp src/engined/stage.cpp
    $<TARGET_OBJECTS:engine_alloc_tracking>)
  target_link_libraries(engined PRIVATE engine_render rhi_metal engine_text_apple
    "-framework AppKit" "-framework IOSurface")
  target_include_directories(engined PRIVATE ${CMAKE_SOURCE_DIR}/include)
  set_source_files_properties(src/engined/preview_window.mm src/engined/serve.mm src/engined/screen_output.mm
    src/engined/monitor_window.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
  add_dependencies(engined decklink decklink_fake)
endif()

if(ENGINE_BUILD_TESTS)
  find_package(GTest REQUIRED)
  enable_testing()
  add_executable(engine_tests
    tests/engine/clock_test.cpp
    tests/engine/projection_test.cpp
    tests/engine/command_queue_test.cpp
    tests/engine/resolve_test.cpp
    tests/engine/frames_in_flight_test.cpp
    tests/engine/rtf_test.cpp
    tests/engine/bindings_test.cpp
    tests/engine/hand_drawn_test.cpp
    tests/engine/convert_reference_test.cpp
    $<TARGET_OBJECTS:engine_alloc_tracking>)
  target_link_libraries(engine_tests PRIVATE engine_core GTest::gtest_main)
  target_compile_definitions(engine_tests PRIVATE ENGINE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
  if(ENGINE_BUILD_METAL)
    target_sources(engine_tests PRIVATE tests/engine/gpu_test.cpp tests/engine/text_layout_test.cpp src/engined/scene_runner.cpp src/engined/png_writer.cpp)
    target_link_libraries(engine_tests PRIVATE engine_render rhi_metal engine_text_apple)
  endif()
  include(GoogleTest)
  gtest_discover_tests(engine_tests DISCOVERY_TIMEOUT 60)
endif()

# ---- Modules: DeckLink (separately distributed; never links engine code) ----
add_library(decklink_core STATIC modules/decklink/module.cpp)
target_include_directories(decklink_core PUBLIC ${CMAKE_SOURCE_DIR}/modules/decklink ${CMAKE_SOURCE_DIR}/include)
set_target_properties(decklink_core PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(fake_decklink STATIC modules/decklink/fake/fake_decklink.cpp)
target_link_libraries(fake_decklink PUBLIC decklink_core Threads::Threads)
set_target_properties(fake_decklink PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(decklink MODULE modules/decklink/entry_sdk.cpp)
target_link_libraries(decklink PRIVATE decklink_core)
# The Desktop Video SDK stays outside the repo: point at its unzipped folder
# (the one holding Mac/include). Without it, core.decklink reports no devices.
set(DECKLINK_SDK_DIR "" CACHE PATH "Blackmagic DeckLink SDK folder (contains Mac/include)")
if(APPLE AND DECKLINK_SDK_DIR)
  set(DECKLINK_SDK_INCLUDE "${DECKLINK_SDK_DIR}/Mac/include")
  if(NOT EXISTS "${DECKLINK_SDK_INCLUDE}/DeckLinkAPIDispatch.cpp")
    message(FATAL_ERROR "DECKLINK_SDK_DIR: no Mac/include/DeckLinkAPIDispatch.cpp under ${DECKLINK_SDK_DIR}")
  endif()
  target_sources(decklink PRIVATE modules/decklink/sdk/sdk_provider.cpp "${DECKLINK_SDK_INCLUDE}/DeckLinkAPIDispatch.cpp")
  # The SDK's own sources are third-party: no warnings from them.
  target_include_directories(decklink SYSTEM PRIVATE "${DECKLINK_SDK_INCLUDE}")
  set_source_files_properties("${DECKLINK_SDK_INCLUDE}/DeckLinkAPIDispatch.cpp" PROPERTIES COMPILE_OPTIONS "-w")
  target_compile_definitions(decklink PRIVATE DECKLINK_HAVE_SDK)
  target_link_libraries(decklink PRIVATE "-framework CoreFoundation")
  message(STATUS "core.decklink: building with the DeckLink SDK at ${DECKLINK_SDK_DIR}")
endif()
add_library(decklink_fake MODULE modules/decklink/entry_fake.cpp)
target_link_libraries(decklink_fake PRIVATE fake_decklink)
foreach(m decklink decklink_fake)
  set_target_properties(${m} PROPERTIES PREFIX "" SUFFIX "${CMAKE_SHARED_LIBRARY_SUFFIX}" CXX_VISIBILITY_PRESET hidden)
endforeach()

if(ENGINE_BUILD_TESTS)
  target_sources(engine_tests PRIVATE tests/engine/decklink_test.cpp)
  target_link_libraries(engine_tests PRIVATE fake_decklink)
  # The C smoke host from the contract checks, loading the module the way the engine will.
  add_executable(module_host_smoke tests/module_host_smoke.c)
  target_include_directories(module_host_smoke PRIVATE ${CMAKE_SOURCE_DIR}/include)
  target_link_libraries(module_host_smoke PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME decklink_fake_module_smoke COMMAND module_host_smoke $<TARGET_FILE:decklink_fake>)
  if(ENGINE_BUILD_METAL)
    # Phase 1 protocol, end to end: a headless engined with the simulated Duo 2.
    add_test(NAME protocol COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/engine/protocol_test.py
             $<TARGET_FILE:engined>)
  endif()
endif()
