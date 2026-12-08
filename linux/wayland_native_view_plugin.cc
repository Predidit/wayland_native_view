#include "include/wayland_native_view/wayland_native_view_plugin.h"

#include <flutter_linux/flutter_linux.h>
#include <gtk/gtk.h>

#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "wnv_compositor.h"
#include "wnv_renderer.h"

namespace {

constexpr char kChannelName[] = "wayland_native_view";
constexpr char kInputChannelName[] = "wayland_native_view/input";

// Input message kinds (first two list elements are [viewId, kind]).
enum InputKind : int64_t {
  kInputPointer = 0,  // [id, 0, phase, x, y, buttons, timeMs]
  kInputScroll = 1,   // [id, 1, x, y, dx, dy, timeMs, source, stop]
  kInputKey = 2,      // [id, 2, evdevCode, pressed, timeMs]
  kInputTouch = 3,    // [id, 3, phase, pointerId, x, y, timeMs]
};

struct ViewEntry {
  int64_t id = 0;
  std::unique_ptr<wnv::Compositor> compositor;
  FlTexture* texture = nullptr;
  int64_t texture_id = 0;
};

}  // namespace

#define WAYLAND_NATIVE_VIEW_PLUGIN(obj)                                     \
  (G_TYPE_CHECK_INSTANCE_CAST((obj), wayland_native_view_plugin_get_type(), \
                              WaylandNativeViewPlugin))

struct _WaylandNativeViewPlugin {
  GObject parent_instance;
  FlPluginRegistrar* registrar;
  FlTextureRegistrar* texture_registrar;
  FlMethodChannel* channel;
  FlBasicMessageChannel* input_channel;
  std::map<int64_t, std::unique_ptr<ViewEntry>>* views;
  int64_t next_view_id;
  // Cursor that Flutter had set before a client cursor replaced it.
  GdkCursor* saved_cursor;
  gboolean cursor_overridden;
  // The client cursor we installed last (owned), compared by identity to tell
  // whether Flutter has changed the cursor since.
  GdkCursor* applied_cursor;
  // The toplevel GtkWindow showing Flutter (weak), watched for activation.
  GtkWindow* host_window;
};

G_DEFINE_TYPE(WaylandNativeViewPlugin, wayland_native_view_plugin, g_object_get_type())

// ---------------------------------------------------------------------------
// Helpers for FlValue maps
// ---------------------------------------------------------------------------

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

static double ListDouble(FlValue* list, size_t i) {
  if (i >= fl_value_get_length(list)) return 0;
  FlValue* v = fl_value_get_list_value(list, i);
  if (fl_value_get_type(v) == FL_VALUE_TYPE_FLOAT) return fl_value_get_float(v);
  if (fl_value_get_type(v) == FL_VALUE_TYPE_INT) return static_cast<double>(fl_value_get_int(v));
  if (fl_value_get_type(v) == FL_VALUE_TYPE_BOOL) return fl_value_get_bool(v) ? 1 : 0;
  return 0;
}

static int64_t ListInt(FlValue* list, size_t i) {
  if (i >= fl_value_get_length(list)) return 0;
  FlValue* v = fl_value_get_list_value(list, i);
  if (fl_value_get_type(v) == FL_VALUE_TYPE_INT) return fl_value_get_int(v);
  if (fl_value_get_type(v) == FL_VALUE_TYPE_FLOAT) {
    return static_cast<int64_t>(fl_value_get_float(v));
  }
  if (fl_value_get_type(v) == FL_VALUE_TYPE_BOOL) return fl_value_get_bool(v) ? 1 : 0;
  return 0;
}

static ViewEntry* FindView(WaylandNativeViewPlugin* self, int64_t id) {
  auto it = self->views->find(id);
  return it == self->views->end() ? nullptr : it->second.get();
}

// ---------------------------------------------------------------------------
// Host window activation
// ---------------------------------------------------------------------------

