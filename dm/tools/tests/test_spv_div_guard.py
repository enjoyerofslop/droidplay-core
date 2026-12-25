"""Synthetic regression tests for dm/android/spv_div_guard.h (DM_VK_DIV_GUARD=1).

Assembles SPIR-V modules with spirv-as, runs spv_div_guard, validates every transformed module
with spirv-val, and evaluates the transformed SPIR-V bytecode across zero, subnormal, NaN,
+/-FLT_MIN, and normal float inputs. Also verifies negative fixtures (unrelated observable write
in the guarded branch, conditionally-initialized divisor, clobbered divisor, and unrelated else
side effect) are left unchanged.
"""
import math
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
from typing import Any
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_spv_readonly import NDK, HOST, EXE, REPO  # noqa: E402


def _find_tool(name: str) -> str | None:
    if NDK is not None:
        p = NDK / 'shader-tools' / HOST / f'{name}{EXE}'
        if p.is_file():
            return str(p)
    return shutil.which(name)


SPV_AS = _find_tool('spirv-as')
SPV_VAL = _find_tool('spirv-val')
CC = shutil.which('clang') or shutil.which('cc') or (
    str(NDK / 'toolchains/llvm/prebuilt' / HOST / 'bin' / f'clang{EXE}') if NDK else None
)


HEADER = '''OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint GLCompute %main "main"
OpExecutionMode %main LocalSize 1 1 1
OpDecorate %Buf Block
OpMemberDecorate %Buf 0 Offset 0
OpMemberDecorate %Buf 1 Offset 4
OpMemberDecorate %Buf 2 Offset 8
OpMemberDecorate %Buf 3 Offset 12
OpMemberDecorate %Buf 4 Offset 16
OpMemberDecorate %Buf 5 Offset 20
OpDecorate %buf DescriptorSet 0
OpDecorate %buf Binding 0
%void = OpTypeVoid
%fn = OpTypeFunction %void
%bool = OpTypeBool
%i32 = OpTypeInt 32 1
%u32 = OpTypeInt 32 0
%f32 = OpTypeFloat 32
%Buf = OpTypeStruct %i32 %f32 %f32 %f32 %i32 %f32
%pBuf = OpTypePointer StorageBuffer %Buf
%psi = OpTypePointer StorageBuffer %i32
%psf = OpTypePointer StorageBuffer %f32
%pfi = OpTypePointer Function %i32
%pff = OpTypePointer Function %f32
%pfb = OpTypePointer Function %bool
%buf = OpVariable %pBuf StorageBuffer
%i0 = OpConstant %i32 0
%i1 = OpConstant %i32 1
%i2 = OpConstant %i32 2
%i3 = OpConstant %i32 3
%i4 = OpConstant %i32 4
%i5 = OpConstant %i32 5
%f0 = OpConstant %f32 0.0
%f1 = OpConstant %f32 1.0
'''

# Positive 1: direct if (count > 0) { inv = 1.0f / weight; out = sum * inv; }
POS_DIRECT = HEADER + '''
%main = OpFunction %void None %fn
%entry = OpLabel
%v_cnt = OpVariable %pfi Function
%v_w = OpVariable %pff Function
%v_sum = OpVariable %pff Function
%v_out = OpVariable %pff Function
%p_cnt = OpAccessChain %psi %buf %i0
%in_cnt = OpLoad %i32 %p_cnt
%p_w = OpAccessChain %psf %buf %i1
%in_w = OpLoad %f32 %p_w
%p_sum = OpAccessChain %psf %buf %i2
%in_sum = OpLoad %f32 %p_sum
OpStore %v_cnt %in_cnt
OpStore %v_w %in_w
OpStore %v_sum %in_sum
OpStore %v_out %f0
%c = OpLoad %i32 %v_cnt
%cmp = OpSGreaterThan %bool %c %i0
OpSelectionMerge %merge None
OpBranchConditional %cmp %then %merge
%then = OpLabel
%w = OpLoad %f32 %v_w
%inv = OpFDiv %f32 %f1 %w
%s = OpLoad %f32 %v_sum
%avg = OpFMul %f32 %inv %s
OpStore %v_out %avg
OpBranch %merge
%merge = OpLabel
%res = OpLoad %f32 %v_out
%p_out = OpAccessChain %psf %buf %i3
OpStore %p_out %res
OpReturn
OpFunctionEnd
'''

