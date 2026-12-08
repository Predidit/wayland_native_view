// Internal data model of the nested compositor. Not part of the plugin API.

#ifndef WAYLAND_NATIVE_VIEW_WNV_INTERNAL_H_
#define WAYLAND_NATIVE_VIEW_WNV_INTERNAL_H_

#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <glib.h>
#include <pixman.h>
#include <sys/types.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <xkbcommon/xkbcommon.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "linux-dmabuf-v1-server-protocol.h"
#include "server-decoration-server-protocol.h"
#include "viewporter-server-protocol.h"
#include "wnv_compositor.h"
#include "xdg-decoration-unstable-v1-server-protocol.h"
#include "xdg-shell-server-protocol.h"

#define WNV_LOG(...) g_message("[wayland_native_view] " __VA_ARGS__)
#define WNV_WARN(...) g_warning("[wayland_native_view] " __VA_ARGS__)

namespace wnv {

// Global protocol versions we implement.
constexpr int kCompositorVersion = 6;
constexpr int kSubcompositorVersion = 1;
constexpr int kOutputVersion = 4;
constexpr int kSeatVersion = 7;
constexpr int kXdgWmBaseVersion = 5;
constexpr int kDmabufVersion = 4;
constexpr int kDataDeviceManagerVersion = 3;
constexpr int kViewporterVersion = 1;

constexpr uint64_t kDrmFormatModInvalid = 0x00ffffffffffffffULL;
constexpr uint64_t kDrmFormatModLinear = 0;

// ===========================================================================
// Render-thread shared data
// ===========================================================================

// GL objects whose owners died on a thread without the GL context. They are
// deleted by the renderer on the raster thread.
struct Graveyard {
  std::mutex mu;
  std::vector<GLuint> textures;
  std::vector<std::pair<EGLDisplay, EGLImageKHR>> images;
};

// CPU copy of the latest wl_shm buffer of a surface. The client buffer is
// released right after the copy so clients never wait for Flutter.
struct ShmContent {
  explicit ShmContent(std::shared_ptr<Graveyard> g) : graveyard(std::move(g)) {}
  ~ShmContent();

  std::mutex mu;  // guards everything below
  int width = 0, height = 0;  // pixels
  bool swizzle = true;        // memory order is B,G,R,A (ARGB8888 family)
  bool opaque = false;        // X* formats: ignore alpha
  std::vector<uint8_t> pixels;  // tightly packed, width * 4 bytes per row
  uint64_t version = 0;
  // Area changed since the last upload (buffer pixels).
  bool dirty_full = true;
  int dirty_x0 = 0, dirty_y0 = 0, dirty_x1 = 0, dirty_y1 = 0;

  // Owned by the render thread.
  GLuint tex = 0;
  int tex_w = 0, tex_h = 0;
  uint64_t uploaded_version = 0;

  std::shared_ptr<Graveyard> graveyard;
};

struct DmabufAttribs {
  int32_t width = 0, height = 0;
  uint32_t format = 0;
  uint32_t flags = 0;
  int n_planes = 0;
  int fd[4] = {-1, -1, -1, -1};
  uint32_t offset[4] = {0, 0, 0, 0};
  uint32_t stride[4] = {0, 0, 0, 0};
  uint64_t modifier = kDrmFormatModInvalid;
};

// A client dmabuf. Owns the plane fds; imported lazily on the render thread.
struct DmabufContent {
  explicit DmabufContent(std::shared_ptr<Graveyard> g) : graveyard(std::move(g)) {}
  ~DmabufContent();

  DmabufAttribs attribs;

  // Owned by the render thread.
  EGLDisplay image_display = EGL_NO_DISPLAY;
  EGLImageKHR image = EGL_NO_IMAGE_KHR;
  GLuint tex = 0;
  bool import_failed = false;

