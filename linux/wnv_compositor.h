// Public (plugin-facing) interface of the nested Wayland compositor.
//
// Architecture
// ------------
// Every WaylandNativeView owns one in-process Wayland compositor (a
// "nested compositor"): a wl_display with its own listening socket, driven
// from the GTK main loop. Wayland clients started with WAYLAND_DISPLAY set to
// that socket connect to it instead of the session compositor. Their surfaces
// (wl_shm or linux-dmabuf buffers) are composited on Flutter's raster thread
// into a GL texture that is exposed to Dart as a Flutter `Texture`. Pointer,
// scroll, touch and keyboard input captured by Flutter widgets is translated
// back into wl_pointer / wl_touch / wl_keyboard events for the client.
//
// Threading: everything in this header must be used from the GTK main thread.
// Only RenderBridge (see wnv_internal.h) is shared with the raster thread.

#ifndef WAYLAND_NATIVE_VIEW_WNV_COMPOSITOR_H_
#define WAYLAND_NATIVE_VIEW_WNV_COMPOSITOR_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace wnv {

class RenderBridge;
class CompositorImpl;

enum class WindowMode {
  // Toplevel is told it is maximized + tiled to the view size (default).
  kMaximized,
  // Toplevel is told it is fullscreen at the view size (hides most CSD).
  kFullscreen,
  // Toplevel only gets a size hint, no state.
  kNormal,
};

struct CompositorConfig {
  WindowMode window_mode = WindowMode::kMaximized;
  // Socket name inside $XDG_RUNTIME_DIR. Empty: chosen automatically.
  std::string socket_name;
  // XKB RMLVO names for the keymap sent to clients. Empty: libxkbcommon
  // defaults (which honour XKB_DEFAULT_* environment variables).
  std::string xkb_rules, xkb_model, xkb_layout, xkb_variant, xkb_options;
  int repeat_rate = 25;    // keys per second, 0 disables client-side repeat
  int repeat_delay = 600;  // ms
  // Colour drawn behind the client surfaces, 0xAARRGGBB (non-premultiplied).
  uint32_t background_argb = 0x00000000;
  // Whether linux-dmabuf (zero-copy GPU buffers) is offered to clients.
  bool enable_dmabuf = true;
};

// Something worth telling Dart about.
struct CompositorEvent {
  enum class Type {
    kClientConnected,
    kClientDisconnected,
    kToplevelMapped,
    kToplevelUnmapped,
    kToplevelTitle,
    kToplevelAppId,
    kToplevelSize,
  };
  Type type;
  int64_t pid = 0;
  int64_t toplevel_id = 0;
  std::string title;
  std::string app_id;
  int32_t width = 0;
  int32_t height = 0;
};

// A client supplied cursor image (wl_pointer.set_cursor).
struct CursorImage {
  enum class Kind { kDefault, kHidden, kImage };
  Kind kind = Kind::kDefault;
  int32_t width = 0, height = 0;  // pixels
  int32_t hotspot_x = 0, hotspot_y = 0;  // logical (surface) coordinates
  int32_t scale = 1;  // image pixels per logical pixel (GDK takes integers only)
  // Premultiplied ARGB32 (cairo native byte order), stride = width * 4.
  std::vector<uint8_t> pixels;
};

struct CompositorCallbacks {
  // A new frame was published; the Flutter texture should be marked dirty.
  std::function<void()> frame_available;
  std::function<void(const CompositorEvent&)> event;
  // The cursor requested by the client under the pointer changed.
  // nullptr means "restore whatever Flutter had before".
  std::function<void(const CursorImage*)> cursor;
};

enum class PointerPhase { kMove = 0, kDown = 1, kUp = 2, kLeave = 3, kCancel = 4 };
enum class ScrollSource { kWheel = 0, kFinger = 1, kContinuous = 2 };
enum class TouchPhase { kDown = 0, kMove = 1, kUp = 2, kCancel = 3 };

class Compositor {
 public:
  static std::unique_ptr<Compositor> Create(const CompositorConfig& config,
                                            CompositorCallbacks callbacks,
                                            std::string* error);
  ~Compositor();

  Compositor(const Compositor&) = delete;
  Compositor& operator=(const Compositor&) = delete;

  const std::string& socket_name() const;
  std::string socket_path() const;
  std::shared_ptr<RenderBridge> bridge() const;
  // Whether zwp_linux_dmabuf_v1 is advertised.
  bool dmabuf_enabled() const;

  // View geometry in Flutter logical pixels and the device pixel ratio.
  void Resize(double logical_width, double logical_height,
              double device_pixel_ratio);

  // Master switch for input passthrough. When disabled the client loses
  // pointer/keyboard focus and every input call below is ignored.
  void SetInputEnabled(bool enabled);
  bool input_enabled() const;

  // Coordinates are logical pixels relative to the view's top-left corner.
  // `buttons` is Flutter's button bit mask (kPrimaryButton = 1, ...).
  void PointerEvent(PointerPhase phase, double x, double y, uint32_t buttons,
                    uint32_t time_ms);
  // dx/dy are logical pixel deltas (Flutter's scrollDelta convention:
  // positive dy scrolls content down). `stop` ends a finger scroll sequence.
  void ScrollEvent(double x, double y, double dx, double dy, uint32_t time_ms,
                   ScrollSource source, bool stop);
  void TouchEvent(TouchPhase phase, int32_t id, double x, double y,
                  uint32_t time_ms);
  // `evdev_keycode` is a Linux input event code (KEY_*), i.e. the XKB keycode
  // minus 8.
  void KeyEvent(uint32_t evdev_keycode, bool pressed, uint32_t time_ms);
  // Keyboard focus of the Flutter widget. `pressed_keys` are evdev codes of
  // keys currently held down (sent with wl_keyboard.enter).
  void SetFocus(bool focused, const std::vector<uint32_t>& pressed_keys);
  // Whether the host window (the one showing Flutter) is the active window.
  // Clients are only activated, and get keyboard focus, while it is.
  void SetHostActive(bool active);

  // Politely asks every toplevel to close (xdg_toplevel.close).
  void CloseToplevels();

  // Debug helper: the next rendered frame is written as PNG to `path`.
  void RequestCapture(const std::string& path);

 private:
  explicit Compositor(std::unique_ptr<CompositorImpl> impl);
  std::unique_ptr<CompositorImpl> impl_;
};

}  // namespace wnv

#endif  // WAYLAND_NATIVE_VIEW_WNV_COMPOSITOR_H_
