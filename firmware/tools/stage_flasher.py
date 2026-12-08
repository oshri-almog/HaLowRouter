#!/usr/bin/env python3
"""Copy built firmware into the web flasher (docs/flasher), one folder per hardware type.

    python firmware/tools/stage_flasher.py [--out DIR] [rc32] [xiao] [xiao-elecrow]

Build first (release builds with -Clean): .\\build.ps1 -Clean, .\\build.ps1 -Board xiao -Clean,
.\\build.ps1 -Board xiao -XiaoModule elecrow -Clean. With no names, every variant whose build
exists is staged. For each one:
  - the application goes to docs/flasher/firmware.bin (rc32, the manifest old links use) or
    docs/flasher/<variant>/firmware.bin, with a manifest.json carrying its version;
  - its image tag (HLRBOARD=..;HLRHALOW=..;) must match the variant, so a wrong file never
    lands in the wrong folder;
  - bootloader.bin and partitions.bin are shared by every variant: they must be byte-identical
    to the copies in docs/flasher (refreshed from the rc32 build);
  - Morse images (the XIAO ones) get LICENSE-MorseMicroBDL.txt next to them (the license asks
    for a copy with every redistribution).
docs/flasher/variants.json lists the hardware; the page shows a variant as installable only
when its manifest and application exist.
"""
import argparse, hashlib, json, os, re, shutil, sys

HERE = os.path.dirname(os.path.abspath(__file__))
FW = os.path.dirname(HERE)
ROOT = os.path.dirname(FW)

VARIANTS = {   # id: (build folder, app file, image tag board, backend, flasher subfolder)
    "rc32": ("build", "HaLowRouter.ino.bin", "rc32", "heltec", ""),
    "xiao": (os.path.join("build", "xiao"), "HaLowRouter-xiao.bin", "xiao", "morse", "xiao"),
    "xiao-elecrow": (os.path.join("build", "xiao-elecrow"), "HaLowRouter-xiao-elecrow.bin", "xiaoe", "morse", "xiao-elecrow"),
}
LICENSE = os.path.join(FW, "boards", "xiao", "LICENSE-MorseMicroBDL.txt")
BOOT_APP0 = os.path.join(os.environ.get("LOCALAPPDATA", ""), "HaLowRouter-sdk", "hardware", "heltec", "esp_halow",
                         "tools", "partitions", "boot_app0.bin")   # build.ps1 takes it from the core too


def md5(p):
    with open(p, "rb") as f:
        return hashlib.md5(f.read()).hexdigest()


def app_info(path):
    b = open(path, "rb").read()
    if not b or b[0] != 0xE9:
        raise SystemExit(f"{path}: not an ESP32 application image")
    tags = set(re.findall(rb"HLRBOARD=([a-z0-9_]+);HLRHALOW=([a-z0-9_]+);", b))
    if len(tags) != 1:
        raise SystemExit(f"{path}: expected one HLRBOARD tag, found {sorted(tags)}")
    board, backend = (t.decode() for t in tags.pop())
    # The app descriptor carries the ESP-IDF version, not ours: FW_VERSION from config.h, which
    # must end a string in the image, not right after a digit or a dot (the image was built from
    # this tree). The linker may keep it only as the tail of a longer string ("HaLowRouter/1.4.0").
    m = re.search(r'#define\s+FW_VERSION\s+"([^"]+)"', open(os.path.join(FW, "HaLowRouter", "config.h")).read())
    ver = m.group(1) if m else ""
    if ver and not re.search(rb"(?<![0-9.])" + re.escape(ver.encode()) + rb"\0", b):
        raise SystemExit(f"{path}: FW_VERSION {ver} (config.h) not found in the image: rebuild it from this tree")
    return board, backend, ver


