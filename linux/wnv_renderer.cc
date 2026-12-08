// Raster-thread side: composites the client surfaces of the latest snapshot
// into a GL texture handed to Flutter.
//
// Rendering happens in a private EGL context that shares objects with
// Flutter's context, so none of Flutter's cached GL state is disturbed. A
// fence makes Flutter's context wait (on the GPU) for our draw calls.

#include "wnv_renderer.h"

#include <cairo.h>

#include <cmath>
#include <cstring>
#include <vector>

#include "wnv_internal.h"

namespace wnv {

namespace {

const char* kVertexShader = R"(
attribute vec2 a_pos;
attribute vec2 a_uv;
varying vec2 v_uv;
void main() {
  v_uv = a_uv;
  gl_Position = vec4(a_pos, 0.0, 1.0);
}
)";

const char* kFragmentShader = R"(
#ifdef GL_ES
precision mediump float;
#endif
varying vec2 v_uv;
uniform sampler2D u_tex;
uniform float u_swizzle;
uniform float u_opaque;
void main() {
  vec4 c = texture2D(u_tex, v_uv);
  if (u_swizzle > 0.5) c = c.bgra;
  if (u_opaque > 0.5) c.a = 1.0;
  gl_FragColor = c;
}
)";

GLuint CompileShader(GLenum type, const char* header, const char* body) {
  GLuint shader = glCreateShader(type);
  const char* sources[2] = {header, body};
  glShaderSource(shader, 2, sources, nullptr);
  glCompileShader(shader);
  GLint ok = 0;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[1024] = {0};
    glGetShaderInfoLog(shader, sizeof(log) - 1, nullptr, log);
    WNV_WARN("shader compile failed: %s", log);
    glDeleteShader(shader);
    return 0;
  }
  return shader;
}

}  // namespace

class Renderer {
 public:
  explicit Renderer(std::shared_ptr<RenderBridge> bridge) : bridge_(std::move(bridge)) {}
  ~Renderer();

  gboolean Populate(uint32_t* target, uint32_t* name, uint32_t* width,
                    uint32_t* height, GError** error);

 private:
  bool EnsureContext(EGLDisplay display, EGLContext share);
  bool EnsureProgram();
  bool EnsureOutput(int w, int h);
  void DrainGraveyard();
  void Render(const Snapshot& snap);
  GLuint ShmTexture(ShmContent* c);
  GLuint DmabufTexture(DmabufContent* c);
  void Capture(const std::string& path);
  void DeleteGlObjects();

  std::shared_ptr<RenderBridge> bridge_;
  EGLDisplay display_ = EGL_NO_DISPLAY;
  EGLContext context_ = EGL_NO_CONTEXT;
  EGLContext share_ = EGL_NO_CONTEXT;
  EGLSurface pbuffer_ = EGL_NO_SURFACE;
  bool failed_ = false;
  bool gles_ = true;
  int gl_version_ = 20;
  bool unpack_subimage_ = false;
  bool has_egl_image_ = false;

  GLuint program_ = 0;
  GLuint vbo_ = 0;
  GLint a_pos_ = -1, a_uv_ = -1;
  GLint u_tex_ = -1, u_swizzle_ = -1, u_opaque_ = -1;

  GLuint fbo_ = 0;
  GLuint out_tex_[2] = {0, 0};
  int out_w_ = 0, out_h_ = 0;
  int current_ = 0;
  uint64_t rendered_seq_ = 0;
  bool warned_import_ = false;
};

