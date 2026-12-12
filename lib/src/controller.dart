import 'dart:async';
import 'dart:ffi' as ffi;
import 'dart:io';

import 'package:flutter/foundation.dart';
import 'package:flutter/services.dart';

/// How the client's main window is configured.
enum WaylandWindowMode {
  /// Maximized and tiled on all edges: no shadows, no rounded corners.
  maximized,

  /// Fullscreen: most toolkits also hide their title bar.
  fullscreen,

  /// Only a size hint is sent.
  normal,
}

/// XKB RMLVO names; `null` uses libxkbcommon defaults, including `XKB_DEFAULT_*`.
@immutable
class WaylandKeyboardConfig {
  const WaylandKeyboardConfig({
    this.rules,
    this.model,
    this.layout,
    this.variant,
    this.options,
    this.repeatRate = 25,
    this.repeatDelay = 600,
  });

  final String? rules;
  final String? model;
  final String? layout;
  final String? variant;
  final String? options;

  /// Key repeat rate in characters per second (0 disables repeat).
  final int repeatRate;

  /// Key repeat delay in milliseconds.
  final int repeatDelay;
}

/// A toplevel window of an embedded client.
@immutable
class WaylandToplevel {
  const WaylandToplevel({
    required this.id,
    required this.pid,
    required this.title,
    required this.appId,
    required this.size,
    this.fullscreen = false,
  });

  final int id;
  final int pid;
  final String title;
  final String appId;

  /// Window geometry size in logical pixels.
  final Size size;

  /// Whether the window is fullscreen: [WaylandWindowMode.fullscreen], or the client asked for it
  /// (a video player's fullscreen button, the HTML fullscreen API). The request is granted at the
  /// view's size; make the view larger to give the client the whole screen.
  final bool fullscreen;

  // Size.toString() is stripped in release builds, so format it by hand.
  @override
  String toString() =>
      'WaylandToplevel(id: $id, pid: $pid, title: "$title", '
      'appId: "$appId", size: ${size.width.round()}x${size.height.round()}, '
      'fullscreen: $fullscreen)';
}

/// A client or window change reported by the compositor.
sealed class WaylandViewEvent {
  const WaylandViewEvent();
}

class WaylandClientConnected extends WaylandViewEvent {
  const WaylandClientConnected(this.pid);
  final int pid;
  @override
  String toString() => 'WaylandClientConnected(pid: $pid)';
}

class WaylandClientDisconnected extends WaylandViewEvent {
  const WaylandClientDisconnected(this.pid);
  final int pid;
  @override
  String toString() => 'WaylandClientDisconnected(pid: $pid)';
}

class WaylandToplevelMapped extends WaylandViewEvent {
  const WaylandToplevelMapped(this.toplevel);
  final WaylandToplevel toplevel;
  @override
  String toString() => 'WaylandToplevelMapped($toplevel)';
}

class WaylandToplevelUnmapped extends WaylandViewEvent {
  const WaylandToplevelUnmapped(this.toplevel);
  final WaylandToplevel toplevel;
  @override
  String toString() => 'WaylandToplevelUnmapped($toplevel)';
}

class WaylandToplevelChanged extends WaylandViewEvent {
  const WaylandToplevelChanged(this.toplevel);
  final WaylandToplevel toplevel;
  @override
  String toString() => 'WaylandToplevelChanged($toplevel)';
}

/// Owns one nested Wayland compositor and its Flutter texture.
class WaylandNativeViewController {
  WaylandNativeViewController._({
    required this.viewId,
    required this.textureId,
    required this.socketName,
    required this.socketPath,
    required this.dmabufEnabled,
    required this.inputMethodEnvironment,
    required bool inputPassthrough,
  }) : _inputPassthrough = inputPassthrough,
       _inputPassthroughNotifier = ValueNotifier<bool>(inputPassthrough);

  static const MethodChannel _channel = MethodChannel('wayland_native_view');
  static final Map<int, WaylandNativeViewController> _controllers =
      <int, WaylandNativeViewController>{};
  static bool _handlerInstalled = false;

