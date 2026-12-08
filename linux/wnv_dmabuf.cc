// zwp_linux_dmabuf_v1 (version 4, with feedback). Lets GPU clients (Mesa EGL,
// WebKit's GL compositing, GTK GL areas...) hand us dmabufs that are imported
// as EGLImages on Flutter's raster thread without any copy.

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>

#include <gtk/gtk.h>
#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/gdkwayland.h>
#endif

#include "wnv_internal.h"

#ifdef GDK_WINDOWING_X11
// Included last: Xlib defines macros (None, Bool, ...) that clash with C++.
#include <gdk/gdkx.h>
#endif

#ifndef EGL_DRM_RENDER_NODE_FILE_EXT
#define EGL_DRM_RENDER_NODE_FILE_EXT 0x3377
#endif
#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif

namespace wnv {

// ===========================================================================
// EGL helpers
// ===========================================================================

// libepoxy validates EGL *extension* entry points against the current
// display. The GTK main thread has none, so these are resolved directly.
const EglProcs& GetEglProcs() {
  static const EglProcs procs = [] {
    EglProcs p;
    p.get_platform_display = reinterpret_cast<EglProcs::GetPlatformDisplay>(
        eglGetProcAddress("eglGetPlatformDisplayEXT"));
    p.query_display_attrib = reinterpret_cast<EglProcs::QueryDisplayAttrib>(
        eglGetProcAddress("eglQueryDisplayAttribEXT"));
    p.query_device_string = reinterpret_cast<EglProcs::QueryDeviceString>(
        eglGetProcAddress("eglQueryDeviceStringEXT"));
    p.query_dmabuf_formats = reinterpret_cast<EglProcs::QueryDmabufFormats>(
        eglGetProcAddress("eglQueryDmaBufFormatsEXT"));
    p.query_dmabuf_modifiers = reinterpret_cast<EglProcs::QueryDmabufModifiers>(
        eglGetProcAddress("eglQueryDmaBufModifiersEXT"));
    p.create_image = reinterpret_cast<EglProcs::CreateImage>(
        eglGetProcAddress("eglCreateImageKHR"));
    p.destroy_image = reinterpret_cast<EglProcs::DestroyImage>(
        eglGetProcAddress("eglDestroyImageKHR"));
    p.create_sync = reinterpret_cast<EglProcs::CreateSync>(
        eglGetProcAddress("eglCreateSyncKHR"));
    p.destroy_sync = reinterpret_cast<EglProcs::DestroySync>(
        eglGetProcAddress("eglDestroySyncKHR"));
    p.wait_sync = reinterpret_cast<EglProcs::WaitSync>(
        eglGetProcAddress("eglWaitSyncKHR"));
    p.client_wait_sync = reinterpret_cast<EglProcs::ClientWaitSync>(
        eglGetProcAddress("eglClientWaitSyncKHR"));
    return p;
  }();
  return procs;
}

EGLImageKHR CreateDmabufImage(EGLDisplay display, const DmabufAttribs& a) {
  if (display == EGL_NO_DISPLAY || a.n_planes <= 0) return EGL_NO_IMAGE_KHR;
  static const EGLint kFd[4] = {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
                                EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT};
  static const EGLint kOffset[4] = {
      EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
      EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT};
  static const EGLint kPitch[4] = {EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
                                   EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT};
  static const EGLint kModLo[4] = {
      EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
      EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT};
  static const EGLint kModHi[4] = {
      EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
      EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT};

  const bool with_modifier = a.modifier != kDrmFormatModInvalid;
  EGLint attribs[64];
  int i = 0;
  attribs[i++] = EGL_WIDTH;
  attribs[i++] = a.width;
  attribs[i++] = EGL_HEIGHT;
  attribs[i++] = a.height;
  attribs[i++] = EGL_LINUX_DRM_FOURCC_EXT;
  attribs[i++] = static_cast<EGLint>(a.format);
  for (int p = 0; p < a.n_planes && p < 4; p++) {
    attribs[i++] = kFd[p];
    attribs[i++] = a.fd[p];
    attribs[i++] = kOffset[p];
    attribs[i++] = static_cast<EGLint>(a.offset[p]);
    attribs[i++] = kPitch[p];
    attribs[i++] = static_cast<EGLint>(a.stride[p]);
    if (with_modifier) {
      attribs[i++] = kModLo[p];
      attribs[i++] = static_cast<EGLint>(a.modifier & 0xffffffffu);
      attribs[i++] = kModHi[p];
      attribs[i++] = static_cast<EGLint>(a.modifier >> 32);
    }
  }
  attribs[i++] = EGL_IMAGE_PRESERVED_KHR;
  attribs[i++] = EGL_TRUE;
  attribs[i++] = EGL_NONE;
  const EglProcs& egl = GetEglProcs();
  if (egl.create_image == nullptr) return EGL_NO_IMAGE_KHR;
  return egl.create_image(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attribs);
}

namespace {

bool HasExtension(const char* list, const char* ext) {
  if (list == nullptr) return false;
  const size_t len = strlen(ext);
  for (const char* p = list; (p = strstr(p, ext)) != nullptr; p += len) {
    if ((p == list || p[-1] == ' ') && (p[len] == ' ' || p[len] == '\0')) return true;
  }
  return false;
}

EGLDisplay OpenQueryDisplay() {
  const EglProcs& egl = GetEglProcs();
  if (egl.get_platform_display == nullptr) return EGL_NO_DISPLAY;
  GdkDisplay* gdk_display = gdk_display_get_default();
  EGLDisplay dpy = EGL_NO_DISPLAY;
#ifdef GDK_WINDOWING_WAYLAND
  if (gdk_display != nullptr && GDK_IS_WAYLAND_DISPLAY(gdk_display)) {
    dpy = egl.get_platform_display(EGL_PLATFORM_WAYLAND_EXT,
                                   gdk_wayland_display_get_wl_display(gdk_display),
                                   nullptr);
  }
#endif
#ifdef GDK_WINDOWING_X11
  if (dpy == EGL_NO_DISPLAY && gdk_display != nullptr && GDK_IS_X11_DISPLAY(gdk_display)) {
    dpy = egl.get_platform_display(EGL_PLATFORM_X11_EXT,
                                   gdk_x11_display_get_xdisplay(gdk_display), nullptr);
  }
#endif
  if (dpy == EGL_NO_DISPLAY) {
    dpy = egl.get_platform_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY,
                                   nullptr);
  }
  if (dpy == EGL_NO_DISPLAY) return EGL_NO_DISPLAY;
  EGLint major, minor;
  if (!eglInitialize(dpy, &major, &minor)) return EGL_NO_DISPLAY;
  return dpy;
}

bool QueryMainDevice(EGLDisplay dpy, dev_t* out) {
  const EglProcs& egl = GetEglProcs();
  if (egl.query_display_attrib == nullptr || egl.query_device_string == nullptr) {
    return false;
  }
  const char* client_exts = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
  if (!HasExtension(client_exts, "EGL_EXT_device_query") &&
      !HasExtension(client_exts, "EGL_EXT_device_base")) {
    return false;
  }
  EGLAttrib device_attrib = 0;
  if (!egl.query_display_attrib(dpy, EGL_DEVICE_EXT, &device_attrib) || device_attrib == 0) {
    return false;
  }
  auto device = reinterpret_cast<EGLDeviceEXT>(device_attrib);
  const char* device_exts = egl.query_device_string(device, EGL_EXTENSIONS);
  const char* path = nullptr;
  if (HasExtension(device_exts, "EGL_EXT_device_drm_render_node")) {
    path = egl.query_device_string(device, EGL_DRM_RENDER_NODE_FILE_EXT);
  }
  if (path == nullptr && HasExtension(device_exts, "EGL_EXT_device_drm")) {
    path = egl.query_device_string(device, EGL_DRM_DEVICE_FILE_EXT);
  }
  if (path == nullptr) return false;
  struct stat st;
  if (stat(path, &st) != 0) return false;
  *out = st.st_rdev;
  return true;
}

DmabufSupport* QuerySupport() {
  auto* support = new DmabufSupport();
  if (g_getenv("WNV_DISABLE_DMABUF") != nullptr) return support;
  EGLDisplay dpy = OpenQueryDisplay();
  if (dpy == EGL_NO_DISPLAY) {
    WNV_LOG("no EGL display, linux-dmabuf disabled (wl_shm only)");
    return support;
  }
  const char* exts = eglQueryString(dpy, EGL_EXTENSIONS);
  if (!HasExtension(exts, "EGL_EXT_image_dma_buf_import") ||
      !HasExtension(exts, "EGL_KHR_image_base")) {
    WNV_LOG("EGL lacks dma-buf import, linux-dmabuf disabled");
    return support;
  }
  if (!QueryMainDevice(dpy, &support->main_device)) {
    WNV_LOG("could not determine the DRM device, linux-dmabuf disabled");
    return support;
  }
  const EglProcs& egl = GetEglProcs();
  const bool has_modifiers = HasExtension(exts, "EGL_EXT_image_dma_buf_import_modifiers") &&
                             egl.query_dmabuf_formats != nullptr &&
                             egl.query_dmabuf_modifiers != nullptr;
  if (egl.create_image == nullptr || egl.destroy_image == nullptr) {
    WNV_LOG("eglCreateImageKHR unavailable, linux-dmabuf disabled");
    return support;
  }
  std::vector<EGLint> formats;
  if (has_modifiers) {
    EGLint n = 0;
    egl.query_dmabuf_formats(dpy, 0, nullptr, &n);
    formats.resize(static_cast<size_t>(std::max(0, n)));
    if (n > 0) egl.query_dmabuf_formats(dpy, n, formats.data(), &n);
    formats.resize(static_cast<size_t>(std::max(0, n)));
  } else {
    // Without the query extension assume the classic RGB formats.
    formats = {0x34325241 /* AR24 */, 0x34325258 /* XR24 */, 0x34324241 /* AB24 */,
               0x34324258 /* XB24 */};
  }
  for (EGLint f : formats) {
    const uint32_t format = static_cast<uint32_t>(f);
    bool any = false;
    if (has_modifiers) {
      EGLint n = 0;
      egl.query_dmabuf_modifiers(dpy, f, 0, nullptr, nullptr, &n);
      std::vector<EGLuint64KHR> mods(static_cast<size_t>(std::max(0, n)));
      std::vector<EGLBoolean> external(static_cast<size_t>(std::max(0, n)));
      if (n > 0) egl.query_dmabuf_modifiers(dpy, f, n, mods.data(), external.data(), &n);
      for (EGLint i = 0; i < n; i++) {
        // We sample with GL_TEXTURE_2D, external-only layouts are useless.
        if (external[static_cast<size_t>(i)]) continue;
        support->formats.push_back({format, 0, mods[static_cast<size_t>(i)]});
        any = true;
      }
      if (n > 0 && !any) continue;  // only external-only modifiers
    }
    // Implicit modifier.
    support->formats.push_back({format, 0, kDrmFormatModInvalid});
    if (support->formats.size() >= 65535) break;
  }
  if (support->formats.empty()) return support;
  support->table_size = support->formats.size() * sizeof(DmabufFormat);
  support->table_fd = CreateSealedMemfd("wnv-dmabuf-formats", support->formats.data(),
                                        support->table_size);
  if (support->table_fd < 0) return support;
  support->display = dpy;
  support->available = true;
  WNV_LOG("linux-dmabuf enabled: device %u:%u, %zu format/modifier pairs",
          major(support->main_device), minor(support->main_device),
          support->formats.size());
  return support;
}

// ===========================================================================
// wl_buffer backed by a dmabuf
// ===========================================================================

void BufferDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

const struct wl_buffer_interface kDmabufBufferImpl = {BufferDestroy};

void DmabufBufferResourceDestroyed(wl_resource* r) {
  auto* db = static_cast<DmabufBuffer*>(wl_resource_get_user_data(r));
  CompositorImpl* comp = db->comp;
  if (db->release_pending) {
    comp->pending_releases.erase(
        std::remove(comp->pending_releases.begin(), comp->pending_releases.end(), db),
        comp->pending_releases.end());
  }
  // Surfaces keep showing the content (they hold their own reference).
  for (Surface* s : comp->surfaces) {
    if (s->dmabuf_buffer == db) s->dmabuf_buffer = nullptr;
  }
  delete db;
}

// ===========================================================================
// zwp_linux_buffer_params_v1
// ===========================================================================

struct Params {
  CompositorImpl* comp = nullptr;
  DmabufAttribs attribs;
  bool used = false;
  bool has_modifier = false;

