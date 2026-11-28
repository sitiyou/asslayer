#!/usr/bin/env python3
"""Play a portable shader scene or query a Python Scene factory at live timestamps."""

import argparse
import json
import math
import runpy
import select
import subprocess
import sys
import time
from functools import lru_cache
from pathlib import Path
from tempfile import TemporaryDirectory

from asslayer import ApplicationController


@lru_cache(maxsize=16)
def spirv(stage: str, source: bytes) -> bytes:
    return subprocess.run(
        ["glslc", "--target-env=vulkan1.0", f"-fshader-stage={stage}", "-", "-o", "-"],
        input=source, stdout=subprocess.PIPE, check=True,
    ).stdout


def submit(controller: ApplicationController, directory: Path) -> None:
    manifest = json.loads((directory / "textures.json").read_text(encoding="utf-8"))
    vulkan = manifest.get("vulkan", {})
    if vulkan.get("version") != 1 or manifest.get("time", {}).get("version") != 1:
        raise ValueError("expected a continuous shader scene with Vulkan ABI version 1")
    defaults = {
        name: value
        for slot in manifest.get("parameters", {}).values()
        for name, value in zip(slot["uniforms"], slot["default"], strict=True)
    }
    controller.set_shader_input(
        playback_time=manifest.get("sample", manifest["time"]["start"]),
        vertex=spirv("vertex", (directory / vulkan["vertex"]).read_bytes()),
        fragment=spirv("fragment", (directory / vulkan["fragment"]).read_bytes()),
        mask=(directory / "KARAMASK.bin").read_bytes(),
        mask_size=tuple(manifest["KARAMASK"]),
        records=(directory / "KARADATA.bin").read_bytes(),
        record_size=tuple(manifest["KARADATA"]),
        material_inputs=[defaults[name] for name in vulkan["materialSlots"]],
    )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="mpv .hook file, resource directory, or Python file with --factory")
    parser.add_argument("--factory", help="zero-argument function in the Python file returning a Scene")
    parser.add_argument("--fps", type=int, default=-1)
    args = parser.parse_args()
    if args.fps != -1 and args.fps < 1:
        parser.error("--fps must be positive or -1")
    live = None
    if args.factory:
        sys.path.insert(0, str(args.source.resolve().parent))
        factory = runpy.run_path(str(args.source)).get(args.factory)
        if not callable(factory):
            parser.error(f"missing scene factory {args.factory!r}")
        live = factory().prepare_live_hook()

    controller = ApplicationController(namespace="asslayer-shader-test")

    def seek(seconds: float) -> None:
        if not math.isfinite(seconds) or not 0 <= seconds < 10_000_000:
            raise ValueError("time must be within [0, 10000000)")
        if live is None:
            controller.set_playback_time(seconds)
        else:
            with TemporaryDirectory() as tmp:
                directory = Path(tmp) / "sample"
                live.export_frame(directory, time=seconds)
                submit(controller, directory)

    position = 0.0
    epoch = None
    paused = True
    hidden = False
    period = 1 / (args.fps if args.fps > 0 else 60)
    next_tick = 0.0
    try:
        controller.set_status(paused=paused, target_fps=args.fps)
        if live is None and args.source.is_file():
            controller.set_hook_input(args.source.read_bytes(), playback_time=0.0)
        elif live is None:
            submit(controller, args.source)
        else:
            seek(position)
        controller.start()
        print("Enter seconds to seek, p to pause or resume, h to hide or show, r to reset drag, q to quit.", flush=True)
        while True:
            timeout = None if epoch is None or hidden else max(0, next_tick - time.monotonic())
            if not select.select([sys.stdin], [], [], timeout)[0]:
                now = time.monotonic()
                seek(now - epoch)
                next_tick = now + period
                continue
            line = sys.stdin.readline()
            if not line or line.strip() == "q":
                break
            command = line.strip()
            if command == "p":
                if live is None:
                    paused = not paused
                    controller.set_status(paused=paused)
                elif epoch is None:
                    next_tick = time.monotonic()
                    epoch = next_tick - position
                else:
                    position = time.monotonic() - epoch
                    epoch = None
                    seek(position)
            elif command == "h":
                hidden = not hidden
                controller.set_status(hidden=hidden)
            elif command == "r":
                controller.reset_drag()
            else:
                try:
                    seconds = float(command)
                    seek(seconds)
                except ValueError as error:
                    print(error)
                    continue
                position = seconds
                if epoch is not None:
                    epoch = time.monotonic() - position
                    next_tick = time.monotonic() + period
    except KeyboardInterrupt:
        pass
    finally:
        controller.stop()
        controller.join()


if __name__ == "__main__":
    main()
