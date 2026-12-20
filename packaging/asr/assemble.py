#!/usr/bin/env python3
"""Assemble an optional Windows C API host bundle from local files; no network."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil

from assets import HERE, manifest, verify


def assemble(root, exe, engine_dll, payload, vad=None, vad_file=None):
    pins = manifest()
    root, exe, engine_dll, payload = Path(root), Path(exe), Path(engine_dll), Path(payload)
    if vad not in (None, "v6.2.3") or bool(vad) != bool(vad_file):
        raise ValueError("VAD requires both --vad v6.2.3 and --vad-file; default is no VAD")
    targets = (payload / "asr", payload / "licenses/asr")
    for target in targets:
        if target.exists() or target.is_symlink():
            raise ValueError(f"Use a fresh ASR destination (avoids stale DLLs/models): {target}")
    if not (root / "include/sherpa-onnx/c-api/c-api.h").is_file():
        raise ValueError("SHERPA_ONNX_ROOT must be the full Windows package, including c-api.h")
    built = {pins["host"]["name"]: exe, pins["host"]["engine_dll"]: engine_dll}
    for name, source in built.items():
        if not source.is_file() or source.stat().st_size == 0:
            raise ValueError(f"Missing or empty built MSVC {name}: {source}")
    runtime = []
    for name in pins["runtime"]["ship"]:
        if name in built:
            continue
        source = root / "lib" / name
        pin = pins["runtime"]["lib_files"].get(name)
        if pin is None or not source.is_file() or source.stat().st_size != pin:
            raise ValueError(f"Missing/wrong-size pinned Windows DLL: {source}")
        runtime.append((source, targets[0] / name))
    license_root = HERE.parent / "licenses/asr"
    for name, pin in pins["licenses"].items():
        verify(license_root / name, pin)
    notice = license_root / "NOTICE.txt"
    if not notice.is_file():
        raise ValueError(f"Missing bundle notice: {notice}")
    if vad:
        verify(vad_file, pins["assets"]["vad-v6.2.3"])
        runtime.append((Path(vad_file), targets[0] / "silero_vad.onnx"))
    # Preflight all inputs before writing; copy only this explicit runtime allowlist.
    for target in targets:
        target.mkdir(parents=True)
    for name, source in built.items():
        target = targets[0] / name
        shutil.copyfile(source, target)
        with target.open("rb") as stream:
            print(f"{name} SHA256: {hashlib.file_digest(stream, 'sha256').hexdigest()}")
    for source, target in runtime:
        shutil.copyfile(source, target)
    for name in [*pins["licenses"], "NOTICE.txt"]:
        shutil.copyfile(license_root / name, targets[1] / name)
    print(f"Assembled {targets[0]}; VAD: {vad or 'absent (optional)'}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sherpa-onnx-root", type=Path, default=os.environ.get("SHERPA_ONNX_ROOT"))
    parser.add_argument("--exe", type=Path, required=True, help="built MSVC /MT host")
    parser.add_argument("--engine-dll", type=Path, required=True, help="built MSVC /MT subrec_asr_engine.dll")
    parser.add_argument("--payload", type=Path, required=True)
    parser.add_argument("--vad", choices=["v6.2.3"], help="selected installer default v6.2.3; optional, requires --vad-file")
    parser.add_argument("--vad-file", type=Path)
    args = parser.parse_args()
    if args.sherpa_onnx_root is None:
        parser.error("provide SHERPA_ONNX_ROOT or --sherpa-onnx-root")
    try:
        assemble(args.sherpa_onnx_root, args.exe, args.engine_dll, args.payload, args.vad, args.vad_file)
    except (OSError, ValueError) as error:
        parser.exit(1, f"ASR assembly failed: {error}\n")


if __name__ == "__main__":
    main()