// Embedded clients are activated only while the window showing Flutter is the
// active window, as they would be if they were real windows of the desktop.
static void OnHostActiveChanged(GtkWindow* window, GParamSpec*, gpointer user_data) {
  auto* self = static_cast<WaylandNativeViewPlugin*>(user_data);
  const bool active = gtk_window_is_active(window);
  if (g_getenv("WNV_DEBUG") != nullptr) {
    g_message("[wayland_native_view] host window active=%d", active);
  }
  if (self->views == nullptr) return;
  for (auto& kv : *self->views) kv.second->compositor->SetHostActive(active);
}

// Starts watching the host window on first use; returns whether it is active.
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

// ---------------------------------------------------------------------------
// Cursor
// ---------------------------------------------------------------------------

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
    // Pointer left the client. Put Flutter's cursor back, unless Flutter has
    // already installed a new one for whatever is under the pointer now.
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
    case wnv::CursorImage::Kind::kDefault:
      cursor = gdk_cursor_new_from_name(display, "default");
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
    g_message("[wayland_native_view] client cursor: kind=%d %dx%d@%d hotspot=%d,%d",
              static_cast<int>(img->kind), img->width, img->height, img->scale,
              img->hotspot_x, img->hotspot_y);
  }
  gdk_window_set_cursor(window, cursor);
  g_clear_object(&self->applied_cursor);
  self->applied_cursor = cursor;  // takes our reference
}

// ---------------------------------------------------------------------------
// Events to Dart
// ---------------------------------------------------------------------------

static const char* EventTypeName(wnv::CompositorEvent::Type type) {
  switch (type) {
    case wnv::CompositorEvent::Type::kClientConnected: return "clientConnected";
    case wnv::CompositorEvent::Type::kClientDisconnected: return "clientDisconnected";
    case wnv::CompositorEvent::Type::kToplevelMapped: return "toplevelMapped";
    case wnv::CompositorEvent::Type::kToplevelUnmapped: return "toplevelUnmapped";
    case wnv::CompositorEvent::Type::kToplevelTitle: return "toplevelTitle";
    case wnv::CompositorEvent::Type::kToplevelAppId: return "toplevelAppId";
    case wnv::CompositorEvent::Type::kToplevelSize: return "toplevelSize";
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
  fl_method_channel_invoke_method(self->channel, "onEvent", map, nullptr, nullptr, nullptr);
}

// ---------------------------------------------------------------------------
// Method channel
// ---------------------------------------------------------------------------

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

  const int64_t view_id = self->next_view_id++;
  auto entry = std::make_unique<ViewEntry>();
  entry->id = view_id;
  ViewEntry* raw = entry.get();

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
  entry->texture_id = fl_texture_get_id(entry->texture);
  entry->compositor->SetHostActive(WatchHostWindow(self));

  g_autoptr(FlValue) result = fl_value_new_map();
  fl_value_set_string_take(result, "viewId", fl_value_new_int(view_id));
  fl_value_set_string_take(result, "textureId", fl_value_new_int(entry->texture_id));
  fl_value_set_string_take(result, "socketName",
                           fl_value_new_string(entry->compositor->socket_name().c_str()));
  fl_value_set_string_take(result, "socketPath",
                           fl_value_new_string(entry->compositor->socket_path().c_str()));
  fl_value_set_string_take(result, "dmabuf",
                           fl_value_new_bool(entry->compositor->dmabuf_enabled()));
  (*self->views)[view_id] = std::move(entry);
  return FL_METHOD_RESPONSE(fl_method_success_response_new(result));
}

