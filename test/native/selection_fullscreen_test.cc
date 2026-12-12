#ifdef NDEBUG
#error "selection_fullscreen_test requires assertions"
#endif
#include <wayland-client.h>
#include <fcntl.h>
#include <glib.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "wnv_internal.h"
#include "xdg-shell-client-protocol.h"

namespace {

std::string ReadAll(int fd) {
  std::string out;
  char buffer[256];
  ssize_t n;
  while ((n = read(fd, buffer, sizeof(buffer))) > 0) out.append(buffer, static_cast<size_t>(n));
  return out;
}

struct Globals {
  wl_shm* shm = nullptr;
  wl_compositor* compositor = nullptr;
  wl_seat* seat = nullptr;
  wl_data_device_manager* manager = nullptr;
  xdg_wm_base* wm = nullptr;
};

struct Device {
  wl_data_offer* pending = nullptr;
  std::vector<std::string> pending_types;
  wl_data_offer* selection = nullptr;
  std::vector<std::string> selection_types;
  int selections = 0;
};

struct Source {
  std::string text;
  int sends = 0;
  bool cancelled = false;
};

struct Toplevel {
  uint32_t serial = 0;
  int configures = 0;
  int32_t width = -1, height = -1;
  bool fullscreen = false, maximized = false;
};

const wl_data_offer_listener kOfferListener = {
    [](void* data, wl_data_offer*, const char* mime) {
      static_cast<Device*>(data)->pending_types.emplace_back(mime);
    },
    [](void*, wl_data_offer*, uint32_t) {},
    [](void*, wl_data_offer*, uint32_t) {},
};

const wl_data_device_listener kDeviceListener = {
    [](void* data, wl_data_device*, wl_data_offer* offer) {
      auto* d = static_cast<Device*>(data);
      d->pending = offer;
      d->pending_types.clear();
      wl_data_offer_add_listener(offer, &kOfferListener, d);
    },
    [](void*, wl_data_device*, uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t, wl_data_offer*) {},
    [](void*, wl_data_device*) {},
    [](void*, wl_data_device*, uint32_t, wl_fixed_t, wl_fixed_t) {},
    [](void*, wl_data_device*) {},
    [](void* data, wl_data_device*, wl_data_offer* offer) {
      auto* d = static_cast<Device*>(data);
      if (d->selection != nullptr && d->selection != offer) wl_data_offer_destroy(d->selection);
      d->selection = offer;
      d->selection_types = offer != nullptr ? d->pending_types : std::vector<std::string>();
      d->selections++;
    },
};

const wl_data_source_listener kSourceListener = {
    [](void*, wl_data_source*, const char*) {},
    [](void* data, wl_data_source*, const char*, int32_t fd) {
      auto* s = static_cast<Source*>(data);
      s->sends++;
      assert(write(fd, s->text.data(), s->text.size()) == static_cast<ssize_t>(s->text.size()));
      close(fd);
    },
    [](void* data, wl_data_source*) { static_cast<Source*>(data)->cancelled = true; },
    [](void*, wl_data_source*) {},
    [](void*, wl_data_source*) {},
    [](void*, wl_data_source*, uint32_t) {},
};

const xdg_wm_base_listener kWmListener = {
    [](void*, xdg_wm_base* wm, uint32_t serial) { xdg_wm_base_pong(wm, serial); },
};

const xdg_surface_listener kXdgSurfaceListener = {
    [](void* data, xdg_surface*, uint32_t serial) { static_cast<Toplevel*>(data)->serial = serial; },
};

const xdg_toplevel_listener kToplevelListener = {
    [](void* data, xdg_toplevel*, int32_t w, int32_t h, wl_array* states) {
      auto* t = static_cast<Toplevel*>(data);
      t->configures++;
      t->width = w;
      t->height = h;
      t->fullscreen = t->maximized = false;
      for (auto* s = static_cast<uint32_t*>(states->data);
           reinterpret_cast<char*>(s) < static_cast<char*>(states->data) + states->size; ++s) {
        if (*s == XDG_TOPLEVEL_STATE_FULLSCREEN) t->fullscreen = true;
        if (*s == XDG_TOPLEVEL_STATE_MAXIMIZED) t->maximized = true;
      }
    },
    [](void*, xdg_toplevel*) {},
    [](void*, xdg_toplevel*, int32_t, int32_t) {},
    [](void*, xdg_toplevel*, wl_array*) {},
};

}  // namespace

