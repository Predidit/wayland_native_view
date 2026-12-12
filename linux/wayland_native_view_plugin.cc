#include "include/wayland_native_view/wayland_native_view_plugin.h"

#include <flutter_linux/flutter_linux.h>
#include <gio/gunixoutputstream.h>
#include <gtk/gtk.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "wnv_compositor.h"
#include "wnv_renderer.h"

namespace {

constexpr char kChannelName[] = "wayland_native_view";

struct ViewEntry {
  std::unique_ptr<wnv::Compositor> compositor;
  FlTexture* texture = nullptr;
  // Pressed keys staged by wnv_input_focus_key for the next wnv_input_focus.
  std::vector<uint32_t> focus_keys;
  // Text selections are copied between the host clipboard and the nested session.
  bool share_clipboard = false;
  // The text this view last put on the host clipboard; it comes back as an owner change.
  std::string text_to_host;
};

// Text MIME types offered to clients for the host clipboard, all served as UTF-8.
const char* const kHostTextMimeTypes[] = {
    "text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "TEXT", "STRING",
};
// Client MIME types read for the host clipboard, in order of preference.
const char* const kClientTextMimeTypes[] = {
    "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT", "STRING",
};

// Every live view of every plugin instance (one per engine), by process-unique id, so the FFI
// entry points can address views without a plugin pointer. Main thread only.
std::map<int64_t, ViewEntry*>& LiveViews() {
  static auto* views = new std::map<int64_t, ViewEntry*>();
  return *views;
}
int64_t g_next_view_id = 1;

}  // namespace

#define WAYLAND_NATIVE_VIEW_PLUGIN(obj)                                     \
  (G_TYPE_CHECK_INSTANCE_CAST((obj), wayland_native_view_plugin_get_type(), \
                              WaylandNativeViewPlugin))

struct _WaylandNativeViewPlugin {
  GObject parent_instance;
  FlPluginRegistrar* registrar;
  FlTextureRegistrar* texture_registrar;
  FlMethodChannel* channel;
  std::map<int64_t, std::unique_ptr<ViewEntry>>* views;
  // Cursor that Flutter had set before a client cursor replaced it.
  GdkCursor* saved_cursor;
  gboolean cursor_overridden;
  // Owned; identity detects later Flutter cursor changes.
  GdkCursor* applied_cursor;
  // The toplevel GtkWindow showing Flutter (weak), watched for activation.
  GtkWindow* host_window;
  // The host CLIPBOARD selection, watched while a view shares it.
  GtkClipboard* host_clipboard;
  gulong owner_change_handler;
};

G_DEFINE_TYPE(WaylandNativeViewPlugin, wayland_native_view_plugin, g_object_get_type())

static FlValue* MapLookup(FlValue* map, const char* key) {
  if (map == nullptr || fl_value_get_type(map) != FL_VALUE_TYPE_MAP) return nullptr;
  return fl_value_lookup_string(map, key);
}

static int64_t MapInt(FlValue* map, const char* key, int64_t fallback) {
  FlValue* v = MapLookup(map, key);
  if (v == nullptr) return fallback;
  if (fl_value_get_type(v) == FL_VALUE_TYPE_INT) return fl_value_get_int(v);
  if (fl_value_get_type(v) == FL_VALUE_TYPE_FLOAT) {
    return static_cast<int64_t>(fl_value_get_float(v));
  }
  return fallback;
}

static double MapDouble(FlValue* map, const char* key, double fallback) {
  FlValue* v = MapLookup(map, key);
  if (v == nullptr) return fallback;
  if (fl_value_get_type(v) == FL_VALUE_TYPE_FLOAT) return fl_value_get_float(v);
  if (fl_value_get_type(v) == FL_VALUE_TYPE_INT) {
    return static_cast<double>(fl_value_get_int(v));
  }
  return fallback;
}

static bool MapBool(FlValue* map, const char* key, bool fallback) {
  FlValue* v = MapLookup(map, key);
  if (v == nullptr || fl_value_get_type(v) != FL_VALUE_TYPE_BOOL) return fallback;
  return fl_value_get_bool(v);
}

static std::string MapString(FlValue* map, const char* key) {
  FlValue* v = MapLookup(map, key);
  if (v == nullptr || fl_value_get_type(v) != FL_VALUE_TYPE_STRING) return "";
  return fl_value_get_string(v);
}

