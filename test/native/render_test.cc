// In-memory scene/staging regression tests using real surfaceless EGL readback. Most tests
// drive the render step on this thread, between publications, so GL call counts are exact;
// ThreadedRendering covers the real render thread.
#ifdef NDEBUG
#error "render_test requires assertions"
#endif
#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <thread>

#include "wnv_internal.h"

namespace trace {
wnv::ShmContent* upload_content = nullptr;
void CheckUploadLock() {
  if (!upload_content) return;
  bool available = false;
  std::thread probe([&] {
    available = upload_content->mu.try_lock();
    if (available) upload_content->mu.unlock();
  });
  probe.join();
  assert(available);
}
struct Calls {
  int scissors = 0, uploads = 0, draws = 0;
  size_t scissor_area = 0, upload_bytes = 0;
} calls;
// Wrap only this translation unit, forwarding through epoxy's real dispatch.
void Scissor(GLint x, GLint y, GLsizei w, GLsizei h) {
  ++calls.scissors;
  calls.scissor_area += static_cast<size_t>(w) * h;
  glScissor(x, y, w, h);
}
void Image(GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h,
           GLint border, GLenum format, GLenum type, const void* pixels) {
  if (pixels) {
    CheckUploadLock();
    ++calls.uploads;
    calls.upload_bytes += static_cast<size_t>(w) * h * 4;
  }
  glTexImage2D(target, level, internal, w, h, border, format, type, pixels);
}
void SubImage(GLenum target, GLint level, GLint x, GLint y, GLsizei w,
              GLsizei h, GLenum format, GLenum type, const void* pixels) {
  CheckUploadLock();
  ++calls.uploads;
  calls.upload_bytes += static_cast<size_t>(w) * h * 4;
  glTexSubImage2D(target, level, x, y, w, h, format, type, pixels);
}
void Draw(GLenum mode, GLint first, GLsizei count) {
  ++calls.draws;
  glDrawArrays(mode, first, count);
  assert(glGetError() == GL_NO_ERROR);
}
}  // namespace trace
#undef glScissor
#undef glTexImage2D
#undef glTexSubImage2D
#undef glDrawArrays
#define glScissor trace::Scissor
#define glTexImage2D trace::Image
#define glTexSubImage2D trace::SubImage
#define glDrawArrays trace::Draw
#include "wnv_renderer.cc"
#undef glScissor
#undef glTexImage2D
#undef glTexSubImage2D
#undef glDrawArrays