static void DisposeView(WaylandNativeViewPlugin* self, ViewEntry* entry) {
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
      DisposeView(self, entry);
      self->views->erase(view_id);
      response = FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
    } else if (strcmp(method, "resize") == 0) {
      entry->compositor->Resize(MapDouble(args, "width", 0), MapDouble(args, "height", 0),
                                MapDouble(args, "devicePixelRatio", 1.0));
      response = FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
    } else if (strcmp(method, "setInputEnabled") == 0) {
      entry->compositor->SetInputEnabled(MapBool(args, "enabled", true));
      response = FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
    } else if (strcmp(method, "setFocus") == 0) {
      std::vector<uint32_t> keys;
      FlValue* list = MapLookup(args, "keys");
      if (list != nullptr && fl_value_get_type(list) == FL_VALUE_TYPE_LIST) {
        for (size_t i = 0; i < fl_value_get_length(list); i++) {
          keys.push_back(static_cast<uint32_t>(ListInt(list, i)));
        }
      }
      entry->compositor->SetFocus(MapBool(args, "focused", false), keys);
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

// ---------------------------------------------------------------------------
// Input channel (hot path)
// ---------------------------------------------------------------------------

static void input_message_cb(FlBasicMessageChannel* channel, FlValue* message,
                             FlBasicMessageChannelResponseHandle* response_handle,
                             gpointer user_data) {
  auto* self = WAYLAND_NATIVE_VIEW_PLUGIN(user_data);
  if (message != nullptr && fl_value_get_type(message) == FL_VALUE_TYPE_LIST &&
      fl_value_get_length(message) >= 2) {
    ViewEntry* entry = FindView(self, ListInt(message, 0));
    if (entry != nullptr) {
      wnv::Compositor* c = entry->compositor.get();
      switch (ListInt(message, 1)) {
        case kInputPointer:
          c->PointerEvent(static_cast<wnv::PointerPhase>(ListInt(message, 2)),
                          ListDouble(message, 3), ListDouble(message, 4),
                          static_cast<uint32_t>(ListInt(message, 5)),
                          static_cast<uint32_t>(ListInt(message, 6)));
          break;
        case kInputScroll:
          c->ScrollEvent(ListDouble(message, 2), ListDouble(message, 3),
                         ListDouble(message, 4), ListDouble(message, 5),
                         static_cast<uint32_t>(ListInt(message, 6)),
                         static_cast<wnv::ScrollSource>(ListInt(message, 7)),
                         ListInt(message, 8) != 0);
          break;
        case kInputKey:
          c->KeyEvent(static_cast<uint32_t>(ListInt(message, 2)), ListInt(message, 3) != 0,
                      static_cast<uint32_t>(ListInt(message, 4)));
          break;
        case kInputTouch:
          c->TouchEvent(static_cast<wnv::TouchPhase>(ListInt(message, 2)),
                        static_cast<int32_t>(ListInt(message, 3)), ListDouble(message, 4),
                        ListDouble(message, 5), static_cast<uint32_t>(ListInt(message, 6)));
          break;
        default:
          break;
      }
    }
  }
  fl_basic_message_channel_respond(channel, response_handle, nullptr, nullptr);
}

// ---------------------------------------------------------------------------
// GObject boilerplate
// ---------------------------------------------------------------------------

static void wayland_native_view_plugin_dispose(GObject* object) {
  auto* self = WAYLAND_NATIVE_VIEW_PLUGIN(object);
  if (self->views != nullptr) {
    for (auto& kv : *self->views) DisposeView(self, kv.second.get());
    delete self->views;
    self->views = nullptr;
  }
  UnwatchHostWindow(self);
  g_clear_object(&self->saved_cursor);
  g_clear_object(&self->applied_cursor);
  g_clear_object(&self->channel);
  g_clear_object(&self->input_channel);
  g_clear_object(&self->texture_registrar);
  g_clear_object(&self->registrar);
  G_OBJECT_CLASS(wayland_native_view_plugin_parent_class)->dispose(object);
}

static void wayland_native_view_plugin_class_init(WaylandNativeViewPluginClass* klass) {
  G_OBJECT_CLASS(klass)->dispose = wayland_native_view_plugin_dispose;
}

static void wayland_native_view_plugin_init(WaylandNativeViewPlugin* self) {
  self->views = new std::map<int64_t, std::unique_ptr<ViewEntry>>();
  self->next_view_id = 1;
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

  g_autoptr(FlStandardMessageCodec) message_codec = fl_standard_message_codec_new();
  plugin->input_channel =
      fl_basic_message_channel_new(fl_plugin_registrar_get_messenger(registrar),
                                   kInputChannelName, FL_MESSAGE_CODEC(message_codec));
  fl_basic_message_channel_set_message_handler(plugin->input_channel, input_message_cb,
                                               g_object_ref(plugin), g_object_unref);

  g_object_unref(plugin);
}
