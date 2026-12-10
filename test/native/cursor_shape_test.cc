#ifdef NDEBUG
#error "cursor_shape_test requires assertions"
#endif
#include <wayland-client.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "cursor-shape-v1-client-protocol.h"
#include "wnv_internal.h"

int main() {
  wnv::CompositorConfig config;
  config.enable_dmabuf = false;
  config.socket_name = "wnv-cursor-shape-test";  // Never scan/clean the host's sockets.
  int updates = 0;
  wnv::CursorImage last;
  bool restored = false;
  wnv::CompositorCallbacks callbacks;
  callbacks.cursor = [&](const wnv::CursorImage* image) {
    ++updates;
    restored = image == nullptr;
    if (image) last = *image;
  };
  wnv::CompositorImpl comp(config, std::move(callbacks));
  std::string error;
  if (!comp.Init(&error)) {
    std::fprintf(stderr, "Compositor init failed: %s\n", error.c_str());
    return 1;
  }
  int sockets[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
  wl_client* server_client = wl_client_create(comp.display, sockets[0]);
  wl_display* client = wl_display_connect_to_fd(sockets[1]);
  assert(server_client && client);
  auto roundtrip = [&] {
    std::atomic<bool> done{false};
    int result = 0;
    std::thread peer([&] {
      result = wl_display_roundtrip(client);
      done.store(true);
    });
    while (!done.load()) {
      assert(wl_event_loop_dispatch(comp.loop, 1) >= 0);
      wl_display_flush_clients(comp.display);
    }
    peer.join();
    return result;
  };
  struct Globals {
    wl_shm* shm = nullptr;
    wl_compositor* compositor = nullptr;
    wl_seat* seat = nullptr;
    wp_cursor_shape_manager_v1* shapes = nullptr;
    uint32_t shapes_version = 0;
  } globals;
  wl_registry* registry = wl_display_get_registry(client);
  const wl_registry_listener listener = {
      [](void* data, wl_registry* registry, uint32_t name, const char* interface,
         uint32_t version) {
        auto* g = static_cast<Globals*>(data);
        if (strcmp(interface, "wl_shm") == 0) {
          g->shm = static_cast<wl_shm*>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
        } else if (strcmp(interface, "wl_compositor") == 0) {
          g->compositor = static_cast<wl_compositor*>(
              wl_registry_bind(registry, name, &wl_compositor_interface, 4));
        } else if (strcmp(interface, "wl_seat") == 0) {
          g->seat = static_cast<wl_seat*>(wl_registry_bind(registry, name, &wl_seat_interface, 7));
        } else if (strcmp(interface, "wp_cursor_shape_manager_v1") == 0) {
          g->shapes_version = version;
          g->shapes = static_cast<wp_cursor_shape_manager_v1*>(
              wl_registry_bind(registry, name, &wp_cursor_shape_manager_v1_interface, 1));
        }
      },
      [](void*, wl_registry*, uint32_t) {},
  };
  wl_registry_add_listener(registry, &listener, &globals);
  assert(roundtrip() >= 0);
  assert(globals.shm && globals.compositor && globals.seat && globals.shapes);
  assert(globals.shapes_version == 1);

  wl_pointer* pointer = wl_seat_get_pointer(globals.seat);
  wp_cursor_shape_device_v1* device =
      wp_cursor_shape_manager_v1_get_pointer(globals.shapes, pointer);
  wl_surface* window = wl_compositor_create_surface(globals.compositor);
  wl_surface* cursor = wl_compositor_create_surface(globals.compositor);
  constexpr int size = 4, bytes = size * size * 4;
  int fd = memfd_create("wnv-cursor-shape-test", MFD_CLOEXEC);
  assert(fd >= 0 && ftruncate(fd, bytes) == 0);
  auto* pixels =
      static_cast<uint8_t*>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
  assert(pixels != MAP_FAILED);
  memset(pixels, 0xff, bytes);
  wl_shm_pool* pool = wl_shm_create_pool(globals.shm, fd, bytes);
  wl_buffer* buffer =
      wl_shm_pool_create_buffer(pool, 0, size, size, size * 4, WL_SHM_FORMAT_ARGB8888);
  wl_surface_attach(cursor, buffer, 0, 0);
  wl_surface_damage(cursor, 0, 0, size, size);
  wl_surface_commit(cursor);
  assert(roundtrip() >= 0);
  wl_resource* window_resource = wl_client_get_object(
      server_client, wl_proxy_get_id(reinterpret_cast<wl_proxy*>(window)));
  assert(window_resource);
  wnv::Surface* focus = wnv::SurfaceFromResource(window_resource);

  auto set_shape = [&](uint32_t shape) {
    wp_cursor_shape_device_v1_set_shape(device, 0, shape);
    assert(roundtrip() >= 0);
  };

  set_shape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
  assert(updates == 0 && comp.cursor_shape == nullptr);  // no pointer focus

  comp.SetPointerFocus(focus, 1, 1);
  set_shape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
  assert(updates == 1 && last.kind == wnv::CursorImage::Kind::kNamed);
  assert(last.name == "default");
  set_shape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT);
  assert(updates == 2 && last.name == "zoom-out");
  std::puts("PASS cursor shapes reach the host as CSS cursor names");

  wl_pointer_set_cursor(pointer, 0, cursor, 1, 2);
  assert(roundtrip() >= 0);
  assert(updates == 3 && last.kind == wnv::CursorImage::Kind::kImage);
  assert(last.width == size && last.hotspot_x == 1 && last.hotspot_y == 2);
  assert(comp.cursor_shape == nullptr);
  set_shape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE);
  assert(updates == 4 && last.kind == wnv::CursorImage::Kind::kNamed);
  assert(last.name == "nwse-resize" && comp.cursor_surface == nullptr);
  wl_surface_attach(cursor, buffer, 0, 0);
  wl_surface_damage(cursor, 0, 0, size, size);
  wl_surface_commit(cursor);
  assert(roundtrip() >= 0);
  assert(updates == 4);
  std::puts("PASS cursor shapes and cursor surfaces replace each other");

  comp.SetPointerFocus(nullptr, 0, 0);
  assert(updates == 5 && restored && comp.cursor_shape == nullptr);
  set_shape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);
  assert(updates == 5);
  std::puts("PASS leaving the client clears its cursor shape");

  comp.SetPointerFocus(focus, 1, 1);
  wp_cursor_shape_device_v1_set_shape(device, 0, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK);
  assert(roundtrip() < 0);
  const wl_interface* failed = nullptr;
  uint32_t failed_id = 0;
  assert(wl_display_get_protocol_error(client, &failed, &failed_id) ==
         WP_CURSOR_SHAPE_DEVICE_V1_ERROR_INVALID_SHAPE);
  assert(failed == &wp_cursor_shape_device_v1_interface);
  std::puts("PASS shapes outside version 1 are a protocol error");

  wl_display_disconnect(client);
  munmap(pixels, bytes);
  close(fd);
}
