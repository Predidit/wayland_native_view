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
