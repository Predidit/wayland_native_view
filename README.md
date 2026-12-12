# wayland_native_view

[![pub package](https://img.shields.io/pub/v/wayland_native_view.svg)](https://pub.dev/packages/wayland_native_view)
[![CI](https://github.com/Predidit/wayland_native_view/actions/workflows/ci.yml/badge.svg)](https://github.com/Predidit/wayland_native_view/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](https://github.com/Predidit/wayland_native_view/blob/main/LICENSE)

A Linux-only Flutter plugin that embeds native Wayland applications in a
Flutter app, a "platform view" for Linux desktop.

It runs a small **nested Wayland compositor** inside the Flutter process. You
start any Wayland client (WebKitGTK, mpv, GNOME Maps, GTK/Qt apps,
MiniBrowser…) against that compositor's socket, and its windows are
composited into a **Flutter `Texture`**. Mouse, wheel/trackpad, touch and
keyboard input on the widget is forwarded to the client as real Wayland
input events. Passthrough can be switched off at runtime.

![WebKitGTK embedded in a Flutter Linux app, with a Flutter overlay on top](https://raw.githubusercontent.com/Predidit/wayland_native_view/main/doc/screenshot.png)

```text
Wayland clients      <--- socket ---->  GTK main thread:
Flutter widget input ---- dart:ffi --->  protocol state, input, SHM copies
                                                |
                                                | immutable snapshots
                                                v
                                         wnv-render thread, own EGL context:
                                         SHM upload, DMA-BUF import, composition
                                                |
                                                | EGLImages + GPU fences
                                                v
                                         Flutter raster thread -> Texture widget
```

Clients use `WAYLAND_DISPLAY=wnv-<pid>-<n>` to connect to the socket inside
`XDG_RUNTIME_DIR`; `controller.clientEnvironment()` supplies this environment.

### Why a nested compositor?

Wayland deliberately has no X11-style "reparent another app's window into
mine" (no `XEmbed`). The standard way to show another application's output
inside your own is to **be its compositor**: the embedding process hosts a
Wayland server that the client connects to. It then owns the client's buffers
and input focus, the same model as Weston's nested backend, WPE/Cog
embedding, and the GNOME/KDE compositors themselves. This plugin applies that
model to Flutter. The nested compositor's output is a GL texture, not a host
window, so Flutter widgets can overlap, clip, transform and animate it like any
other widget.

## Features

* **Rendering**
  * `wl_shm` buffers in ARGB/XRGB/ABGR/XBGR. Only damaged rectangles are
    copied and uploaded, and buffers are released as soon as they are copied.
  * `zwp_linux_dmabuf_v1` v4 with feedback, imported as EGLImages without a
    CPU copy.
  * Composition runs on its own thread and EGL context, which shares nothing
    with Flutter's, so uploads and drawing never lengthen Flutter's raster
    frames. Flutter always shows the newest finished frame.
  * Redraws are limited to damage; opaque surfaces skip what they cover.
  * Subsurfaces, xdg popups (menus, `<select>` dropdowns), dialogs and
    `wp_viewporter` crop and scale.
  * HiDPI: the output follows Flutter's device pixel ratio, and clients get an
    integer buffer scale (`wl_output.scale`, `preferred_buffer_scale`).
  * Frame callbacks follow Flutter's presentation, with a slow fallback while
    the view is not shown.
* **Window management**
  * Window policy, as in kiosk compositors such as cage:
    * Every toplevel without a parent is an application window. It is told it
      is maximized (or fullscreen) at the widget's size and follows layout
      changes.
    * An application window that asks for fullscreen (a video player, a web
      page's `requestFullscreen()`) is granted it at the widget's size, and
      the controller reports it (`WaylandToplevel.fullscreen`), so the app can
      enlarge the widget if it wants to.
    * Toplevels with a parent (`xdg_toplevel.set_parent`, i.e. GTK/Qt
      transient dialogs) keep their own size and are centred. If larger than
      the view, their title bar stays visible.
    * A newly shown window comes to the front and gets focus, and clicking a
      window raises it. Dialogs always stay above their parent.
    * With several applications in one view, the newest covers the others.
      The view is meant for one app at a time.
  * Server-side decorations are negotiated (`xdg-decoration`, KDE
    server-decoration), so GTK/Qt draw no shadows or CSD frames. Header bars
    that are part of the UI (MiniBrowser's) are kept.
* **Input**
  * Pointer: motion, buttons (left/right/middle/back/forward), implicit grab,
    enter/leave.
  * Scroll: wheel with `axis_discrete`, and trackpad pan as finger-source
    scrolling.
  * Touch.
  * Widget input reaches the compositor through synchronous `dart:ffi`
    calls, not a message channel.
  * Keyboard: xkb keymap, modifiers, layout configurable. The client handles
    key repeat.
  * Client cursors (`wl_pointer.set_cursor`) are applied to the Flutter window,
    HiDPI-aware. Cursor shapes (`wp_cursor_shape_v1`, which GTK 4 and other
    current toolkits prefer) are drawn from the host's cursor theme at the
    host's cursor size, so they match the cursor outside the view.
  * Popup grabs: a click outside a menu dismisses it.
  * Activation follows the desktop. A client is activated (`ACTIVATED`
    state, keyboard focus) only while the view has Flutter focus and the host
    window is the active window. Switching to another app deactivates it and
    closes its open menus, like a real window would.
* **Passthrough switch**
  * `controller.setInputPassthrough(false)` stops all input at the native
    level. It releases held buttons and keys, sends `leave` and drops focus.
  * The widget also stops hit-testing (`IgnorePointer`) and refuses focus, so
    Flutter widgets underneath receive the events instead.
  * Pointer and keyboard can also be disabled separately per widget.
* **Clipboard**: copy/paste works between clients inside the same nested
  compositor and, by default (`shareClipboard`), as text with the rest of the
  desktop: text copied in a client goes to the host clipboard, and host text
  is offered to clients.
* **Input methods**: clients talk to the host's input method framework over
  D-Bus. If the host leaves `GTK_IM_MODULE`/`QT_IM_MODULE` to the toolkit
  (GNOME's default), `clientEnvironment()` names the running framework
  (fcitx, or ibus through its portal), so CJK input works inside the view.

## Installation

```
flutter pub add wayland_native_view
```

The plugin is compiled from source when you build your Linux app, so a few
system development packages are needed (see below).

## Requirements

Runtime and build dependencies (Debian/Ubuntu package names; Arch/Manjaro and
Fedora have equivalents):

```
libwayland-dev libwayland-bin   # libwayland-server + wayland-scanner
libxkbcommon-dev libpixman-1-dev libepoxy-dev libegl-dev libgtk-3-dev
```

The protocol XMLs (`xdg-shell`, `linux-dmabuf-v1`, `viewporter`,
`cursor-shape-v1`, `tablet-unstable-v2`, `xdg-decoration`, KDE
`server-decoration`) are vendored in `linux/protocols/`. `wayland-protocols`
is not needed.

* Flutter must use its OpenGL renderer, which is the default on Linux.
  `FLUTTER_LINUX_RENDERER=software` is not supported, because frames are
  handed over as GL textures.
* EGL must offer `EGL_KHR_gl_texture_2D_image`, and Flutter's GL context
  `GL_OES_EGL_image`; Mesa drivers provide both.
* The host session can be Wayland or X11. The nested compositor only needs
  `XDG_RUNTIME_DIR`. dmabuf import needs a GPU render node. Without one, or
  with `WNV_DISABLE_DMABUF=1`, only `wl_shm` is offered.
* Clients must speak Wayland. Set `GDK_BACKEND=wayland`,
  `QT_QPA_PLATFORM=wayland` and so on; `clientEnvironment()` does this for
  you.

## Usage

```dart
import 'package:wayland_native_view/wayland_native_view.dart';

late final WaylandNativeViewController controller;

Future<void> start() async {
  controller = await WaylandNativeViewController.create(
    windowMode: WaylandWindowMode.maximized,
    keyboard: const WaylandKeyboardConfig(layout: 'us'),
  );
  // Spawns the client with WAYLAND_DISPLAY etc. pointing at the nest.
  await controller.launch('python3', ['webkit_client.py', 'https://flutter.dev']);
  // or: Process.start(exe, args, environment: controller.clientEnvironment(),
  //                   includeParentEnvironment: false);
}

@override
Widget build(BuildContext context) {
  return WaylandNativeView(
    controller: controller,
    autofocus: true,
    // inputPassthrough: false,      // per-widget master switch
    // pointerPassthrough / keyboardPassthrough for finer control
  );
}

// Toggle at runtime (the native gate plus the widget's hit testing):
await controller.setInputPassthrough(false);
```

### `WaylandNativeViewController`

| Member | Description |
| --- | --- |
| `create({windowMode, keyboard, socketName, background, inputPassthrough, enableDmabuf, shareClipboard})` | Starts a nested compositor and registers its texture. `shareClipboard` (default `true`) bridges text copy/paste with the host. |
| `socketName`, `socketPath` | The Wayland socket clients connect to. |
| `clientEnvironment([overrides])` | Environment for a client: sets `WAYLAND_DISPLAY`, removes `DISPLAY`, sets the toolkit backend variables and `inputMethodEnvironment`. |
| `inputMethodEnvironment` | Input method variables found at creation (see Features). |
| `launch(exe, args, {environment, workingDirectory, mode})` | Starts a client with that environment. Its output goes to the app's stdout/stderr unless `mode` is `ProcessStartMode.normal` (then read both streams). Processes are killed on `dispose()`. |
| `events` | Stream of `WaylandClientConnected/Disconnected` and `WaylandToplevelMapped/Unmapped/Changed`. |
| `toplevel` | `ValueNotifier<WaylandToplevel?>`: the main window (title, app id, pid, size, fullscreen). |
| `toplevels` | All mapped toplevels. |
| `setInputPassthrough(bool)`, `inputPassthrough`, `inputPassthroughListenable` | The passthrough switch. |
| `closeWindows()` | Sends `xdg_toplevel.close` to every window. |
| `debugCaptureFrame(path)` | Writes the composited output to a PNG. |
| `dispose()` | Kills launched clients and destroys the compositor. |

### `WaylandNativeView`

| Parameter | Default | Description |
| --- | --- | --- |
| `controller` | required | |
| `inputPassthrough` | `true` | Per-widget master switch, combined with the controller's. |
| `pointerPassthrough` | `true` | Mouse, wheel, trackpad and touch. |
| `keyboardPassthrough` | `true` | Key events while focused. |
| `focusNode`, `autofocus` | | Keyboard focus. Focus moves the client's `wl_keyboard` focus. |
| `requestFocusOnPointerDown` | `true` | A click on the view focuses it. |
| `keyFilter` | `null` | Decide per key whether it goes to the client or stays in Flutter (for app shortcuts). |
| `filterQuality` | `low` | Used only if the texture ends up scaled. |

## Example and tests

`example/` is a small browser shell. It can embed:

* a WebKitGTK (webkit2gtk-4.1) window from a bundled Python script,
* WebKit's own `MiniBrowser`, or
* any command.

It has a toolbar switch for input passthrough and a Flutter overlay drawn on
top of the native content.

```
cd example
flutter run -d linux
# WNV_EXAMPLE_AUTOSTART=1 launches the client immediately,
# WNV_EXAMPLE_CLIENT=minibrowser|command and WNV_EXAMPLE_URL pick what to run.
```

The test page in the example writes its state into `document.title`, so input
delivery can be checked from Dart through `controller.toplevel`.

Run from the package root on Linux:

```sh
flutter analyze
flutter test
python3 test/native/run_tests.py
(cd example && flutter test integration_test -d linux)
(cd example && WNV_DISABLE_DMABUF=1 flutter test integration_test -d linux)
```

`test/native/run_tests.py` builds the example in debug mode and links the
plugin objects into native tests of compositor state, SHM uploads, rendering
and the render thread. It needs `clang++` (or `CXX`), `pkg-config` and Mesa's
surfaceless EGL; `LIBGL_ALWAYS_SOFTWARE=1` works without a GPU.

The integration tests drive a WebKitGTK client: input delivery, passthrough,
resizing, and the pixels Flutter shows. They need a Linux desktop,
`python3-gi` and WebKit2GTK 4.1. Run them with and without
`WNV_DISABLE_DMABUF=1`.

For remote debugging, `WNV_DEBUG_HOOKS=1` makes the example respond to
`SIGUSR1` (write `/tmp/wnv_view.png` and `/tmp/wnv_comp.png`) and `SIGUSR2`
(replay `/tmp/wnv_cmd.txt` input scripts). `WNV_DEBUG=1` logs client cursor
changes.

## Limitations

* No input-method/text-input protocol (`zwp_text_input_v3`). Composed input
  works through the framework's D-Bus module (fcitx, ibus), not through
  the compositor; candidate windows may be placed relative to the screen
  rather than the text cursor. Plain xkb typing always works.
* Drag-and-drop is cancelled. Only text is shared with the host clipboard
  (images and files stay inside the nest), and the primary selection is not
  bridged.
* One output per view. Clients cannot position their own windows. Popups are
  constrained to the view.
* No `wp_fractional_scale`, `xdg_activation`, `pointer-constraints` or
  `relative-pointer`. Games that lock the pointer will not work.
* Flutter's EGL display must not change while a view exists; a new context on
  the same display is fine.
* Flutter does not report when it releases a texture, so a disposed view's
  frames stay allocated until the next frame of any other view.
* No Xwayland: X11-only apps cannot be embedded.
* Only Linux is supported.

## Architecture (for contributors)

* **GTK main thread:** all Wayland state (surfaces, window policy, input, the
  scene used for hit-testing). A commit copies SHM damage into an immutable
  upload batch and publishes an immutable snapshot of the scene.
* **Render thread** (`wnv-render`): draws the newest snapshot with its own
  EGL context on Flutter's display. It rotates three output textures (shown,
  ready, drawing), so it never waits for Flutter, and keeps damage per output,
  so skipped snapshots lose nothing.
* **Flutter's raster thread:** takes the newest finished output. Outputs are
  exported as EGLImages and imported into Flutter's context once; GPU fences
  order the hand-offs in both directions without blocking a CPU thread.
* Publishing a snapshot marks the texture frame available at once. Frame
  callbacks and DMA-BUF releases follow presentation, back on the main thread.

| File | Responsibility |
| --- | --- |
| `linux/wnv_compositor.h` | Compositor API used by the plugin. |
| `linux/wnv_internal.h` | Main-thread protocol objects and state. |
| `linux/wnv_render_bridge.h` | What crosses to the render thread: snapshots, upload batches, damage. |
| `linux/wnv_compositor.cc` | Display and GLib integration, surfaces, SHM copies, publication, frame pacing. |
| `linux/wnv_xdg_shell.cc` | Toplevels, popups, positioners, decorations. |
| `linux/wnv_seat.cc` | Pointer, keyboard, touch, cursors, focus. |
| `linux/wnv_viewporter.cc` | `wp_viewporter`. |
| `linux/wnv_cursor_shape.cc` | `wp_cursor_shape_manager_v1`. |
| `linux/wnv_data_device.cc` | Clipboard inside the nested session, host selection reads and offers. |
| `linux/wnv_dmabuf.h` / `.cc` | linux-dmabuf protocol and EGL import. |
| `linux/wnv_renderer.h` / `.cc` | `FlTextureGL`, render thread and output hand-off. |
| `linux/wayland_native_view_plugin.cc` | Method channel, `dart:ffi` input, view lifecycle, GDK cursors. |
| `lib/src/` | Controller, widget, physical key to evdev mapping. |

## Contributing

Issues and pull requests are welcome at
[github.com/Predidit/wayland_native_view](https://github.com/Predidit/wayland_native_view).
Please run `dart format .` and the checks in
[Example and tests](#example-and-tests) before sending a change.

## License

MIT, see [LICENSE](https://github.com/Predidit/wayland_native_view/blob/main/LICENSE).

The Wayland protocol descriptions in `linux/protocols/` are third-party files,
distributed under their own licenses as stated in each file:

| File | Origin | License |
| --- | --- | --- |
| `xdg-shell.xml` | wayland-protocols | MIT (Expat) |
| `linux-dmabuf-v1.xml` | wayland-protocols | MIT (Expat) |
| `viewporter.xml` | wayland-protocols | MIT (Expat) |
| `cursor-shape-v1.xml` | wayland-protocols | MIT (Expat) |
| `tablet-unstable-v2.xml` | wayland-protocols | MIT (Expat) |
| `xdg-decoration-unstable-v1.xml` | wayland-protocols | MIT (Expat) |
| `server-decoration.xml` | KDE plasma-wayland-protocols | LGPL-2.1-or-later |
