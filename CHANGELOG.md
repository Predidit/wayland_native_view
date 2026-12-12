## 0.0.6

* Grant `xdg_toplevel.set_fullscreen` to application windows: they are
  configured fullscreen at the view's size instead of being ignored, which
  left WebKit and video players waiting for a state change that never came.
  `WaylandToplevel.fullscreen` and a `WaylandToplevelChanged` event report it.
* Bridge text between the nested clipboard and the host's
  (`create(shareClipboard: true)`, the default).
* `clientEnvironment()` selects the input method's D-Bus module (fcitx, or
  ibus through its portal) when the host leaves it to the toolkit, so CJK
  input methods work inside the view on GNOME's default setup.

## 0.0.5

* Add `wp_cursor_shape_v1`. Clients that name their cursor (GTK 4, GTK 3,
  mpv and other current toolkits) get the host's cursor theme at the host's
  cursor size, so the cursor looks the same inside and outside the view.
* Fix the cursor of GTK 4 apps such as GNOME Maps being shown nearly twice
  as large inside the view. Without cursor shapes, GTK 4 draws its built-in
  32 px cursors at 32 × 32 / cursor-size logical pixels (42 px instead of
  24 px).

## 0.0.4

* Composition moved off Flutter's raster thread to a dedicated render thread
  with its own EGL context, which shares no objects with Flutter's. Uploads
  and drawing no longer lengthen Flutter's frames, and Flutter always shows
  the newest finished frame. Frames are handed over as EGLImages, so EGL must
  offer `EGL_KHR_gl_texture_2D_image` and Flutter's context
  `GL_OES_EGL_image` (Mesa provides both).
* If Flutter replaces its EGL context, client textures are kept and only the
  output images are imported again. A change of EGL display is not supported.
* SHM clients: only damaged rectangles are copied and uploaded, and complex
  damage collapses to its bounding box instead of the whole buffer.
* Redraws are limited to damage, and opaque surfaces skip what they cover.
  Commits that change nothing visible no longer cause a redraw.
* Widget input reaches the compositor through `dart:ffi` instead of a
  message channel. Plain motion is flushed to clients once per main-loop
  iteration instead of once per event.

## 0.0.3

* Fix a crash of the host app (SIGFPE in GDK) as soon as the pointer
  entered a GTK 4 app such as GNOME Maps. GTK 4 shows its cursor at a
  non-integer scale through `wp_viewport`; such cursors are now resampled
  to the output scale, since GDK only takes integer cursor scales.
* `wl_surface.offset` is no longer reset by the following `attach`, and it
  moves the hotspot of pointer surfaces as the protocol requires.

## 0.0.2

* Add `wp_viewporter` (surface crop and scale). mpv requires it for its
  default `gpu-next` output; before, it fell back to its SDL renderer.
* Client cursors sized with a `wp_viewport` destination are shown at the
  right HiDPI scale.
* `launch()` now starts clients with `ProcessStartMode.inheritStdio` by
  default, so their output goes to the app's stdout/stderr. Before, the
  output pipes were never read, and a client that logged more than 64 KiB
  blocked. Pass `mode: ProcessStartMode.normal` to read the output yourself.

## 0.0.1

* Initial release.
* Nested Wayland compositor (libwayland-server) rendered into a Flutter
  `Texture` through `FlTextureGL`.
* Protocols:
  * `wl_compositor` v6 and `wl_subcompositor`
  * `wl_shm`
  * `zwp_linux_dmabuf_v1` v4
  * `xdg_wm_base` v5 (toplevels, popups, positioner)
  * `xdg-decoration` and KDE `server-decoration`
  * `wl_seat` v7 (pointer, keyboard, touch)
  * `wl_data_device_manager` v3 (clipboard only)
  * `wl_output` v4
* Pointer, scroll, trackpad, touch and keyboard passthrough, with a runtime
  switch (`setInputPassthrough`) and per-widget switches.
* Client cursors applied to the Flutter window.
* Clients are deactivated while the host window is not the active window.
* Window policy: every parentless toplevel fills the view; dialogs are
  centred above their parent.
* Example app embedding WebKitGTK and MiniBrowser, plus an integration test.