# Positive 2: negated if (!(count > 0)) { out = 0; } else { inv = 1/w; out = sum * inv; }
POS_NEGATED_ELSE = HEADER + '''
%main = OpFunction %void None %fn
%entry = OpLabel
%v_cnt = OpVariable %pfi Function
%v_w = OpVariable %pff Function
%v_sum = OpVariable %pff Function
%v_out = OpVariable %pff Function
%v_cond = OpVariable %pfb Function
%v_inv = OpVariable %pff Function
%p_cnt = OpAccessChain %psi %buf %i0
%in_cnt = OpLoad %i32 %p_cnt
%p_w = OpAccessChain %psf %buf %i1
%in_w = OpLoad %f32 %p_w
%p_sum = OpAccessChain %psf %buf %i2
%in_sum = OpLoad %f32 %p_sum
OpStore %v_cnt %in_cnt
OpStore %v_w %in_w
OpStore %v_sum %in_sum
OpStore %v_out %f0
%c = OpLoad %i32 %v_cnt
%cmp = OpSGreaterThan %bool %c %i0
OpStore %v_cond %cmp
%cld = OpLoad %bool %v_cond
%cnot = OpLogicalNot %bool %cld
OpSelectionMerge %merge None
OpBranchConditional %cnot %else_blk %then
%else_blk = OpLabel
OpStore %v_out %f0
OpBranch %merge
%then = OpLabel
%w = OpLoad %f32 %v_w
%inv = OpFDiv %f32 %f1 %w
OpStore %v_inv %inv
%inv_ld = OpLoad %f32 %v_inv
%s = OpLoad %f32 %v_sum
%avg = OpFMul %f32 %inv_ld %s
OpStore %v_out %avg
OpBranch %merge
%merge = OpLabel
%res = OpLoad %f32 %v_out
%p_out = OpAccessChain %psf %buf %i3
OpStore %p_out %res
OpReturn
OpFunctionEnd
'''

# Positive 3: weight initialized on BOTH arms of an earlier diamond before the selection.
POS_DIAMOND_INIT = HEADER + '''
%main = OpFunction %void None %fn
%entry = OpLabel
%v_cnt = OpVariable %pfi Function
%v_w = OpVariable %pff Function
%v_sum = OpVariable %pff Function
%v_out = OpVariable %pff Function
%p_cnt = OpAccessChain %psi %buf %i0
%in_cnt = OpLoad %i32 %p_cnt
%p_w = OpAccessChain %psf %buf %i1
%in_w = OpLoad %f32 %p_w
%p_sum = OpAccessChain %psf %buf %i2
%in_sum = OpLoad %f32 %p_sum
%p_flag = OpAccessChain %psi %buf %i4
%in_flag = OpLoad %i32 %p_flag
OpStore %v_cnt %in_cnt
OpStore %v_sum %in_sum
OpStore %v_out %f0
%fcmp = OpINotEqual %bool %in_flag %i0
OpSelectionMerge %init_merge None
OpBranchConditional %fcmp %init_t %init_f
%init_t = OpLabel
OpStore %v_w %in_w
OpBranch %init_merge
%init_f = OpLabel
OpStore %v_w %in_w
OpBranch %init_merge
%init_merge = OpLabel
%c = OpLoad %i32 %v_cnt
%cmp = OpSGreaterThan %bool %c %i0
OpSelectionMerge %merge None
OpBranchConditional %cmp %then %merge
%then = OpLabel
%w = OpLoad %f32 %v_w
%inv = OpFDiv %f32 %f1 %w
%s = OpLoad %f32 %v_sum
%avg = OpFMul %f32 %inv %s
OpStore %v_out %avg
OpBranch %merge
%merge = OpLabel
%res = OpLoad %f32 %v_out
%p_out = OpAccessChain %psf %buf %i3
OpStore %p_out %res
OpReturn
OpFunctionEnd
'''

