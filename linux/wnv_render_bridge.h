#ifndef WAYLAND_NATIVE_VIEW_WNV_RENDER_BRIDGE_H_
#define WAYLAND_NATIVE_VIEW_WNV_RENDER_BRIDGE_H_

#include <epoxy/gl.h>
#include <pixman.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "wnv_dmabuf.h"

namespace wnv {

class CompositorImpl;

// Owners may die on any thread; only the render thread deletes GL objects.
struct Graveyard {
  std::mutex mu;
  std::vector<GLuint> textures;
  std::vector<std::pair<EGLDisplay, EGLImageKHR>> images;
};

struct ShmUploadRect {
  int x = 0, y = 0, width = 0, height = 0;
  size_t offset = 0;
};

struct ShmUpload {
  uint64_t version = 0;
  bool full = false;
  std::vector<ShmUploadRect> rects;
  std::vector<uint8_t> pixels;
};

class ShmUploadPool : public std::enable_shared_from_this<ShmUploadPool> {
 public:
  std::shared_ptr<ShmUpload> Acquire(size_t bytes) {
    std::unique_ptr<ShmUpload> upload;
    {
      std::lock_guard<std::mutex> lock(mu_);
      auto reuse = idle_.end();
      for (auto it = idle_.begin(); it != idle_.end(); ++it) {
        if (reuse == idle_.end() ||
            ((*it)->pixels.capacity() >= bytes &&
             ((*reuse)->pixels.capacity() < bytes ||
              (*it)->pixels.capacity() < (*reuse)->pixels.capacity()))) reuse = it;
      }
      if (reuse != idle_.end()) {
        idle_bytes_ -= (*reuse)->pixels.capacity();
        upload = std::move(*reuse);
        idle_.erase(reuse);
      }
    }
    if (!upload) upload = std::make_unique<ShmUpload>();
    return std::shared_ptr<ShmUpload>(upload.release(), [pool = shared_from_this()](ShmUpload* p) {
      pool->Recycle(std::unique_ptr<ShmUpload>(p));
    });
  }

 private:
  void Recycle(std::unique_ptr<ShmUpload> upload) {
    constexpr size_t kMaxBytes = 64 * 1024 * 1024;
    const size_t bytes = upload->pixels.capacity();
    // Last-owner destruction and this mutex order all prior readers before reuse.
    std::lock_guard<std::mutex> lock(mu_);
    if (idle_.size() < 8 && bytes <= kMaxBytes - idle_bytes_) {
      idle_bytes_ += bytes;
      idle_.push_back(std::move(upload));
    }
  }

  std::mutex mu_;
  size_t idle_bytes_ = 0;
  std::vector<std::unique_ptr<ShmUpload>> idle_;
};

// Size/format changes create a new object to preserve published metadata.
struct ShmContent {
  ShmContent(std::shared_ptr<Graveyard> g, int w, int h, bool sw, bool op)
      : width(w), height(h), swizzle(sw), opaque(op), graveyard(std::move(g)) {}
  ~ShmContent();

  const int width, height;
  const bool swizzle;  // BGRA byte order
  const bool opaque;   // X* format: ignore alpha

  std::mutex mu;  // guards version and pending, never pixel copy or GL
  uint64_t version = 0;
  // Publishing must retain every unacknowledged delta, including skipped frames.
  std::vector<std::shared_ptr<const ShmUpload>> pending;

  std::shared_ptr<ShmUploadPool> staging_pool = std::make_shared<ShmUploadPool>();

  // Render-thread-only state.
  GLuint tex = 0;
  uint64_t uploaded_version = 0;

  std::shared_ptr<Graveyard> graveyard;
};

struct DmabufContent {
  explicit DmabufContent(std::shared_ptr<Graveyard> g) : graveyard(std::move(g)) {}
  ~DmabufContent();

  DmabufAttribs attribs;  // owns the plane fds

  // Render-thread-only state.
  EGLDisplay image_display = EGL_NO_DISPLAY;
  EGLImageKHR image = EGL_NO_IMAGE_KHR;
  GLuint tex = 0;
  bool import_failed = false;

  std::shared_ptr<Graveyard> graveyard;
};

struct DrawItem {
  uint64_t surface_id = 0;
  std::shared_ptr<ShmContent> shm;
  uint64_t shm_version = 0;
  // Captured together under shm->mu; later commits cannot mutate these patches.
  std::vector<std::shared_ptr<const ShmUpload>> shm_uploads;
  std::shared_ptr<DmabufContent> dmabuf;
  double x = 0, y = 0, w = 0, h = 0;  // output logical coordinates
  float u0 = 0, v0 = 0, u1 = 1, v1 = 1;  // normalized buffer coordinates, top-left origin
  bool opaque = false;
};

class DamageRegion {
 public:
  DamageRegion() { pixman_region32_init(&region); }
  ~DamageRegion() { pixman_region32_fini(&region); }
  DamageRegion(const DamageRegion& other) : DamageRegion() {
    pixman_region32_copy(&region, &other.region);
  }
  DamageRegion& operator=(const DamageRegion& other) {
    if (this != &other) pixman_region32_copy(&region, &other.region);
    return *this;
  }
  void Clear() { pixman_region32_clear(&region); }
  void Add(const DamageRegion& other) {
    pixman_region32_union(&region, &region, &other.region);
    Limit();
  }
  void Add(int x, int y, int w, int h) {
    if (w > 0 && h > 0) pixman_region32_union_rect(&region, &region, x, y, w, h);
    Limit();
  }
  bool empty() const { return !pixman_region32_not_empty(&region); }
  pixman_region32_t region;

 private:
  void Limit() {
    if (pixman_region32_n_rects(&region) <= 64) return;
    const pixman_box32_t bounds = *pixman_region32_extents(&region);
    pixman_region32_reset(&region, &bounds);
  }
};

struct Snapshot {
  uint64_t seq = 0;
  DamageRegion damage;
  int out_w = 0, out_h = 0;  // physical pixels
  double scale = 1.0;
  float bg[4] = {0, 0, 0, 0};  // premultiplied RGBA
  std::vector<DrawItem> items;  // bottom to top
};

// Output textures rendered in rotation: one shown by Flutter, one ready, one being drawn.
constexpr int kOutputCount = 3;

class RenderBridge : public std::enable_shared_from_this<RenderBridge> {
 public:
  RenderBridge() : graveyard(std::make_shared<Graveyard>()) {}

  // Any thread; the main thread then runs CompositorImpl::OnPresented / OnRendered.
  void NotifyPresented(uint64_t seq);
  void NotifyRendered();

  std::mutex mu;  // guards snapshot, pending_damage and capture_path
  std::condition_variable wake;  // the render thread waits here for snapshots and captures
  std::shared_ptr<const Snapshot> snapshot;
  std::atomic<uint64_t> snapshot_seq{0};  // snapshot->seq, readable without mu
  // Damage published since each output texture was last drawn.
  DamageRegion pending_damage[kOutputCount];
  std::string capture_path;
  std::atomic<uint64_t> presented_seq{0};
  std::atomic<bool> presented_pending{false};
  std::atomic<bool> rendered_pending{false};
  std::shared_ptr<Graveyard> graveyard;
  CompositorImpl* owner = nullptr;  // main thread only
};

}  // namespace wnv

#endif  // WAYLAND_NATIVE_VIEW_WNV_RENDER_BRIDGE_H_
