# FreeRDP: A Remote Desktop Protocol Implementation
# FreeRDP SDL Client
#
# Copyright 2022 Armin Novak <anovak@thincast.com>
# Copyright 2024 Armin Novak <anovak@thincast.com>
# Copyright 2024 Thincast Technologies GmbH
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
set(MODULE_NAME "sdl3-freerdp")

find_package(SDL3 REQUIRED)

find_package(Threads REQUIRED)

add_subdirectory(dialogs)
set(SRCS
    sdl_types.hpp
    sdl_utils.cpp
    sdl_utils.hpp
    sdl_input.cpp
    sdl_input.hpp
    sdl_input_mapping.hpp
    sdl_update_queue.hpp
    sdl_refresh.hpp
    sdl_render_metrics.hpp
    sdl_render_geometry.hpp
    sdl_touch.cpp
    sdl_session_loop.hpp
    sdl_touch.hpp
    sdl_mouse_wheel.hpp
    sdl_pointer.cpp
    sdl_pointer.hpp
    sdl_disp.cpp
    sdl_disp.hpp
    sdl_display_offsets.hpp
    sdl_monitor.cpp
    sdl_monitor.hpp
    sdl_monitor_layout.hpp
    sdl_monitor_scale.cpp
    sdl_monitor_scale.hpp
    sdl_monitor_selection.hpp
    sdl_freerdp.hpp
    sdl_freerdp.cpp
    sdl_channels.hpp
    sdl_channels.cpp
    sdl_window.hpp
    sdl_fullscreen_state.hpp
    sdl_window.cpp
    sdl_clip.hpp
    sdl_clip.cpp
    sdl_context.hpp
    sdl_context.cpp
    sdl_rail.hpp
    sdl_rail.cpp
    sdl_rail_platform.hpp
    sdl_rail_platform.cpp
    sdl_rail_window.hpp
    sdl_rail_window.cpp
    sdl_rail_window_style.hpp
    sdl_wayland.hpp
    sdl_wayland.cpp
    sdl_win32.hpp
    sdl_win32.cpp
    sdl_x11.hpp
    sdl_x11.cpp
    sdl_performance.cpp
)

# Native X11 helpers for RAIL (_NET_WM_MOVERESIZE, compositor detection); no-op stubs without libX11.
set(SDL_X11_NATIVE OFF)
if(NOT WIN32 AND NOT APPLE)
  find_package(X11 QUIET)
  if(X11_FOUND)
    set(SDL_X11_NATIVE ON)
  endif()
endif()