# Negative 1: unrelated observable SSBO write inside the guarded branch -> must stay unchanged.
NEG_UNRELATED_SSBO_WRITE = HEADER + '''
%main = OpFunction %void None %fn
%entry = OpLabel
%v_cnt = OpVariable %pfi Function
%v_w = OpVariable %pff Function
%v_sum = OpVariable %pff Function
%v_out = OpVariable %pff Function
%p_cnt = OpAccessChain %psi %buf %i0
%in_cnt = OpLoad %i32 %p_cnt
%p_w = OpAccessChain %psf %buf %i1
%in_w = OpLoad %f32 %p_w
%p_sum = OpAccessChain %psf %buf %i2
%in_sum = OpLoad %f32 %p_sum
OpStore %v_cnt %in_cnt
OpStore %v_w %in_w
OpStore %v_sum %in_sum
OpStore %v_out %f0
%c = OpLoad %i32 %v_cnt
%cmp = OpSGreaterThan %bool %c %i0
OpSelectionMerge %merge None
OpBranchConditional %cmp %then %merge
%then = OpLabel
%w = OpLoad %f32 %v_w
%inv = OpFDiv %f32 %f1 %w
%s = OpLoad %f32 %v_sum
%avg = OpFMul %f32 %inv %s
OpStore %v_out %avg
%p_side = OpAccessChain %psf %buf %i5
OpStore %p_side %f1
OpBranch %merge
%merge = OpLabel
%res = OpLoad %f32 %v_out
%p_out = OpAccessChain %psf %buf %i3
OpStore %p_out %res
OpReturn
OpFunctionEnd
'''

# Negative 2: unrelated Function var write inside then that escapes (is read after merge) -> unchanged.
NEG_UNRELATED_ESCAPING_LOCAL = HEADER + '''
%main = OpFunction %void None %fn
%entry = OpLabel
%v_cnt = OpVariable %pfi Function
%v_w = OpVariable %pff Function
%v_sum = OpVariable %pff Function
%v_out = OpVariable %pff Function
%v_side = OpVariable %pff Function
%p_cnt = OpAccessChain %psi %buf %i0
%in_cnt = OpLoad %i32 %p_cnt
%p_w = OpAccessChain %psf %buf %i1
%in_w = OpLoad %f32 %p_w
%p_sum = OpAccessChain %psf %buf %i2
%in_sum = OpLoad %f32 %p_sum
OpStore %v_cnt %in_cnt
OpStore %v_w %in_w
OpStore %v_sum %in_sum
OpStore %v_out %f0
OpStore %v_side %f0
%c = OpLoad %i32 %v_cnt
%cmp = OpSGreaterThan %bool %c %i0
OpSelectionMerge %merge None
OpBranchConditional %cmp %then %merge
%then = OpLabel
%w = OpLoad %f32 %v_w
%inv = OpFDiv %f32 %f1 %w
%s = OpLoad %f32 %v_sum
%avg = OpFMul %f32 %inv %s
OpStore %v_out %avg
OpStore %v_side %f1
OpBranch %merge
%merge = OpLabel
%res = OpLoad %f32 %v_out
%p_out = OpAccessChain %psf %buf %i3
OpStore %p_out %res
%side = OpLoad %f32 %v_side
%p_side = OpAccessChain %psf %buf %i5
OpStore %p_side %side
OpReturn
OpFunctionEnd
'''

# Negative 3: divisor only stored on one branch before selection (not initialized on all paths) -> unchanged.
NEG_PARTIAL_INIT = HEADER + '''
%main = OpFunction %void None %fn
%entry = OpLabel
%v_cnt = OpVariable %pfi Function
%v_w = OpVariable %pff Function
%v_sum = OpVariable %pff Function
%v_out = OpVariable %pff Function
%p_cnt = OpAccessChain %psi %buf %i0
%in_cnt = OpLoad %i32 %p_cnt
%p_w = OpAccessChain %psf %buf %i1
%in_w = OpLoad %f32 %p_w
%p_sum = OpAccessChain %psf %buf %i2
%in_sum = OpLoad %f32 %p_sum
%p_flag = OpAccessChain %psi %buf %i4
%in_flag = OpLoad %i32 %p_flag
OpStore %v_cnt %in_cnt
OpStore %v_sum %in_sum
OpStore %v_out %f0
%fcmp = OpINotEqual %bool %in_flag %i0
OpSelectionMerge %init_merge None
OpBranchConditional %fcmp %init_t %init_merge
%init_t = OpLabel
OpStore %v_w %in_w
OpBranch %init_merge
%init_merge = OpLabel
%c = OpLoad %i32 %v_cnt
%cmp = OpSGreaterThan %bool %c %i0
OpSelectionMerge %merge None
OpBranchConditional %cmp %then %merge
%then = OpLabel
%w = OpLoad %f32 %v_w
%inv = OpFDiv %f32 %f1 %w
%s = OpLoad %f32 %v_sum
%avg = OpFMul %f32 %inv %s
OpStore %v_out %avg
OpBranch %merge
%merge = OpLabel
%res = OpLoad %f32 %v_out
%p_out = OpAccessChain %psf %buf %i3
OpStore %p_out %res
OpReturn
OpFunctionEnd
'''

