// End-to-end tests: embed a WebKitGTK client in a WaylandNativeView and check
// that pointer, wheel and keyboard input reach it (and nothing does while
// passthrough is disabled), that rendering and resizing follow the view, and
// that the clipboard and fullscreen requests work across the nested display.
//
// The test page mirrors its state into document.title, which the client
// copies to its xdg_toplevel title, which the controller reports back:
//   clicks=N;right=N;text=...;scroll=N;mouse=X,Y;focus=0|1
//
// Run on a Linux desktop with python3-gobject + WebKit2GTK 4.1 installed:
//   cd example && flutter test integration_test -d linux

import 'dart:io';
import 'dart:ui' as ui;

import 'package:flutter/gestures.dart';
import 'package:flutter/rendering.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';
import 'package:material_ui/material_ui.dart';
import 'package:wayland_native_view/wayland_native_view.dart';
import 'package:wayland_native_view_example/webkit_client.dart';

const Size kViewSize = Size(800, 500);

Map<String, String> parseTitle(String? title) {
  final result = <String, String>{};
  for (final part in (title ?? '').split(';')) {
    final i = part.indexOf('=');
    if (i > 0) result[part.substring(0, i)] = part.substring(i + 1);
  }
  return result;
}

void main() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();

  late WaylandNativeViewController controller;
  late WebKitAssets assets;

  String? title() => controller.toplevel.value?.title;
  Map<String, String> state() => parseTitle(title());

  /// Pumps frames until [condition] holds, failing after [timeout].
  Future<void> waitFor(
    WidgetTester tester,
    bool Function() condition,
    String what, {
    Duration timeout = const Duration(seconds: 20),
  }) async {
    final deadline = DateTime.now().add(timeout);
    while (!condition()) {
      if (DateTime.now().isAfter(deadline)) {
        fail('timed out waiting for $what; title is "${title()}"');
      }
      await tester.pump(const Duration(milliseconds: 50));
    }
  }

  /// Lets input round-trip through the client without expecting a change.
  Future<void> settle(WidgetTester tester, [int ms = 800]) async {
    final end = DateTime.now().add(Duration(milliseconds: ms));
    while (DateTime.now().isBefore(end)) {
      await tester.pump(const Duration(milliseconds: 50));
    }
  }

  setUp(() async {
    assets = await WebKitAssets.write();
    controller = await WaylandNativeViewController.create();
  });

  tearDown(() async {
    await controller.dispose();
    assets.delete();
  });

  testWidgets('input reaches the embedded WebKitGTK client and can be disabled', (
    WidgetTester tester,
  ) async {
    final viewKey = GlobalKey();
    await tester.pumpWidget(
      MaterialApp(
        home: Scaffold(
          body: Align(
            alignment: Alignment.topLeft,
            child: SizedBox.fromSize(
              size: kViewSize,
              child: WaylandNativeView(key: viewKey, controller: controller, autofocus: true),
            ),
          ),
        ),
      ),
    );

    await controller.launch('python3', <String>[assets.clientScript, assets.testPage]);
    await waitFor(tester, () => title() == 'ready', 'the test page to load');
    expect(controller.toplevel.value!.size, kViewSize);

    final origin = tester.getTopLeft(find.byKey(viewKey));
    const device = 7;
    var pointer = 100;
    Offset position = origin + const Offset(200, 300);

    Future<void> moveTo(Offset local) async {
      position = origin + local;
      await tester.sendEventToBinding(
        PointerHoverEvent(
          kind: PointerDeviceKind.mouse,
          device: device,
          pointer: pointer,
          position: position,
        ),
      );
    }

    Future<void> click(Offset local, {int buttons = kPrimaryButton}) async {
      await moveTo(local);
      await tester.sendEventToBinding(
        PointerDownEvent(
          kind: PointerDeviceKind.mouse,
          device: device,
          pointer: ++pointer,
          position: position,
          buttons: buttons,
        ),
      );
      await tester.pump(const Duration(milliseconds: 30));
      await tester.sendEventToBinding(
        PointerUpEvent(
          kind: PointerDeviceKind.mouse,
          device: device,
          pointer: pointer,
          position: position,
        ),
      );
      await tester.pump();
    }

    Future<void> scroll(Offset local, double dy) async {
      await moveTo(local);
      await tester.sendEventToBinding(
        PointerScrollEvent(
          kind: PointerDeviceKind.mouse,
          device: device,
          position: position,
          scrollDelta: Offset(0, dy),
        ),
      );
    }

    Future<void> typeText(String text) async {
      for (final ch in text.split('')) {
        final key = LogicalKeyboardKey(ch.codeUnitAt(0));
        await tester.sendKeyEvent(key, platform: 'linux');
      }
    }

    // --- Pointer: motion is delivered at the right surface coordinates.
    await tester.sendEventToBinding(
      PointerAddedEvent(kind: PointerDeviceKind.mouse, device: device, position: position),
    );
    await moveTo(const Offset(400, 300));
    await click(const Offset(100, 60)); // "Click me"
    await waitFor(tester, () => state()['clicks'] == '1', 'the first click');
    expect(state()['mouse'], '100,60');

    // --- Right button.
    await click(const Offset(400, 300), buttons: kSecondaryButton);
    await waitFor(tester, () => state()['right'] == '1', 'the right click');

    for (var i = 0; i < 32; i++) {
      await moveTo(Offset(400 + i.toDouble(), 300));
    }
    await waitFor(tester, () => state()['mouse'] == '431,300', 'hover-only input flush');

    // --- Keyboard: focus the <input> and type.
    await click(const Offset(335, 60));
    await settle(tester, 200);
    await typeText('wayland');
    await waitFor(tester, () => state()['text'] == 'wayland', 'typed text');
    expect(state()['focus'], '1', reason: 'the focused view should activate the client');

    // --- Wheel.
    await scroll(const Offset(400, 300), 159); // three wheel notches
    await waitFor(tester, () => int.parse(state()['scroll'] ?? '0') > 0, 'scrolling');
    await settle(tester);
    final scrolled = state()['scroll'];

    // --- Passthrough disabled: nothing reaches the client.
    await controller.setInputPassthrough(false);
    await waitFor(tester, () => state()['focus'] == '0', 'the client to be deactivated');
    final before = title();
    await click(const Offset(100, 60));
    await click(const Offset(400, 300), buttons: kSecondaryButton);
    await typeText('x');
    await scroll(const Offset(400, 300), 159);
    await settle(tester, 1500);
    expect(title(), before, reason: 'input leaked through while passthrough was off');
    expect(state()['scroll'], scrolled);

    // --- Re-enabled: input flows again.
    await controller.setInputPassthrough(true);
    await tester.pump();
    await click(const Offset(100, 60));
    await waitFor(tester, () => state()['clicks'] == '2', 'a click after re-enabling');
  });

  testWidgets('opaque coverage, transparency and unmapping preserve the background', (
    WidgetTester tester,
  ) async {
    final boundaryKey = GlobalKey();
    await tester.pumpWidget(
      MaterialApp(
        home: SizedBox.expand(
          child: RepaintBoundary(
            key: boundaryKey,
            child: WaylandNativeView(controller: controller),
          ),
        ),
      ),
    );
    final commands = File('${assets.dir.path}/render-command');
    final script = File('${assets.dir.path}/render-client.py');
    await script.writeAsString(r'''
import sys
import cairo
import gi
gi.require_version('Gtk', '3.0')
gi.require_version('Gdk', '3.0')
gi.require_version('WebKit2', '4.1')
from gi.repository import Gdk, GLib, Gtk, WebKit2

windows = []
views = []
opaque = [True, True]
def region(index):
    win = windows[index]
    if win.get_window():
        w, h = win.get_size()
        win.get_window().set_opaque_region(
            cairo.Region(cairo.RectangleInt(0, 0, w, h)) if opaque[index] else None)
def load(index, color, title):
    views[index].load_html('<title>' + title + '</title><style>html,body{margin:0;'
        'width:100%;height:100%}body{background:' + color + '}</style>', 'file:///')
def window(index, color, title):
    win = Gtk.Window()
    win.set_visual(win.get_screen().get_rgba_visual())
    win.set_app_paintable(True)
    css = Gtk.CssProvider()
    css.load_from_data(b'window { background-color: transparent; }')
    win.get_style_context().add_provider(css, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
    view = WebKit2.WebView()
    view.set_background_color(Gdk.RGBA(0, 0, 0, 0))
    view.connect('notify::title', lambda v, _: win.set_title(v.get_title() or 'loading'))
    win.add(view)
    windows.append(win)
    views.append(view)
    win.connect('size-allocate', lambda *_: region(index))
    view.connect('load-changed', lambda *_: region(index))
    load(index, color, title)
    win.show_all()
window(0, '#ff0000', 'background-ready')
last = ''
def command():
    global last
    try:
        with open(sys.argv[1]) as f:
            current = f.read().strip()
    except FileNotFoundError:
        return True
    if current == last:
        return True
    last = current
    if current == 'cover':
        window(1, '#00ff00', 'cover-ready')
    elif current == 'background':
        load(0, '#0000ff', 'background-blue')
    elif current == 'transparent':
        opaque[1] = False
        region(1)
        load(1, 'rgba(255,0,0,0.5)', 'transparent-ready')
    elif current == 'unmap':
        windows[1].destroy()
    elif current in ('patch-top', 'patch-bottom'):
        top = current == 'patch-top'
        position = '5%' if top else '85%'
        color = '#ffff00' if top else '#00ffff'
        views[0].evaluate_javascript("var block = document.createElement('div');"
            "block.id='" + current + "';block.style='position:fixed;left:" + position +
            ";top:" + position + ";width:10%;height:10%;background:" + color +
            "';document.body.append(block);document.title='" + current + "';",
            -1, None, None, None, None, None)
    elif current == 'erase-top':
        views[0].evaluate_javascript("document.getElementById('patch-top').remove();"
            "document.title='erase-top';", -1, None, None, None, None, None)
    return True
GLib.timeout_add(20, command)
Gtk.main()
''');
    await controller.launch('python3', <String>[script.path, commands.path]);

    bool hasTitle(String value) => controller.toplevels.any((t) => t.title == value);

    /// Describes the first sampled pixel of [image] that differs from the expectation.
    Future<String?> mismatch(
      String label,
      ui.Image image,
      List<int> expected,
      List<int>? topLeft,
      List<int>? bottomRight,
    ) async {
      final pixels = (await image.toByteData(format: ui.ImageByteFormat.rawRgba))!;
      for (final point in <Offset>[
        const Offset(0.1, 0.1),
        const Offset(0.5, 0.5),
        const Offset(0.9, 0.9),
      ]) {
        final offset =
            ((image.height * point.dy).floor() * image.width + (image.width * point.dx).floor()) *
            4;
        final color = point.dx < 0.2
            ? topLeft ?? expected
            : point.dx > 0.8
            ? bottomRight ?? expected
            : expected;
        for (var channel = 0; channel < 4; channel++) {
          final value = pixels.getUint8(offset + channel);
          if ((value - color[channel]).abs() > 2) {
            return '$label at $point, channel $channel: $value, expected ${color[channel]}';
          }
        }
      }
      return null;
    }

    Future<void> checkColor(
      String name,
      List<int> expected, {
      List<int>? topLeft,
      List<int>? bottomRight,
    }) async {
      await settle(tester, 500);
      final capture = File('${assets.dir.path}/$name.png');
      await controller.debugCaptureFrame(capture.path);
      Uint8List? png;
      await waitFor(tester, () {
        if (!capture.existsSync()) return false;
        png = capture.readAsBytesSync();
        if (png!.length < 12) return false;
        // Capture is asynchronous; wait for the PNG's final IEND chunk.
        final data = ByteData.sublistView(png!);
        return data.getUint32(png!.length - 8) == 0x49454e44 &&
            data.getUint32(png!.length - 4) == 0xae426082;
      }, '$name capture');
      final codec = await ui.instantiateImageCodec(png!);
      final frame = await codec.getNextFrame();
      expect(await mismatch('$name capture', frame.image, expected, topLeft, bottomRight), isNull);
      frame.image.dispose();
      codec.dispose();
      // What Flutter itself samples through the EGLImage hand-off; it may take a frame or two.
      final boundary = boundaryKey.currentContext!.findRenderObject()! as RenderRepaintBoundary;
      String? flutterMismatch;
      final deadline = DateTime.now().add(const Duration(seconds: 5));
      do {
        await tester.pump(const Duration(milliseconds: 50));
        final composited = await boundary.toImage();
        flutterMismatch = await mismatch(
          '$name in Flutter',
          composited,
          expected,
          topLeft,
          bottomRight,
        );
        composited.dispose();
      } while (flutterMismatch != null && DateTime.now().isBefore(deadline));
      expect(flutterMismatch, isNull);
    }

    await waitFor(tester, () => hasTitle('background-ready'), 'background');
    await checkColor('background', <int>[255, 0, 0, 255]);
    await commands.writeAsString('cover');
    await waitFor(tester, () => hasTitle('cover-ready'), 'opaque cover');
    await checkColor('covered', <int>[0, 255, 0, 255]);
    await commands.writeAsString('background');
    await waitFor(tester, () => hasTitle('background-blue'), 'covered background update');
    await checkColor('still-covered', <int>[0, 255, 0, 255]);
    await commands.writeAsString('transparent');
    await waitFor(tester, () => hasTitle('transparent-ready'), 'transparent cover');
    await checkColor('transparent', <int>[128, 0, 127, 255]);
    await commands.writeAsString('unmap');
    await waitFor(tester, () => controller.toplevels.length == 1, 'cover to unmap');
    await checkColor('unmapped', <int>[0, 0, 255, 255]);
    await commands.writeAsString('patch-top');
    await waitFor(tester, () => hasTitle('patch-top'), 'top-left patch');
    await checkColor('patch-top', <int>[0, 0, 255, 255], topLeft: <int>[255, 255, 0, 255]);
    await commands.writeAsString('patch-bottom');
    await waitFor(tester, () => hasTitle('patch-bottom'), 'bottom-right patch');
    await checkColor(
      'patch-bottom',
      <int>[0, 0, 255, 255],
      topLeft: <int>[255, 255, 0, 255],
      bottomRight: <int>[0, 255, 255, 255],
    );
    await commands.writeAsString('erase-top');
    await waitFor(tester, () => hasTitle('erase-top'), 'top-left patch removal');
    await checkColor('erase-top', <int>[0, 0, 255, 255], bottomRight: <int>[0, 255, 255, 255]);
  });

  testWidgets('the clipboard is shared with the host and fullscreen requests are granted', (
    WidgetTester tester,
  ) async {
    final page = File('${assets.dir.path}/clipboard_page.html');
    await page.writeAsString(_kClipboardPageHtml);
    final viewKey = GlobalKey();
    await tester.pumpWidget(
      MaterialApp(
        home: Align(
          alignment: Alignment.topLeft,
          child: SizedBox.fromSize(
            size: kViewSize,
            child: WaylandNativeView(key: viewKey, controller: controller, autofocus: true),
          ),
        ),
      ),
    );
    await controller.launch('python3', <String>[assets.clientScript, page.uri.toString()]);
    await waitFor(tester, () => title() == 'ready', 'the test page to load');
    expect(controller.toplevel.value!.fullscreen, isFalse);

    final origin = tester.getTopLeft(find.byKey(viewKey));
    var pointer = 300;
    Future<void> click(Offset local) async {
      final position = origin + local;
      await tester.sendEventToBinding(
        PointerHoverEvent(kind: PointerDeviceKind.mouse, device: 9, position: position),
      );
      await tester.sendEventToBinding(
        PointerDownEvent(
          kind: PointerDeviceKind.mouse,
          device: 9,
          pointer: ++pointer,
          position: position,
          buttons: kPrimaryButton,
        ),
      );
      await tester.pump(const Duration(milliseconds: 30));
      await tester.sendEventToBinding(
        PointerUpEvent(
          kind: PointerDeviceKind.mouse,
          device: 9,
          pointer: pointer,
          position: position,
        ),
      );
      await tester.pump();
    }

    Future<void> control(LogicalKeyboardKey key) async {
      await tester.sendKeyDownEvent(LogicalKeyboardKey.controlLeft, platform: 'linux');
      await tester.sendKeyEvent(key, platform: 'linux');
      await tester.sendKeyUpEvent(LogicalKeyboardKey.controlLeft, platform: 'linux');
      await tester.pump(const Duration(milliseconds: 50));
    }

    Future<String?> hostText() async => (await Clipboard.getData(Clipboard.kTextPlain))?.text;

    // --- Nested -> host: copy the field's text inside the client.
    await click(const Offset(170, 40));
    await settle(tester, 200);
    await control(LogicalKeyboardKey.keyA);
    await control(LogicalKeyboardKey.keyC);
    final deadline = DateTime.now().add(const Duration(seconds: 10));
    while (await hostText() != 'copied inside') {
      if (DateTime.now().isAfter(deadline)) fail('host clipboard is "${await hostText()}"');
      await tester.pump(const Duration(milliseconds: 100));
    }

    // --- Host -> nested: paste what Flutter copied.
    await Clipboard.setData(const ClipboardData(text: 'copied in flutter'));
    await settle(tester, 300);
    await control(LogicalKeyboardKey.keyA);
    await control(LogicalKeyboardKey.keyV);
    await waitFor(tester, () => state()['text'] == 'copied in flutter', 'the pasted text');

    // --- Fullscreen: the page's request is granted at the view size and reported.
    await click(const Offset(120, 130));
    await waitFor(tester, () => state()['fs'] == '1', 'the page to enter fullscreen');
    await waitFor(tester, () => controller.toplevel.value!.fullscreen, 'the fullscreen state');
    expect(state()['size'], '${kViewSize.width.toInt()}x${kViewSize.height.toInt()}');
    await click(const Offset(120, 130));
    await waitFor(tester, () => state()['fs'] == '0', 'the page to leave fullscreen');
    await waitFor(
      tester,
      () => !controller.toplevel.value!.fullscreen,
      'the fullscreen state to clear',
    );
  });

  testWidgets('the client follows the view size', (WidgetTester tester) async {
    final size = ValueNotifier<Size>(const Size(640, 400));
    await tester.pumpWidget(
      MaterialApp(
        home: Align(
          alignment: Alignment.topLeft,
          child: ValueListenableBuilder<Size>(
            valueListenable: size,
            builder: (BuildContext context, Size s, Widget? _) => SizedBox.fromSize(
              size: s,
              child: WaylandNativeView(controller: controller),
            ),
          ),
        ),
      ),
    );
    await controller.launch('python3', <String>[assets.clientScript, assets.testPage]);
    await waitFor(tester, () => title() == 'ready', 'the test page to load');
    expect(controller.toplevel.value!.size, const Size(640, 400));

    size.value = const Size(500, 300);
    await waitFor(
      tester,
      () => controller.toplevel.value!.size == const Size(500, 300),
      'the client to resize',
    );
  });
}

