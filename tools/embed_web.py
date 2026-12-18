#!/usr/bin/env python3
"""Build the web UI and embed it in the firmware image.

Runs ``npm ci`` (when web/node_modules is missing or web/package-lock.json changed) and
``npm run build`` in web/ (only when the web sources changed since the last build), gzips every
file of web/dist (level 9, mtime 0, so the output is reproducible) and writes

    src/generated/web_assets.c   one byte array per file and the table web_assets[]
    src/generated/web_assets.h   the table's type, WEB_UI_HASH, the count and the total size

The table has, per file: the URL path, the MIME type, the gzipped bytes and their length, and
whether the file may be cached for ever (hashed files under /assets/: yes; index.html: no).
WEB_UI_HASH is the first 12 hex digits of a SHA-1 over every file's path and content; the
firmware reports it in /api/status, and an open page reloads when it changes.

The generated files are only rewritten when their content changes, so an unchanged UI does not
recompile them.

Usage (from the repository root):
    python tools/embed_web.py              build if needed, then embed
    python tools/embed_web.py --skip-build embed the existing web/dist
    python tools/embed_web.py --check      exit 1 if the generated files are out of date

As a PlatformIO pre-build script (extra_scripts = pre:tools/embed_web.py) it runs the same
steps and stops the build on an error.

Python 3.9+, standard library only. (No `from __future__ import annotations`: dataclasses with
string annotations fail when SCons executes this file as an extra script.)
"""


import argparse
import gzip
import hashlib
import os
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Iterable, List, Optional, Sequence, Tuple

NODE_MIN_MAJOR = 18
NODE_MISSING = (
    "Node.js {min}+ is needed to build the firmware's web UI (see web/README.md). "
    "Install it from https://nodejs.org (the LTS version), open a new terminal and build again. "
    "To embed a web/dist built elsewhere, run: python tools/embed_web.py --skip-build"
)

# What the build depends on: a change in any of these rebuilds the UI.
SOURCE_DIRS = ("src", "public")
SOURCE_FILES = (
    "index.html",
    "package.json",
    "package-lock.json",
    "vite.config.ts",
    "tsconfig.json",
    "tsconfig.app.json",
    "tsconfig.node.json",
)
STAMP_NAME = ".source-hash"  # in web/dist; dot files are not embedded
LOCK_STAMP_NAME = ".rd6024-lock-hash"  # in web/node_modules

MIME = {
    ".html": "text/html; charset=utf-8",
    ".js": "text/javascript; charset=utf-8",
    ".mjs": "text/javascript; charset=utf-8",
    ".css": "text/css; charset=utf-8",
    ".json": "application/json",
    ".map": "application/json",
    ".svg": "image/svg+xml",
    ".png": "image/png",
    ".jpg": "image/jpeg",
    ".jpeg": "image/jpeg",
    ".webp": "image/webp",
    ".gif": "image/gif",
    ".ico": "image/x-icon",
    ".woff2": "font/woff2",
    ".woff": "font/woff",
    ".txt": "text/plain; charset=utf-8",
    ".md": "text/markdown; charset=utf-8",
    ".webmanifest": "application/manifest+json",
    ".wasm": "application/wasm",
}

BYTES_PER_LINE = 20


class EmbedError(Exception):
    """A problem with a plain sentence for the person building."""


@dataclass(frozen=True)
class Asset:
    path: str  # URL path, e.g. "/assets/index.ab12cd34.js"
    mime: str
    raw: bytes
    gz: bytes
    immutable: bool


# ---------------------------------------------------------------------------- embedding

def mime_of(name: str) -> str:
    return MIME.get(Path(name).suffix.lower(), "application/octet-stream")


def gzip_bytes(data: bytes) -> bytes:
    """Gzip at level 9 with mtime 0 and no file name: the same input gives the same output."""
    return gzip.compress(data, compresslevel=9, mtime=0)


def collect(dist: Path) -> List[Asset]:
    """Every file of the built UI, sorted by path. Dot files (the build stamp) are left out."""
    if not (dist / "index.html").is_file():
        raise EmbedError(f"{dist / 'index.html'} is missing: the web UI has not been built.")
    assets: List[Asset] = []
    for f in sorted(dist.rglob("*")):
        if not f.is_file():
            continue
        rel = f.relative_to(dist).as_posix()
        if any(part.startswith(".") for part in rel.split("/")):
            continue
        raw = f.read_bytes()
        assets.append(
            Asset(
                path="/" + rel,
                mime=mime_of(rel),
                raw=raw,
                gz=gzip_bytes(raw),
                immutable=rel.startswith("assets/"),
            )
        )
    return assets


def ui_hash(assets: Iterable[Asset]) -> str:
    """First 12 hex digits of a SHA-1 over every file's path and content (not the gzip bytes,
    which can differ between zlib versions for the same UI)."""
    h = hashlib.sha1()
    for a in sorted(assets, key=lambda x: x.path):
        h.update(a.path.encode("utf-8"))
        h.update(b"\0")
        h.update(len(a.raw).to_bytes(8, "little"))
        h.update(a.raw)
    return h.hexdigest()[:12]


