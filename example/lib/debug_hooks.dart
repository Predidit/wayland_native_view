import 'dart:async';
import 'dart:io';
import 'dart:ui' as ui;

import 'package:flutter/gestures.dart';
import 'package:flutter/rendering.dart';
import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';
import 'package:wayland_native_view/wayland_native_view.dart';

/// Remote debugging aid, enabled with `WNV_DEBUG_HOOKS=1`.
///
/// * `kill -USR1 <pid>`: writes `/tmp/wnv_view.png` (the whole demo page as
///   Flutter renders it, texture included) and `/tmp/wnv_comp.png` (raw
///   compositor output).
/// * `kill -USR2 <pid>`: runs the commands in `/tmp/wnv_cmd.txt`, one per
///   line, through Flutter's normal pointer pipeline (hit testing included):
///     move X Y | click X Y | rclick X Y | down X Y | up X Y | scroll X Y DY
///     type TEXT | key NAME | passthrough on|off | inset N | wait MS | capture
///     launch python|minibrowser
///   Coordinates are relative to the WaylandNativeView.
class DebugHooks {
  DebugHooks(this.viewKey, this.boundaryKey, this.controller, {this.launch});

  /// Runs the demo's Launch action with the given client kind
  /// (`python` or `minibrowser`); used by the `launch` command.
  final Future<void> Function(String kind)? launch;
  final GlobalKey viewKey;
  final GlobalKey boundaryKey;
  final WaylandNativeViewController controller;
  final List<StreamSubscription<ProcessSignal>> _subs = <StreamSubscription<ProcessSignal>>[];

  /// Extra padding around the view, changed by the `inset N` command to
  /// exercise the resize path.
  static final ValueNotifier<double> inset = ValueNotifier<double>(0);
  int _pointer = 9000;
  int _buttons = 0;

  static bool get enabled => Platform.environment['WNV_DEBUG_HOOKS'] == '1';

  void start() {
    _subs.add(ProcessSignal.sigusr1.watch().listen((_) => capture()));
    _subs.add(ProcessSignal.sigusr2.watch().listen((_) => runScript()));
    stdout.writeln('[debug_hooks] ready, pid $pid');
  }

  void stop() {
    for (final s in _subs) {
      s.cancel();
    }
  }

  Future<void> capture() async {
    await controller.debugCaptureFrame('/tmp/wnv_comp.png');
    final boundary = boundaryKey.currentContext?.findRenderObject() as RenderRepaintBoundary?;
    if (boundary == null) return;
    final ratio = View.of(boundaryKey.currentContext!).devicePixelRatio;
    final ui.Image image = await boundary.toImage(pixelRatio: ratio);
    final data = await image.toByteData(format: ui.ImageByteFormat.png);
    if (data != null) {
      await File('/tmp/wnv_view.png').writeAsBytes(data.buffer.asUint8List());
    }
    stdout.writeln('[debug_hooks] captured');
  }

  Offset _global(double x, double y) {
    final box = viewKey.currentContext!.findRenderObject()! as RenderBox;
    return box.localToGlobal(Offset(x, y));
  }

  void _send(PointerEvent e) => GestureBinding.instance.handlePointerEvent(e);

