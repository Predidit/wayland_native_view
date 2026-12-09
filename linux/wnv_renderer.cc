#include "wnv_renderer.h"

#include <cairo.h>

#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "linux-dmabuf-v1-server-protocol.h"
#include "wnv_render_bridge.h"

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
    g_warning("[wayland_native_view] shader compile failed: %s", log);
    glDeleteShader(shader);
    return 0;
  }
  return shader;
}

// Imported names of finalized textures, deleted by the next Populate in their Flutter context.
std::mutex g_orphans_mu;
std::vector<std::pair<EGLContext, GLuint>> g_orphans;

void DeleteOrphans(EGLContext current) {
  std::vector<GLuint> names;
  {
    std::lock_guard<std::mutex> lock(g_orphans_mu);
    auto keep = g_orphans.begin();
    for (const auto& orphan : g_orphans) {
      if (orphan.first == current) names.push_back(orphan.second);
      else *keep++ = orphan;
    }
    g_orphans.erase(keep, g_orphans.end());
  }
  if (!names.empty()) glDeleteTextures(static_cast<GLsizei>(names.size()), names.data());
}

}  // namespace

// Composites on its own thread and EGL context, which shares no objects with Flutter's. Outputs
// rotate between shown, ready and free, reach Flutter as EGLImages and are fenced both ways.
class Renderer {
 public:
  // Unthreaded renderers are driven by calling RenderPending() (tests).
  explicit Renderer(std::shared_ptr<RenderBridge> bridge, bool threaded = true)
      : bridge_(std::move(bridge)), threaded_(threaded) {}
  ~Renderer();

  // Raster thread, with Flutter's context current.
  gboolean Populate(uint32_t* target, uint32_t* name, uint32_t* width,
                    uint32_t* height, GError** error);

  // Fails if the context cannot be created, or if a later call passes another display.
  bool EnsureContext(EGLDisplay display, EGLContext flutter);

  // Render thread, with context() current. Returns false when GL setup fails.
  bool RenderPending();

  EGLDisplay display() const { return display_; }
  EGLContext context() const { return context_; }
  EGLSurface surface() const { return pbuffer_; }

 private:
  struct Output {
    GLuint tex = 0;
    EGLImageKHR image = EGL_NO_IMAGE_KHR;  // exported from tex
    uint64_t image_gen = 0;  // changes whenever image is replaced
    int w = 0, h = 0;
    bool valid = false;  // holds a complete frame
    uint64_t seq = 0;
    EGLSyncKHR rendered = EGL_NO_SYNC_KHR;  // our context, after drawing
    EGLSyncKHR released = EGL_NO_SYNC_KHR;  // Flutter's context, when it stopped showing it
  };
  struct Import {  // an output's image as a texture in Flutter's context
    GLuint tex = 0;
    uint64_t image_gen = 0;
  };

  void Run();
  bool EnsureProgram();
  bool EnsureOutput(Output& out, int w, int h);
  void DrainGraveyard();
  void Render(const Snapshot& snap, const DamageRegion& damage, Output& out);
  GLuint ShmTexture(const DrawItem& item);
  GLuint DmabufTexture(DmabufContent* c);
  void Capture(const std::string& path, const Output& out);
  void DeleteGlObjects();
  void Fail();
  void ImportOutput(Import& import, EGLImageKHR image, uint64_t image_gen);
  void ReleaseImports();

  std::shared_ptr<RenderBridge> bridge_;
  const bool threaded_;
  // Set once by EnsureContext before the render thread starts.
  EGLDisplay display_ = EGL_NO_DISPLAY;
  EGLContext context_ = EGL_NO_CONTEXT;
  EGLSurface pbuffer_ = EGL_NO_SURFACE;
  EGLenum api_ = EGL_OPENGL_ES_API;  // the bound client API is per thread
  std::thread thread_;
  bool stop_ = false;  // guarded by bridge_->mu
  std::atomic<bool> failed_{false};

  // Raster-thread state.
  bool warned_ = false;
  EGLContext flutter_ = EGL_NO_CONTEXT;  // where imports_ live
  Import imports_[kOutputCount];

