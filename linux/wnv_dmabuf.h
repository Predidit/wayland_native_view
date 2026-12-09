#ifndef WAYLAND_NATIVE_VIEW_WNV_DMABUF_H_
#define WAYLAND_NATIVE_VIEW_WNV_DMABUF_H_

#include <epoxy/egl.h>

#include <cstdint>

namespace wnv {

constexpr uint64_t kDrmFormatModInvalid = 0x00ffffffffffffffULL;

struct DmabufAttribs {
  int32_t width = 0, height = 0;
  uint32_t format = 0;
  uint32_t flags = 0;
  int n_planes = 0;
  int fd[4] = {-1, -1, -1, -1};
  uint32_t offset[4] = {0, 0, 0, 0};
  uint32_t stride[4] = {0, 0, 0, 0};
  uint64_t modifier = kDrmFormatModInvalid;
};

// Resolve extensions without libepoxy's requirement for a current EGL display.
struct EglProcs {
  using GetPlatformDisplay = EGLDisplay (*)(EGLenum, void*, const EGLint*);
  using QueryDisplayAttrib = EGLBoolean (*)(EGLDisplay, EGLint, EGLAttrib*);
  using QueryDeviceString = const char* (*)(EGLDeviceEXT, EGLint);
  using QueryDmabufFormats = EGLBoolean (*)(EGLDisplay, EGLint, EGLint*, EGLint*);
  using QueryDmabufModifiers = EGLBoolean (*)(EGLDisplay, EGLint, EGLint, EGLuint64KHR*,
                                             EGLBoolean*, EGLint*);
  using CreateImage = EGLImageKHR (*)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer,
                                     const EGLint*);
  using DestroyImage = EGLBoolean (*)(EGLDisplay, EGLImageKHR);
  using CreateSync = EGLSyncKHR (*)(EGLDisplay, EGLenum, const EGLint*);
  using DestroySync = EGLBoolean (*)(EGLDisplay, EGLSyncKHR);
  using WaitSync = EGLint (*)(EGLDisplay, EGLSyncKHR, EGLint);

  GetPlatformDisplay get_platform_display = nullptr;
  QueryDisplayAttrib query_display_attrib = nullptr;
  QueryDeviceString query_device_string = nullptr;
  QueryDmabufFormats query_dmabuf_formats = nullptr;
  QueryDmabufModifiers query_dmabuf_modifiers = nullptr;
  CreateImage create_image = nullptr;
  DestroyImage destroy_image = nullptr;
  CreateSync create_sync = nullptr;
  DestroySync destroy_sync = nullptr;
  WaitSync wait_sync = nullptr;
};

const EglProcs& GetEglProcs();
EGLImageKHR CreateDmabufImage(EGLDisplay display, const DmabufAttribs& attribs);

}  // namespace wnv

#endif  // WAYLAND_NATIVE_VIEW_WNV_DMABUF_H_
