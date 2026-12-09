import 'package:flutter/services.dart';

// Flutter maps XKB keycodes; subtract 8 for Wayland's evdev codes.
final Map<PhysicalKeyboardKey, int> _physicalToEvdev = () {
  final map = <PhysicalKeyboardKey, int>{};
  kLinuxToPhysicalKey.forEach((int xkbKeycode, PhysicalKeyboardKey key) {
    if (xkbKeycode >= 8) map.putIfAbsent(key, () => xkbKeycode - 8);
  });
  return map;
}();

/// The Linux `KEY_*` code for [key], or `null` when it has none.
int? evdevCodeForPhysicalKey(PhysicalKeyboardKey key) => _physicalToEvdev[key];