  // Render-thread state.
  bool has_egl_image_ = false;
  GLuint program_ = 0;
  GLuint vbo_ = 0;
  GLint a_pos_ = -1, a_uv_ = -1;
  GLint u_tex_ = -1, u_swizzle_ = -1, u_opaque_ = -1;
  GLuint fbo_ = 0;
  bool drawn_any_ = false;
  uint64_t drawn_seq_ = 0;
  uint64_t image_gen_ = 0;
  int latest_ = -1;  // most recently drawn output
  bool warned_import_ = false;

  // Only the render thread writes an output's texture, size and contents, and only while it is
  // neither shown nor ready; roles and fences change under frame_mu_.
  std::mutex frame_mu_;
  std::condition_variable frame_cv_;
  Output outputs_[kOutputCount];
  int shown_ = -1;
  int ready_ = -1;
  bool missed_ = false;  // Flutter asked for a frame before the newest snapshot was drawn
};

Renderer::~Renderer() {
  ReleaseImports();
  if (thread_.joinable()) {
    {
      std::lock_guard<std::mutex> lock(bridge_->mu);
      stop_ = true;
    }
    bridge_->wake.notify_all();
    thread_.join();
  } else if (context_ != EGL_NO_CONTEXT) {
    // Unthreaded: clean up with our own context on the calling thread.
    const EGLDisplay prev_display = eglGetCurrentDisplay();
    const EGLContext prev_context = eglGetCurrentContext();
    const EGLSurface prev_draw = eglGetCurrentSurface(EGL_DRAW);
    const EGLSurface prev_read = eglGetCurrentSurface(EGL_READ);
    if (eglMakeCurrent(display_, pbuffer_, pbuffer_, context_)) {
      DeleteGlObjects();
      if (prev_context != EGL_NO_CONTEXT) {
        eglMakeCurrent(prev_display, prev_draw, prev_read, prev_context);
      } else {
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      }
    }
  }
  if (context_ == EGL_NO_CONTEXT) return;
  if (pbuffer_ != EGL_NO_SURFACE) eglDestroySurface(display_, pbuffer_);
  eglDestroyContext(display_, context_);
}

void Renderer::DeleteGlObjects() {
  DrainGraveyard();
  if (program_ != 0) glDeleteProgram(program_);
  if (vbo_ != 0) glDeleteBuffers(1, &vbo_);
  if (fbo_ != 0) glDeleteFramebuffers(1, &fbo_);
  program_ = vbo_ = fbo_ = 0;
  const EglProcs& egl = GetEglProcs();
  std::lock_guard<std::mutex> lock(frame_mu_);
  for (Output& out : outputs_) {
    if (out.image != EGL_NO_IMAGE_KHR) egl.destroy_image(display_, out.image);
    if (out.tex != 0) glDeleteTextures(1, &out.tex);
    for (EGLSyncKHR* sync : {&out.rendered, &out.released}) {
      if (*sync != EGL_NO_SYNC_KHR) egl.destroy_sync(display_, *sync);
      *sync = EGL_NO_SYNC_KHR;
    }
    out = Output();
  }
  shown_ = ready_ = -1;
}

bool Renderer::EnsureContext(EGLDisplay display, EGLContext flutter) {
  // EGLImages belong to one display.
  if (context_ != EGL_NO_CONTEXT) return display == display_;
  const char* exts = eglQueryString(display, EGL_EXTENSIONS);
  auto has = [exts](const char* name) { return exts != nullptr && strstr(exts, name) != nullptr; };
  const EglProcs& egl = GetEglProcs();
  if (!has("EGL_KHR_gl_texture_2D_image") || egl.create_image == nullptr ||
      egl.destroy_image == nullptr) {
    g_warning("[wayland_native_view] EGL_KHR_gl_texture_2D_image is required");
    return false;
  }
  display_ = display;

  EGLint client_type = EGL_OPENGL_ES_API;
  EGLint client_version = 2;
  EGLint config_id = 0;
  eglQueryContext(display, flutter, EGL_CONTEXT_CLIENT_TYPE, &client_type);
  eglQueryContext(display, flutter, EGL_CONTEXT_CLIENT_VERSION, &client_version);
  eglQueryContext(display, flutter, EGL_CONFIG_ID, &config_id);

  EGLConfig config = EGL_NO_CONFIG_KHR;
  if (config_id != 0) {
    const EGLint attribs[] = {EGL_CONFIG_ID, config_id, EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(display, attribs, &config, 1, &n) || n < 1) {
      config = EGL_NO_CONFIG_KHR;
    }
  }

  const EGLenum prev_api = eglQueryAPI();
  api_ = static_cast<EGLenum>(client_type);
  eglBindAPI(api_);
  std::vector<EGLint> attribs;
  if (client_type == EGL_OPENGL_ES_API) {
    attribs.push_back(EGL_CONTEXT_CLIENT_VERSION);
    attribs.push_back(client_version > 0 ? client_version : 2);
  }
  attribs.push_back(EGL_NONE);
  context_ = eglCreateContext(display, config, EGL_NO_CONTEXT, attribs.data());
  eglBindAPI(prev_api);
  if (context_ == EGL_NO_CONTEXT) {
    g_warning("[wayland_native_view] eglCreateContext failed: 0x%x", eglGetError());
    return false;
  }

  if (!has("EGL_KHR_surfaceless_context") && config != EGL_NO_CONFIG_KHR) {
    const EGLint pb_attribs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    pbuffer_ = eglCreatePbufferSurface(display, config, pb_attribs);
  }
  if (threaded_) thread_ = std::thread(&Renderer::Run, this);
  return true;
}