# Negative 4: divisor clobbered inside then before 1.0f / weight -> unchanged.
NEG_CLOBBERED_DIVISOR = HEADER + '''
%main = OpFunction %void None %fn
%entry = OpLabel
%v_cnt = OpVariable %pfi Function
%v_w = OpVariable %pff Function
%v_sum = OpVariable %pff Function
%v_out = OpVariable %pff Function
%p_cnt = OpAccessChain %psi %buf %i0
%in_cnt = OpLoad %i32 %p_cnt
%p_w = OpAccessChain %psf %buf %i1
%in_w = OpLoad %f32 %p_w
%p_sum = OpAccessChain %psf %buf %i2
%in_sum = OpLoad %f32 %p_sum
OpStore %v_cnt %in_cnt
OpStore %v_w %in_w
OpStore %v_sum %in_sum
OpStore %v_out %f0
%c = OpLoad %i32 %v_cnt
%cmp = OpSGreaterThan %bool %c %i0
OpSelectionMerge %merge None
OpBranchConditional %cmp %then %merge
%then = OpLabel
OpStore %v_w %f1
%w = OpLoad %f32 %v_w
%inv = OpFDiv %f32 %f1 %w
%s = OpLoad %f32 %v_sum
%avg = OpFMul %f32 %inv %s
OpStore %v_out %avg
OpBranch %merge
%merge = OpLabel
%res = OpLoad %f32 %v_out
%p_out = OpAccessChain %psf %buf %i3
OpStore %p_out %res
OpReturn
OpFunctionEnd
'''

# Negative 5: else branch has an unrelated observable write -> redirecting weight<=FLT_MIN to else is unsafe.
NEG_UNRELATED_ELSE_WRITE = HEADER + '''
%main = OpFunction %void None %fn
%entry = OpLabel
%v_cnt = OpVariable %pfi Function
%v_w = OpVariable %pff Function
%v_sum = OpVariable %pff Function
%v_out = OpVariable %pff Function
%v_cond = OpVariable %pfb Function
%p_cnt = OpAccessChain %psi %buf %i0
%in_cnt = OpLoad %i32 %p_cnt
%p_w = OpAccessChain %psf %buf %i1
%in_w = OpLoad %f32 %p_w
%p_sum = OpAccessChain %psf %buf %i2
%in_sum = OpLoad %f32 %p_sum
OpStore %v_cnt %in_cnt
OpStore %v_w %in_w
OpStore %v_sum %in_sum
OpStore %v_out %f0
%c = OpLoad %i32 %v_cnt
%cmp = OpSGreaterThan %bool %c %i0
OpStore %v_cond %cmp
%cld = OpLoad %bool %v_cond
%cnot = OpLogicalNot %bool %cld
OpSelectionMerge %merge None
OpBranchConditional %cnot %else_blk %then
%else_blk = OpLabel
%p_side = OpAccessChain %psf %buf %i5
OpStore %p_side %f1
OpBranch %merge
%then = OpLabel
%w = OpLoad %f32 %v_w
%inv = OpFDiv %f32 %f1 %w
%s = OpLoad %f32 %v_sum
%avg = OpFMul %f32 %inv %s
OpStore %v_out %avg
OpBranch %merge
%merge = OpLabel
%res = OpLoad %f32 %v_out
%p_out = OpAccessChain %psf %buf %i3
OpStore %p_out %res
OpReturn
OpFunctionEnd
'''


def _f32_from_bits(u: int) -> float:
    return struct.unpack('<f', struct.pack('<I', u & 0xffffffff))[0]