  ~Params() {
    for (int& fd : attribs.fd) {
      if (fd >= 0) close(fd);
      fd = -1;
    }
  }
};

Params* ParamsFromResource(wl_resource* r) {
  return static_cast<Params*>(wl_resource_get_user_data(r));
}

void ParamsDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

void ParamsAdd(wl_client*, wl_resource* r, int32_t fd, uint32_t plane_idx,
               uint32_t offset, uint32_t stride, uint32_t mod_hi, uint32_t mod_lo) {
  Params* p = ParamsFromResource(r);
  if (p->used) {
    close(fd);
    wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                           "params already used");
    return;
  }
  if (plane_idx >= 4) {
    close(fd);
    wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX,
                           "plane index %u out of bounds", plane_idx);
    return;
  }
  if (p->attribs.fd[plane_idx] >= 0) {
    close(fd);
    wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET,
                           "plane %u already set", plane_idx);
    return;
  }
  const uint64_t modifier = (static_cast<uint64_t>(mod_hi) << 32) | mod_lo;
  if (p->has_modifier && p->attribs.modifier != modifier) {
    close(fd);
    wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                           "planes have different modifiers");
    return;
  }
  p->has_modifier = true;
  p->attribs.modifier = modifier;
  p->attribs.fd[plane_idx] = fd;
  p->attribs.offset[plane_idx] = offset;
  p->attribs.stride[plane_idx] = stride;
  p->attribs.n_planes = std::max<int>(p->attribs.n_planes, static_cast<int>(plane_idx) + 1);
}