int main() {
  wnv::CompositorConfig config;
  config.enable_dmabuf = false;
  config.socket_name = "wnv-selection-test";  // Never scan/clean the host's sockets.
  std::vector<std::vector<std::string>> selections;
  std::vector<wnv::CompositorEvent> events;
  wnv::CompositorCallbacks callbacks;
  callbacks.selection = [&](const std::vector<std::string>& types) { selections.push_back(types); };
  callbacks.event = [&](const wnv::CompositorEvent& ev) { events.push_back(ev); };
  wnv::CompositorImpl comp(config, std::move(callbacks));
  std::string error;
  if (!comp.Init(&error)) {
    std::fprintf(stderr, "Compositor init failed: %s\n", error.c_str());
    return 1;
  }
  comp.Resize(320, 200, 1.0);
  int sockets[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
  wl_client* server_client = wl_client_create(comp.display, sockets[0]);
  wl_display* client = wl_display_connect_to_fd(sockets[1]);
  assert(server_client && client);
  // Runs the client's roundtrip on a thread while the compositor (and GLib, for pipe reads)
  // is dispatched here.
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
      while (g_main_context_iteration(nullptr, FALSE)) {
      }
    }
    peer.join();
    return result;
  };
  auto pump_until = [&](const std::function<bool()>& ready) {
    for (int i = 0; i < 200 && !ready(); ++i) assert(roundtrip() >= 0);
    assert(ready());
  };

  Globals globals;
  wl_registry* registry = wl_display_get_registry(client);
  const wl_registry_listener listener = {
      [](void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t) {
        auto* g = static_cast<Globals*>(data);
        if (strcmp(interface, "wl_shm") == 0) {
          g->shm = static_cast<wl_shm*>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
        } else if (strcmp(interface, "wl_compositor") == 0) {
          g->compositor = static_cast<wl_compositor*>(
              wl_registry_bind(registry, name, &wl_compositor_interface, 4));
        } else if (strcmp(interface, "wl_seat") == 0) {
          g->seat = static_cast<wl_seat*>(wl_registry_bind(registry, name, &wl_seat_interface, 7));
        } else if (strcmp(interface, "wl_data_device_manager") == 0) {
          g->manager = static_cast<wl_data_device_manager*>(
              wl_registry_bind(registry, name, &wl_data_device_manager_interface, 3));
        } else if (strcmp(interface, "xdg_wm_base") == 0) {
          g->wm = static_cast<xdg_wm_base*>(
              wl_registry_bind(registry, name, &xdg_wm_base_interface, 5));
        }
      },
      [](void*, wl_registry*, uint32_t) {},
  };
  wl_registry_add_listener(registry, &listener, &globals);
  assert(roundtrip() >= 0);
  assert(globals.shm && globals.compositor && globals.seat && globals.manager && globals.wm);
  xdg_wm_base_add_listener(globals.wm, &kWmListener, nullptr);

  // A 4x4 buffer for mapping toplevels.
  constexpr int size = 4, bytes = size * size * 4;
  int memfd = memfd_create("wnv-selection-test", MFD_CLOEXEC);
  assert(memfd >= 0 && ftruncate(memfd, bytes) == 0);
  wl_shm_pool* pool = wl_shm_create_pool(globals.shm, memfd, bytes);
  wl_buffer* buffer =
      wl_shm_pool_create_buffer(pool, 0, size, size, size * 4, WL_SHM_FORMAT_ARGB8888);

  // ---- Selection ----
  Device device;
  wl_data_device* data_device = wl_data_device_manager_get_data_device(globals.manager, globals.seat);
  wl_data_device_add_listener(data_device, &kDeviceListener, &device);
  wl_surface* window = wl_compositor_create_surface(globals.compositor);
  assert(roundtrip() >= 0);
  wl_resource* window_resource = wl_client_get_object(
      server_client, wl_proxy_get_id(reinterpret_cast<wl_proxy*>(window)));
  assert(window_resource);
  comp.SetKeyboardFocus(wnv::SurfaceFromResource(window_resource));
  assert(roundtrip() >= 0);
  assert(device.selections == 1 && device.selection == nullptr);

  Source copied{"hello nested"};
  wl_data_source* source = wl_data_device_manager_create_data_source(globals.manager);
  wl_data_source_add_listener(source, &kSourceListener, &copied);
  wl_data_source_offer(source, "text/plain;charset=utf-8");
  wl_data_source_offer(source, "UTF8_STRING");
  wl_data_device_set_selection(data_device, source, 0);
  assert(roundtrip() >= 0);
  assert(selections.size() == 1 && selections[0].size() == 2);
  assert(selections[0][0] == "text/plain;charset=utf-8" && selections[0][1] == "UTF8_STRING");
  assert(comp.selection != nullptr && !comp.selection->host());
  std::puts("PASS a client selection is reported with its MIME types");

  int reads = 0;
  bool read_ok = false;
  std::string read_data;
  comp.ReadSelection("UTF8_STRING", [&](bool ok, std::string data) {
    reads++;
    read_ok = ok;
    read_data = std::move(data);
  });
  pump_until([&] { return reads == 1; });
  assert(read_ok && read_data == "hello nested" && copied.sends == 1);
  assert(comp.selection_reads.empty());
  comp.ReadSelection("image/png", [&](bool ok, std::string data) {
    reads++;
    read_ok = ok;
    read_data = std::move(data);
  });
  assert(reads == 1);  // answered asynchronously
  pump_until([&] { return reads == 2; });
  assert(!read_ok && read_data.empty() && copied.sends == 1);
  std::puts("PASS the host reads the client selection, only in offered types");

  int pipe_fds[2];
  assert(pipe2(pipe_fds, O_CLOEXEC) == 0);

  std::vector<std::string> host_sends;
  comp.SetHostSelection({"text/plain;charset=utf-8", "text/plain"},
                        [&](const std::string& mime, int fd) {
                          host_sends.push_back(mime);
                          const std::string text = "from host";
                          assert(write(fd, text.data(), text.size()) ==
                                 static_cast<ssize_t>(text.size()));
                          close(fd);
                        });
  pump_until([&] { return copied.cancelled; });
  assert(selections.size() == 1);  // host selections are not reported back
  assert(comp.selection != nullptr && comp.selection->host());
  assert(device.selection != nullptr && device.selection_types.size() == 2);
  assert(device.selection_types[0] == "text/plain;charset=utf-8");
  wl_data_offer_receive(device.selection, "text/plain", pipe_fds[1]);
  close(pipe_fds[1]);
  assert(roundtrip() >= 0);
  assert(host_sends.size() == 1 && host_sends[0] == "text/plain");
  assert(ReadAll(pipe_fds[0]) == "from host");
  close(pipe_fds[0]);
  assert(pipe2(pipe_fds, O_CLOEXEC) == 0);
  wl_data_offer_receive(device.selection, "image/png", pipe_fds[1]);
  close(pipe_fds[1]);
  assert(roundtrip() >= 0);
  assert(host_sends.size() == 1 && ReadAll(pipe_fds[0]).empty());
  close(pipe_fds[0]);
  std::puts("PASS a host selection is offered to the client and written by the host");

  const int before = device.selections;
  comp.SetHostSelection({}, nullptr);
  assert(roundtrip() >= 0);
  assert(device.selections == before + 1 && device.selection == nullptr);
  assert(comp.selection == nullptr && selections.size() == 2 && selections[1].empty());
  std::puts("PASS withdrawing the host selection clears the client's");

  Source second{"second"};
  wl_data_source* source2 = wl_data_device_manager_create_data_source(globals.manager);
  wl_data_source_add_listener(source2, &kSourceListener, &second);
  wl_data_source_offer(source2, "text/plain");
  wl_data_device_set_selection(data_device, source2, 0);
  assert(roundtrip() >= 0);
  assert(selections.size() == 3 && selections[2].size() == 1);
  comp.SetHostSelection({}, nullptr);  // only withdraws a host selection
  assert(comp.selection != nullptr && !comp.selection->host());
  wl_data_source_destroy(source2);
  assert(roundtrip() >= 0);
  assert(comp.selection == nullptr && selections.size() == 4 && selections[3].empty());
  std::puts("PASS destroying the selection source is reported as a cleared selection");

  // ---- Fullscreen ----
  auto map = [&](wl_surface* surface, xdg_surface* xs, Toplevel& t) {
    wl_surface_commit(surface);
    pump_until([&] { return t.configures > 0 && t.serial != 0; });
    xdg_surface_ack_configure(xs, t.serial);
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, size, size);
    wl_surface_commit(surface);
    assert(roundtrip() >= 0);
  };
  auto count = [&](wnv::CompositorEvent::Type type) {
    int n = 0;
    for (const auto& ev : events) n += ev.type == type;
    return n;
  };
  using Type = wnv::CompositorEvent::Type;

  Toplevel first;
  xdg_surface* first_xdg = xdg_wm_base_get_xdg_surface(globals.wm, window);
  xdg_surface_add_listener(first_xdg, &kXdgSurfaceListener, &first);
  xdg_toplevel* first_toplevel = xdg_surface_get_toplevel(first_xdg);
  xdg_toplevel_add_listener(first_toplevel, &kToplevelListener, &first);
  map(window, first_xdg, first);
  assert(first.maximized && !first.fullscreen && first.width == 320 && first.height == 200);
  assert(count(Type::kToplevelMapped) == 1 && !events.back().fullscreen);

  events.clear();
  int configures = first.configures;
  xdg_toplevel_set_fullscreen(first_toplevel, nullptr);
  assert(roundtrip() >= 0);
  assert(first.configures == configures + 1 && first.fullscreen && !first.maximized);
  assert(first.width == 320 && first.height == 200);
  assert(events.size() == 1 && events[0].type == Type::kToplevelFullscreen);
  assert(events[0].fullscreen && events[0].toplevel_id != 0);
  xdg_toplevel_set_fullscreen(first_toplevel, nullptr);
  assert(roundtrip() >= 0);
  assert(first.configures == configures + 2 && first.fullscreen);  // always answered
  assert(events.size() == 1);
  std::puts("PASS a fullscreen request is granted at the view size and reported");

  comp.Resize(400, 300, 1.0);
  assert(roundtrip() >= 0);
  assert(first.fullscreen && first.width == 400 && first.height == 300);
  xdg_toplevel_unset_fullscreen(first_toplevel);
  assert(roundtrip() >= 0);
  assert(!first.fullscreen && first.maximized && first.width == 400);
  assert(events.size() == 2 && events[1].type == Type::kToplevelFullscreen);
  assert(!events[1].fullscreen);
  std::puts("PASS leaving fullscreen restores the window mode");

  Toplevel early;
  wl_surface* early_surface = wl_compositor_create_surface(globals.compositor);
  xdg_surface* early_xdg = xdg_wm_base_get_xdg_surface(globals.wm, early_surface);
  xdg_surface_add_listener(early_xdg, &kXdgSurfaceListener, &early);
  xdg_toplevel* early_toplevel = xdg_surface_get_toplevel(early_xdg);
  xdg_toplevel_add_listener(early_toplevel, &kToplevelListener, &early);
  xdg_toplevel_set_fullscreen(early_toplevel, nullptr);
  assert(roundtrip() >= 0);
  assert(early.configures == 0);  // the initial configure waits for the initial commit
  events.clear();
  map(early_surface, early_xdg, early);
  assert(early.fullscreen && early.width == 400 && early.height == 300);
  assert(count(Type::kToplevelMapped) == 1 && count(Type::kToplevelFullscreen) == 0);
  for (const auto& ev : events) {
    if (ev.type == Type::kToplevelMapped) assert(ev.fullscreen);
  }
  std::puts("PASS a fullscreen request before mapping is honoured by the first configure");

  // A pending read is dropped silently when the compositor is destroyed.
  Source silent{""};
  wl_data_source* source3 = wl_data_device_manager_create_data_source(globals.manager);
  wl_data_source_add_listener(source3, &kSourceListener, &silent);
  wl_data_source_offer(source3, "text/plain");
  wl_data_device_set_selection(data_device, source3, 0);
  assert(roundtrip() >= 0);
  bool called = false;
  comp.ReadSelection("text/plain", [&](bool, std::string) { called = true; });
  assert(comp.selection_reads.size() == 1);
  comp.DestroyDataDevice();
  assert(comp.selection_reads.empty() && comp.selection == nullptr && !called);
  std::puts("PASS pending reads are dropped when the data device goes away");

  wl_display_disconnect(client);
  close(memfd);
}