  std::shared_ptr<Graveyard> graveyard;
};

struct DrawItem {
  std::shared_ptr<ShmContent> shm;
  std::shared_ptr<DmabufContent> dmabuf;
  // Destination rectangle in output logical coordinates.
  double x = 0, y = 0, w = 0, h = 0;
  // Sampled part of the buffer (wp_viewport source), normalized to 0..1 with
  // the origin at the top-left of the buffer contents.
  float u0 = 0, v0 = 0, u1 = 1, v1 = 1;
};

struct Snapshot {
  uint64_t seq = 0;
  int out_w = 0, out_h = 0;  // output size in physical pixels
  double scale = 1.0;        // logical -> physical
  float bg[4] = {0, 0, 0, 0};  // premultiplied RGBA
  std::vector<DrawItem> items;  // bottom to top
};

class RenderBridge : public std::enable_shared_from_this<RenderBridge> {
 public:
  RenderBridge() : graveyard(std::make_shared<Graveyard>()) {}

  // Called on the raster thread after `seq` has been rendered.
  void NotifyPresented(uint64_t seq);

  std::mutex mu;
  std::shared_ptr<const Snapshot> snapshot;  // guarded by mu
  std::string capture_path;                  // guarded by mu
  std::atomic<uint64_t> presented_seq{0};
  std::atomic<bool> notify_pending{false};
  std::shared_ptr<Graveyard> graveyard;
  CompositorImpl* owner = nullptr;  // main thread only
};

// ===========================================================================
// Wayland objects
// ===========================================================================

struct Surface;
struct XdgSurface;
struct Subsurface;
struct DmabufBuffer;
struct DataSource;
struct Viewport;

enum class SurfaceRole { kNone, kXdg, kSubsurface, kCursor };

// wl_listener with a back pointer. `listener` must stay the first member so
// the owner can be recovered without offsetof on non-trivial classes.
struct OwnedListener {
  wl_listener listener;
  void* owner;
};
template <typename T>
T* ListenerOwner(wl_listener* l) {
  return static_cast<T*>(reinterpret_cast<OwnedListener*>(l)->owner);
}

struct Region {
  wl_resource* resource = nullptr;
  pixman_region32_t region;
};

// Double-buffered wl_surface state.
struct SurfaceState {
  SurfaceState();
  ~SurfaceState();
  SurfaceState(const SurfaceState&) = delete;
  SurfaceState& operator=(const SurfaceState&) = delete;

  bool attached = false;          // wl_surface.attach was called
  wl_resource* buffer = nullptr;  // may be null (unmap)
  OwnedListener buffer_destroy;
  int32_t dx = 0, dy = 0;
  bool has_scale = false;
  int32_t scale = 1;
  pixman_region32_t damage;          // surface coordinates
  pixman_region32_t buffer_damage;   // buffer coordinates
  bool has_input = false;
  bool input_infinite = true;
  pixman_region32_t input;
  wl_list frame_callbacks;  // wl_resource links
  // wp_viewport source rectangle and destination size; a width of -1 unsets.
  bool has_viewport_source = false;
  double source_x = 0, source_y = 0, source_w = -1, source_h = -1;
  bool has_viewport_destination = false;
  int32_t destination_w = -1, destination_h = -1;

  void SetBuffer(wl_resource* b);
  void Reset();
  // Moves everything from `other` into this (newer state wins).
  void MergeFrom(SurfaceState* other);
};

struct Surface {
  CompositorImpl* comp = nullptr;
  wl_resource* resource = nullptr;
  wl_client* client = nullptr;
  uint64_t id = 0;

  SurfaceState pending;
  SurfaceState cached;   // for synchronized subsurfaces
  bool has_cached = false;

  // Current state.
  int32_t scale = 1;
  int buffer_width = 0, buffer_height = 0;
  bool has_content = false;
  std::shared_ptr<ShmContent> shm;
  DmabufBuffer* dmabuf_buffer = nullptr;  // currently attached wl_buffer
  std::shared_ptr<DmabufContent> dmabuf_content;  // survives buffer death
  bool input_infinite = true;
  pixman_region32_t input;
  bool entered_output = false;

  // wp_viewport: crop (source, surface-local coordinates before scaling) and
  // scale (destination size). A width of -1 means unset.
  Viewport* viewport = nullptr;
  double source_x = 0, source_y = 0, source_w = -1, source_h = -1;
  int32_t destination_w = -1, destination_h = -1;

