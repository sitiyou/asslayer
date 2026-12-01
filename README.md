# asslayer

Wayland desktop overlays for ASS subtitles and mpv shader Hooks, rendered with libass, libplacebo and Vulkan.
Python applications can supply ASS content, control playback and visibility,
and provide interactive menus. Requires a compositor supporting wlr-layer-shell.

## Install

Use CPython 3.14 or later on Wayland. Installation from the source
distribution builds a C++20 extension. Install a C++ compiler,
Meson 1.3 or later, Ninja, `pkg-config`, `wayland-scanner`, `glslc`,
and the development files for Wayland, Vulkan, libass, fontconfig
and libplacebo 6.338 or later with Vulkan support.
[CI dependency list](https://github.com/sitiyou/asslayer/blob/main/.github/workflows/publish.yml)

From a source checkout:

```sh
uv venv --python 3.14
uv pip install --group dev
uv pip install .
```

## Use

```python
import time
from pathlib import Path

from asslayer import ApplicationController

ctrl = ApplicationController(namespace="my-subtitles")
try:
    ctrl.set_ass_input(Path("subtitles.ass").read_text(encoding="utf-8"))
    ctrl.set_status(start_time_ms=int(time.monotonic() * 1000))
    ctrl.start()
    input("Press Enter to stop\n")
finally:
    ctrl.stop()
    ctrl.join()
```

Create controllers in a running Wayland session. The keyword-only `namespace`
defaults to `asslayer` and must be non-empty without NUL bytes. It identifies
the layer surface for compositor rules and cannot be changed after construction.
Run separate processes with different namespaces to distinguish overlays;
use a shared namespace when the same rules should apply to several overlays.
Concurrent controllers within one process are not supported.

`set_status` controls `paused`, `hidden`, `locked`, `start_time_ms`, and
`target_fps`. Read `state` for the current state and drag offsets.
Commands are asynchronous. `set_ass_input` accepts ASS text rather than a path.
`set_animation` configures visibility transitions, and `reset_drag` clears
position offsets.

Supply menus with `set_ui_menu`, using dictionaries with `label`, optional
`action`, and optional `children`. Read application actions with
`poll_ui_events` and keyboard events with `poll_key_events`.

Set `ASSLAYER_DEBUG=1` before importing asslayer to enable engine debug logs.
Unset it or set it to `0` to disable debug logs.

Use `clear_input()` to clear the current overlay while retaining playback and drag state.
See [the type stub](https://github.com/sitiyou/asslayer/blob/main/asslayer.pyi) for method signatures.

## Play a single mpv Hook

Pass a complete Hook as bytes or text. Embedded shaders and textures are loaded
once. For a Hook declaring `//!PARAM PTS` with `//!TYPE DYNAMIC float`, asslayer
updates the absolute media time in seconds on each redraw, including a paused
seek. Pass `playback_time` to install a new Hook at a specific time. Omitting
it continues the current overlay clock.

```python
from pathlib import Path
from asslayer import ApplicationController

ctrl = ApplicationController()
try:
    ctrl.set_status(paused=True)
    ctrl.set_hook_input(Path("song.hook").read_bytes(), playback_time=76.5)
    ctrl.start()
    input("Press Enter to play\n")
    ctrl.set_status(paused=False)
    input("Press Enter to close\n")
finally:
    ctrl.stop()
    ctrl.join()
```

A self-contained Hook can publish its conservative drawing bounds through six
dynamic float parameters. Initialize `OVERLAY_LEFT`, `OVERLAY_TOP`,
`OVERLAY_RIGHT` and `OVERLAY_BOTTOM` to the normalized canvas edges. Initialize
`OVERLAY_CANVAS_W` and `OVERLAY_CANVAS_H` to zero. For a crop, asslayer supplies
the full canvas size in pixels and replaces left and top with the aligned crop
origin in normalized units. The Hook uses these values to map local pixels to
full-canvas coordinates. Hooks without the parameters use the full surface.

Hook playback requires a libplacebo-compatible Vulkan device. The input is a
transparent RGBA canvas at the overlay's dimensions. Hooks that draw their own
content can overlay any desktop application. Hooks that sample the background
see transparent black. The rendered texture uses premultiplied alpha for
compositing. Unlocked Hooks support dragging and the context menu over tiles containing
visible pixels. Transparent tiles pass clicks through to the desktop.

## Test a Hook or shader scene interactively

From this checkout, use the [playback script](https://github.com/sitiyou/asslayer/blob/main/scripts/play-shader-scene.py)
in a running Wayland session:

```sh
python scripts/play-shader-scene.py song.hook
python scripts/play-shader-scene.py chorus-resources
python scripts/play-shader-scene.py song_scene.py --factory build_scene
```

A resource directory comes from `Scene.export_resources()`. A factory
takes no arguments and returns a `kara_templater.Scene`. Use an environment
with kara-templater v2 installed for the factory command. The resource and
factory modes use `glslc` to compile SPIR-V for `set_shader_input()`.

The overlay starts paused. Enter an absolute time in seconds to seek, `p`
to toggle playback, `h` to toggle visibility, `r` to reset drag or `q`
to quit. With a timed Hook or scene, seeking while paused should redraw the
chosen time. The script's `--fps` controls the overlay redraw rate.

## License

GPL-3.0-only. See [LICENSE](https://github.com/sitiyou/asslayer/blob/main/LICENSE) and the
[vendored Dear ImGui license](https://github.com/sitiyou/asslayer/blob/main/vendor/imgui/LICENSE.txt).