namespace {
using Pixel = std::array<uint8_t, 4>;
using Image = std::vector<Pixel>;
constexpr Pixel kClear{0, 0, 0, 0}, kRed{255, 0, 0, 255};
constexpr Pixel kGreen{0, 255, 0, 255}, kBlue{0, 0, 255, 255};
constexpr Pixel kBase{31, 63, 95, 255};
constexpr int kSize = 32;

size_t Area(const wnv::DamageRegion& damage) {
  int n = 0;
  const auto* boxes = pixman_region32_rectangles(&damage.region, &n);
  size_t area = 0;
  for (int i = 0; i < n; ++i)
    area += static_cast<size_t>(boxes[i].x2 - boxes[i].x1) * (boxes[i].y2 - boxes[i].y1);
  return area;
}
void Paint(Image& image, int stride, int x, int y, int w, int h, Pixel color) {
  for (int row = y; row < y + h; ++row)
    for (int col = x; col < x + w; ++col) image[row * stride + col] = color;
}
struct Patch { int x, y, w, h; Pixel color; };
struct Layer {
  wnv::Surface s;
  wnv::XdgSurface xdg;
  Layer() {
    pixman_region32_init(&s.input);
    pixman_region32_init(&s.opaque);
  }
  ~Layer() {
    pixman_region32_fini(&s.input);
    pixman_region32_fini(&s.opaque);
  }
};
struct Fixture {
  wnv::CompositorImpl comp{{}, {}};
  std::vector<std::unique_ptr<Layer>> layers;
  std::unique_ptr<wnv::Renderer> renderer;
  explicit Fixture(int w = kSize, int h = kSize, bool threaded = false) {
    comp.bridge = std::make_shared<wnv::RenderBridge>();
    // No Wayland display is needed here; notification must not call OnPresented.
    assert(comp.bridge->owner == nullptr);
    comp.view_w = w;
    comp.view_h = h;
    renderer = std::make_unique<wnv::Renderer>(comp.bridge, threaded);
    // The current context stands in for Flutter's raster context.
    assert(renderer->EnsureContext(eglGetCurrentDisplay(), eglGetCurrentContext()));
  }
  ~Fixture() {
    comp.toplevels.clear();
    comp.scene.clear();
    {
      std::lock_guard<std::mutex> lock(comp.bridge->mu);
      comp.bridge->snapshot.reset();
    }
    layers.clear();  // Queue content textures before the renderer drains its graveyard.
    renderer.reset();
  }
  Layer& Add(int w, int h, Pixel color, bool opaque = true) {
    auto layer = std::make_unique<Layer>();
    auto& s = layer->s;
    s.comp = &comp;
    s.id = comp.next_object_id++;
    s.role = wnv::SurfaceRole::kXdg;
    s.xdg = &layer->xdg;
    s.children.push_back(nullptr);
    s.has_content = true;
    s.buffer_width = w;
    s.buffer_height = h;
    s.shm = std::make_shared<wnv::ShmContent>(comp.bridge->graveyard, w, h, false, false);
    if (opaque) pixman_region32_union_rect(&s.opaque, &s.opaque, 0, 0, w, h);
    auto& xs = layer->xdg;
    xs.comp = &comp;
    xs.surface = &s;
    xs.role = wnv::XdgRole::kToplevel;
    xs.initial_commit = xs.mapped = true;
    comp.toplevels.push_back(&xs);
    comp.scene_dirty = true;
    layers.push_back(std::move(layer));
    Full(*layers.back(), Image(w * h, color));
    return *layers.back();
  }
  void Damage(Layer& layer, std::initializer_list<Patch> patches) {
    wnv::SurfaceState state;
    for (const auto& p : patches)
      pixman_region32_union_rect(&state.damage, &state.damage, p.x, p.y, p.w, p.h);
    comp.ApplySurfaceState(&layer.s, &state);
  }
  void Full(Layer& layer, const Image& pixels) {
    auto c = layer.s.shm;
    assert(pixels.size() == static_cast<size_t>(c->width) * c->height);
    auto upload = std::make_shared<wnv::ShmUpload>();
    upload->full = true;
    upload->rects.push_back({0, 0, c->width, c->height, 0});
    for (const auto& p : pixels) upload->pixels.insert(upload->pixels.end(), p.begin(), p.end());
    {
      std::lock_guard<std::mutex> lock(c->mu);  // a render thread may be retiring uploads
      upload->version = ++c->version;
      c->pending = {upload};
    }
    Damage(layer, {{0, 0, layer.s.width(), layer.s.height(), kClear}});
  }
  void Patches(Layer& layer, std::initializer_list<Patch> patches) {
    auto c = layer.s.shm;
    auto upload = std::make_shared<wnv::ShmUpload>();
    for (const auto& p : patches) {
      upload->rects.push_back({p.x, p.y, p.w, p.h, upload->pixels.size()});
      for (int i = 0; i < p.w * p.h; ++i)
        upload->pixels.insert(upload->pixels.end(), p.color.begin(), p.color.end());
    }
    {
      std::lock_guard<std::mutex> lock(c->mu);
      upload->version = ++c->version;
      c->pending.push_back(upload);
    }
    Damage(layer, patches);
  }
  std::shared_ptr<const wnv::Snapshot> Publish() {
    // Drive publication synchronously, rather than leaving a duplicate GLib idle.
    if (comp.publish_idle) g_source_remove(comp.publish_idle);
    comp.publish_idle = 0;
    comp.PublishSnapshot();
    return comp.bridge->snapshot;
  }
  // One render-thread step, run here with the renderer's context current.
  void Draw() {
    const EGLDisplay display = eglGetCurrentDisplay();
    const EGLContext flutter = eglGetCurrentContext();
    assert(eglMakeCurrent(renderer->display(), renderer->surface(), renderer->surface(),
                          renderer->context()));
    assert(renderer->RenderPending());
    assert(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, flutter));
  }
  GLuint Populate(const char* label) {
    uint32_t target = 0, texture = 0, width = 0, height = 0;
    GError* error = nullptr;
    const bool ok = renderer->Populate(&target, &texture, &width, &height, &error);
    if (!ok) std::fprintf(stderr, "%s: %s\n", label, error ? error->message : "Populate failed");
    assert(ok && error == nullptr && target == GL_TEXTURE_2D);
    populated_w = width;
    populated_h = height;
    return texture;
  }
  uint32_t populated_w = 0, populated_h = 0;
  // Draw, then hand the newest output to "Flutter".
  GLuint Check(const char* label, const Image& expected, int w = kSize, int h = kSize) {
    trace::calls = {};
    Draw();
    return Verify(label, Populate(label), expected, w, h);
  }
  // Threaded: let "Flutter" poll until the render thread produced the published snapshot.
  GLuint Present(const char* label, const Image& expected, int w = kSize, int h = kSize) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    GLuint texture = 0;
    for (;;) {
      texture = Populate(label);
      if (comp.bridge->presented_seq.load() == comp.published_seq) break;
      assert(std::chrono::steady_clock::now() < deadline);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return Verify(label, texture, expected, w, h);
  }
  GLuint Verify(const char* label, GLuint texture, const Image& expected, int w, int h) {
    assert(populated_w == static_cast<uint32_t>(w) && populated_h == static_cast<uint32_t>(h));
    assert(expected.size() == static_cast<size_t>(w) * h);
    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    assert(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    Image pixels(w * h);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    assert(glGetError() == GL_NO_ERROR);
    glDeleteFramebuffers(1, &fbo);
    // Flutter's texture convention puts logical y=0 in GL row 0.
    for (size_t i = 0; i < pixels.size(); ++i) {
      for (int c = 0; c < 4; ++c) {
        if (std::abs(int(pixels[i][c]) - int(expected[i][c])) <= 1) continue;
        std::fprintf(stderr, "%s (%zu,%zu) channel %d: got %u expected %u\n",
                     label, i % w, i / w, c, pixels[i][c], expected[i][c]);
        std::abort();
      }
    }
    std::printf("PASS %s\n", label);
    return texture;
  }
  void Both(const char* label, const Image& expected, int w = kSize, int h = kSize) {
    Publish();
    const GLuint first = Check(label, expected, w, h);
    Publish();
    assert(Check(label, expected, w, h) != first);
    for (int i = 0; i < kPingPong; ++i) assert(comp.bridge->pending_damage[i].empty());
  }
  // Frames that Flutter takes one by one alternate between two outputs; the third only joins
  // when a frame is drawn before Flutter took the previous one.
  static constexpr int kPingPong = 2;
};

void SparseAndDroppedSnapshots() {
  Fixture f;
  auto& layer = f.Add(kSize, kSize, kBase);
  trace::upload_content = layer.s.shm.get();
  Image expected(kSize * kSize, kBase);
  f.Both("warm both pingpong outputs", expected);
  f.Patches(layer, {{0, 0, 2, 2, kRed}, {30, 30, 2, 2, kBlue}});
  Paint(expected, kSize, 0, 0, 2, 2, kRed);
  Paint(expected, kSize, 30, 30, 2, 2, kBlue);
  const auto sparse = f.Publish();
  // Surface damage conservatively expands each 2x2 corner to 3x3.
  assert(Area(sparse->damage) == 18);
  for (int i = 0; i < Fixture::kPingPong; ++i) assert(Area(f.comp.bridge->pending_damage[i]) == 18);
  f.Check("sparse corners preserve every untouched pixel", expected);
  assert(trace::calls.scissors == 2 && trace::calls.scissor_area == 18);
  assert(trace::calls.uploads == 2 && trace::calls.upload_bytes == 32);
  f.Publish();
  const GLuint current = f.Check("other warmed texture retains pending corner damage", expected);
  assert(trace::calls.scissor_area == 18 && trace::calls.uploads == 0);
  assert(f.Check("same sequence does not draw or upload", expected) == current);
  assert(trace::calls.scissors == 0 && trace::calls.uploads == 0 && trace::calls.draws == 0);

  const Patch skipped[] = {{30, 0, 2, 2, kGreen}, {0, 30, 2, 2, kRed},
                           {0, 0, 2, 2, kBlue}};
  for (const auto& p : skipped) {
    f.Patches(layer, {p});
    Paint(expected, kSize, p.x, p.y, p.w, p.h, p.color);
    f.Publish();
  }
  assert(f.comp.bridge->snapshot->items[0].shm_uploads.size() == 3);
  assert(Area(f.comp.bridge->snapshot->damage) == 9);
  for (int i = 0; i < Fixture::kPingPong; ++i) assert(Area(f.comp.bridge->pending_damage[i]) == 27);
  f.Check("dropped snapshots accumulate disjoint damage and SHM deltas", expected);
  assert(trace::calls.scissor_area == 27 && trace::calls.uploads == 3);
  assert(layer.s.shm->uploaded_version == 5 && layer.s.shm->pending.empty());
  f.Publish();
  f.Check("dropped damage also reaches the other pingpong output", expected);
  assert(trace::calls.scissor_area == 27 && trace::calls.uploads == 0);
  // Flutter does not take a frame before the next one is drawn: the newest replaces it and is
  // drawn into the third, never used output.
  f.Patches(layer, {{14, 14, 2, 2, kGreen}});
  Paint(expected, kSize, 14, 14, 2, 2, kGreen);
  f.Publish();
  f.Draw();
  f.Patches(layer, {{16, 16, 2, 2, kBlue}});
  Paint(expected, kSize, 16, 16, 2, 2, kBlue);
  f.Publish();
  const auto skipped_seq = f.comp.published_seq;
  f.Check("an untaken frame is superseded by the newest", expected);
  assert(trace::calls.scissor_area == kSize * kSize && trace::calls.uploads == 1);
  assert(f.comp.bridge->presented_seq.load() == skipped_seq);
  f.Patches(layer, {{18, 18, 2, 2, kGreen}});
  Paint(expected, kSize, 18, 18, 2, 2, kGreen);
  f.Publish();
  f.Check("the superseded output catches up through its accumulated damage", expected);
  f.Publish();
  f.Check("the previously shown output catches up too", expected);
  trace::upload_content = nullptr;
}

void ImmutableSnapshot() {
  Fixture f;
  auto& layer = f.Add(kSize, kSize, kRed);
  const auto old = f.Publish();
  const auto old_upload = old->items[0].shm_uploads[0];
  f.Full(layer, Image(kSize * kSize, kGreen));
  assert(layer.s.shm->pending[0] != old_upload);
  f.Check("old published snapshot ignores newer pending full upload", Image(kSize * kSize, kRed));
  assert(layer.s.shm->uploaded_version == 1 && layer.s.shm->pending.size() == 1);
  assert(layer.s.shm->pending[0]->version == 2);
  f.Both("new full upload replaces old pixels on both outputs", Image(kSize * kSize, kGreen));
  assert(old->items[0].shm_version == 1 && old_upload->pixels[0] == 255);
  assert(old_upload->pixels[1] == 0 && layer.s.shm->uploaded_version == 2);
}

void TransparentAndOccluded() {
  {
    Fixture f;
    auto& lower = f.Add(kSize, kSize, kRed);
    auto& upper = f.Add(kSize, kSize, Pixel{0, 0, 128, 128}, false);
    Image expected(kSize * kSize, Pixel{127, 0, 128, 255});
    f.Both("transparent foreground blends over lower layer", expected);
    f.Patches(lower, {{0, 0, 2, 2, kGreen}});
    Paint(expected, kSize, 0, 0, 2, 2, Pixel{0, 127, 128, 255});
    f.Publish();
    f.Check("background damage redraws unchanged transparent foreground", expected);
    assert(trace::calls.scissor_area == 9 && trace::calls.draws == 2);
    assert(trace::calls.uploads == 1 && upper.s.shm->uploaded_version == 1);
    f.Publish();
    f.Check("transparent blend survives other pingpong output", expected);
    assert(trace::calls.scissor_area == 9 && trace::calls.uploads == 0);
  }
  {
    Fixture f;
    auto& lower = f.Add(kSize, kSize, kRed);
    auto& upper = f.Add(kSize, kSize, kGreen);
    f.Publish();
    f.Check("opaque cover never uploads lower layer", Image(kSize * kSize, kGreen));
    assert(trace::calls.uploads == 1 && trace::calls.draws == 1);
    assert(lower.s.shm->tex == 0 && lower.s.shm->uploaded_version == 0);
    assert(lower.s.shm->pending.size() == 1);
    f.Publish();
    f.Check("opaque cover warms second output without lower uploads", Image(kSize * kSize, kGreen));
    assert(trace::calls.uploads == 0 && lower.s.shm->tex == 0);
    f.Patches(lower, {{0, 0, 2, 2, kBlue}});
    f.Publish();
    f.Check("hidden lower damage remains staged, not uploaded", Image(kSize * kSize, kGreen));
    assert(trace::calls.scissor_area == 9 && trace::calls.uploads == 0);
    assert(lower.s.shm->uploaded_version == 0 && lower.s.shm->pending.size() == 2);
    upper.s.shm.reset();
    upper.s.dmabuf_content = std::make_shared<wnv::DmabufContent>(f.comp.bridge->graveyard);
    upper.s.dmabuf_content->import_failed = true;  // Deterministic, no GPU-specific fd needed.
    upper.s.full_damage = true;
    f.Publish();
    Image revealed(kSize * kSize, kRed);
    Paint(revealed, kSize, 0, 0, 2, 2, kBlue);
    f.Check("failed covering import renders all retained lower uploads", revealed);
    assert(trace::calls.uploads == 2 && lower.s.shm->uploaded_version == 2);
    assert(lower.s.shm->pending.empty());
    f.Both("failed cover remains harmless on warmed outputs", revealed);
  }
}

void DeclaredOpaqueAlpha() {
  Fixture f;
  f.comp.config.background_argb = 0xff00ff00;
  auto& layer = f.Add(kSize, kSize, Pixel{64, 0, 0, 64});
  f.Both("declared opaque coverage cannot punch holes through an opaque background",
         Image(kSize * kSize, Pixel{64, 0, 0, 255}));
  f.Patches(layer, {{0, 0, 2, 2, Pixel{0, 0, 0, 0}}});
  Image expected(kSize * kSize, Pixel{64, 0, 0, 255});
  Paint(expected, kSize, 0, 0, 2, 2, Pixel{0, 0, 0, 255});
  f.Both("zero-alpha damage remains opaque on both outputs", expected);
  wnv::SurfaceState state;
  state.has_opaque = true;
  f.comp.ApplySurfaceState(&layer.s, &state);
  expected.assign(kSize * kSize, Pixel{64, 191, 0, 255});
  Paint(expected, kSize, 0, 0, 2, 2, kGreen);
  f.Both("removing opaque declaration restores premultiplied blending", expected);
}

void MoveUnmapEmptyResize() {
  Fixture f;
  auto& lower = f.Add(kSize, kSize, kRed);
  auto& upper = f.Add(8, 8, kGreen);
  Image expected(kSize * kSize, kRed);
  Paint(expected, kSize, 0, 0, 8, 8, kGreen);
  f.Both("small foreground baseline", expected);
  upper.xdg.has_pending_geometry = true;
  upper.xdg.pending_geometry = {-16, -8, 8, 8};
  wnv::SurfaceState state;
  f.comp.ApplySurfaceState(&upper.s, &state);
  expected.assign(kSize * kSize, kRed);
  Paint(expected, kSize, 16, 8, 8, 8, kGreen);
  f.Both("move damages old and new geometry", expected);
  state.attached = true;  // A real null-buffer ApplySurfaceState unmap.
  f.comp.ApplySurfaceState(&upper.s, &state);
  f.Both("unmap restores previously covered background", Image(kSize * kSize, kRed));
  state.attached = true;
  f.comp.ApplySurfaceState(&lower.s, &state);
  f.Both("empty scene clears both previous outputs", Image(kSize * kSize, kClear));
  f.comp.Resize(20, 12, 1.5);
  f.Both("resize and DPR invalidate both output textures", Image(30 * 18, kClear), 30, 18);
}

void ViewportSampling() {
  Fixture f(8, 8);
  auto& layer = f.Add(8, 8, kRed);
  Image gradient(64);
  for (int y = 0; y < 8; ++y)
    for (int x = 0; x < 8; ++x) gradient[y * 8 + x] = Pixel{uint8_t(x * 32), uint8_t(y * 32), 64, 255};
  f.Full(layer, gradient);
  f.Both("viewport source pattern baseline", gradient, 8, 8);
  wnv::SurfaceState state;
  state.has_scale = true;
  state.scale = 2;
  state.has_viewport_source = true;
  state.source_x = state.source_y = 1;
  state.source_w = state.source_h = 2;
  state.has_viewport_destination = true;
  state.destination_w = state.destination_h = 4;
  f.comp.ApplySurfaceState(&layer.s, &state);
  Image expected(64, kClear);
  for (int y = 0; y < 4; ++y)
    for (int x = 0; x < 4; ++x) expected[y * 8 + x] = gradient[(y + 2) * 8 + x + 2];
  f.Both("buffer scale and viewport crop select exact texels", expected, 8, 8);
  const auto& item = f.comp.bridge->snapshot->items[0];
  assert(item.u0 == .25f && item.v0 == .25f && item.u1 == .75f && item.v1 == .75f);
  assert(!item.opaque);  // Filtering may reach outside the claimed opaque crop.
  f.comp.Resize(4, 4, 2);
  for (int y = 0; y < 8; ++y)
    for (int x = 0; x < 8; ++x) expected[y * 8 + x] = Pixel{uint8_t(56 + x * 16), uint8_t(56 + y * 16), 64, 255};
  f.Both("viewport linear sampling at physical output scale", expected, 8, 8);
}

void ContextChangeReimports(EGLDisplay display, EGLConfig config) {
  const EGLContext original = eglGetCurrentContext();
  const EGLint attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
  EGLContext replacement = eglCreateContext(display, config, EGL_NO_CONTEXT, attrs);
  assert(replacement != EGL_NO_CONTEXT);
  {
    Fixture f;
    auto& layer = f.Add(kSize, kSize, kRed);
    Image expected(kSize * kSize, kRed);
    f.Both("context-switch baseline", expected);
    assert(layer.s.shm->pending.empty());  // retired: only the render context holds the pixels
    assert(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, replacement));
    trace::calls = {};
    f.Verify("a new Flutter context imports the shown frame again",
             f.Populate("new Flutter context"), expected, kSize, kSize);
    assert(trace::calls.draws == 0 && trace::calls.uploads == 0);
    // Names imported into the original context wait until it is current again.
    assert(wnv::g_orphans.size() == Fixture::kPingPong);
    for (const auto& orphan : wnv::g_orphans) assert(orphan.first == original);
    f.Patches(layer, {{4, 4, 2, 2, kGreen}});
    Paint(expected, kSize, 4, 4, 2, 2, kGreen);
    f.Publish();
    f.Check("later frames reach the new context", expected);
  }
  assert(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, original));
  {
    Fixture fresh;
    fresh.Add(kSize, kSize, kGreen);
    fresh.Both("orphaned imports are deleted in their own context", Image(kSize * kSize, kGreen));
    assert(wnv::g_orphans.empty());
  }
  eglDestroyContext(display, replacement);
  std::puts("PASS a Flutter context change re-imports output images without redrawing");
}