  SurfaceRole role = SurfaceRole::kNone;
  XdgSurface* xdg = nullptr;
  Subsurface* subsurface = nullptr;  // when this surface is a subsurface

  // Children (subsurfaces), bottom to top. Entries with `nullptr` mark the
  // position of the parent itself.
  std::vector<Subsurface*> children;

  // Position in output logical coordinates, updated by the scene walk.
  double global_x = 0, global_y = 0;
  bool visible = false;

  // Size in surface-local coordinates: the viewport destination, else the
  // (integer) source size, else the buffer size divided by the buffer scale.
  int width() const {
    if (destination_w > 0) return destination_w;
    if (source_w > 0) return static_cast<int>(source_w);
    return scale > 0 ? buffer_width / scale : buffer_width;
  }
  int height() const {
    if (destination_h > 0) return destination_h;
    if (source_h > 0) return static_cast<int>(source_h);
    return scale > 0 ? buffer_height / scale : buffer_height;
  }
  bool has_viewport_transform() const { return destination_w > 0 || source_w > 0; }
};

struct Viewport {
  wl_resource* resource = nullptr;
  Surface* surface = nullptr;  // nulled when the surface dies first
};

struct Subsurface {
  wl_resource* resource = nullptr;
  Surface* surface = nullptr;
  Surface* parent = nullptr;
  int32_t x = 0, y = 0;
  int32_t pending_x = 0, pending_y = 0;
  bool position_pending = false;
  bool synchronized = true;
};

struct Positioner {
  int32_t width = 0, height = 0;
  int32_t anchor_x = 0, anchor_y = 0, anchor_w = 0, anchor_h = 0;
  uint32_t anchor = XDG_POSITIONER_ANCHOR_NONE;
  uint32_t gravity = XDG_POSITIONER_GRAVITY_NONE;
  uint32_t constraint_adjustment = 0;
  int32_t offset_x = 0, offset_y = 0;
  bool reactive = false;
};

struct Box {
  int32_t x = 0, y = 0, width = 0, height = 0;
};

enum class XdgRole { kNone, kToplevel, kPopup };

struct XdgSurface {
  CompositorImpl* comp = nullptr;
  wl_resource* resource = nullptr;
  Surface* surface = nullptr;
  XdgRole role = XdgRole::kNone;
  wl_resource* role_resource = nullptr;  // xdg_toplevel / xdg_popup
  uint64_t id = 0;

  bool has_pending_geometry = false;
  Box pending_geometry;
  bool has_geometry = false;
  Box geometry;

  bool initial_commit = false;  // first commit after role assignment done
  bool configured = false;      // client acked a configure
  uint32_t configure_serial = 0;
  bool mapped = false;

  // Toplevel.
  std::string title, app_id;
  XdgSurface* parent = nullptr;  // xdg_toplevel.set_parent
  int32_t sent_width = -1, sent_height = -1;
  std::vector<uint32_t> sent_states;
  bool decoration_server_side = true;
  wl_resource* decoration = nullptr;  // zxdg_toplevel_decoration_v1

  // Popup.
  XdgSurface* popup_parent = nullptr;
  Positioner positioner;
  Box popup_box;  // relative to the parent's window geometry
  bool grab = false;
  bool popup_done = false;