  Future<void> runScript() async {
    final file = File('/tmp/wnv_cmd.txt');
    if (!file.existsSync()) return;
    for (final raw in await file.readAsLines()) {
      final line = raw.trim();
      if (line.isEmpty || line.startsWith('#')) continue;
      final p = line.split(RegExp(r'\s+'));
      double d(int i) => double.parse(p[i]);
      final now = Duration(milliseconds: DateTime.now().millisecondsSinceEpoch & 0x7fffffff);
      switch (p.first) {
        case 'move':
          _send(
            _buttons == 0
                ? PointerHoverEvent(
                    kind: PointerDeviceKind.mouse,
                    timeStamp: now,
                    position: _global(d(1), d(2)),
                    pointer: _pointer,
                  )
                : PointerMoveEvent(
                    kind: PointerDeviceKind.mouse,
                    timeStamp: now,
                    position: _global(d(1), d(2)),
                    pointer: _pointer,
                    buttons: _buttons,
                  ),
          );
        case 'down':
          _buttons = kPrimaryButton;
          _send(
            PointerDownEvent(
              kind: PointerDeviceKind.mouse,
              timeStamp: now,
              position: _global(d(1), d(2)),
              pointer: ++_pointer,
              buttons: _buttons,
            ),
          );
        case 'up':
          _buttons = 0;
          _send(
            PointerUpEvent(
              kind: PointerDeviceKind.mouse,
              timeStamp: now,
              position: _global(d(1), d(2)),
              pointer: _pointer,
            ),
          );
        case 'click':
        case 'rclick':
          final b = p.first == 'click' ? kPrimaryButton : kSecondaryButton;
          final pos = _global(d(1), d(2));
          _send(
            PointerHoverEvent(
              kind: PointerDeviceKind.mouse,
              timeStamp: now,
              position: pos,
              pointer: _pointer,
            ),
          );
          _send(
            PointerDownEvent(
              kind: PointerDeviceKind.mouse,
              timeStamp: now,
              position: pos,
              pointer: ++_pointer,
              buttons: b,
            ),
          );
          await Future<void>.delayed(const Duration(milliseconds: 60));
          _send(
            PointerUpEvent(
              kind: PointerDeviceKind.mouse,
              timeStamp: now,
              position: pos,
              pointer: _pointer,
            ),
          );
        case 'scroll':
          _send(
            PointerScrollEvent(
              timeStamp: now,
              position: _global(d(1), d(2)),
              scrollDelta: Offset(0, d(3)),
            ),
          );
        case 'type':
          for (final ch in line.substring(5).split('')) {
            final upper = ch != ch.toLowerCase();
            await _key(upper ? 'shift+${ch.toLowerCase()}' : ch);
          }
        case 'key':
          await _key(p[1]);
        case 'launch':
          await launch?.call(p.length > 1 ? p[1] : 'python');
        case 'inset':
          inset.value = d(1);
        case 'passthrough':
          await controller.setInputPassthrough(p[1] == 'on');
        case 'wait':
          await Future<void>.delayed(Duration(milliseconds: int.parse(p[1])));
        case 'capture':
          await capture();
      }
      await Future<void>.delayed(const Duration(milliseconds: 30));
    }
    stdout.writeln('[debug_hooks] script done, title="${controller.toplevel.value?.title}"');
  }

  static final Map<String, PhysicalKeyboardKey> _named = <String, PhysicalKeyboardKey>{
    'enter': PhysicalKeyboardKey.enter,
    'backspace': PhysicalKeyboardKey.backspace,
    'tab': PhysicalKeyboardKey.tab,
    'escape': PhysicalKeyboardKey.escape,
    'down': PhysicalKeyboardKey.arrowDown,
    'up': PhysicalKeyboardKey.arrowUp,
    ' ': PhysicalKeyboardKey.space,
  };

  static const Map<String, PhysicalKeyboardKey> _modifiers = <String, PhysicalKeyboardKey>{
    'shift': PhysicalKeyboardKey.shiftLeft,
    'ctrl': PhysicalKeyboardKey.controlLeft,
    'alt': PhysicalKeyboardKey.altLeft,
  };

  static PhysicalKeyboardKey? _physical(String name) {
    final named = _named[name] ?? _modifiers[name];
    if (named != null || name.length != 1) return named;
    final c = name.toLowerCase().codeUnitAt(0);
    if (c >= 0x61 && c <= 0x7a) return PhysicalKeyboardKey(0x00070004 + (c - 0x61));
    if (c >= 0x31 && c <= 0x39) return PhysicalKeyboardKey(0x0007001e + (c - 0x31));
    if (c == 0x30) return PhysicalKeyboardKey.digit0;
    return null;
  }

  /// Presses NAME, or a chord such as `ctrl+a` / `shift+y`, by calling the
  /// focused node's key handler (the WaylandNativeView's Focus).
  Future<void> _key(String name) async {
    final keys = <PhysicalKeyboardKey>[];
    for (final part in name == '+' ? <String>['+'] : name.split('+')) {
      final k = _physical(part);
      if (k == null) return;
      keys.add(k);
    }
    final node = FocusManager.instance.primaryFocus;
    final handler = node?.onKeyEvent;
    if (node == null || handler == null) {
      stdout.writeln('[debug_hooks] no focused key handler');
      return;
    }
    const logical = LogicalKeyboardKey(0x00000000061);
    final ts = Duration(milliseconds: DateTime.now().millisecondsSinceEpoch & 0x7fffffff);
    for (final k in keys) {
      handler(node, KeyDownEvent(physicalKey: k, logicalKey: logical, timeStamp: ts));
      await Future<void>.delayed(const Duration(milliseconds: 15));
    }
    for (final k in keys.reversed) {
      handler(node, KeyUpEvent(physicalKey: k, logicalKey: logical, timeStamp: ts));
      await Future<void>.delayed(const Duration(milliseconds: 15));
    }
  }
}
