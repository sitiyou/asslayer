#!/usr/bin/env python3
"""Play an mpv .hook, a kara-templater resource directory, or a Python Scene factory."""

import argparse
import json
import math
import runpy
import subprocess
import sys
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
    parser.add_argument("--factory", help="zero-argument function in the Python file returning a kara-templater Scene")
    parser.add_argument("--fps", type=int, default=-1)
    args = parser.parse_args()
    if args.fps != -1 and args.fps < 1:
        parser.error("--fps must be positive or -1")

    scene = None
    if args.factory:
        sys.path.insert(0, str(args.source.resolve().parent))
        factory = runpy.run_path(str(args.source)).get(args.factory)
        if not callable(factory):
            parser.error(f"missing scene factory {args.factory!r}")
        scene = factory()

    controller = ApplicationController(namespace="asslayer-shader-test")

    def seek(seconds: float) -> None:
        if not math.isfinite(seconds) or not 0 <= seconds < 10_000_000:
            raise ValueError("time must be within [0, 10000000)")
        controller.set_playback_time(seconds)

    paused = True
    hidden = False
    try:
        controller.set_status(paused=paused, target_fps=args.fps)
        if scene is not None:
            with TemporaryDirectory() as tmp:
                directory = Path(tmp) / "resources"
                scene.export_resources(directory)
                submit(controller, directory)
        elif args.source.is_file():
            controller.set_hook_input(args.source.read_bytes(), playback_time=0.0)
        else:
            submit(controller, args.source)
        controller.start()
        print("Enter seconds to seek, p to pause or resume, h to hide or show, r to reset drag, q to quit.", flush=True)
        for line in sys.stdin:
            command = line.strip()
            if command == "q":
                break
            if command == "p":
                paused = not paused
                controller.set_status(paused=paused)
            elif command == "h":
                hidden = not hidden
                controller.set_status(hidden=hidden)
            elif command == "r":
                controller.reset_drag()
            elif command:
                try:
                    seek(float(command))
                except ValueError as error:
                    print(error)
    except KeyboardInterrupt:
        pass
    finally:
        controller.stop()
        controller.join()


if __name__ == "__main__":
    main()
