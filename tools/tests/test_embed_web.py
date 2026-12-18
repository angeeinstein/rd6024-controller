"""Tests for embed_web (no npm needed: they embed a small dist folder made here). Run from the
repository root:

    python -m unittest discover -s tools/tests -v
"""

import gzip
import io
import os
import re
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

TOOLS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, os.path.abspath(TOOLS))

import embed_web  # noqa: E402

INDEX = b"<!doctype html><title>RD6024</title><script type=module src=/assets/index.ab12cd34.js></script>"
JS = b"console.log('rd6024');\n" * 50
CSS = b"body{margin:0}\n"


def make_root(tmp: str) -> Path:
    """A repository-like folder with a built web/dist."""
    root = Path(tmp)
    dist = root / "web" / "dist"
    (dist / "assets").mkdir(parents=True)
    (dist / "index.html").write_bytes(INDEX)
    (dist / "assets" / "index.ab12cd34.js").write_bytes(JS)
    (dist / "assets" / "index.ef56ab78.css").write_bytes(CSS)
    (dist / "favicon.svg").write_bytes(b"<svg/>")
    (dist / embed_web.STAMP_NAME).write_text("stamp", encoding="utf-8")
    return root


class CollectTest(unittest.TestCase):
    def test_files_paths_mime_and_cache_flags(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = make_root(tmp)
            assets = embed_web.collect(root / "web" / "dist")
            by = {a.path: a for a in assets}
            self.assertEqual(sorted(by), ["/assets/index.ab12cd34.js", "/assets/index.ef56ab78.css", "/favicon.svg", "/index.html"])
            # the build stamp (a dot file) is not served
            self.assertNotIn("/" + embed_web.STAMP_NAME, by)
            self.assertEqual(by["/index.html"].mime, "text/html; charset=utf-8")
            self.assertEqual(by["/assets/index.ab12cd34.js"].mime, "text/javascript; charset=utf-8")
            self.assertEqual(by["/assets/index.ef56ab78.css"].mime, "text/css; charset=utf-8")
            self.assertEqual(by["/favicon.svg"].mime, "image/svg+xml")
            self.assertTrue(by["/assets/index.ab12cd34.js"].immutable)
            self.assertFalse(by["/index.html"].immutable)
            self.assertFalse(by["/favicon.svg"].immutable)
            self.assertEqual(embed_web.mime_of("x.unknown"), "application/octet-stream")

    def test_gzip_is_level_9_reproducible_and_round_trips(self):
        a = embed_web.gzip_bytes(JS)
        self.assertEqual(a, embed_web.gzip_bytes(JS))
        self.assertEqual(gzip.decompress(a), JS)
        self.assertEqual(a[4:8], b"\0\0\0\0")  # mtime 0
        self.assertEqual(a[8], 2)  # XFL 2: maximum compression
        self.assertLess(len(a), len(JS))

    def test_missing_index_is_a_clear_error(self):
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaisesRegex(embed_web.EmbedError, "not been built"):
                embed_web.collect(Path(tmp))


class HashTest(unittest.TestCase):
    def test_hash_is_12_hex_and_follows_the_content(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = make_root(tmp)
            dist = root / "web" / "dist"
            h1 = embed_web.ui_hash(embed_web.collect(dist))
            self.assertRegex(h1, r"^[0-9a-f]{12}$")
            self.assertEqual(h1, embed_web.ui_hash(embed_web.collect(dist)))
            (dist / "index.html").write_bytes(INDEX + b" ")
            self.assertNotEqual(h1, embed_web.ui_hash(embed_web.collect(dist)))

    def test_hash_does_not_depend_on_order(self):
        with tempfile.TemporaryDirectory() as tmp:
            assets = embed_web.collect(make_root(tmp) / "web" / "dist")
            self.assertEqual(embed_web.ui_hash(assets), embed_web.ui_hash(list(reversed(assets))))


class RenderTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = make_root(self.tmp.name)
        self.dist = self.root / "web" / "dist"
        self.out = self.root / "src" / "generated"

    def tearDown(self):
        self.tmp.cleanup()

    def test_header_and_table(self):
        res = embed_web.embed(self.dist, self.out)
        h = (self.out / "web_assets.h").read_text(encoding="utf-8")
        c = (self.out / "web_assets.c").read_text(encoding="utf-8")
        self.assertIn(f'#define WEB_UI_HASH "{res.ui_hash}"', h)
        self.assertIn("#define WEB_ASSETS_COUNT 4", h)
        self.assertIn(f"#define WEB_ASSETS_GZIP_BYTES {res.gz_total}", h)
        self.assertIn('extern "C"', h)
        self.assertIn('{"/index.html", "text/html; charset=utf-8", web_asset_3, sizeof web_asset_3, false}', c)
        self.assertIn('{"/assets/index.ab12cd34.js", "text/javascript; charset=utf-8", web_asset_0, sizeof web_asset_0, true}', c)

    def test_the_arrays_hold_the_gzipped_bytes(self):
        res = embed_web.embed(self.dist, self.out)
        c = (self.out / "web_assets.c").read_text(encoding="utf-8")
        for i, a in enumerate(res.assets):
            m = re.search(r"static const uint8_t web_asset_%d\[(\d+)\] = \{\n(.*?)\n\};" % i, c, re.S)
            self.assertIsNotNone(m, a.path)
            data = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-f]{2})", m.group(2)))
            self.assertEqual(int(m.group(1)), len(data))
            self.assertEqual(gzip.decompress(data), a.raw)

    def test_rewrites_only_on_change(self):
        res = embed_web.embed(self.dist, self.out)
        self.assertEqual(len(res.written), 2)
        c = self.out / "web_assets.c"
        os.utime(c, (1_000_000, 1_000_000))
        res = embed_web.embed(self.dist, self.out)
        self.assertEqual(res.written, [])
        self.assertEqual(c.stat().st_mtime, 1_000_000)
        (self.dist / "assets" / "index.ab12cd34.js").write_bytes(JS + b"//")
        res = embed_web.embed(self.dist, self.out)
        self.assertEqual(sorted(p.name for p in res.written), ["web_assets.c", "web_assets.h"])

    def test_check_finds_stale_files_and_writes_nothing(self):
        res = embed_web.embed(self.dist, self.out, check=True)
        self.assertEqual(len(res.stale), 2)
        self.assertFalse(self.out.exists())
        embed_web.embed(self.dist, self.out)
        self.assertEqual(embed_web.embed(self.dist, self.out, check=True).stale, [])
        (self.dist / "index.html").write_bytes(INDEX + b"<!-- -->")
        self.assertEqual(len(embed_web.embed(self.dist, self.out, check=True).stale), 2)

    def test_main_skip_build_and_check(self):
        out = io.StringIO()
        with redirect_stdout(out):
            self.assertEqual(embed_web.main(["--skip-build", "--check"], root=self.root), 1)
            self.assertEqual(embed_web.main(["--skip-build"], root=self.root), 0)
            self.assertEqual(embed_web.main(["--skip-build", "--check"], root=self.root), 0)
        self.assertIn("gzipped", out.getvalue())
        self.assertIn("up to date", out.getvalue())