static ViewEntry* FindView(WaylandNativeViewPlugin* self, int64_t id) {
  auto it = self->views->find(id);
  return it == self->views->end() ? nullptr : it->second.get();
}

// Embedded clients share the host window's activation state.
static void OnHostActiveChanged(GtkWindow* window, GParamSpec*, gpointer user_data) {
  auto* self = static_cast<WaylandNativeViewPlugin*>(user_data);
  const bool active = gtk_window_is_active(window);
  if (g_getenv("WNV_DEBUG") != nullptr) {
    g_message("[wayland_native_view] host window active=%d", active);
  }
  if (self->views == nullptr) return;
  for (auto& kv : *self->views) kv.second->compositor->SetHostActive(active);
}

static bool WatchHostWindow(WaylandNativeViewPlugin* self) {
  if (self->host_window == nullptr) {
    FlView* view = fl_plugin_registrar_get_view(self->registrar);
    GtkWidget* top = view != nullptr ? gtk_widget_get_toplevel(GTK_WIDGET(view)) : nullptr;
    if (top == nullptr || !GTK_IS_WINDOW(top)) return true;  // unknown: assume active
    self->host_window = GTK_WINDOW(top);
    g_object_add_weak_pointer(G_OBJECT(top), reinterpret_cast<gpointer*>(&self->host_window));
    g_signal_connect(top, "notify::is-active", G_CALLBACK(OnHostActiveChanged), self);
  }
  return gtk_window_is_active(self->host_window);
}

static void UnwatchHostWindow(WaylandNativeViewPlugin* self) {
  if (self->host_window == nullptr) return;
  g_signal_handlers_disconnect_by_data(self->host_window, self);
  g_object_remove_weak_pointer(G_OBJECT(self->host_window),
                               reinterpret_cast<gpointer*>(&self->host_window));
  self->host_window = nullptr;
}

static GdkWindow* FlutterWindow(WaylandNativeViewPlugin* self) {
  FlView* view = fl_plugin_registrar_get_view(self->registrar);
  if (view == nullptr) return nullptr;
  return gtk_widget_get_window(GTK_WIDGET(view));
}

static void ApplyClientCursor(WaylandNativeViewPlugin* self, const wnv::CursorImage* img) {
  GdkWindow* window = FlutterWindow(self);
  if (window == nullptr) return;
  GdkCursor* current = gdk_window_get_cursor(window);
  if (img == nullptr) {
    // Restore Flutter's cursor only if Flutter has not replaced ours.
    if (self->cursor_overridden && current == self->applied_cursor) {
      gdk_window_set_cursor(window, self->saved_cursor);
    }
    g_clear_object(&self->saved_cursor);
    g_clear_object(&self->applied_cursor);
    self->cursor_overridden = FALSE;
    return;
  }
  if (!self->cursor_overridden || current != self->applied_cursor) {
    g_clear_object(&self->saved_cursor);
    self->saved_cursor = current ? GDK_CURSOR(g_object_ref(current)) : nullptr;
    self->cursor_overridden = TRUE;
  }
  GdkDisplay* display = gdk_window_get_display(window);
  GdkCursor* cursor = nullptr;
  switch (img->kind) {
    case wnv::CursorImage::Kind::kHidden:
      cursor = gdk_cursor_new_for_display(display, GDK_BLANK_CURSOR);
      break;
    case wnv::CursorImage::Kind::kNamed:
      cursor = gdk_cursor_new_from_name(display, img->name.c_str());
      if (cursor == nullptr) cursor = gdk_cursor_new_from_name(display, "default");
      break;
    case wnv::CursorImage::Kind::kImage: {
      cairo_surface_t* surface =
          cairo_image_surface_create(CAIRO_FORMAT_ARGB32, img->width, img->height);
      uint8_t* dst = cairo_image_surface_get_data(surface);
      const int stride = cairo_image_surface_get_stride(surface);
      for (int y = 0; y < img->height; y++) {
        memcpy(dst + static_cast<size_t>(y) * stride,
               img->pixels.data() + static_cast<size_t>(y) * img->width * 4,
               static_cast<size_t>(img->width) * 4);
      }
      cairo_surface_mark_dirty(surface);
      cairo_surface_set_device_scale(surface, img->scale, img->scale);
      cursor = gdk_cursor_new_from_surface(display, surface, img->hotspot_x, img->hotspot_y);
      cairo_surface_destroy(surface);
      break;
    }
  }
  if (g_getenv("WNV_DEBUG") != nullptr) {
    g_message("[wayland_native_view] client cursor: kind=%d name=%s %dx%d@%d hotspot=%d,%d",
              static_cast<int>(img->kind), img->name.c_str(), img->width, img->height,
              img->scale, img->hotspot_x, img->hotspot_y);
  }
  gdk_window_set_cursor(window, cursor);
  g_clear_object(&self->applied_cursor);
  self->applied_cursor = cursor;  // takes our reference
}

