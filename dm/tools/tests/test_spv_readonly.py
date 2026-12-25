"""dm/android/spv_readonly.h (NonWritable on the storage resources of vertex-pipeline shaders, for GPUs without vertexPipelineStoresAndAtomics: the Mali-G76),
built for the PC with the Android NDK's clang and run on modules assembled with its spirv-as; spirv-val checks the result. Skipped without the NDK.
With DM_SPV_DIR=<a game's packed spv folder>, also run over every vertex shader there (each result must pass spirv-val)."""
import ctypes
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]


def ndk():
    for c in (os.environ.get('ANDROID_NDK_ROOT'), *(Path(s) / 'ndk' for s in (os.environ.get('ANDROID_HOME'), os.environ.get('ANDROID_SDK_ROOT'),
              Path(os.environ.get('LOCALAPPDATA', '')) / 'Android' / 'Sdk') if s)):
        if c and Path(c).is_dir():
            vs = sorted(Path(c).iterdir()) if not (Path(c) / 'shader-tools').is_dir() else [Path(c)]
            for v in reversed(vs):
                if (v / 'shader-tools').is_dir(): return v
    return None


NDK = ndk()
HOST = 'windows-x86_64' if os.name == 'nt' else 'linux-x86_64' if os.uname().sysname == 'Linux' else 'darwin-x86_64'
EXE = '.exe' if os.name == 'nt' else ''

VS = '''OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %pos
OpDecorate %pos BuiltIn Position
OpDecorate %ro DescriptorSet 0
OpDecorate %ro Binding 0
OpDecorate %rw DescriptorSet 0
OpDecorate %rw Binding 1
OpDecorate %buf BufferBlock
OpMemberDecorate %buf 0 Offset 0
OpDecorate %arr ArrayStride 16
%void = OpTypeVoid
%fn = OpTypeFunction %void
%f32 = OpTypeFloat 32
%v4 = OpTypeVector %f32 4
%arr = OpTypeRuntimeArray %v4
%buf = OpTypeStruct %arr
%pbuf = OpTypePointer Uniform %buf
%ro = OpVariable %pbuf Uniform
%rw = OpVariable %pbuf Uniform
%pv4 = OpTypePointer Uniform %v4
%pout = OpTypePointer Output %v4
%pos = OpVariable %pout Output
%i32 = OpTypeInt 32 1
%c0 = OpConstant %i32 0
%main = OpFunction %void None %fn
%l = OpLabel
%a = OpAccessChain %pv4 %ro %c0 %c0
%v = OpLoad %v4 %a
OpStore %pos %v
%b = OpAccessChain %pv4 %rw %c0 %c0
OpStore %b %v
OpReturn
OpFunctionEnd
'''


