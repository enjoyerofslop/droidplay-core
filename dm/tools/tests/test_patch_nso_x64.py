"""DM_TARGET=x64 in dm/tools/nso_asm.py and dm/tools/patch_nso.py: dynarmic executes x18, tpidr_el0, tpidrro_el0, svc, and cntpct_el0 natively, while cntvct_el0 is rewritten in place to cntpct_el0 and spin/obs gates trap through SVC #0x3FFE; in_parallel falls back sequentially when pthread_sigmask or fork is absent (Windows)."""
import ast
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]
PATCH_NSO = REPO / 'dm/tools/patch_nso.py'


def synthetic_nso() -> bytes:
    """Build a minimal 3-page uncompressed NSO0 with MOD0, empty eh_frame_hdr, and text instructions covering x18, tpidr, cntvct, svc, and a spin loop."""
    text = bytearray(0x1000)
    words = (
        0x14000002,   # 0x00: b fn (skip mod0 offset word)
        0x00001000,   # 0x04: mod0 - _start
        0xD2824692,   # 0x08: mov x18, #0x1234
        0xD53BD040,   # 0x0c: mrs x0, tpidr_el0
        0xD53BD061,   # 0x10: mrs x1, tpidrro_el0
        0xD53BE042,   # 0x14: mrs x2, cntvct_el0 -> rewritten in place to cntpct_el0 (0xD53BE022)
        0xD53BE023,   # 0x18: mrs x3, cntpct_el0
        0xD4000421,   # 0x1c: svc #0x21
        0xB94000A4,   # 0x20: spin: ldr w4, [x5]
        0x34FFFFE4,   # 0x24: cbz w4, spin
        0xD65F03C0,   # 0x28: ret
    )
    for idx, w in enumerate(words):
        struct.pack_into('<I', text, idx * 4, w)

    ro = bytearray(0x1000)
    ro[0:4] = b'MOD0'
    # dynamic=0x1000 (0x2000-0x1000), bss_start=0x1100, bss_end=0x1100, ehhdr=0x1c, ehhdr_end=0x28, modobj=0x1080
    struct.pack_into('<iiiiii', ro, 4, 0x1000, 0x1100, 0x1100, 0x1C, 0x28, 0x1080)
    ro[0x1C:0x20] = bytes((1, 0x1B, 0x03, 0x3B))
    struct.pack_into('<ii', ro, 0x20, 8, 0)   # 0 FDEs
    # Minimal symtab (1 null symbol, 24 bytes) at 0x1030 and strtab ('\0') at 0x1048
    ro[0x48:0x49] = b'\x00'

    data = bytearray(0x1000)
    # DT_SYMTAB (6) -> 0x1030, DT_STRTAB (5) -> 0x1048, DT_STRSZ (10) -> 1, DT_NULL (0) -> 0
    struct.pack_into('<QQQQQQQQ', data, 0, 6, 0x1030, 5, 0x1048, 10, 1, 0, 0)

    hdr = bytearray(0x100)
    hdr[0:4] = b'NSO0'
    off = 0x100
    for i, (seg, mem) in enumerate(((text, 0), (ro, 0x1000), (data, 0x2000))):
        struct.pack_into('<III', hdr, 0x10 + 0x10 * i, off, mem, len(seg))
        off += len(seg)
    hdr[0x40:0x60] = bytes.fromhex('c6400000' * 4) + bytes(16)
    struct.pack_into('<III', hdr, 0x60, len(text), len(ro), len(data))
    return bytes(hdr + text + ro + data)


class PatchNsoX64(unittest.TestCase):
    def test_x64_target_preserves_native_sysregs_rewrites_cntvct_and_uses_svc_spin_gate(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            nso_path = root / 'main.nso'
            out_dir = root / 'patched_x64'
            out_dir.mkdir()
            nso_path.write_bytes(synthetic_nso())

            env = dict(os.environ, DM_TARGET='x64', DM_REWRITE_J='1', DM_GAME='010015100B514000')
            r = subprocess.run([sys.executable, str(PATCH_NSO), str(nso_path), str(out_dir), 'main'],
                               cwd=REPO, env=env, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)

            patched = (out_dir / 'main.patched.bin').read_bytes()
            w = lambda off: struct.unpack_from('<I', patched, off)[0]
            # x18, tpidr_el0, tpidrro_el0, cntpct_el0, and svc #0x21 stay untouched for dynarmic
            self.assertEqual(w(0x08), 0xD2824692)
            self.assertEqual(w(0x0C), 0xD53BD040)
            self.assertEqual(w(0x10), 0xD53BD061)
            # cntvct_el0 is rewritten in place to cntpct_el0
            self.assertEqual(w(0x14), 0xD53BE022)
            self.assertEqual(w(0x18), 0xD53BE023)
            self.assertEqual(w(0x1C), 0xD4000421)

            gates = (out_dir / 'main.gates.tsv').read_text(encoding='utf-8')
            self.assertIn('\tspin\t', gates)
            # Every spin gate in the patch area traps via SVC #0x3FFE (0xD407FFC1) immediately before its recorded return offset
            for line in gates.splitlines():
                if not line or line.startswith('#'): continue
                ret_off = int(line.split('\t')[0], 16)
                self.assertEqual(w(ret_off - 4), 0xD407FFC1)

    def test_in_parallel_falls_back_sequentially_without_pthread_sigmask(self):
        tree = ast.parse(PATCH_NSO.read_text(encoding='utf-8'))
        fn_nodes: list[ast.stmt] = [n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name == 'in_parallel']
        self.assertEqual(len(fn_nodes), 1)
        code = 'import multiprocessing, signal, types\nWORKERS = 4\n' + ast.unparse(ast.Module(body=fn_nodes, type_ignores=[])) + '''
fake_sig = types.SimpleNamespace(SIGTERM=signal.SIGTERM, SIG_DFL=signal.SIG_DFL, signal=signal.signal)
signal = fake_sig
assert in_parallel(lambda a, b: a + b, [(1, 2), (3, 4)]) == [3, 7]
'''
        r = subprocess.run([sys.executable, '-c', code], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)


if __name__ == '__main__':
    unittest.main()