static const char* EventTypeName(wnv::CompositorEvent::Type type) {
  switch (type) {
    case wnv::CompositorEvent::Type::kClientConnected: return "clientConnected";
    case wnv::CompositorEvent::Type::kClientDisconnected: return "clientDisconnected";
    case wnv::CompositorEvent::Type::kToplevelMapped: return "toplevelMapped";
    case wnv::CompositorEvent::Type::kToplevelUnmapped: return "toplevelUnmapped";
    case wnv::CompositorEvent::Type::kToplevelTitle: return "toplevelTitle";
    case wnv::CompositorEvent::Type::kToplevelAppId: return "toplevelAppId";
    case wnv::CompositorEvent::Type::kToplevelSize: return "toplevelSize";
    case wnv::CompositorEvent::Type::kToplevelFullscreen: return "toplevelFullscreen";
  }
  return "unknown";
}

static void SendEvent(WaylandNativeViewPlugin* self, int64_t view_id,
                      const wnv::CompositorEvent& ev) {
  g_autoptr(FlValue) map = fl_value_new_map();
  fl_value_set_string_take(map, "viewId", fl_value_new_int(view_id));
  fl_value_set_string_take(map, "type", fl_value_new_string(EventTypeName(ev.type)));
  fl_value_set_string_take(map, "pid", fl_value_new_int(ev.pid));
  fl_value_set_string_take(map, "toplevelId", fl_value_new_int(ev.toplevel_id));
  fl_value_set_string_take(map, "title", fl_value_new_string(ev.title.c_str()));
  fl_value_set_string_take(map, "appId", fl_value_new_string(ev.app_id.c_str()));
  fl_value_set_string_take(map, "width", fl_value_new_int(ev.width));
  fl_value_set_string_take(map, "height", fl_value_new_int(ev.height));
  fl_value_set_string_take(map, "fullscreen", fl_value_new_bool(ev.fullscreen));
  fl_method_channel_invoke_method(self->channel, "onEvent", map, nullptr, nullptr, nullptr);
}

// --- Clipboard sharing -------------------------------------------------------------------------

// Writes |text| to |fd| without blocking the main thread, then closes it.
static void WriteTextToFd(int fd, const std::string& text) {
  GOutputStream* stream = g_unix_output_stream_new(fd, TRUE);
  GBytes* bytes = g_bytes_new(text.data(), text.size());
  gsize size = 0;
  const void* data = g_bytes_get_data(bytes, &size);
  g_output_stream_write_all_async(
      stream, data, size, G_PRIORITY_DEFAULT, nullptr,
      [](GObject* source, GAsyncResult* result, gpointer user_data) {
        g_autoptr(GError) error = nullptr;
        if (!g_output_stream_write_all_finish(G_OUTPUT_STREAM(source), result, nullptr,
                                              &error) &&
            !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_BROKEN_PIPE)) {
          g_warning("[wayland_native_view] clipboard write failed: %s", error->message);
        }
        g_output_stream_close(G_OUTPUT_STREAM(source), nullptr, nullptr);
        g_bytes_unref(static_cast<GBytes*>(user_data));
        g_object_unref(source);
      },
      bytes);
}

// Offers the host's text to the nested session of |entry|, or withdraws an earlier offer.
static void OfferHostText(ViewEntry* entry, const gchar* text) {
  if (text == nullptr) {
    entry->compositor->SetHostSelection({}, nullptr);
    return;
  }
  // Our own copy coming back: keep the client's selection, which may offer richer types.
  if (entry->compositor->HasClientSelection() && entry->text_to_host == text) return;
  std::vector<std::string> mime_types(std::begin(kHostTextMimeTypes),
                                      std::end(kHostTextMimeTypes));
  std::string copy(text);
  entry->compositor->SetHostSelection(
      mime_types, [copy](const std::string&, int fd) { WriteTextToFd(fd, copy); });
}

