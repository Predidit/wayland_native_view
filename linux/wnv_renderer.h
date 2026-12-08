// The Flutter texture of a WaylandNativeView: an FlTextureGL whose populate
// callback composites the latest published compositor frame on Flutter's
// raster thread.

#ifndef WAYLAND_NATIVE_VIEW_WNV_RENDERER_H_
#define WAYLAND_NATIVE_VIEW_WNV_RENDERER_H_

#include <flutter_linux/flutter_linux.h>

#include <memory>

namespace wnv {
class RenderBridge;
}

G_BEGIN_DECLS

G_DECLARE_FINAL_TYPE(WnvTexture, wnv_texture, WNV, TEXTURE, FlTextureGL)

G_END_DECLS

WnvTexture* wnv_texture_new(std::shared_ptr<wnv::RenderBridge> bridge);

#endif  // WAYLAND_NATIVE_VIEW_WNV_RENDERER_H_