  /// Uses an automatic socket name and falls back to SHM when DMA-BUF is unavailable.
  ///
  /// With [shareClipboard], text copied in a client is put on the host clipboard, and the host
  /// clipboard's text is offered to clients, so copy and paste work between the embedded app and
  /// the rest of the desktop.
  static Future<WaylandNativeViewController> create({
    WaylandWindowMode windowMode = WaylandWindowMode.maximized,
    WaylandKeyboardConfig keyboard = const WaylandKeyboardConfig(),
    String? socketName,
    Color background = const Color(0x00000000),
    bool inputPassthrough = true,
    bool enableDmabuf = true,
    bool shareClipboard = true,
  }) async {
    if (!Platform.isLinux) {
      throw UnsupportedError('wayland_native_view only supports Linux');
    }
    _installHandler();
    final Map<Object?, Object?>? result = await _channel.invokeMapMethod<Object?, Object?>(
      'create',
      <String, Object?>{
        'windowMode': windowMode.name,
        'socketName': socketName ?? '',
        'xkbRules': keyboard.rules ?? '',
        'xkbModel': keyboard.model ?? '',
        'xkbLayout': keyboard.layout ?? '',
        'xkbVariant': keyboard.variant ?? '',
        'xkbOptions': keyboard.options ?? '',
        'repeatRate': keyboard.repeatRate,
        'repeatDelay': keyboard.repeatDelay,
        'background': background.toARGB32(),
        'enableDmabuf': enableDmabuf,
        'shareClipboard': shareClipboard,
      },
    );
    if (result == null) {
      throw StateError('wayland_native_view: create returned nothing');
    }
    final controller = WaylandNativeViewController._(
      viewId: result['viewId']! as int,
      textureId: result['textureId']! as int,
      socketName: result['socketName']! as String,
      socketPath: result['socketPath']! as String,
      dmabufEnabled: result['dmabuf'] as bool? ?? false,
      inputMethodEnvironment: Map<String, String>.unmodifiable(
        (result['inputMethodEnvironment'] as Map<Object?, Object?>? ?? const <Object?, Object?>{})
            .map((Object? k, Object? v) => MapEntry<String, String>(k! as String, v! as String)),
      ),
      inputPassthrough: inputPassthrough,
    );
    _controllers[controller.viewId] = controller;
    if (!inputPassthrough) {
      await _channel.invokeMethod<void>('setInputEnabled', <String, Object?>{
        'viewId': controller.viewId,
        'enabled': false,
      });
    }
    return controller;
  }

  final int viewId;

  /// Flutter texture showing the client windows.
  final int textureId;

  /// Value for `WAYLAND_DISPLAY` of clients.
  final String socketName;

  /// Absolute path of the listening socket.
  final String socketPath;

  /// Whether zwp_linux_dmabuf_v1 is offered to clients.
  final bool dmabufEnabled;

  /// Input method variables that [clientEnvironment] adds.
  ///
  /// Clients cannot reach the desktop's input method through its text-input protocol, so they
  /// must use the framework's D-Bus interface. When the host leaves `GTK_IM_MODULE` or
  /// `QT_IM_MODULE` to the toolkit, this names the running framework's module (`fcitx`, or `ibus`
  /// through its portal). Empty when the host already chose a module or none is running.
  final Map<String, String> inputMethodEnvironment;

  bool _disposed = false;
  bool get isDisposed => _disposed;

  final StreamController<WaylandViewEvent> _events = StreamController<WaylandViewEvent>.broadcast();

  Stream<WaylandViewEvent> get events => _events.stream;

  /// The main toplevel of the embedded client, `null` while none is mapped.
  final ValueNotifier<WaylandToplevel?> toplevel = ValueNotifier<WaylandToplevel?>(null);

  final Map<int, WaylandToplevel> _toplevels = <int, WaylandToplevel>{};

  /// Every mapped toplevel, in mapping order.
  List<WaylandToplevel> get toplevels => List<WaylandToplevel>.unmodifiable(_toplevels.values);

  final List<Process> _processes = <Process>[];

  /// Processes started with [launch] that are still running.
  List<Process> get processes => List<Process>.unmodifiable(_processes);

  bool _inputPassthrough;

  /// Whether pointer, scroll, touch and keyboard input reach the client.
  bool get inputPassthrough => _inputPassthrough;

  final ValueNotifier<bool> _inputPassthroughNotifier;

  ValueListenable<bool> get inputPassthroughListenable => _inputPassthroughNotifier;

  /// Disabling releases held input and focus, letting Flutter widgets beneath receive events.
  Future<void> setInputPassthrough(bool enabled) async {
    if (_disposed || enabled == _inputPassthrough) return;
    _inputPassthrough = enabled;
    _inputPassthroughNotifier.value = enabled;
    await _channel.invokeMethod<void>('setInputEnabled', <String, Object?>{
      'viewId': viewId,
      'enabled': enabled,
    });
  }

  /// Copies the host environment, forces Wayland, adds [inputMethodEnvironment], then applies
  /// [overrides].
  Map<String, String> clientEnvironment([Map<String, String>? overrides]) {
    final env = Map<String, String>.of(Platform.environment)
      ..remove('DISPLAY')
      ..remove('WAYLAND_SOCKET')
      ..['WAYLAND_DISPLAY'] = socketName
      ..['XDG_SESSION_TYPE'] = 'wayland'
      ..['GDK_BACKEND'] = 'wayland'
      ..['QT_QPA_PLATFORM'] = 'wayland'
      ..['SDL_VIDEODRIVER'] = 'wayland'
      ..['CLUTTER_BACKEND'] = 'wayland'
      ..['MOZ_ENABLE_WAYLAND'] = '1'
      ..['ELECTRON_OZONE_PLATFORM_HINT'] = 'wayland'
      ..addAll(inputMethodEnvironment);
    if (overrides != null) env.addAll(overrides);
    return env;
  }

