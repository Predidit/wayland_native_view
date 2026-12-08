// End-to-end test: embeds a WebKitGTK client in a WaylandNativeView and checks
// that pointer, wheel and keyboard input reach it, and that nothing does while
// passthrough is disabled.
//
// The test page mirrors its state into document.title, which the client
// copies to its xdg_toplevel title, which the controller reports back:
//   clicks=N;right=N;text=...;scroll=N;mouse=X,Y;focus=0|1
//
// Run on a Linux desktop with python3-gobject + WebKit2GTK 4.1 installed:
//   cd example && flutter test integration_test -d linux

import 'package:flutter/gestures.dart';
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