Renderer::~Renderer() {
  if (context_ == EGL_NO_CONTEXT) return;
  // Clean up with our own context on whatever thread finalizes the texture.
  EGLDisplay prev_display = eglGetCurrentDisplay();
  EGLContext prev_context = eglGetCurrentContext();
  EGLSurface prev_draw = eglGetCurrentSurface(EGL_DRAW);
  EGLSurface prev_read = eglGetCurrentSurface(EGL_READ);
  if (eglMakeCurrent(display_, pbuffer_, pbuffer_, context_)) {
    DeleteGlObjects();
    if (prev_context != EGL_NO_CONTEXT) {
      eglMakeCurrent(prev_display, prev_draw, prev_read, prev_context);
    } else {
      eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
  }
  if (pbuffer_ != EGL_NO_SURFACE) eglDestroySurface(display_, pbuffer_);
  eglDestroyContext(display_, context_);
}

void Renderer::DeleteGlObjects() {
  DrainGraveyard();
  if (program_ != 0) glDeleteProgram(program_);
  if (vbo_ != 0) glDeleteBuffers(1, &vbo_);
  if (fbo_ != 0) glDeleteFramebuffers(1, &fbo_);
  for (GLuint& t : out_tex_) {
    if (t != 0) glDeleteTextures(1, &t);
    t = 0;
  }
  program_ = vbo_ = fbo_ = 0;
}

bool Renderer::EnsureContext(EGLDisplay display, EGLContext share) {
  if (context_ != EGL_NO_CONTEXT) {
    if (share == share_ && display == display_) return true;
    WNV_WARN("Flutter's GL context changed; recreating the compositor context");
    // Objects of the old share group cannot be reused.
    eglDestroyContext(display_, context_);
    context_ = EGL_NO_CONTEXT;
    program_ = vbo_ = fbo_ = 0;
    out_tex_[0] = out_tex_[1] = 0;
    out_w_ = out_h_ = 0;
  }
  display_ = display;
  share_ = share;

  EGLint client_type = EGL_OPENGL_ES_API;
  EGLint client_version = 2;
  EGLint config_id = 0;
  eglQueryContext(display, share, EGL_CONTEXT_CLIENT_TYPE, &client_type);
  eglQueryContext(display, share, EGL_CONTEXT_CLIENT_VERSION, &client_version);
  eglQueryContext(display, share, EGL_CONFIG_ID, &config_id);

  EGLConfig config = EGL_NO_CONFIG_KHR;
  if (config_id != 0) {
    const EGLint attribs[] = {EGL_CONFIG_ID, config_id, EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(display, attribs, &config, 1, &n) || n < 1) {
      config = EGL_NO_CONFIG_KHR;
    }
  }

  const EGLenum prev_api = eglQueryAPI();
  eglBindAPI(static_cast<EGLenum>(client_type));
  std::vector<EGLint> attribs;
  if (client_type == EGL_OPENGL_ES_API) {
    attribs.push_back(EGL_CONTEXT_CLIENT_VERSION);
    attribs.push_back(client_version > 0 ? client_version : 2);
  }
  attribs.push_back(EGL_NONE);
  context_ = eglCreateContext(display, config, share, attribs.data());
  eglBindAPI(prev_api);
  if (context_ == EGL_NO_CONTEXT) {
    WNV_WARN("eglCreateContext failed: 0x%x", eglGetError());
    return false;
  }

  // Prefer surfaceless; fall back to a tiny pbuffer.
  const char* exts = eglQueryString(display, EGL_EXTENSIONS);
  if ((exts == nullptr || strstr(exts, "EGL_KHR_surfaceless_context") == nullptr) &&
      config != EGL_NO_CONFIG_KHR) {
    const EGLint pb_attribs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    pbuffer_ = eglCreatePbufferSurface(display, config, pb_attribs);
  }
  return true;
}

bool Renderer::EnsureProgram() {
  if (program_ != 0) return true;
  gles_ = !epoxy_is_desktop_gl();
  gl_version_ = epoxy_gl_version();
  unpack_subimage_ = !gles_ || gl_version_ >= 30 ||
                     epoxy_has_gl_extension("GL_EXT_unpack_subimage");
  has_egl_image_ = epoxy_has_gl_extension("GL_OES_EGL_image");
  const char* header = gles_ ? "#version 100\n" : "#version 120\n";
  GLuint vs = CompileShader(GL_VERTEX_SHADER, header, kVertexShader);
  GLuint fs = CompileShader(GL_FRAGMENT_SHADER, header, kFragmentShader);
  if (vs == 0 || fs == 0) return false;
  program_ = glCreateProgram();
  glAttachShader(program_, vs);
  glAttachShader(program_, fs);
  glBindAttribLocation(program_, 0, "a_pos");
  glBindAttribLocation(program_, 1, "a_uv");
  glLinkProgram(program_);
  glDeleteShader(vs);
  glDeleteShader(fs);
  GLint ok = 0;
  glGetProgramiv(program_, GL_LINK_STATUS, &ok);
  if (!ok) {
    WNV_WARN("program link failed");
    glDeleteProgram(program_);
    program_ = 0;
    return false;
  }
  a_pos_ = 0;
  a_uv_ = 1;
  u_tex_ = glGetUniformLocation(program_, "u_tex");
  u_swizzle_ = glGetUniformLocation(program_, "u_swizzle");
  u_opaque_ = glGetUniformLocation(program_, "u_opaque");
  glGenBuffers(1, &vbo_);
  glGenFramebuffers(1, &fbo_);
  return true;
}

bool Renderer::EnsureOutput(int w, int h) {
  if (w == out_w_ && h == out_h_ && out_tex_[0] != 0) return true;
  for (GLuint& t : out_tex_) {
    if (t == 0) glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
  }
  out_w_ = w;
  out_h_ = h;
  return true;
}

void Renderer::DrainGraveyard() {
  std::vector<GLuint> textures;
  std::vector<std::pair<EGLDisplay, EGLImageKHR>> images;
  {
    std::lock_guard<std::mutex> lock(bridge_->graveyard->mu);
    textures.swap(bridge_->graveyard->textures);
    images.swap(bridge_->graveyard->images);
  }
  if (!textures.empty()) {
    glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
  }
  for (auto& img : images) GetEglProcs().destroy_image(img.first, img.second);
}

GLuint Renderer::ShmTexture(ShmContent* c) {
  std::lock_guard<std::mutex> lock(c->mu);
  if (c->width <= 0 || c->height <= 0 || c->pixels.empty()) return 0;
  if (c->tex == 0) {
    glGenTextures(1, &c->tex);
    glBindTexture(GL_TEXTURE_2D, c->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  } else {
    glBindTexture(GL_TEXTURE_2D, c->tex);
  }
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  if (c->tex_w != c->width || c->tex_h != c->height) {
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, c->width, c->height, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, c->pixels.data());
    c->tex_w = c->width;
    c->tex_h = c->height;
  } else if (c->uploaded_version != c->version) {
    const bool partial = !c->dirty_full && unpack_subimage_ &&
                         c->dirty_x1 > c->dirty_x0 && c->dirty_y1 > c->dirty_y0;
    if (partial) {
      glPixelStorei(GL_UNPACK_ROW_LENGTH, c->width);
      glPixelStorei(GL_UNPACK_SKIP_PIXELS, c->dirty_x0);
      glPixelStorei(GL_UNPACK_SKIP_ROWS, c->dirty_y0);
      glTexSubImage2D(GL_TEXTURE_2D, 0, c->dirty_x0, c->dirty_y0,
                      c->dirty_x1 - c->dirty_x0, c->dirty_y1 - c->dirty_y0, GL_RGBA,
                      GL_UNSIGNED_BYTE, c->pixels.data());
      glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
      glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
      glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    } else {
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, c->width, c->height, GL_RGBA,
                      GL_UNSIGNED_BYTE, c->pixels.data());
    }
  }
  c->uploaded_version = c->version;
  c->dirty_full = false;
  c->dirty_x0 = c->dirty_y0 = c->dirty_x1 = c->dirty_y1 = 0;
  return c->tex;
}