void InvalidVersions() {
  // Publish malformed metadata through the compositor, never directly to the bridge.
  Fixture f;
  f.Add(kSize, kSize, kRed);
  auto& upper = f.Add(kSize, kSize, kGreen);
  auto c = upper.s.shm;
  const auto full1 = c->pending[0];
  c->version = 2;  // Snapshot promises a version its retained uploads cannot reach.
  f.Publish();
  f.Check("missing target version cannot occlude lower layer", Image(kSize * kSize, kRed));
  assert(c->tex == 0 && c->uploaded_version == 0 && c->pending[0] == full1);
  c->version = 1;
  upper.s.full_damage = true;
  f.Both("valid immutable chain recovers after version rejection", Image(kSize * kSize, kGreen));
  assert(c->uploaded_version == 1);
  auto gap = std::make_shared<wnv::ShmUpload>();
  gap->version = 3;
  gap->rects.push_back({0, 0, 1, 1, 0});
  gap->pixels = {0, 0, 255, 255};
  c->pending = {gap};
  c->version = 3;
  upper.s.full_damage = true;
  f.Publish();
  f.Check("missing intermediate delta must not partially upload or ack", Image(kSize * kSize, kRed));
  assert(trace::calls.uploads == 0 && c->uploaded_version == 1);
  assert(c->pending[0] == gap);
  f.Full(upper, Image(kSize * kSize, kBlue));
  const auto full4 = c->pending[0];
  c->version = 2;  // The only pending full belongs to a future snapshot.
  f.Publish();
  f.Check("future full must not satisfy an older snapshot", Image(kSize * kSize, kRed));
  assert(trace::calls.uploads == 0 && c->uploaded_version == 1 && c->pending[0] == full4);
  c->version = 4;
  upper.s.full_damage = true;
  f.Both("full upload supersedes missing deltas", Image(kSize * kSize, kBlue));
  c->version = 1;
  c->pending = {full1};
  upper.s.full_damage = true;
  f.Publish();
  f.Check("stale snapshot cannot reuse newer shared texture pixels", Image(kSize * kSize, kRed));
  assert(trace::calls.uploads == 0 && c->uploaded_version == 4);
  assert(c->pending[0] == full1);
}
void LateFrameNotifies() {
  // Publication marks the Flutter texture; the renderer adds a mark only for a frame that
  // Flutter came for before it was drawn.
  Fixture f;
  auto& layer = f.Add(kSize, kSize, kRed);
  Image expected(kSize * kSize, kRed);
  f.Publish();
  f.Check("frame drawn before Flutter came", expected);
  assert(!f.comp.bridge->rendered_pending);
  f.Patches(layer, {{2, 2, 2, 2, kGreen}});
  f.Publish();
  const GLuint stale = f.Populate("Flutter came before the frame was drawn");
  f.Verify("and keeps showing the previous frame", stale, expected, kSize, kSize);
  assert(!f.comp.bridge->rendered_pending);
  f.Draw();
  assert(f.comp.bridge->rendered_pending);
  while (g_main_context_iteration(nullptr, FALSE)) {}
  assert(!f.comp.bridge->rendered_pending);
  Paint(expected, kSize, 2, 2, 2, 2, kGreen);
  assert(f.Verify("the late frame is taken next", f.Populate("late frame"), expected, kSize,
                  kSize) != stale);
  assert(!f.comp.bridge->rendered_pending);
}

