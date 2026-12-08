/// Embed native Wayland applications in a Flutter Linux app.
///
/// The plugin runs a nested Wayland compositor per view: clients started with
/// `WAYLAND_DISPLAY` pointing at it render into a Flutter texture, and Flutter
/// pointer / touch / keyboard input is forwarded back to them (optionally).
library;

export 'src/controller.dart';
export 'src/keymap.dart' show evdevCodeForPhysicalKey;
export 'src/view.dart';
