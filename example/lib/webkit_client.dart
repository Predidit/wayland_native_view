import 'dart:io';

/// A minimal WebKitGTK (webkit2gtk-4.1, GTK 3) browser used as the embedded
/// Wayland client. Its window title mirrors the page title, which lets the
/// demo (and the integration test) observe what happens inside the page.
const String kWebKitClientPy = r'''
#!/usr/bin/env python3
import sys
import gi
gi.require_version("Gtk", "3.0")
try:
    gi.require_version("WebKit2", "4.1")
except ValueError:
    gi.require_version("WebKit2", "4.0")
from gi.repository import Gtk, WebKit2

url = sys.argv[1] if len(sys.argv) > 1 else "https://www.wikipedia.org"

win = Gtk.Window(title="WebKitGTK")
win.set_default_size(1024, 768)
view = WebKit2.WebView()
settings = view.get_settings()
settings.set_enable_developer_extras(True)
settings.set_allow_file_access_from_file_urls(True)

def on_title(v, _param):
    win.set_title(v.get_title() or "WebKitGTK")

view.connect("notify::title", on_title)
win.add(view)
win.connect("destroy", Gtk.main_quit)
view.load_uri(url)
win.show_all()
Gtk.main()
''';

/// Interactive page used to verify input passthrough. Every interaction is
/// reflected in `document.title` as `key=value` pairs
/// (`clicks`, `right`, `text`, `scroll`, `mouse`, `focus`).
const String kTestPageHtml = r'''
<!doctype html>
<html>
<head>
<meta charset="utf-8">
<title>ready</title>
<style>
  html, body { margin: 0; font-family: sans-serif; }
  body { background: linear-gradient(135deg, #1e3c72, #2a5298); color: white; }
  #bar { position: fixed; top: 0; left: 0; right: 0; height: 120px; padding: 12px;
         box-sizing: border-box; background: rgba(0,0,0,.35); display: flex; gap: 12px;
         align-items: center; z-index: 2; }
  #btn { width: 180px; height: 64px; font-size: 20px; border-radius: 10px;
         border: none; background: #ffb300; color: #222; cursor: pointer; }
  #btn:hover { background: #ffd54f; }
  #input { width: 260px; height: 48px; font-size: 22px; }
  a { color: #b3e5fc; font-size: 20px; }
  select { height: 40px; font-size: 18px; }
  #content { padding-top: 140px; padding-left: 16px; }
  .row { height: 80px; border-bottom: 1px solid rgba(255,255,255,.2);
         display: flex; align-items: center; font-size: 22px; }
  #corner { position: fixed; right: 0; bottom: 0; width: 40px; height: 40px; background: #e53935; }
</style>
</head>
<body>
<div id="bar">
  <button id="btn">Click me</button>
  <input id="input" placeholder="type here">
  <a href="#" id="link">hover link</a>
  <select id="sel"><option>one</option><option>two</option><option>three</option></select>
</div>
<div id="content"></div>
<div id="corner"></div>
<script>
  const state = { clicks: 0, right: 0, text: '', scroll: 0, mouse: '', focus: document.hasFocus() ? 1 : 0 };
  function sync() {
    document.title = 'clicks=' + state.clicks + ';right=' + state.right +
      ';text=' + state.text + ';scroll=' + state.scroll + ';mouse=' + state.mouse +
      ';focus=' + state.focus;
  }
  for (let i = 0; i < 80; i++) {
    const row = document.createElement('div');
    row.className = 'row';
    row.textContent = 'Row ' + i + ' — rendered by WebKitGTK and wayland_native_view';
    document.getElementById('content').appendChild(row);
  }
  document.getElementById('btn').addEventListener('click', () => { state.clicks++; sync(); });
  document.addEventListener('contextmenu', (e) => { state.right++; e.preventDefault(); sync(); });
  document.getElementById('input').addEventListener('input', (e) => { state.text = e.target.value; sync(); });
  window.addEventListener('scroll', () => { state.scroll = Math.round(window.scrollY); sync(); });
  document.addEventListener('mousemove', (e) => { state.mouse = e.clientX + ',' + e.clientY; sync(); });
  // Page focus follows the embedded window's activation (keyboard focus).
  window.addEventListener('focus', () => { state.focus = 1; sync(); });
  window.addEventListener('blur', () => { state.focus = 0; sync(); });
</script>
</body>
</html>
''';

/// Writes the client script and the test page into a per-process temp
/// directory; call [delete] when done.
class WebKitAssets {
  WebKitAssets._(this.dir, this.clientScript, this.testPage);

  final Directory dir;
  final String clientScript;
  final String testPage;

  static Future<WebKitAssets> write() async {
    final dir = await Directory('${Directory.systemTemp.path}/wnv_example_$pid').create();
    final script = File('${dir.path}/webkit_client.py');
    await script.writeAsString(kWebKitClientPy);
    final page = File('${dir.path}/test_page.html');
    await page.writeAsString(kTestPageHtml);
    return WebKitAssets._(dir, script.path, page.uri.toString());
  }

  void delete() {
    try {
      dir.deleteSync(recursive: true);
    } on FileSystemException {
      // Already gone.
    }
  }
}

/// Well known locations of WebKit's own MiniBrowser (GTK 3 / webkit2gtk-4.1).
const List<String> kMiniBrowserPaths = <String>[
  '/usr/lib/webkit2gtk-4.1/MiniBrowser',
  '/usr/lib/x86_64-linux-gnu/webkit2gtk-4.1/MiniBrowser',
  '/usr/lib/aarch64-linux-gnu/webkit2gtk-4.1/MiniBrowser',
  '/usr/libexec/webkit2gtk-4.1/MiniBrowser',
];

String? findMiniBrowser() {
  for (final p in kMiniBrowserPaths) {
    if (File(p).existsSync()) return p;
  }
  return null;
}
