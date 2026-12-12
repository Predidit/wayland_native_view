#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>

#include "wnv_internal.h"

namespace wnv {

// Remove dead owners' sockets only when their lock is absent or acquired.
static void CleanStaleSockets(const char* runtime_dir) {
  DIR* dir = opendir(runtime_dir);
  if (dir == nullptr) return;
  while (struct dirent* ent = readdir(dir)) {
    const char* name = ent->d_name;
    if (strncmp(name, "wnv-", 4) != 0) continue;
    char* end = nullptr;
    long pid = strtol(name + 4, &end, 10);
    if (end == name + 4 || *end != '-' || pid <= 0) continue;
    const char* rest = end + 1;
    if (*rest == '\0' || strchr(rest, '.') != nullptr) continue;
    if (pid == getpid()) continue;
    if (kill(static_cast<pid_t>(pid), 0) == 0 || errno != ESRCH) continue;
    std::string sock = std::string(runtime_dir) + "/" + name;
    std::string lock = sock + ".lock";
    int fd = open(lock.c_str(), O_RDWR | O_CLOEXEC);
    if (fd >= 0) {
      if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
        unlink(sock.c_str());
        unlink(lock.c_str());
      }
      close(fd);
    } else if (errno == ENOENT) {
      unlink(sock.c_str());
    }
  }
  closedir(dir);
}

uint32_t NowMs() {
  return static_cast<uint32_t>(g_get_monotonic_time() / 1000);
}

int CreateSealedMemfd(const char* name, const void* data, size_t size) {
  int fd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
  if (fd < 0) return -1;
  const uint8_t* p = static_cast<const uint8_t*>(data);
  size_t left = size;
  while (left > 0) {
    ssize_t n = write(fd, p, left);
    if (n < 0) {
      if (errno == EINTR) continue;
      close(fd);
      return -1;
    }
    p += n;
    left -= static_cast<size_t>(n);
  }
  fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
  return fd;
}

ShmContent::~ShmContent() {
  if (tex != 0 && graveyard) {
    std::lock_guard<std::mutex> lock(graveyard->mu);
    graveyard->textures.push_back(tex);
  }
}

DmabufContent::~DmabufContent() {
  for (int i = 0; i < 4; i++) {
    if (attribs.fd[i] >= 0) close(attribs.fd[i]);
  }
  if (graveyard && (tex != 0 || image != EGL_NO_IMAGE_KHR)) {
    std::lock_guard<std::mutex> lock(graveyard->mu);
    if (tex != 0) graveyard->textures.push_back(tex);
    if (image != EGL_NO_IMAGE_KHR) graveyard->images.push_back({image_display, image});
  }
}

// Coalesces cross-thread notifications into one main-loop dispatch per flag.
template <typename F>
static void PostToOwner(const std::shared_ptr<RenderBridge>& bridge, std::atomic<bool>* pending,
                        F handler) {
  if (pending->exchange(true)) return;
  struct Task {
    std::shared_ptr<RenderBridge> bridge;
    std::atomic<bool>* pending;
    F handler;
  };
  // Always queue: g_main_context_invoke could run the handler on this thread if it acquires
  // the context.
  GSource* source = g_idle_source_new();
  g_source_set_priority(source, G_PRIORITY_DEFAULT);
  g_source_set_callback(
      source,
      [](gpointer data) -> gboolean {
        auto* task = static_cast<Task*>(data);
        task->pending->store(false);
        if (task->bridge->owner != nullptr) task->handler(task->bridge->owner);
        return G_SOURCE_REMOVE;
      },
      new Task{bridge, pending, std::move(handler)},
      [](gpointer data) { delete static_cast<Task*>(data); });
  g_source_attach(source, nullptr);
  g_source_unref(source);
}

void RenderBridge::NotifyPresented(uint64_t seq) {
  uint64_t prev = presented_seq.load();
  while (seq > prev && !presented_seq.compare_exchange_weak(prev, seq)) {
  }
  PostToOwner(shared_from_this(), &presented_pending, [this](CompositorImpl* owner) {
    owner->OnPresented(presented_seq.load());
  });
}

void RenderBridge::NotifyRendered() {
  PostToOwner(shared_from_this(), &rendered_pending,
              [](CompositorImpl* owner) { owner->OnRendered(); });
}

Box XdgSurface::EffectiveGeometry() const {
  if (has_geometry) return geometry;
  Box b;
  if (surface != nullptr) {
    b.width = surface->width();
    b.height = surface->height();
  }
  return b;
}

static void OnStateBufferDestroyed(wl_listener* listener, void* data) {
  SurfaceState* state = ListenerOwner<SurfaceState>(listener);
  state->buffer = nullptr;
  wl_list_remove(&listener->link);
  wl_list_init(&listener->link);
}

SurfaceState::SurfaceState() {
  pixman_region32_init(&damage);
  pixman_region32_init(&buffer_damage);
  pixman_region32_init(&opaque);
  pixman_region32_init(&input);
  wl_list_init(&frame_callbacks);
  buffer_destroy.owner = this;
  buffer_destroy.listener.notify = OnStateBufferDestroyed;
  wl_list_init(&buffer_destroy.listener.link);
}

SurfaceState::~SurfaceState() {
  wl_list_remove(&buffer_destroy.listener.link);
  pixman_region32_fini(&damage);
  pixman_region32_fini(&buffer_damage);
  pixman_region32_fini(&opaque);
  pixman_region32_fini(&input);
  FrameCallback* fc;
  FrameCallback* tmp;
  wl_list_for_each_safe(fc, tmp, &frame_callbacks, link) {
    wl_resource_destroy(fc->resource);
  }
}

void SurfaceState::SetBuffer(wl_resource* b) {
  wl_list_remove(&buffer_destroy.listener.link);
  wl_list_init(&buffer_destroy.listener.link);
  buffer = b;
  if (b != nullptr) wl_resource_add_destroy_listener(b, &buffer_destroy.listener);
}

void SurfaceState::Reset() {
  attached = false;
  SetBuffer(nullptr);
  dx = dy = 0;
  has_scale = false;
  pixman_region32_clear(&damage);
  pixman_region32_clear(&buffer_damage);
  has_opaque = false;
  has_input = false;
  has_viewport_source = false;
  has_viewport_destination = false;
}

void SurfaceState::MergeFrom(SurfaceState* other) {
  if (other->attached) {
    attached = true;
    SetBuffer(other->buffer);
  }
  dx += other->dx;  // wl_surface.offset may come without an attach
  dy += other->dy;
  if (other->has_scale) {
    has_scale = true;
    scale = other->scale;
  }
  pixman_region32_union(&damage, &damage, &other->damage);
  pixman_region32_union(&buffer_damage, &buffer_damage, &other->buffer_damage);
  if (other->has_opaque) {
    has_opaque = true;
    pixman_region32_copy(&opaque, &other->opaque);
  }
  if (other->has_input) {
    has_input = true;
    input_infinite = other->input_infinite;
    pixman_region32_copy(&input, &other->input);
  }
  if (other->has_viewport_source) {
    has_viewport_source = true;
    source_x = other->source_x;
    source_y = other->source_y;
    source_w = other->source_w;
    source_h = other->source_h;
  }
  if (other->has_viewport_destination) {
    has_viewport_destination = true;
    destination_w = other->destination_w;
    destination_h = other->destination_h;
  }
  wl_list_insert_list(frame_callbacks.prev, &other->frame_callbacks);
  wl_list_init(&other->frame_callbacks);
  other->Reset();
}

struct WaylandSource {
  GSource base;
  CompositorImpl* comp;
  gpointer fd_tag;
};

static gboolean SourcePrepare(GSource* base, gint* timeout) {
  auto* src = reinterpret_cast<WaylandSource*>(base);
  // Flush before GLib blocks; callbacks can queue events without Wayland input.
  wl_display_flush_clients(src->comp->display);
  *timeout = -1;
  return FALSE;
}

static gboolean SourceCheck(GSource* base) {
  auto* src = reinterpret_cast<WaylandSource*>(base);
  return g_source_query_unix_fd(base, src->fd_tag) != 0;
}

static gboolean SourceDispatch(GSource* base, GSourceFunc, gpointer) {
  auto* src = reinterpret_cast<WaylandSource*>(base);
  wl_event_loop_dispatch(src->comp->loop, 0);
  wl_display_flush_clients(src->comp->display);
  return G_SOURCE_CONTINUE;
}