# Native Wayland helpers for RAIL (xdg_toplevel.move/resize); no-op stubs without wayland-client.
set(SDL_WAYLAND_NATIVE OFF)
if(NOT WIN32 AND NOT APPLE)
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(WAYLAND_CLIENT QUIET wayland-client)
    # Host scanner and canonical protocol, so a cross build does not pick the target ones.
    pkg_get_variable(WAYLAND_SCANNER_BIN wayland-scanner wayland_scanner)
    pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
  endif()
  if(NOT WAYLAND_SCANNER_BIN)
    find_program(WAYLAND_SCANNER_BIN wayland-scanner)
  endif()
  # Prefer wayland-protocols; fall back to the copy bundled with uwac.
  if(WAYLAND_PROTOCOLS_DIR AND EXISTS ${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml)
    set(XDG_SHELL_XML ${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml)
  else()
    set(XDG_SHELL_XML ${CMAKE_SOURCE_DIR}/uwac/protocols/xdg-shell.xml)
  endif()
  if(WAYLAND_CLIENT_FOUND AND WAYLAND_SCANNER_BIN AND EXISTS ${XDG_SHELL_XML})
    set(SDL_WAYLAND_NATIVE ON)
    set(WAYLAND_SOURCE_NAME_NO_EXT ${CMAKE_CURRENT_BINARY_DIR}/wayland/xdg-shell-client-protocol)

    add_custom_command(
      OUTPUT ${WAYLAND_SOURCE_NAME_NO_EXT}.h COMMAND ${CMAKE_COMMAND} -E make_directory
                                                     ${CMAKE_CURRENT_BINARY_DIR}/wayland
      COMMAND ${WAYLAND_SCANNER_BIN} client-header ${XDG_SHELL_XML} ${WAYLAND_SOURCE_NAME_NO_EXT}.h
      DEPENDS ${XDG_SHELL_XML}
    )
    add_custom_command(
      OUTPUT ${WAYLAND_SOURCE_NAME_NO_EXT}.c COMMAND ${CMAKE_COMMAND} -E make_directory
                                                     ${CMAKE_CURRENT_BINARY_DIR}/wayland
      COMMAND ${WAYLAND_SCANNER_BIN} private-code ${XDG_SHELL_XML} ${WAYLAND_SOURCE_NAME_NO_EXT}.c
      DEPENDS ${XDG_SHELL_XML}
    )

    set(WAYLAND_SRCS ${WAYLAND_SOURCE_NAME_NO_EXT}.c ${WAYLAND_SOURCE_NAME_NO_EXT}.h)

    # Silence warnings from generated files:
    # 1. compile without warnings
    # 2. place files in binary subdirectory not in include path
    # 3. add the subdirectory as SYSTEM include directory, which silences warnings
    set_source_files_properties(${WAYLAND_SRCS} PROPERTIES COMPILE_FLAGS "-w")
    include_directories(SYSTEM ${CMAKE_CURRENT_BINARY_DIR}/wayland)
    list(APPEND SRCS ${WAYLAND_SRCS})
  endif()
endif()

if(APPLE)
  # Measures the band macOS keeps above fullscreen content on notched displays.
  set(CMAKE_OBJCXX_STANDARD 17)
  list(APPEND SRCS sdl_fullscreen_inset.hpp sdl_fullscreen_inset_macos.mm)
  list(APPEND LIBS "-framework AppKit")
else()
  list(APPEND SRCS sdl_fullscreen_inset.hpp)
endif()

option(WITH_LAUNCHER_BRIDGE "Build the private native macOS launcher bridge" ON)
set(SDL_LAUNCHER_BRIDGE_ENABLED OFF)
if(WITH_LAUNCHER_BRIDGE AND APPLE AND WITH_WINPR_JSON)
  set(SDL_LAUNCHER_BRIDGE_ENABLED ON)
  set(CMAKE_OBJCXX_STANDARD 17)
  list(APPEND SRCS sdl_launcher.cpp sdl_launcher.hpp sdl_launcher_macos.mm
       sdl_clip_transfer.cpp sdl_clip_transfer.hpp sdl_clip_upload.hpp)
  list(APPEND LIBS "-framework CoreGraphics" "-framework CoreFoundation" "-framework ColorSync" "-framework ImageIO" "-framework AppKit")
  add_compile_definitions(WITH_SDL_LAUNCHER_BRIDGE)
endif()

add_win_console_manifest(SRCS)

list(
  APPEND
  LIBS
  winpr
  freerdp
  freerdp-client
  Threads::Threads
  sdl3_client_res
  sdl3-dialogs
  sdl-common-prefs
)

if(NOT WITH_SDL_LINK_SHARED)
  list(APPEND LIBS SDL3::SDL3-static)
else()
  list(APPEND LIBS SDL3::SDL3)
endif()
set_target_properties(SDL3::Headers PROPERTIES SYSTEM TRUE)

include_directories(${CMAKE_CURRENT_BINARY_DIR})

addtargetwithresourcefile(${MODULE_NAME} "${WIN32_GUI_FLAG}" "${PROJECT_VERSION}" SRCS)

if(SDL_WAYLAND_NATIVE)
  target_compile_definitions(${MODULE_NAME} PRIVATE WITH_SDL_WAYLAND_NATIVE)
  target_include_directories(${MODULE_NAME} PRIVATE ${WAYLAND_CLIENT_INCLUDE_DIRS})
  list(APPEND LIBS ${WAYLAND_CLIENT_LIBRARIES})
endif()

if(SDL_X11_NATIVE)
  target_compile_definitions(${MODULE_NAME} PRIVATE WITH_SDL_X11_NATIVE)
  target_include_directories(${MODULE_NAME} PRIVATE ${X11_INCLUDE_DIR})
  list(APPEND LIBS ${X11_LIBRARIES})
endif()

target_link_libraries(${MODULE_NAME} PRIVATE ${LIBS})

if(EMSCRIPTEN)
  # JavaScript side of the browser clipboard in sdl_clip.cpp and of the page's monitors in
  # sdl_context.cpp
  foreach(_js sdl_clip_emscripten.js sdl_monitors_emscripten.js)
    target_link_options(${MODULE_NAME} PRIVATE "--js-library=${CMAKE_CURRENT_SOURCE_DIR}/${_js}")
    set_property(TARGET ${MODULE_NAME} APPEND PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/${_js})
  endforeach()
endif()

set_property(TARGET ${MODULE_NAME} PROPERTY FOLDER "Client/SDL")
get_target_property(SDL_CLIENT_BINARY_NAME ${MODULE_NAME} OUTPUT_NAME)
if(NOT WITH_CLIENT_SDL_VERSIONED)
  string(REPLACE "${MODULE_NAME}" "${PROJECT_NAME}" SDL_CLIENT_BINARY_NAME "${SDL_CLIENT_BINARY_NAME}")
  set_target_properties(${MODULE_NAME} PROPERTIES OUTPUT_NAME ${SDL_CLIENT_BINARY_NAME})
endif()

string(TIMESTAMP SDL_CLIENT_YEAR "%Y")
set(SDL_CLIENT_UUID "com.freerdp.client.sdl3")
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/sdl_config.hpp.in ${CMAKE_CURRENT_BINARY_DIR}/sdl_config.hpp @ONLY)

installwithrpath(TARGETS ${MODULE_NAME} DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT client)
install_freerdp_desktop("${MODULE_NAME}" "${SDL_CLIENT_UUID}")

if(BUILD_TESTING_INTERNAL OR BUILD_TESTING)
  add_executable(TestSDLRenderGeometry test/TestSDLRenderGeometry.cpp)
  target_link_libraries(TestSDLRenderGeometry PRIVATE SDL3::Headers)
  set_target_properties(TestSDLRenderGeometry PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                        "${TESTING_OUTPUT_DIRECTORY}")
  add_test(NAME TestSDLRenderGeometry COMMAND ${TESTING_OUTPUT_DIRECTORY}/TestSDLRenderGeometry)
  set_property(TARGET TestSDLRenderGeometry PROPERTY FOLDER "FreeRDP/Client/Test")

  add_executable(TestSDLRenderWindow test/TestSDLRenderWindow.cpp sdl_window.cpp sdl_utils.cpp)
  # sdl_window.cpp reports window state through the bridge when it is compiled in.
  if(SDL_LAUNCHER_BRIDGE_ENABLED)
    target_sources(TestSDLRenderWindow PRIVATE sdl_launcher.cpp sdl_launcher_macos.mm sdl_clip_transfer.cpp)
  endif()
  target_link_libraries(TestSDLRenderWindow PRIVATE ${LIBS})
  set_target_properties(TestSDLRenderWindow PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                        "${TESTING_OUTPUT_DIRECTORY}")
  add_test(NAME TestSDLRenderWindow COMMAND ${TESTING_OUTPUT_DIRECTORY}/TestSDLRenderWindow)
  set_property(TARGET TestSDLRenderWindow PROPERTY FOLDER "FreeRDP/Client/Test")

  add_executable(TestSDLRenderMetrics test/TestSDLRenderMetrics.cpp)
  target_link_libraries(TestSDLRenderMetrics PRIVATE Threads::Threads)
  set_target_properties(TestSDLRenderMetrics PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                        "${TESTING_OUTPUT_DIRECTORY}")
  add_test(NAME TestSDLRenderMetrics COMMAND ${TESTING_OUTPUT_DIRECTORY}/TestSDLRenderMetrics)
  set_property(TARGET TestSDLRenderMetrics PROPERTY FOLDER "FreeRDP/Client/Test")

  add_executable(TestSDLClipUpload test/TestSDLClipUpload.cpp)
  target_link_libraries(TestSDLClipUpload PRIVATE winpr freerdp)
  set_target_properties(TestSDLClipUpload PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                                                     "${TESTING_OUTPUT_DIRECTORY}")
  add_test(NAME TestSDLClipUpload COMMAND ${TESTING_OUTPUT_DIRECTORY}/TestSDLClipUpload)
  set_property(TARGET TestSDLClipUpload PROPERTY FOLDER "FreeRDP/Client/Test")

  add_executable(TestSDLFileOffer test/TestSDLFileOffer.cpp)
  set_target_properties(TestSDLFileOffer PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                        "${TESTING_OUTPUT_DIRECTORY}")
  add_test(NAME TestSDLFileOffer COMMAND ${TESTING_OUTPUT_DIRECTORY}/TestSDLFileOffer)
  set_property(TARGET TestSDLFileOffer PROPERTY FOLDER "FreeRDP/Client/Test")

  if(APPLE)
    add_executable(TestSDLClipTransfer test/TestSDLClipTransfer.cpp sdl_clip_transfer.cpp)
    target_link_libraries(TestSDLClipTransfer PRIVATE winpr freerdp)
    if(APPLE)
      target_link_libraries(TestSDLClipTransfer PRIVATE "-framework CoreFoundation")
    endif()
    set_target_properties(TestSDLClipTransfer PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                          "${TESTING_OUTPUT_DIRECTORY}")
    add_test(NAME TestSDLClipTransfer COMMAND ${TESTING_OUTPUT_DIRECTORY}/TestSDLClipTransfer)
    set_property(TARGET TestSDLClipTransfer PROPERTY FOLDER "FreeRDP/Client/Test")
  endif()

  add_executable(TestSDLUpdateQueue test/TestSDLUpdateQueue.cpp)
  if(WITH_SDL_LINK_SHARED)
    target_link_libraries(TestSDLUpdateQueue PRIVATE SDL3::SDL3 Threads::Threads)
  else()
    target_link_libraries(TestSDLUpdateQueue PRIVATE SDL3::SDL3-static Threads::Threads)
  endif()
  set_target_properties(TestSDLUpdateQueue PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                        "${TESTING_OUTPUT_DIRECTORY}")
  add_test(NAME TestSDLUpdateQueue COMMAND ${TESTING_OUTPUT_DIRECTORY}/TestSDLUpdateQueue)
  set_property(TARGET TestSDLUpdateQueue PROPERTY FOLDER "FreeRDP/Client/Test")

  add_executable(TestSDLInputMapping test/TestSDLInputMapping.cpp)
  target_link_libraries(TestSDLInputMapping PRIVATE SDL3::Headers)
  set_target_properties(TestSDLInputMapping PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                        "${TESTING_OUTPUT_DIRECTORY}")
  add_test(NAME TestSDLInputMapping COMMAND ${TESTING_OUTPUT_DIRECTORY}/TestSDLInputMapping)
  set_property(TARGET TestSDLInputMapping PROPERTY FOLDER "FreeRDP/Client/Test")

  add_executable(TestSDLFullscreenState test/TestSDLFullscreenState.cpp)
  target_link_libraries(TestSDLFullscreenState PRIVATE SDL3::Headers)
  set_target_properties(TestSDLFullscreenState PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                        "${TESTING_OUTPUT_DIRECTORY}")
  add_test(NAME TestSDLFullscreenState COMMAND ${TESTING_OUTPUT_DIRECTORY}/TestSDLFullscreenState)
  set_property(TARGET TestSDLFullscreenState PROPERTY FOLDER "FreeRDP/Client/Test")

  add_executable(TestSDLMonitorLayout test/TestSDLMonitorLayout.cpp)
  target_link_libraries(TestSDLMonitorLayout PRIVATE freerdp)
  set_target_properties(TestSDLMonitorLayout PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                        "${TESTING_OUTPUT_DIRECTORY}")
  add_test(NAME TestSDLMonitorLayout COMMAND ${TESTING_OUTPUT_DIRECTORY}/TestSDLMonitorLayout)
  set_property(TARGET TestSDLMonitorLayout PROPERTY FOLDER "FreeRDP/Client/Test")

  add_executable(TestSDLDisplayOffsets test/TestSDLDisplayOffsets.cpp)
  target_link_libraries(TestSDLDisplayOffsets PRIVATE freerdp SDL3::Headers)
  set_target_properties(TestSDLDisplayOffsets PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                        "${TESTING_OUTPUT_DIRECTORY}")
  add_test(NAME TestSDLDisplayOffsets COMMAND ${TESTING_OUTPUT_DIRECTORY}/TestSDLDisplayOffsets)
  set_property(TARGET TestSDLDisplayOffsets PROPERTY FOLDER "FreeRDP/Client/Test")

  add_executable(TestSDLMonitorScale test/TestSDLMonitorScale.cpp sdl_monitor_scale.cpp)
  target_link_libraries(TestSDLMonitorScale PRIVATE SDL3::Headers)
  set_target_properties(TestSDLMonitorScale PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                        "${TESTING_OUTPUT_DIRECTORY}")
  add_test(NAME TestSDLMonitorScale COMMAND ${TESTING_OUTPUT_DIRECTORY}/TestSDLMonitorScale)
  set_property(TARGET TestSDLMonitorScale PROPERTY FOLDER "FreeRDP/Client/Test")
endif()

add_subdirectory(man)

option(SDL_LAUNCHER_TEST "Build private launcher transport tests" OFF)
if(SDL_LAUNCHER_TEST AND APPLE)
  enable_testing()
  add_executable(TestSDLWindowGeometry test/TestSDLWindowGeometry.cpp)
  target_link_libraries(TestSDLWindowGeometry PRIVATE SDL3::SDL3)
  add_test(NAME TestSDLWindowGeometry COMMAND TestSDLWindowGeometry)
  set_tests_properties(TestSDLWindowGeometry PROPERTIES TIMEOUT 30 ENVIRONMENT "SDL_VIDEODRIVER=dummy")
  add_executable(TestSDLReconnect test/TestSDLReconnect.cpp)
  add_test(NAME TestSDLReconnect COMMAND TestSDLReconnect)
  add_executable(TestSDLMouseWheel test/TestSDLMouseWheel.cpp)
  target_link_libraries(TestSDLMouseWheel PRIVATE SDL3::Headers)
  add_test(NAME TestSDLMouseWheel COMMAND TestSDLMouseWheel)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  set(SDL_TLS_KEYLOG_ENABLED OFF)
  if(SDL_LAUNCHER_BRIDGE_ENABLED AND WITH_OPENSSL AND OPENSSL_VERSION VERSION_GREATER_EQUAL 1.1.1)
    set(SDL_TLS_KEYLOG_ENABLED ON)
  endif()
  add_test(NAME TestSDLLauncherCapabilities
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_CURRENT_SOURCE_DIR}/test/TestSDLLauncherCapabilities.py
                   $<TARGET_FILE:sdl3-freerdp> ${SDL_LAUNCHER_BRIDGE_ENABLED}
                   ${SDL_TLS_KEYLOG_ENABLED})
  set_tests_properties(TestSDLLauncherCapabilities PROPERTIES TIMEOUT 30)

  set(SDL_MONITOR_TEST_SRCS ${SRCS})
  list(REMOVE_ITEM SDL_MONITOR_TEST_SRCS sdl_freerdp.cpp)
  add_executable(TestSDLScreenRefresh test/TestSDLScreenRefresh.cpp ${SDL_MONITOR_TEST_SRCS})
  target_include_directories(TestSDLScreenRefresh PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(TestSDLScreenRefresh PRIVATE ${LIBS})
  add_test(NAME TestSDLScreenRefresh COMMAND TestSDLScreenRefresh)
  set_tests_properties(TestSDLScreenRefresh PROPERTIES TIMEOUT 30)

  add_executable(TestSDLPerformance test/TestSDLPerformance.cpp ${SDL_MONITOR_TEST_SRCS} ../../../libfreerdp/core/performance.c)
  target_include_directories(TestSDLPerformance PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(TestSDLPerformance PRIVATE ${LIBS})
  add_test(NAME TestSDLPerformance COMMAND TestSDLPerformance)
  set_tests_properties(TestSDLPerformance PROPERTIES TIMEOUT 30)

  add_executable(TestSDLMonitorDetection test/TestSDLMonitorDetection.cpp ${SDL_MONITOR_TEST_SRCS})
  target_include_directories(TestSDLMonitorDetection PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(TestSDLMonitorDetection PRIVATE ${LIBS})
  add_test(NAME TestSDLMonitorDetection COMMAND TestSDLMonitorDetection)
  set_tests_properties(TestSDLMonitorDetection PROPERTIES TIMEOUT 30)

  add_executable(TestSDLFullscreenResize test/TestSDLFullscreenResize.cpp ${SDL_MONITOR_TEST_SRCS})
  target_include_directories(TestSDLFullscreenResize PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(TestSDLFullscreenResize PRIVATE ${LIBS})
  add_test(NAME TestSDLFullscreenResize COMMAND TestSDLFullscreenResize)
  set_tests_properties(TestSDLFullscreenResize PROPERTIES TIMEOUT 30)

  add_executable(TestSDLNativeFullscreen test/TestSDLNativeFullscreen.cpp ${SDL_MONITOR_TEST_SRCS})
  target_include_directories(TestSDLNativeFullscreen PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(TestSDLNativeFullscreen PRIVATE ${LIBS})
  add_test(NAME TestSDLNativeFullscreen COMMAND TestSDLNativeFullscreen)
  set_tests_properties(TestSDLNativeFullscreen PROPERTIES TIMEOUT 60)

  add_executable(TestSDLShutdown test/TestSDLShutdown.cpp ${SDL_MONITOR_TEST_SRCS})
  target_include_directories(TestSDLShutdown PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(TestSDLShutdown PRIVATE ${LIBS})
  add_test(NAME TestSDLShutdown COMMAND TestSDLShutdown)
  set_tests_properties(TestSDLShutdown PROPERTIES TIMEOUT 30)

  add_executable(TestSDLInputInitialization test/TestSDLInputInitialization.cpp ${SDL_MONITOR_TEST_SRCS})
  target_include_directories(TestSDLInputInitialization PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(TestSDLInputInitialization PRIVATE ${LIBS})
  add_test(NAME TestSDLInputInitialization COMMAND TestSDLInputInitialization)
  set_tests_properties(TestSDLInputInitialization PROPERTIES TIMEOUT 30)
endif()
if(SDL_LAUNCHER_BRIDGE_ENABLED AND SDL_LAUNCHER_TEST)
  add_executable(TestSDLLauncherTransport test/TestSDLLauncherTransport.cpp sdl_launcher.cpp sdl_launcher_macos.mm sdl_clip_transfer.cpp)
  target_link_libraries(TestSDLLauncherTransport PRIVATE winpr freerdp freerdp-client Threads::Threads
                        SDL3::SDL3 "-framework CoreGraphics" "-framework CoreFoundation" "-framework ColorSync" "-framework ImageIO" "-framework AppKit")
  add_test(NAME TestSDLLauncherTransport COMMAND TestSDLLauncherTransport)
endif()