GLuint Renderer::DmabufTexture(DmabufContent* c) {
  if (c->tex != 0) return c->tex;
  if (c->import_failed || !has_egl_image_) return 0;
  EGLImageKHR image = CreateDmabufImage(display_, c->attribs);
  if (image == EGL_NO_IMAGE_KHR) {
    c->import_failed = true;
    if (!warned_import_) {
      WNV_WARN("dmabuf import failed (format 0x%08x, modifier 0x%016llx): 0x%x",
               c->attribs.format, static_cast<unsigned long long>(c->attribs.modifier),
               eglGetError());
      warned_import_ = true;
    }
    return 0;
  }
  c->image = image;
  c->image_display = display_;
  glGenTextures(1, &c->tex);
  glBindTexture(GL_TEXTURE_2D, c->tex);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, static_cast<GLeglImageOES>(image));
  return c->tex;
}

void Renderer::Render(const Snapshot& snap) {
  current_ ^= 1;
  glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                         out_tex_[current_], 0);
  glViewport(0, 0, out_w_, out_h_);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_DEPTH_TEST);
  glClearColor(snap.bg[0], snap.bg[1], snap.bg[2], snap.bg[3]);
  glClear(GL_COLOR_BUFFER_BIT);
  glEnable(GL_BLEND);
  glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

  glUseProgram(program_);
  glActiveTexture(GL_TEXTURE0);
  glUniform1i(u_tex_, 0);
  glBindBuffer(GL_ARRAY_BUFFER, vbo_);
  glEnableVertexAttribArray(static_cast<GLuint>(a_pos_));
  glEnableVertexAttribArray(static_cast<GLuint>(a_uv_));
  glVertexAttribPointer(static_cast<GLuint>(a_pos_), 2, GL_FLOAT, GL_FALSE,
                        4 * sizeof(float), reinterpret_cast<void*>(0));
  glVertexAttribPointer(static_cast<GLuint>(a_uv_), 2, GL_FLOAT, GL_FALSE,
                        4 * sizeof(float), reinterpret_cast<void*>(2 * sizeof(float)));

  for (const DrawItem& item : snap.items) {
    GLuint tex = 0;
    float swizzle = 0, opaque = 0;
    bool y_invert = false;
    if (item.dmabuf) {
      tex = DmabufTexture(item.dmabuf.get());
      y_invert = (item.dmabuf->attribs.flags & ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT) != 0;
      // Formats without alpha (XRGB...) are sampled with alpha = 1 already.
    } else if (item.shm) {
      tex = ShmTexture(item.shm.get());
      std::lock_guard<std::mutex> lock(item.shm->mu);
      swizzle = item.shm->swizzle ? 1.0f : 0.0f;
      opaque = item.shm->opaque ? 1.0f : 0.0f;
    }
    if (tex == 0) continue;

    // Snap to physical pixels; output row 0 is the top of the view.
    const double s = snap.scale;
    const double x0 = std::round(item.x * s), y0 = std::round(item.y * s);
    const double x1 = std::round((item.x + item.w) * s);
    const double y1 = std::round((item.y + item.h) * s);
    const float l = static_cast<float>(x0 / out_w_ * 2.0 - 1.0);
    const float r = static_cast<float>(x1 / out_w_ * 2.0 - 1.0);
    const float t = static_cast<float>(y0 / out_h_ * 2.0 - 1.0);
    const float b = static_cast<float>(y1 / out_h_ * 2.0 - 1.0);
    const float u0 = item.u0, u1 = item.u1;
    const float v0 = y_invert ? 1.0f - item.v0 : item.v0;
    const float v1 = y_invert ? 1.0f - item.v1 : item.v1;
    const float verts[16] = {
        l, t, u0, v0,  //
        r, t, u1, v0,  //
        l, b, u0, v1,  //
        r, b, u1, v1,  //
    };
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STREAM_DRAW);
    glBindTexture(GL_TEXTURE_2D, tex);
    glUniform1f(u_swizzle_, swizzle);
    glUniform1f(u_opaque_, opaque);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  }

  glDisableVertexAttribArray(static_cast<GLuint>(a_pos_));
  glDisableVertexAttribArray(static_cast<GLuint>(a_uv_));
  glBindTexture(GL_TEXTURE_2D, 0);
}