/// A field holding "copied inside" and a button toggling fullscreen; mirrors its state into the
/// title as `text=...;fs=0|1;size=WxH`.
const String _kClipboardPageHtml = r'''
<!doctype html>
<html>
<head>
<meta charset="utf-8">
<title>ready</title>
<style>
  html, body { margin: 0; background: #263238; }
  #field { position: absolute; left: 20px; top: 20px; width: 300px; height: 40px; font-size: 20px; }
  #toggle { position: absolute; left: 20px; top: 100px; width: 200px; height: 60px; }
</style>
</head>
<body>
<input id="field" value="copied inside">
<button id="toggle">fullscreen</button>
<script>
  const state = { text: 'copied inside', fs: 0 };
  function sync() {
    document.title = 'text=' + state.text + ';fs=' + state.fs + ';size=' +
      window.innerWidth + 'x' + window.innerHeight;
  }
  document.getElementById('field').addEventListener('input', (e) => {
    state.text = e.target.value;
    sync();
  });
  document.getElementById('toggle').addEventListener('click', () => {
    if (document.fullscreenElement) document.exitFullscreen();
    else document.documentElement.requestFullscreen();
  });
  document.addEventListener('fullscreenchange', () => {
    state.fs = document.fullscreenElement ? 1 : 0;
    sync();
  });
</script>
</body>
</html>
''';