  /// Inherits stdio; [ProcessStartMode.normal] requires draining both output streams to avoid blocking.
  Future<Process> launch(
    String executable,
    List<String> arguments, {
    Map<String, String>? environment,
    String? workingDirectory,
    ProcessStartMode mode = ProcessStartMode.inheritStdio,
  }) async {
    _checkAlive();
    if (mode != ProcessStartMode.inheritStdio && mode != ProcessStartMode.normal) {
      throw ArgumentError.value(mode, 'mode', 'detached clients cannot be managed');
    }
    final process = await Process.start(
      executable,
      arguments,
      environment: clientEnvironment(environment),
      includeParentEnvironment: false,
      workingDirectory: workingDirectory,
      mode: mode,
    );
    _processes.add(process);
    unawaited(process.exitCode.then((_) => _processes.remove(process)));
    return process;
  }

  /// Requests closure of every toplevel.
  Future<void> closeWindows() async {
    if (_disposed) return;
    await _channel.invokeMethod<void>('closeToplevels', <String, Object?>{'viewId': viewId});
  }

  /// Debug helper: writes the next composited frame to [path] as PNG.
  Future<void> debugCaptureFrame(String path) async {
    _checkAlive();
    await _channel.invokeMethod<void>('capture', <String, Object?>{'viewId': viewId, 'path': path});
  }

  /// Destroys the compositor; launched processes get SIGTERM.
  Future<void> dispose() async {
    if (_disposed) return;
    _disposed = true;
    for (final p in List<Process>.of(_processes)) {
      p.kill();
    }
    _processes.clear();
    _controllers.remove(viewId);
    await _channel.invokeMethod<void>('dispose', <String, Object?>{'viewId': viewId});
    await _events.close();
    toplevel.dispose();
    _inputPassthroughNotifier.dispose();
  }

  Size? _lastSize;
  double? _lastRatio;

  /// Informs the compositor of the view's logical size.
  Future<void> resize(Size size, double devicePixelRatio) async {
    if (_disposed) return;
    if (size == _lastSize && devicePixelRatio == _lastRatio) return;
    _lastSize = size;
    _lastRatio = devicePixelRatio;
    await _channel.invokeMethod<void>('resize', <String, Object?>{
      'viewId': viewId,
      'width': size.width,
      'height': size.height,
      'devicePixelRatio': devicePixelRatio,
    });
  }

  /// Keyboard focus of the hosting widget; [pressedKeys] are evdev codes.
  ///
  /// Takes effect before any key sent after it, like the `send*` methods.
  Future<void> setFocus(bool focused, [List<int> pressedKeys = const <int>[]]) async {
    if (_disposed) return;
    final input = _NativeInput.instance;
    if (input == null) return;
    for (final key in pressedKeys) {
      input.focusKey(viewId, key);
    }
    input.focus(viewId, focused);
  }

  // The send* methods call the plugin synchronously through dart:ffi.

  /// [phase]: 0 move, 1 down, 2 up, 3 leave, 4 cancel; [buttons] uses Flutter's button bits.
  void sendPointer(int phase, double x, double y, int buttons, int timeMs) {
    if (_disposed || !_inputPassthrough) return;
    _NativeInput.instance?.pointer(viewId, phase, x, y, buttons, timeMs);
  }

  /// [source]: 0 wheel, 1 finger, 2 continuous; deltas follow Flutter's `scrollDelta` (positive dy scrolls down).
  void sendScroll(
    double x,
    double y,
    double dx,
    double dy,
    int timeMs, {
    int source = 0,
    bool stop = false,
  }) {
    if (_disposed || !_inputPassthrough) return;
    _NativeInput.instance?.scroll(viewId, x, y, dx, dy, timeMs, source, stop);
  }

  /// [evdevCode] is a Linux `KEY_*` code.
  void sendKey(int evdevCode, bool pressed, int timeMs) {
    if (_disposed || !_inputPassthrough) return;
    _NativeInput.instance?.key(viewId, evdevCode, pressed, timeMs);
  }

  /// [phase]: 0 down, 1 move, 2 up, 3 cancel.
  void sendTouch(int phase, int id, double x, double y, int timeMs) {
    if (_disposed || !_inputPassthrough) return;
    _NativeInput.instance?.touch(viewId, phase, id, x, y, timeMs);
  }