def _f32_to_bits(v: float) -> int:
    return struct.unpack('<I', struct.pack('<f', v))[0]


def _f32_round(v: float) -> float:
    return struct.unpack('<f', struct.pack('<f', v))[0]


def eval_spirv_compute(spv_bytes: bytes, buf_words: list[int]) -> list[int]:
    """Minimal IEEE-754 f32 SPIR-V interpreter for our synthetic compute fixtures."""
    words = list(struct.unpack(f'<{len(spv_bytes) // 4}I', spv_bytes))
    assert words[0] == 0x07230203
    insts = []
    i = 5
    while i < len(words):
        n = words[i] >> 16
        op = words[i] & 0xffff
        insts.append((op, words[i + 1:i + n]))
        i += n

    f32_t = None
    i32_t = None
    consts: dict[int, Any] = {}
    lbl_idx: dict[int, int] = {}
    fn_start: int | None = None
    for idx, (op, a) in enumerate(insts):
        if op == 22 and a[1] == 32:
            f32_t = a[0]
        elif op == 21 and a[1] == 32:
            i32_t = a[0]
        elif op == 43:  # OpConstant
            ty, rid, raw = a[0], a[1], a[2]
            if ty == f32_t:
                consts[rid] = _f32_from_bits(raw)
            elif ty == i32_t:
                consts[rid] = struct.unpack('<i', struct.pack('<I', raw))[0]
            else:
                consts[rid] = raw
        elif op == 54 and fn_start is None:
            fn_start = idx
        elif op == 248:
            lbl_idx[a[0]] = idx

    assert fn_start is not None
    vals: dict[int, Any] = dict(consts)
    mem: dict[int, Any] = {}
    ssbo_ptr: dict[int, int] = {}
    buf = list(buf_words)
    pc = fn_start + 1
    steps = 0
    while pc < len(insts):
        steps += 1
        assert steps < 10000, 'infinite loop in SPIR-V interpreter'
        op, a = insts[pc]
        if op in (248, 247, 59):  # Label, SelectionMerge, Variable
            pc += 1
        elif op == 65:  # OpAccessChain %ty %res %base %idx
            idx_val = vals[a[3]]
            assert isinstance(idx_val, int)
            ssbo_ptr[a[1]] = idx_val
            pc += 1
        elif op == 61:  # OpLoad %ty %res %ptr
            ty, res, ptr = a[0], a[1], a[2]
            if ptr in ssbo_ptr:
                raw = buf[ssbo_ptr[ptr]]
                vals[res] = _f32_from_bits(raw) if ty == f32_t else struct.unpack('<i', struct.pack('<I', raw))[0]
            else:
                assert ptr in mem, f'uninitialized Function variable load %{ptr}'
                vals[res] = mem[ptr]
            pc += 1
        elif op == 62:  # OpStore %ptr %val
            ptr, v = a[0], vals[a[1]]
            if ptr in ssbo_ptr:
                buf[ssbo_ptr[ptr]] = _f32_to_bits(v) if isinstance(v, float) else (int(v) & 0xffffffff)
            else:
                mem[ptr] = v
            pc += 1
        elif op == 173:  # OpSGreaterThan
            vals[a[1]] = int(vals[a[2]]) > int(vals[a[3]])
            pc += 1
        elif op == 171:  # OpINotEqual
            vals[a[1]] = int(vals[a[2]]) != int(vals[a[3]])
            pc += 1
        elif op == 168:  # OpLogicalNot
            vals[a[1]] = not bool(vals[a[2]])
            pc += 1
        elif op == 166:  # OpLogicalOr
            vals[a[1]] = bool(vals[a[2]]) or bool(vals[a[3]])
            pc += 1
        elif op == 167:  # OpLogicalAnd
            vals[a[1]] = bool(vals[a[2]]) and bool(vals[a[3]])
            pc += 1
        elif op == 186:  # OpFOrdGreaterThan
            x, y = float(vals[a[2]]), float(vals[a[3]])
            vals[a[1]] = (not math.isnan(x)) and (not math.isnan(y)) and (x > y)
            pc += 1
        elif op == 184:  # OpFOrdLessThan
            x, y = float(vals[a[2]]), float(vals[a[3]])
            vals[a[1]] = (not math.isnan(x)) and (not math.isnan(y)) and (x < y)
            pc += 1
        elif op == 136:  # OpFDiv
            x, y = float(vals[a[2]]), float(vals[a[3]])
            if y == 0.0:
                if x == 0.0 or math.isnan(x):
                    vals[a[1]] = float('nan')
                else:
                    sign = -1.0 if math.copysign(1.0, x) * math.copysign(1.0, y) < 0 else 1.0
                    vals[a[1]] = sign * float('inf')
            else:
                try:
                    vals[a[1]] = _f32_round(x / y)
                except OverflowError:
                    sign = -1.0 if math.copysign(1.0, x) * math.copysign(1.0, y) < 0 else 1.0
                    vals[a[1]] = sign * float('inf')
            pc += 1
        elif op == 133:  # OpFMul
            x, y = float(vals[a[2]]), float(vals[a[3]])
            try:
                vals[a[1]] = _f32_round(x * y)
            except OverflowError:
                sign = -1.0 if math.copysign(1.0, x) * math.copysign(1.0, y) < 0 else 1.0
                vals[a[1]] = sign * float('inf')
            pc += 1
        elif op == 249:  # OpBranch
            pc = lbl_idx[a[0]]
        elif op == 250:  # OpBranchConditional
            pc = lbl_idx[a[1] if bool(vals[a[0]]) else a[2]]
        elif op == 253:  # OpReturn
            break
        else:
            raise AssertionError(f'unhandled SPIR-V opcode {op}')
    return buf