static void RefreshHostSelection(WaylandNativeViewPlugin* self) {
  if (self->host_clipboard == nullptr) return;
  gtk_clipboard_request_text(
      self->host_clipboard,
      [](GtkClipboard*, const gchar* text, gpointer user_data) {
        auto* self = static_cast<WaylandNativeViewPlugin*>(user_data);
        if (self->views != nullptr) {
          for (auto& kv : *self->views) {
            if (kv.second->share_clipboard) OfferHostText(kv.second.get(), text);
          }
        }
        g_object_unref(self);
      },
      g_object_ref(self));
}

static void OnHostOwnerChange(GtkClipboard*, GdkEvent*, gpointer user_data) {
  RefreshHostSelection(static_cast<WaylandNativeViewPlugin*>(user_data));
}

static void WatchHostClipboard(WaylandNativeViewPlugin* self) {
  if (self->host_clipboard != nullptr) return;
  GdkDisplay* display = gdk_display_get_default();
  if (display == nullptr) return;
  self->host_clipboard = gtk_clipboard_get_for_display(display, GDK_SELECTION_CLIPBOARD);
  self->owner_change_handler = g_signal_connect(self->host_clipboard, "owner-change",
                                                G_CALLBACK(OnHostOwnerChange), self);
}

static void UnwatchHostClipboard(WaylandNativeViewPlugin* self) {
  if (self->host_clipboard == nullptr) return;
  g_signal_handler_disconnect(self->host_clipboard, self->owner_change_handler);
  self->owner_change_handler = 0;
  self->host_clipboard = nullptr;
}

// A client set the nested selection: put its text on the host clipboard.
static void OnNestedSelection(WaylandNativeViewPlugin* self, int64_t view_id,
                              const std::vector<std::string>& mime_types) {
  ViewEntry* entry = FindView(self, view_id);
  if (entry == nullptr || !entry->share_clipboard || self->host_clipboard == nullptr) return;
  std::string mime;
  for (const char* candidate : kClientTextMimeTypes) {
    if (std::find(mime_types.begin(), mime_types.end(), candidate) != mime_types.end()) {
      mime = candidate;
      break;
    }
  }
  if (mime.empty()) return;
  entry->compositor->ReadSelection(mime, [self, view_id](bool ok, std::string data) {
    ViewEntry* entry = FindView(self, view_id);
    if (!ok || entry == nullptr || self->host_clipboard == nullptr) return;
    if (!g_utf8_validate(data.data(), static_cast<gssize>(data.size()), nullptr)) {
      g_autofree gchar* converted =
          g_convert(data.data(), static_cast<gssize>(data.size()), "UTF-8", "ISO-8859-1",
                    nullptr, nullptr, nullptr);
      if (converted == nullptr) return;
      data = converted;
    }
    entry->text_to_host = data;
    gtk_clipboard_set_text(self->host_clipboard, data.data(), static_cast<gint>(data.size()));
  });
}

// Whether |name| is owned on |bus|, or (with |activatable|) can be started on demand.
static bool BusHasName(GDBusConnection* bus, const char* name, bool activatable) {
  g_autoptr(GVariant) owned = g_dbus_connection_call_sync(
      bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
      "NameHasOwner", g_variant_new("(s)", name), G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE,
      500, nullptr, nullptr);
  gboolean has = FALSE;
  if (owned != nullptr) g_variant_get(owned, "(b)", &has);
  if (has || !activatable) return has;
  g_autoptr(GVariant) names = g_dbus_connection_call_sync(
      bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
      "ListActivatableNames", nullptr, G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, 500,
      nullptr, nullptr);
  if (names == nullptr) return false;
  g_autofree const gchar** list = nullptr;
  g_variant_get(names, "(^a&s)", &list);
  for (const gchar** n = list; n != nullptr && *n != nullptr; ++n) {
    if (strcmp(*n, name) == 0) return true;
  }
  return false;
}