  Box EffectiveGeometry() const;
};

struct DmabufBuffer {
  CompositorImpl* comp = nullptr;
  wl_resource* resource = nullptr;
  std::shared_ptr<DmabufContent> content;
  int users = 0;               // surfaces currently showing it
  bool release_pending = false;
  uint64_t release_after_seq = 0;
};

struct DataSource {
  CompositorImpl* comp = nullptr;
  wl_resource* resource = nullptr;
  std::vector<std::string> mime_types;
  uint32_t actions = 0;
};

struct DataOffer {
  CompositorImpl* comp = nullptr;
  wl_resource* resource = nullptr;
  DataSource* source = nullptr;  // nulled when the source dies
};

struct FrameCallback {
  wl_resource* resource = nullptr;
  uint64_t seq = 0;  // fire once this snapshot has been presented
  wl_list link;
};

// Format table entry of zwp_linux_dmabuf_feedback_v1.
struct DmabufFormat {
  uint32_t format;
  uint32_t padding;
  uint64_t modifier;
};

// Process-wide dmabuf capabilities, queried once from EGL on the main thread.
struct DmabufSupport {
  bool available = false;
  EGLDisplay display = EGL_NO_DISPLAY;
  dev_t main_device = 0;
  std::vector<DmabufFormat> formats;
  int table_fd = -1;
  size_t table_size = 0;
};
const DmabufSupport& GetDmabufSupport();
// EGL extension entry points resolved with eglGetProcAddress (see .cc).
struct EglProcs {
  using GetPlatformDisplay = EGLDisplay (*)(EGLenum, void*, const EGLint*);
  using QueryDisplayAttrib = EGLBoolean (*)(EGLDisplay, EGLint, EGLAttrib*);
  using QueryDeviceString = const char* (*)(EGLDeviceEXT, EGLint);
  using QueryDmabufFormats = EGLBoolean (*)(EGLDisplay, EGLint, EGLint*, EGLint*);
  using QueryDmabufModifiers = EGLBoolean (*)(EGLDisplay, EGLint, EGLint, EGLuint64KHR*,
                                              EGLBoolean*, EGLint*);
  using CreateImage = EGLImageKHR (*)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer,
                                      const EGLint*);
  using DestroyImage = EGLBoolean (*)(EGLDisplay, EGLImageKHR);
  using CreateSync = EGLSyncKHR (*)(EGLDisplay, EGLenum, const EGLint*);
  using DestroySync = EGLBoolean (*)(EGLDisplay, EGLSyncKHR);
  using WaitSync = EGLint (*)(EGLDisplay, EGLSyncKHR, EGLint);
  using ClientWaitSync = EGLint (*)(EGLDisplay, EGLSyncKHR, EGLint, EGLTimeKHR);

  GetPlatformDisplay get_platform_display = nullptr;
  QueryDisplayAttrib query_display_attrib = nullptr;
  QueryDeviceString query_device_string = nullptr;
  QueryDmabufFormats query_dmabuf_formats = nullptr;
  QueryDmabufModifiers query_dmabuf_modifiers = nullptr;
  CreateImage create_image = nullptr;
  DestroyImage destroy_image = nullptr;
  CreateSync create_sync = nullptr;
  DestroySync destroy_sync = nullptr;
  WaitSync wait_sync = nullptr;
  ClientWaitSync client_wait_sync = nullptr;
};
const EglProcs& GetEglProcs();

// Imports a dmabuf as an EGLImage (EGL_NO_IMAGE_KHR on failure).
EGLImageKHR CreateDmabufImage(EGLDisplay display, const DmabufAttribs& attribs);

// ===========================================================================
// The compositor
// ===========================================================================

class CompositorImpl {
 public:
  CompositorImpl(const CompositorConfig& config, CompositorCallbacks callbacks);
  ~CompositorImpl();

  bool Init(std::string* error);

  // --- configuration / API (main thread) ---
  CompositorConfig config;
  CompositorCallbacks callbacks;
  std::string socket_name;
  std::shared_ptr<RenderBridge> bridge;

  void Resize(double w, double h, double dpr);
  void SetInputEnabled(bool enabled);
  void PointerEvent(PointerPhase phase, double x, double y, uint32_t buttons,
                    uint32_t time_ms);
  void ScrollEvent(double x, double y, double dx, double dy, uint32_t time_ms,
                   ScrollSource source, bool stop);
  void TouchEvent(TouchPhase phase, int32_t id, double x, double y,
                  uint32_t time_ms);
  void KeyEvent(uint32_t key, bool pressed, uint32_t time_ms);
  void SetFocus(bool focused, const std::vector<uint32_t>& pressed);
  void SetHostActive(bool active);
  void CloseToplevels();
  void RequestCapture(const std::string& path);