static GSourceFuncs kWaylandSourceFuncs = {
    SourcePrepare, SourceCheck, SourceDispatch, nullptr, nullptr, nullptr,
};

static void RegionDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

static void RegionAdd(wl_client*, wl_resource* r, int32_t x, int32_t y,
                      int32_t w, int32_t h) {
  auto* region = static_cast<Region*>(wl_resource_get_user_data(r));
  if (w <= 0 || h <= 0) return;
  pixman_region32_union_rect(&region->region, &region->region, x, y,
                             static_cast<uint32_t>(w), static_cast<uint32_t>(h));
}

static void RegionSubtract(wl_client*, wl_resource* r, int32_t x, int32_t y,
                           int32_t w, int32_t h) {
  auto* region = static_cast<Region*>(wl_resource_get_user_data(r));
  if (w <= 0 || h <= 0) return;
  pixman_region32_t rect;
  pixman_region32_init_rect(&rect, x, y, static_cast<uint32_t>(w),
                            static_cast<uint32_t>(h));
  pixman_region32_subtract(&region->region, &region->region, &rect);
  pixman_region32_fini(&rect);
}

static const struct wl_region_interface kRegionImpl = {
    RegionDestroy,
    RegionAdd,
    RegionSubtract,
};

static void RegionResourceDestroyed(wl_resource* r) {
  auto* region = static_cast<Region*>(wl_resource_get_user_data(r));
  pixman_region32_fini(&region->region);
  delete region;
}

Surface* SurfaceFromResource(wl_resource* r) {
  return static_cast<Surface*>(wl_resource_get_user_data(r));
}

static void SurfaceDestroyRequest(wl_client*, wl_resource* r) {
  wl_resource_destroy(r);
}

static void SurfaceAttach(wl_client*, wl_resource* r, wl_resource* buffer,
                          int32_t x, int32_t y) {
  Surface* s = SurfaceFromResource(r);
  const bool has_offset_request =
      wl_resource_get_version(r) >= WL_SURFACE_OFFSET_SINCE_VERSION;
  if (has_offset_request && (x != 0 || y != 0)) {
    wl_resource_post_error(r, WL_SURFACE_ERROR_INVALID_OFFSET,
                           "attach offset must be zero, use wl_surface.offset");
    return;
  }
  s->pending.attached = true;
  s->pending.SetBuffer(buffer);
  if (!has_offset_request) {
    s->pending.dx = x;
    s->pending.dy = y;
  }
}

static void SurfaceDamage(wl_client*, wl_resource* r, int32_t x, int32_t y,
                          int32_t w, int32_t h) {
  Surface* s = SurfaceFromResource(r);
  if (w <= 0 || h <= 0) return;
  pixman_region32_union_rect(&s->pending.damage, &s->pending.damage, x, y,
                             static_cast<uint32_t>(w), static_cast<uint32_t>(h));
}

static void FrameCallbackDestroyed(wl_resource* r) {
  auto* fc = static_cast<FrameCallback*>(wl_resource_get_user_data(r));
  wl_list_remove(&fc->link);
  delete fc;
}