// Clients in the nest cannot reach the host's input method through the desktop's text-input
// protocol, so GTK and Qt must talk to it over D-Bus. When the host left the toolkit to pick
// (unset, or "wayland"), this names the running framework's module for clients.
static FlValue* InputMethodEnvironment() {
  FlValue* env = fl_value_new_map();
  auto toolkit_default = [](const char* variable) {
    const char* value = g_getenv(variable);
    return value == nullptr || *value == '\0' || g_ascii_strcasecmp(value, "wayland") == 0;
  };
  const bool gtk = toolkit_default("GTK_IM_MODULE");
  const bool qt = toolkit_default("QT_IM_MODULE");
  if (!gtk && !qt) return env;
  g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
  if (bus == nullptr) return env;
  const char* module = nullptr;
  if (BusHasName(bus, "org.fcitx.Fcitx5", false) || BusHasName(bus, "org.fcitx.Fcitx", false)) {
    module = "fcitx";
  } else if (BusHasName(bus, "org.freedesktop.portal.IBus", true)) {
    // ibus-daemon's own bus address is keyed by the display name; the portal is not.
    module = "ibus";
    fl_value_set_string_take(env, "IBUS_USE_PORTAL", fl_value_new_string("1"));
  }
  if (module == nullptr) return env;
  if (gtk) fl_value_set_string_take(env, "GTK_IM_MODULE", fl_value_new_string(module));
  if (qt) fl_value_set_string_take(env, "QT_IM_MODULE", fl_value_new_string(module));
  return env;
}

static FlMethodResponse* HandleCreate(WaylandNativeViewPlugin* self, FlValue* args) {
  wnv::CompositorConfig config;
  const std::string mode = MapString(args, "windowMode");
  if (mode == "fullscreen") {
    config.window_mode = wnv::WindowMode::kFullscreen;
  } else if (mode == "normal") {
    config.window_mode = wnv::WindowMode::kNormal;
  }
  config.socket_name = MapString(args, "socketName");
  config.xkb_rules = MapString(args, "xkbRules");
  config.xkb_model = MapString(args, "xkbModel");
  config.xkb_layout = MapString(args, "xkbLayout");
  config.xkb_variant = MapString(args, "xkbVariant");
  config.xkb_options = MapString(args, "xkbOptions");
  config.repeat_rate = static_cast<int>(MapInt(args, "repeatRate", 25));
  config.repeat_delay = static_cast<int>(MapInt(args, "repeatDelay", 600));
  config.background_argb = static_cast<uint32_t>(MapInt(args, "background", 0));
  config.enable_dmabuf = MapBool(args, "enableDmabuf", true);

  const int64_t view_id = g_next_view_id++;
  auto entry = std::make_unique<ViewEntry>();
  ViewEntry* raw = entry.get();
  entry->share_clipboard = MapBool(args, "shareClipboard", false);

  wnv::CompositorCallbacks callbacks;
  callbacks.frame_available = [self, raw]() {
    if (raw->texture != nullptr) {
      fl_texture_registrar_mark_texture_frame_available(self->texture_registrar,
                                                        raw->texture);
    }
  };
  callbacks.event = [self, view_id](const wnv::CompositorEvent& ev) {
    SendEvent(self, view_id, ev);
  };
  callbacks.cursor = [self](const wnv::CursorImage* img) { ApplyClientCursor(self, img); };
  callbacks.selection = [self, view_id](const std::vector<std::string>& mime_types) {
    OnNestedSelection(self, view_id, mime_types);
  };

  std::string error;
  entry->compositor = wnv::Compositor::Create(config, std::move(callbacks), &error);
  if (!entry->compositor) {
    return FL_METHOD_RESPONSE(
        fl_method_error_response_new("create_failed", error.c_str(), nullptr));
  }
  entry->texture = FL_TEXTURE(wnv_texture_new(entry->compositor->bridge()));
  if (!fl_texture_registrar_register_texture(self->texture_registrar, entry->texture)) {
    g_clear_object(&entry->texture);
    return FL_METHOD_RESPONSE(fl_method_error_response_new(
        "create_failed", "could not register the Flutter texture", nullptr));
  }
  entry->compositor->SetHostActive(WatchHostWindow(self));

  g_autoptr(FlValue) result = fl_value_new_map();
  fl_value_set_string_take(result, "viewId", fl_value_new_int(view_id));
  fl_value_set_string_take(result, "textureId",
                           fl_value_new_int(fl_texture_get_id(entry->texture)));
  fl_value_set_string_take(result, "socketName",
                           fl_value_new_string(entry->compositor->socket_name().c_str()));
  fl_value_set_string_take(result, "socketPath",
                           fl_value_new_string(entry->compositor->socket_path().c_str()));
  fl_value_set_string_take(result, "dmabuf",
                           fl_value_new_bool(entry->compositor->dmabuf_enabled()));
  fl_value_set_string_take(result, "inputMethodEnvironment", InputMethodEnvironment());
  LiveViews()[view_id] = raw;
  (*self->views)[view_id] = std::move(entry);
  if (raw->share_clipboard) {
    WatchHostClipboard(self);
    RefreshHostSelection(self);
  }
  return FL_METHOD_RESPONSE(fl_method_success_response_new(result));
}