void Renderer::Fail() {
  {
    std::lock_guard<std::mutex> lock(frame_mu_);
    failed_ = true;
  }
  frame_cv_.notify_all();
}

void Renderer::Run() {
  pthread_setname_np(pthread_self(), "wnv-render");
  eglBindAPI(api_);
  if (!eglMakeCurrent(display_, pbuffer_, pbuffer_, context_)) {
    g_warning("[wayland_native_view] render thread eglMakeCurrent failed: 0x%x", eglGetError());
    Fail();
    eglReleaseThread();
    return;
  }
  for (;;) {
    {
      std::unique_lock<std::mutex> lock(bridge_->mu);
      bridge_->wake.wait(lock, [&] {
        if (stop_) return true;
        if (failed_) return false;
        const uint64_t seq = bridge_->snapshot ? bridge_->snapshot->seq : 0;
        return !drawn_any_ || seq != drawn_seq_ || !bridge_->capture_path.empty();
      });
      if (stop_) break;
    }
    if (!RenderPending()) Fail();
  }
  DeleteGlObjects();
  eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  eglReleaseThread();
}

bool Renderer::EnsureProgram() {
  if (program_ != 0) return true;
  has_egl_image_ = epoxy_has_gl_extension("GL_OES_EGL_image");
  const char* header = epoxy_is_desktop_gl() ? "#version 120\n" : "#version 100\n";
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
    g_warning("[wayland_native_view] program link failed");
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

bool Renderer::EnsureOutput(Output& out, int w, int h) {
  if (w == out.w && h == out.h && out.tex != 0) return true;
  // Respecifying the texture would orphan its image, so replace both. Flutter's import of the
  // old image keeps that storage alive until Populate replaces the import.
  const EglProcs& egl = GetEglProcs();
  if (out.image != EGL_NO_IMAGE_KHR) egl.destroy_image(display_, out.image);
  if (out.tex != 0) glDeleteTextures(1, &out.tex);
  out.image = EGL_NO_IMAGE_KHR;
  out.valid = false;
  glGenTextures(1, &out.tex);
  glBindTexture(GL_TEXTURE_2D, out.tex);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
  glBindTexture(GL_TEXTURE_2D, 0);
  const EGLint attribs[] = {EGL_GL_TEXTURE_LEVEL_KHR, 0, EGL_NONE};
  out.image = egl.create_image(display_, context_, EGL_GL_TEXTURE_2D_KHR,
                               reinterpret_cast<EGLClientBuffer>(static_cast<uintptr_t>(out.tex)),
                               attribs);
  if (out.image == EGL_NO_IMAGE_KHR) {
    g_warning("[wayland_native_view] exporting an output texture failed: 0x%x", eglGetError());
    glDeleteTextures(1, &out.tex);
    out.tex = 0;
    out.w = out.h = 0;
    return false;
  }
  out.image_gen = ++image_gen_;
  out.w = w;
  out.h = h;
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

GLuint Renderer::ShmTexture(const DrawItem& item) {
  ShmContent* c = item.shm.get();
  if (c == nullptr || c->width <= 0 || c->height <= 0 || item.shm_version == 0) return 0;
  if (c->uploaded_version == item.shm_version) return c->tex;
  // A stale snapshot cannot roll a shared texture back from a newer version.
  if (c->uploaded_version > item.shm_version) return 0;

  // Full patches supersede earlier deltas, but never sample beyond this snapshot.
  size_t first = 0;
  for (size_t i = 0; i < item.shm_uploads.size(); ++i) {
    const auto& p = item.shm_uploads[i];
    if (p->version > c->uploaded_version && p->version <= item.shm_version && p->full) {
      first = i;
    }
  }
  uint64_t version = c->uploaded_version;
  bool initialized = c->uploaded_version != 0;
  for (size_t i = first; i < item.shm_uploads.size(); ++i) {
    const auto& p = item.shm_uploads[i];
    if (p->version <= version || p->version > item.shm_version) continue;
    // Pending is cumulative. Missing deltas must not be acknowledged or drawn.
    if (!p->full && (!initialized || p->version != version + 1)) return 0;
    initialized = true;
    version = p->version;
  }
  if (!initialized || version != item.shm_version) return 0;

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
  for (size_t i = first; i < item.shm_uploads.size(); ++i) {
    const auto& p = item.shm_uploads[i];
    if (p->version <= c->uploaded_version || p->version > item.shm_version) continue;
    if (c->uploaded_version == 0) {
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, c->width, c->height, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, p->pixels.data());
    } else {
      // Packed rows also work on GLES 2 without EXT_unpack_subimage.
      for (const auto& r : p->rects) {
        glTexSubImage2D(GL_TEXTURE_2D, 0, r.x, r.y, r.width, r.height, GL_RGBA,
                       GL_UNSIGNED_BYTE, p->pixels.data() + r.offset);
      }
    }
    c->uploaded_version = p->version;
  }
  {
    // Lock shared metadata after GL consumes pixels, never across driver calls or copies.
    std::lock_guard<std::mutex> lock(c->mu);
    size_t retired = 0;
    while (retired < c->pending.size() &&
           c->pending[retired]->version <= c->uploaded_version) ++retired;
    c->pending.erase(c->pending.begin(), c->pending.begin() + retired);
  }
  return c->tex;
}

GLuint Renderer::DmabufTexture(DmabufContent* c) {
  if (c->tex != 0) return c->tex;
  if (c->import_failed || !has_egl_image_) return 0;
  EGLImageKHR image = CreateDmabufImage(display_, c->attribs);
  if (image == EGL_NO_IMAGE_KHR) {
    c->import_failed = true;
    if (!warned_import_) {
      g_warning("[wayland_native_view] dmabuf import failed "
                "(format 0x%08x, modifier 0x%016llx): 0x%x",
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

void Renderer::Render(const Snapshot& snap, const DamageRegion& damage, Output& out) {
  const int width = out.w, height = out.h;
  DamageRegion repaint = damage;
  if (!out.valid) {
    repaint.Clear();
    repaint.Add(0, 0, width, height);
  }
  pixman_region32_intersect_rect(&repaint.region, &repaint.region, 0, 0, width, height);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out.tex, 0);
  out.valid = true;
  if (repaint.empty()) return;
  glViewport(0, 0, width, height);
  glEnable(GL_SCISSOR_TEST);
  glDisable(GL_DEPTH_TEST);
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

  struct Prepared {
    double x0, y0, x1, y1;
    GLuint texture = 0;
    bool ready = false;
  };
  std::vector<Prepared> prepared;
  prepared.reserve(snap.items.size());
  for (const DrawItem& item : snap.items) {
    prepared.push_back({std::round(item.x * snap.scale), std::round(item.y * snap.scale),
                       std::round((item.x + item.w) * snap.scale),
                       std::round((item.y + item.h) * snap.scale)});
  }
  auto texture = [&](size_t i) {
    Prepared& p = prepared[i];
    if (!p.ready) {
      const DrawItem& item = snap.items[i];
      p.texture = item.dmabuf ? DmabufTexture(item.dmabuf.get())
                             : item.shm ? ShmTexture(item) : 0;
      p.ready = true;
    }
    return p.texture;
  };
  int count = 0;
  const pixman_box32_t* rects = pixman_region32_rectangles(&repaint.region, &count);
  for (int rect = 0; rect < count; ++rect) {
    const pixman_box32_t& clip = rects[rect];
    glScissor(clip.x1, clip.y1, clip.x2 - clip.x1, clip.y2 - clip.y1);
    size_t first = 0;
    bool covered = false;
    for (size_t i = snap.items.size(); i > 0; --i) {
      const DrawItem& item = snap.items[i - 1];
      const Prepared& p = prepared[i - 1];
      if (!item.opaque || p.x0 > clip.x1 || p.y0 > clip.y1 ||
          p.x1 < clip.x2 || p.y1 < clip.y2 || texture(i - 1) == 0) continue;
      first = i - 1;
      covered = true;
      break;
    }
    if (!covered) {
      glClearColor(snap.bg[0], snap.bg[1], snap.bg[2], snap.bg[3]);
      glClear(GL_COLOR_BUFFER_BIT);
    }
    for (size_t i = first; i < snap.items.size(); ++i) {
      const DrawItem& item = snap.items[i];
      const Prepared& p = prepared[i];
      if (p.x0 >= clip.x2 || p.y0 >= clip.y2 || p.x1 <= clip.x1 || p.y1 <= clip.y1) continue;
      const GLuint tex = texture(i);
      if (tex == 0) continue;
      const float swizzle = item.shm && item.shm->swizzle ? 1.0f : 0.0f;
      const float opaque = item.opaque || (item.shm && item.shm->opaque) ? 1.0f : 0.0f;
      if (opaque > 0.5f) glDisable(GL_BLEND);
      else glEnable(GL_BLEND);
      const bool y_invert = item.dmabuf &&
          (item.dmabuf->attribs.flags & ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT) != 0;
      const float l = static_cast<float>(p.x0 / width * 2.0 - 1.0);
      const float r = static_cast<float>(p.x1 / width * 2.0 - 1.0);
      const float t = static_cast<float>(p.y0 / height * 2.0 - 1.0);
      const float b = static_cast<float>(p.y1 / height * 2.0 - 1.0);
      const float v0 = y_invert ? 1.0f - item.v0 : item.v0;
      const float v1 = y_invert ? 1.0f - item.v1 : item.v1;
      const float verts[16] = {
          l, t, item.u0, v0, r, t, item.u1, v0,
          l, b, item.u0, v1, r, b, item.u1, v1,
      };
      glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STREAM_DRAW);
      glBindTexture(GL_TEXTURE_2D, tex);
      glUniform1f(u_swizzle_, swizzle);
      glUniform1f(u_opaque_, opaque);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
  }
  glDisable(GL_SCISSOR_TEST);
  glDisableVertexAttribArray(static_cast<GLuint>(a_pos_));
  glDisableVertexAttribArray(static_cast<GLuint>(a_uv_));
  glBindTexture(GL_TEXTURE_2D, 0);
}

void Renderer::Capture(const std::string& path, const Output& out) {
  const int width = out.w, height = out.h;
  glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out.tex, 0);
  std::vector<uint8_t> rgba(static_cast<size_t>(width) * height * 4);
  glPixelStorei(GL_PACK_ALIGNMENT, 4);
  glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
  cairo_surface_t* surface =
      cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
  uint8_t* dst = cairo_image_surface_get_data(surface);
  const int stride = cairo_image_surface_get_stride(surface);
  for (int y = 0; y < height; y++) {
    const uint8_t* src = &rgba[static_cast<size_t>(y) * width * 4];
    auto* row = reinterpret_cast<uint32_t*>(dst + static_cast<size_t>(y) * stride);
    for (int x = 0; x < width; x++) {
      const uint8_t* p = src + x * 4;
      row[x] = (static_cast<uint32_t>(p[3]) << 24) | (static_cast<uint32_t>(p[0]) << 16) |
               (static_cast<uint32_t>(p[1]) << 8) | p[2];
    }
  }
  cairo_surface_mark_dirty(surface);
  cairo_status_t status = cairo_surface_write_to_png(surface, path.c_str());
  cairo_surface_destroy(surface);
  if (status != CAIRO_STATUS_SUCCESS) {
    g_warning("[wayland_native_view] capture to %s failed: %s", path.c_str(),
              cairo_status_to_string(status));
  } else {
    g_message("[wayland_native_view] captured %dx%d frame to %s", width, height, path.c_str());
  }
}

bool Renderer::RenderPending() {
  if (!EnsureProgram()) return false;
  DrainGraveyard();

  // Neither shown nor ready, so Populate cannot touch it; prefer the least stale output.
  int target = -1;
  {
    std::lock_guard<std::mutex> lock(frame_mu_);
    for (int i = 0; i < kOutputCount; ++i) {
      if (i == shown_ || i == ready_) continue;
      if (target < 0 || outputs_[i].seq > outputs_[target].seq) target = i;
    }
  }
  std::shared_ptr<const Snapshot> snap;
  std::string capture;
  DamageRegion damage;
  bool draw;
  {
    std::lock_guard<std::mutex> lock(bridge_->mu);
    snap = bridge_->snapshot;
    capture.swap(bridge_->capture_path);
    draw = !drawn_any_ || (snap ? snap->seq : 0) != drawn_seq_;
    if (draw) {
      damage = bridge_->pending_damage[target];
      bridge_->pending_damage[target].Clear();
    }
  }
  if (!draw) {
    if (!capture.empty() && latest_ >= 0) Capture(capture, outputs_[latest_]);
    return true;
  }

  const EglProcs& egl = GetEglProcs();
  Output& out = outputs_[target];
  EGLSyncKHR released;
  {
    std::lock_guard<std::mutex> lock(frame_mu_);
    released = out.released;
    out.released = EGL_NO_SYNC_KHR;
  }
  if (released != EGL_NO_SYNC_KHR) {
    egl.wait_sync(display_, released, 0);
    egl.destroy_sync(display_, released);
  }
  const uint64_t seq = snap ? snap->seq : 0;
  if (!EnsureOutput(out, snap ? std::max(1, snap->out_w) : 1,
                    snap ? std::max(1, snap->out_h) : 1)) {
    return false;
  }
  if (snap) {
    Render(*snap, damage, out);
  } else {
    Render(Snapshot(), damage, out);
  }
  out.seq = seq;
  drawn_any_ = true;
  drawn_seq_ = seq;
  latest_ = target;
  if (!capture.empty()) Capture(capture, out);

  // Flutter waits on this fence before sampling; without fences, finish here instead.
  EGLSyncKHR rendered = EGL_NO_SYNC_KHR;
  if (egl.create_sync != nullptr && egl.wait_sync != nullptr && egl.destroy_sync != nullptr) {
    rendered = egl.create_sync(display_, EGL_SYNC_FENCE_KHR, nullptr);
  }
  glFlush();
  if (rendered == EGL_NO_SYNC_KHR) glFinish();
  EGLSyncKHR superseded = EGL_NO_SYNC_KHR;
  bool notify;
  {
    std::lock_guard<std::mutex> lock(frame_mu_);
    // A ready frame Flutter never took becomes free again.
    if (ready_ >= 0) {
      superseded = outputs_[ready_].rendered;
      outputs_[ready_].rendered = EGL_NO_SYNC_KHR;
    }
    out.rendered = rendered;
    ready_ = target;
    notify = missed_;
    missed_ = false;
  }
  frame_cv_.notify_all();
  if (superseded != EGL_NO_SYNC_KHR) egl.destroy_sync(display_, superseded);
  // Publication already asked Flutter for a frame; ask again only if it came too early.
  if (notify) bridge_->NotifyRendered();
  return true;
}

void Renderer::ImportOutput(Import& import, EGLImageKHR image, uint64_t image_gen) {
  // Flutter's renderer caches its GL state: leave the texture binding as it was.
  GLint bound = 0;
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
  if (import.tex != 0) glDeleteTextures(1, &import.tex);
  glGenTextures(1, &import.tex);
  glBindTexture(GL_TEXTURE_2D, import.tex);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, static_cast<GLeglImageOES>(image));
  glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(bound));
  import.image_gen = image_gen;
}

void Renderer::ReleaseImports() {
  std::vector<GLuint> names;
  for (Import& import : imports_) {
    if (import.tex != 0) names.push_back(import.tex);
    import = Import();
  }
  if (names.empty()) return;
  if (eglGetCurrentContext() == flutter_) {
    glDeleteTextures(static_cast<GLsizei>(names.size()), names.data());
    return;
  }
  std::lock_guard<std::mutex> lock(g_orphans_mu);
  for (GLuint name : names) g_orphans.emplace_back(flutter_, name);
}

gboolean Renderer::Populate(uint32_t* target, uint32_t* name, uint32_t* width,
                            uint32_t* height, GError** error) {
  const EGLDisplay display = eglGetCurrentDisplay();
  const EGLContext current = eglGetCurrentContext();
  if (current == EGL_NO_CONTEXT) {
    if (!warned_) {
      g_warning("[wayland_native_view] Flutter's renderer has no current EGL context; "
               "wayland_native_view needs the OpenGL (EGL) renderer");
      warned_ = true;
    }
    g_set_error(error, g_quark_from_static_string("wayland_native_view"), 1,
                "no EGL context");
    return FALSE;
  }
  const bool existed = context_ != EGL_NO_CONTEXT;
  if (!failed_ && !EnsureContext(display, current)) {
    if (existed && !warned_) {
      g_warning("[wayland_native_view] Flutter's EGL display changed; "
                "recreate the compositor and texture");
    }
    warned_ = true;
    if (!existed) Fail();
    g_set_error_literal(error, g_quark_from_static_string("wayland_native_view"), 2,
                        existed ? "EGL display changed; recreate the compositor and texture"
                                : "could not create the render EGL context");
    return FALSE;
  }
  if (current != flutter_) {
    // Names imported into Flutter's previous context are not visible in this one.
    ReleaseImports();
    flutter_ = current;
    if (!epoxy_has_gl_extension("GL_OES_EGL_image")) {
      g_warning("[wayland_native_view] Flutter's GL context lacks GL_OES_EGL_image");
      Fail();
    }
  }
  DeleteOrphans(current);

  const EglProcs& egl = GetEglProcs();
  const bool fences =
      egl.create_sync != nullptr && egl.wait_sync != nullptr && egl.destroy_sync != nullptr;
  EGLSyncKHR rendered = EGL_NO_SYNC_KHR;
  bool released = false;
  int index = -1;
  EGLImageKHR image = EGL_NO_IMAGE_KHR;
  uint64_t image_gen = 0;
  int w = 0, h = 0;
  uint64_t seq = 0;
  if (!fences && shown_ >= 0) {
    // Without fences, Flutter must finish sampling the shown output before it is redrawn.
    bool swap;
    {
      std::lock_guard<std::mutex> lock(frame_mu_);
      swap = ready_ >= 0;
    }
    if (swap) glFinish();
  }
  {
    std::unique_lock<std::mutex> lock(frame_mu_);
    if (shown_ < 0 && threaded_) {
      // Only the very first frame waits, while the render thread starts up.
      frame_cv_.wait_for(lock, std::chrono::seconds(1),
                         [&] { return ready_ >= 0 || failed_.load(); });
    }
    if (failed_) {
      g_set_error(error, g_quark_from_static_string("wayland_native_view"), 4,
                  "GL setup failed");
      return FALSE;
    }
    if (ready_ >= 0) {
      // Flutter's commands so far may still sample the output it showed until now.
      if (shown_ >= 0 && fences) {
        outputs_[shown_].released = egl.create_sync(display_, EGL_SYNC_FENCE_KHR, nullptr);
        released = outputs_[shown_].released != EGL_NO_SYNC_KHR;
      }
      shown_ = ready_;
      ready_ = -1;
      rendered = outputs_[shown_].rendered;
      outputs_[shown_].rendered = EGL_NO_SYNC_KHR;
    }
    if (shown_ >= 0) {
      index = shown_;
      image = outputs_[shown_].image;
      image_gen = outputs_[shown_].image_gen;
      w = outputs_[shown_].w;
      h = outputs_[shown_].h;
      seq = outputs_[shown_].seq;
    }
    // Still drawing what Flutter came for: have it come back when that frame is finished.
    if (seq < bridge_->snapshot_seq.load()) missed_ = true;
  }
  // Another context waits on the release fence, so it must reach the GPU.
  if (released) glFlush();
  if (rendered != EGL_NO_SYNC_KHR) {
    egl.wait_sync(display_, rendered, 0);
    egl.destroy_sync(display_, rendered);
  }
  if (index < 0) {
    g_set_error(error, g_quark_from_static_string("wayland_native_view"), 5,
                "no frame rendered yet");
    return FALSE;
  }
  Import& import = imports_[index];
  if (import.image_gen != image_gen) ImportOutput(import, image, image_gen);
  if (seq != 0) bridge_->NotifyPresented(seq);
  *target = GL_TEXTURE_2D;
  *name = import.tex;
  *width = static_cast<uint32_t>(w);
  *height = static_cast<uint32_t>(h);
  return TRUE;
}

}  // namespace wnv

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