def manifest(version, shared_prefix):
    return {
        "name": "HaLowRouter",
        "version": version,
        "new_install_prompt_erase": True,   # False makes ESP Web Tools erase the whole chip (and the RC32 HaLow license) without asking
        "builds": [{"chipFamily": "ESP32-S3", "parts": [
            {"path": shared_prefix + "bootloader.bin", "offset": 0},
            {"path": shared_prefix + "partitions.bin", "offset": 32768},
            {"path": shared_prefix + "boot_app0.bin", "offset": 57344},
            {"path": "firmware.bin", "offset": 65536},
        ]}],
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("variants", nargs="*", help="rc32, xiao, xiao-elecrow (default: every one that is built)")
    ap.add_argument("--out", default=os.path.join(ROOT, "docs", "flasher"), help="flasher folder (default docs/flasher)")
    a = ap.parse_args()
    names = a.variants or [v for v, d in VARIANTS.items() if os.path.exists(os.path.join(FW, d[0], d[1]))]
    bad = [n for n in names if n not in VARIANTS]
    if bad:
        raise SystemExit(f"unknown variant(s) {bad}; known: {list(VARIANTS)}")
    out = a.out
    shared_src = {   # the shared parts: from the rc32 build when it is staged, else the ones in out
        "bootloader.bin": os.path.join(FW, "build", "HaLowRouter.ino.bootloader.bin") if "rc32" in names else os.path.join(out, "bootloader.bin"),
        "partitions.bin": os.path.join(FW, "build", "HaLowRouter.ino.partitions.bin") if "rc32" in names else os.path.join(out, "partitions.bin"),
        "boot_app0.bin": BOOT_APP0 if os.path.exists(BOOT_APP0) else os.path.join(out, "boot_app0.bin"),
    }

    # 1) check everything; nothing is written until every variant passes
    plan, versions = [], {}
    for k, p in shared_src.items():
        if not os.path.exists(p):
            raise SystemExit(f"{k}: {p} missing (build rc32, or stage into a folder that has it)")
    for n in names:
        folder, app, want_board, want_backend, sub = VARIANTS[n]
        bdir = os.path.join(FW, folder)
        src = os.path.join(bdir, app)
        if not os.path.exists(src):
            raise SystemExit(f"{n}: {src} not built")
        board, backend, ver = app_info(src)
        if (board, backend) != (want_board, want_backend):
            raise SystemExit(f"{n}: {src} is tagged {board}/{backend}, expected {want_board}/{want_backend}")
        if not ver:
            raise SystemExit(f"{n}: no version in {src}")
        for part, shared in (("HaLowRouter.ino.bootloader.bin", "bootloader.bin"), ("HaLowRouter.ino.partitions.bin", "partitions.bin")):
            p = os.path.join(bdir, part)
            if os.path.exists(p) and md5(p) != md5(shared_src[shared]):
                raise SystemExit(f"{n}: its {part} differs from the shared {shared}; the variants must share them")
        plan.append((n, src, sub, board, backend, ver))
        versions[n] = ver
    # variants already in out but not restaged: the shared parts must still suit them
    for n, (folder, app, _b, _h, sub) in VARIANTS.items():
        if n in names or not os.path.exists(os.path.join(out, sub, "firmware.bin") if sub else os.path.join(out, "firmware.bin")):
            continue
        for shared in ("bootloader.bin", "partitions.bin"):
            old = os.path.join(out, shared)
            if os.path.exists(old) and md5(old) != md5(shared_src[shared]):
                raise SystemExit(f"{n} is staged in {out} but not in this run, and the new {shared} differs: stage it too")
    if len(set(versions.values())) > 1:
        print(f"warning: the staged variants have different versions: {versions}", file=sys.stderr)

    # 2) write
    os.makedirs(out, exist_ok=True)
    for k, p in shared_src.items():
        if os.path.abspath(p) != os.path.abspath(os.path.join(out, k)):
            shutil.copyfile(p, os.path.join(out, k))
    for n, src, sub, board, backend, ver in plan:
        dst_dir = os.path.join(out, sub) if sub else out
        os.makedirs(dst_dir, exist_ok=True)
        shutil.copyfile(src, os.path.join(dst_dir, "firmware.bin"))
        with open(os.path.join(dst_dir, "manifest.json"), "w", newline="\n") as f:
            json.dump(manifest(ver, "../" if sub else ""), f, indent=2)
            f.write("\n")
        if backend == "morse":
            shutil.copyfile(LICENSE, os.path.join(out, "LICENSE-MorseMicroBDL.txt"))
        print(f"{n}: {ver} ({board}/{backend}) -> {os.path.relpath(dst_dir, ROOT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