static void DisposeView(WaylandNativeViewPlugin* self, int64_t view_id, ViewEntry* entry) {
  LiveViews().erase(view_id);
  if (entry->texture != nullptr) {
    fl_texture_registrar_unregister_texture(self->texture_registrar, entry->texture);
  }
  // Tear down the compositor first so clients see the display go away.
  entry->compositor.reset();
  g_clear_object(&entry->texture);
}

static void method_call_cb(FlMethodChannel* channel, FlMethodCall* method_call,
                           gpointer user_data) {
  auto* self = WAYLAND_NATIVE_VIEW_PLUGIN(user_data);
  const gchar* method = fl_method_call_get_name(method_call);
  FlValue* args = fl_method_call_get_args(method_call);
  g_autoptr(FlMethodResponse) response = nullptr;

  if (strcmp(method, "create") == 0) {
    response = HandleCreate(self, args);
  } else {
    const int64_t view_id = MapInt(args, "viewId", -1);
    ViewEntry* entry = FindView(self, view_id);
    if (entry == nullptr) {
      response = FL_METHOD_RESPONSE(
          fl_method_error_response_new("unknown_view", "no such view", nullptr));
    } else if (strcmp(method, "dispose") == 0) {
      DisposeView(self, view_id, entry);
      self->views->erase(view_id);
      response = FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
    } else if (strcmp(method, "resize") == 0) {
      entry->compositor->Resize(MapDouble(args, "width", 0), MapDouble(args, "height", 0),
                                MapDouble(args, "devicePixelRatio", 1.0));
      response = FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
    } else if (strcmp(method, "setInputEnabled") == 0) {
      entry->compositor->SetInputEnabled(MapBool(args, "enabled", true));
      response = FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
    } else if (strcmp(method, "closeToplevels") == 0) {
      entry->compositor->CloseToplevels();
      response = FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
    } else if (strcmp(method, "capture") == 0) {
      entry->compositor->RequestCapture(MapString(args, "path"));
      response = FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
    } else {
      response = FL_METHOD_RESPONSE(fl_method_not_implemented_response_new());
    }
  }
  g_autoptr(GError) error = nullptr;
  if (!fl_method_call_respond(method_call, response, &error)) {
    g_warning("[wayland_native_view] failed to respond to %s: %s", method,
              error ? error->message : "?");
  }
}

// dart:ffi input entry points. Dart normally runs on the GTK main thread; calls from another
// thread are queued in order. Handling a call may synchronously post an event back to Dart.
template <typename F>
static void WithView(int64_t view_id, F fn) {
  auto run = [view_id, fn] {
    auto it = LiveViews().find(view_id);
    if (it != LiveViews().end()) fn(it->second);
  };
  if (g_main_context_is_owner(g_main_context_default())) {
    run();
    return;
  }
  GSource* source = g_idle_source_new();
  g_source_set_priority(source, G_PRIORITY_DEFAULT);
  g_source_set_callback(
      source,
      [](gpointer task) -> gboolean {
        (*static_cast<std::function<void()>*>(task))();
        return G_SOURCE_REMOVE;
      },
      new std::function<void()>(std::move(run)),
      [](gpointer task) { delete static_cast<std::function<void()>*>(task); });
  g_source_attach(source, nullptr);
  g_source_unref(source);
}

