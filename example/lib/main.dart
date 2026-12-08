import 'dart:async';
import 'dart:io';

import 'package:material_ui/material_ui.dart';
import 'package:wayland_native_view/wayland_native_view.dart';

import 'debug_hooks.dart';
import 'webkit_client.dart';

void main() {
  runApp(const DemoApp());
}

class DemoApp extends StatelessWidget {
  const DemoApp({super.key});

  @override
  Widget build(BuildContext context) {
    return MaterialApp(
      title: 'wayland_native_view',
      debugShowCheckedModeBanner: false,
      theme: ThemeData(colorSchemeSeed: Colors.indigo, useMaterial3: true),
      home: const DemoPage(),
    );
  }
}

enum ClientKind { webkitPython, miniBrowser, command }

class DemoPage extends StatefulWidget {
  const DemoPage({super.key});

  @override
  State<DemoPage> createState() => _DemoPageState();
}

class _DemoPageState extends State<DemoPage> {
  WaylandNativeViewController? _controller;
  WebKitAssets? _assets;
  String? _error;
  final List<String> _log = <String>[];
  StreamSubscription<WaylandViewEvent>? _events;

  ClientKind _kind = ClientKind.webkitPython;
  final TextEditingController _target = TextEditingController();
  bool _overlay = true;
  final GlobalKey _viewKey = GlobalKey();
  final GlobalKey _boundaryKey = GlobalKey();
  DebugHooks? _hooks;

  @override
  void initState() {
    super.initState();
    _init();
  }

  Future<void> _init() async {
    try {
      final assets = await WebKitAssets.write();
      final controller = await WaylandNativeViewController.create();
      _events = controller.events.listen((WaylandViewEvent e) {
        if (DebugHooks.enabled) stdout.writeln('[event] $e');
        setState(() {
          _log.insert(0, e.toString());
          if (_log.length > 6) _log.removeLast();
        });
      });
      setState(() {
        _assets = assets;
        _controller = controller;
        _target.text = Platform.environment['WNV_EXAMPLE_URL'] ?? assets.testPage;
        _kind = switch (Platform.environment['WNV_EXAMPLE_CLIENT']) {
          'minibrowser' => ClientKind.miniBrowser,
          'command' => ClientKind.command,
          _ => ClientKind.webkitPython,
        };
      });
      if (DebugHooks.enabled) {
        _hooks = DebugHooks(
          _viewKey,
          _boundaryKey,
          controller,
          launch: (String kind) {
            setState(
              () =>
                  _kind = kind == 'minibrowser' ? ClientKind.miniBrowser : ClientKind.webkitPython,
            );
            return _launch();
          },
        )..start();
      }
      if (Platform.environment['WNV_EXAMPLE_AUTOSTART'] == '1') {
        await _launch();
      }
    } catch (e) {
      setState(() => _error = '$e');
    }
  }

  /// The demo shows one app at a time: Launch replaces what it started before.
  Future<void> _stopClients(WaylandNativeViewController controller) async {
    final running = controller.processes;
    if (running.isEmpty) return;
    for (final p in running) {
      p.kill();
    }
    await Future.wait(running.map((Process p) => p.exitCode)).timeout(
      const Duration(seconds: 2),
      onTimeout: () {
        for (final p in running) {
          p.kill(ProcessSignal.sigkill);
        }
        return <int>[];
      },
    );
  }

  Future<void> _launch() async {
    final controller = _controller;
    final assets = _assets;
    if (controller == null || assets == null) return;
    try {
      await _stopClients(controller);
      switch (_kind) {
        case ClientKind.webkitPython:
          await controller.launch('python3', <String>[assets.clientScript, _target.text]);
        case ClientKind.miniBrowser:
          final mini = findMiniBrowser();
          if (mini == null) throw StateError('MiniBrowser (webkit2gtk-4.1) not found');
          await controller.launch(mini, <String>[_target.text]);
        case ClientKind.command:
          final parts = _target.text.trim().split(RegExp(r'\s+'));
          if (parts.isEmpty || parts.first.isEmpty) return;
          await controller.launch(parts.first, parts.sublist(1));
      }
    } catch (e) {
      setState(() => _log.insert(0, 'launch failed: $e'));
    }
  }