void Renderer::Capture(const std::string& path) {
  std::vector<uint8_t> rgba(static_cast<size_t>(out_w_) * out_h_ * 4);
  glPixelStorei(GL_PACK_ALIGNMENT, 4);
  glReadPixels(0, 0, out_w_, out_h_, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
  cairo_surface_t* surface =
      cairo_image_surface_create(CAIRO_FORMAT_ARGB32, out_w_, out_h_);
  uint8_t* dst = cairo_image_surface_get_data(surface);
  const int stride = cairo_image_surface_get_stride(surface);
  for (int y = 0; y < out_h_; y++) {
    const uint8_t* src = &rgba[static_cast<size_t>(y) * out_w_ * 4];
    auto* row = reinterpret_cast<uint32_t*>(dst + static_cast<size_t>(y) * stride);
    for (int x = 0; x < out_w_; x++) {
      const uint8_t* p = src + x * 4;
      row[x] = (static_cast<uint32_t>(p[3]) << 24) | (static_cast<uint32_t>(p[0]) << 16) |
               (static_cast<uint32_t>(p[1]) << 8) | p[2];
    }
  }
  cairo_surface_mark_dirty(surface);
  cairo_status_t status = cairo_surface_write_to_png(surface, path.c_str());
  cairo_surface_destroy(surface);
  if (status != CAIRO_STATUS_SUCCESS) {
    WNV_WARN("capture to %s failed: %s", path.c_str(), cairo_status_to_string(status));
  } else {
    WNV_LOG("captured %dx%d frame to %s", out_w_, out_h_, path.c_str());
  }
}

gboolean Renderer::Populate(uint32_t* target, uint32_t* name, uint32_t* width,
                            uint32_t* height, GError** error) {
  std::shared_ptr<const Snapshot> snap;
  std::string capture_path;
  {
    std::lock_guard<std::mutex> lock(bridge_->mu);
    snap = bridge_->snapshot;
    capture_path.swap(bridge_->capture_path);
  }

  const EGLDisplay prev_display = eglGetCurrentDisplay();
  const EGLContext prev_context = eglGetCurrentContext();
  const EGLSurface prev_draw = eglGetCurrentSurface(EGL_DRAW);
  const EGLSurface prev_read = eglGetCurrentSurface(EGL_READ);
  if (prev_context == EGL_NO_CONTEXT || failed_) {
    if (!failed_) {
      WNV_WARN("Flutter's renderer has no current EGL context; "
               "wayland_native_view needs the OpenGL (EGL) renderer");
      failed_ = true;
    }
    g_set_error(error, g_quark_from_static_string("wayland_native_view"), 1,
                "no EGL context");
    return FALSE;
  }
  if (!EnsureContext(prev_display, prev_context)) {
    failed_ = true;
    g_set_error(error, g_quark_from_static_string("wayland_native_view"), 2,
                "could not create a shared EGL context");
    return FALSE;
  }
  if (!eglMakeCurrent(display_, pbuffer_, pbuffer_, context_)) {
    g_set_error(error, g_quark_from_static_string("wayland_native_view"), 3,
                "eglMakeCurrent failed: 0x%x", eglGetError());
    return FALSE;
  }

  bool ok = EnsureProgram();
  if (ok) {
    DrainGraveyard();
    const int w = snap ? std::max(1, snap->out_w) : 1;
    const int h = snap ? std::max(1, snap->out_h) : 1;
    ok = EnsureOutput(w, h);
    if (ok) {
      const uint64_t seq = snap ? snap->seq : 0;
      if (snap && (seq != rendered_seq_ || !capture_path.empty())) {
        Render(*snap);
        if (!capture_path.empty()) Capture(capture_path);
      } else if (!snap && rendered_seq_ == 0) {
        Snapshot empty;
        Render(empty);
      }
      rendered_seq_ = seq;
    }
  }

  // GPU-side ordering between our context and Flutter's.
  const EglProcs& egl = GetEglProcs();
  EGLSyncKHR sync = EGL_NO_SYNC_KHR;
  if (egl.create_sync != nullptr && egl.wait_sync != nullptr && egl.destroy_sync != nullptr) {
    sync = egl.create_sync(display_, EGL_SYNC_FENCE_KHR, nullptr);
  }
  glFlush();
  if (sync == EGL_NO_SYNC_KHR) glFinish();
  eglMakeCurrent(prev_display, prev_draw, prev_read, prev_context);
  if (sync != EGL_NO_SYNC_KHR) {
    egl.wait_sync(display_, sync, 0);
    egl.destroy_sync(display_, sync);
  }

  if (!ok) {
    failed_ = true;
    g_set_error(error, g_quark_from_static_string("wayland_native_view"), 4,
                "GL setup failed");
    return FALSE;
  }

  if (snap) bridge_->NotifyPresented(snap->seq);
  *target = GL_TEXTURE_2D;
  *name = out_tex_[current_];
  *width = static_cast<uint32_t>(out_w_);
  *height = static_cast<uint32_t>(out_h_);
  return TRUE;
}

}  // namespace wnv

