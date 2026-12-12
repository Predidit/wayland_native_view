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

enum class WindowMode { kMaximized, kFullscreen, kNormal };

struct CompositorConfig {
  WindowMode window_mode = WindowMode::kMaximized;
  std::string socket_name;  // empty selects a name inside XDG_RUNTIME_DIR
  // Empty XKB RMLVO names use libxkbcommon's XKB_DEFAULT_* defaults.
  std::string xkb_rules, xkb_model, xkb_layout, xkb_variant, xkb_options;
  int repeat_rate = 25;    // keys/second; 0 disables repeat
  int repeat_delay = 600;  // milliseconds
  uint32_t background_argb = 0x00000000;  // non-premultiplied 0xAARRGGBB
  bool enable_dmabuf = true;
};

struct CompositorEvent {
  enum class Type {
    kClientConnected,
    kClientDisconnected,
    kToplevelMapped,
    kToplevelUnmapped,
    kToplevelTitle,
    kToplevelAppId,
    kToplevelSize,
    kToplevelFullscreen,
  };
  Type type;
  int64_t pid = 0;
  int64_t toplevel_id = 0;
  std::string title;
  std::string app_id;
  int32_t width = 0;
  int32_t height = 0;
  // Whether the toplevel is configured fullscreen, by the window mode or on its own request.
  bool fullscreen = false;
};

struct CursorImage {
  enum class Kind { kHidden, kImage, kNamed };
  Kind kind = Kind::kHidden;
  std::string name;  // kNamed: CSS name, drawn from the host's theme at the host's size
  int32_t width = 0, height = 0;  // image pixels
  int32_t hotspot_x = 0, hotspot_y = 0;  // logical surface coordinates
  int32_t scale = 1;  // GDK requires integer pixels per logical pixel
  std::vector<uint8_t> pixels;  // premultiplied native-endian ARGB32, stride = width * 4
};

struct CompositorCallbacks {
  // A snapshot was published, or a frame Flutter asked for too early is now finished.
  std::function<void()> frame_available;
  std::function<void(const CompositorEvent&)> event;
  std::function<void(const CursorImage*)> cursor;  // nullptr restores Flutter's cursor
  // A client set the nested selection (its MIME types) or cleared it (empty). Selections set
  // through Compositor::SetHostSelection are not reported.
  std::function<void(const std::vector<std::string>& mime_types)> selection;
};

// Receives the nested selection read by Compositor::ReadSelection; |ok| is false when there was
// nothing to read in that type, or the client did not deliver it in time.
using SelectionReadCallback = std::function<void(bool ok, std::string data)>;
// Writes the host selection in |mime_type| to |fd|, which it owns and must close when done.
using SelectionSendCallback = std::function<void(const std::string& mime_type, int fd)>;

enum class PointerPhase { kMove = 0, kDown = 1, kUp = 2, kLeave = 3, kCancel = 4 };
enum class ScrollSource { kWheel = 0, kFinger = 1, kContinuous = 2 };
enum class TouchPhase { kDown = 0, kMove = 1, kUp = 2, kCancel = 3 };

// All calls run on the GTK main thread; only RenderBridge crosses to the render thread.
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
  bool dmabuf_enabled() const;

  void Resize(double logical_width, double logical_height, double device_pixel_ratio);
  void SetInputEnabled(bool enabled);

  // Positions are view-local logical pixels; buttons use Flutter's bit mask.
  void PointerEvent(PointerPhase phase, double x, double y, uint32_t buttons,
                    uint32_t time_ms);
  // Positive dy scrolls down; stop terminates a finger-scroll sequence.
  void ScrollEvent(double x, double y, double dx, double dy, uint32_t time_ms,
                   ScrollSource source, bool stop);
  void TouchEvent(TouchPhase phase, int32_t id, double x, double y, uint32_t time_ms);
  void KeyEvent(uint32_t evdev_keycode, bool pressed, uint32_t time_ms);
  void SetFocus(bool focused, const std::vector<uint32_t>& pressed_keys);
  void SetHostActive(bool active);
  void CloseToplevels();
  void RequestCapture(const std::string& path);

  // Reads the selection a client set, as |mime_type|. |done| runs later on the main thread,
  // unless the compositor is destroyed first.
  void ReadSelection(const std::string& mime_type, SelectionReadCallback done);
  // Offers |mime_types| to clients as the selection, on behalf of the host; |send| delivers the
  // data when a client pastes. It replaces any selection a client set. An empty list withdraws
  // a host selection and leaves a client's selection alone.
  void SetHostSelection(const std::vector<std::string>& mime_types, SelectionSendCallback send);
  // Whether the current selection is one a client set (rather than none or the host's).
  bool HasClientSelection() const;

 private:
  explicit Compositor(std::unique_ptr<CompositorImpl> impl);
  std::unique_ptr<CompositorImpl> impl_;
};

}  // namespace wnv

#endif  // WAYLAND_NATIVE_VIEW_WNV_COMPOSITOR_H_