  void _checkAlive() {
    if (_disposed) throw StateError('WaylandNativeViewController was disposed');
  }

  static void _installHandler() {
    if (_handlerInstalled) return;
    _handlerInstalled = true;
    _channel.setMethodCallHandler((MethodCall call) async {
      if (call.method != 'onEvent') return null;
      final args = (call.arguments as Map<Object?, Object?>?) ?? const <Object?, Object?>{};
      final controller = _controllers[args['viewId'] as int? ?? -1];
      controller?._handleEvent(args);
      return null;
    });
  }

  void _handleEvent(Map<Object?, Object?> args) {
    if (_disposed) return;
    final type = args['type'] as String? ?? '';
    final pid = args['pid'] as int? ?? 0;
    WaylandToplevel top() => WaylandToplevel(
      id: args['toplevelId'] as int? ?? 0,
      pid: pid,
      title: args['title'] as String? ?? '',
      appId: args['appId'] as String? ?? '',
      size: Size((args['width'] as int? ?? 0).toDouble(), (args['height'] as int? ?? 0).toDouble()),
      fullscreen: args['fullscreen'] as bool? ?? false,
    );
    WaylandViewEvent? event;
    switch (type) {
      case 'clientConnected':
        event = WaylandClientConnected(pid);
      case 'clientDisconnected':
        event = WaylandClientDisconnected(pid);
      case 'toplevelMapped':
        final t = top();
        _toplevels[t.id] = t;
        event = WaylandToplevelMapped(t);
      case 'toplevelUnmapped':
        final t = top();
        _toplevels.remove(t.id);
        event = WaylandToplevelUnmapped(t);
      case 'toplevelTitle':
      case 'toplevelAppId':
      case 'toplevelSize':
      case 'toplevelFullscreen':
        final t = top();
        if (_toplevels.containsKey(t.id)) _toplevels[t.id] = t;
        event = WaylandToplevelChanged(t);
    }
    toplevel.value = _toplevels.isEmpty ? null : _toplevels.values.first;
    if (event != null) _events.add(event);
  }
}

/// Input entry points exported by `linux/wayland_native_view_plugin.cc`.
///
/// Not leaf calls, because the plugin may call back into Dart while handling one.
final class _NativeInput {
  _NativeInput(ffi.DynamicLibrary lib)
    : pointer = lib
          .lookupFunction<
            ffi.Void Function(ffi.Int64, ffi.Int32, ffi.Double, ffi.Double, ffi.Int32, ffi.Int64),
            void Function(int, int, double, double, int, int)
          >('wnv_input_pointer'),
      scroll = lib
          .lookupFunction<
            ffi.Void Function(
              ffi.Int64,
              ffi.Double,
              ffi.Double,
              ffi.Double,
              ffi.Double,
              ffi.Int64,
              ffi.Int32,
              ffi.Bool,
            ),
            void Function(int, double, double, double, double, int, int, bool)
          >('wnv_input_scroll'),
      key = lib
          .lookupFunction<
            ffi.Void Function(ffi.Int64, ffi.Int32, ffi.Bool, ffi.Int64),
            void Function(int, int, bool, int)
          >('wnv_input_key'),
      touch = lib
          .lookupFunction<
            ffi.Void Function(ffi.Int64, ffi.Int32, ffi.Int32, ffi.Double, ffi.Double, ffi.Int64),
            void Function(int, int, int, double, double, int)
          >('wnv_input_touch'),
      focusKey = lib
          .lookupFunction<ffi.Void Function(ffi.Int64, ffi.Int32), void Function(int, int)>(
            'wnv_input_focus_key',
          ),
      focus = lib.lookupFunction<ffi.Void Function(ffi.Int64, ffi.Bool), void Function(int, bool)>(
        'wnv_input_focus',
      );

  final void Function(int viewId, int phase, double x, double y, int buttons, int timeMs) pointer;
  final void Function(
    int viewId,
    double x,
    double y,
    double dx,
    double dy,
    int timeMs,
    int source,
    bool stop,
  )
  scroll;
  final void Function(int viewId, int evdevCode, bool pressed, int timeMs) key;
  final void Function(int viewId, int phase, int id, double x, double y, int timeMs) touch;

  /// Stages a held key for the next [focus] call.
  final void Function(int viewId, int evdevCode) focusKey;
  final void Function(int viewId, bool focused) focus;

  /// `null` where the plugin library is not loaded, such as under `flutter test`.
  static final _NativeInput? instance = _load();

  static _NativeInput? _load() {
    if (!Platform.isLinux) return null;
    try {
      // The plugin library is a link-time dependency of the runner, so its symbols are global.
      return _NativeInput(ffi.DynamicLibrary.process());
    } on ArgumentError {
      return null;
    }
  }
}
