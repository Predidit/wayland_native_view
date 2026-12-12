#ifndef WAYLAND_NATIVE_VIEW_WNV_INTERNAL_H_
#define WAYLAND_NATIVE_VIEW_WNV_INTERNAL_H_

#include <glib.h>
#include <pixman.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <xkbcommon/xkbcommon.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "cursor-shape-v1-server-protocol.h"
#include "linux-dmabuf-v1-server-protocol.h"
#include "server-decoration-server-protocol.h"
#include "viewporter-server-protocol.h"
#include "wnv_compositor.h"
#include "wnv_render_bridge.h"
#include "xdg-decoration-unstable-v1-server-protocol.h"
#include "xdg-shell-server-protocol.h"

#define WNV_LOG(...) g_message("[wayland_native_view] " __VA_ARGS__)
#define WNV_WARN(...) g_warning("[wayland_native_view] " __VA_ARGS__)

namespace wnv {

constexpr int kCompositorVersion = 6;
constexpr int kSubcompositorVersion = 1;
constexpr int kOutputVersion = 4;
constexpr int kSeatVersion = 7;
constexpr int kXdgWmBaseVersion = 5;
constexpr int kDmabufVersion = 4;
constexpr int kDataDeviceManagerVersion = 3;
constexpr int kViewporterVersion = 1;

struct Surface;
struct XdgSurface;
struct Subsurface;
struct DmabufBuffer;
struct DataSource;
struct Viewport;

// listener must remain first: ListenerOwner avoids offsetof on non-standard-layout owners.
struct OwnedListener {
  wl_listener listener;
  void* owner;
};
template <typename T>
T* ListenerOwner(wl_listener* l) {
  return static_cast<T*>(reinterpret_cast<OwnedListener*>(l)->owner);
}

struct Region {
  pixman_region32_t region;
};

struct SurfaceState {
  SurfaceState();
  ~SurfaceState();
  SurfaceState(const SurfaceState&) = delete;
  SurfaceState& operator=(const SurfaceState&) = delete;

  bool attached = false;
  wl_resource* buffer = nullptr;  // attached + nullptr unmaps the surface
  OwnedListener buffer_destroy;
  int32_t dx = 0, dy = 0;
  bool has_scale = false;
  int32_t scale = 1;
  pixman_region32_t damage;         // surface coordinates
  pixman_region32_t buffer_damage;  // buffer coordinates
  bool has_opaque = false;
  pixman_region32_t opaque;
  bool has_input = false;
  bool input_infinite = true;
  pixman_region32_t input;
  wl_list frame_callbacks;
  bool has_viewport_source = false;
  double source_x = 0, source_y = 0, source_w = -1, source_h = -1;
  bool has_viewport_destination = false;
  int32_t destination_w = -1, destination_h = -1;

  void SetBuffer(wl_resource* b);
  void Reset();
  void MergeFrom(SurfaceState* other);
};

enum class SurfaceRole { kNone, kXdg, kSubsurface, kCursor };

struct Surface {
  CompositorImpl* comp = nullptr;
  wl_resource* resource = nullptr;
  wl_client* client = nullptr;
  uint64_t id = 0;
  DamageRegion damage;
  bool full_damage = false;

  SurfaceState pending;
  SurfaceState cached;  // synchronized subsurfaces apply on the parent commit
  bool has_cached = false;

  int32_t scale = 1;
  int buffer_width = 0, buffer_height = 0;
  bool has_content = false;
  std::shared_ptr<ShmContent> shm;
  DmabufBuffer* dmabuf_buffer = nullptr;
  std::shared_ptr<DmabufContent> dmabuf_content;  // survives wl_buffer destruction
  bool input_infinite = true;
  pixman_region32_t input;
  pixman_region32_t opaque;
  bool entered_output = false;

  Viewport* viewport = nullptr;
  double source_x = 0, source_y = 0, source_w = -1, source_h = -1;
  int32_t destination_w = -1, destination_h = -1;

  SurfaceRole role = SurfaceRole::kNone;
  XdgSurface* xdg = nullptr;
  Subsurface* subsurface = nullptr;

  // Bottom to top; nullptr marks the parent's position among its children.
  std::vector<Subsurface*> children;
  bool children_changed = false;

  double global_x = 0, global_y = 0;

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
};

struct Viewport {
  wl_resource* resource = nullptr;
  Surface* surface = nullptr;  // nulled if the surface dies first
};

struct Subsurface {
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
  wl_resource* role_resource = nullptr;
  uint64_t id = 0;

  bool has_pending_geometry = false;
  Box pending_geometry;
  bool has_geometry = false;
  Box geometry;

  bool initial_commit = false;
  bool mapped = false;

  std::string title, app_id;
  XdgSurface* parent = nullptr;
  bool fullscreen_requested = false;  // xdg_toplevel.set_fullscreen, granted to app windows
  int32_t sent_width = -1, sent_height = -1;
  std::vector<uint32_t> sent_states;
  wl_resource* decoration = nullptr;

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
  int users = 0;
  bool release_pending = false;
  uint64_t release_after_seq = 0;
};

// A client's wl_data_source, or the host's clipboard (no resource) offered to clients.
struct DataSource {
  CompositorImpl* comp = nullptr;
  wl_resource* resource = nullptr;
  std::vector<std::string> mime_types;
  SelectionSendCallback host_send;  // host sources only

