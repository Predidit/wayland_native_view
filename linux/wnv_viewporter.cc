// wp_viewporter: per-surface crop (source rectangle) and scale (destination
// size). Video players such as mpv require it, and toolkits use it for
// fractional scaling.

#include <algorithm>
#include <cmath>

#include "wnv_internal.h"

namespace wnv {

namespace {

void UnsetSource(SurfaceState* st) {
  st->has_viewport_source = true;
  st->source_x = st->source_y = 0;
  st->source_w = st->source_h = -1;
}

void UnsetDestination(SurfaceState* st) {
  st->has_viewport_destination = true;
  st->destination_w = st->destination_h = -1;
}

// The viewport's surface, or nullptr after posting no_surface.
Surface* ViewportSurface(wl_resource* r) {
  auto* vp = static_cast<Viewport*>(wl_resource_get_user_data(r));
  if (vp->surface == nullptr) {
    wl_resource_post_error(r, WP_VIEWPORT_ERROR_NO_SURFACE, "the wl_surface was destroyed");
    return nullptr;
  }
  return vp->surface;
}

void ViewportDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

void ViewportSetSource(wl_client*, wl_resource* r, wl_fixed_t x, wl_fixed_t y, wl_fixed_t width,
                       wl_fixed_t height) {
  Surface* s = ViewportSurface(r);
  if (s == nullptr) return;
  const wl_fixed_t unset = wl_fixed_from_int(-1);
  if (x == unset && y == unset && width == unset && height == unset) {
    UnsetSource(&s->pending);
    return;
  }
  if (x < 0 || y < 0 || width <= 0 || height <= 0) {
    wl_resource_post_error(r, WP_VIEWPORT_ERROR_BAD_VALUE, "invalid source rectangle");
    return;
  }
  SurfaceState* st = &s->pending;
  st->has_viewport_source = true;
  st->source_x = wl_fixed_to_double(x);
  st->source_y = wl_fixed_to_double(y);
  st->source_w = wl_fixed_to_double(width);
  st->source_h = wl_fixed_to_double(height);
}

void ViewportSetDestination(wl_client*, wl_resource* r, int32_t width, int32_t height) {
  Surface* s = ViewportSurface(r);
  if (s == nullptr) return;
  if (width == -1 && height == -1) {
    UnsetDestination(&s->pending);
    return;
  }
  if (width <= 0 || height <= 0) {
    wl_resource_post_error(r, WP_VIEWPORT_ERROR_BAD_VALUE, "invalid destination size");
    return;
  }
  SurfaceState* st = &s->pending;
  st->has_viewport_destination = true;
  st->destination_w = width;
  st->destination_h = height;
}

const struct wp_viewport_interface kViewportImpl = {
    ViewportDestroy,
    ViewportSetSource,
    ViewportSetDestination,
};

void ViewportResourceDestroyed(wl_resource* r) {
  auto* vp = static_cast<Viewport*>(wl_resource_get_user_data(r));
  if (Surface* s = vp->surface) {
    // Crop and scale are removed on the surface's next commit.
    s->viewport = nullptr;
    UnsetSource(&s->pending);
    UnsetDestination(&s->pending);
  }
  delete vp;
}

void ViewporterDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

void ViewporterGetViewport(wl_client* client, wl_resource* r, uint32_t id,
                           wl_resource* surface_resource) {
  Surface* s = SurfaceFromResource(surface_resource);
  if (s->viewport != nullptr) {
    wl_resource_post_error(r, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS,
                           "the surface already has a viewport");
    return;
  }
  wl_resource* res =
      wl_resource_create(client, &wp_viewport_interface, wl_resource_get_version(r), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  auto* vp = new Viewport();
  vp->resource = res;
  vp->surface = s;
  s->viewport = vp;
  wl_resource_set_implementation(res, &kViewportImpl, vp, ViewportResourceDestroyed);
}

const struct wp_viewporter_interface kViewporterImpl = {
    ViewporterDestroy,
    ViewporterGetViewport,
};

void ViewporterBind(wl_client* client, void* data, uint32_t version, uint32_t id) {
  wl_resource* r = wl_resource_create(
      client, &wp_viewporter_interface,
      static_cast<int>(std::min<uint32_t>(version, kViewporterVersion)), id);
  if (r == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(r, &kViewporterImpl, data, nullptr);
}

}  // namespace

bool CompositorImpl::InitViewporter() {
  viewporter_global =
      wl_global_create(display, &wp_viewporter_interface, kViewporterVersion, this, ViewporterBind);
  return viewporter_global != nullptr;
}

bool ValidateViewport(Surface* s) {
  if (s->viewport == nullptr || !s->has_content) return true;
  if (s->source_w > 0 && s->destination_w <= 0 &&
      (s->source_w != std::floor(s->source_w) || s->source_h != std::floor(s->source_h))) {
    wl_resource_post_error(s->viewport->resource, WP_VIEWPORT_ERROR_BAD_SIZE,
                           "source size %.2fx%.2f is not integer and no destination is set",
                           s->source_w, s->source_h);
    return false;
  }
  if (s->source_w > 0) {
    const double sc = std::max(1, s->scale);
    if ((s->source_x + s->source_w) * sc > s->buffer_width ||
        (s->source_y + s->source_h) * sc > s->buffer_height) {
      wl_resource_post_error(s->viewport->resource, WP_VIEWPORT_ERROR_OUT_OF_BUFFER,
                             "source rectangle extends outside of the %dx%d buffer",
                             s->buffer_width, s->buffer_height);
      return false;
    }
  }
  return true;
}

}  // namespace wnv
