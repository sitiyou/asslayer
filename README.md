# asslayer

Wayland desktop overlays for ASS subtitles and mpv shader Hooks, rendered with libass, libplacebo and Vulkan.
Python applications can supply ASS content, control playback and visibility,
and provide interactive menus. Requires a compositor supporting wlr-layer-shell.

## Install

Requires Python 3.14+, a C++20 compiler, Meson 1.3+, Ninja, pkg-config,
Wayland (including wayland-scanner), Vulkan headers and loader, shaderc
(including glslc), libass, libplacebo 6.338 or later with Vulkan support, and fontconfig. Install the development headers
for these libraries when building from source.

From a source checkout:

```bash
uv venv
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
    ctrl.set_ass_input(Path("subtitles.ass").read_text())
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

Call `ctrl.clear_input()` on a track change to clear ASS or shader lyrics while awaiting the next input. Playback and drag state carry over.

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

From this checkout, run `python scripts/play-shader-scene.py song.hook`.
Type a time in seconds to seek, `p` to play or pause, and `q` to quit.
A self-contained overlay Hook can declare its conservative drawing bounds with six dynamic float parameters. Initialize `OVERLAY_LEFT/TOP/RIGHT/BOTTOM` (four separate parameters) to normalized canvas edges and `OVERLAY_CANVAS_W/H` to zero. When cropping, asslayer sets the canvas dimensions in pixels and replaces left/top with the aligned crop origin in normalized units. The Hook maps local pixels back to full-canvas coordinates for drawing. Without these parameters asslayer renders the full surface.

Hook playback requires a libplacebo-compatible Vulkan device. The input is a
transparent RGBA canvas at the overlay's dimensions. Hooks that draw their own
content can overlay any desktop application. Hooks that sample the background
see transparent black. The rendered texture uses premultiplied alpha for
compositing. Unlocked Hooks support dragging and the context menu over tiles containing
visible pixels. Transparent tiles pass clicks through to the desktop.

## Continuous shader overlays

Open a resource directory from kara-templater's `Scene.export_resources` with
`python scripts/play-shader-scene.py chorus-resources`. Enter an absolute song time
in seconds to seek, or enter `p` to toggle playback. The same pipeline and
textures serve every time in the exported interval.

To evaluate Python callbacks at each requested timestamp, put a zero-argument Scene
factory in a Python file and run it in an environment with kara-templater and
asslayer installed:

```sh
python scripts/play-shader-scene.py song_scene.py --factory build_scene --fps 60
```

The producer queries the factory's prepared Scene at the requested media time.
During playback it uses a monotonic clock and skips expired samples when
evaluation takes longer than a refresh interval. Each sample is submitted with
`set_shader_input(..., playback_time=seconds)` so the render thread presents
the matching resources and clock together. The renderer can reuse unchanged
SPIR-V and textures across samples. Portable scenes can seek directly with
`set_playback_time(seconds)`.

## License

GPL-3.0-only. See LICENSE. Vendored Dear ImGui retains its own license in
`vendor/imgui/LICENSE.txt`.