def c_string(s: str) -> str:
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def c_array(data: bytes) -> str:
    lines = []
    for i in range(0, len(data), BYTES_PER_LINE):
        chunk = data[i : i + BYTES_PER_LINE]
        lines.append("    " + ",".join(f"0x{b:02x}" for b in chunk) + ",")
    return "\n".join(lines)


HEADER_NOTE = "/* Generated by tools/embed_web.py from web/dist. Do not edit: run the script. */\n"


def render_h(assets: Sequence[Asset], uh: str) -> str:
    total = sum(len(a.gz) for a in assets)
    return (
        HEADER_NOTE
        + "#pragma once\n\n"
        "#include <stdbool.h>\n"
        "#include <stddef.h>\n"
        "#include <stdint.h>\n\n"
        "#ifdef __cplusplus\n"
        'extern "C" {\n'
        "#endif\n\n"
        "/* The web UI's version: changes with any file of the UI. Reported in /api/status. */\n"
        f'#define WEB_UI_HASH "{uh}"\n'
        f"#define WEB_ASSETS_COUNT {len(assets)}\n"
        f"#define WEB_ASSETS_GZIP_BYTES {total}\n\n"
        "typedef struct {\n"
        '    const char *path;      /* URL path, e.g. "/index.html" */\n'
        "    const char *mime;      /* Content-Type */\n"
        "    const uint8_t *data;   /* gzipped bytes: send with Content-Encoding: gzip */\n"
        "    size_t len;            /* length of data */\n"
        "    bool immutable;        /* hashed file name: Cache-Control: public, max-age=31536000, immutable */\n"
        "} web_asset_t;\n\n"
        "extern const web_asset_t web_assets[WEB_ASSETS_COUNT];\n"
        "#define WEB_ASSETS web_assets\n\n"
        "#ifdef __cplusplus\n"
        "}\n"
        "#endif\n"
    )


def render_c(assets: Sequence[Asset], uh: str) -> str:
    parts = [HEADER_NOTE, f"/* UI hash {uh}, {len(assets)} files, {sum(len(a.gz) for a in assets)} bytes gzipped. */\n\n"]
    parts.append('#include "web_assets.h"\n\n')
    for i, a in enumerate(assets):
        parts.append(f"/* {a.path}: {len(a.raw)} bytes, {len(a.gz)} gzipped */\n")
        parts.append(f"static const uint8_t web_asset_{i}[{len(a.gz)}] = {{\n{c_array(a.gz)}\n}};\n\n")
    parts.append("const web_asset_t web_assets[WEB_ASSETS_COUNT] = {\n")
    for i, a in enumerate(assets):
        parts.append(
            f"    {{{c_string(a.path)}, {c_string(a.mime)}, web_asset_{i}, sizeof web_asset_{i}, {'true' if a.immutable else 'false'}}},\n"
        )
    parts.append("};\n")
    return "".join(parts)


def write_if_changed(path: Path, text: str) -> bool:
    """Writes the file only when its content changes; True when it was written."""
    data = text.encode("utf-8")
    if path.is_file() and path.read_bytes() == data:
        return False
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_bytes(data)
    os.replace(tmp, path)
    return True


@dataclass
class EmbedResult:
    assets: List[Asset]
    ui_hash: str
    written: List[Path]
    stale: List[Path]

    @property
    def gz_total(self) -> int:
        return sum(len(a.gz) for a in self.assets)

    @property
    def raw_total(self) -> int:
        return sum(len(a.raw) for a in self.assets)


def embed(dist: Path, out_dir: Path, check: bool = False) -> EmbedResult:
    """Generates the C files from dist. With check, writes nothing and lists the stale files."""
    assets = collect(dist)
    uh = ui_hash(assets)
    outputs = {out_dir / "web_assets.h": render_h(assets, uh), out_dir / "web_assets.c": render_c(assets, uh)}
    written: List[Path] = []
    stale: List[Path] = []
    for p, text in outputs.items():
        if check:
            if not p.is_file() or p.read_bytes() != text.encode("utf-8"):
                stale.append(p)
        elif write_if_changed(p, text):
            written.append(p)
    return EmbedResult(assets, uh, written, stale)


# ---------------------------------------------------------------------------- building

def file_hash(paths: Iterable[Path], base: Path) -> str:
    h = hashlib.sha256()
    for p in sorted(paths, key=lambda x: x.relative_to(base).as_posix()):
        h.update(p.relative_to(base).as_posix().encode("utf-8"))
        h.update(b"\0")
        h.update(p.read_bytes())
        h.update(b"\0")
    return h.hexdigest()


def source_hash(web: Path) -> str:
    """A hash of everything the UI build depends on."""
    files: List[Path] = []
    for d in SOURCE_DIRS:
        if (web / d).is_dir():
            files += [f for f in (web / d).rglob("*") if f.is_file()]
    files += [web / f for f in SOURCE_FILES if (web / f).is_file()]
    return file_hash(files, web)