extern "C" {

FLUTTER_PLUGIN_EXPORT void wnv_input_pointer(int64_t view_id, int32_t phase, double x,
                                             double y, int32_t buttons, int64_t time_ms) {
  WithView(view_id, [=](ViewEntry* e) {
    e->compositor->PointerEvent(static_cast<wnv::PointerPhase>(phase), x, y,
                                static_cast<uint32_t>(buttons), static_cast<uint32_t>(time_ms));
  });
}

FLUTTER_PLUGIN_EXPORT void wnv_input_scroll(int64_t view_id, double x, double y, double dx,
                                            double dy, int64_t time_ms, int32_t source,
                                            bool stop) {
  WithView(view_id, [=](ViewEntry* e) {
    e->compositor->ScrollEvent(x, y, dx, dy, static_cast<uint32_t>(time_ms),
                               static_cast<wnv::ScrollSource>(source), stop);
  });
}

FLUTTER_PLUGIN_EXPORT void wnv_input_key(int64_t view_id, int32_t evdev_code, bool pressed,
                                         int64_t time_ms) {
  WithView(view_id, [=](ViewEntry* e) {
    e->compositor->KeyEvent(static_cast<uint32_t>(evdev_code), pressed,
                            static_cast<uint32_t>(time_ms));
  });
}

FLUTTER_PLUGIN_EXPORT void wnv_input_touch(int64_t view_id, int32_t phase, int32_t id, double x,
                                           double y, int64_t time_ms) {
  WithView(view_id, [=](ViewEntry* e) {
    e->compositor->TouchEvent(static_cast<wnv::TouchPhase>(phase), id, x, y,
                              static_cast<uint32_t>(time_ms));
  });
}

// Focus travels with the input events so a key never overtakes the focus change before it.
FLUTTER_PLUGIN_EXPORT void wnv_input_focus_key(int64_t view_id, int32_t evdev_code) {
  WithView(view_id, [=](ViewEntry* e) {
    e->focus_keys.push_back(static_cast<uint32_t>(evdev_code));
  });
}

FLUTTER_PLUGIN_EXPORT void wnv_input_focus(int64_t view_id, bool focused) {
  WithView(view_id, [=](ViewEntry* e) {
    std::vector<uint32_t> keys;
    keys.swap(e->focus_keys);
    e->compositor->SetFocus(focused, keys);
  });
}

}  // extern "C"

static void wayland_native_view_plugin_dispose(GObject* object) {
  auto* self = WAYLAND_NATIVE_VIEW_PLUGIN(object);
  if (self->views != nullptr) {
    for (auto& kv : *self->views) DisposeView(self, kv.first, kv.second.get());
    delete self->views;
    self->views = nullptr;
  }
  UnwatchHostWindow(self);
  UnwatchHostClipboard(self);
  g_clear_object(&self->saved_cursor);
  g_clear_object(&self->applied_cursor);
  g_clear_object(&self->channel);
  g_clear_object(&self->texture_registrar);
  g_clear_object(&self->registrar);
  G_OBJECT_CLASS(wayland_native_view_plugin_parent_class)->dispose(object);
}

static void wayland_native_view_plugin_class_init(WaylandNativeViewPluginClass* klass) {
  G_OBJECT_CLASS(klass)->dispose = wayland_native_view_plugin_dispose;
}

static void wayland_native_view_plugin_init(WaylandNativeViewPlugin* self) {
  self->views = new std::map<int64_t, std::unique_ptr<ViewEntry>>();
}

void wayland_native_view_plugin_register_with_registrar(FlPluginRegistrar* registrar) {
  auto* plugin = WAYLAND_NATIVE_VIEW_PLUGIN(
      g_object_new(wayland_native_view_plugin_get_type(), nullptr));
  plugin->registrar = FL_PLUGIN_REGISTRAR(g_object_ref(registrar));
  plugin->texture_registrar =
      FL_TEXTURE_REGISTRAR(g_object_ref(fl_plugin_registrar_get_texture_registrar(registrar)));

  g_autoptr(FlStandardMethodCodec) codec = fl_standard_method_codec_new();
  plugin->channel = fl_method_channel_new(fl_plugin_registrar_get_messenger(registrar),
                                          kChannelName, FL_METHOD_CODEC(codec));
  fl_method_channel_set_method_call_handler(plugin->channel, method_call_cb,
                                            g_object_ref(plugin), g_object_unref);

  g_object_unref(plugin);
}
