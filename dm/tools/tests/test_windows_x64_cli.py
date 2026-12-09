"""Windows 11 x64 packing script (scripts/build_windows_x64_from_nsp.py): --check JSON output, game.tsv profile name lookup, DM_TARGET=x64 module rewriting, hinted CJK shared font extraction, locale -> DM_LANG mapping, and bundle generation without game files."""
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]
SCRIPT = REPO / 'scripts/build_windows_x64_from_nsp.py'
spec = importlib.util.spec_from_file_location('build_windows_x64_from_nsp', SCRIPT)
assert spec and spec.loader
bw = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bw)

sys.path.insert(0, str(REPO / 'dm/tools/tests'))
import test_patch_nso_x64 as px64   # noqa: E402


class WindowsX64Packer(unittest.TestCase):
    @staticmethod
    def _make_ttf(path: Path, is_hinted: bool, has_cjk: bool) -> Path:
        from fontTools.fontBuilder import FontBuilder
        from fontTools.pens.ttGlyphPen import TTGlyphPen
        from fontTools.ttLib import newTable
        fb = FontBuilder(1000, isTTF=True)
        fb.setupGlyphOrder(['.notdef', 'A'])
        cmap = {0x41: 'A', **({cp: 'A' for cp in bw.CJK_PROBE_CODEPOINTS} if has_cjk else {})}
        fb.setupCharacterMap(cmap)
        pen = TTGlyphPen(None); pen.moveTo((0, 0)); pen.lineTo((500, 0)); pen.lineTo((500, 700)); pen.closePath()
        fb.setupGlyf({'.notdef': TTGlyphPen(None).glyph(), 'A': pen.glyph()})
        fb.setupHorizontalMetrics({'.notdef': (500, 0), 'A': (500, 0)})
        fb.setupHorizontalHeader(ascent=800, descent=-200)
        fb.setupNameTable({'familyName': 'TestFont', 'styleName': 'Regular'})
        fb.setupOS2(); fb.setupPost()
        if is_hinted:
            for tag in ('fpgm', 'prep'):
                t = newTable(tag); t.decompile(b'\x00', fb.font); fb.font[tag] = t
        fb.save(path)
        return path

    def test_check_prints_valid_json(self):
        r = subprocess.run([sys.executable, str(SCRIPT), '--check', '--gfx', 'null'],
                           capture_output=True, text=True, encoding='utf-8')
        self.assertIn(r.returncode, (0, 1), r.stderr)
        payload = json.loads(r.stdout)
        self.assertIn('ready', payload)
        self.assertIn('toolchains', payload)

    def test_reads_profile_name_from_game_tsv(self):
        self.assertEqual(bw.read_profile_name('010015100B514000'), 'Super Mario Bros. Wonder')
        self.assertEqual(bw.read_profile_name('FFFFFFFFFFFFFFFF'), 'FFFFFFFFFFFFFFFF')

    def test_rewrites_x64_modules_with_three_arg_patch_nso_and_caches(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            exefs = root / 'ExeFS'; exefs.mkdir()
            (exefs / 'main').write_bytes(px64.synthetic_nso())
            out = bw.rewrite_x64_modules(exefs, root / 'patched_x64_v0', '010015100B514000', 'text')
            self.assertTrue((out / 'main.patched.bin').is_file())
            self.assertTrue((out / 'main.fixups.tsv').is_file())
            self.assertTrue((root / 'patched_x64_v0.key').is_file())
            mtime = (out / 'main.patched.bin').stat().st_mtime_ns
            bw.rewrite_x64_modules(exefs, out, '010015100B514000', 'text')
            self.assertEqual((out / 'main.patched.bin').stat().st_mtime_ns, mtime)

    def test_ensure_fonts_extracts_cjk_ttc_and_pack_output_writes_launch_bat(self):
        from fontTools.ttLib import TTCollection, TTFont
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            latin = self._make_ttf(root / 'arial.ttf', True, False)
            cjk = self._make_ttf(root / 'msyh_face0.ttf', True, True)
            ttc_path = root / 'msyh.ttc'
            ttc = TTCollection(); ttc.fonts = [TTFont(cjk), TTFont(latin)]; ttc.save(ttc_path)

            font_dir = root / 'font'; font_dir.mkdir()
            shutil.copyfile(latin, font_dir / 'standard.ttf')
            bw.ensure_fonts(font_dir, candidates=[str(ttc_path), str(latin)])
            self.assertEqual(bw._inspect_ttf(font_dir / 'standard.ttf'), (True, True))

            self.assertEqual(bw.map_locale_to_dm_lang('zh_CN.UTF-8'), 'zh-Hans')
            self.assertEqual(bw.map_locale_to_dm_lang('zh_TW.UTF-8'), 'zh-Hant')
            self.assertEqual(bw.map_locale_to_dm_lang('ja_JP.UTF-8'), 'ja')
            self.assertEqual(bw.map_locale_to_dm_lang('C'), 'en-US')

            exe = root / 'dmhost_x64_010015100B514000.exe'; exe.write_bytes(b'MZ')
            code = root / 'code_in'; code.mkdir(); (code / 'main.patched.bin').write_bytes(b'\x00')
            bundle = root / 'bundle'
            bw.pack_output(
                out_dir=bundle,
                exe_path=exe,
                tid='010015100B514000',
                game_name='Super Mario Bros. Wonder',
                code_dir=code,
                romfs_path=None,
                spv_dir=None,
                font_dir=font_dir,
                aoc_dir=None,
                save_dir=root / 'save',
                cache_file=root / 'cache' / 'pipeline.cache',
                portable=True,
                progress_mode='text',
                default_lang='zh-Hans',
            )
            bat = (bundle / 'Launch.bat').read_text(encoding='utf-8')
            self.assertIn('if not defined DM_LANG set "DM_LANG=zh-Hans"', bat)
            manifest = json.loads((bundle / 'dm-win-x64.json').read_text(encoding='utf-8'))
            self.assertEqual(manifest['defaultLang'], 'zh-Hans')
            self.assertEqual(manifest['engine'], 'windows_x64')


if __name__ == '__main__':
    unittest.main()
