#include <algorithm>
#include <iterator>

#include "wnv_internal.h"

namespace wnv {

namespace {

constexpr int kCursorShapeVersion = 1;

// Version 1 shapes, in enum order from 1, as CSS cursor names.
constexpr const char* kShapeNames[] = {
    "default",     "context-menu", "help",        "pointer",     "progress",
    "wait",        "cell",         "crosshair",   "text",        "vertical-text",
    "alias",       "copy",         "move",        "no-drop",     "not-allowed",
    "grab",        "grabbing",     "e-resize",    "n-resize",    "ne-resize",
    "nw-resize",   "s-resize",     "se-resize",   "sw-resize",   "w-resize",
    "ew-resize",   "ns-resize",    "nesw-resize", "nwse-resize", "col-resize",
    "row-resize",  "all-scroll",   "zoom-in",     "zoom-out",
};
static_assert(std::size(kShapeNames) == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT);

void DeviceDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

void DeviceSetShape(wl_client* client, wl_resource* r, uint32_t, uint32_t shape) {
  if (shape < WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT || shape > std::size(kShapeNames)) {
    wl_resource_post_error(r, WP_CURSOR_SHAPE_DEVICE_V1_ERROR_INVALID_SHAPE,
                           "invalid cursor shape %u", shape);
    return;
  }
  // Null for tablet tools, which never exist in the nest.
  auto* comp = static_cast<CompositorImpl*>(wl_resource_get_user_data(r));
  if (comp == nullptr || comp->pointer_focus == nullptr ||
      comp->pointer_focus->client != client) {
    return;
  }
  comp->cursor_surface = nullptr;
  comp->cursor_shape = kShapeNames[shape - WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT];
  comp->UpdateCursor();
}

const struct wp_cursor_shape_device_v1_interface kDeviceImpl = {
    DeviceDestroy,
    DeviceSetShape,
};

void CreateDevice(wl_client* client, wl_resource* manager, uint32_t id, CompositorImpl* comp) {
  wl_resource* res = wl_resource_create(client, &wp_cursor_shape_device_v1_interface,
                                        wl_resource_get_version(manager), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(res, &kDeviceImpl, comp, nullptr);
}

void ManagerDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

void ManagerGetPointer(wl_client* client, wl_resource* r, uint32_t id, wl_resource*) {
  CreateDevice(client, r, id, static_cast<CompositorImpl*>(wl_resource_get_user_data(r)));
}

void ManagerGetTabletTool(wl_client* client, wl_resource* r, uint32_t id, wl_resource*) {
  CreateDevice(client, r, id, nullptr);
}

const struct wp_cursor_shape_manager_v1_interface kManagerImpl = {
    ManagerDestroy,
    ManagerGetPointer,
    ManagerGetTabletTool,
};

void ManagerBind(wl_client* client, void* data, uint32_t version, uint32_t id) {
  wl_resource* r = wl_resource_create(
      client, &wp_cursor_shape_manager_v1_interface,
      static_cast<int>(std::min<uint32_t>(version, kCursorShapeVersion)), id);
  if (r == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(r, &kManagerImpl, data, nullptr);
}

}  // namespace

bool InitCursorShape(CompositorImpl* comp) {
  return wl_global_create(comp->display, &wp_cursor_shape_manager_v1_interface,
                          kCursorShapeVersion, comp, ManagerBind) != nullptr;
}

}  // namespace wnv
