import 'package:flutter/services.dart';

/// Linux keeps XKB keycodes (= evdev code + 8) as the "scan code" of key
/// events; Flutter publishes that mapping as [kLinuxToPhysicalKey]. Reversing
/// it gives the evdev code Wayland's wl_keyboard expects.
final Map<PhysicalKeyboardKey, int> _physicalToEvdev = () {
  final map = <PhysicalKeyboardKey, int>{};
  kLinuxToPhysicalKey.forEach((int xkbKeycode, PhysicalKeyboardKey key) {
    if (xkbKeycode >= 8) map.putIfAbsent(key, () => xkbKeycode - 8);
  });
  return map;
}();

/// The Linux `KEY_*` code for [key], or `null` when it has none.
int? evdevCodeForPhysicalKey(PhysicalKeyboardKey key) => _physicalToEvdev[key];
