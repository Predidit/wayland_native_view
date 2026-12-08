// xdg-shell (xdg_wm_base, xdg_positioner, xdg_surface, xdg_toplevel,
// xdg_popup) and the two server-side decoration protocols.

#include <algorithm>
#include <climits>
#include <cmath>

#include "wnv_internal.h"

namespace wnv {

namespace {

XdgSurface* XdgFromResource(wl_resource* r) {
  return static_cast<XdgSurface*>(wl_resource_get_user_data(r));
}

// ---------------------------------------------------------------------------
// Positioner math
// ---------------------------------------------------------------------------

bool HasLeft(uint32_t e) {
  return e == XDG_POSITIONER_GRAVITY_LEFT || e == XDG_POSITIONER_GRAVITY_TOP_LEFT ||
         e == XDG_POSITIONER_GRAVITY_BOTTOM_LEFT;
}
bool HasRight(uint32_t e) {
  return e == XDG_POSITIONER_GRAVITY_RIGHT || e == XDG_POSITIONER_GRAVITY_TOP_RIGHT ||
         e == XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT;
}
bool HasTop(uint32_t e) {
  return e == XDG_POSITIONER_GRAVITY_TOP || e == XDG_POSITIONER_GRAVITY_TOP_LEFT ||
         e == XDG_POSITIONER_GRAVITY_TOP_RIGHT;
}
bool HasBottom(uint32_t e) {
  return e == XDG_POSITIONER_GRAVITY_BOTTOM || e == XDG_POSITIONER_GRAVITY_BOTTOM_LEFT ||
         e == XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT;
}

// Anchor and gravity enums share values, so one flip helper serves both.
uint32_t FlipX(uint32_t e) {
  switch (e) {
    case XDG_POSITIONER_GRAVITY_LEFT: return XDG_POSITIONER_GRAVITY_RIGHT;
    case XDG_POSITIONER_GRAVITY_RIGHT: return XDG_POSITIONER_GRAVITY_LEFT;
    case XDG_POSITIONER_GRAVITY_TOP_LEFT: return XDG_POSITIONER_GRAVITY_TOP_RIGHT;
    case XDG_POSITIONER_GRAVITY_TOP_RIGHT: return XDG_POSITIONER_GRAVITY_TOP_LEFT;
    case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT: return XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT;
    case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT: return XDG_POSITIONER_GRAVITY_BOTTOM_LEFT;
    default: return e;
  }
}
uint32_t FlipY(uint32_t e) {
  switch (e) {
    case XDG_POSITIONER_GRAVITY_TOP: return XDG_POSITIONER_GRAVITY_BOTTOM;
    case XDG_POSITIONER_GRAVITY_BOTTOM: return XDG_POSITIONER_GRAVITY_TOP;
    case XDG_POSITIONER_GRAVITY_TOP_LEFT: return XDG_POSITIONER_GRAVITY_BOTTOM_LEFT;
    case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT: return XDG_POSITIONER_GRAVITY_TOP_LEFT;
    case XDG_POSITIONER_GRAVITY_TOP_RIGHT: return XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT;
    case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT: return XDG_POSITIONER_GRAVITY_TOP_RIGHT;
    default: return e;
  }
}

Box PlaceBox(const Positioner& p, uint32_t anchor, uint32_t gravity) {
  int32_t ax, ay;
  if (HasLeft(anchor)) {
    ax = p.anchor_x;
  } else if (HasRight(anchor)) {
    ax = p.anchor_x + p.anchor_w;
  } else {
    ax = p.anchor_x + p.anchor_w / 2;
  }
  if (HasTop(anchor)) {
    ay = p.anchor_y;
  } else if (HasBottom(anchor)) {
    ay = p.anchor_y + p.anchor_h;
  } else {
    ay = p.anchor_y + p.anchor_h / 2;
  }
  Box b;
  b.width = p.width;
  b.height = p.height;
  if (HasLeft(gravity)) {
    b.x = ax - p.width;
  } else if (HasRight(gravity)) {
    b.x = ax;
  } else {
    b.x = ax - p.width / 2;
  }
  if (HasTop(gravity)) {
    b.y = ay - p.height;
  } else if (HasBottom(gravity)) {
    b.y = ay;
  } else {
    b.y = ay - p.height / 2;
  }
  b.x += p.offset_x;
  b.y += p.offset_y;
  return b;
}

bool FitsX(const Box& b, const Box& bounds) {
  return b.x >= bounds.x && b.x + b.width <= bounds.x + bounds.width;
}
bool FitsY(const Box& b, const Box& bounds) {
  return b.y >= bounds.y && b.y + b.height <= bounds.y + bounds.height;
}

// ---------------------------------------------------------------------------
// xdg_positioner
// ---------------------------------------------------------------------------

Positioner* PositionerFromResource(wl_resource* r) {
  return static_cast<Positioner*>(wl_resource_get_user_data(r));
}

void PositionerDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

void PositionerSetSize(wl_client*, wl_resource* r, int32_t w, int32_t h) {
  if (w <= 0 || h <= 0) {
    wl_resource_post_error(r, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid size");
    return;
  }
  Positioner* p = PositionerFromResource(r);
  p->width = w;
  p->height = h;
}

void PositionerSetAnchorRect(wl_client*, wl_resource* r, int32_t x, int32_t y,
                             int32_t w, int32_t h) {
  if (w < 0 || h < 0) {
    wl_resource_post_error(r, XDG_POSITIONER_ERROR_INVALID_INPUT,
                           "invalid anchor rect");
    return;
  }
  Positioner* p = PositionerFromResource(r);
  p->anchor_x = x;
  p->anchor_y = y;
  p->anchor_w = w;
  p->anchor_h = h;
}

void PositionerSetAnchor(wl_client*, wl_resource* r, uint32_t anchor) {
  PositionerFromResource(r)->anchor = anchor;
}

void PositionerSetGravity(wl_client*, wl_resource* r, uint32_t gravity) {
  PositionerFromResource(r)->gravity = gravity;
}

void PositionerSetConstraintAdjustment(wl_client*, wl_resource* r, uint32_t adj) {
  PositionerFromResource(r)->constraint_adjustment = adj;
}

void PositionerSetOffset(wl_client*, wl_resource* r, int32_t x, int32_t y) {
  Positioner* p = PositionerFromResource(r);
  p->offset_x = x;
  p->offset_y = y;
}

void PositionerSetReactive(wl_client*, wl_resource* r) {
  PositionerFromResource(r)->reactive = true;
}

void PositionerSetParentSize(wl_client*, wl_resource*, int32_t, int32_t) {}
void PositionerSetParentConfigure(wl_client*, wl_resource*, uint32_t) {}

const struct xdg_positioner_interface kPositionerImpl = {
    PositionerDestroy,
    PositionerSetSize,
    PositionerSetAnchorRect,
    PositionerSetAnchor,
    PositionerSetGravity,
    PositionerSetConstraintAdjustment,
    PositionerSetOffset,
    PositionerSetReactive,
    PositionerSetParentSize,
    PositionerSetParentConfigure,
};

void PositionerResourceDestroyed(wl_resource* r) {
  delete PositionerFromResource(r);
}

// ---------------------------------------------------------------------------
// xdg_toplevel
// ---------------------------------------------------------------------------

void ToplevelDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

void ToplevelSetParent(wl_client*, wl_resource* r, wl_resource* parent_res) {
  XdgSurface* xs = XdgFromResource(r);
  if (xs == nullptr) return;
  XdgSurface* parent = parent_res ? XdgFromResource(parent_res) : nullptr;
  // Guard against cycles.
  for (XdgSurface* p = parent; p != nullptr; p = p->parent) {
    if (p == xs) {
      wl_resource_post_error(r, XDG_TOPLEVEL_ERROR_INVALID_PARENT,
                             "parent cycle");
      return;
    }
  }
  xs->parent = parent;
  // Becoming (or ceasing to be) a dialog changes size, placement and stacking.
  CompositorImpl* comp = xs->comp;
  comp->SendToplevelConfigure(xs, false);
  if (xs->mapped) comp->RaiseToplevel(xs);
  comp->UpdateSceneGeometry();
  comp->ScheduleRepaint();
}

void ToplevelSetTitle(wl_client*, wl_resource* r, const char* title) {
  XdgSurface* xs = XdgFromResource(r);
  if (xs == nullptr) return;
  xs->title = title ? title : "";
  if (xs->mapped) xs->comp->EmitToplevelEvent(CompositorEvent::Type::kToplevelTitle, xs);
}

void ToplevelSetAppId(wl_client*, wl_resource* r, const char* app_id) {
  XdgSurface* xs = XdgFromResource(r);
  if (xs == nullptr) return;
  xs->app_id = app_id ? app_id : "";
  if (xs->mapped) xs->comp->EmitToplevelEvent(CompositorEvent::Type::kToplevelAppId, xs);
}

void ToplevelShowWindowMenu(wl_client*, wl_resource*, wl_resource*, uint32_t,
                            int32_t, int32_t) {}
void ToplevelMove(wl_client*, wl_resource*, wl_resource*, uint32_t) {}
void ToplevelResize(wl_client*, wl_resource*, wl_resource*, uint32_t, uint32_t) {}
void ToplevelSetMaxSize(wl_client*, wl_resource*, int32_t, int32_t) {}
void ToplevelSetMinSize(wl_client*, wl_resource*, int32_t, int32_t) {}

// The embedding decides the window state; re-assert it whenever the client
// asks for something else.
void ToplevelReassert(wl_resource* r) {
  XdgSurface* xs = XdgFromResource(r);
  if (xs != nullptr && xs->initial_commit) xs->comp->SendToplevelConfigure(xs, true);
}
void ToplevelSetMaximized(wl_client*, wl_resource* r) { ToplevelReassert(r); }
void ToplevelUnsetMaximized(wl_client*, wl_resource* r) { ToplevelReassert(r); }
void ToplevelSetFullscreen(wl_client*, wl_resource* r, wl_resource*) {
  ToplevelReassert(r);
}
void ToplevelUnsetFullscreen(wl_client*, wl_resource* r) { ToplevelReassert(r); }
void ToplevelSetMinimized(wl_client*, wl_resource*) {}

const struct xdg_toplevel_interface kToplevelImpl = {
    ToplevelDestroy,        ToplevelSetParent,       ToplevelSetTitle,
    ToplevelSetAppId,       ToplevelShowWindowMenu,  ToplevelMove,
    ToplevelResize,         ToplevelSetMaxSize,      ToplevelSetMinSize,
    ToplevelSetMaximized,   ToplevelUnsetMaximized,  ToplevelSetFullscreen,
    ToplevelUnsetFullscreen, ToplevelSetMinimized,
};

void ToplevelResourceDestroyed(wl_resource* r) {
  XdgSurface* xs = XdgFromResource(r);
  if (xs == nullptr) return;
  xs->comp->DestroyXdgRole(xs);
}

// ---------------------------------------------------------------------------
// xdg_popup
// ---------------------------------------------------------------------------

void PopupDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

void PopupGrab(wl_client*, wl_resource* r, wl_resource*, uint32_t) {
  XdgSurface* xs = XdgFromResource(r);
  if (xs == nullptr) return;
  xs->grab = true;
  xs->comp->UpdateKeyboardFocus();
}

void PopupReposition(wl_client*, wl_resource* r, wl_resource* positioner,
                     uint32_t token) {
  XdgSurface* xs = XdgFromResource(r);
  if (xs == nullptr) return;
  xs->positioner = *PositionerFromResource(positioner);
  xdg_popup_send_repositioned(r, token);
  xs->comp->SendPopupConfigure(xs);
}

const struct xdg_popup_interface kPopupImpl = {
    PopupDestroy,
    PopupGrab,
    PopupReposition,
};

void PopupResourceDestroyed(wl_resource* r) {
  XdgSurface* xs = XdgFromResource(r);
  if (xs == nullptr) return;
  xs->comp->DestroyXdgRole(xs);
}

// ---------------------------------------------------------------------------
// xdg_surface
// ---------------------------------------------------------------------------

void XdgSurfaceDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

void XdgSurfaceGetToplevel(wl_client* client, wl_resource* r, uint32_t id) {
  XdgSurface* xs = XdgFromResource(r);
  if (xs == nullptr || xs->surface == nullptr) return;
  if (xs->role != XdgRole::kNone) {
    wl_resource_post_error(r, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED,
                           "xdg_surface already has a role object");
    return;
  }
  wl_resource* res = wl_resource_create(client, &xdg_toplevel_interface,
                                        wl_resource_get_version(r), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  xs->role = XdgRole::kToplevel;
  xs->role_resource = res;
  xs->comp->toplevels.push_back(xs);
  wl_resource_set_implementation(res, &kToplevelImpl, xs, ToplevelResourceDestroyed);
}

void XdgSurfaceGetPopup(wl_client* client, wl_resource* r, uint32_t id,
                        wl_resource* parent_res, wl_resource* positioner_res) {
  XdgSurface* xs = XdgFromResource(r);
  if (xs == nullptr || xs->surface == nullptr) return;
  if (xs->role != XdgRole::kNone) {
    wl_resource_post_error(r, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED,
                           "xdg_surface already has a role object");
    return;
  }
  Positioner* pos = PositionerFromResource(positioner_res);
  if (pos->width <= 0 || pos->height <= 0) {
    wl_resource_post_error(r, XDG_WM_BASE_ERROR_INVALID_POSITIONER,
                           "positioner has no size");
    return;
  }
  wl_resource* res = wl_resource_create(client, &xdg_popup_interface,
                                        wl_resource_get_version(r), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  xs->role = XdgRole::kPopup;
  xs->role_resource = res;
  xs->popup_parent = parent_res ? XdgFromResource(parent_res) : nullptr;
  xs->positioner = *pos;
  xs->comp->popups.push_back(xs);
  wl_resource_set_implementation(res, &kPopupImpl, xs, PopupResourceDestroyed);
}

void XdgSurfaceSetWindowGeometry(wl_client*, wl_resource* r, int32_t x,
                                 int32_t y, int32_t w, int32_t h) {
  XdgSurface* xs = XdgFromResource(r);
  if (xs == nullptr) return;
  if (w <= 0 || h <= 0) {
    wl_resource_post_error(r, XDG_SURFACE_ERROR_INVALID_SIZE,
                           "invalid window geometry size");
    return;
  }
  xs->has_pending_geometry = true;
  xs->pending_geometry = Box{x, y, w, h};
}

void XdgSurfaceAckConfigure(wl_client*, wl_resource* r, uint32_t serial) {
  XdgSurface* xs = XdgFromResource(r);
  if (xs == nullptr) return;
  xs->configured = true;
}

const struct xdg_surface_interface kXdgSurfaceImpl = {
    XdgSurfaceDestroy,           XdgSurfaceGetToplevel,  XdgSurfaceGetPopup,
    XdgSurfaceSetWindowGeometry, XdgSurfaceAckConfigure,
};

void XdgSurfaceResourceDestroyed(wl_resource* r) {
  XdgSurface* xs = XdgFromResource(r);
  if (xs == nullptr) return;
  CompositorImpl* comp = xs->comp;
  comp->DestroyXdgRole(xs);
  if (xs->surface != nullptr) {
    xs->surface->xdg = nullptr;
    xs->surface->role = SurfaceRole::kNone;
  }
  // Role objects that outlive us must not touch freed memory.
  if (xs->role_resource != nullptr) wl_resource_set_user_data(xs->role_resource, nullptr);
  if (xs->decoration != nullptr) wl_resource_set_user_data(xs->decoration, nullptr);
  for (XdgSurface* other : comp->toplevels) {
    if (other->parent == xs) other->parent = xs->parent;
  }
  for (XdgSurface* other : comp->popups) {
    if (other->popup_parent == xs) other->popup_parent = nullptr;
  }
  if (comp->active_toplevel == xs) comp->active_toplevel = nullptr;
  delete xs;
}

// ---------------------------------------------------------------------------
// xdg_wm_base
// ---------------------------------------------------------------------------

void WmBaseDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

void WmBaseCreatePositioner(wl_client* client, wl_resource* r, uint32_t id) {
  wl_resource* res = wl_resource_create(client, &xdg_positioner_interface,
                                        wl_resource_get_version(r), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(res, &kPositionerImpl, new Positioner(),
                                 PositionerResourceDestroyed);
}

void WmBaseGetXdgSurface(wl_client* client, wl_resource* r, uint32_t id,
                         wl_resource* surface_res) {
  auto* comp = static_cast<CompositorImpl*>(wl_resource_get_user_data(r));
  Surface* s = SurfaceFromResource(surface_res);
  if (s->role != SurfaceRole::kNone && s->role != SurfaceRole::kXdg) {
    wl_resource_post_error(r, XDG_WM_BASE_ERROR_ROLE, "surface already has a role");
    return;
  }
  if (s->xdg != nullptr) {
    wl_resource_post_error(r, XDG_WM_BASE_ERROR_ROLE,
                           "surface already has an xdg_surface");
    return;
  }
  wl_resource* res = wl_resource_create(client, &xdg_surface_interface,
                                        wl_resource_get_version(r), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  auto* xs = new XdgSurface();
  xs->comp = comp;
  xs->resource = res;
  xs->surface = s;
  xs->id = comp->next_object_id++;
  s->role = SurfaceRole::kXdg;
  s->xdg = xs;
  wl_resource_set_implementation(res, &kXdgSurfaceImpl, xs, XdgSurfaceResourceDestroyed);
}

void WmBasePong(wl_client*, wl_resource*, uint32_t) {}

const struct xdg_wm_base_interface kWmBaseImpl = {
    WmBaseDestroy,
    WmBaseCreatePositioner,
    WmBaseGetXdgSurface,
    WmBasePong,
};

void WmBaseBind(wl_client* client, void* data, uint32_t version, uint32_t id) {
  wl_resource* r = wl_resource_create(
      client, &xdg_wm_base_interface,
      static_cast<int>(std::min<uint32_t>(version, kXdgWmBaseVersion)), id);
  if (r == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(r, &kWmBaseImpl, data, nullptr);
}

// ---------------------------------------------------------------------------
// zxdg_decoration_manager_v1: always server side (= no decorations at all,
// the embedding provides the frame).
// ---------------------------------------------------------------------------

void DecorationDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

void DecorationSendMode(wl_resource* r) {
  zxdg_toplevel_decoration_v1_send_configure(
      r, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
  XdgSurface* xs = XdgFromResource(r);
  if (xs != nullptr && xs->initial_commit) xs->comp->SendToplevelConfigure(xs, true);
}

void DecorationSetMode(wl_client*, wl_resource* r, uint32_t) { DecorationSendMode(r); }
void DecorationUnsetMode(wl_client*, wl_resource* r) { DecorationSendMode(r); }

const struct zxdg_toplevel_decoration_v1_interface kDecorationImpl = {
    DecorationDestroy,
    DecorationSetMode,
    DecorationUnsetMode,
};

void DecorationResourceDestroyed(wl_resource* r) {
  XdgSurface* xs = XdgFromResource(r);
  if (xs != nullptr && xs->decoration == r) xs->decoration = nullptr;
}

void DecorationManagerDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

void DecorationManagerGetToplevelDecoration(wl_client* client, wl_resource* r,
                                            uint32_t id, wl_resource* toplevel) {
  XdgSurface* xs = XdgFromResource(toplevel);
  wl_resource* res = wl_resource_create(
      client, &zxdg_toplevel_decoration_v1_interface, wl_resource_get_version(r), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(res, &kDecorationImpl, xs, DecorationResourceDestroyed);
  if (xs != nullptr) {
    xs->decoration = res;
    xs->decoration_server_side = true;
  }
  zxdg_toplevel_decoration_v1_send_configure(
      res, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

const struct zxdg_decoration_manager_v1_interface kDecorationManagerImpl = {
    DecorationManagerDestroy,
    DecorationManagerGetToplevelDecoration,
};

void DecorationManagerBind(wl_client* client, void* data, uint32_t version,
                           uint32_t id) {
  wl_resource* r = wl_resource_create(client, &zxdg_decoration_manager_v1_interface,
                                      static_cast<int>(std::min<uint32_t>(version, 1)), id);
  if (r == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(r, &kDecorationManagerImpl, data, nullptr);
}

// ---------------------------------------------------------------------------
// org_kde_kwin_server_decoration_manager (what GTK 3 understands).
// ---------------------------------------------------------------------------

constexpr uint32_t kKdeModeServer = 2;

void KdeDecorationRelease(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

void KdeDecorationRequestMode(wl_client*, wl_resource* r, uint32_t) {
  org_kde_kwin_server_decoration_send_mode(r, kKdeModeServer);
}

const struct org_kde_kwin_server_decoration_interface kKdeDecorationImpl = {
    KdeDecorationRelease,
    KdeDecorationRequestMode,
};

void KdeManagerCreate(wl_client* client, wl_resource* r, uint32_t id, wl_resource*) {
  wl_resource* res = wl_resource_create(
      client, &org_kde_kwin_server_decoration_interface, wl_resource_get_version(r), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(res, &kKdeDecorationImpl, nullptr, nullptr);
  org_kde_kwin_server_decoration_send_mode(res, kKdeModeServer);
}

const struct org_kde_kwin_server_decoration_manager_interface kKdeManagerImpl = {
    KdeManagerCreate,
};

void KdeManagerBind(wl_client* client, void* data, uint32_t version, uint32_t id) {
  wl_resource* r = wl_resource_create(
      client, &org_kde_kwin_server_decoration_manager_interface,
      static_cast<int>(std::min<uint32_t>(version, 1)), id);
  if (r == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(r, &kKdeManagerImpl, data, nullptr);
  org_kde_kwin_server_decoration_manager_send_default_mode(r, kKdeModeServer);
}

}  // namespace

bool InitXdgShell(CompositorImpl* comp) {
  comp->xdg_wm_base_global = wl_global_create(comp->display, &xdg_wm_base_interface,
                                              kXdgWmBaseVersion, comp, WmBaseBind);
  return comp->xdg_wm_base_global != nullptr;
}

bool CompositorImpl::InitDecorations() {
  xdg_decoration_global = wl_global_create(
      display, &zxdg_decoration_manager_v1_interface, 1, this, DecorationManagerBind);
  kde_decoration_global = wl_global_create(
      display, &org_kde_kwin_server_decoration_manager_interface, 1, this, KdeManagerBind);
  return xdg_decoration_global != nullptr && kde_decoration_global != nullptr;
}

// ===========================================================================
// CompositorImpl: shell logic
// ===========================================================================

// Window policy (as in kiosk compositors such as cage): every toplevel without
// a parent is an application window and fills the view; toplevels with a
// parent are dialogs, shown at their own size above their parent.
void CompositorImpl::RaiseToplevel(XdgSurface* t) {
  auto descends_from_t = [t](const XdgSurface* x) {
    for (const XdgSurface* p = x->parent; p != nullptr; p = p->parent) {
      if (p == t) return true;
    }
    return false;
  };
  // New order: everything else, then t, then t's dialogs (relative order kept).
  std::vector<XdgSurface*> order, dialogs;
  for (XdgSurface* x : toplevels) {
    if (x == t) continue;
    (descends_from_t(x) ? dialogs : order).push_back(x);
  }
  order.push_back(t);
  order.insert(order.end(), dialogs.begin(), dialogs.end());
  if (order != toplevels) {
    toplevels.swap(order);
    ScheduleRepaint();
  }
}

XdgSurface* CompositorImpl::ToplevelOf(Surface* s) const {
  for (int guard = 0; s != nullptr && guard < 64; guard++) {
    if (s->subsurface != nullptr) {
      s = s->subsurface->parent;
      continue;
    }
    XdgSurface* xs = s->xdg;
    for (int g2 = 0; xs != nullptr && g2 < 64; g2++) {
      if (xs->role == XdgRole::kToplevel) return xs;
      xs = xs->popup_parent;
    }
    return nullptr;
  }
  return nullptr;
}

Box CompositorImpl::ParentGeometryGlobal(XdgSurface* parent) const {
  Box b;
  if (parent == nullptr || parent->surface == nullptr) return b;
  Box g = parent->EffectiveGeometry();
  b.x = static_cast<int32_t>(std::lround(parent->surface->global_x)) + g.x;
  b.y = static_cast<int32_t>(std::lround(parent->surface->global_y)) + g.y;
  b.width = g.width;
  b.height = g.height;
  return b;
}

void CompositorImpl::SendToplevelConfigure(XdgSurface* xs, bool force) {
  if (xs->role != XdgRole::kToplevel || xs->role_resource == nullptr) return;
  if (!xs->initial_commit) return;  // the initial configure comes on commit
  const int version = wl_resource_get_version(xs->role_resource);
  const bool app_window = (xs->parent == nullptr);
  int32_t w = 0, h = 0;
  std::vector<uint32_t> states;
  if (app_window) {
    w = static_cast<int32_t>(std::lround(view_w));
    h = static_cast<int32_t>(std::lround(view_h));
    switch (config.window_mode) {
      case WindowMode::kMaximized:
        states.push_back(XDG_TOPLEVEL_STATE_MAXIMIZED);
        if (version >= XDG_TOPLEVEL_STATE_TILED_LEFT_SINCE_VERSION) {
          states.push_back(XDG_TOPLEVEL_STATE_TILED_LEFT);
          states.push_back(XDG_TOPLEVEL_STATE_TILED_RIGHT);
          states.push_back(XDG_TOPLEVEL_STATE_TILED_TOP);
          states.push_back(XDG_TOPLEVEL_STATE_TILED_BOTTOM);
        }
        break;
      case WindowMode::kFullscreen:
        states.push_back(XDG_TOPLEVEL_STATE_FULLSCREEN);
        break;
      case WindowMode::kNormal:
        break;
    }
  }
  if (KeyboardActive() && keyboard_focus != nullptr && ToplevelOf(keyboard_focus) == xs) {
    states.push_back(XDG_TOPLEVEL_STATE_ACTIVATED);
  }
  if (!force && w == xs->sent_width && h == xs->sent_height && states == xs->sent_states) {
    return;
  }
  xs->sent_width = w;
  xs->sent_height = h;
  xs->sent_states = states;
  if (version >= XDG_TOPLEVEL_CONFIGURE_BOUNDS_SINCE_VERSION) {
    xdg_toplevel_send_configure_bounds(xs->role_resource,
                                       static_cast<int32_t>(std::lround(view_w)),
                                       static_cast<int32_t>(std::lround(view_h)));
  }
  wl_array array;
  wl_array_init(&array);
  for (uint32_t st : states) {
    auto* slot = static_cast<uint32_t*>(wl_array_add(&array, sizeof(uint32_t)));
    *slot = st;
  }
  xdg_toplevel_send_configure(xs->role_resource, w, h, &array);
  wl_array_release(&array);
  xs->configure_serial = wl_display_next_serial(display);
  xdg_surface_send_configure(xs->resource, xs->configure_serial);
}

void CompositorImpl::ComputePopupBox(XdgSurface* xs) {
  UpdateSceneGeometry();
  const Positioner& p = xs->positioner;
  Box pg = ParentGeometryGlobal(xs->popup_parent);
  // Output bounds relative to the parent's window geometry.
  Box bounds;
  bounds.x = -pg.x;
  bounds.y = -pg.y;
  bounds.width = view_w > 0 ? static_cast<int32_t>(std::lround(view_w)) : INT32_MAX / 4;
  bounds.height = view_h > 0 ? static_cast<int32_t>(std::lround(view_h)) : INT32_MAX / 4;

  Box b = PlaceBox(p, p.anchor, p.gravity);
  const uint32_t adj = p.constraint_adjustment;

  if (!FitsX(b, bounds)) {
    if (adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X) {
      Box f = PlaceBox(p, FlipX(p.anchor), FlipX(p.gravity));
      if (FitsX(f, bounds)) b.x = f.x;
    }
    if (!FitsX(b, bounds) && (adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X)) {
      if (b.x + b.width > bounds.x + bounds.width) b.x = bounds.x + bounds.width - b.width;
      if (b.x < bounds.x) b.x = bounds.x;
    }
    if (!FitsX(b, bounds) && (adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X)) {
      int32_t x0 = std::max(b.x, bounds.x);
      int32_t x1 = std::min(b.x + b.width, bounds.x + bounds.width);
      b.x = x0;
      b.width = std::max(1, x1 - x0);
    }
  }
  if (!FitsY(b, bounds)) {
    if (adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y) {
      Box f = PlaceBox(p, FlipY(p.anchor), FlipY(p.gravity));
      if (FitsY(f, bounds)) b.y = f.y;
    }
    if (!FitsY(b, bounds) && (adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y)) {
      if (b.y + b.height > bounds.y + bounds.height) b.y = bounds.y + bounds.height - b.height;
      if (b.y < bounds.y) b.y = bounds.y;
    }
    if (!FitsY(b, bounds) && (adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y)) {
      int32_t y0 = std::max(b.y, bounds.y);
      int32_t y1 = std::min(b.y + b.height, bounds.y + bounds.height);
      b.y = y0;
      b.height = std::max(1, y1 - y0);
    }
  }
  xs->popup_box = b;
}

void CompositorImpl::SendPopupConfigure(XdgSurface* xs) {
  if (xs->role != XdgRole::kPopup || xs->role_resource == nullptr) return;
  ComputePopupBox(xs);
  xdg_popup_send_configure(xs->role_resource, xs->popup_box.x, xs->popup_box.y,
                           xs->popup_box.width, xs->popup_box.height);
  xs->configure_serial = wl_display_next_serial(display);
  xdg_surface_send_configure(xs->resource, xs->configure_serial);
  ScheduleRepaint();
}

void CompositorImpl::XdgSurfaceCommit(XdgSurface* xs) {
  if (xs->has_pending_geometry) {
    Box old = xs->geometry;
    xs->geometry = xs->pending_geometry;
    xs->has_geometry = true;
    xs->has_pending_geometry = false;
    if (xs->mapped && xs->role == XdgRole::kToplevel &&
        (old.width != xs->geometry.width || old.height != xs->geometry.height)) {
      EmitToplevelEvent(CompositorEvent::Type::kToplevelSize, xs);
    }
  }
  if (xs->role == XdgRole::kNone) return;

  if (!xs->initial_commit) {
    xs->initial_commit = true;
    if (xs->role == XdgRole::kToplevel) {
      if (wl_resource_get_version(xs->role_resource) >=
          XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION) {
        wl_array caps;
        wl_array_init(&caps);
        xdg_toplevel_send_wm_capabilities(xs->role_resource, &caps);
        wl_array_release(&caps);
      }
      SendToplevelConfigure(xs, true);
    } else {
      SendPopupConfigure(xs);
    }
    if (!xs->surface->has_content) return;
  }

  if (xs->surface->has_content && !xs->mapped) {
    if (xs->role == XdgRole::kPopup && xs->popup_done) return;
    MapXdgSurface(xs);
  } else if (!xs->surface->has_content && xs->mapped) {
    UnmapXdgSurface(xs);
    // A null buffer resets the surface to its unconfigured state.
    xs->initial_commit = false;
    xs->configured = false;
    xs->sent_width = xs->sent_height = -1;
    xs->sent_states.clear();
  }
}

void CompositorImpl::MapXdgSurface(XdgSurface* xs) {
  xs->mapped = true;
  if (xs->role == XdgRole::kToplevel) {
    // A newly shown window comes to the front and gets focus, like on any
    // desktop.
    active_toplevel = xs;
    RaiseToplevel(xs);
    EmitToplevelEvent(CompositorEvent::Type::kToplevelMapped, xs);
  }
  UpdateSceneGeometry();
  if (xs->surface != nullptr) SendSurfaceEnter(xs->surface);
  UpdateKeyboardFocus();
  if (pointer_inside && pressed_buttons.empty()) UpdatePointerFocus(NowMs(), true);
  ScheduleRepaint();
}

void CompositorImpl::UnmapXdgSurface(XdgSurface* xs) {
  if (!xs->mapped) return;
  xs->mapped = false;
  // Child popups go away with their parent.
  for (XdgSurface* p : popups) {
    if (p->popup_parent == xs && !p->popup_done && p->role_resource != nullptr) {
      p->popup_done = true;
      p->mapped = false;
      xdg_popup_send_popup_done(p->role_resource);
    }
  }
  if (xs->role == XdgRole::kToplevel) {
    if (active_toplevel == xs) active_toplevel = nullptr;
    EmitToplevelEvent(CompositorEvent::Type::kToplevelUnmapped, xs);
    for (XdgSurface* t : toplevels) SendToplevelConfigure(t, false);
  }
  if (xs->surface != nullptr) OnSurfaceGone(xs->surface);
  ScheduleRefocus();
  ScheduleRepaint();
}

void CompositorImpl::DestroyXdgRole(XdgSurface* xs) {
  if (xs->role == XdgRole::kNone) return;
  UnmapXdgSurface(xs);
  if (xs->role == XdgRole::kToplevel) {
    toplevels.erase(std::remove(toplevels.begin(), toplevels.end(), xs), toplevels.end());
    // Dialogs of a destroyed window belong to its parent from now on.
    for (XdgSurface* t : toplevels) {
      if (t->parent == xs) t->parent = xs->parent;
    }
  } else if (xs->role == XdgRole::kPopup) {
    popups.erase(std::remove(popups.begin(), popups.end(), xs), popups.end());
  }
  for (XdgSurface* p : popups) {
    if (p->popup_parent == xs) {
      if (!p->popup_done && p->role_resource != nullptr) {
        p->popup_done = true;
        p->mapped = false;
        xdg_popup_send_popup_done(p->role_resource);
      }
      p->popup_parent = nullptr;
    }
  }
  if (active_toplevel == xs) active_toplevel = nullptr;
  if (xs->role_resource != nullptr) {
    wl_resource_set_user_data(xs->role_resource, nullptr);
    xs->role_resource = nullptr;
  }
  if (xs->decoration != nullptr) {
    wl_resource_set_user_data(xs->decoration, nullptr);
    xs->decoration = nullptr;
  }
  xs->role = XdgRole::kNone;
  xs->initial_commit = false;
  xs->configured = false;
  ScheduleRefocus();
  ScheduleRepaint();
}

void CompositorImpl::DismissPopups(XdgSurface*) {
  // Close every grabbing popup (and the children of closed popups), topmost
  // first, as xdg-shell requires.
  bool changed = false;
  for (auto it = popups.rbegin(); it != popups.rend(); ++it) {
    XdgSurface* p = *it;
    if (p->popup_done || p->role_resource == nullptr) continue;
    bool dismiss = p->grab;
    for (XdgSurface* a = p->popup_parent; !dismiss && a != nullptr; a = a->popup_parent) {
      if (a->role == XdgRole::kPopup && (a->grab || a->popup_done)) dismiss = true;
    }
    if (!dismiss) continue;
    p->popup_done = true;
    p->mapped = false;
    if (p->surface != nullptr) OnSurfaceGone(p->surface);
    xdg_popup_send_popup_done(p->role_resource);
    changed = true;
  }
  if (changed) {
    UpdateKeyboardFocus();
    ScheduleRepaint();
  }
}

void CompositorImpl::EmitToplevelEvent(CompositorEvent::Type type, XdgSurface* xs) {
  if (destroying || !callbacks.event) return;
  CompositorEvent ev;
  ev.type = type;
  ev.toplevel_id = static_cast<int64_t>(xs->id);
  ev.title = xs->title;
  ev.app_id = xs->app_id;
  Box g = xs->EffectiveGeometry();
  ev.width = g.width;
  ev.height = g.height;
  if (xs->surface != nullptr) {
    pid_t pid = 0;
    uid_t uid;
    gid_t gid;
    wl_client_get_credentials(xs->surface->client, &pid, &uid, &gid);
    ev.pid = pid;
  }
  callbacks.event(ev);
}

}  // namespace wnv
