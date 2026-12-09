import 'package:flutter/gestures.dart';
import 'package:flutter/scheduler.dart';
import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';

import 'controller.dart';
import 'keymap.dart';

/// Return `false` to let Flutter handle the key instead of forwarding it.
typedef WaylandKeyFilter = bool Function(KeyEvent event);

/// Displays a controller's client windows as a Flutter texture.
class WaylandNativeView extends StatefulWidget {
  const WaylandNativeView({
    super.key,
    required this.controller,
    this.inputPassthrough = true,
    this.pointerPassthrough = true,
    this.keyboardPassthrough = true,
    this.focusNode,
    this.autofocus = false,
    this.requestFocusOnPointerDown = true,
    this.keyFilter,
    this.filterQuality = FilterQuality.low,
  });

  final WaylandNativeViewController controller;

  /// Input requires both this switch and [WaylandNativeViewController.inputPassthrough].
  final bool inputPassthrough;

  /// Forwards mouse, scroll, trackpad and touch input; when disabled, widgets beneath receive it.
  final bool pointerPassthrough;

  /// Forward key events while the view has focus.
  final bool keyboardPassthrough;

  final FocusNode? focusNode;
  final bool autofocus;

  final bool requestFocusOnPointerDown;

  final WaylandKeyFilter? keyFilter;

  /// Filtering used when the texture is scaled.
  final FilterQuality filterQuality;

  @override
  State<WaylandNativeView> createState() => _WaylandNativeViewState();
}

class _WaylandNativeViewState extends State<WaylandNativeView> {
  FocusNode? _ownFocusNode;
  FocusNode get _focusNode =>
      widget.focusNode ?? (_ownFocusNode ??= FocusNode(debugLabel: 'WaylandNativeView'));

  bool _focused = false;
  Size? _pendingSize;
  double? _pendingRatio;
  bool _resizeScheduled = false;

  WaylandNativeViewController get _controller => widget.controller;

  bool get _enabled => widget.inputPassthrough && _controller.inputPassthrough;
  bool get _pointerEnabled => _enabled && widget.pointerPassthrough;
  bool get _keyboardEnabled => _enabled && widget.keyboardPassthrough;

  @override
  void didUpdateWidget(WaylandNativeView oldWidget) {
    super.didUpdateWidget(oldWidget);
    final bool wasKeyboard =
        oldWidget.inputPassthrough &&
        oldWidget.keyboardPassthrough &&
        oldWidget.controller.inputPassthrough;
    if (oldWidget.controller != widget.controller) {
      if (_focused) oldWidget.controller.setFocus(false);
      _pendingSize = null;
      _pendingRatio = null;
      if (_focused && _keyboardEnabled) _sendFocus(true);
    } else if (wasKeyboard != _keyboardEnabled && _focused) {
      _sendFocus(_keyboardEnabled);
    }
    if (oldWidget.inputPassthrough != widget.inputPassthrough ||
        oldWidget.pointerPassthrough != widget.pointerPassthrough) {
      if (!_pointerEnabled) _controller.sendPointer(3, 0, 0, 0, 0);
    }
  }

  @override
  void dispose() {
    if (_focused) _controller.setFocus(false);
    _ownFocusNode?.dispose();
    super.dispose();
  }

  void _scheduleResize(Size size, double ratio) {
    _pendingSize = size;
    _pendingRatio = ratio;
    if (_resizeScheduled) return;
    _resizeScheduled = true;
    SchedulerBinding.instance.addPostFrameCallback((_) {
      _resizeScheduled = false;
      if (!mounted || _controller.isDisposed) return;
      final size = _pendingSize;
      final ratio = _pendingRatio;
      if (size != null && ratio != null) _controller.resize(size, ratio);
    });
  }

  static int _time(PointerEvent e) => e.timeStamp.inMilliseconds & 0xffffffff;

  void _onPointerDown(PointerDownEvent e) {
    if (widget.requestFocusOnPointerDown && widget.keyboardPassthrough) {
      _focusNode.requestFocus();
    }
    if (e.kind == PointerDeviceKind.touch) {
      _controller.sendTouch(0, e.pointer, e.localPosition.dx, e.localPosition.dy, _time(e));
    } else {
      _controller.sendPointer(1, e.localPosition.dx, e.localPosition.dy, e.buttons, _time(e));
    }
  }

  void _onPointerMove(PointerMoveEvent e) {
    if (e.kind == PointerDeviceKind.touch) {
      _controller.sendTouch(1, e.pointer, e.localPosition.dx, e.localPosition.dy, _time(e));
    } else {
      _controller.sendPointer(0, e.localPosition.dx, e.localPosition.dy, e.buttons, _time(e));
    }
  }

  void _onPointerUp(PointerUpEvent e) {
    if (e.kind == PointerDeviceKind.touch) {
      _controller.sendTouch(2, e.pointer, e.localPosition.dx, e.localPosition.dy, _time(e));
    } else {
      _controller.sendPointer(2, e.localPosition.dx, e.localPosition.dy, e.buttons, _time(e));
    }
  }

