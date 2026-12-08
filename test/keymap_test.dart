import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:wayland_native_view/wayland_native_view.dart';

void main() {
  test('maps physical keys to Linux evdev codes', () {
    // Values from linux/input-event-codes.h.
    final expected = <PhysicalKeyboardKey, int>{
      PhysicalKeyboardKey.escape: 1,
      PhysicalKeyboardKey.digit1: 2,
      PhysicalKeyboardKey.enter: 28,
      PhysicalKeyboardKey.controlLeft: 29,
      PhysicalKeyboardKey.keyA: 30,
      PhysicalKeyboardKey.shiftLeft: 42,
      PhysicalKeyboardKey.space: 57,
      PhysicalKeyboardKey.f1: 59,
      PhysicalKeyboardKey.arrowUp: 103,
      PhysicalKeyboardKey.metaLeft: 125,
    };
    expected.forEach((PhysicalKeyboardKey key, int code) {
      expect(evdevCodeForPhysicalKey(key), code, reason: key.debugName);
    });
  });

  test('returns null for keys without an evdev code', () {
    expect(evdevCodeForPhysicalKey(const PhysicalKeyboardKey(0x7fffffff)), isNull);
  });
}
