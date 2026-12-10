cmake_minimum_required(VERSION 3.10)

set(PROJECT_NAME "wayland_native_view")
# wayland-scanner emits C alongside the C++ implementation.
project(${PROJECT_NAME} LANGUAGES C CXX)

# Flutter's generated build refers to this target name.
set(PLUGIN_NAME "wayland_native_view_plugin")

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(WNV_DEPS REQUIRED IMPORTED_TARGET
  wayland-server>=1.20
  xkbcommon
  pixman-1
  egl
  epoxy
)

pkg_check_modules(WAYLAND_SCANNER_PC QUIET wayland-scanner)
if(WAYLAND_SCANNER_PC_FOUND)
  pkg_get_variable(WAYLAND_SCANNER wayland-scanner wayland_scanner)
endif()
if(NOT WAYLAND_SCANNER)
  find_program(WAYLAND_SCANNER NAMES wayland-scanner REQUIRED)
endif()

set(WNV_PROTOCOL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/protocols")
set(WNV_PROTOCOL_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/protocols")
file(MAKE_DIRECTORY "${WNV_PROTOCOL_GEN_DIR}")

set(WNV_PROTOCOLS
  xdg-shell
  linux-dmabuf-v1
  xdg-decoration-unstable-v1
  server-decoration
  viewporter
  cursor-shape-v1
  # Only for the zwp_tablet_tool_v2 interface that cursor-shape-v1 refers to.
  tablet-unstable-v2
)
set(WNV_PROTOCOL_SOURCES "")
foreach(proto ${WNV_PROTOCOLS})
  set(xml "${WNV_PROTOCOL_DIR}/${proto}.xml")
  set(header "${WNV_PROTOCOL_GEN_DIR}/${proto}-server-protocol.h")
  set(code "${WNV_PROTOCOL_GEN_DIR}/${proto}-protocol.c")
  add_custom_command(
    OUTPUT "${header}" "${code}"
    COMMAND "${WAYLAND_SCANNER}" server-header "${xml}" "${header}"
    COMMAND "${WAYLAND_SCANNER}" private-code "${xml}" "${code}"
    DEPENDS "${xml}"
    COMMENT "wayland-scanner ${proto}"
    VERBATIM)
  list(APPEND WNV_PROTOCOL_SOURCES "${header}" "${code}")
endforeach()

list(APPEND PLUGIN_SOURCES
  "wayland_native_view_plugin.cc"
  "wnv_compositor.cc"
  "wnv_xdg_shell.cc"
  "wnv_seat.cc"
  "wnv_data_device.cc"
  "wnv_dmabuf.cc"
  "wnv_renderer.cc"
  "wnv_viewporter.cc"
  "wnv_cursor_shape.cc"
  ${WNV_PROTOCOL_SOURCES}
)

add_library(${PLUGIN_NAME} SHARED
  ${PLUGIN_SOURCES}
)

apply_standard_settings(${PLUGIN_NAME})
target_compile_features(${PLUGIN_NAME} PRIVATE cxx_std_17)
# Generated protocol glue does not satisfy Flutter's strict warning set.
target_compile_options(${PLUGIN_NAME} PRIVATE
  $<$<COMPILE_LANGUAGE:C>:-Wno-error>
  $<$<COMPILE_LANGUAGE:CXX>:-Wno-missing-field-initializers -Wno-unused-parameter>)

set_target_properties(${PLUGIN_NAME} PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  C_VISIBILITY_PRESET hidden)
target_compile_definitions(${PLUGIN_NAME} PRIVATE FLUTTER_PLUGIN_IMPL)

target_include_directories(${PLUGIN_NAME} INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_include_directories(${PLUGIN_NAME} PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${WNV_PROTOCOL_GEN_DIR}")
target_link_libraries(${PLUGIN_NAME} PRIVATE flutter)
target_link_libraries(${PLUGIN_NAME} PRIVATE PkgConfig::GTK)
target_link_libraries(${PLUGIN_NAME} PRIVATE PkgConfig::WNV_DEPS Threads::Threads)

set(wayland_native_view_bundled_libraries
  ""
  PARENT_SCOPE
)
