#ifdef NDEBUG
#error "shm_test requires assertions"
#endif
#include <wayland-client.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <thread>

#include "wnv_internal.h"

int main() {
  wnv::CompositorConfig config;
  config.enable_dmabuf = false;
  config.socket_name = "wnv-shm-test";  // Never scan/clean the host's sockets.
  wnv::CompositorImpl comp(config, {});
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
    std::thread peer([&] {
      assert(wl_display_roundtrip(client) >= 0);
      done.store(true);
    });
    while (!done.load()) {
      assert(wl_event_loop_dispatch(comp.loop, 1) >= 0);
      wl_display_flush_clients(comp.display);
    }
    peer.join();
  };
  struct Globals {
    wl_shm* shm = nullptr;
    wl_compositor* compositor = nullptr;
    wl_subcompositor* subcompositor = nullptr;
  } globals;
  wl_registry* registry = wl_display_get_registry(client);
  const wl_registry_listener listener = {
      [](void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t) {
        auto* globals = static_cast<Globals*>(data);
        if (strcmp(interface, "wl_shm") == 0) {
          globals->shm = static_cast<wl_shm*>(
              wl_registry_bind(registry, name, &wl_shm_interface, 1));
        } else if (strcmp(interface, "wl_compositor") == 0) {
          globals->compositor = static_cast<wl_compositor*>(
              wl_registry_bind(registry, name, &wl_compositor_interface, 1));
        } else if (strcmp(interface, "wl_subcompositor") == 0) {
          globals->subcompositor = static_cast<wl_subcompositor*>(
              wl_registry_bind(registry, name, &wl_subcompositor_interface, 1));
        }
      },
      [](void*, wl_registry*, uint32_t) {},
  };
  wl_registry_add_listener(registry, &listener, &globals);
  roundtrip();
  wl_shm* shm = globals.shm;
  assert(shm && globals.compositor && globals.subcompositor);
  constexpr int width = 64, height = 40, bytes = width * height * 4;
  int fd = memfd_create("wnv-shm-test", MFD_CLOEXEC);
  assert(fd >= 0 && ftruncate(fd, bytes) == 0);
  auto* pixels = static_cast<uint8_t*>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
  assert(pixels != MAP_FAILED);
  memset(pixels, 0x37, bytes);
  wl_shm_pool* pool = wl_shm_create_pool(shm, fd, bytes);
  wl_buffer* buffer = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4,
                                                WL_SHM_FORMAT_ARGB8888);
  roundtrip();
  wl_resource* resource = wl_client_get_object(
      server_client, wl_proxy_get_id(reinterpret_cast<wl_proxy*>(buffer)));
  assert(resource && wl_shm_buffer_get(resource));
  wnv::Surface surface;
  surface.comp = &comp;
  surface.role = wnv::SurfaceRole::kXdg;
  wnv::SurfaceState state;
  comp.CopyShmBuffer(&surface, resource, &state);
  auto content = surface.shm;
  assert(content && content->pending.size() == 1 && content->pending[0]->full);
  const auto original = content->pending[0];
  auto acknowledge = [&] { content->pending.clear(); };
  acknowledge();
  for (int y = 0; y < 2; ++y) {
    memset(pixels + y * width * 4, 0x48, 8);
    memset(pixels + ((height - 2 + y) * width + width - 2) * 4, 0x59, 8);
  }
  pixman_region32_union_rect(&state.buffer_damage, &state.buffer_damage, 0, 0, 2, 2);
  pixman_region32_union_rect(&state.buffer_damage, &state.buffer_damage, width - 2, height - 2, 2, 2);
  comp.CopyShmBuffer(&surface, resource, &state);
  assert(content->pending.size() == 1 && !content->pending[0]->full);
  assert(content->pending[0]->rects.size() == 2 && content->pending[0]->pixels.size() == 32);
  assert(content->pending[0]->pixels[0] == 0x48 && content->pending[0]->pixels[16] == 0x59);
  assert(original->pixels[0] == 0x37 && original->pixels.back() == 0x37);
  std::puts("PASS real wl_shm sparse damage copies 32 bytes, not a bounding frame");

  acknowledge();
  state.Reset();
  surface.source_x = 8;
  surface.source_y = 4;
  surface.source_w = 32;
  surface.source_h = 20;
  surface.destination_w = 16;
  surface.destination_h = 10;
  pixman_region32_union_rect(&state.damage, &state.damage, 2, 3, 2, 1);
  comp.CopyShmBuffer(&surface, resource, &state);
  const auto& patch = content->pending[0];
  assert(!patch->full && patch->rects.size() == 1 && patch->pixels.size() == 32);
  const auto& rect = patch->rects[0];
  assert(rect.x == 12 && rect.y == 10 && rect.width == 4 && rect.height == 2);
  std::puts("PASS viewport damage maps to a clipped buffer rectangle");

  acknowledge();
  state.Reset();
  // Large damage below an unchanged header uploads its bounding box, not the whole buffer.
  pixman_region32_union_rect(&state.buffer_damage, &state.buffer_damage, 0, 4, width, height - 4);
  comp.CopyShmBuffer(&surface, resource, &state);
  {
    assert(content->pending.size() == 1);
    const auto& large = content->pending[0];
    assert(!large->full && large->rects.size() == 1);
    const auto& r = large->rects[0];
    assert(r.x == 0 && r.y == 4 && r.width == width && r.height == height - 4);
    assert(large->pixels.size() == static_cast<size_t>(width) * (height - 4) * 4);
  }
  acknowledge();
  state.Reset();
  // More rectangles than one patch accepts collapse to their extents, not a full frame.
  for (int i = 0; i < 70; ++i) {
    pixman_region32_union_rect(&state.buffer_damage, &state.buffer_damage, (i % 10) * 4,
                               2 + (i / 10) * 3, 1, 1);
  }
  assert(pixman_region32_n_rects(&state.buffer_damage) == 70);
  comp.CopyShmBuffer(&surface, resource, &state);
  {
    assert(content->pending.size() == 1);
    const auto& many = content->pending[0];
    assert(!many->full && many->rects.size() == 1);
    const auto& r = many->rects[0];
    assert(r.x == 0 && r.y == 2 && r.width == 37 && r.height == 19);
    assert(many->pixels.size() == static_cast<size_t>(37) * 19 * 4);
  }
  acknowledge();
  state.Reset();
  pixman_region32_union_rect(&state.buffer_damage, &state.buffer_damage, 0, 0, width, height);
  comp.CopyShmBuffer(&surface, resource, &state);
  assert(content->pending.size() == 1 && content->pending[0]->full);
  std::puts("PASS large or complex damage uploads its bounding box; whole damage stays full");

  acknowledge();
  state.Reset();
  pixman_region32_union_rect(&state.buffer_damage, &state.buffer_damage, 0, 0, 1, 1);
  for (int i = 0; i < 300; ++i) {
    pixels[0] = static_cast<uint8_t>(i);
    comp.CopyShmBuffer(&surface, resource, &state);
    size_t pending_bytes = 0, pending_rects = 0;
    for (const auto& upload : content->pending) {
      pending_bytes += upload->pixels.size();
      pending_rects += upload->rects.size();
    }
    assert(pending_bytes <= bytes * 2 && pending_rects <= 128);
    assert(original->pixels[0] == 0x37);
  }
  std::puts("PASS hidden SHM backlog stays bounded without mutating retained uploads");

  {
    // Surface requests use the wire; only the parent's XDG role is an in-memory baseline.
    comp.view_w = width;
    comp.view_h = height;
    wl_surface* parent_proxy = wl_compositor_create_surface(globals.compositor);
    wl_surface* child_proxy = wl_compositor_create_surface(globals.compositor);
    wl_surface_attach(parent_proxy, buffer, 0, 0);
    wl_surface_commit(parent_proxy);
    roundtrip();
    auto server_surface = [&](wl_surface* proxy) {
      wl_resource* r = wl_client_get_object(
          server_client, wl_proxy_get_id(reinterpret_cast<wl_proxy*>(proxy)));
      assert(r);
      auto* s = wnv::SurfaceFromResource(r);
      assert(s && s->resource == r);
      return s;
    };
    auto* parent = server_surface(parent_proxy);
    auto* child = server_surface(child_proxy);
    const uint64_t child_id = child->id;
    wnv::XdgSurface xdg;
    xdg.comp = &comp;
    xdg.surface = parent;
    xdg.role = wnv::XdgRole::kToplevel;
    xdg.initial_commit = xdg.mapped = true;
    parent->role = wnv::SurfaceRole::kXdg;
    parent->xdg = &xdg;
    comp.toplevels.push_back(&xdg);
    assert(parent->has_content && parent->width() == width && parent->height() == height);

    auto publish_scheduled = [&] {
      // Only production handlers may schedule publication, or missing invalidation is masked.
      assert(comp.publish_idle != 0);
      const uint64_t seq = comp.published_seq;
      for (int i = 0; i < 8 && comp.publish_idle != 0; ++i)
        g_main_context_iteration(nullptr, FALSE);
      assert(comp.publish_idle == 0 && comp.published_seq == seq + 1);
      assert(comp.bridge->snapshot && comp.bridge->snapshot->seq == seq + 1);
      assert(!comp.scene_dirty);
    };
    auto hit = [&] {
      double x = -1, y = -1;
      auto* s = comp.SurfaceAt(5, 5, &x, &y);
      if (s) assert(x == 5 && y == 5);
      return s;
    };
    auto parent_only = [&] {
      assert(hit() == parent && !comp.scene_dirty);
      assert(comp.scene.size() == 1 && comp.scene[0].surface == parent);
      assert(parent->children.size() == 1 && parent->children[0] == nullptr);
      const auto& snap = comp.bridge->snapshot;
      assert(snap->items.size() == 1 && snap->items[0].surface_id == parent->id);
    };

    wl_subsurface* sub = wl_subcompositor_get_subsurface(
        globals.subcompositor, child_proxy, parent_proxy);
    wl_surface_attach(child_proxy, buffer, 0, 0);
    wl_surface_commit(child_proxy);
    wl_surface_commit(parent_proxy);
    roundtrip();
    assert(child->subsurface && child->subsurface->parent == parent);
    assert(child->has_content && !child->has_cached);
    const auto retained = child->shm;
    assert(retained);
    const uint64_t version = retained->version;
    auto child_present = [&] {
      assert(child->has_content && child->shm == retained && retained->version == version);
      assert(child->width() == width && child->height() == height);
      assert(hit() == child && !comp.scene_dirty);
      assert(comp.scene.size() == 2 && comp.scene[0].surface == parent);
      assert(comp.scene[1].surface == child);
      const auto& snap = comp.bridge->snapshot;
      assert(snap->items.size() == 2 && snap->items[0].surface_id == parent->id);
      const auto& item = snap->items[1];
      assert(item.surface_id == child_id && item.shm == retained && item.shm_version == version);
      assert(item.w == width && item.h == height);
    };
    publish_scheduled();
    child_present();  // Warm the hit cache with the child in it.
    const auto first = comp.bridge->snapshot;

    wl_subsurface_destroy(sub);
    roundtrip();
    assert(child->subsurface == nullptr && child->role == wnv::SurfaceRole::kNone);
    assert(child->has_content && child->shm == retained && retained->version == version);
    publish_scheduled();
    parent_only();  // Warm the cache again, now without the still-live child.
    const auto detached = comp.bridge->snapshot;
    const uint64_t before_recreate = comp.published_seq;

    sub = wl_subcompositor_get_subsurface(globals.subcompositor, child_proxy, parent_proxy);
    roundtrip();
    assert(server_surface(child_proxy) == child);
    assert(child->subsurface && child->subsurface->parent == parent);
    assert(parent->children.size() == 2 && parent->children[1] == child->subsurface);
    assert(comp.scene_dirty);
    assert(comp.publish_idle == 0 && comp.published_seq == before_recreate);
    assert(comp.bridge->snapshot == detached && comp.published_seq == detached->seq);
    // No buffer, damage or geometry change may incidentally invalidate the cache.
    wl_surface_commit(parent_proxy);
    roundtrip();
    assert(!parent->children_changed);
    publish_scheduled();
    assert(comp.published_seq == before_recreate + 1);
    child_present();
    const auto recreated = comp.bridge->snapshot;

    // Leave wl_subsurface alive to check it cannot retain a dead Surface pointer.
    wl_surface_destroy(child_proxy);
    roundtrip();
    assert(comp.surfaces.size() == 1 && comp.surfaces[0] == parent);
    wl_resource* sub_resource = wl_client_get_object(
        server_client, wl_proxy_get_id(reinterpret_cast<wl_proxy*>(sub)));
    assert(sub_resource);
    auto* detached_sub = static_cast<wnv::Subsurface*>(wl_resource_get_user_data(sub_resource));
    assert(detached_sub && !detached_sub->surface && !detached_sub->parent);
    publish_scheduled();
    parent_only();
    assert(first->items[1].surface_id == child_id && first->items[1].shm == retained);
    assert(recreated->items[1].shm == retained && recreated->items[1].shm_version == version);
    assert(!recreated->items[1].shm_uploads.empty() && !first->items[1].shm_uploads.empty());
    assert(recreated->items[1].shm_uploads[0] == first->items[1].shm_uploads[0]);

    wl_subsurface_destroy(sub);
    wl_surface_destroy(parent_proxy);
    roundtrip();
    assert(xdg.surface == nullptr && comp.surfaces.empty() && comp.toplevels.empty());
    publish_scheduled();
    assert(hit() == nullptr && comp.scene.empty() && comp.bridge->snapshot->items.empty());
    std::puts("PASS real subsurface destroy/recreate republishes retained child and clears dead hit entries");
  }

  wl_buffer_destroy(buffer);
  wl_shm_pool_destroy(pool);
  wl_shm_destroy(shm);
  wl_subcompositor_destroy(globals.subcompositor);
  wl_compositor_destroy(globals.compositor);
  wl_registry_destroy(registry);
  roundtrip();
  wl_display_disconnect(client);
  munmap(pixels, bytes);
  close(fd);
}
