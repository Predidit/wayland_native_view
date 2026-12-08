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