void ThreadedRendering() {
  Fixture f(kSize, kSize, /*threaded=*/true);
  auto& layer = f.Add(kSize, kSize, kRed);
  Image expected(kSize * kSize, kRed);
  f.Publish();
  const GLuint first = f.Present("render thread draws the published frame", expected);
  f.Patches(layer, {{4, 4, 2, 2, kGreen}});
  Paint(expected, kSize, 4, 4, 2, 2, kGreen);
  f.Publish();
  assert(f.Present("render thread draws damage into another output", expected) != first);
  for (int i = 0; i < 6; ++i) {
    // Snapshots faster than "Flutter" takes them: only the newest has to be shown.
    f.Patches(layer, {{8 + 3 * i, 20, 2, 2, kBlue}});
    Paint(expected, kSize, 8 + 3 * i, 20, 2, 2, kBlue);
    f.Publish();
  }
  f.Present("render thread converges on the newest of unconsumed frames", expected);
  f.comp.Resize(20, 12, 1.0);
  f.Publish();
  Image resized(20 * 12);
  for (int y = 0; y < 12; ++y)
    for (int x = 0; x < 20; ++x) resized[y * 20 + x] = expected[y * kSize + x];
  f.Present("render thread follows a resize", resized, 20, 12);
}
}  // namespace

int main() {
  const auto& egl = wnv::GetEglProcs();
  assert(egl.get_platform_display);
  EGLDisplay display = egl.get_platform_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
  assert(display != EGL_NO_DISPLAY && eglInitialize(display, nullptr, nullptr));
  assert(eglBindAPI(EGL_OPENGL_ES_API));
  const EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
  EGLConfig config;
  EGLint count = 0;
  assert(eglChooseConfig(display, attrs, &config, 1, &count) && count);
  const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
  EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctx_attrs);
  assert(context != EGL_NO_CONTEXT);
  assert(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context));
  SparseAndDroppedSnapshots();
  ImmutableSnapshot();
  TransparentAndOccluded();
  DeclaredOpaqueAlpha();
  MoveUnmapEmptyResize();
  ViewportSampling();
  InvalidVersions();
  ContextChangeReimports(display, config);
  LateFrameNotifies();
  ThreadedRendering();
  eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  eglDestroyContext(display, context);
  eglTerminate(display);
  std::puts("PASS all render diagnostics (in-memory setup, not a client performance result)");
}