// Returns an error message, or nullptr when the attributes look sane.
const char* ValidateParams(Params* p, int32_t width, int32_t height) {
  if (p->attribs.n_planes == 0) return "no planes";
  for (int i = 0; i < p->attribs.n_planes; i++) {
    if (p->attribs.fd[i] < 0) return "missing plane";
  }
  if (width <= 0 || height <= 0) return "invalid size";
  return nullptr;
}

wl_resource* CreateBufferResource(wl_client* client, Params* p, uint32_t id) {
  wl_resource* res = wl_resource_create(client, &wl_buffer_interface, 1, id);
  if (res == nullptr) return nullptr;
  auto* db = new DmabufBuffer();
  db->comp = p->comp;
  db->resource = res;
  db->content = std::make_shared<DmabufContent>(p->comp->bridge->graveyard);
  db->content->attribs = p->attribs;
  // The content owns the fds now.
  for (int& fd : p->attribs.fd) fd = -1;
  wl_resource_set_implementation(res, &kDmabufBufferImpl, db,
                                 DmabufBufferResourceDestroyed);
  return res;
}

bool TestImport(const DmabufAttribs& a) {
  const DmabufSupport& support = GetDmabufSupport();
  EGLImageKHR image = CreateDmabufImage(support.display, a);
  if (image == EGL_NO_IMAGE_KHR) return false;
  GetEglProcs().destroy_image(support.display, image);
  return true;
}

