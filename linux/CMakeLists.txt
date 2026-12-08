# The Flutter tooling requires that developers have CMake 3.10 or later
# installed. You should not increase this version, as doing so will cause
# the plugin to fail to compile for some customers of the plugin.
cmake_minimum_required(VERSION 3.10)

# Project-level configuration. The wayland-scanner generated glue is C, so the
# C language is enabled alongside C++.
set(PROJECT_NAME "wayland_native_view")
project(${PROJECT_NAME} LANGUAGES C CXX)

# This value is used when generating builds using this plugin, so it must
# not be changed.
set(PLUGIN_NAME "wayland_native_view_plugin")

# ---------------------------------------------------------------------------
# Native dependencies of the nested compositor.
#   wayland-server : the compositor side of the Wayland protocol
#   xkbcommon      : keymap + modifier state for wl_keyboard
#   pixman-1       : region math (damage / input / opaque regions)
#   egl, epoxy     : dmabuf import and GL compositing into the Flutter texture
# ---------------------------------------------------------------------------
find_package(PkgConfig REQUIRED)
pkg_check_modules(WNV_DEPS REQUIRED IMPORTED_TARGET
  wayland-server>=1.20
  xkbcommon
  pixman-1
  egl
  epoxy
)

# wayland-scanner generates the server glue for the vendored protocol XMLs.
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

# Any new source files that you add to the plugin should be added here.
list(APPEND PLUGIN_SOURCES
  "wayland_native_view_plugin.cc"
  "wnv_compositor.cc"
  "wnv_xdg_shell.cc"
  "wnv_seat.cc"
  "wnv_data_device.cc"
  "wnv_dmabuf.cc"
  "wnv_renderer.cc"
  "wnv_viewporter.cc"
  ${WNV_PROTOCOL_SOURCES}
)

# Define the plugin library target. Its name must not be changed (see comment
# on PLUGIN_NAME above).
add_library(${PLUGIN_NAME} SHARED
  ${PLUGIN_SOURCES}
)

# Apply a standard set of build settings that are configured in the
# application-level CMakeLists.txt. This can be removed for plugins that want
# full control over build settings.
apply_standard_settings(${PLUGIN_NAME})
target_compile_features(${PLUGIN_NAME} PRIVATE cxx_std_17)
# libwayland's headers and the generated glue use a few constructs the strict
# warning set of the application template does not like.
target_compile_options(${PLUGIN_NAME} PRIVATE
  $<$<COMPILE_LANGUAGE:C>:-Wno-error>
  $<$<COMPILE_LANGUAGE:CXX>:-Wno-missing-field-initializers -Wno-unused-parameter>)

# Symbols are hidden by default to reduce the chance of accidental conflicts
# between plugins. This should not be removed; any symbols that should be
# exported should be explicitly exported with the FLUTTER_PLUGIN_EXPORT macro.
set_target_properties(${PLUGIN_NAME} PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  C_VISIBILITY_PRESET hidden)
target_compile_definitions(${PLUGIN_NAME} PRIVATE FLUTTER_PLUGIN_IMPL)

# Source include directories and library dependencies. Add any plugin-specific
# dependencies here.
target_include_directories(${PLUGIN_NAME} INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_include_directories(${PLUGIN_NAME} PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${WNV_PROTOCOL_GEN_DIR}")
target_link_libraries(${PLUGIN_NAME} PRIVATE flutter)
target_link_libraries(${PLUGIN_NAME} PRIVATE PkgConfig::GTK)
target_link_libraries(${PLUGIN_NAME} PRIVATE PkgConfig::WNV_DEPS)

# List of absolute paths to libraries that should be bundled with the plugin.
# This list could contain prebuilt libraries, or libraries created by an
# external build triggered from this build file.
set(wayland_native_view_bundled_libraries
  ""
  PARENT_SCOPE
)