static void SurfaceFrame(wl_client* client, wl_resource* r, uint32_t id) {
  Surface* s = SurfaceFromResource(r);
  wl_resource* cb = wl_resource_create(client, &wl_callback_interface, 1, id);
  if (cb == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  auto* fc = new FrameCallback();
  fc->resource = cb;
  wl_list_insert(s->pending.frame_callbacks.prev, &fc->link);
  wl_resource_set_implementation(cb, nullptr, fc, FrameCallbackDestroyed);
}

static void SurfaceSetOpaqueRegion(wl_client*, wl_resource* r,
                                    wl_resource* region_resource) {
  Surface* s = SurfaceFromResource(r);
  s->pending.has_opaque = true;
  if (region_resource == nullptr) {
    pixman_region32_clear(&s->pending.opaque);
  } else {
    auto* region = static_cast<Region*>(wl_resource_get_user_data(region_resource));
    pixman_region32_copy(&s->pending.opaque, &region->region);
  }
}

static void SurfaceSetInputRegion(wl_client*, wl_resource* r,
                                  wl_resource* region_resource) {
  Surface* s = SurfaceFromResource(r);
  s->pending.has_input = true;
  if (region_resource == nullptr) {
    s->pending.input_infinite = true;
    pixman_region32_clear(&s->pending.input);
  } else {
    auto* region = static_cast<Region*>(wl_resource_get_user_data(region_resource));
    s->pending.input_infinite = false;
    pixman_region32_copy(&s->pending.input, &region->region);
  }
}

static void SurfaceCommit(wl_client*, wl_resource* r) {
  Surface* s = SurfaceFromResource(r);
  s->comp->CommitSurface(s);
}

static void SurfaceSetBufferTransform(wl_client*, wl_resource* r,
                                      int32_t transform) {
  if (transform < 0 || transform > WL_OUTPUT_TRANSFORM_FLIPPED_270) {
    wl_resource_post_error(r, WL_SURFACE_ERROR_INVALID_TRANSFORM,
                           "invalid transform %d", transform);
  }
  // Non-normal buffer transforms are not supported by the renderer.
}

static void SurfaceSetBufferScale(wl_client*, wl_resource* r, int32_t scale) {
  if (scale < 1) {
    wl_resource_post_error(r, WL_SURFACE_ERROR_INVALID_SCALE,
                           "invalid scale %d", scale);
    return;
  }
  Surface* s = SurfaceFromResource(r);
  s->pending.has_scale = true;
  s->pending.scale = scale;
}

static void SurfaceDamageBuffer(wl_client*, wl_resource* r, int32_t x,
                                int32_t y, int32_t w, int32_t h) {
  Surface* s = SurfaceFromResource(r);
  if (w <= 0 || h <= 0) return;
  pixman_region32_union_rect(&s->pending.buffer_damage, &s->pending.buffer_damage,
                             x, y, static_cast<uint32_t>(w),
                             static_cast<uint32_t>(h));
}

static void SurfaceOffset(wl_client*, wl_resource* r, int32_t x, int32_t y) {
  Surface* s = SurfaceFromResource(r);
  s->pending.dx = x;
  s->pending.dy = y;
}

static const struct wl_surface_interface kSurfaceImpl = {
    SurfaceDestroyRequest,
    SurfaceAttach,
    SurfaceDamage,
    SurfaceFrame,
    SurfaceSetOpaqueRegion,
    SurfaceSetInputRegion,
    SurfaceCommit,
    SurfaceSetBufferTransform,
    SurfaceSetBufferScale,
    SurfaceDamageBuffer,
    SurfaceOffset,
};

static void SurfaceResourceDestroyed(wl_resource* r) {
  Surface* s = SurfaceFromResource(r);
  s->comp->DestroySurface(s);
}

static void CompositorCreateSurface(wl_client* client, wl_resource* r,
                                    uint32_t id) {
  auto* comp = static_cast<CompositorImpl*>(wl_resource_get_user_data(r));
  wl_resource* res = wl_resource_create(client, &wl_surface_interface,
                                        wl_resource_get_version(r), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  auto* s = new Surface();
  s->comp = comp;
  s->resource = res;
  s->client = client;
  s->id = comp->next_object_id++;
  pixman_region32_init(&s->input);
  pixman_region32_init(&s->opaque);
  s->children.push_back(nullptr);  // the surface itself
  comp->surfaces.push_back(s);
  wl_resource_set_implementation(res, &kSurfaceImpl, s, SurfaceResourceDestroyed);
  if (wl_resource_get_version(res) >= WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION) {
    wl_surface_send_preferred_buffer_scale(res, comp->output_scale);
    wl_surface_send_preferred_buffer_transform(res, WL_OUTPUT_TRANSFORM_NORMAL);
  }
}

static void CompositorCreateRegion(wl_client* client, wl_resource* r,
                                   uint32_t id) {
  wl_resource* res = wl_resource_create(client, &wl_region_interface, 1, id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  auto* region = new Region();
  pixman_region32_init(&region->region);
  wl_resource_set_implementation(res, &kRegionImpl, region, RegionResourceDestroyed);
}

static const struct wl_compositor_interface kCompositorImpl = {
    CompositorCreateSurface,
    CompositorCreateRegion,
};

static void CompositorBind(wl_client* client, void* data, uint32_t version,
                           uint32_t id) {
  wl_resource* r = wl_resource_create(
      client, &wl_compositor_interface,
      static_cast<int>(std::min<uint32_t>(version, kCompositorVersion)), id);
  if (r == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(r, &kCompositorImpl, data, nullptr);
}

static Subsurface* SubsurfaceFromResource(wl_resource* r) {
  return static_cast<Subsurface*>(wl_resource_get_user_data(r));
}

static void SubsurfaceDestroyRequest(wl_client*, wl_resource* r) {
  wl_resource_destroy(r);
}

static void SubsurfaceSetPosition(wl_client*, wl_resource* r, int32_t x,
                                  int32_t y) {
  Subsurface* sub = SubsurfaceFromResource(r);
  if (sub == nullptr) return;
  sub->pending_x = x;
  sub->pending_y = y;
  sub->position_pending = true;
}

static int ChildIndex(Surface* parent, Surface* sibling) {
  for (size_t i = 0; i < parent->children.size(); i++) {
    Subsurface* c = parent->children[i];
    if (c == nullptr ? sibling == parent : c->surface == sibling) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

static void SubsurfacePlace(wl_resource* r, wl_resource* sibling_resource,
                            bool above) {
  Subsurface* sub = SubsurfaceFromResource(r);
  if (sub == nullptr || sub->parent == nullptr) return;
  Surface* parent = sub->parent;
  Surface* sibling = SurfaceFromResource(sibling_resource);
  if (sibling == sub->surface) {
    wl_resource_post_error(r, WL_SUBSURFACE_ERROR_BAD_SURFACE,
                           "cannot place a subsurface relative to itself");
    return;
  }
  auto& kids = parent->children;
  auto self_it = std::find(kids.begin(), kids.end(), sub);
  if (self_it == kids.end()) return;
  kids.erase(self_it);
  int idx = ChildIndex(parent, sibling);
  if (idx < 0) {
    kids.push_back(sub);
    wl_resource_post_error(r, WL_SUBSURFACE_ERROR_BAD_SURFACE,
                           "sibling is not a sibling or the parent");
    return;
  }
  kids.insert(kids.begin() + idx + (above ? 1 : 0), sub);
  sub->surface->comp->ScheduleRepaint();
}

static void SubsurfacePlaceAbove(wl_client*, wl_resource* r, wl_resource* sibling) {
  SubsurfacePlace(r, sibling, true);
}

static void SubsurfacePlaceBelow(wl_client*, wl_resource* r, wl_resource* sibling) {
  SubsurfacePlace(r, sibling, false);
}

static void SubsurfaceSetSync(wl_client*, wl_resource* r) {
  Subsurface* sub = SubsurfaceFromResource(r);
  if (sub != nullptr) sub->synchronized = true;
}

static void SubsurfaceSetDesync(wl_client*, wl_resource* r) {
  Subsurface* sub = SubsurfaceFromResource(r);
  if (sub == nullptr) return;
  sub->synchronized = false;
  Surface* s = sub->surface;
  if (s != nullptr && s->has_cached && !s->comp->IsSynchronized(sub)) {
    s->has_cached = false;
    s->comp->ApplySurfaceState(s, &s->cached);
  }
}

static const struct wl_subsurface_interface kSubsurfaceImpl = {
    SubsurfaceDestroyRequest, SubsurfaceSetPosition, SubsurfacePlaceAbove,
    SubsurfacePlaceBelow,     SubsurfaceSetSync,     SubsurfaceSetDesync,
};

static void DetachSubsurface(Subsurface* sub) {
  if (sub->parent != nullptr) {
    auto& kids = sub->parent->children;
    kids.erase(std::remove(kids.begin(), kids.end(), sub), kids.end());
    sub->parent->comp->ScheduleRepaint();
    sub->parent = nullptr;
  }
  if (sub->surface != nullptr) {
    sub->surface->subsurface = nullptr;
    sub->surface->role = SurfaceRole::kNone;
    sub->surface = nullptr;
  }
}

static void SubsurfaceResourceDestroyed(wl_resource* r) {
  Subsurface* sub = SubsurfaceFromResource(r);
  if (sub == nullptr) return;
  DetachSubsurface(sub);
  delete sub;
}

static void SubcompositorDestroy(wl_client*, wl_resource* r) {
  wl_resource_destroy(r);
}

static void SubcompositorGetSubsurface(wl_client* client, wl_resource* r,
                                       uint32_t id, wl_resource* surface_res,
                                       wl_resource* parent_res) {
  Surface* s = SurfaceFromResource(surface_res);
  Surface* parent = SurfaceFromResource(parent_res);
  if (s == parent) {
    wl_resource_post_error(r, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                           "a surface cannot be its own parent");
    return;
  }
  if (s->subsurface != nullptr ||
      (s->role != SurfaceRole::kNone && s->role != SurfaceRole::kSubsurface)) {
    wl_resource_post_error(r, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                           "surface already has a role");
    return;
  }
  for (Surface* p = parent; p != nullptr;
       p = p->subsurface ? p->subsurface->parent : nullptr) {
    if (p == s) {
      wl_resource_post_error(r, WL_SUBCOMPOSITOR_ERROR_BAD_PARENT,
                             "parent is a descendant of the surface");
      return;
    }
  }
  wl_resource* res = wl_resource_create(client, &wl_subsurface_interface,
                                        wl_resource_get_version(r), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  auto* sub = new Subsurface();
  sub->surface = s;
  sub->parent = parent;
  s->role = SurfaceRole::kSubsurface;
  s->subsurface = sub;
  parent->children.push_back(sub);
  parent->children_changed = true;
  s->comp->scene_dirty = true;
  wl_resource_set_implementation(res, &kSubsurfaceImpl, sub,
                                 SubsurfaceResourceDestroyed);
}

static const struct wl_subcompositor_interface kSubcompositorImpl = {
    SubcompositorDestroy,
    SubcompositorGetSubsurface,
};

static void SubcompositorBind(wl_client* client, void* data, uint32_t version,
                              uint32_t id) {
  wl_resource* r = wl_resource_create(
      client, &wl_subcompositor_interface,
      static_cast<int>(std::min<uint32_t>(version, kSubcompositorVersion)), id);
  if (r == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(r, &kSubcompositorImpl, data, nullptr);
}

static void OutputRelease(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

static const struct wl_output_interface kOutputImpl = {OutputRelease};

static void OutputResourceDestroyed(wl_resource* r) {
  wl_list_remove(wl_resource_get_link(r));
}

int CompositorImpl::OutputPixelWidth() const {
  double w = view_w > 0 ? view_w : 1280;
  return std::max(1, static_cast<int>(std::lround(w * dpr)));
}

int CompositorImpl::OutputPixelHeight() const {
  double h = view_h > 0 ? view_h : 720;
  return std::max(1, static_cast<int>(std::lround(h * dpr)));
}

void CompositorImpl::SendOutputInfo(wl_resource* output) {
  int version = wl_resource_get_version(output);
  double lw = view_w > 0 ? view_w : 1280;
  double lh = view_h > 0 ? view_h : 720;
  int mm_w = static_cast<int>(lw * 25.4 / 96.0);
  int mm_h = static_cast<int>(lh * 25.4 / 96.0);
  wl_output_send_geometry(output, 0, 0, mm_w, mm_h, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                          "Flutter", "WaylandNativeView",
                          WL_OUTPUT_TRANSFORM_NORMAL);
  wl_output_send_mode(output, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                      std::max(1, static_cast<int>(std::lround(lw * output_scale))),
                      std::max(1, static_cast<int>(std::lround(lh * output_scale))),
                      60000);
  if (version >= WL_OUTPUT_SCALE_SINCE_VERSION) {
    wl_output_send_scale(output, output_scale);
  }
  if (version >= WL_OUTPUT_DONE_SINCE_VERSION) wl_output_send_done(output);
}

void CompositorImpl::BroadcastOutputInfo() {
  wl_resource* r;
  wl_resource_for_each(r, &output_resources) { SendOutputInfo(r); }
  for (Surface* s : surfaces) {
    if (wl_resource_get_version(s->resource) >=
        WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION) {
      wl_surface_send_preferred_buffer_scale(s->resource, output_scale);
    }
  }
}

static void OutputBind(wl_client* client, void* data, uint32_t version,
                       uint32_t id) {
  auto* comp = static_cast<CompositorImpl*>(data);
  wl_resource* r = wl_resource_create(
      client, &wl_output_interface,
      static_cast<int>(std::min<uint32_t>(version, kOutputVersion)), id);
  if (r == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(r, &kOutputImpl, comp, OutputResourceDestroyed);
  wl_list_insert(&comp->output_resources, wl_resource_get_link(r));
  if (wl_resource_get_version(r) >= WL_OUTPUT_NAME_SINCE_VERSION) {
    wl_output_send_name(r, comp->socket_name.c_str());
    wl_output_send_description(r, "Flutter WaylandNativeView");
  }
  comp->SendOutputInfo(r);
  for (Surface* s : comp->surfaces) {
    if (s->client == client && s->entered_output) {
      wl_surface_send_enter(s->resource, r);
    }
  }
}

void CompositorImpl::SendSurfaceEnter(Surface* s) {
  if (s->entered_output) return;
  s->entered_output = true;
  wl_resource* r;
  wl_resource_for_each(r, &output_resources) {
    if (wl_resource_get_client(r) == s->client) wl_surface_send_enter(s->resource, r);
  }
}

struct ClientInfo {
  OwnedListener destroy;
  CompositorImpl* comp;
  int64_t pid;
};

static void OnClientDestroyed(wl_listener* l, void*) {
  ClientInfo* info = ListenerOwner<ClientInfo>(l);
  wl_list_remove(&l->link);
  CompositorImpl* comp = info->comp;
  if (!comp->destroying && comp->callbacks.event) {
    CompositorEvent ev;
    ev.type = CompositorEvent::Type::kClientDisconnected;
    ev.pid = info->pid;
    comp->callbacks.event(ev);
  }
  delete info;
}

static void OnClientCreated(wl_listener* l, void* data) {
  CompositorImpl* comp = ListenerOwner<CompositorImpl>(l);
  auto* client = static_cast<wl_client*>(data);
  pid_t pid = 0;
  uid_t uid;
  gid_t gid;
  wl_client_get_credentials(client, &pid, &uid, &gid);
  auto* info = new ClientInfo();
  info->comp = comp;
  info->pid = pid;
  info->destroy.owner = info;
  info->destroy.listener.notify = OnClientDestroyed;
  wl_client_add_destroy_listener(client, &info->destroy.listener);
  if (comp->callbacks.event) {
    CompositorEvent ev;
    ev.type = CompositorEvent::Type::kClientConnected;
    ev.pid = pid;
    comp->callbacks.event(ev);
  }
}

CompositorImpl::CompositorImpl(const CompositorConfig& cfg,
                               CompositorCallbacks cbs)
    : config(cfg), callbacks(std::move(cbs)) {
  wl_list_init(&output_resources);
  wl_list_init(&frame_callbacks);
  wl_list_init(&pointer_resources);
  wl_list_init(&keyboard_resources);
  wl_list_init(&touch_resources);
  wl_list_init(&data_device_resources);
  client_created_listener.owner = this;
  client_created_listener.listener.notify = OnClientCreated;
  wl_list_init(&client_created_listener.listener.link);
}

bool CompositorImpl::Init(std::string* error) {
  if (g_getenv("XDG_RUNTIME_DIR") == nullptr) {
    *error = "XDG_RUNTIME_DIR is not set";
    return false;
  }
  display = wl_display_create();
  if (display == nullptr) {
    *error = "wl_display_create failed";
    return false;
  }
  loop = wl_display_get_event_loop(display);

  if (config.socket_name.empty()) {
    static bool cleaned = false;
    if (!cleaned) {
      cleaned = true;
      CleanStaleSockets(g_getenv("XDG_RUNTIME_DIR"));
    }
    static int counter = 0;
    for (int attempt = 0; attempt < 64; attempt++) {
      std::string name = "wnv-" + std::to_string(getpid()) + "-" +
                         std::to_string(++counter);
      if (wl_display_add_socket(display, name.c_str()) == 0) {
        socket_name = name;
        break;
      }
    }
  } else if (wl_display_add_socket(display, config.socket_name.c_str()) == 0) {
    socket_name = config.socket_name;
  }
  if (socket_name.empty()) {
    *error = "could not create a Wayland socket in XDG_RUNTIME_DIR";
    return false;
  }

  bridge = std::make_shared<RenderBridge>();
  bridge->owner = this;

  if (wl_display_init_shm(display) != 0) {
    *error = "wl_display_init_shm failed";
    return false;
  }
  wl_display_add_shm_format(display, WL_SHM_FORMAT_ABGR8888);
  wl_display_add_shm_format(display, WL_SHM_FORMAT_XBGR8888);

  if (!wl_global_create(display, &wl_compositor_interface, kCompositorVersion,
                        this, CompositorBind) ||
      !wl_global_create(display, &wl_subcompositor_interface,
                        kSubcompositorVersion, this, SubcompositorBind) ||
      !wl_global_create(display, &wl_output_interface, kOutputVersion, this,
                        OutputBind)) {
    *error = "failed to create core globals";
    return false;
  }
  if (!InitXdgShell(this)) {
    *error = "failed to create xdg_wm_base";
    return false;
  }
  if (!InitSeat(error)) return false;
  if (!InitDataDevice()) {
    *error = "failed to create wl_data_device_manager";
    return false;
  }
  if (!InitViewporter()) {
    *error = "failed to create wp_viewporter";
    return false;
  }
  if (!InitCursorShape(this)) {
    *error = "failed to create wp_cursor_shape_manager_v1";
    return false;
  }
  InitDecorations();
  if (config.enable_dmabuf) InitDmabuf();

  wl_display_add_client_created_listener(display, &client_created_listener.listener);

  auto* src = reinterpret_cast<WaylandSource*>(
      g_source_new(&kWaylandSourceFuncs, sizeof(WaylandSource)));
  src->comp = this;
  src->fd_tag = g_source_add_unix_fd(&src->base, wl_event_loop_get_fd(loop),
                                     static_cast<GIOCondition>(G_IO_IN | G_IO_ERR | G_IO_HUP));
  g_source_set_name(&src->base, "wayland_native_view");
  g_source_set_priority(&src->base, G_PRIORITY_DEFAULT);
  g_source_attach(&src->base, nullptr);
  source = &src->base;
  return true;
}

CompositorImpl::~CompositorImpl() {
  destroying = true;
  if (bridge) bridge->owner = nullptr;
  if (publish_idle != 0) g_source_remove(publish_idle);
  if (fallback_timer != 0) g_source_remove(fallback_timer);
  if (callback_timer != 0) g_source_remove(callback_timer);
  if (refocus_idle != 0) g_source_remove(refocus_idle);
  publish_idle = fallback_timer = callback_timer = refocus_idle = 0;
  DestroyDataDevice();
  if (display != nullptr) {
    wl_display_destroy_clients(display);
    wl_list_remove(&client_created_listener.listener.link);
    wl_display_destroy(display);
    display = nullptr;
  }
  if (source != nullptr) {
    g_source_destroy(source);
    g_source_unref(source);
    source = nullptr;
  }
  if (xkb != nullptr) xkb_state_unref(xkb);
  if (keymap != nullptr) xkb_keymap_unref(keymap);
  if (xkb_ctx != nullptr) xkb_context_unref(xkb_ctx);
  if (keymap_fd >= 0) close(keymap_fd);
  if (bridge) {
    std::lock_guard<std::mutex> lock(bridge->mu);
    bridge->snapshot.reset();
  }
}

bool CompositorImpl::IsSynchronized(Subsurface* sub) const {
  for (Subsurface* s = sub; s != nullptr;
       s = (s->parent && s->parent->subsurface) ? s->parent->subsurface : nullptr) {
    if (s->synchronized) return true;
  }
  return false;
}

void CompositorImpl::CommitSurface(Surface* s) {
  if (s->subsurface != nullptr && IsSynchronized(s->subsurface)) {
    s->cached.MergeFrom(&s->pending);
    s->has_cached = true;
    return;
  }
  if (s->has_cached) {
    s->cached.MergeFrom(&s->pending);
    s->has_cached = false;
    ApplySurfaceState(s, &s->cached);
  } else {
    ApplySurfaceState(s, &s->pending);
  }
}

void CompositorImpl::ApplyCachedSubsurfaces(Surface* parent) {
  if (parent->children_changed) {
    parent->children_changed = false;
    ScheduleRepaint();
  }
  // Applying cached state can reorder children, so iterate a copy.
  std::vector<Subsurface*> kids = parent->children;
  for (Subsurface* sub : kids) {
    if (sub == nullptr) continue;
    if (sub->position_pending) {
      sub->x = sub->pending_x;
      sub->y = sub->pending_y;
      sub->position_pending = false;
      ScheduleRepaint();
    }
    Surface* child = sub->surface;
    if (child != nullptr && child->has_cached) {
      child->has_cached = false;
      ApplySurfaceState(child, &child->cached);
    }
  }
}

void CompositorImpl::DropContent(Surface* s) {
  if (s->dmabuf_buffer != nullptr) {
    ReleaseDmabuf(s->dmabuf_buffer);
    s->dmabuf_buffer = nullptr;
  }
  s->dmabuf_content.reset();
  s->shm.reset();
  s->has_content = false;
  s->buffer_width = s->buffer_height = 0;
}

void CompositorImpl::CopyShmBuffer(Surface* s, wl_resource* buffer,
                                   SurfaceState* state) {
  wl_shm_buffer* shm = wl_shm_buffer_get(buffer);
  const int w = wl_shm_buffer_get_width(shm);
  const int h = wl_shm_buffer_get_height(shm);
  const int stride = wl_shm_buffer_get_stride(shm);
  const uint32_t format = wl_shm_buffer_get_format(shm);

  bool swizzle;
  bool opaque;
  switch (format) {
    case WL_SHM_FORMAT_ARGB8888:
      swizzle = true;
      opaque = false;
      break;
    case WL_SHM_FORMAT_XRGB8888:
      swizzle = true;
      opaque = true;
      break;
    case WL_SHM_FORMAT_ABGR8888:
      swizzle = false;
      opaque = false;
      break;
    case WL_SHM_FORMAT_XBGR8888:
      swizzle = false;
      opaque = true;
      break;
    default:
      wl_resource_post_error(buffer, WL_SHM_ERROR_INVALID_FORMAT,
                             "unsupported shm format 0x%x", format);
      return;
  }
  if (w <= 0 || h <= 0 || stride <= 0 ||
      static_cast<size_t>(w) > SIZE_MAX / 4) return;
  const size_t row_bytes = static_cast<size_t>(w) * 4;
  if (row_bytes > static_cast<size_t>(stride) ||
      static_cast<size_t>(h) > SIZE_MAX / static_cast<size_t>(stride)) return;
  const size_t full_bytes = row_bytes * static_cast<size_t>(h);

  if (s->dmabuf_buffer != nullptr) {
    ReleaseDmabuf(s->dmabuf_buffer);
    s->dmabuf_buffer = nullptr;
  }
  s->dmabuf_content.reset();

  bool full = false;
  // New dimensions or formats need a new object to preserve in-flight snapshots.
  if (!s->shm || s->shm->width != w || s->shm->height != h ||
      s->shm->swizzle != swizzle || s->shm->opaque != opaque) {
    s->shm = std::make_shared<ShmContent>(bridge->graveyard, w, h, swizzle, opaque);
    full = true;
  }
  ShmContent* c = s->shm.get();

  // Cursor resampling needs a full image, even before a role-less surface becomes a cursor.
  full = full || s->role == SurfaceRole::kCursor || s->role == SurfaceRole::kNone ||
         state->dx != 0 || state->dy != 0;
  constexpr int kMaxUploadRects = 64;
  constexpr size_t kMaxPendingRects = 128;
  std::vector<ShmUploadRect> rects;
  size_t bytes = 0;
  if (!full) {
    pixman_region32_t dmg;
    pixman_region32_init(&dmg);
    if (!pixman_region32_intersect_rect(&dmg, &state->buffer_damage, 0, 0,
                                        static_cast<uint32_t>(w),
                                        static_cast<uint32_t>(h))) {
      full = true;
    }
    // Complex damage collapses to its extents instead of the whole buffer.
    auto collapse = [&dmg] {
      if (pixman_region32_n_rects(&dmg) <= kMaxUploadRects) return;
      pixman_box32_t extents = *pixman_region32_extents(&dmg);
      pixman_region32_reset(&dmg, &extents);
    };
    collapse();

    // Map sparse damage per rectangle to avoid uploading undamaged gaps.
    const double sc = std::max(1, s->scale);
    const double src_x = s->source_w > 0 ? s->source_x * sc : 0;
    const double src_y = s->source_w > 0 ? s->source_y * sc : 0;
    const double src_w = s->source_w > 0 ? s->source_w * sc : w;
    const double src_h = s->source_w > 0 ? s->source_h * sc : h;
    const double sx = s->destination_w > 0 ? src_w / s->destination_w : sc;
    const double sy = s->destination_h > 0 ? src_h / s->destination_h : sc;
    int n_surface = 0;
    const pixman_box32_t* surface_rects =
        pixman_region32_rectangles(&state->damage, &n_surface);
    if (n_surface > kMaxUploadRects) {
      surface_rects = pixman_region32_extents(&state->damage);
      n_surface = 1;
    }
    for (int i = 0; i < n_surface && !full; ++i) {
      const auto& r = surface_rects[i];
      const double left = src_x + static_cast<double>(r.x1) * sx;
      const double top = src_y + static_cast<double>(r.y1) * sy;
      const double right = src_x + static_cast<double>(r.x2) * sx;
      const double bottom = src_y + static_cast<double>(r.y2) * sy;
      if (!std::isfinite(left) || !std::isfinite(top) ||
          !std::isfinite(right) || !std::isfinite(bottom)) {
        full = true;
        break;
      }
      // Clamp before casting to avoid overflow from extreme client damage.
      const int x0 = static_cast<int>(std::clamp(std::floor(left), 0.0, double(w)));
      const int y0 = static_cast<int>(std::clamp(std::floor(top), 0.0, double(h)));
      const int x1 = static_cast<int>(std::clamp(std::ceil(right), 0.0, double(w)));
      const int y1 = static_cast<int>(std::clamp(std::ceil(bottom), 0.0, double(h)));
      if (x1 > x0 && y1 > y0 &&
          !pixman_region32_union_rect(&dmg, &dmg, x0, y0,
                                     static_cast<uint32_t>(x1 - x0),
                                     static_cast<uint32_t>(y1 - y0))) {
        full = true;
      }
      collapse();
    }
    if (!full) {
      int n = 0;
      const pixman_box32_t* boxes = pixman_region32_rectangles(&dmg, &n);
      rects.reserve(static_cast<size_t>(n));
      for (int i = 0; i < n; ++i) {
        const auto& r = boxes[i];
        rects.push_back({r.x1, r.y1, r.x2 - r.x1, r.y2 - r.y1, bytes});
        bytes += static_cast<size_t>(r.x2 - r.x1) * (r.y2 - r.y1) * 4;
      }
      // Clipped, disjoint patches cannot overflow. Large damage becomes one bounding-box
      // patch, which still skips undamaged rows such as a static header bar.
      if (bytes > full_bytes / 2) {
        const pixman_box32_t* e = pixman_region32_extents(&dmg);
        rects.assign(1, {e->x1, e->y1, e->x2 - e->x1, e->y2 - e->y1, 0});
        bytes = static_cast<size_t>(e->x2 - e->x1) * static_cast<size_t>(e->y2 - e->y1) * 4;
        full = bytes == full_bytes;
      }
    }
    pixman_region32_fini(&dmg);
  }

  if (!full && bytes != 0) {
    std::lock_guard<std::mutex> lock(c->mu);
    size_t pending_bytes = 0, pending_rects = 0;
    // Limit hidden/occluded surfaces to two frames' worth of pending pixels.
    const size_t max_bytes = full_bytes > SIZE_MAX / 2 ? SIZE_MAX : full_bytes * 2;
    for (const auto& p : c->pending) {
      pending_bytes += p->pixels.size();
      pending_rects += p->rects.size();
    }
    if (bytes > max_bytes - pending_bytes ||
        rects.size() > kMaxPendingRects - pending_rects) full = true;
  }
  if (full) {
    rects.clear();
    rects.push_back({0, 0, w, h, 0});
    bytes = full_bytes;
  }

  if (bytes != 0) {
    auto upload = c->staging_pool->Acquire(bytes);
    upload->full = full;
    upload->rects = std::move(rects);
    // Growing must not copy the obsolete frame to a larger allocation.
    if (upload->pixels.capacity() < bytes) upload->pixels.clear();
    upload->pixels.resize(bytes);
    wl_shm_buffer_begin_access(shm);
    const auto* src = static_cast<const uint8_t*>(wl_shm_buffer_get_data(shm));
    for (const auto& r : upload->rects) {
      const size_t packed_stride = static_cast<size_t>(r.width) * 4;
      for (int y = 0; y < r.height; ++y) {
        memcpy(upload->pixels.data() + r.offset + static_cast<size_t>(y) * packed_stride,
               src + static_cast<size_t>(r.y + y) * stride + static_cast<size_t>(r.x) * 4,
               packed_stride);
      }
    }
    wl_shm_buffer_end_access(shm);
    {
      std::lock_guard<std::mutex> lock(c->mu);
      upload->version = ++c->version;
      if (full) c->pending.clear();
      c->pending.push_back(upload);
    }
  }
  s->buffer_width = w;
  s->buffer_height = h;
  s->has_content = true;
}

static void AccumulateSurfaceDamage(Surface* s, SurfaceState* st) {
  const double width = s->width(), height = s->height();
  if (width <= 0 || height <= 0) return;
  auto add = [&](double x0, double y0, double x1, double y1) {
    const int l = static_cast<int>(std::floor(std::clamp(x0 - 1, 0.0, width)));
    const int t = static_cast<int>(std::floor(std::clamp(y0 - 1, 0.0, height)));
    const int r = static_cast<int>(std::ceil(std::clamp(x1 + 1, 0.0, width)));
    const int b = static_cast<int>(std::ceil(std::clamp(y1 + 1, 0.0, height)));
    s->damage.Add(l, t, r - l, b - t);
  };
  int count = 0;
  const pixman_box32_t* rects = pixman_region32_rectangles(&st->damage, &count);
  for (int i = 0; i < count; ++i) {
    add(rects[i].x1, rects[i].y1, rects[i].x2, rects[i].y2);
  }
  const double scale = std::max(1, s->scale);
  const double src_x = s->source_w > 0 ? s->source_x * scale : 0;
  const double src_y = s->source_w > 0 ? s->source_y * scale : 0;
  const double src_w = s->source_w > 0 ? s->source_w * scale : s->buffer_width;
  const double src_h = s->source_w > 0 ? s->source_h * scale : s->buffer_height;
  if (src_w <= 0 || src_h <= 0) return;
  rects = pixman_region32_rectangles(&st->buffer_damage, &count);
  for (int i = 0; i < count; ++i) {
    add((rects[i].x1 - src_x - 1) * width / src_w,
        (rects[i].y1 - src_y - 1) * height / src_h,
        (rects[i].x2 - src_x + 1) * width / src_w,
        (rects[i].y2 - src_y + 1) * height / src_h);
  }
}

void CompositorImpl::ApplySurfaceState(Surface* s, SurfaceState* st) {
  const bool was_mapped = IsSurfaceMapped(s);
  const int old_w = s->width(), old_h = s->height();
  const bool old_content = s->has_content;
  const ShmContent* old_shm = s->shm.get();
  const bool transform_changed =
      (st->has_scale && st->scale != s->scale) ||
      (st->has_viewport_source &&
       (st->source_x != s->source_x || st->source_y != s->source_y ||
        st->source_w != s->source_w || st->source_h != s->source_h)) ||
      (st->has_viewport_destination &&
       (st->destination_w != s->destination_w || st->destination_h != s->destination_h));
  const bool opaque_changed = st->has_opaque &&
      !pixman_region32_equal(&s->opaque, &st->opaque);
  const bool pixels_changed = st->attached ||
      pixman_region32_not_empty(&st->damage) ||
      pixman_region32_not_empty(&st->buffer_damage);
  if (st->has_scale) s->scale = st->scale;
  if (st->has_viewport_source) {
    s->source_x = st->source_x;
    s->source_y = st->source_y;
    s->source_w = st->source_w;
    s->source_h = st->source_h;
  }
  if (st->has_viewport_destination) {
    s->destination_w = st->destination_w;
    s->destination_h = st->destination_h;
  }

  if (st->attached) {
    wl_resource* buffer = st->buffer;
    if (buffer == nullptr) {
      DropContent(s);
    } else if (wl_shm_buffer_get(buffer) != nullptr) {
      CopyShmBuffer(s, buffer, st);
      wl_buffer_send_release(buffer);
    } else if (DmabufBuffer* db = DmabufBufferFromResource(buffer)) {
      if (s->dmabuf_buffer != db) {
        if (s->dmabuf_buffer != nullptr) ReleaseDmabuf(s->dmabuf_buffer);
        db->users++;
        if (db->release_pending) {
          db->release_pending = false;
          pending_releases.erase(
              std::remove(pending_releases.begin(), pending_releases.end(), db),
              pending_releases.end());
        }
        s->dmabuf_buffer = db;
      }
      s->dmabuf_content = db->content;
      s->shm.reset();
      s->buffer_width = db->content->attribs.width;
      s->buffer_height = db->content->attribs.height;
      s->has_content = true;
    } else {
      WNV_WARN("unsupported wl_buffer type attached, ignoring");
    }
  }

  if (st->has_opaque) pixman_region32_copy(&s->opaque, &st->opaque);
  if (st->has_input) {
    s->input_infinite = st->input_infinite;
    pixman_region32_copy(&s->input, &st->input);
  }

  const bool geometry_changed = transform_changed || old_w != s->width() ||
      old_h != s->height() || old_content != s->has_content;
  s->full_damage |= geometry_changed || opaque_changed || old_shm != s->shm.get();
  AccumulateSurfaceDamage(s, st);
  const bool cursor_changed = pixels_changed || transform_changed ||
      st->dx != 0 || st->dy != 0;

  // Offsetting the pointer surface moves the hotspot the other way.
  if (s == cursor_surface) {
    cursor_hotspot_x -= st->dx;
    cursor_hotspot_y -= st->dy;
  }

  st->Reset();

  if (!ValidateViewport(s)) return;
  if (geometry_changed && s->role != SurfaceRole::kCursor) scene_dirty = true;
  if (s->role == SurfaceRole::kXdg && s->xdg != nullptr) XdgSurfaceCommit(s->xdg);
  if (s->role == SurfaceRole::kCursor && s == cursor_surface && cursor_changed) {
    UpdateCursor();
  }
  const bool mapped = IsSurfaceMapped(s);
  if (mapped) SendSurfaceEnter(s);
  if (s->role != SurfaceRole::kCursor && (was_mapped || mapped) &&
      (pixels_changed || geometry_changed || opaque_changed)) {
    ScheduleRepaint(geometry_changed);
  }
  ApplyCachedSubsurfaces(s);

  FrameCallback* fc;
  FrameCallback* tmp;
  const bool needs_present = publish_idle != 0 && s->role != SurfaceRole::kCursor;
  wl_list_for_each_safe(fc, tmp, &st->frame_callbacks, link) {
    wl_list_remove(&fc->link);
    fc->seq = s->role == SurfaceRole::kCursor ? 0 : published_seq + (needs_present ? 1 : 0);
    fc->not_before_us = needs_present ? 0 : g_get_monotonic_time() + 16667;
    wl_list_insert(frame_callbacks.prev, &fc->link);
  }
  if (!wl_list_empty(&frame_callbacks)) {
    if (!needs_present) ArmCallbackTimer();
    ArmFallbackTimer();
  }
}

bool CompositorImpl::IsSurfaceMapped(Surface* s) const {
  for (int guard = 0; s != nullptr && guard < 64; guard++) {
    if (!s->has_content) return false;
    if (s->subsurface != nullptr) {
      s = s->subsurface->parent;
      continue;
    }
    return s->xdg != nullptr && s->xdg->mapped;
  }
  return false;
}

void CompositorImpl::DestroySurface(Surface* s) {
  const bool was_mapped = IsSurfaceMapped(s);
  scene_dirty = true;
  OnSurfaceGone(s);
  if (s->xdg != nullptr) {
    XdgSurface* xs = s->xdg;
    DestroyXdgRole(xs);
    xs->surface = nullptr;
    s->xdg = nullptr;
  }
  if (s->subsurface != nullptr) {
    Subsurface* sub = s->subsurface;
    DetachSubsurface(sub);
  }
  for (Subsurface* child : s->children) {
    if (child != nullptr) child->parent = nullptr;
  }
  s->children.clear();
  if (s->dmabuf_buffer != nullptr) {
    ReleaseDmabuf(s->dmabuf_buffer);
    s->dmabuf_buffer = nullptr;
  }
  if (s->viewport != nullptr) {
    s->viewport->surface = nullptr;
    s->viewport = nullptr;
  }
  pixman_region32_fini(&s->input);
  pixman_region32_fini(&s->opaque);
  surfaces.erase(std::remove(surfaces.begin(), surfaces.end(), s), surfaces.end());
  delete s;
  if (was_mapped) ScheduleRepaint();
}

void CompositorImpl::ReleaseDmabuf(DmabufBuffer* db) {
  if (db->users > 0) db->users--;
  if (db->users > 0 || db->resource == nullptr) return;
  // Unmapped buffers may never have entered a snapshot, or their last use has retired.
  if (db->release_after_seq == 0 || db->release_after_seq < bridge->presented_seq.load()) {
    wl_buffer_send_release(db->resource);
    return;
  }
  if (!db->release_pending) {
    db->release_pending = true;
    pending_releases.push_back(db);
  }
  ArmFallbackTimer();
}

static void AppendSurfaceTree(std::vector<CompositorImpl::SceneEntry>& scene,
                              Surface* s, double x, double y) {
  for (Subsurface* child : s->children) {
    if (child == nullptr) {
      if (s->has_content) {
        s->global_x = x;
        s->global_y = y;
        scene.push_back({s, x, y});
      }
    } else if (child->surface && child->surface->has_content) {
      AppendSurfaceTree(scene, child->surface, x + child->x, y + child->y);
    }
  }
}

void CompositorImpl::UpdateSceneGeometry() {
  if (!scene_dirty) return;
  for (XdgSurface* xs : toplevels) {
    if (!xs->mapped || xs->surface == nullptr) continue;
    Box g = xs->EffectiveGeometry();
    double gx, gy;
    if (xs->parent == nullptr) {
      gx = -g.x;
      gy = -g.y;
    } else {
      // Keep oversized dialogs' title bars visible.
      gx = std::max(std::floor((view_w - g.width) / 2.0), 0.0) - g.x;
      gy = std::max(std::floor((view_h - g.height) / 2.0), 0.0) - g.y;
    }
    xs->surface->global_x = gx;
    xs->surface->global_y = gy;
  }
  for (XdgSurface* xs : popups) {
    if (!xs->mapped || xs->surface == nullptr) continue;
    Box pg = ParentGeometryGlobal(xs->popup_parent);
    Box g = xs->EffectiveGeometry();
    xs->surface->global_x = pg.x + xs->popup_box.x - g.x;
    xs->surface->global_y = pg.y + xs->popup_box.y - g.y;
  }
  scene.clear();
  for (XdgSurface* xs : toplevels) {
    if (xs->mapped) AppendSurfaceTree(scene, xs->surface, xs->surface->global_x,
                                      xs->surface->global_y);
  }
  for (XdgSurface* xs : popups) {
    if (xs->mapped) AppendSurfaceTree(scene, xs->surface, xs->surface->global_x,
                                      xs->surface->global_y);
  }
  scene_dirty = false;
}

Surface* CompositorImpl::SurfaceAt(double x, double y, double* sx, double* sy) {
  UpdateSceneGeometry();
  for (auto it = scene.rbegin(); it != scene.rend(); ++it) {
    Surface* s = it->surface;
    double lx = x - it->x;
    double ly = y - it->y;
    if (lx < 0 || ly < 0 || lx >= s->width() || ly >= s->height()) continue;
    if (!s->input_infinite &&
        !pixman_region32_contains_point(&s->input, static_cast<int>(std::floor(lx)),
                                        static_cast<int>(std::floor(ly)), nullptr)) {
      continue;
    }
    *sx = lx;
    *sy = ly;
    return s;
  }
  return nullptr;
}

void CompositorImpl::ScheduleRepaint(bool geometry_changed) {
  scene_dirty |= geometry_changed;
  if (destroying || publish_idle != 0) return;
  publish_idle = g_idle_add_full(
      G_PRIORITY_DEFAULT,
      [](gpointer data) -> gboolean {
        auto* self = static_cast<CompositorImpl*>(data);
        self->publish_idle = 0;
        self->PublishSnapshot();
        return G_SOURCE_REMOVE;
      },
      this, nullptr);
}

static void AddOutputDamage(DamageRegion* damage, const Snapshot& snap,
                            double x0, double y0, double x1, double y1) {
  const int l = static_cast<int>(std::floor(std::clamp(x0 * snap.scale, 0.0,
                                                     double(snap.out_w))));
  const int t = static_cast<int>(std::floor(std::clamp(y0 * snap.scale, 0.0,
                                                     double(snap.out_h))));
  const int r = static_cast<int>(std::ceil(std::clamp(x1 * snap.scale, 0.0,
                                                    double(snap.out_w))));
  const int b = static_cast<int>(std::ceil(std::clamp(y1 * snap.scale, 0.0,
                                                    double(snap.out_h))));
  damage->Add(l, t, r - l, b - t);
}

void CompositorImpl::PublishSnapshot() {
  UpdateSceneGeometry();
  auto snap = std::make_shared<Snapshot>();
  snap->seq = ++published_seq;
  snap->scale = dpr;
  snap->out_w = OutputPixelWidth();
  snap->out_h = OutputPixelHeight();
  const uint32_t bg = config.background_argb;
  const float a = ((bg >> 24) & 0xff) / 255.0f;
  snap->bg[0] = ((bg >> 16) & 0xff) / 255.0f * a;
  snap->bg[1] = ((bg >> 8) & 0xff) / 255.0f * a;
  snap->bg[2] = (bg & 0xff) / 255.0f * a;
  snap->bg[3] = a;
  for (const SceneEntry& entry : scene) {
    Surface* s = entry.surface;
    const double x = entry.x, y = entry.y;
    DrawItem item;
    item.surface_id = s->id;
    item.dmabuf = s->dmabuf_content;
    if (s->dmabuf_buffer) s->dmabuf_buffer->release_after_seq = snap->seq;
    if (!item.dmabuf) item.shm = s->shm;
    if (!item.dmabuf && !item.shm) continue;
    item.x = x;
    item.y = y;
    item.w = s->width();
    item.h = s->height();
    if (item.shm) {
      std::lock_guard<std::mutex> lock(item.shm->mu);
      item.shm_version = item.shm->version;
      item.shm_uploads = item.shm->pending;
    }
    const pixman_box32_t bounds = {0, 0, s->width(), s->height()};
    // Linear filtering at a viewport crop can sample outside the opaque region.
    item.opaque = s->source_w <= 0 && bounds.x2 > 0 && bounds.y2 > 0 &&
                  pixman_region32_contains_rectangle(&s->opaque, &bounds) == PIXMAN_REGION_IN;
    if (s->source_w > 0 && s->buffer_width > 0 && s->buffer_height > 0) {
      const double sc = std::max(1, s->scale);
      item.u0 = static_cast<float>(s->source_x * sc / s->buffer_width);
      item.v0 = static_cast<float>(s->source_y * sc / s->buffer_height);
      item.u1 = static_cast<float>((s->source_x + s->source_w) * sc / s->buffer_width);
      item.v1 = static_cast<float>((s->source_y + s->source_h) * sc / s->buffer_height);
    }
    if (s->full_damage) {
      AddOutputDamage(&snap->damage, *snap, x, y, x + item.w, y + item.h);
    } else {
      int count = 0;
      const pixman_box32_t* rects = pixman_region32_rectangles(&s->damage.region, &count);
      for (int i = 0; i < count; ++i) {
        AddOutputDamage(&snap->damage, *snap, x + rects[i].x1, y + rects[i].y1,
                        x + rects[i].x2, y + rects[i].y2);
      }
    }
    s->damage.Clear();
    s->full_damage = false;
    snap->items.push_back(std::move(item));
  }
  {
    std::lock_guard<std::mutex> lock(bridge->mu);
    const auto& old = bridge->snapshot;
    if (!old || old->out_w != snap->out_w || old->out_h != snap->out_h ||
        old->scale != snap->scale || memcmp(old->bg, snap->bg, sizeof(snap->bg)) != 0) {
      snap->damage.Add(0, 0, snap->out_w, snap->out_h);
    } else {
      const size_t count = std::max(old->items.size(), snap->items.size());
      for (size_t i = 0; i < count; ++i) {
        const DrawItem* a = i < old->items.size() ? &old->items[i] : nullptr;
        const DrawItem* b = i < snap->items.size() ? &snap->items[i] : nullptr;
        if (a && b && a->surface_id == b->surface_id && a->x == b->x &&
            a->y == b->y && a->w == b->w && a->h == b->h && a->u0 == b->u0 &&
            a->v0 == b->v0 && a->u1 == b->u1 && a->v1 == b->v1 &&
            a->opaque == b->opaque) continue;
        if (a) AddOutputDamage(&snap->damage, *snap, a->x, a->y, a->x + a->w, a->y + a->h);
        if (b) AddOutputDamage(&snap->damage, *snap, b->x, b->y, b->x + b->w, b->y + b->h);
      }
    }
    // Accumulate damage for every output so skipped snapshots cannot lose updates.
    for (DamageRegion& damage : bridge->pending_damage) damage.Add(snap->damage);
    bridge->snapshot_seq = snap->seq;
    bridge->snapshot = std::move(snap);
  }
  bridge->wake.notify_all();
  // Overlap Flutter's vsync wait with rendering; the renderer asks again if Flutter is early.
  if (callbacks.frame_available) callbacks.frame_available();
  if (!wl_list_empty(&frame_callbacks) || !pending_releases.empty()) {
    ArmFallbackTimer();
  }
}

void CompositorImpl::OnRendered() {
  if (!destroying && callbacks.frame_available) callbacks.frame_available();
}

void CompositorImpl::OnPresented(uint64_t seq) {
  if (destroying) return;
  FireFrameCallbacks(seq);
  ProcessReleases(seq);
  if (wl_list_empty(&frame_callbacks) && pending_releases.empty() &&
      fallback_timer != 0) {
    g_source_remove(fallback_timer);
    fallback_timer = 0;
  }
  wl_display_flush_clients(display);
}

void CompositorImpl::ArmCallbackTimer() {
  if (destroying) return;
  int64_t deadline = G_MAXINT64;
  const uint64_t presented = bridge->presented_seq.load();
  FrameCallback* fc;
  wl_list_for_each(fc, &frame_callbacks, link) {
    if (fc->not_before_us != 0 && fc->seq <= presented)
      deadline = std::min(deadline, fc->not_before_us);
  }
  if (deadline == G_MAXINT64) {
    if (callback_timer) g_source_remove(callback_timer);
    callback_timer = 0;
    return;
  }
  if (callback_timer) {
    g_source_set_ready_time(g_main_context_find_source_by_id(nullptr, callback_timer), deadline);
    return;
  }
  GSource* timer = g_timeout_source_new(0);
  g_source_set_callback(
      timer,
      [](gpointer data) -> gboolean {
        auto* self = static_cast<CompositorImpl*>(data);
        self->callback_timer = 0;
        self->FireFrameCallbacks(self->bridge->presented_seq.load());
        wl_display_flush_clients(self->display);
        return G_SOURCE_REMOVE;
      },
      this, nullptr);
  g_source_set_ready_time(timer, deadline);
  callback_timer = g_source_attach(timer, nullptr);
  g_source_unref(timer);
}

void CompositorImpl::FireFrameCallbacks(uint64_t seq) {
  const int64_t now_us = g_get_monotonic_time();
  const uint32_t now = static_cast<uint32_t>(now_us / 1000);
  FrameCallback* fc;
  FrameCallback* tmp;
  wl_list_for_each_safe(fc, tmp, &frame_callbacks, link) {
    if (fc->seq > seq || fc->not_before_us > now_us) continue;
    wl_callback_send_done(fc->resource, now);
    wl_resource_destroy(fc->resource);
  }
  ArmCallbackTimer();
}

void CompositorImpl::ProcessReleases(uint64_t seq) {
  std::vector<DmabufBuffer*> keep;
  for (DmabufBuffer* db : pending_releases) {
    if (db->release_after_seq < seq && db->resource != nullptr) {
      db->release_pending = false;
      wl_buffer_send_release(db->resource);
    } else {
      keep.push_back(db);
    }
  }
  pending_releases.swap(keep);
}

void CompositorImpl::ArmFallbackTimer() {
  // Offscreen Flutter textures are not presented; throttle clients without starving them.
  if (destroying || fallback_timer != 0) return;
  fallback_timer = g_timeout_add(
      500,
      [](gpointer data) -> gboolean {
        auto* self = static_cast<CompositorImpl*>(data);
        self->fallback_timer = 0;
        self->FireFrameCallbacks(self->published_seq);
        self->ProcessReleases(self->published_seq + 1);
        wl_display_flush_clients(self->display);
        if (!wl_list_empty(&self->frame_callbacks) || !self->pending_releases.empty()) {
          self->ArmFallbackTimer();
        }
        return G_SOURCE_REMOVE;
      },
      this);
}

void CompositorImpl::Resize(double w, double h, double ratio) {
  if (w < 0) w = 0;
  if (h < 0) h = 0;
  if (ratio <= 0) ratio = 1.0;
  if (w == view_w && h == view_h && ratio == dpr) return;
  view_w = w;
  view_h = h;
  dpr = ratio;
  output_scale = std::max(1, static_cast<int>(std::ceil(dpr - 0.01)));
  BroadcastOutputInfo();
  for (XdgSurface* xs : toplevels) SendToplevelConfigure(xs, false);
  ScheduleRepaint();
}

void CompositorImpl::RequestCapture(const std::string& path) {
  {
    std::lock_guard<std::mutex> lock(bridge->mu);
    bridge->capture_path = path;
  }
  bridge->wake.notify_all();
  ScheduleRepaint(false);
}

void CompositorImpl::CloseToplevels() {
  for (XdgSurface* xs : toplevels) {
    if (xs->role_resource != nullptr) xdg_toplevel_send_close(xs->role_resource);
  }
  wl_display_flush_clients(display);
}

std::unique_ptr<Compositor> Compositor::Create(const CompositorConfig& config,
                                               CompositorCallbacks callbacks,
                                               std::string* error) {
  auto impl = std::make_unique<CompositorImpl>(config, std::move(callbacks));
  if (!impl->Init(error)) return nullptr;
  return std::unique_ptr<Compositor>(new Compositor(std::move(impl)));
}

Compositor::Compositor(std::unique_ptr<CompositorImpl> impl) : impl_(std::move(impl)) {}
Compositor::~Compositor() = default;

const std::string& Compositor::socket_name() const { return impl_->socket_name; }

std::string Compositor::socket_path() const {
  const char* dir = g_getenv("XDG_RUNTIME_DIR");
  return std::string(dir ? dir : "") + "/" + impl_->socket_name;
}

std::shared_ptr<RenderBridge> Compositor::bridge() const { return impl_->bridge; }
bool Compositor::dmabuf_enabled() const { return impl_->dmabuf_global != nullptr; }

void Compositor::Resize(double w, double h, double dpr) { impl_->Resize(w, h, dpr); }
void Compositor::SetInputEnabled(bool enabled) { impl_->SetInputEnabled(enabled); }
void Compositor::SetHostActive(bool active) { impl_->SetHostActive(active); }

void Compositor::PointerEvent(PointerPhase phase, double x, double y,
                              uint32_t buttons, uint32_t time_ms) {
  impl_->PointerEvent(phase, x, y, buttons, time_ms);
}

void Compositor::ScrollEvent(double x, double y, double dx, double dy,
                             uint32_t time_ms, ScrollSource source, bool stop) {
  impl_->ScrollEvent(x, y, dx, dy, time_ms, source, stop);
}

void Compositor::TouchEvent(TouchPhase phase, int32_t id, double x, double y,
                            uint32_t time_ms) {
  impl_->TouchEvent(phase, id, x, y, time_ms);
}

void Compositor::KeyEvent(uint32_t key, bool pressed, uint32_t time_ms) {
  impl_->KeyEvent(key, pressed, time_ms);
}

void Compositor::SetFocus(bool focused, const std::vector<uint32_t>& keys) {
  impl_->SetFocus(focused, keys);
}

void Compositor::CloseToplevels() { impl_->CloseToplevels(); }
void Compositor::RequestCapture(const std::string& path) { impl_->RequestCapture(path); }

void Compositor::ReadSelection(const std::string& mime_type, SelectionReadCallback done) {
  impl_->ReadSelection(mime_type, std::move(done));
}
void Compositor::SetHostSelection(const std::vector<std::string>& mime_types,
                                  SelectionSendCallback send) {
  impl_->SetHostSelection(mime_types, std::move(send));
}
bool Compositor::HasClientSelection() const {
  return impl_->selection != nullptr && !impl_->selection->host();
}

}  // namespace wnv