void ParamsCreateCommon(wl_client* client, wl_resource* r, uint32_t buffer_id,
                        int32_t width, int32_t height, uint32_t format,
                        uint32_t flags) {
  Params* p = ParamsFromResource(r);
  if (p->used) {
    wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                           "params already used");
    return;
  }
  p->used = true;
  p->attribs.width = width;
  p->attribs.height = height;
  p->attribs.format = format;
  p->attribs.flags = flags;
  if (!p->has_modifier) p->attribs.modifier = kDrmFormatModInvalid;

  const char* problem = ValidateParams(p, width, height);
  if (problem == nullptr && !TestImport(p->attribs)) problem = "EGL import failed";
  if (problem != nullptr) {
    if (buffer_id == 0) {
      zwp_linux_buffer_params_v1_send_failed(r);
    } else {
      wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                             "invalid dmabuf: %s", problem);
    }
    return;
  }
  wl_resource* buffer = CreateBufferResource(client, p, buffer_id);
  if (buffer == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  if (buffer_id == 0) zwp_linux_buffer_params_v1_send_created(r, buffer);
}

void ParamsCreate(wl_client* client, wl_resource* r, int32_t width, int32_t height,
                  uint32_t format, uint32_t flags) {
  ParamsCreateCommon(client, r, 0, width, height, format, flags);
}

void ParamsCreateImmed(wl_client* client, wl_resource* r, uint32_t buffer_id,
                       int32_t width, int32_t height, uint32_t format, uint32_t flags) {
  ParamsCreateCommon(client, r, buffer_id, width, height, format, flags);
}

const struct zwp_linux_buffer_params_v1_interface kParamsImpl = {
    ParamsDestroy,
    ParamsAdd,
    ParamsCreate,
    ParamsCreateImmed,
};

void ParamsResourceDestroyed(wl_resource* r) { delete ParamsFromResource(r); }

// ===========================================================================
// zwp_linux_dmabuf_feedback_v1
// ===========================================================================

void FeedbackDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

const struct zwp_linux_dmabuf_feedback_v1_interface kFeedbackImpl = {FeedbackDestroy};