@unittest.skipUnless(SPV_AS and SPV_VAL and CC, 'spirv-as, spirv-val, and a C compiler are needed')
class SpvDivGuard(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        assert CC is not None
        cls.tmp = Path(tempfile.mkdtemp())
        src = cls.tmp / 'div_guard_cli.c'
        cls.exe = cls.tmp / f'div_guard_cli{EXE}'
        src.write_text('''#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "spv_div_guard.h"

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    FILE *fi = fopen(argv[1], "rb");
    if (!fi) return 3;
    fseek(fi, 0, SEEK_END);
    long sz = ftell(fi);
    fseek(fi, 0, SEEK_SET);
    if (sz <= 0 || (sz & 3)) { fclose(fi); return 4; }
    uint32_t nw = (uint32_t)(sz / 4);
    uint32_t *w = (uint32_t *)malloc((size_t)sz);
    if (!w || fread(w, 1, (size_t)sz, fi) != (size_t)sz) { fclose(fi); free(w); return 5; }
    fclose(fi);
    uint32_t onw = 0;
    uint32_t *out = spv_div_guard(w, nw, &onw);
    free(w);
    if (!out || !onw) { puts("unchanged"); return 0; }
    FILE *fo = fopen(argv[2], "wb");
    if (!fo || fwrite(out, 4, onw, fo) != onw) { if (fo) fclose(fo); free(out); return 6; }
    fclose(fo);
    free(out);
    puts("rewritten");
    return 0;
}
''')
        subprocess.run(
            [CC, '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', f'-I{REPO / "dm/android"}', str(src), '-o', str(cls.exe)],
            check=True,
        )

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def _run_pass(self, spvasm: str, name: str):
        assert SPV_AS is not None and SPV_VAL is not None
        asm_p = self.tmp / f'{name}.spvasm'
        in_p = self.tmp / f'{name}.in.spv'
        out_p = self.tmp / f'{name}.out.spv'
        asm_p.write_text(spvasm)
        subprocess.run([SPV_AS, '--target-env', 'vulkan1.1', str(asm_p), '-o', str(in_p)], check=True)
        subprocess.run([SPV_VAL, '--target-env', 'vulkan1.1', str(in_p)], check=True)
        res = subprocess.run([str(self.exe), str(in_p), str(out_p)], capture_output=True, text=True, check=True).stdout.strip()
        if res == 'unchanged':
            return 'unchanged', in_p.read_bytes()
        out_bytes = out_p.read_bytes()
        subprocess.run([SPV_VAL, '--target-env', 'vulkan1.1', str(out_p)], check=True)
        return res, out_bytes

    def _assert_normalization_semantics(self, out_spv: bytes, flag: int = 1):
        # Test matrix covering zero, subnormal, NaN, +/-FLT_MIN, just-above-FLT_MIN, and normal inputs.
        guarded_weights = [
            ('pos_zero', 0x00000000),
            ('neg_zero', 0x80000000),
            ('pos_min_subnormal', 0x00000001),
            ('pos_max_subnormal', 0x007fffff),
            ('neg_min_subnormal', 0x80000001),
            ('neg_max_subnormal', 0x807fffff),
            ('pos_qnan', 0x7fc00000),
            ('neg_qnan', 0xffc00001),
            ('pos_flt_min', 0x00800000),
            ('neg_flt_min', 0x80800000),
        ]
        for label, w_bits in guarded_weights:
            for sum_val in (0.0, 3.5):
                with self.subTest(case=label, sum=sum_val):
                    buf = [1, w_bits, _f32_to_bits(sum_val), 0xdeadbeef, flag, 0]
                    res = eval_spirv_compute(out_spv, buf)
                    got = _f32_from_bits(res[3])
                    self.assertFalse(math.isnan(got) or math.isinf(got), f'{label} produced {got}')
                    self.assertEqual(got, 0.0, f'{label} expected 0.0, got {got}')

        normal_cases = [
            ('pos_above_flt_min', 0x00800001, 1e-38),
            ('neg_above_flt_min', 0x80800001, 1e-38),
            ('pos_normal', _f32_to_bits(2.0), 6.0),
            ('neg_normal', _f32_to_bits(-4.0), 6.0),
            ('unit', _f32_to_bits(1.0), 1.25),
        ]
        for label, w_bits, sum_val in normal_cases:
            with self.subTest(case=label):
                buf = [1, w_bits, _f32_to_bits(sum_val), 0xdeadbeef, flag, 0]
                res = eval_spirv_compute(out_spv, buf)
                got = _f32_from_bits(res[3])
                w_val = _f32_from_bits(w_bits)
                expected = _f32_round(_f32_round(1.0 / w_val) * _f32_round(sum_val))
                self.assertEqual(_f32_to_bits(got), _f32_to_bits(expected), f'{label}: got {got}, expected {expected}')

        # count == 0 must still skip normalization even for normal weight.
        buf = [0, _f32_to_bits(2.0), _f32_to_bits(6.0), 0xdeadbeef, flag, 0]
        res = eval_spirv_compute(out_spv, buf)
        self.assertEqual(_f32_from_bits(res[3]), 0.0)

    def test_positive_direct_if(self):
        status, out_spv = self._run_pass(POS_DIRECT, 'pos_direct')
        self.assertEqual(status, 'rewritten')
        self._assert_normalization_semantics(out_spv)

    def test_positive_negated_if_else(self):
        status, out_spv = self._run_pass(POS_NEGATED_ELSE, 'pos_negated_else')
        self.assertEqual(status, 'rewritten')
        self._assert_normalization_semantics(out_spv)

    def test_positive_diamond_definite_init(self):
        status, out_spv = self._run_pass(POS_DIAMOND_INIT, 'pos_diamond_init')
        self.assertEqual(status, 'rewritten')
        self._assert_normalization_semantics(out_spv, flag=0)
        self._assert_normalization_semantics(out_spv, flag=1)

    def test_negative_unrelated_ssbo_write(self):
        status, _ = self._run_pass(NEG_UNRELATED_SSBO_WRITE, 'neg_ssbo')
        self.assertEqual(status, 'unchanged')

    def test_negative_unrelated_escaping_local_write(self):
        status, _ = self._run_pass(NEG_UNRELATED_ESCAPING_LOCAL, 'neg_local')
        self.assertEqual(status, 'unchanged')

    def test_negative_partial_divisor_init(self):
        status, _ = self._run_pass(NEG_PARTIAL_INIT, 'neg_partial_init')
        self.assertEqual(status, 'unchanged')

    def test_negative_clobbered_divisor(self):
        status, _ = self._run_pass(NEG_CLOBBERED_DIVISOR, 'neg_clobbered')
        self.assertEqual(status, 'unchanged')

    def test_negative_unrelated_else_write(self):
        status, _ = self._run_pass(NEG_UNRELATED_ELSE_WRITE, 'neg_else')
        self.assertEqual(status, 'unchanged')


if __name__ == '__main__':
    unittest.main()