  void _onPointerCancel(PointerCancelEvent e) {
    if (e.kind == PointerDeviceKind.touch) {
      _controller.sendTouch(3, e.pointer, e.localPosition.dx, e.localPosition.dy, _time(e));
    } else {
      _controller.sendPointer(4, e.localPosition.dx, e.localPosition.dy, 0, _time(e));
    }
  }

  void _onPointerHover(PointerHoverEvent e) {
    _controller.sendPointer(0, e.localPosition.dx, e.localPosition.dy, 0, _time(e));
  }

  void _onPointerExit(PointerExitEvent e) {
    _controller.sendPointer(3, e.localPosition.dx, e.localPosition.dy, e.buttons, _time(e));
  }

  void _onPointerSignal(PointerSignalEvent e) {
    if (e is! PointerScrollEvent) return;
    GestureBinding.instance.pointerSignalResolver.register(e, (PointerSignalEvent event) {
      final s = event as PointerScrollEvent;
      _controller.sendScroll(
        s.localPosition.dx,
        s.localPosition.dy,
        s.scrollDelta.dx,
        s.scrollDelta.dy,
        _time(s),
      );
    });
  }

  void _onPanZoomUpdate(PointerPanZoomUpdateEvent e) {
    // Trackpad two-finger scrolling: content moves opposite to the fingers.
    _controller.sendScroll(
      e.localPosition.dx,
      e.localPosition.dy,
      -e.localPanDelta.dx,
      -e.localPanDelta.dy,
      _time(e),
      source: 1,
    );
  }

  void _onPanZoomEnd(PointerPanZoomEndEvent e) {
    _controller.sendScroll(
      e.localPosition.dx,
      e.localPosition.dy,
      0,
      0,
      _time(e),
      source: 1,
      stop: true,
    );
  }

  void _sendFocus(bool focused) {
    final keys = <int>[];
    if (focused) {
      for (final key in HardwareKeyboard.instance.physicalKeysPressed) {
        final code = evdevCodeForPhysicalKey(key);
        if (code != null) keys.add(code);
      }
    }
    _controller.setFocus(focused, keys);
  }

  void _onFocusChange(bool focused) {
    _focused = focused;
    if (!_keyboardEnabled) return;
    _sendFocus(focused);
  }

  KeyEventResult _onKeyEvent(FocusNode node, KeyEvent event) {
    if (!_keyboardEnabled) return KeyEventResult.ignored;
    final filter = widget.keyFilter;
    if (filter != null && !filter(event)) return KeyEventResult.ignored;
    final code = evdevCodeForPhysicalKey(event.physicalKey);
    if (code == null) return KeyEventResult.ignored;
    final time = event.timeStamp.inMilliseconds & 0xffffffff;
    if (event is KeyDownEvent) {
      _controller.sendKey(code, true, time);
    } else if (event is KeyUpEvent) {
      _controller.sendKey(code, false, time);
    }
    // KeyRepeatEvent: Wayland clients generate repeats themselves.
    return KeyEventResult.handled;
  }

  @override
  Widget build(BuildContext context) {
    final double ratio = MediaQuery.maybeDevicePixelRatioOf(context) ?? 1.0;
    return ValueListenableBuilder<bool>(
      valueListenable: _controller.inputPassthroughListenable,
      builder: (BuildContext context, bool _, Widget? _) {
        Widget child = LayoutBuilder(
          builder: (BuildContext context, BoxConstraints constraints) {
            final size = Size(
              constraints.hasBoundedWidth ? constraints.maxWidth : 0,
              constraints.hasBoundedHeight ? constraints.maxHeight : 0,
            );
            _scheduleResize(size, ratio);
            return SizedBox.fromSize(
              size: size,
              child: Texture(textureId: _controller.textureId, filterQuality: widget.filterQuality),
            );
          },
        );

        if (_pointerEnabled) {
          child = MouseRegion(
            // Leave cursor control to the client's wl_pointer.set_cursor.
            cursor: MouseCursor.uncontrolled,
            onExit: _onPointerExit,
            child: Listener(
              behavior: HitTestBehavior.opaque,
              onPointerDown: _onPointerDown,
              onPointerMove: _onPointerMove,
              onPointerUp: _onPointerUp,
              onPointerCancel: _onPointerCancel,
              onPointerHover: _onPointerHover,
              onPointerSignal: _onPointerSignal,
              onPointerPanZoomUpdate: _onPanZoomUpdate,
              onPointerPanZoomEnd: _onPanZoomEnd,
              child: child,
            ),
          );
        } else {
          child = IgnorePointer(child: child);
        }

        return Focus(
          focusNode: _focusNode,
          autofocus: widget.autofocus,
          canRequestFocus: _keyboardEnabled,
          onFocusChange: _onFocusChange,
          onKeyEvent: _onKeyEvent,
          child: child,
        );
      },
    );
  }
}