// ===========================================================================
// WnvTexture GObject
// ===========================================================================

struct _WnvTexture {
  FlTextureGL parent_instance;
  wnv::Renderer* renderer;
};

G_DEFINE_TYPE(WnvTexture, wnv_texture, fl_texture_gl_get_type())

static gboolean wnv_texture_populate(FlTextureGL* texture, uint32_t* target,
                                     uint32_t* name, uint32_t* width,
                                     uint32_t* height, GError** error) {
  WnvTexture* self = WNV_TEXTURE(texture);
  return self->renderer->Populate(target, name, width, height, error);
}

static void wnv_texture_finalize(GObject* object) {
  WnvTexture* self = WNV_TEXTURE(object);
  delete self->renderer;
  self->renderer = nullptr;
  G_OBJECT_CLASS(wnv_texture_parent_class)->finalize(object);
}

static void wnv_texture_class_init(WnvTextureClass* klass) {
  FL_TEXTURE_GL_CLASS(klass)->populate = wnv_texture_populate;
  G_OBJECT_CLASS(klass)->finalize = wnv_texture_finalize;
}

static void wnv_texture_init(WnvTexture* self) {}

WnvTexture* wnv_texture_new(std::shared_ptr<wnv::RenderBridge> bridge) {
  auto* self = WNV_TEXTURE(g_object_new(wnv_texture_get_type(), nullptr));
  self->renderer = new wnv::Renderer(std::move(bridge));
  return self;
}