class BuildTest(unittest.TestCase):
    def test_build_needed_follows_the_sources(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = make_root(tmp)
            web = root / "web"
            (web / "src").mkdir()
            (web / "src" / "main.tsx").write_text("x", encoding="utf-8")
            (web / "package-lock.json").write_text("{}", encoding="utf-8")
            self.assertTrue(embed_web.build_needed(web))  # the stamp does not match
            (web / "dist" / embed_web.STAMP_NAME).write_text(embed_web.source_hash(web), encoding="utf-8")
            self.assertFalse(embed_web.build_needed(web))
            (web / "src" / "main.tsx").write_text("y", encoding="utf-8")
            self.assertTrue(embed_web.build_needed(web))
            (web / "src" / "main.tsx").write_text("x", encoding="utf-8")
            self.assertFalse(embed_web.build_needed(web))
            (web / "src" / "new.ts").write_text("", encoding="utf-8")
            self.assertTrue(embed_web.build_needed(web))

    def test_missing_node_says_what_to_do(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = make_root(tmp)
            (root / "web" / "src").mkdir()
            err = io.StringIO()
            with mock.patch.object(embed_web.shutil, "which", return_value=None), redirect_stderr(err), redirect_stdout(io.StringIO()):
                self.assertEqual(embed_web.main([], root=root), 2)
            self.assertIn("Node.js 18+ is needed to build the firmware's web UI", err.getvalue())

    def test_old_node_is_refused(self):
        fake = mock.Mock(stdout="v16.20.0\n")
        with mock.patch.object(embed_web.shutil, "which", return_value="/usr/bin/node"), mock.patch.object(embed_web.subprocess, "run", return_value=fake):
            with self.assertRaisesRegex(embed_web.EmbedError, "Found Node.js v16.20.0"):
                embed_web.find_node()


if __name__ == "__main__":
    unittest.main()