@unittest.skipIf(NDK is None, 'no Android NDK')
class SpvReadonly(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        assert NDK is not None
        cls.tmp = Path(tempfile.mkdtemp())
        tools = NDK / 'shader-tools' / HOST; cls.spv_as, cls.spv_val = tools / f'spirv-as{EXE}', tools / f'spirv-val{EXE}'
        bin_ = NDK / 'toolchains/llvm/prebuilt' / HOST / 'bin'
        src = cls.tmp / 'r.c'
        export = '__declspec(dllexport)' if os.name == 'nt' else '__attribute__((visibility("default")))'
        src.write_text(f'#include "spv_readonly.h"\n{export} size_t run(const uint32_t *w, size_t n, uint32_t *s, uint32_t *o, size_t cap, int *wr) {{ return spv_readonly(w, n, s, o, cap, wr); }}\n')
        env = dict(os.environ, MSYS_NO_PATHCONV='1')
        if os.name == 'nt':   # no C library: a DLL linked by lld alone
            subprocess.run([bin_ / 'clang.exe', '--target=x86_64-pc-windows-msvc', '-ffreestanding', '-nostdlib', '-O1', '-Wall', '-Werror', '-I', REPO / 'dm/android', '-c', src, '-o', cls.tmp / 'r.obj'], check=True)
            subprocess.run([bin_ / 'ld.lld.exe', '-flavor', 'link', '-dll', '-noentry', f'-out:{cls.tmp / "r.dll"}', str(cls.tmp / 'r.obj')], check=True, env=env)
            cls.lib = ctypes.CDLL(str(cls.tmp / 'r.dll'))
        else:   # the system's clang, as test_spv_limits.py explains
            cc = ['xcrun', 'clang'] if sys.platform == 'darwin' else [shutil.which('clang') or bin_ / 'clang']
            subprocess.run([*cc, '-shared', '-fPIC', '-O1', '-Wall', '-Wextra', '-Werror', '-I', REPO / 'dm/android', src, '-o', cls.tmp / 'r.so'], check=True)
            cls.lib = ctypes.CDLL(str(cls.tmp / 'r.so'))
        cls.lib.run.restype = ctypes.c_size_t

    @classmethod
    def tearDownClass(cls): shutil.rmtree(cls.tmp, ignore_errors=True)

    def run_on(self, data):
        n = len(data) // 4; w = (ctypes.c_uint32 * n).from_buffer_copy(data); bound = w[3]
        s = (ctypes.c_uint32 * (2 * bound))(); cap = n + 3 * bound; o = (ctypes.c_uint32 * cap)(); wr = ctypes.c_int()
        k = self.lib.run(w, n, s, o, cap, ctypes.byref(wr))
        return (bytes(o)[:4 * k] if k else None), wr.value

    def val(self, data, name):
        p = self.tmp / name; p.write_bytes(data)
        r = subprocess.run([self.spv_val, '--target-env', 'vulkan1.1', p], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def asm(self, text, name):
        p = self.tmp / f'{name}.spvasm'; p.write_text(text)
        subprocess.run([self.spv_as, '--target-env', 'vulkan1.1', p, '-o', self.tmp / f'{name}.spv'], check=True)
        return (self.tmp / f'{name}.spv').read_bytes()

    def decorated(self, data):   # the ids decorated NonWritable
        import struct
        w = struct.unpack(f'<{len(data) // 4}I', data); i, out = 5, set()
        while i < len(w):
            if w[i] & 0xffff == 71 and w[i] >> 16 == 3 and w[i + 2] == 24: out.add(w[i + 1])
            i += w[i] >> 16
        return out

    def test_read_only_buffer_decorated_written_one_left(self):
        data = self.asm(VS, 'vs')
        out, wr = self.run_on(data)
        self.assertIsNotNone(out); self.assertEqual(wr, 1)
        self.assertEqual(len(self.decorated(out)), 1)
        self.val(out, 'vs_out.spv')

    def test_fragment_shader_left_alone(self):
        data = self.asm(VS.replace('OpEntryPoint Vertex %main "main" %pos', 'OpEntryPoint Fragment %main "main" %pos\nOpExecutionMode %main OriginUpperLeft')
                          .replace('OpDecorate %pos BuiltIn Position', 'OpDecorate %pos Location 0'), 'fs')
        self.assertEqual(self.run_on(data), (None, 0))

    def test_loaded_value_passed_to_function_stays_read_only(self):
        # Loading a plain value from a read-only SSBO and passing that value to a helper function must not mark the SSBO written.
        vs = '''OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %pos
OpDecorate %pos BuiltIn Position
OpDecorate %ro DescriptorSet 0
OpDecorate %ro Binding 0
OpDecorate %buf BufferBlock
OpMemberDecorate %buf 0 Offset 0
OpDecorate %arr ArrayStride 16
%void = OpTypeVoid
%fn = OpTypeFunction %void
%f32 = OpTypeFloat 32
%v4 = OpTypeVector %f32 4
%fn_v4 = OpTypeFunction %v4 %v4
%arr = OpTypeRuntimeArray %v4
%buf = OpTypeStruct %arr
%pbuf = OpTypePointer Uniform %buf
%ro = OpVariable %pbuf Uniform
%pv4 = OpTypePointer Uniform %v4
%pout = OpTypePointer Output %v4
%pos = OpVariable %pout Output
%i32 = OpTypeInt 32 1
%c0 = OpConstant %i32 0
%helper = OpFunction %v4 None %fn_v4
%arg = OpFunctionParameter %v4
%hl = OpLabel
OpReturnValue %arg
OpFunctionEnd
%main = OpFunction %void None %fn
%l = OpLabel
%a = OpAccessChain %pv4 %ro %c0 %c0
%v = OpLoad %v4 %a
%r = OpFunctionCall %v4 %helper %v
OpStore %pos %r
OpReturn
OpFunctionEnd
'''
        out, wr = self.run_on(self.asm(vs, 'vs_ro_call'))
        self.assertIsNotNone(out); self.assertEqual(wr, 0)
        self.assertEqual(len(self.decorated(out)), 1)
        self.val(out, 'vs_ro_call_out.spv')

    def test_atomic_fmax_and_fmin_mark_buffer_written(self):
        for op in ('OpAtomicFMaxEXT', 'OpAtomicFMinEXT'):
            vs = f'''OpCapability Shader
OpCapability AtomicFloat32MinMaxEXT
OpExtension "SPV_EXT_shader_atomic_float_min_max"
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %pos
OpDecorate %pos BuiltIn Position
OpDecorate %rw DescriptorSet 0
OpDecorate %rw Binding 0
OpDecorate %buf BufferBlock
OpMemberDecorate %buf 0 Offset 0
OpDecorate %arr ArrayStride 4
%void = OpTypeVoid
%fn = OpTypeFunction %void
%f32 = OpTypeFloat 32
%v4 = OpTypeVector %f32 4
%u32 = OpTypeInt 32 0
%arr = OpTypeRuntimeArray %f32
%buf = OpTypeStruct %arr
%pbuf = OpTypePointer Uniform %buf
%rw = OpVariable %pbuf Uniform
%pf32 = OpTypePointer Uniform %f32
%pout = OpTypePointer Output %v4
%pos = OpVariable %pout Output
%c0 = OpConstant %u32 0
%c1 = OpConstant %u32 1
%f1 = OpConstant %f32 1.0
%main = OpFunction %void None %fn
%l = OpLabel
%a = OpAccessChain %pf32 %rw %c0 %c0
%v = {op} %f32 %a %c1 %c0 %f1
%vec = OpCompositeConstruct %v4 %v %v %v %v
OpStore %pos %vec
OpReturn
OpFunctionEnd
'''
            out, wr = self.run_on(self.asm(vs, f'vs_{op}'))
            self.assertIsNone(out, op); self.assertEqual(wr, 1, op)

    def test_opselect_and_opphi_write_mark_both_buffers(self):
        vs_select = '''OpCapability Shader
OpCapability VariablePointersStorageBuffer
OpExtension "SPV_KHR_storage_buffer_storage_class"
OpExtension "SPV_KHR_variable_pointers"
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %pos %vid
OpDecorate %pos BuiltIn Position
OpDecorate %vid BuiltIn VertexIndex
OpDecorate %a DescriptorSet 0
OpDecorate %a Binding 0
OpDecorate %b DescriptorSet 0
OpDecorate %b Binding 1
OpDecorate %buf Block
OpMemberDecorate %buf 0 Offset 0
OpDecorate %arr ArrayStride 16
%void = OpTypeVoid
%fn = OpTypeFunction %void
%bool = OpTypeBool
%f32 = OpTypeFloat 32
%v4 = OpTypeVector %f32 4
%i32 = OpTypeInt 32 1
%arr = OpTypeRuntimeArray %v4
%buf = OpTypeStruct %arr
%pbuf = OpTypePointer StorageBuffer %buf
%a = OpVariable %pbuf StorageBuffer
%b = OpVariable %pbuf StorageBuffer
%pv4 = OpTypePointer StorageBuffer %v4
%pout = OpTypePointer Output %v4
%pos = OpVariable %pout Output
%pin = OpTypePointer Input %i32
%vid = OpVariable %pin Input
%c0 = OpConstant %i32 0
%z = OpConstantNull %v4
%main = OpFunction %void None %fn
%l = OpLabel
%id = OpLoad %i32 %vid
%cond = OpIEqual %bool %id %c0
%pa = OpAccessChain %pv4 %a %c0 %c0
%pb = OpAccessChain %pv4 %b %c0 %c0
%p = OpSelect %pv4 %cond %pa %pb
OpStore %p %z
OpStore %pos %z
OpReturn
OpFunctionEnd
'''
        out, wr = self.run_on(self.asm(vs_select, 'vs_select'))
        self.assertIsNone(out); self.assertEqual(wr, 2)

        vs_phi = '''OpCapability Shader
OpCapability VariablePointersStorageBuffer
OpExtension "SPV_KHR_storage_buffer_storage_class"
OpExtension "SPV_KHR_variable_pointers"
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %pos %vid
OpDecorate %pos BuiltIn Position
OpDecorate %vid BuiltIn VertexIndex
OpDecorate %a DescriptorSet 0
OpDecorate %a Binding 0
OpDecorate %b DescriptorSet 0
OpDecorate %b Binding 1
OpDecorate %buf Block
OpMemberDecorate %buf 0 Offset 0
OpDecorate %arr ArrayStride 16
%void = OpTypeVoid
%fn = OpTypeFunction %void
%bool = OpTypeBool
%f32 = OpTypeFloat 32
%v4 = OpTypeVector %f32 4
%i32 = OpTypeInt 32 1
%arr = OpTypeRuntimeArray %v4
%buf = OpTypeStruct %arr
%pbuf = OpTypePointer StorageBuffer %buf
%a = OpVariable %pbuf StorageBuffer
%b = OpVariable %pbuf StorageBuffer
%pv4 = OpTypePointer StorageBuffer %v4
%pout = OpTypePointer Output %v4
%pos = OpVariable %pout Output
%pin = OpTypePointer Input %i32
%vid = OpVariable %pin Input
%c0 = OpConstant %i32 0
%z = OpConstantNull %v4
%main = OpFunction %void None %fn
%l0 = OpLabel
%id = OpLoad %i32 %vid
%cond = OpIEqual %bool %id %c0
OpSelectionMerge %merge None
OpBranchConditional %cond %b1 %b2
%b1 = OpLabel
%pa = OpAccessChain %pv4 %a %c0 %c0
OpBranch %merge
%b2 = OpLabel
%pb = OpAccessChain %pv4 %b %c0 %c0
OpBranch %merge
%merge = OpLabel
%p = OpPhi %pv4 %pa %b1 %pb %b2
OpStore %p %z
OpStore %pos %z
OpReturn
OpFunctionEnd
'''
        out, wr = self.run_on(self.asm(vs_phi, 'vs_phi'))
        self.assertIsNone(out); self.assertEqual(wr, 2)

    def test_storage_image_write_and_read_only(self):
        vs = '''OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %pos
OpDecorate %pos BuiltIn Position
OpDecorate %img_ro DescriptorSet 0
OpDecorate %img_ro Binding 0
OpDecorate %img_rw DescriptorSet 0
OpDecorate %img_rw Binding 1
%void = OpTypeVoid
%fn = OpTypeFunction %void
%f32 = OpTypeFloat 32
%v4 = OpTypeVector %f32 4
%i32 = OpTypeInt 32 1
%v2i = OpTypeVector %i32 2
%img = OpTypeImage %f32 2D 0 0 0 2 Rgba32f
%pimg = OpTypePointer UniformConstant %img
%img_ro = OpVariable %pimg UniformConstant
%img_rw = OpVariable %pimg UniformConstant
%pout = OpTypePointer Output %v4
%pos = OpVariable %pout Output
%c0 = OpConstant %i32 0
%xy = OpConstantComposite %v2i %c0 %c0
%main = OpFunction %void None %fn
%l = OpLabel
%iro = OpLoad %img %img_ro
%v = OpImageRead %v4 %iro %xy
%irw = OpLoad %img %img_rw
OpImageWrite %irw %xy %v
OpStore %pos %v
OpReturn
OpFunctionEnd
'''
        out, wr = self.run_on(self.asm(vs, 'vs_img'))
        self.assertIsNotNone(out); self.assertEqual(wr, 1)
        self.assertEqual(len(self.decorated(out)), 1)
        self.val(out, 'vs_img_out.spv')

    def test_pointer_and_storage_image_passed_to_function_marked_written(self):
        # Passing a storage-buffer pointer or a loaded storage-image value to a helper function still counts as a write.
        vs = '''OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %pos
OpDecorate %pos BuiltIn Position
OpDecorate %buf_var DescriptorSet 0
OpDecorate %buf_var Binding 0
OpDecorate %img_var DescriptorSet 0
OpDecorate %img_var Binding 1
OpDecorate %buf BufferBlock
OpMemberDecorate %buf 0 Offset 0
OpDecorate %arr ArrayStride 16
%void = OpTypeVoid
%fn = OpTypeFunction %void
%f32 = OpTypeFloat 32
%v4 = OpTypeVector %f32 4
%arr = OpTypeRuntimeArray %v4
%buf = OpTypeStruct %arr
%pbuf = OpTypePointer Uniform %buf
%buf_var = OpVariable %pbuf Uniform
%pv4 = OpTypePointer Uniform %v4
%img = OpTypeImage %f32 2D 0 0 0 2 Rgba32f
%pimg = OpTypePointer UniformConstant %img
%img_var = OpVariable %pimg UniformConstant
%fn_take = OpTypeFunction %void %pv4 %img
%pout = OpTypePointer Output %v4
%pos = OpVariable %pout Output
%i32 = OpTypeInt 32 1
%c0 = OpConstant %i32 0
%z = OpConstantNull %v4
%helper = OpFunction %void None %fn_take
%hp = OpFunctionParameter %pv4
%hi = OpFunctionParameter %img
%hl = OpLabel
OpReturn
OpFunctionEnd
%main = OpFunction %void None %fn
%l = OpLabel
%a = OpAccessChain %pv4 %buf_var %c0 %c0
%iv = OpLoad %img %img_var
%call = OpFunctionCall %void %helper %a %iv
OpStore %pos %z
OpReturn
OpFunctionEnd
'''
        out, wr = self.run_on(self.asm(vs, 'vs_ptr_img_call'))
        self.assertIsNone(out); self.assertEqual(wr, 2)

    @unittest.skipUnless(os.environ.get('DM_SPV_DIR'), 'DM_SPV_DIR not set')
    def test_a_games_vertex_shaders(self):
        import json
        d = Path(os.environ['DM_SPV_DIR']); n = changed = written = 0
        for rj in sorted(d.glob('*.res.json')):
            if json.loads(rj.read_text(encoding='utf-8')).get('stage') != 'vs': continue
            for sp in (d / (rj.name[:-9] + '.spv'), d / (rj.name[:-9] + '.z.spv')):
                if not sp.is_file(): continue
                n += 1; out, wr = self.run_on(sp.read_bytes()); written += wr
                if out: changed += 1; self.val(out, 'game.spv')
        print(f'{n} vertex shader modules, {changed} decorated, {written} written resources left')
        self.assertTrue(n)


if __name__ == '__main__':
    unittest.main()