  // --- core ---
  wl_display* display = nullptr;
  wl_event_loop* loop = nullptr;
  GSource* source = nullptr;
  OwnedListener client_created_listener;
  guint refocus_idle = 0;
  bool pointer_inside = false;
  uint64_t next_object_id = 1;

  double view_w = 0, view_h = 0;  // logical
  double dpr = 1.0;
  int32_t output_scale = 1;  // integer scale advertised to clients
  int OutputPixelWidth() const;
  int OutputPixelHeight() const;

  std::vector<Surface*> surfaces;
  std::vector<XdgSurface*> toplevels;  // stacking order, bottom to top
  std::vector<XdgSurface*> popups;     // stacking order, bottom to top
  wl_list output_resources;
  wl_list frame_callbacks;  // FrameCallback::link
  std::vector<DmabufBuffer*> pending_releases;

  // Scene / frame publishing.
  uint64_t published_seq = 0;
  bool scene_dirty = false;
  guint publish_idle = 0;
  guint fallback_timer = 0;
  void ScheduleRepaint();
  void PublishSnapshot();
  void OnPresented(uint64_t seq);
  void FireFrameCallbacks(uint64_t seq);
  void ProcessReleases(uint64_t seq);
  void ArmFallbackTimer();

  // Walks visible surfaces bottom to top in output logical coordinates.
  template <typename F>
  void ForEachVisibleSurface(F&& fn);
  void UpdateSceneGeometry();
  // Returns the topmost surface accepting input at (x, y); local coords out.
  Surface* SurfaceAt(double x, double y, double* sx, double* sy);

  // Surfaces.
  void CommitSurface(Surface* s);
  void ApplySurfaceState(Surface* s, SurfaceState* state);
  void CopyShmBuffer(Surface* s, wl_resource* buffer, SurfaceState* state);
  void DropContent(Surface* s);
  bool IsSynchronized(Subsurface* sub) const;
  void ApplyCachedSubsurfaces(Surface* parent);
  void DestroySurface(Surface* s);
  void SendSurfaceEnter(Surface* s);
  void ReleaseDmabuf(DmabufBuffer* buffer);
  bool IsSurfaceMapped(Surface* s) const;

  // Output.
  void SendOutputInfo(wl_resource* output);
  void BroadcastOutputInfo();

  // XDG shell.
  wl_global* xdg_wm_base_global = nullptr;
  void XdgSurfaceCommit(XdgSurface* xs);
  void SendToplevelConfigure(XdgSurface* xs, bool force);
  void SendPopupConfigure(XdgSurface* xs);
  void ComputePopupBox(XdgSurface* xs);
  void MapXdgSurface(XdgSurface* xs);
  void UnmapXdgSurface(XdgSurface* xs);
  void DestroyXdgRole(XdgSurface* xs);
  void DismissPopups(XdgSurface* down_to_parent);
  void ResetKeyState(const std::vector<uint32_t>& held);
  void RaiseToplevel(XdgSurface* xs);
  XdgSurface* ToplevelOf(Surface* s) const;
  Box ParentGeometryGlobal(XdgSurface* parent) const;

  // Events to Dart.
  void EmitToplevelEvent(CompositorEvent::Type type, XdgSurface* xs);

  // Seat & input.
  wl_global* seat_global = nullptr;
  wl_list pointer_resources;
  wl_list keyboard_resources;
  wl_list touch_resources;
  bool input_enabled = true;
  bool view_focused = false;
  bool host_active = true;
  // Keyboard focus (and the toplevel ACTIVATED state) is handed out only when
  // input passes through, the Flutter widget has focus and the host window is
  // the active one.
  bool KeyboardActive() const { return input_enabled && view_focused && host_active; }

