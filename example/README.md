# wayland_native_view_example

A small browser shell that embeds WebKitGTK through `wayland_native_view`.

* **WebKitGTK (python)** runs a bundled GTK3 + WebKit2 4.1 script. It needs
  `python3-gi` and the `gir1.2-webkit2-4.1` typelib, or your distro's
  equivalents.
* **MiniBrowser** runs WebKit's own MiniBrowser from webkit2gtk-4.1.
* **Command** runs any Wayland client, for example `gnome-text-editor`.

The toolbar's *Input passthrough* switch toggles
`controller.setInputPassthrough`. The *Overlay* card is a Flutter widget
painted over the native content.

```
flutter run -d linux
flutter test integration_test -d linux
```

Environment knobs:

* `WNV_EXAMPLE_AUTOSTART=1`
* `WNV_EXAMPLE_CLIENT=minibrowser|command`
* `WNV_EXAMPLE_URL=...`
* `WNV_DEBUG_HOOKS=1`: signal-driven captures and input scripts, see
  `lib/debug_hooks.dart`.
