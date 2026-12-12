import 'dart:io';

import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:wayland_native_view/wayland_native_view.dart';

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();
  // The controller refuses to start anywhere but Linux.
  final String? skip = Platform.isLinux ? null : 'Linux only';

  const channel = MethodChannel('wayland_native_view');
  final messenger = TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger;
  final calls = <MethodCall>[];

  setUp(() {
    calls.clear();
    messenger.setMockMethodCallHandler(channel, (MethodCall call) async {
      calls.add(call);
      if (call.method == 'create') {
        return <String, Object?>{
          'viewId': 1,
          'textureId': 7,
          'socketName': 'wnv-test-1',
          'socketPath': '/run/user/1000/wnv-test-1',
          'dmabuf': true,
        };
      }
      return null;
    });
  });

  tearDown(() => messenger.setMockMethodCallHandler(channel, null));

  Future<void> sendEvent(Map<String, Object?> args) async {
    await messenger.handlePlatformMessage(
      channel.name,
      channel.codec.encodeMethodCall(MethodCall('onEvent', args)),
      (_) {},
    );
  }

  test('create returns a controller describing the nested compositor', () async {
    final controller = await WaylandNativeViewController.create(
      keyboard: const WaylandKeyboardConfig(layout: 'de'),
    );
    addTearDown(controller.dispose);

    expect(controller.viewId, 1);
    expect(controller.textureId, 7);
    expect(controller.socketName, 'wnv-test-1');
    expect(controller.dmabufEnabled, isTrue);
    final create = calls.single;
    expect(create.method, 'create');
    expect((create.arguments as Map<Object?, Object?>)['xkbLayout'], 'de');
    expect((create.arguments as Map<Object?, Object?>)['shareClipboard'], isTrue);
  }, skip: skip);

  test('clipboard sharing can be turned off', () async {
    final controller = await WaylandNativeViewController.create(shareClipboard: false);
    addTearDown(controller.dispose);

    expect((calls.single.arguments as Map<Object?, Object?>)['shareClipboard'], isFalse);
  }, skip: skip);

  test('clientEnvironment points clients at the nested compositor', () async {
    final controller = await WaylandNativeViewController.create();
    addTearDown(controller.dispose);

    final env = controller.clientEnvironment(<String, String>{'FOO': 'bar'});
    expect(env['WAYLAND_DISPLAY'], 'wnv-test-1');
    expect(env['GDK_BACKEND'], 'wayland');
    expect(env.containsKey('DISPLAY'), isFalse);
    expect(env['FOO'], 'bar');
  }, skip: skip);

  test('clientEnvironment adds the input method the native side found', () async {
    messenger.setMockMethodCallHandler(channel, (MethodCall call) async {
      calls.add(call);
      if (call.method == 'create') {
        return <String, Object?>{
          'viewId': 2,
          'textureId': 8,
          'socketName': 'wnv-test-2',
          'socketPath': '/run/user/1000/wnv-test-2',
          'inputMethodEnvironment': <String, Object?>{
            'GTK_IM_MODULE': 'ibus',
            'IBUS_USE_PORTAL': '1',
          },
        };
      }
      return null;
    });
    final controller = await WaylandNativeViewController.create();
    addTearDown(controller.dispose);

    expect(controller.inputMethodEnvironment, <String, String>{
      'GTK_IM_MODULE': 'ibus',
      'IBUS_USE_PORTAL': '1',
    });
    expect(controller.clientEnvironment()['GTK_IM_MODULE'], 'ibus');
    expect(controller.clientEnvironment()['IBUS_USE_PORTAL'], '1');
    expect(
      controller.clientEnvironment(<String, String>{'GTK_IM_MODULE': 'simple'})['GTK_IM_MODULE'],
      'simple',
    );
  }, skip: skip);

  test('the passthrough switch reaches the native side once per change', () async {
    final controller = await WaylandNativeViewController.create();
    addTearDown(controller.dispose);
    calls.clear();

    await controller.setInputPassthrough(false);
    await controller.setInputPassthrough(false);
    expect(controller.inputPassthrough, isFalse);
    expect(controller.inputPassthroughListenable.value, isFalse);
    await controller.setInputPassthrough(true);

    expect(calls.map((MethodCall c) => c.method), <String>['setInputEnabled', 'setInputEnabled']);
    expect(calls.map((MethodCall c) => (c.arguments as Map<Object?, Object?>)['enabled']), <bool>[
      false,
      true,
    ]);
  }, skip: skip);

  test('input and focus bypass the method channel and tolerate a missing plugin', () async {
    final controller = await WaylandNativeViewController.create();
    addTearDown(controller.dispose);
    calls.clear();

    // Under `flutter test` the plugin library is absent, so the FFI calls are dropped.
    controller
      ..sendPointer(1, 10, 20, 1, 3)
      ..sendScroll(10, 20, 0, 40, 4)
      ..sendKey(30, true, 5)
      ..sendTouch(0, 1, 10, 20, 6);
    await controller.setFocus(true, <int>[30]);

    expect(calls, isEmpty);
  }, skip: skip);

  test('toplevel events update the controller state', () async {
    final controller = await WaylandNativeViewController.create();
    addTearDown(controller.dispose);
    final events = <WaylandViewEvent>[];
    final sub = controller.events.listen(events.add);
    addTearDown(sub.cancel);

    await sendEvent(<String, Object?>{
      'viewId': 1,
      'type': 'toplevelMapped',
      'pid': 42,
      'toplevelId': 3,
      'title': 'Browser',
      'appId': 'org.example.Browser',
      'width': 800,
      'height': 600,
    });
    expect(controller.toplevel.value?.title, 'Browser');
    expect(controller.toplevel.value?.size, const Size(800, 600));

    await sendEvent(<String, Object?>{
      'viewId': 1,
      'type': 'toplevelUnmapped',
      'pid': 42,
      'toplevelId': 3,
    });
    expect(controller.toplevel.value, isNull);
    await pumpEventQueue();
    expect(events, hasLength(2));
    expect(events.first, isA<WaylandToplevelMapped>());
    expect(events.last, isA<WaylandToplevelUnmapped>());
  }, skip: skip);

  test('fullscreen requests are reported as toplevel changes', () async {
    final controller = await WaylandNativeViewController.create();
    addTearDown(controller.dispose);
    final events = <WaylandViewEvent>[];
    final sub = controller.events.listen(events.add);
    addTearDown(sub.cancel);

    Map<String, Object?> event(String type, bool fullscreen) => <String, Object?>{
      'viewId': 1,
      'type': type,
      'pid': 42,
      'toplevelId': 3,
      'title': 'Video',
      'appId': 'org.example.Video',
      'width': 800,
      'height': 600,
      'fullscreen': fullscreen,
    };
    await sendEvent(event('toplevelMapped', false));
    expect(controller.toplevel.value?.fullscreen, isFalse);

    await sendEvent(event('toplevelFullscreen', true));
    expect(controller.toplevel.value?.fullscreen, isTrue);
    await sendEvent(event('toplevelFullscreen', false));
    expect(controller.toplevel.value?.fullscreen, isFalse);

    await pumpEventQueue();
    expect(events, hasLength(3));
    expect(events[1], isA<WaylandToplevelChanged>());
    expect((events[1] as WaylandToplevelChanged).toplevel.fullscreen, isTrue);
  }, skip: skip);
}
