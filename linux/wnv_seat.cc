// wl_seat: pointer, keyboard and touch. Input arrives from Flutter widgets
// (via the plugin) in view-local logical coordinates and is routed to the
// client surface under the pointer / with keyboard focus.

#include <linux/input-event-codes.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "wnv_internal.h"

namespace wnv {

namespace {

constexpr double kFlutterPixelsPerWheelNotch = 53.0;  // see fl_scrolling_manager
constexpr double kWaylandAxisPerNotch = 10.0;

uint32_t FlutterBitToLinuxButton(uint32_t bit) {
  switch (bit) {
    case 0x01: return BTN_LEFT;
    case 0x02: return BTN_RIGHT;
    case 0x04: return BTN_MIDDLE;
    case 0x08: return BTN_SIDE;   // back
    case 0x10: return BTN_EXTRA;  // forward
    default: return 0;
  }
}

void ResourceUnlink(wl_resource* r) { wl_list_remove(wl_resource_get_link(r)); }

// ---------------------------------------------------------------------------
// wl_pointer
// ---------------------------------------------------------------------------

void PointerSetCursor(wl_client* client, wl_resource* r, uint32_t,
                      wl_resource* surface_res, int32_t hx, int32_t hy) {
  auto* comp = static_cast<CompositorImpl*>(wl_resource_get_user_data(r));
  if (comp == nullptr) return;
  if (comp->pointer_focus == nullptr || comp->pointer_focus->client != client) return;
  Surface* s = surface_res ? SurfaceFromResource(surface_res) : nullptr;
  if (s != nullptr) {
    if (s->role != SurfaceRole::kNone && s->role != SurfaceRole::kCursor) {
      wl_resource_post_error(r, WL_POINTER_ERROR_ROLE, "surface already has a role");
      return;
    }
    s->role = SurfaceRole::kCursor;
    // Cursor surfaces are on our single output too; toolkits (GTK3) pick the
    // cursor image scale from the outputs the cursor surface has entered.
    comp->SendSurfaceEnter(s);
  }
  comp->cursor_surface = s;
  comp->cursor_hotspot_x = hx;
  comp->cursor_hotspot_y = hy;
  comp->UpdateCursor();
}

void PointerRelease(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

const struct wl_pointer_interface kPointerImpl = {PointerSetCursor, PointerRelease};

// ---------------------------------------------------------------------------
// wl_keyboard / wl_touch
// ---------------------------------------------------------------------------

void KeyboardRelease(wl_client*, wl_resource* r) { wl_resource_destroy(r); }
const struct wl_keyboard_interface kKeyboardImpl = {KeyboardRelease};

void TouchRelease(wl_client*, wl_resource* r) { wl_resource_destroy(r); }
const struct wl_touch_interface kTouchImpl = {TouchRelease};

// ---------------------------------------------------------------------------
// wl_seat
// ---------------------------------------------------------------------------

void SeatGetPointer(wl_client* client, wl_resource* r, uint32_t id) {
  auto* comp = static_cast<CompositorImpl*>(wl_resource_get_user_data(r));
  wl_resource* res = wl_resource_create(client, &wl_pointer_interface,
                                        wl_resource_get_version(r), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(res, &kPointerImpl, comp, ResourceUnlink);
  wl_list_insert(&comp->pointer_resources, wl_resource_get_link(res));
  Surface* focus = comp->pointer_focus;
  if (focus != nullptr && focus->client == client) {
    wl_pointer_send_enter(res, wl_display_next_serial(comp->display), focus->resource,
                          wl_fixed_from_double(comp->pointer_x - focus->global_x),
                          wl_fixed_from_double(comp->pointer_y - focus->global_y));
    if (wl_resource_get_version(res) >= WL_POINTER_FRAME_SINCE_VERSION) {
      wl_pointer_send_frame(res);
    }
  }
}

void SeatGetKeyboard(wl_client* client, wl_resource* r, uint32_t id) {
  auto* comp = static_cast<CompositorImpl*>(wl_resource_get_user_data(r));
  wl_resource* res = wl_resource_create(client, &wl_keyboard_interface,
                                        wl_resource_get_version(r), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(res, &kKeyboardImpl, comp, ResourceUnlink);
  wl_list_insert(&comp->keyboard_resources, wl_resource_get_link(res));
  wl_keyboard_send_keymap(res, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, comp->keymap_fd,
                          comp->keymap_size);
  if (wl_resource_get_version(res) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION) {
    wl_keyboard_send_repeat_info(res, comp->config.repeat_rate,
                                 comp->config.repeat_delay);
  }
  Surface* focus = comp->keyboard_focus;
  if (focus != nullptr && focus->client == client) {
    wl_array keys;
    wl_array_init(&keys);
    for (uint32_t k : comp->pressed_keys) {
      *static_cast<uint32_t*>(wl_array_add(&keys, sizeof(uint32_t))) = k;
    }
    const uint32_t serial = wl_display_next_serial(comp->display);
    wl_keyboard_send_enter(res, serial, focus->resource, &keys);
    wl_array_release(&keys);
    wl_keyboard_send_modifiers(res, serial, comp->mods_depressed, comp->mods_latched,
                               comp->mods_locked, comp->group);
  }
}

void SeatGetTouch(wl_client* client, wl_resource* r, uint32_t id) {
  auto* comp = static_cast<CompositorImpl*>(wl_resource_get_user_data(r));
  wl_resource* res = wl_resource_create(client, &wl_touch_interface,
                                        wl_resource_get_version(r), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(res, &kTouchImpl, comp, ResourceUnlink);
  wl_list_insert(&comp->touch_resources, wl_resource_get_link(res));
}

void SeatRelease(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

const struct wl_seat_interface kSeatImpl = {
    SeatGetPointer,
    SeatGetKeyboard,
    SeatGetTouch,
    SeatRelease,
};

void SeatBind(wl_client* client, void* data, uint32_t version, uint32_t id) {
  wl_resource* r = wl_resource_create(
      client, &wl_seat_interface,
      static_cast<int>(std::min<uint32_t>(version, kSeatVersion)), id);
  if (r == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(r, &kSeatImpl, data, nullptr);
  wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD |
                                   WL_SEAT_CAPABILITY_TOUCH);
  if (wl_resource_get_version(r) >= WL_SEAT_NAME_SINCE_VERSION) {
    wl_seat_send_name(r, "seat0");
  }
}

}  // namespace

// ===========================================================================
// Setup
// ===========================================================================

bool CompositorImpl::InitSeat(std::string* error) {
  xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  if (xkb_ctx == nullptr) {
    *error = "xkb_context_new failed";
    return false;
  }
  xkb_rule_names names = {};
  names.rules = config.xkb_rules.empty() ? nullptr : config.xkb_rules.c_str();
  names.model = config.xkb_model.empty() ? nullptr : config.xkb_model.c_str();
  names.layout = config.xkb_layout.empty() ? nullptr : config.xkb_layout.c_str();
  names.variant = config.xkb_variant.empty() ? nullptr : config.xkb_variant.c_str();
  names.options = config.xkb_options.empty() ? nullptr : config.xkb_options.c_str();
  keymap = xkb_keymap_new_from_names(xkb_ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
  if (keymap == nullptr) {
    WNV_WARN("invalid keyboard layout, falling back to the default keymap");
    xkb_rule_names defaults = {};
    keymap = xkb_keymap_new_from_names(xkb_ctx, &defaults, XKB_KEYMAP_COMPILE_NO_FLAGS);
  }
  if (keymap == nullptr) {
    *error = "could not compile an XKB keymap";
    return false;
  }
  xkb = xkb_state_new(keymap);
  char* str = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
  if (str == nullptr) {
    *error = "could not serialize the XKB keymap";
    return false;
  }
  keymap_size = static_cast<uint32_t>(strlen(str) + 1);
  keymap_fd = CreateSealedMemfd("wnv-keymap", str, keymap_size);
  free(str);
  if (keymap_fd < 0) {
    *error = "could not create the keymap memfd";
    return false;
  }
  seat_global = wl_global_create(display, &wl_seat_interface, kSeatVersion, this, SeatBind);
  if (seat_global == nullptr) {
    *error = "failed to create wl_seat";
    return false;
  }
  return true;
}

// ===========================================================================
// Pointer
// ===========================================================================

void CompositorImpl::SendPointerFrame(wl_client* client) {
  wl_resource* r;
  wl_resource_for_each(r, &pointer_resources) {
    if (wl_resource_get_client(r) == client &&
        wl_resource_get_version(r) >= WL_POINTER_FRAME_SINCE_VERSION) {
      wl_pointer_send_frame(r);
    }
  }
}

void CompositorImpl::SetPointerFocus(Surface* s, double sx, double sy) {
  if (s == pointer_focus) return;
  Surface* old = pointer_focus;
  if (old != nullptr) {
    const uint32_t serial = wl_display_next_serial(display);
    wl_resource* r;
    wl_resource_for_each(r, &pointer_resources) {
      if (wl_resource_get_client(r) == old->client) {
        wl_pointer_send_leave(r, serial, old->resource);
      }
    }
    SendPointerFrame(old->client);
  }
  pointer_focus = s;
  if (old == nullptr || s == nullptr || old->client != s->client) {
    // The new client has to set its own cursor.
    cursor_surface = nullptr;
  }
  if (s != nullptr) {
    const uint32_t serial = wl_display_next_serial(display);
    wl_resource* r;
    wl_resource_for_each(r, &pointer_resources) {
      if (wl_resource_get_client(r) == s->client) {
        wl_pointer_send_enter(r, serial, s->resource, wl_fixed_from_double(sx),
                              wl_fixed_from_double(sy));
      }
    }
    SendPointerFrame(s->client);
  } else if (cursor_overridden && callbacks.cursor) {
    // Pointer is over no client surface: give the cursor back to Flutter.
    callbacks.cursor(nullptr);
    cursor_overridden = false;
  }
}

void CompositorImpl::UpdatePointerFocus(uint32_t time_ms, bool send_motion) {
  Surface* target = nullptr;
  double sx = 0, sy = 0;
  if (implicit_grab != nullptr) {
    UpdateSceneGeometry();
    target = implicit_grab;
    sx = pointer_x - target->global_x;
    sy = pointer_y - target->global_y;
  } else if (pointer_inside) {
    target = SurfaceAt(pointer_x, pointer_y, &sx, &sy);
  }
  if (target != pointer_focus) {
    SetPointerFocus(target, sx, sy);
    return;
  }
  if (send_motion && target != nullptr) {
    wl_resource* r;
    wl_resource_for_each(r, &pointer_resources) {
      if (wl_resource_get_client(r) == target->client) {
        wl_pointer_send_motion(r, time_ms, wl_fixed_from_double(sx),
                               wl_fixed_from_double(sy));
      }
    }
    SendPointerFrame(target->client);
  }
}

bool CompositorImpl::AnyGrabbingPopup() const {
  for (XdgSurface* p : popups) {
    if (p->mapped && p->grab && !p->popup_done) return true;
  }
  return false;
}

bool CompositorImpl::IsInGrabChain(Surface* s) const {
  for (int guard = 0; s != nullptr && guard < 64; guard++) {
    if (s->subsurface != nullptr) {
      s = s->subsurface->parent;
      continue;
    }
    return s->xdg != nullptr && s->xdg->role == XdgRole::kPopup;
  }
  return false;
}

void CompositorImpl::SendButton(uint32_t button, bool pressed, uint32_t time_ms) {
  Surface* target = implicit_grab != nullptr ? implicit_grab : pointer_focus;
  if (target == nullptr) return;
  const uint32_t serial = wl_display_next_serial(display);
  wl_resource* r;
  wl_resource_for_each(r, &pointer_resources) {
    if (wl_resource_get_client(r) == target->client) {
      wl_pointer_send_button(r, serial, time_ms, button,
                             pressed ? WL_POINTER_BUTTON_STATE_PRESSED
                                     : WL_POINTER_BUTTON_STATE_RELEASED);
    }
  }
  SendPointerFrame(target->client);
}

void CompositorImpl::HandleButton(uint32_t bit, bool pressed, uint32_t time_ms) {
  const uint32_t button = FlutterBitToLinuxButton(bit);
  if (button == 0) return;
  if (pressed) {
    if (AnyGrabbingPopup() && !IsInGrabChain(pointer_focus)) {
      // A click outside an open menu closes it and is not delivered.
      DismissPopups(nullptr);
      swallowed_buttons |= bit;
      UpdatePointerFocus(time_ms, true);
      return;
    }
    if (pointer_focus == nullptr) {
      swallowed_buttons |= bit;
      return;
    }
    if (pressed_buttons.empty()) implicit_grab = pointer_focus;
    pressed_buttons.push_back(button);
    // Click to activate (and raise) a window.
    XdgSurface* top = ToplevelOf(pointer_focus);
    if (top != nullptr && top != active_toplevel) {
      active_toplevel = top;
      RaiseToplevel(top);
      UpdateKeyboardFocus();
    }
    SendButton(button, true, time_ms);
  } else {
    if (swallowed_buttons & bit) {
      swallowed_buttons &= ~bit;
      return;
    }
    auto it = std::find(pressed_buttons.begin(), pressed_buttons.end(), button);
    if (it == pressed_buttons.end()) return;
    pressed_buttons.erase(it);
    SendButton(button, false, time_ms);
  }
}

void CompositorImpl::PointerEvent(PointerPhase phase, double x, double y,
                                  uint32_t buttons, uint32_t time_ms) {
  if (!input_enabled) return;
  switch (phase) {
    case PointerPhase::kLeave:
      pointer_inside = false;
      if (implicit_grab == nullptr) SetPointerFocus(nullptr, 0, 0);
      if (cursor_overridden && callbacks.cursor) {
        callbacks.cursor(nullptr);
        cursor_overridden = false;
      }
      break;
    case PointerPhase::kCancel: {
      std::vector<uint32_t> held = pressed_buttons;
      for (uint32_t b : held) SendButton(b, false, time_ms);
      pressed_buttons.clear();
      implicit_grab = nullptr;
      flutter_buttons = 0;
      swallowed_buttons = 0;
      UpdatePointerFocus(time_ms, false);
      break;
    }
    case PointerPhase::kMove:
    case PointerPhase::kDown:
    case PointerPhase::kUp: {
      pointer_inside = true;
      pointer_x = x;
      pointer_y = y;
      UpdatePointerFocus(time_ms, true);
      const uint32_t changed = buttons ^ flutter_buttons;
      for (uint32_t bit = 1; bit <= 0x10; bit <<= 1) {
        if (changed & bit) HandleButton(bit, (buttons & bit) != 0, time_ms);
      }
      flutter_buttons = buttons;
      if (pressed_buttons.empty() && implicit_grab != nullptr) {
        implicit_grab = nullptr;
        // The pointer may now be over a different surface.
        UpdatePointerFocus(time_ms, false);
      }
      break;
    }
  }
  wl_display_flush_clients(display);
}

void CompositorImpl::ScrollEvent(double x, double y, double dx, double dy,
                                 uint32_t time_ms, ScrollSource source, bool stop) {
  if (!input_enabled) return;
  pointer_inside = true;
  pointer_x = x;
  pointer_y = y;
  UpdatePointerFocus(time_ms, true);
  Surface* target = implicit_grab != nullptr ? implicit_grab : pointer_focus;
  if (target == nullptr) return;

  const double vy = dy * kWaylandAxisPerNotch / kFlutterPixelsPerWheelNotch;
  const double vx = dx * kWaylandAxisPerNotch / kFlutterPixelsPerWheelNotch;
  auto discrete = [](double d) -> int32_t {
    double notches = d / kFlutterPixelsPerWheelNotch;
    double rounded = std::round(notches);
    if (rounded == 0 || std::fabs(notches - rounded) > 0.01) return 0;
    return static_cast<int32_t>(rounded);
  };

  wl_resource* r;
  wl_resource_for_each(r, &pointer_resources) {
    if (wl_resource_get_client(r) != target->client) continue;
    const int version = wl_resource_get_version(r);
    if (version >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION) {
      uint32_t src = WL_POINTER_AXIS_SOURCE_WHEEL;
      if (source == ScrollSource::kFinger) src = WL_POINTER_AXIS_SOURCE_FINGER;
      if (source == ScrollSource::kContinuous) src = WL_POINTER_AXIS_SOURCE_CONTINUOUS;
      if (dx != 0 || dy != 0 || stop) wl_pointer_send_axis_source(r, src);
    }
    if (dy != 0) {
      if (source == ScrollSource::kWheel &&
          version >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION) {
        int32_t d = discrete(dy);
        if (d != 0) wl_pointer_send_axis_discrete(r, WL_POINTER_AXIS_VERTICAL_SCROLL, d);
      }
      wl_pointer_send_axis(r, time_ms, WL_POINTER_AXIS_VERTICAL_SCROLL,
                           wl_fixed_from_double(vy));
    }
    if (dx != 0) {
      if (source == ScrollSource::kWheel &&
          version >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION) {
        int32_t d = discrete(dx);
        if (d != 0) wl_pointer_send_axis_discrete(r, WL_POINTER_AXIS_HORIZONTAL_SCROLL, d);
      }
      wl_pointer_send_axis(r, time_ms, WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                           wl_fixed_from_double(vx));
    }
    if (stop && version >= WL_POINTER_AXIS_STOP_SINCE_VERSION) {
      wl_pointer_send_axis_stop(r, time_ms, WL_POINTER_AXIS_VERTICAL_SCROLL);
      wl_pointer_send_axis_stop(r, time_ms, WL_POINTER_AXIS_HORIZONTAL_SCROLL);
    }
    if (version >= WL_POINTER_FRAME_SINCE_VERSION) wl_pointer_send_frame(r);
  }
  wl_display_flush_clients(display);
}

void CompositorImpl::UpdateCursor() {
  if (!callbacks.cursor || pointer_focus == nullptr) return;
  CursorImage img;
  if (cursor_surface == nullptr) {
    img.kind = CursorImage::Kind::kHidden;
  } else if (cursor_surface->shm) {
    ShmContent* c = cursor_surface->shm.get();
    std::lock_guard<std::mutex> lock(c->mu);
    const int logical_w = cursor_surface->width();
    const int logical_h = cursor_surface->height();
    if (c->width <= 0 || c->height <= 0 || logical_w <= 0 || logical_h <= 0) return;

    // Part of the buffer shown (wp_viewport source), in buffer pixels.
    const int buffer_scale = std::max(1, cursor_surface->scale);
    double src_x = 0, src_y = 0, src_w = c->width, src_h = c->height;
    if (cursor_surface->source_w > 0) {
      src_x = cursor_surface->source_x * buffer_scale;
      src_y = cursor_surface->source_y * buffer_scale;
      src_w = cursor_surface->source_w * buffer_scale;
      src_h = cursor_surface->source_h * buffer_scale;
    }
    // GDK cursors only take integer scales. Keep an integer image scale
    // (buffer scale, or a viewport destination such as mpv's), and resample
    // any other ratio (GTK 4 shows a 32 px cursor at 42 logical px) at the
    // output scale.
    const double ratio = src_w / logical_w;
    const long whole = std::lround(ratio);
    const int scale = whole >= 1 && std::fabs(ratio - whole) < 0.01
                          ? static_cast<int>(whole)
                          : std::max(1, output_scale);
    img.kind = CursorImage::Kind::kImage;
    img.scale = scale;
    img.width = logical_w * scale;
    img.height = logical_h * scale;
    img.hotspot_x = cursor_hotspot_x;
    img.hotspot_y = cursor_hotspot_y;
    img.pixels.resize(static_cast<size_t>(img.width) * img.height * 4);

    // Crop, scale and convert to premultiplied ARGB32 in one composite.
    const pixman_format_code_t format =
        c->swizzle ? (c->opaque ? PIXMAN_x8r8g8b8 : PIXMAN_a8r8g8b8)
                   : (c->opaque ? PIXMAN_x8b8g8r8 : PIXMAN_a8b8g8r8);
    pixman_image_t* src = pixman_image_create_bits(
        format, c->width, c->height, reinterpret_cast<uint32_t*>(c->pixels.data()),
        c->width * 4);
    pixman_image_t* dst = pixman_image_create_bits(
        PIXMAN_a8r8g8b8, img.width, img.height,
        reinterpret_cast<uint32_t*>(img.pixels.data()), img.width * 4);
    pixman_transform_t transform = {{
        {pixman_double_to_fixed(src_w / img.width), 0, pixman_double_to_fixed(src_x)},
        {0, pixman_double_to_fixed(src_h / img.height), pixman_double_to_fixed(src_y)},
        {0, 0, pixman_fixed_1},
    }};
    pixman_image_set_transform(src, &transform);
    pixman_image_set_filter(src, PIXMAN_FILTER_BILINEAR, nullptr, 0);
    pixman_image_composite32(PIXMAN_OP_SRC, src, nullptr, dst, 0, 0, 0, 0, 0, 0, img.width,
                             img.height);
    pixman_image_unref(src);
    pixman_image_unref(dst);
  } else {
    // Not committed yet (or a GPU buffer): wait for the shm content.
    return;
  }
  callbacks.cursor(&img);
  cursor_overridden = true;
}

// ===========================================================================
// Touch
// ===========================================================================

void CompositorImpl::TouchEvent(TouchPhase phase, int32_t id, double x, double y,
                                uint32_t time_ms) {
  if (!input_enabled) return;
  auto find = [&](int32_t tid) {
    return std::find_if(touch_points.begin(), touch_points.end(),
                        [&](const TouchPoint& p) { return p.id == tid; });
  };
  auto send_frame = [&](wl_client* client) {
    wl_resource* r;
    wl_resource_for_each(r, &touch_resources) {
      if (wl_resource_get_client(r) == client) wl_touch_send_frame(r);
    }
  };
  switch (phase) {
    case TouchPhase::kDown: {
      double sx, sy;
      Surface* s = SurfaceAt(x, y, &sx, &sy);
      if (AnyGrabbingPopup() && !IsInGrabChain(s)) {
        DismissPopups(nullptr);
        break;
      }
      if (s == nullptr || find(id) != touch_points.end()) break;
      touch_points.push_back({id, s, s->global_x, s->global_y});
      const uint32_t serial = wl_display_next_serial(display);
      wl_resource* r;
      wl_resource_for_each(r, &touch_resources) {
        if (wl_resource_get_client(r) == s->client) {
          wl_touch_send_down(r, serial, time_ms, s->resource, id,
                             wl_fixed_from_double(sx), wl_fixed_from_double(sy));
        }
      }
      send_frame(s->client);
      break;
    }
    case TouchPhase::kMove: {
      auto it = find(id);
      if (it == touch_points.end()) break;
      wl_resource* r;
      wl_resource_for_each(r, &touch_resources) {
        if (wl_resource_get_client(r) == it->surface->client) {
          wl_touch_send_motion(r, time_ms, id, wl_fixed_from_double(x - it->origin_x),
                               wl_fixed_from_double(y - it->origin_y));
        }
      }
      send_frame(it->surface->client);
      break;
    }
    case TouchPhase::kUp: {
      auto it = find(id);
      if (it == touch_points.end()) break;
      wl_client* client = it->surface->client;
      const uint32_t serial = wl_display_next_serial(display);
      wl_resource* r;
      wl_resource_for_each(r, &touch_resources) {
        if (wl_resource_get_client(r) == client) wl_touch_send_up(r, serial, time_ms, id);
      }
      send_frame(client);
      touch_points.erase(it);
      break;
    }
    case TouchPhase::kCancel: {
      std::vector<wl_client*> clients;
      for (const TouchPoint& p : touch_points) {
        if (std::find(clients.begin(), clients.end(), p.surface->client) == clients.end()) {
          clients.push_back(p.surface->client);
        }
      }
      for (wl_client* c : clients) {
        wl_resource* r;
        wl_resource_for_each(r, &touch_resources) {
          if (wl_resource_get_client(r) == c) wl_touch_send_cancel(r);
        }
      }
      touch_points.clear();
      break;
    }
  }
  wl_display_flush_clients(display);
}

// ===========================================================================
// Keyboard
// ===========================================================================

void CompositorImpl::SendModifiers(Surface* target) {
  if (target == nullptr) return;
  const uint32_t serial = wl_display_next_serial(display);
  wl_resource* r;
  wl_resource_for_each(r, &keyboard_resources) {
    if (wl_resource_get_client(r) == target->client) {
      wl_keyboard_send_modifiers(r, serial, mods_depressed, mods_latched, mods_locked, group);
    }
  }
}

void CompositorImpl::SetKeyboardFocus(Surface* s) {
  if (s == keyboard_focus) return;
  Surface* old = keyboard_focus;
  if (old != nullptr) {
    const uint32_t serial = wl_display_next_serial(display);
    wl_resource* r;
    wl_resource_for_each(r, &keyboard_resources) {
      if (wl_resource_get_client(r) == old->client) {
        wl_keyboard_send_leave(r, serial, old->resource);
      }
    }
  }
  keyboard_focus = s;
  if (s != nullptr) {
    // The selection must be offered before keyboard focus is gained.
    SendSelection(s->client);
    wl_array keys;
    wl_array_init(&keys);
    for (uint32_t k : pressed_keys) {
      *static_cast<uint32_t*>(wl_array_add(&keys, sizeof(uint32_t))) = k;
    }
    const uint32_t serial = wl_display_next_serial(display);
    wl_resource* r;
    wl_resource_for_each(r, &keyboard_resources) {
      if (wl_resource_get_client(r) == s->client) {
        wl_keyboard_send_enter(r, serial, s->resource, &keys);
      }
    }
    wl_array_release(&keys);
    SendModifiers(s);
  }
  for (XdgSurface* xs : toplevels) SendToplevelConfigure(xs, false);
}

void CompositorImpl::UpdateKeyboardFocus() {
  Surface* target = nullptr;
  if (KeyboardActive()) {
    for (auto it = popups.rbegin(); it != popups.rend(); ++it) {
      XdgSurface* p = *it;
      if (p->mapped && p->grab && !p->popup_done && p->surface != nullptr) {
        target = p->surface;
        break;
      }
    }
    if (target == nullptr) {
      XdgSurface* t = active_toplevel;
      if (t == nullptr || !t->mapped) {
        t = nullptr;
        for (auto it = toplevels.rbegin(); it != toplevels.rend(); ++it) {
          if ((*it)->mapped) {
            t = *it;
            break;
          }
        }
      }
      if (t != nullptr && t->surface != nullptr) {
        active_toplevel = t;
        target = t->surface;
      }
    }
  }
  SetKeyboardFocus(target);
  for (XdgSurface* xs : toplevels) SendToplevelConfigure(xs, false);
}

void CompositorImpl::ScheduleRefocus() {
  if (destroying || refocus_idle != 0) return;
  refocus_idle = g_idle_add_full(
      G_PRIORITY_DEFAULT,
      [](gpointer data) -> gboolean {
        auto* self = static_cast<CompositorImpl*>(data);
        self->refocus_idle = 0;
        self->UpdateKeyboardFocus();
        if (self->pointer_inside && self->pressed_buttons.empty()) {
          self->UpdatePointerFocus(NowMs(), true);
        }
        wl_display_flush_clients(self->display);
        return G_SOURCE_REMOVE;
      },
      this, nullptr);
}

void CompositorImpl::KeyEvent(uint32_t key, bool pressed, uint32_t time_ms) {
  if (!KeyboardActive()) return;
  auto it = std::find(pressed_keys.begin(), pressed_keys.end(), key);
  const bool was_pressed = it != pressed_keys.end();
  if (pressed == was_pressed) return;  // repeats are generated client side
  if (pressed) {
    pressed_keys.push_back(key);
  } else {
    pressed_keys.erase(it);
  }
  xkb_state_update_key(xkb, key + 8, pressed ? XKB_KEY_DOWN : XKB_KEY_UP);

  if (keyboard_focus != nullptr) {
    const uint32_t serial = wl_display_next_serial(display);
    wl_resource* r;
    wl_resource_for_each(r, &keyboard_resources) {
      if (wl_resource_get_client(r) == keyboard_focus->client) {
        wl_keyboard_send_key(r, serial, time_ms, key,
                             pressed ? WL_KEYBOARD_KEY_STATE_PRESSED
                                     : WL_KEYBOARD_KEY_STATE_RELEASED);
      }
    }
  }
  const uint32_t dep = xkb_state_serialize_mods(xkb, XKB_STATE_MODS_DEPRESSED);
  const uint32_t lat = xkb_state_serialize_mods(xkb, XKB_STATE_MODS_LATCHED);
  const uint32_t loc = xkb_state_serialize_mods(xkb, XKB_STATE_MODS_LOCKED);
  const uint32_t grp = xkb_state_serialize_layout(xkb, XKB_STATE_LAYOUT_EFFECTIVE);
  if (dep != mods_depressed || lat != mods_latched || loc != mods_locked || grp != group) {
    mods_depressed = dep;
    mods_latched = lat;
    mods_locked = loc;
    group = grp;
    SendModifiers(keyboard_focus);
  }
  wl_display_flush_clients(display);
}

void CompositorImpl::ResetKeyState(const std::vector<uint32_t>& held) {
  // Rebuild the XKB state from the keys that are physically held.
  xkb_state_unref(xkb);
  xkb = xkb_state_new(keymap);
  pressed_keys.clear();
  for (uint32_t k : held) {
    if (std::find(pressed_keys.begin(), pressed_keys.end(), k) != pressed_keys.end()) continue;
    pressed_keys.push_back(k);
    xkb_state_update_key(xkb, k + 8, XKB_KEY_DOWN);
  }
  mods_depressed = xkb_state_serialize_mods(xkb, XKB_STATE_MODS_DEPRESSED);
  mods_latched = xkb_state_serialize_mods(xkb, XKB_STATE_MODS_LATCHED);
  mods_locked = xkb_state_serialize_mods(xkb, XKB_STATE_MODS_LOCKED);
  group = xkb_state_serialize_layout(xkb, XKB_STATE_LAYOUT_EFFECTIVE);
}

void CompositorImpl::SetFocus(bool focused, const std::vector<uint32_t>& keys) {
  ResetKeyState(focused && host_active ? keys : std::vector<uint32_t>());
  view_focused = focused;
  UpdateKeyboardFocus();
  wl_display_flush_clients(display);
}

void CompositorImpl::SetHostActive(bool active) {
  if (active == host_active) return;
  host_active = active;
  if (!active) {
    // Like any desktop compositor: a window that loses activation loses its
    // open menus, and keys released while we cannot see them must not stay
    // "held" for the client.
    DismissPopups(nullptr);
    ResetKeyState({});
  }
  UpdateKeyboardFocus();
  wl_display_flush_clients(display);
}

// ===========================================================================
// Passthrough switch / bookkeeping
// ===========================================================================

void CompositorImpl::ClearInputState() {
  const uint32_t now = NowMs();
  std::vector<uint32_t> held = pressed_buttons;
  for (uint32_t b : held) SendButton(b, false, now);
  pressed_buttons.clear();
  implicit_grab = nullptr;
  flutter_buttons = 0;
  swallowed_buttons = 0;
  pointer_inside = false;
  SetPointerFocus(nullptr, 0, 0);
  if (cursor_overridden && callbacks.cursor) {
    callbacks.cursor(nullptr);
    cursor_overridden = false;
  }
  if (!touch_points.empty()) TouchEvent(TouchPhase::kCancel, 0, 0, 0, now);
  SetKeyboardFocus(nullptr);
  pressed_keys.clear();
}

void CompositorImpl::SetInputEnabled(bool enabled) {
  if (enabled == input_enabled) return;
  if (!enabled) {
    ClearInputState();
    input_enabled = false;
    for (XdgSurface* xs : toplevels) SendToplevelConfigure(xs, false);
  } else {
    input_enabled = true;
    UpdateKeyboardFocus();
  }
  wl_display_flush_clients(display);
}

void CompositorImpl::OnSurfaceGone(Surface* s) {
  if (pointer_focus == s) {
    pointer_focus = nullptr;
    ScheduleRefocus();
  }
  if (implicit_grab == s) {
    implicit_grab = nullptr;
    pressed_buttons.clear();
  }
  if (keyboard_focus == s) {
    keyboard_focus = nullptr;
    ScheduleRefocus();
  }
  if (cursor_surface == s) cursor_surface = nullptr;
  touch_points.erase(std::remove_if(touch_points.begin(), touch_points.end(),
                                    [&](const TouchPoint& p) { return p.surface == s; }),
                     touch_points.end());
}

}  // namespace wnv