  Surface* pointer_focus = nullptr;
  double pointer_x = 0, pointer_y = 0;  // output logical coordinates
  uint32_t flutter_buttons = 0;
  std::vector<uint32_t> pressed_buttons;  // linux BTN_* codes delivered
  uint32_t swallowed_buttons = 0;  // Flutter bits whose press was eaten
  Surface* implicit_grab = nullptr;
  Surface* cursor_surface = nullptr;
  int32_t cursor_hotspot_x = 0, cursor_hotspot_y = 0;
  bool cursor_overridden = false;
  bool scroll_finger_active = false;

  Surface* keyboard_focus = nullptr;
  XdgSurface* active_toplevel = nullptr;
  xkb_context* xkb_ctx = nullptr;
  xkb_keymap* keymap = nullptr;
  xkb_state* xkb = nullptr;
  int keymap_fd = -1;
  uint32_t keymap_size = 0;
  std::vector<uint32_t> pressed_keys;
  uint32_t mods_depressed = 0, mods_latched = 0, mods_locked = 0, group = 0;

  struct TouchPoint {
    int32_t id;
    Surface* surface;
    double origin_x, origin_y;  // global position of the surface at down
  };
  std::vector<TouchPoint> touch_points;

  bool InitSeat(std::string* error);
  void UpdatePointerFocus(uint32_t time_ms, bool send_motion);
  void SetPointerFocus(Surface* s, double sx, double sy);
  void SendPointerFrame(wl_client* client);
  void SendButton(uint32_t button, bool pressed, uint32_t time_ms);
  void SetKeyboardFocus(Surface* s);
  void UpdateKeyboardFocus();
  void SendModifiers(Surface* target);
  void UpdateCursor();
  void ClearInputState();
  void HandleButton(uint32_t flutter_bit, bool pressed, uint32_t time_ms);
  bool AnyGrabbingPopup() const;
  void ScheduleRefocus();
  void OnSurfaceGone(Surface* s);
  bool IsInGrabChain(Surface* s) const;

  // Data device (clipboard inside the nested session).
  wl_global* data_device_manager_global = nullptr;
  wl_list data_device_resources;
  DataSource* selection = nullptr;
  std::vector<struct DataOffer*> offers;
  bool InitDataDevice();
  void SetSelection(DataSource* source);
  void SendSelection(wl_client* client);
  void DataSourceDestroyed(DataSource* source);

  // linux-dmabuf.
  wl_global* dmabuf_global = nullptr;
  bool InitDmabuf();

  // wp_viewporter.
  wl_global* viewporter_global = nullptr;
  bool InitViewporter();

  // Decorations.
  wl_global* xdg_decoration_global = nullptr;
  wl_global* kde_decoration_global = nullptr;
  bool InitDecorations();

  bool destroying = false;
};

// Helpers shared between translation units.
uint32_t NowMs();
CompositorImpl* CompositorFromResource(wl_resource* r);
Surface* SurfaceFromResource(wl_resource* r);
DmabufBuffer* DmabufBufferFromResource(wl_resource* r);
bool InitXdgShell(CompositorImpl* comp);
// Checks the applied viewport state against the buffer; posts the protocol
// error and returns false when it is invalid.
bool ValidateViewport(Surface* s);
int CreateSealedMemfd(const char* name, const void* data, size_t size);

template <typename F>
void CompositorImpl::ForEachVisibleSurface(F&& fn) {
  // Recursive walk of a surface tree.
  struct Walker {
    static void Walk(Surface* s, double x, double y, F& f) {
      for (Subsurface* child : s->children) {
        if (child == nullptr) {
          if (s->has_content) f(s, x, y);
          continue;
        }
        if (!child->surface || !child->surface->has_content) continue;
        Walk(child->surface, x + child->x, y + child->y, f);
      }
    }
  };
  for (XdgSurface* xs : toplevels) {
    if (!xs->mapped) continue;
    Walker::Walk(xs->surface, xs->surface->global_x, xs->surface->global_y, fn);
  }
  for (XdgSurface* xs : popups) {
    if (!xs->mapped) continue;
    Walker::Walk(xs->surface, xs->surface->global_x, xs->surface->global_y, fn);
  }
}

}  // namespace wnv

#endif  // WAYLAND_NATIVE_VIEW_WNV_INTERNAL_H_
