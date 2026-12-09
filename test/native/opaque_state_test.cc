// Socketpair callbacks exercise the wire protocol; scene setup is in-memory.
#ifdef NDEBUG
#error "opaque_state_test requires assertions"
#endif
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <thread>
#include <sys/socket.h>
#include <unistd.h>

#include "wnv_internal.h"

namespace {
std::shared_ptr<wnv::ShmUpload> Full(int w, int h, uint64_t version, uint8_t byte) {
  auto upload = std::make_shared<wnv::ShmUpload>();
  upload->version = version;
  upload->full = true;
  upload->rects.push_back({0, 0, w, h, 0});
  upload->pixels.assign(static_cast<size_t>(w) * h * 4, byte);
  return upload;
}
struct Node {
  wnv::Surface* s = nullptr;  // DestroySurface owns deletion.
  wnv::XdgSurface xdg;
};
struct Probe {
  wnv::FrameCallback frame;
  std::map<uint32_t, int>* destroyed = nullptr;
  uint32_t id = 0;
};
struct Fixture {
  wnv::CompositorImpl comp{{}, {}};
  std::vector<std::unique_ptr<Node>> nodes;
  wl_client* client = nullptr;
  int peer = -1;
  uint32_t next_callback = 2;
  std::map<uint32_t, int> destroyed, done, deleted, released;
  std::vector<uint8_t> wire;
  Fixture() {
    comp.bridge = std::make_shared<wnv::RenderBridge>();
    comp.view_w = 64;
    comp.view_h = 40;
    comp.display = wl_display_create();
    assert(comp.display);
    comp.loop = wl_display_get_event_loop(comp.display);
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
    client = wl_client_create(comp.display, sockets[0]);
    assert(client);
    peer = sockets[1];
  }
  ~Fixture() {
    comp.destroying = true;
    for (auto& node : nodes) {
      if (node->s) comp.DestroySurface(node->s);
      node->s = nullptr;
    }
    // Destroy resources while the Probe counters and SurfaceState lists live.
    wl_client_destroy(client);
    close(peer);
  }
  Node& Add(bool cursor = false) {
    auto node = std::make_unique<Node>();
    auto* s = node->s = new wnv::Surface();
    s->comp = &comp;
    s->client = client;
    s->id = comp.next_object_id++;
    pixman_region32_init(&s->input);
    pixman_region32_init(&s->opaque);
    s->children.push_back(nullptr);
    s->has_content = true;
    s->buffer_width = cursor ? 4 : 64;
    s->buffer_height = cursor ? 4 : 40;
    s->shm = std::make_shared<wnv::ShmContent>(comp.bridge->graveyard,
                                             s->buffer_width, s->buffer_height, false, false);
    s->shm->version = 1;
    s->shm->pending = {Full(s->buffer_width, s->buffer_height, 1, 0xff)};
    if (cursor) {
      s->role = wnv::SurfaceRole::kCursor;
    } else {
      s->role = wnv::SurfaceRole::kXdg;
      s->xdg = &node->xdg;
      auto& xs = node->xdg;
      xs.comp = &comp;
      xs.surface = s;
      xs.role = wnv::XdgRole::kToplevel;
      xs.initial_commit = xs.mapped = true;
      comp.toplevels.push_back(&xs);
    }
    comp.surfaces.push_back(s);
    comp.scene_dirty = true;
    nodes.push_back(std::move(node));
    return *nodes.back();
  }
  void Publish() {
    if (comp.publish_idle) g_source_remove(comp.publish_idle);
    comp.publish_idle = 0;
    comp.PublishSnapshot();
  }
  void Apply(wnv::Surface* s) { comp.ApplySurfaceState(s, &s->pending); }
  void NoPublish(uint64_t seq) {
    assert(comp.publish_idle == 0);
    assert(comp.published_seq == seq);
    assert(comp.bridge->snapshot->seq == seq);
  }
  wnv::FrameCallback* Frame(wnv::Surface* s, uint32_t* id) {
    auto* probe = new Probe();
    probe->destroyed = &destroyed;
    probe->id = *id = next_callback++;
    auto& fc = probe->frame;
    fc.resource = wl_resource_create(client, &wl_callback_interface, 1, *id);
    assert(fc.resource);
    wl_list_insert(s->pending.frame_callbacks.prev, &fc.link);
    wl_resource_set_implementation(fc.resource, nullptr, probe, [](wl_resource* r) {
      auto* p = static_cast<Probe*>(wl_resource_get_user_data(r));
      ++(*p->destroyed)[p->id];
      wl_list_remove(&p->frame.link);
      delete p;
    });
    return &fc;
  }
  void ReadEvents() {
    wl_display_flush_clients(comp.display);
    uint8_t bytes[1024];
    for (;;) {
      const ssize_t n = recv(peer, bytes, sizeof(bytes), MSG_DONTWAIT);
      if (n < 0 && errno == EINTR) continue;
      if (n < 0) { assert(errno == EAGAIN || errno == EWOULDBLOCK); break; }
      assert(n > 0);
      wire.insert(wire.end(), bytes, bytes + n);
    }
    size_t used = 0;
    while (wire.size() - used >= 8) {
      uint32_t header[2];
      std::memcpy(header, wire.data() + used, sizeof(header));
      const uint32_t size = header[1] >> 16, opcode = header[1] & 0xffff;
      assert(size >= 8 && size % 4 == 0);
      if (wire.size() - used < size) break;
      if (size == 8) {
        assert(opcode == 0 && released.count(header[0]));
        ++released[header[0]];
        used += size;
        continue;
      }
      assert(size == 12);  // callback.done(uint) or display.delete_id(uint)
      uint32_t value;
      std::memcpy(&value, wire.data() + used + 8, sizeof(value));
      if (header[0] == 1) {
        assert(opcode == 1);  // Any wl_display.error fails this test.
        ++deleted[value];
      } else {
        assert(opcode == 0 && header[0] >= 2 && header[0] < next_callback);
        ++done[header[0]];
      }
      used += size;
    }
    wire.erase(wire.begin(), wire.begin() + used);
    assert(wire.empty());  // Flush completed these small socketpair messages.
  }
  void Completed(uint32_t id) {
    ReadEvents();
    assert(done[id] == 1 && destroyed[id] == 1 && deleted[id] == 1);
  }
  void Dispatch(guint id) {
    assert(id != 0);
    GSource* source = g_main_context_find_source_by_id(nullptr, id);
    assert(source);
    // Dispatch the production source with explicit deadlines, not scheduler timing.
    g_source_set_ready_time(source, 0);
    for (int i = 0; i < 8 && g_main_context_find_source_by_id(nullptr, id); ++i)
      g_main_context_iteration(nullptr, FALSE);
    assert(!g_main_context_find_source_by_id(nullptr, id));
  }
  wnv::Surface* Hit(double x, double y, double expected_x = -1, double expected_y = -1) {
    double sx = -1, sy = -1;
    auto* s = comp.SurfaceAt(x, y, &sx, &sy);
    if (s && expected_x >= 0) assert(sx == expected_x && sy == expected_y);
    return s;
  }
};

void OpaqueAndImmutableState() {
  wnv::SurfaceState pending, cached;
  const pixman_box32_t bounds{0, 0, 64, 40};
  assert(!pending.has_opaque);
  pending.has_opaque = true;
  pixman_region32_union_rect(&pending.opaque, &pending.opaque, 0, 0, 64, 40);
  cached.MergeFrom(&pending);
  assert(cached.has_opaque && !pending.has_opaque);
  assert(pixman_region32_contains_rectangle(&cached.opaque, &bounds) == PIXMAN_REGION_IN);
  cached.MergeFrom(&pending);
  assert(cached.has_opaque);
  assert(pixman_region32_contains_rectangle(&cached.opaque, &bounds) == PIXMAN_REGION_IN);
  pending.has_opaque = true;
  pixman_region32_clear(&pending.opaque);
  cached.MergeFrom(&pending);
  assert(cached.has_opaque && !pixman_region32_not_empty(&cached.opaque));
  pending.has_opaque = true;
  pixman_region32_union_rect(&pending.opaque, &pending.opaque, 0, 0, 32, 40);
  cached.MergeFrom(&pending);
  assert(pixman_region32_contains_rectangle(&cached.opaque, &bounds) == PIXMAN_REGION_PART);
  cached.Reset();
  assert(!cached.has_opaque);

  Fixture f;
  auto* s = f.Add().s;
  s->shm = std::make_shared<wnv::ShmContent>(f.comp.bridge->graveyard, 64, 40, true, false);
  const auto full = Full(64, 40, 7, 0x37);
  s->shm->pending = {full};
  s->shm->version = 7;
  s->pending.has_opaque = true;
  pixman_region32_union_rect(&s->pending.opaque, &s->pending.opaque, 0, 0, 64, 40);
  f.Apply(s);
  assert(f.comp.publish_idle != 0);
  f.Publish();
  const auto first = f.comp.bridge->snapshot;
  assert(first->items.size() == 1 && first->items[0].opaque);
  assert(first->items[0].shm_version == 7 && first->items[0].shm_uploads[0] == full);
  assert(s->shm->pending.size() == 1);  // Publishing never acknowledges deltas.
  auto patch = std::make_shared<wnv::ShmUpload>();
  patch->version = 8;
  patch->rects.push_back({1, 2, 1, 1, 0});
  patch->pixels.assign(4, 0x48);
  s->shm->pending.push_back(patch);
  s->shm->version = 8;
  f.Publish();
  const auto skipped = f.comp.bridge->snapshot;
  assert(skipped->items[0].shm_uploads.size() == 2);
  assert(skipped->items[0].shm_uploads[0] == full && skipped->items[0].shm_uploads[1] == patch);
  const auto replacement = Full(64, 40, 9, 0x59);
  s->shm->pending = {replacement};
  s->shm->version = 9;
  f.Publish();
  assert(f.comp.bridge->snapshot->items[0].shm_uploads.size() == 1);
  assert(first->items[0].shm_version == 7 && full->pixels.front() == 0x37);
  assert(skipped->items[0].shm_uploads[1]->pixels.front() == 0x48);
  s->pending.has_viewport_source = true;
  s->pending.source_x = 10;
  s->pending.source_w = 32;
  s->pending.source_h = 20;
  s->pending.has_viewport_destination = true;
  s->pending.destination_w = 64;
  s->pending.destination_h = 40;
  f.Apply(s);
  f.Publish();
  assert(!f.comp.bridge->snapshot->items[0].opaque);
  s->pending.has_viewport_source = true;
  s->pending.source_w = s->pending.source_h = -1;
  s->pending.has_opaque = true;
  pixman_region32_clear(&s->pending.opaque);
  f.Apply(s);
  f.Publish();
  assert(!f.comp.bridge->snapshot->items[0].opaque);
  s->shm = std::make_shared<wnv::ShmContent>(f.comp.bridge->graveyard, 64, 40, false, true);
  assert(first->items[0].shm->swizzle && !first->items[0].shm->opaque);
  assert(!s->shm->swizzle && s->shm->opaque);
  std::puts("PASS opaque merge/apply and cumulative immutable snapshot retention");
}

void NonVisualCommitsAndCallbacks() {
  Fixture f;
  auto* s = f.Add().s;
  auto* cursor = f.Add(true).s;
  f.comp.cursor_surface = cursor;
  f.Publish();
  f.comp.bridge->presented_seq = f.comp.published_seq;
  const uint64_t seq = f.comp.published_seq;
  assert(f.Hit(5, 5) == s);

  s->pending.has_input = true;
  s->pending.input_infinite = false;
  pixman_region32_union_rect(&s->pending.input, &s->pending.input, 0, 0, 4, 4);
  f.Apply(s);
  f.NoPublish(seq);
  assert(!f.comp.scene_dirty && f.Hit(5, 5) == nullptr && f.Hit(1, 1) == s);
  assert(s->damage.empty() && !s->full_damage);

  for (int i = 0; i < 3; ++i) {
    f.Apply(s);
    uint32_t id;
    auto* fc = f.Frame(s, &id);
    f.Apply(s);
    f.NoPublish(seq);
    assert(wl_list_empty(&s->pending.frame_callbacks));
    assert(fc->seq == seq && fc->not_before_us > 0);
    assert(f.comp.callback_timer && f.comp.fallback_timer);
    fc->not_before_us = G_MAXINT64;
    f.comp.FireFrameCallbacks(seq + 100);  // Sequence alone cannot bypass pacing.
    f.ReadEvents();
    assert(f.destroyed[id] == 0 && f.done[id] == 0);
    fc->not_before_us = 1;
    f.comp.ArmCallbackTimer();
    f.Dispatch(f.comp.callback_timer);
    f.Completed(id);
    f.NoPublish(seq);
    assert(wl_list_empty(&f.comp.frame_callbacks));
  }

  uint32_t input_id;
  auto* input_fc = f.Frame(s, &input_id);
  s->pending.has_input = true;
  s->pending.input_infinite = true;
  f.Apply(s);
  f.NoPublish(seq);
  assert(f.Hit(5, 5) == s);
  input_fc->not_before_us = 1;
  f.Dispatch(f.comp.callback_timer);
  f.Completed(input_id);

  int cursor_updates = 0;
  f.comp.pointer_focus = s;
  f.comp.callbacks.cursor = [&](const wnv::CursorImage* image) {
    assert(image && image->kind == wnv::CursorImage::Kind::kImage);
    assert(image->width == 4 && image->height == 4 && image->pixels.size() == 64);
    assert(image->hotspot_x == -2 && image->hotspot_y == 3);
    ++cursor_updates;
  };
  cursor->pending.dx = 2;
  cursor->pending.dy = -3;
  pixman_region32_union_rect(&cursor->pending.damage, &cursor->pending.damage, 0, 0, 4, 4);
  uint32_t cursor_id;
  auto* cursor_fc = f.Frame(cursor, &cursor_id);
  f.Apply(cursor);
  assert(cursor_updates == 1 && cursor_fc->seq == 0 && cursor_fc->not_before_us > 0);
  f.NoPublish(seq);
  cursor_fc->not_before_us = 1;
  f.Dispatch(f.comp.callback_timer);
  f.Completed(cursor_id);
  f.NoPublish(seq);
  std::puts("PASS input-only, frame-only and cursor commits avoid publish and deliver wire callbacks");
}

void PresentationAndFallbackCallbacks() {
  Fixture f;
  auto* s = f.Add().s;
  auto* cursor = f.Add(true).s;
  f.comp.cursor_surface = cursor;
  f.Publish();
  const uint64_t old_seq = f.comp.published_seq;
  f.comp.bridge->presented_seq = old_seq;
  uint32_t visual_id;
  auto* visual_fc = f.Frame(s, &visual_id);
  pixman_region32_union_rect(&s->pending.damage, &s->pending.damage, 2, 2, 1, 1);
  f.Apply(s);
  assert(f.comp.publish_idle && visual_fc->seq == old_seq + 1);
  assert(visual_fc->not_before_us == 0);
  f.comp.FireFrameCallbacks(old_seq);
  assert(f.destroyed[visual_id] == 0);
  // Cursor callbacks must not wait for another surface's pending publication.
  uint32_t cursor_id;
  auto* cursor_fc = f.Frame(cursor, &cursor_id);
  const guint idle = f.comp.publish_idle;
  f.Apply(cursor);
  assert(f.comp.publish_idle == idle && f.comp.published_seq == old_seq);
  assert(cursor_fc->seq == 0 && cursor_fc->not_before_us > 0);
  cursor_fc->not_before_us = 1;
  // Finish cursor explicitly so dispatching GLib cannot accidentally publish first.
  f.comp.FireFrameCallbacks(old_seq);
  f.Completed(cursor_id);
  f.Publish();
  f.comp.OnPresented(old_seq);
  assert(f.destroyed[visual_id] == 0);
  f.comp.bridge->presented_seq = old_seq + 1;
  f.comp.OnPresented(old_seq + 1);
  f.Completed(visual_id);
  assert(wl_list_empty(&f.comp.frame_callbacks));
  assert(f.comp.fallback_timer == 0);

  // Neither commit is presented; completion must come from the fallback timer.
  uint32_t hidden_id, frame_id;
  auto* hidden_fc = f.Frame(s, &hidden_id);
  pixman_region32_union_rect(&s->pending.damage, &s->pending.damage, 3, 3, 1, 1);
  f.Apply(s);
  assert(hidden_fc->seq == f.comp.published_seq + 1);
  f.Publish();
  auto* frame_fc = f.Frame(s, &frame_id);
  f.Apply(s);
  f.NoPublish(old_seq + 2);
  assert(frame_fc->seq == old_seq + 2 && frame_fc->not_before_us > 0);
  assert(f.comp.callback_timer == 0);
  frame_fc->not_before_us = G_MAXINT64;
  f.comp.FireFrameCallbacks(f.comp.bridge->presented_seq.load());
  assert(f.destroyed[hidden_id] == 0 && f.destroyed[frame_id] == 0);
  f.Dispatch(f.comp.fallback_timer);
  f.Completed(hidden_id);
  assert(f.destroyed[frame_id] == 0 && f.comp.fallback_timer != 0);
  frame_fc->not_before_us = 1;
  f.Dispatch(f.comp.fallback_timer);
  f.Completed(frame_id);
  assert(wl_list_empty(&f.comp.frame_callbacks));
  f.NoPublish(old_seq + 2);
  f.comp.OnPresented(old_seq + 100);
  f.Completed(frame_id);
  std::puts("PASS presentation gating and no starvation when snapshots are never presented");
}

void CallbackTimerWaitsForPresentation() {
  Fixture f;
  auto* s = f.Add().s;
  auto* cursor = f.Add(true).s;
  f.Publish();
  uint32_t id, cursor_id;
  auto* fc = f.Frame(s, &id);
  f.Apply(s);
  assert(fc->seq == f.comp.published_seq && f.comp.callback_timer == 0);
  fc->not_before_us = g_get_monotonic_time() + 60000000;
  f.comp.bridge->presented_seq = f.comp.published_seq;
  f.comp.OnPresented(f.comp.published_seq);
  assert(f.comp.callback_timer);
  auto* timer = g_main_context_find_source_by_id(nullptr, f.comp.callback_timer);
  assert(g_source_get_ready_time(timer) == fc->not_before_us);
  auto* cursor_fc = f.Frame(cursor, &cursor_id);
  f.Apply(cursor);
  assert(cursor_fc->not_before_us < fc->not_before_us);
  assert(g_source_get_ready_time(timer) == cursor_fc->not_before_us);
  cursor_fc->not_before_us = 1;
  f.Dispatch(f.comp.callback_timer);
  f.Completed(cursor_id);
  assert(f.done[id] == 0 && f.comp.callback_timer);
  timer = g_main_context_find_source_by_id(nullptr, f.comp.callback_timer);
  assert(g_source_get_ready_time(timer) == fc->not_before_us);
  fc->not_before_us = 1;
  f.Dispatch(f.comp.callback_timer);
  f.Completed(id);
  assert(f.comp.callback_timer == 0);
  std::puts("PASS callback timers wait for presentation and wake only at eligible deadlines");
}

void UnpublishedDmabufRelease() {
  Fixture f;
  auto* s = f.Add().s;
  s->xdg->mapped = false;
  wnv::DmabufBuffer buffer;
  buffer.comp = &f.comp;
  buffer.resource = wl_resource_create(f.client, &wl_buffer_interface, 1, 2);
  assert(buffer.resource);
  f.released[2] = 0;
  buffer.content = std::make_shared<wnv::DmabufContent>(f.comp.bridge->graveyard);
  buffer.content->attribs.width = 64;
  buffer.content->attribs.height = 40;
  auto attach = [&] {
    buffer.users = 1;
    s->dmabuf_buffer = &buffer;
    s->dmabuf_content = buffer.content;
    s->shm.reset();
    s->buffer_width = 64;
    s->buffer_height = 40;
    s->has_content = true;
  };
  attach();
  buffer.users = 2;
  f.comp.ReleaseDmabuf(&buffer);
  f.ReadEvents();
  assert(f.released[2] == 0 && buffer.users == 1);
  f.comp.DropContent(s);
  f.ReadEvents();
  assert(f.released[2] == 1 && f.comp.pending_releases.empty());
  assert(f.comp.fallback_timer == 0 && f.comp.publish_idle == 0);
  attach();
  s->xdg->mapped = true;
  f.Publish();
  assert(buffer.release_after_seq == f.comp.published_seq);
  s->xdg->mapped = false;
  f.comp.DropContent(s);
  f.ReadEvents();
  assert(f.released[2] == 1 && buffer.release_pending && f.comp.fallback_timer);
  f.comp.OnPresented(f.comp.published_seq);
  assert(f.released[2] == 1 && buffer.release_pending);
  f.comp.scene_dirty = true;
  f.Publish();
  f.comp.OnPresented(f.comp.published_seq);
  f.ReadEvents();
  assert(f.released[2] == 2 && !buffer.release_pending && f.comp.pending_releases.empty());
  f.comp.bridge->presented_seq = f.comp.published_seq;
  attach();
  f.comp.DropContent(s);
  f.ReadEvents();
  assert(f.released[2] == 3 && f.comp.pending_releases.empty() && !f.comp.fallback_timer);
  std::puts("PASS unpublished DMA-BUF releases immediately while published content stays gated");
}

void HitListInvalidation() {
  Fixture f;
  auto& lower = f.Add();
  auto& upper = f.Add();
  auto* s = upper.s;
  f.Publish();
  assert(f.Hit(10, 10, 10, 10) == s && !f.comp.scene_dirty);
  s->pending.has_input = true;
  s->pending.input_infinite = false;
  f.Apply(s);
  f.NoPublish(1);
  assert(!f.comp.scene_dirty && f.Hit(10, 10) == lower.s);
  s->pending.has_input = true;
  pixman_region32_union_rect(&s->pending.input, &s->pending.input, 2, 3, 4, 5);
  f.Apply(s);
  f.NoPublish(1);
  assert(f.Hit(2, 3, 2, 3) == s);
  assert(f.Hit(6, 3) == lower.s && f.Hit(2, 8) == lower.s);
  s->pending.has_input = true;
  s->pending.input_infinite = true;
  f.Apply(s);
  assert(f.Hit(63, 39, 63, 39) == s);

  upper.xdg.has_pending_geometry = true;
  upper.xdg.pending_geometry = {-8, -4, 64, 40};
  f.Apply(s);
  assert(f.comp.scene_dirty && f.comp.publish_idle);
  assert(f.Hit(1, 1) == lower.s && f.Hit(10, 10, 2, 6) == s);
  f.Publish();
  s->pending.has_viewport_destination = true;
  s->pending.destination_w = 4;
  s->pending.destination_h = 6;
  f.Apply(s);
  assert(f.comp.scene_dirty);
  assert(f.Hit(11, 9, 3, 5) == s && f.Hit(12, 9) == lower.s);
  f.Publish();
  f.comp.pointer_focus = s;
  f.comp.implicit_grab = s;
  f.comp.touch_points.push_back({7, s, 8, 4});
  f.comp.DestroySurface(s);
  upper.s = nullptr;
  assert(upper.xdg.surface == nullptr && f.comp.scene_dirty);
  assert(f.comp.pointer_focus == nullptr && f.comp.implicit_grab == nullptr);
  assert(f.comp.touch_points.empty());
  assert(f.Hit(10, 5) == lower.s);
  for (const auto& entry : f.comp.scene) assert(entry.surface == lower.s);
  assert(f.comp.surfaces.size() == 1 && f.comp.toplevels.size() == 1);
  f.Publish();
  lower.s->pending.attached = true;
  f.Apply(lower.s);
  assert(f.comp.scene_dirty && f.Hit(10, 5) == nullptr);
  assert(f.comp.scene.empty());
  std::puts("PASS cached hit list observes input, geometry, size, destruction and unmap");
}
void RenderedFramesNotifyFlutter() {
  Fixture f;
  int available = 0;
  f.comp.callbacks.frame_available = [&] { ++available; };
  f.comp.bridge->owner = &f.comp;
  f.Publish();
  assert(available == 1);  // Flutter's vsync wait overlaps with rendering
  assert(f.comp.bridge->snapshot_seq.load() == f.comp.published_seq);
  // A frame Flutter asked for too early is announced again when finished.
  std::thread render([&] {
    f.comp.bridge->NotifyRendered();
    f.comp.bridge->NotifyRendered();
  });
  render.join();
  assert(available == 1);  // never called on the render thread
  while (g_main_context_iteration(nullptr, FALSE)) {}
  assert(available == 2);  // coalesced into one main-thread notification
  f.comp.bridge->NotifyRendered();
  f.comp.destroying = true;
  while (g_main_context_iteration(nullptr, FALSE)) {}
  assert(available == 2);
  f.comp.bridge->owner = nullptr;
  std::puts("PASS publication and late frames notify Flutter from the main thread");
}
}  // namespace

int main() {
  OpaqueAndImmutableState();
  NonVisualCommitsAndCallbacks();
  PresentationAndFallbackCallbacks();
  CallbackTimerWaitsForPresentation();
  UnpublishedDmabufRelease();
  HitListInvalidation();
  RenderedFramesNotifyFlutter();
  std::puts("PASS all state diagnostics (baseline setup, not a client performance result)");
}