  bool host() const { return resource == nullptr; }
  bool Offers(const std::string& mime_type) const;
};

// A pending Compositor::ReadSelection: the read end of the pipe handed to the source client.
struct SelectionRead {
  CompositorImpl* comp = nullptr;
  int fd = -1;
  guint io_watch = 0;
  guint timeout = 0;
  std::string data;
  SelectionReadCallback done;
};

struct DataOffer {
  CompositorImpl* comp = nullptr;
  DataSource* source = nullptr;  // nulled if the source dies first
};

struct FrameCallback {
  wl_resource* resource = nullptr;
  uint64_t seq = 0;
  int64_t not_before_us = 0;
  wl_list link;
};

// Protocol resources and scene state are confined to the GTK main thread.
class CompositorImpl {
 public:
  CompositorImpl(const CompositorConfig& config, CompositorCallbacks callbacks);
  ~CompositorImpl();

  bool Init(std::string* error);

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

  wl_display* display = nullptr;
  wl_event_loop* loop = nullptr;
  GSource* source = nullptr;
  OwnedListener client_created_listener;
  guint refocus_idle = 0;
  bool pointer_inside = false;
  uint64_t next_object_id = 1;

  double view_w = 0, view_h = 0;
  double dpr = 1.0;
  int32_t output_scale = 1;
  int OutputPixelWidth() const;
  int OutputPixelHeight() const;

  std::vector<Surface*> surfaces;
  std::vector<XdgSurface*> toplevels;  // bottom to top
  std::vector<XdgSurface*> popups;     // bottom to top
  wl_list output_resources;
  wl_list frame_callbacks;
  std::vector<DmabufBuffer*> pending_releases;

  uint64_t published_seq = 0;
  bool scene_dirty = true;
  struct SceneEntry {
    Surface* surface;
    double x, y;
  };
  std::vector<SceneEntry> scene;
  guint publish_idle = 0;
  guint fallback_timer = 0;
  guint callback_timer = 0;
  void ScheduleRepaint(bool geometry_changed = true);
  void ArmCallbackTimer();
  void PublishSnapshot();
  void OnPresented(uint64_t seq);
  void OnRendered();
  void FireFrameCallbacks(uint64_t seq);
  void ProcessReleases(uint64_t seq);
  void ArmFallbackTimer();
  void UpdateSceneGeometry();
  Surface* SurfaceAt(double x, double y, double* sx, double* sy);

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

  void SendOutputInfo(wl_resource* output);
  void BroadcastOutputInfo();

  wl_global* xdg_wm_base_global = nullptr;
  void XdgSurfaceCommit(XdgSurface* xs);
  void SendToplevelConfigure(XdgSurface* xs, bool force);
  void SendPopupConfigure(XdgSurface* xs);
  void ComputePopupBox(XdgSurface* xs);
  void MapXdgSurface(XdgSurface* xs);
  void UnmapXdgSurface(XdgSurface* xs);
  void DestroyXdgRole(XdgSurface* xs);
  void DismissPopups();
  void ResetKeyState(const std::vector<uint32_t>& held);
  void RaiseToplevel(XdgSurface* xs);
  XdgSurface* ToplevelOf(Surface* s) const;
  bool IsFullscreen(const XdgSurface* xs) const;
  void SetToplevelFullscreen(XdgSurface* xs, bool fullscreen);
  Box ParentGeometryGlobal(XdgSurface* parent) const;
  void EmitToplevelEvent(CompositorEvent::Type type, XdgSurface* xs);

  wl_global* seat_global = nullptr;
  wl_list pointer_resources;
  wl_list keyboard_resources;
  wl_list touch_resources;
  bool input_enabled = true;
  bool view_focused = false;
  bool host_active = true;
  bool KeyboardActive() const { return input_enabled && view_focused && host_active; }

  Surface* pointer_focus = nullptr;
  double pointer_x = 0, pointer_y = 0;
  uint32_t flutter_buttons = 0;
  std::vector<uint32_t> pressed_buttons;  // evdev BTN_* codes delivered to clients
  uint32_t swallowed_buttons = 0;  // Flutter bits whose press was consumed
  Surface* implicit_grab = nullptr;
  Surface* cursor_surface = nullptr;
  int32_t cursor_hotspot_x = 0, cursor_hotspot_y = 0;
  const char* cursor_shape = nullptr;  // CSS cursor name; replaces cursor_surface
  bool cursor_overridden = false;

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
    double origin_x, origin_y;  // global surface position at touch-down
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

  wl_global* data_device_manager_global = nullptr;
  wl_list data_device_resources;
  DataSource* selection = nullptr;  // a host source here is owned by the compositor
  std::vector<DataOffer*> offers;
  std::vector<SelectionRead*> selection_reads;
  bool InitDataDevice();
  void SetSelection(DataSource* source);
  void SendSelection(wl_client* client);
  void DataSourceDestroyed(DataSource* source);
  void ReadSelection(const std::string& mime_type, SelectionReadCallback done);
  void FinishSelectionRead(SelectionRead* read, bool ok);
  void SetHostSelection(const std::vector<std::string>& mime_types, SelectionSendCallback send);
  void DestroyDataDevice();

  wl_global* dmabuf_global = nullptr;
  bool InitDmabuf();
  wl_global* viewporter_global = nullptr;
  bool InitViewporter();
  wl_global* xdg_decoration_global = nullptr;
  wl_global* kde_decoration_global = nullptr;
  bool InitDecorations();

  bool destroying = false;
};

uint32_t NowMs();
Surface* SurfaceFromResource(wl_resource* r);
DmabufBuffer* DmabufBufferFromResource(wl_resource* r);
bool InitXdgShell(CompositorImpl* comp);
bool InitCursorShape(CompositorImpl* comp);
bool ValidateViewport(Surface* s);
int CreateSealedMemfd(const char* name, const void* data, size_t size);

}  // namespace wnv

#endif  // WAYLAND_NATIVE_VIEW_WNV_INTERNAL_H_