def lock_hash(web: Path) -> str:
    lock = web / "package-lock.json"
    return hashlib.sha256(lock.read_bytes()).hexdigest() if lock.is_file() else ""


def build_needed(web: Path) -> bool:
    stamp = web / "dist" / STAMP_NAME
    if not (web / "dist" / "index.html").is_file() or not stamp.is_file():
        return True
    return stamp.read_text(encoding="utf-8").strip() != source_hash(web)


def find_node() -> Tuple[str, str]:
    """The node and npm executables; EmbedError with the install hint if missing or too old."""
    node = shutil.which("node")
    npm = shutil.which("npm")
    msg = NODE_MISSING.format(min=NODE_MIN_MAJOR)
    if not node or not npm:
        raise EmbedError(msg)
    try:
        out = subprocess.run([node, "--version"], capture_output=True, text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError) as e:
        raise EmbedError(msg) from e
    m = re.match(r"v?(\d+)\.", out)
    if not m or int(m.group(1)) < NODE_MIN_MAJOR:
        raise EmbedError(f"Found Node.js {out}. " + msg)
    return node, npm


def run(cmd: List[str], cwd: Path, quiet: bool) -> None:
    if not quiet:
        print(f"embed_web: {' '.join(Path(cmd[0]).stem if i == 0 else c for i, c in enumerate(cmd))} (in {cwd.name}/)", flush=True)
    r = subprocess.run(cmd, cwd=str(cwd), stdout=subprocess.PIPE if quiet else None, stderr=subprocess.STDOUT if quiet else None)
    if r.returncode != 0:
        if quiet and r.stdout:
            sys.stdout.write(r.stdout.decode("utf-8", "replace"))
        raise EmbedError(f"'{' '.join(cmd[1:])}' failed in {cwd} (exit code {r.returncode}). The output above says why.")


def build(web: Path, quiet: bool = False) -> bool:
    """Builds web/dist when the sources changed. True when it built."""
    if not build_needed(web):
        return False
    _, npm = find_node()
    lock = lock_hash(web)
    lock_stamp = web / "node_modules" / LOCK_STAMP_NAME
    if not (web / "node_modules").is_dir() or not lock_stamp.is_file() or lock_stamp.read_text(encoding="utf-8").strip() != lock:
        run([npm, "ci", "--no-audit", "--no-fund"], web, quiet)
        lock_stamp.write_text(lock, encoding="utf-8")
    run([npm, "run", "build"], web, quiet)
    if not (web / "dist" / "index.html").is_file():
        raise EmbedError("npm run build finished, but web/dist/index.html is missing.")
    (web / "dist" / STAMP_NAME).write_text(source_hash(web), encoding="utf-8")
    return True


# ---------------------------------------------------------------------------- command line

def main(argv: Optional[Sequence[str]] = None, root: Optional[Path] = None) -> int:
    ap = argparse.ArgumentParser(description="Build the web UI and embed it as C arrays in src/generated/.")
    ap.add_argument("--check", action="store_true", help="write nothing; exit 1 if the generated files are out of date")
    ap.add_argument("--skip-build", action="store_true", help="do not run npm; embed the existing web/dist")
    ap.add_argument("--quiet", action="store_true", help="print only a summary (and npm's output on an error)")
    args = ap.parse_args(argv)

    root = root or Path(__file__).resolve().parent.parent
    web = root / "web"
    out_dir = root / "src" / "generated"
    try:
        if args.check:
            if not args.skip_build and build_needed(web):
                print("embed_web: the web sources changed since the last build: run python tools/embed_web.py")
                return 1
            res = embed(web / "dist", out_dir, check=True)
            if res.stale:
                print("embed_web: out of date: " + ", ".join(p.relative_to(root).as_posix() for p in res.stale))
                return 1
            print(f"embed_web: up to date (UI {res.ui_hash})")
            return 0
        built = False if args.skip_build else build(web, quiet=args.quiet)
        res = embed(web / "dist", out_dir)
    except EmbedError as e:
        print(f"embed_web: error: {e}", file=sys.stderr)
        return 2
    print(
        f"embed_web: UI {res.ui_hash}: {len(res.assets)} files, {res.raw_total / 1024:.1f} KB -> "
        f"{res.gz_total / 1024:.1f} KB gzipped"
        + (", built" if built else "")
        + (", " + ", ".join(p.name for p in res.written) + " written" if res.written else ", generated files unchanged")
    )
    return 0


def _platformio_hook() -> None:  # pragma: no cover - runs inside SCons
    env = globals()["DefaultEnvironment"]()
    root = Path(env.subst("$PROJECT_DIR"))
    if main([], root=root) != 0:
        env.Exit(1)


if "DefaultEnvironment" in globals():  # pragma: no cover - PlatformIO extra_scripts
    _platformio_hook()
elif __name__ == "__main__":
    sys.exit(main())
