import os
from pathlib import Path
import shlex
import subprocess
import tempfile


root = Path(__file__).resolve().parents[2]
example = root / 'example'
subprocess.run(
    [os.environ.get('FLUTTER', 'flutter'), 'build', 'linux', '--debug'],
    cwd=example,
    check=True,
)
builds = list((example / 'build/linux').glob('*/debug/plugins/wayland_native_view'))
if len(builds) != 1:
    raise RuntimeError(f'Expected one native debug build, found: {builds}')
build = builds[0]
objects = list((build / 'CMakeFiles/wayland_native_view_plugin.dir').rglob('*.o'))
flutter = example / 'linux/flutter/ephemeral'
flags = shlex.split(subprocess.check_output([
    'pkg-config', '--cflags', '--libs', 'gtk+-3.0', 'wayland-server',
    'wayland-client', 'xkbcommon', 'pixman-1', 'egl', 'epoxy',
], text=True))
common = [
    os.environ.get('CXX', 'clang++'), '-std=c++17', '-g',
    f'-I{root / "linux"}', f'-I{build / "protocols"}', f'-I{flutter}',
]
scanner = subprocess.run(
    ['pkg-config', '--variable=wayland_scanner', 'wayland-scanner'],
    capture_output=True, text=True).stdout.strip() or 'wayland-scanner'
with tempfile.TemporaryDirectory(prefix='wnv-native-tests-') as temporary:
    os.chmod(temporary, 0o700)
    test_env = dict(os.environ, XDG_RUNTIME_DIR=temporary)
    for protocol in ['cursor-shape-v1', 'xdg-shell']:
        subprocess.run([scanner, 'client-header',
                        str(root / f'linux/protocols/{protocol}.xml'),
                        str(Path(temporary) / f'{protocol}-client-protocol.h')], check=True)
    common.append(f'-I{temporary}')
    for name in ['cursor_shape_test', 'opaque_state_test', 'render_test',
                 'selection_fullscreen_test', 'shm_test', 'staging_pool_test']:
        selected = [str(obj) for obj in objects
                    if name != 'staging_pool_test'
                    and (name != 'render_test' or obj.name != 'wnv_renderer.cc.o')]
        binary = Path(temporary) / name
        subprocess.run(common + [str(Path(__file__).with_name(name + '.cc'))]
                       + selected + flags
                       + [f'-L{flutter}', f'-Wl,-rpath,{flutter}',
                          '-lflutter_linux_gtk', '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env=test_env)