  @override
  void dispose() {
    _events?.cancel();
    _hooks?.stop();
    _controller?.dispose();
    _assets?.delete();
    _target.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final controller = _controller;
    if (_error != null) {
      return Scaffold(body: Center(child: Text('Error: $_error')));
    }
    if (controller == null) {
      return const Scaffold(body: Center(child: CircularProgressIndicator()));
    }
    return RepaintBoundary(
      key: _boundaryKey,
      child: Scaffold(
        body: Column(
          crossAxisAlignment: CrossAxisAlignment.stretch,
          children: <Widget>[
            _Toolbar(
              controller: controller,
              kind: _kind,
              target: _target,
              overlay: _overlay,
              onKindChanged: (ClientKind k) => setState(() {
                _kind = k;
                if (k == ClientKind.command) {
                  _target.text = 'gnome-text-editor';
                } else if (_target.text == 'gnome-text-editor') {
                  _target.text = _assets!.testPage;
                }
              }),
              onLaunch: _launch,
              onOverlayChanged: (bool v) => setState(() => _overlay = v),
            ),
            Expanded(
              child: Padding(
                padding: const EdgeInsets.all(12),
                child: ClipRRect(
                  borderRadius: BorderRadius.circular(12),
                  child: Stack(
                    children: <Widget>[
                      Positioned.fill(
                        child: ColoredBox(
                          color: Colors.black12,
                          child: ValueListenableBuilder<double>(
                            valueListenable: DebugHooks.inset,
                            builder: (BuildContext context, double inset, Widget? child) =>
                                Padding(padding: EdgeInsets.all(inset), child: child),
                            child: WaylandNativeView(
                              key: _viewKey,
                              controller: controller,
                              autofocus: true,
                            ),
                          ),
                        ),
                      ),
                      if (_overlay)
                        Positioned(right: 16, bottom: 16, child: _OverlayCard(log: _log)),
                    ],
                  ),
                ),
              ),
            ),
          ],
        ),
      ),
    );
  }
}

class _Toolbar extends StatelessWidget {
  const _Toolbar({
    required this.controller,
    required this.kind,
    required this.target,
    required this.overlay,
    required this.onKindChanged,
    required this.onLaunch,
    required this.onOverlayChanged,
  });

  final WaylandNativeViewController controller;
  final ClientKind kind;
  final TextEditingController target;
  final bool overlay;
  final ValueChanged<ClientKind> onKindChanged;
  final VoidCallback onLaunch;
  final ValueChanged<bool> onOverlayChanged;

  @override
  Widget build(BuildContext context) {
    return Material(
      elevation: 2,
      child: Padding(
        padding: const EdgeInsets.fromLTRB(12, 8, 12, 8),
        child: Row(
          children: <Widget>[
            DropdownButton<ClientKind>(
              value: kind,
              onChanged: (ClientKind? k) => onKindChanged(k!),
              items: const <DropdownMenuItem<ClientKind>>[
                DropdownMenuItem(value: ClientKind.webkitPython, child: Text('WebKitGTK (python)')),
                DropdownMenuItem(value: ClientKind.miniBrowser, child: Text('MiniBrowser')),
                DropdownMenuItem(value: ClientKind.command, child: Text('Command')),
              ],
            ),
            const SizedBox(width: 12),
            Expanded(
              child: TextField(
                controller: target,
                decoration: InputDecoration(
                  isDense: true,
                  border: const OutlineInputBorder(),
                  labelText: kind == ClientKind.command ? 'Command line' : 'URL',
                ),
                onSubmitted: (_) => onLaunch(),
              ),
            ),
            const SizedBox(width: 12),
            FilledButton.icon(
              onPressed: onLaunch,
              icon: const Icon(Icons.play_arrow),
              label: const Text('Launch'),
            ),
            const SizedBox(width: 8),
            OutlinedButton(onPressed: controller.closeWindows, child: const Text('Close')),
            const SizedBox(width: 16),
            ValueListenableBuilder<bool>(
              valueListenable: controller.inputPassthroughListenable,
              builder: (BuildContext context, bool enabled, Widget? _) => Row(
                children: <Widget>[
                  const Text('Input passthrough'),
                  Switch(value: enabled, onChanged: controller.setInputPassthrough),
                ],
              ),
            ),
            const SizedBox(width: 8),
            Row(
              children: <Widget>[
                const Text('Overlay'),
                Switch(value: overlay, onChanged: onOverlayChanged),
              ],
            ),
          ],
        ),
      ),
    );
  }
}

class _OverlayCard extends StatelessWidget {
  const _OverlayCard({required this.log});

  final List<String> log;

  @override
  Widget build(BuildContext context) {
    return Card(
      color: Colors.white.withValues(alpha: 0.92),
      child: SizedBox(
        width: 380,
        child: Padding(
          padding: const EdgeInsets.all(12),
          child: Column(
            mainAxisSize: MainAxisSize.min,
            crossAxisAlignment: CrossAxisAlignment.start,
            children: <Widget>[
              Text('Flutter overlay', style: Theme.of(context).textTheme.titleSmall),
              const SizedBox(height: 6),
              for (final line in log)
                Text(
                  line,
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: const TextStyle(fontSize: 11, fontFamily: 'monospace'),
                ),
            ],
          ),
        ),
      ),
    );
  }
}
