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

```
 Flutter app process
 ┌──────────────────────────────────────────────────────────────────────┐
 │  Dart: WaylandNativeView ── Texture(textureId)                         │
 │          │ pointer/keys          ▲ frames                              │
 │  ────────┼───────────────────────┼──────────────────────────────────── │
 │  C++:    ▼                       │                                     │
 │   nested compositor (libwayland-server, GLib main loop)                │
 │     wl_compositor/subcompositor, xdg_shell, wl_seat, wl_shm,           │
 │     zwp_linux_dmabuf_v1, wp_viewporter, wl_data_device,                │
 │     xdg-decoration (SSD)                                               │
 │          │ snapshot of surfaces  ──▶ FlTextureGL (raster thread,       │
 │          │                          shared EGL context, FBO composite) │
 └──────────┼─────────────────────────────────────────────────────────────┘
            │ $XDG_RUNTIME_DIR/wnv-<pid>-<n>
            ▼
   embedded client  (WAYLAND_DISPLAY=wnv-<pid>-<n>)
```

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
  * `wl_shm` buffers in ARGB/XRGB/ABGR/XBGR, copied on commit with damage
    tracking.
  * `zwp_linux_dmabuf_v1` v4 with feedback, imported zero-copy as EGLImages.
    Multi-plane and modifier formats work, for example Intel CCS.
  * Subsurfaces, xdg popups (menus, `<select>` dropdowns) and dialogs.
  * HiDPI: the output scale follows the Flutter view's device pixel ratio
    (`wl_output.scale`, `preferred_buffer_scale`).
  * Frame callbacks are paced by Flutter's raster thread, so clients render
    only when Flutter presents.
* **Window management**
  * Window policy, as in kiosk compositors such as cage:
    * Every toplevel without a parent is an application window. It is told it
      is maximized (or fullscreen) at the widget's size and follows layout
      changes.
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
  * Keyboard: xkb keymap, modifiers, layout configurable. The client handles
    key repeat.
  * Client cursors (`wl_pointer.set_cursor`) are applied to the Flutter window,
    HiDPI-aware.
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
  compositor.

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
`xdg-decoration`, KDE `server-decoration`) are vendored in
`linux/protocols/`. `wayland-protocols` is not needed.

* Flutter must use its OpenGL renderer, which is the default on Linux.
  `FLUTTER_LINUX_RENDERER=software` is not supported, because frames are
  handed over as GL textures.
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
| `create({windowMode, keyboard, socketName, background, inputPassthrough, enableDmabuf})` | Starts a nested compositor and registers its texture. |
| `socketName`, `socketPath` | The Wayland socket clients connect to. |
| `clientEnvironment([overrides])` | Environment for a client: sets `WAYLAND_DISPLAY`, removes `DISPLAY`, sets the toolkit backend variables. |
| `launch(exe, args, {environment, workingDirectory, mode})` | Starts a client with that environment. Its output goes to the app's stdout/stderr unless `mode` is `ProcessStartMode.normal` (then read both streams). Processes are killed on `dispose()`. |
| `events` | Stream of `WaylandClientConnected/Disconnected` and `WaylandToplevelMapped/Unmapped/Changed`. |
| `toplevel` | `ValueNotifier<WaylandToplevel?>`: the main window (title, app id, pid, size). |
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

```
flutter test                                       # unit tests (package root)
cd example && flutter test integration_test -d linux
```

The integration test covers clicks, the right button, typing, the wheel, the
pointer position, disabled passthrough (nothing may leak), re-enabling, and
resizing. It needs `python3-gi` and WebKit2GTK 4.1.

For remote debugging, `WNV_DEBUG_HOOKS=1` makes the example respond to
`SIGUSR1` (write `/tmp/wnv_view.png` and `/tmp/wnv_comp.png`) and `SIGUSR2`
(replay `/tmp/wnv_cmd.txt` input scripts). `WNV_DEBUG=1` logs client cursor
changes.

## Limitations

* No input-method/text-input protocol (`zwp_text_input_v3`). Composed input
  (CJK IMEs) does not reach the client. Plain xkb typing works.
* Drag-and-drop is cancelled. The clipboard is not bridged to the host
  session; it works only between clients in the same nest.
* One output per view. Clients cannot position their own windows. Popups are
  constrained to the view.
* No `wp_viewporter`, `wp_fractional_scale`, `xdg_activation`,
  `pointer-constraints` or `relative-pointer`. Games that lock the pointer
  will not work.
* No Xwayland: X11-only apps cannot be embedded.
* Only Linux is supported.

## How it works (for contributors)

* `linux/wnv_compositor.cc`: display, GLib `GSource` integration, surfaces,
  regions, subsurfaces, outputs, scene snapshots, frame pacing, and cleanup of
  stale sockets.
* `linux/wnv_xdg_shell.cc`: xdg_wm_base, toplevels, popups, the positioner
  and decorations.
* `linux/wnv_seat.cc`: pointer, keyboard (xkbcommon), touch, cursors,
  focus, popup grabs and the passthrough gate.
* `linux/wnv_viewporter.cc`: wp_viewporter (surface crop and scale).
* `linux/wnv_dmabuf.cc`: linux-dmabuf v4, the format table, and EGL queries.
  EGL extension functions are resolved by hand because libepoxy checks them
  against the current display.
* `linux/wnv_renderer.cc`: an `FlTextureGL` that composites the latest
  snapshot into ping-pong FBO textures. It runs on Flutter's raster thread in
  a private shared EGL context and is fenced with `EGL_KHR_fence_sync`.
* `linux/wayland_native_view_plugin.cc`: method channel, the input message
  channel and the cursor bridge.
* `lib/src/`: controller, widget, and the reverse of Flutter's
  `kLinuxToPhysicalKey` (physical key to evdev code).

## Contributing

Issues and pull requests are welcome at
[github.com/Predidit/wayland_native_view](https://github.com/Predidit/wayland_native_view).
Please run `dart format .`, `flutter analyze`, `flutter test` and the
integration test (on a Linux desktop) before sending a change.

## License

MIT, see [LICENSE](https://github.com/Predidit/wayland_native_view/blob/main/LICENSE).

The Wayland protocol descriptions in `linux/protocols/` are third-party files,
distributed under their own licenses as stated in each file:

| File | Origin | License |
| --- | --- | --- |
| `xdg-shell.xml` | wayland-protocols | MIT (Expat) |
| `linux-dmabuf-v1.xml` | wayland-protocols | MIT (Expat) |
| `viewporter.xml` | wayland-protocols | MIT (Expat) |
| `xdg-decoration-unstable-v1.xml` | wayland-protocols | MIT (Expat) |
| `server-decoration.xml` | KDE plasma-wayland-protocols | LGPL-2.1-or-later |