void SendFeedback(wl_resource* feedback) {
  const DmabufSupport& support = GetDmabufSupport();
  zwp_linux_dmabuf_feedback_v1_send_format_table(feedback, support.table_fd,
                                                 static_cast<uint32_t>(support.table_size));
  wl_array dev;
  wl_array_init(&dev);
  *static_cast<dev_t*>(wl_array_add(&dev, sizeof(dev_t))) = support.main_device;
  zwp_linux_dmabuf_feedback_v1_send_main_device(feedback, &dev);
  zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(feedback, &dev);
  wl_array_release(&dev);
  wl_array indices;
  wl_array_init(&indices);
  for (size_t i = 0; i < support.formats.size(); i++) {
    *static_cast<uint16_t*>(wl_array_add(&indices, sizeof(uint16_t))) =
        static_cast<uint16_t>(i);
  }
  zwp_linux_dmabuf_feedback_v1_send_tranche_formats(feedback, &indices);
  wl_array_release(&indices);
  zwp_linux_dmabuf_feedback_v1_send_tranche_flags(feedback, 0);
  zwp_linux_dmabuf_feedback_v1_send_tranche_done(feedback);
  zwp_linux_dmabuf_feedback_v1_send_done(feedback);
}

void CreateFeedback(wl_client* client, wl_resource* r, uint32_t id) {
  wl_resource* res = wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface,
                                        wl_resource_get_version(r), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(res, &kFeedbackImpl, nullptr, nullptr);
  SendFeedback(res);
}

// ===========================================================================
// zwp_linux_dmabuf_v1
// ===========================================================================

void DmabufDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

void DmabufCreateParams(wl_client* client, wl_resource* r, uint32_t id) {
  auto* comp = static_cast<CompositorImpl*>(wl_resource_get_user_data(r));
  wl_resource* res = wl_resource_create(client, &zwp_linux_buffer_params_v1_interface,
                                        wl_resource_get_version(r), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  auto* p = new Params();
  p->comp = comp;
  wl_resource_set_implementation(res, &kParamsImpl, p, ParamsResourceDestroyed);
}

void DmabufGetDefaultFeedback(wl_client* client, wl_resource* r, uint32_t id) {
  CreateFeedback(client, r, id);
}

void DmabufGetSurfaceFeedback(wl_client* client, wl_resource* r, uint32_t id,
                              wl_resource*) {
  CreateFeedback(client, r, id);
}

const struct zwp_linux_dmabuf_v1_interface kDmabufImpl = {
    DmabufDestroy,
    DmabufCreateParams,
    DmabufGetDefaultFeedback,
    DmabufGetSurfaceFeedback,
};

void DmabufBind(wl_client* client, void* data, uint32_t version, uint32_t id) {
  wl_resource* r = wl_resource_create(
      client, &zwp_linux_dmabuf_v1_interface,
      static_cast<int>(std::min<uint32_t>(version, kDmabufVersion)), id);
  if (r == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(r, &kDmabufImpl, data, nullptr);
  const int v = wl_resource_get_version(r);
  if (v >= ZWP_LINUX_DMABUF_V1_GET_DEFAULT_FEEDBACK_SINCE_VERSION) return;
  // Older clients learn formats from events.
  const DmabufSupport& support = GetDmabufSupport();
  std::vector<uint32_t> sent;
  for (const DmabufFormat& f : support.formats) {
    if (std::find(sent.begin(), sent.end(), f.format) == sent.end()) {
      sent.push_back(f.format);
      zwp_linux_dmabuf_v1_send_format(r, f.format);
    }
    if (v >= ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION) {
      zwp_linux_dmabuf_v1_send_modifier(r, f.format,
                                        static_cast<uint32_t>(f.modifier >> 32),
                                        static_cast<uint32_t>(f.modifier & 0xffffffffu));
    }
  }
}

}  // namespace

const DmabufSupport& GetDmabufSupport() {
  static DmabufSupport* support = QuerySupport();
  return *support;
}

DmabufBuffer* DmabufBufferFromResource(wl_resource* r) {
  if (r == nullptr ||
      !wl_resource_instance_of(r, &wl_buffer_interface, &kDmabufBufferImpl)) {
    return nullptr;
  }
  return static_cast<DmabufBuffer*>(wl_resource_get_user_data(r));
}

bool CompositorImpl::InitDmabuf() {
  if (!GetDmabufSupport().available) return false;
  dmabuf_global = wl_global_create(display, &zwp_linux_dmabuf_v1_interface,
                                   kDmabufVersion, this, DmabufBind);
  return dmabuf_global != nullptr;
}

}  // namespace wnv
