#!/usr/bin/env python3
"""Pack a Switch 1 / Switch 2 game you own for Windows 11 x64 using dm/windows_x64 (dynarmic JIT).

Uses dm/tools/patch_nso.py (DM_TARGET=x64), dm/android/tools/spv_build.py (Vulkan SPIR-V shaders,
without mobile Adreno post-rewrites), and dm/windows_x64/CMakeLists.txt (llvm-mingw + dynarmic +
Win32 Vulkan + WASAPI + XInput).

Personal self-use only: do not distribute exported executables or game assets.
SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import locale
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
try:
    import fcntl  # noqa: F401
except ImportError:
    sys.path.append(str(REPO / "dm" / "android" / "tools" / "compat"))
if os.name == "nt":
    os.environ.setdefault("DM_REWRITE_J", "1")
os.environ.setdefault("PYTHONUTF8", "1")

CJK_PROBE_CODEPOINTS = (0x4E2D, 0x6587, 0x5B9D, 0x53EF)  # common CJK Unified Ideographs

STANDARD_FONT_CANDIDATES = (
    r"C:\Windows\Fonts\arialuni.ttf",
    r"C:\Windows\Fonts\msyh.ttc",
    r"C:\Windows\Fonts\msjh.ttc",
    r"C:\Windows\Fonts\Deng.ttf",
    r"C:\Windows\Fonts\simhei.ttf",
    r"C:\Windows\Fonts\simsun.ttc",
    r"C:\Windows\Fonts\YuGothR.ttc",
    r"C:\Windows\Fonts\malgun.ttf",
    r"C:\Windows\Fonts\arial.ttf",
    "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
    "/System/Library/Fonts/Supplemental/Arial.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
)

WIN_LANGID_TO_DM_LANG = {
    0x0804: "zh-Hans",  # zh-CN
    0x1004: "zh-Hans",  # zh-SG
    0x0404: "zh-Hant",  # zh-TW
    0x0C04: "zh-Hant",  # zh-HK
    0x1404: "zh-Hant",  # zh-MO
    0x0411: "ja",
    0x0412: "ko",
    0x040C: "fr",
    0x0C0C: "fr-CA",
    0x0407: "de",
    0x040A: "es",
    0x080A: "es-419",
    0x0410: "it",
    0x0413: "nl",
    0x0419: "ru",
    0x0416: "pt-BR",
    0x0816: "pt",
    0x0809: "en-GB",
}


def emit(progress_mode: str, event: dict) -> None:
    if progress_mode == "json":
        print(json.dumps(event, ensure_ascii=False), flush=True)
    else:
        msg = event.get("msg") or event.get("step") or ""
        pct = event.get("pct")
        if pct is not None:
            print(f"[{int(pct):3d}%] {msg}", flush=True)
        elif msg:
            print(msg, flush=True)


def default_toolchain_root() -> Path:
    override = os.environ.get("DM_WINDOWS_X64_TOOLCHAIN_DIR", "").strip()
    if override:
        return Path(override).expanduser()
    if os.name == "nt":
        base = os.environ.get("LOCALAPPDATA") or str(Path.home() / "AppData" / "Local")
        return Path(base) / "dm-windows-x64" / "toolchains"
    return Path.home() / ".cache" / "dm-windows-x64" / "toolchains"


def sanitize_filename(name: str) -> str:
    cleaned = re.sub(r'[<>:"/\\|?*\x00-\x1f]+', "_", name).strip(" .")
    return cleaned or "SwitchGame"


def find_first(candidates: list[Path]) -> Path | None:
    for c in candidates:
        if c and c.exists():
            return c
    return None


def discover_toolchains(args: argparse.Namespace, tc_root: Path | None = None) -> dict[str, Path]:
    tc = tc_root if tc_root is not None else default_toolchain_root()
    out: dict[str, Path] = {}
    exe_ext = ".exe" if os.name == "nt" else ""

    # 1. llvm-mingw (x86_64-w64-mingw32-clang)
    mingw_cands: list[Path] = []
    if args.llvm_mingw:
        mingw_cands.append(Path(args.llvm_mingw))
    if os.environ.get("LLVM_MINGW_DIR"):
        mingw_cands.append(Path(os.environ["LLVM_MINGW_DIR"]))
    if tc.is_dir():
        for d in sorted(tc.glob("llvm-mingw*"), reverse=True):
            mingw_cands.append(d)
    for d in mingw_cands:
        cc = d / "bin" / f"x86_64-w64-mingw32-clang{exe_ext}"
        cxx = d / "bin" / f"x86_64-w64-mingw32-clang++{exe_ext}"
        if cc.is_file() and cxx.is_file():
            out["llvm_mingw"] = d
            out["cc"] = cc
            out["cxx"] = cxx
            break
    if "cc" not in out:
        w_cc = shutil.which(f"x86_64-w64-mingw32-clang{exe_ext}")
        w_cxx = shutil.which(f"x86_64-w64-mingw32-clang++{exe_ext}")
        if w_cc and w_cxx:
            out["cc"] = Path(w_cc)
            out["cxx"] = Path(w_cxx)
            out["llvm_mingw"] = Path(w_cc).resolve().parent.parent

    # 2. dynarmic install + optional build dir (for libZycore.a)
    dyn_cands: list[Path] = []
    if args.dynarmic:
        dyn_cands.append(Path(args.dynarmic))
    if os.environ.get("DYNARMIC_DIR"):
        dyn_cands.append(Path(os.environ["DYNARMIC_DIR"]))
    dyn_cands.append(tc / "dynarmic-install")
    for d in dyn_cands:
        if (d / "lib" / "libdynarmic.a").is_file() and (d / "include" / "dynarmic").is_dir():
            out["dynarmic"] = d
            break

    dyn_build_cands: list[Path] = []
    if args.dynarmic_build:
        dyn_build_cands.append(Path(args.dynarmic_build))
    if os.environ.get("DYNARMIC_BUILD_DIR"):
        dyn_build_cands.append(Path(os.environ["DYNARMIC_BUILD_DIR"]))
    dyn_build_cands.append(tc / "dynarmic-build")
    for d in dyn_build_cands:
        if d.is_dir():
            out["dynarmic_build"] = d
            break

    # 3. CMake & Ninja
    cmake_cands = [Path(args.cmake)] if args.cmake else []
    ninja_cands = [Path(args.ninja)] if args.ninja else []
    sdk_roots = [tc / "android-sdk"]
    for env_sdk in ("ANDROID_HOME", "ANDROID_SDK_ROOT"):
        val = os.environ.get(env_sdk, "").strip()
        if val:
            sdk_roots.append(Path(val))
    for sdk_dir in sdk_roots:
        if (sdk_dir / "cmake").is_dir():
            for cm in sorted((sdk_dir / "cmake").glob("*"), reverse=True):
                cmake_cands.append(cm / "bin" / f"cmake{exe_ext}")
                ninja_cands.append(cm / "bin" / f"ninja{exe_ext}")
    for name, cands, key in (("cmake", cmake_cands, "cmake"), ("ninja", ninja_cands, "ninja")):
        found = find_first([p for p in cands if p.is_file()])
        if not found:
            w = shutil.which(name)
            if w:
                found = Path(w)
        if found:
            out[key] = found

    # 4. glslc (from Vulkan SDK, Android NDK shader-tools, or PATH)
    glslc_cands = [Path(args.glslc)] if args.glslc else []
    if os.environ.get("GLSLC"):
        glslc_cands.append(Path(os.environ["GLSLC"]))
    vk_sdk = os.environ.get("VULKAN_SDK", "").strip()
    if vk_sdk:
        glslc_cands.append(Path(vk_sdk) / "Bin" / f"glslc{exe_ext}")
    host_tag = "windows-x86_64" if os.name == "nt" else ("darwin-x86_64" if sys.platform == "darwin" else "linux-x86_64")
    for sdk_dir in sdk_roots:
        if (sdk_dir / "ndk").is_dir():
            for ndk in sorted((sdk_dir / "ndk").glob("*"), reverse=True):
                glslc_cands.append(ndk / "shader-tools" / host_tag / f"glslc{exe_ext}")
    found_glslc = find_first([p for p in glslc_cands if p.is_file()])
    if not found_glslc:
        w = shutil.which("glslc")
        if w:
            found_glslc = Path(w)
    if found_glslc:
        out["glslc"] = found_glslc

    return out


def read_profile_name(tid: str) -> str:
    prof = REPO / "dm" / "games" / tid / "game.tsv"
    if prof.is_file():
        for line in prof.read_text(encoding="utf-8", errors="ignore").splitlines():
            if line.startswith("name\t"):
                val = line.split("\t", 1)[1].strip()
                if val:
                    return val
    return tid


def resolve_existing_build(input_path: Path, title_id_arg: str | None) -> dict | None:
    """Detect if input_path is an existing <TID>_build directory."""
    m = re.match(r"^([0-9A-Fa-f]{16})_build$", input_path.name)
    if input_path.is_dir() and m and (input_path / "extract").is_dir():
        tid = (title_id_arg or m.group(1)).upper()
        vers = sorted(
            [d for d in (input_path / "extract").iterdir() if d.is_dir() and (d / "ExeFS").is_dir()],
            key=lambda p: p.name,
            reverse=True,
        )
        if vers:
            vdir = vers[0]
            romfs = vdir / "RomFS.img"
            if not romfs.exists():
                romfs = vdir / "RomFS"
            return {
                "title_id": tid,
                "game_name": read_profile_name(tid),
                "version": vdir.name,
                "work_dir": input_path,
                "exefs_dir": vdir / "ExeFS",
                "romfs_path": romfs if romfs.exists() else None,
                "spv_dir": (input_path / "spv") if (input_path / "spv").is_dir() else None,
                "font_dir": (input_path / "font") if (input_path / "font").is_dir() else None,
                "aoc_dir": (input_path / "aoc") if (input_path / "aoc").is_dir() else None,
            }
    return None


def extract_and_translate_packages(
    input_path: Path,
    keys_arg: str | None,
    title_id_arg: str | None,
    experimental: bool,
    progress_mode: str,
) -> dict:
    """Extract packages and translate NVN shaders to SPIR-V into <nsp_dir>/<TID>_build without requiring the Android SDK."""
    android_script = REPO / "scripts" / "build_android_from_nsp.py"
    spec = importlib.util.spec_from_file_location("build_android_from_nsp", android_script)
    if not spec or not spec.loader:
        raise RuntimeError(f"Cannot load {android_script}")
    ba = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(ba)

    sys.path.insert(0, str(REPO / "dm" / "games"))
    sys.path.insert(0, str(REPO / "dm" / "tools"))
    import game as gamemod
    import nacp
    import profile_guess

    ba.bi.pg = profile_guess
    ba.bi.nacp = nacp
    ba.bi.PROG.mode = ba.bi.progress_mode("json" if progress_mode == "json" else "lines")

    keys = Path(keys_arg).expanduser().resolve() if keys_arg else None
    if keys and not keys.is_file():
        raise RuntimeError(f"No such prod.keys file: {keys}")

    env = dict(os.environ)
    ba.bi.configure_dotnet(env)
    want_tid = ba.title_id(title_id_arg or "")
    nsp_dir, app, fam, kind = ba.scan(input_path, keys, env, nsz=False, want=want_tid)

    def unpack(cur_fam: dict) -> dict:
        return ba.bi.decompress_nsz(nsp_dir, app, cur_fam, keys, env) if kind is None else cur_fam

    g = gamemod.by_title(app)
    if g is None:
        if not experimental:
            raise RuntimeError(f"No game profile dm/games/{app:016X}; pass --experimental to survey and generate a provisional profile")
        pdir = nsp_dir / f"{app:016X}_build" / "profile"
        if not (pdir / f"{app:016X}" / "game.tsv").is_file():
            fam = unpack(fam)
            code = ba.bi.code_probe(nsp_dir, app, fam, keys, REPO, env)
            gfx = ba.code_graphics(code)
            if gfx:
                raise RuntimeError(ba.unsupported_graphics(gfx, nacp.name(code / "control.nacp") or f"{app:016X}"))
            facts = ba.bi.survey(nsp_dir, app, fam, keys, REPO, sys.executable, env)
            facts["survey"] = str(nsp_dir / f"{app:016X}_survey" / "survey.md")
            ba.bi.write_profile(pdir / f"{app:016X}", app, facts)
        g = ba.provisional_profile(gamemod, nsp_dir, app)
        env["DM_GAMES_DIR"] = os.environ["DM_GAMES_DIR"]
        if g is None:
            raise RuntimeError(f"Failed to create provisional profile in {pdir}")

    fam = unpack(fam)
    have = ba.bi.nsp_versions(fam)
    pkg_ver = max(have, key=ba.bi.vnum)
    prov = not g.dir.resolve().is_relative_to((REPO / "dm" / "games").resolve())
    builds = g.builds()
    need = g.words("shader_versions")
    derived = ""
    if not prov:
        if pkg_ver not in builds:
            derived = f"{pkg_ver} is not a registered build of {g.id}"
        elif not all(v in have for v in need):
            derived = f"missing shader_versions in {nsp_dir}"

    work = nsp_dir / f"{g.id}_build"
    logs = work / "logs"
    ex = work / "extract"
    logs.mkdir(parents=True, exist_ok=True)
    ex.mkdir(parents=True, exist_ok=True)
    (work / "tmp").mkdir(exist_ok=True)
    env.update(DM_GAME=g.id, DM_ROOT=str(work), WORK=str(work / "tmp"), DM_TARGET="x64", PYTHONUTF8="1")

    sv = [pkg_ver] if derived else (g.words("shader_versions") or [pkg_ver])
    if not all(v in have for v in sv):
        sv = []
    picks = ba.bi.pick_nsps(fam, have, sorted(set(sv) | {pkg_ver}, key=ba.bi.vnum))
    nx = None if kind else ba.build_nx_extract(work, logs, env)

    def extract_ver(ver: str) -> Path:
        b, u = picks[ver]
        if kind == "nup":
            return ba.bi.extract_nup(ex, ver, u or b, b, app, fam["nup"])
        if kind == "folder":
            return ba.bi.extract_dump(ex, ver, u or b, app)
        return ba.bi.extract(nx, keys, ex, ver, b, u, None, logs, g, app)

    emit(progress_mode, {"ev": "step", "step": "extract", "pct": 10, "msg": f"Extracting {g.id} ({pkg_ver})..."})
    game_dir = extract_ver(pkg_ver)
    src_info = ba.bi.pg.build_sources(game_dir / "ExeFS", ba.bi.rfs.source(game_dir), g.words("modules") or ["main"])
    game_name = nacp.name(game_dir / "control.nacp") or g.get("name", "") or g.id
    bad_gfx = ba.unsupported_graphics(src_info["graphics"], game_name)
    if bad_gfx:
        raise RuntimeError(bad_gfx)

    if not derived and not prov and ba.bi.build_mismatch(game_dir, pkg_ver, g):
        derived = f"unregistered build files under {pkg_ver}"
        sv = [pkg_ver]
    if derived:
        pdir = work / "profile"
        ba.bi.derive_profile(g, pdir / g.id, pkg_ver, game_dir, g.words("modules"), app)
        os.environ["DM_GAMES_DIR"] = env["DM_GAMES_DIR"] = os.pathsep.join(
            [str(pdir)] + [d for d in os.environ.get("DM_GAMES_DIR", "").split(os.pathsep) if d and d != str(pdir)]
        )
        os.environ["DM_GAMES_FIRST"] = env["DM_GAMES_FIRST"] = "1"
        g = gamemod.load(g.id)

    aoc = ba.bi.extract_aoc(nx, keys, REPO, work, app, fam, logs)
    dlc_roms = sorted(p for p in aoc.iterdir() if p.is_dir() or p.suffix == ".img") if aoc else []
    sdirs = {v: (game_dir if v == pkg_ver else extract_ver(v)) for v in sv}

    def derive_shader_tables(reason: str):
        assert g is not None
        pdir = work / "profile"
        ba.bi.derive_profile(g, pdir / g.id, pkg_ver, game_dir, g.words("modules"), app, shader_only=True)
        os.environ["DM_GAMES_DIR"] = env["DM_GAMES_DIR"] = os.pathsep.join(
            [str(pdir)] + [d for d in os.environ.get("DM_GAMES_DIR", "").split(os.pathsep) if d and d != str(pdir)]
        )
        os.environ["DM_GAMES_FIRST"] = env["DM_GAMES_FIRST"] = "1"
        return gamemod.load(g.id)

    emit(progress_mode, {"ev": "step", "step": "shaders", "pct": 45, "msg": f"Splitting & translating Vulkan SPIR-V shaders for {game_name}..."})
    spv_dir, _ = ba.build_shaders(sv, sdirs, work, logs, env, g, dlc_roms, derive_shader_tables, derived, None)
    font_dir = ba.button_font(work, logs, env)

    romfs = game_dir / "RomFS.img"
    if not romfs.exists():
        romfs = game_dir / "RomFS"
    return {
        "title_id": g.id,
        "game_name": game_name,
        "version": pkg_ver,
        "work_dir": work,
        "exefs_dir": game_dir / "ExeFS",
        "romfs_path": romfs if romfs.exists() else None,
        "spv_dir": spv_dir if spv_dir and spv_dir.is_dir() else None,
        "font_dir": font_dir if font_dir.is_dir() else None,
        "aoc_dir": aoc if aoc and aoc.is_dir() else None,
    }


def rewrite_x64_modules(
    exefs_dir: Path,
    out_code_dir: Path,
    tid: str,
    progress_mode: str,
    games_dir: Path | None = None,
) -> Path:
    """Rewrite ARM64 NSOs in exefs_dir into out_code_dir using dm/tools/patch_nso.py with DM_TARGET=x64."""
    key_file = out_code_dir.parent / f"{out_code_dir.name}.key"
    patch_script = REPO / "dm" / "tools" / "patch_nso.py"
    nso_asm = REPO / "dm" / "tools" / "nso_asm.py"

    h = hashlib.sha256()
    for p in (patch_script, nso_asm):
        if p.is_file():
            h.update(p.read_bytes())
    mods = [
        n
        for n in ("main", "subsdk0", "subsdk1", "subsdk2", "subsdk3", "subsdk4", "subsdk5", "subsdk6", "subsdk7", "subsdk8", "subsdk9", "sdk")
        if (exefs_dir / n).is_file()
    ]
    if "main" not in mods:
        raise RuntimeError(f"ExeFS missing 'main' NSO in {exefs_dir}")
    for n in mods:
        st = (exefs_dir / n).stat()
        h.update(f"{n}:{st.st_size}:{int(st.st_mtime)}".encode())
    digest = f"x64:{h.hexdigest()[:24]}"

    all_present = out_code_dir.is_dir() and all(
        (out_code_dir / f"{m}.patched.bin").is_file() and (out_code_dir / f"{m}.fixups.tsv").is_file()
        for m in mods
    )
    if all_present and key_file.is_file() and key_file.read_text(encoding="utf-8").strip() == digest:
        emit(progress_mode, {"ev": "step", "step": "rewrite", "pct": 38, "msg": f"Reusing cached DM_TARGET=x64 modules ({out_code_dir.name})"})
        return out_code_dir

    out_code_dir.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env["DM_TARGET"] = "x64"
    env["DM_GAME"] = tid
    env["DM_REWRITE_J"] = "1"
    env["PYTHONUTF8"] = "1"
    if games_dir is not None:
        env["DM_GAMES_DIR"] = str(games_dir)

    emit(progress_mode, {"ev": "step", "step": "rewrite", "pct": 25, "msg": f"Rewriting {len(mods)} NSO modules for Windows x64 (DM_TARGET=x64)..."})
    for idx, mod in enumerate(mods):
        if (out_code_dir / f"{mod}.patched.bin").is_file() and (out_code_dir / f"{mod}.fixups.tsv").is_file():
            out_mtime = (out_code_dir / f"{mod}.patched.bin").stat().st_mtime
            src_mtime = max((exefs_dir / mod).stat().st_mtime, patch_script.stat().st_mtime, nso_asm.stat().st_mtime)
            if out_mtime >= src_mtime:
                continue
        cmd = [sys.executable, "-B", str(patch_script), str(exefs_dir / mod), str(out_code_dir), mod]
        r = subprocess.run(cmd, env=env, cwd=str(REPO))
        if r.returncode != 0:
            raise RuntimeError(f"patch_nso.py (DM_TARGET=x64) failed on '{mod}' with exit code {r.returncode}")
        pct = 25 + int(17 * (idx + 1) / len(mods))
        emit(progress_mode, {"ev": "step", "step": "rewrite", "pct": pct, "msg": f"Rewrote {mod} ({idx + 1}/{len(mods)})"})
    key_file.write_text(digest + "\n", encoding="utf-8")
    emit(progress_mode, {"ev": "step", "step": "rewrite", "pct": 42, "msg": f"Rewrote {len(mods)} modules into {out_code_dir}"})
    return out_code_dir


def map_locale_to_dm_lang(tag: str | None) -> str:
    """Map an OS locale tag (e.g. zh_CN, zh-Hans-CN, ja_JP) to a Horizon DM_LANG code."""
    if not tag:
        return "en-US"
    norm = tag.split(".", 1)[0].split("@", 1)[0].replace("_", "-").strip().lower()
    if not norm or norm in ("c", "posix"):
        return "en-US"
    if norm.startswith("zh"):
        if any(tok in norm for tok in ("hant", "-tw", "-hk", "-mo")):
            return "zh-Hant"
        return "zh-Hans"
    if norm.startswith("ja"):
        return "ja"
    if norm.startswith("ko"):
        return "ko"
    if norm.startswith("fr-ca"):
        return "fr-CA"
    if norm.startswith("fr"):
        return "fr"
    if norm.startswith("de"):
        return "de"
    if norm.startswith("it"):
        return "it"
    if norm.startswith("nl"):
        return "nl"
    if norm.startswith("ru"):
        return "ru"
    if norm.startswith("pt-br"):
        return "pt-BR"
    if norm.startswith("pt"):
        return "pt"
    if norm.startswith(("es-419", "es-mx", "es-ar")):
        return "es-419"
    if norm.startswith("es"):
        return "es"
    if norm.startswith("en-gb"):
        return "en-GB"
    return "en-US"


def detect_default_dm_lang(explicit: str | None = None) -> str:
    if explicit and explicit.strip():
        return explicit.strip()
    env_lang = os.environ.get("DM_LANG", "").strip()
    if env_lang:
        return env_lang
    if os.name == "nt":
        try:
            import ctypes

            windll = getattr(ctypes, "windll", None)
            if windll is not None:
                lang_id = int(windll.kernel32.GetUserDefaultUILanguage())
                if lang_id in WIN_LANGID_TO_DM_LANG:
                    return WIN_LANGID_TO_DM_LANG[lang_id]
                primary = lang_id & 0x3FF
                if primary == 0x04:  # LANG_CHINESE
                    sub = (lang_id >> 10) & 0x3F
                    return "zh-Hans" if sub in (0x02, 0x04) else "zh-Hant"
                if primary == 0x11:
                    return "ja"
                if primary == 0x12:
                    return "ko"
        except Exception:
            pass
    loc = locale.getlocale()[0] or os.environ.get("LC_ALL") or os.environ.get("LANG")
    return map_locale_to_dm_lang(loc)


def _inspect_ttf(path: Path) -> tuple[bool, bool] | None:
    """Return (is_hinted, has_cjk) using fontTools, or None if fontTools is unavailable."""
    try:
        from fontTools.ttLib import TTCollection, TTFont
    except ImportError:
        return None
    try:
        if path.suffix.lower() == ".ttc":
            ttc = TTCollection(path, lazy=True)
            try:
                if not ttc.fonts:
                    return False, False
                f = ttc.fonts[0]
                ok_hint = "glyf" in f and "fpgm" in f and "prep" in f
                cm = f.getBestCmap() or {}
                return ok_hint, all(cp in cm for cp in CJK_PROBE_CODEPOINTS)
            finally:
                for font in ttc.fonts:
                    font.close()
        with TTFont(path, lazy=True) as f:
            ok_hint = "glyf" in f and "fpgm" in f and "prep" in f
            cm = f.getBestCmap() or {}
            return ok_hint, all(cp in cm for cp in CJK_PROBE_CODEPOINTS)
    except Exception:
        return False, False


def _extract_ttc_face0(src: Path, dst: Path) -> bool:
    try:
        from fontTools.ttLib import TTCollection
    except ImportError:
        return False
    tmp = dst.with_name(f".{dst.name}.{os.getpid()}.tmp")
    ttc = TTCollection(src)
    try:
        if not ttc.fonts:
            return False
        ttc.fonts[0].save(tmp)
    finally:
        for font in ttc.fonts:
            font.close()
    try:
        info = _inspect_ttf(tmp)
        if info is not None and not info[0]:
            tmp.unlink(missing_ok=True)
            return False
        os.replace(tmp, dst)
        return True
    except Exception:
        tmp.unlink(missing_ok=True)
        return False


def ensure_fonts(font_dir: Path, candidates: tuple[str, ...] | list[str] | None = None) -> Path:
    """Ensure font_dir/standard.ttf is a hinted standalone TrueType font with CJK coverage when available."""
    font_dir.mkdir(parents=True, exist_ok=True)
    std = font_dir / "standard.ttf"

    named = os.environ.get("STD_FONT", "").strip()
    raw_cands = [Path(named)] if named else [Path(p) for p in (candidates if candidates is not None else STANDARD_FONT_CANDIDATES)]
    existing_cands = [p for p in raw_cands if p.is_file()]

    std_info = _inspect_ttf(std) if std.is_file() else None
    if not named and std.is_file() and std_info is not None and std_info[0] and std_info[1]:
        return font_dir

    selected: Path | None = None
    selected_cjk = False
    for cand in existing_cands:
        info = _inspect_ttf(cand)
        if info is None:
            if cand.suffix.lower() != ".ttc":
                selected = cand
                selected_cjk = cand.stat().st_size >= 4 * 1024 * 1024
                break
            continue
        is_hinted, has_cjk = info
        if not is_hinted:
            continue
        if selected is None or (has_cjk and not selected_cjk):
            selected = cand
            selected_cjk = has_cjk
            if has_cjk:
                break

    if selected is None:
        return font_dir

    if not named and std.is_file():
        if std_info is not None:
            if std_info[0] and (std_info[1] or not selected_cjk):
                return font_dir
        elif not selected_cjk or std.stat().st_size >= 4 * 1024 * 1024:
            return font_dir

    if selected.suffix.lower() == ".ttc":
        _extract_ttc_face0(selected, std)
    elif not std.is_file() or bool(named) or std.stat().st_size != selected.stat().st_size:
        tmp = std.with_name(f".{std.name}.{os.getpid()}.tmp")
        try:
            shutil.copy2(selected, tmp)
            os.replace(tmp, std)
        except Exception:
            tmp.unlink(missing_ok=True)
            raise
    return font_dir


def build_host_exe(
    tid: str,
    build_dir: Path,
    tc: dict[str, Path],
    gfx_mode: str,
    games_dir: Path | None,
    progress_mode: str,
) -> Path:
    for req in ("cc", "cxx", "dynarmic", "cmake", "ninja"):
        if req not in tc:
            raise RuntimeError(f"Missing required Windows x64 toolchain component: {req}")
    if gfx_mode == "vk" and "glslc" not in tc:
        raise RuntimeError("Missing required glslc compiler for DM_GFX=vk")

    build_dir.mkdir(parents=True, exist_ok=True)
    cmake_args = [
        str(tc["cmake"]),
        "-G",
        "Ninja",
        "-S",
        (REPO / "dm" / "windows_x64").as_posix(),
        "-B",
        build_dir.as_posix(),
        f"-DCMAKE_MAKE_PROGRAM={tc['ninja'].as_posix()}",
        f"-DCMAKE_C_COMPILER={tc['cc'].as_posix()}",
        f"-DCMAKE_CXX_COMPILER={tc['cxx'].as_posix()}",
        f"-DPython3_EXECUTABLE={Path(sys.executable).as_posix()}",
        f"-DDYNARMIC_DIR={tc['dynarmic'].as_posix()}",
        f"-DGAME={tid}",
        f"-DDM_GFX={gfx_mode}",
    ]
    if "dynarmic_build" in tc:
        cmake_args.append(f"-DDYNARMIC_BUILD_DIR={tc['dynarmic_build'].as_posix()}")
    if "glslc" in tc:
        cmake_args.append(f"-DGLSLC_EXE={tc['glslc'].as_posix()}")
    if games_dir:
        cmake_args.append(f"-DDM_GAMES_DIR={games_dir.as_posix()}")

    emit(progress_mode, {"ev": "step", "step": "cmake", "pct": 62, "msg": f"Configuring dmhost_x64_{tid}.exe (DM_GFX={gfx_mode})..."})
    r = subprocess.run(cmake_args, cwd=str(REPO))
    if r.returncode != 0:
        raise RuntimeError(f"CMake configure failed ({r.returncode})")

    emit(progress_mode, {"ev": "step", "step": "compile", "pct": 72, "msg": f"Compiling dmhost_x64_{tid}.exe..."})
    r = subprocess.run([str(tc["cmake"]), "--build", build_dir.as_posix(), "-j", str(max(2, os.cpu_count() or 4))], cwd=str(REPO))
    if r.returncode != 0:
        raise RuntimeError(f"CMake build failed ({r.returncode})")

    exe = build_dir / f"dmhost_x64_{tid}.exe"
    if not exe.is_file():
        raise RuntimeError(f"Expected host executable not produced: {exe}")
    return exe


def link_or_copy_file(src: Path, dst: Path, portable: bool) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.exists():
        dst.unlink()
    if not portable:
        try:
            os.link(src, dst)
            return
        except OSError:
            pass
    shutil.copy2(src, dst)


def stage_dir(src: Path, dst: Path, portable: bool, allow_junction: bool = False) -> None:
    if dst.is_symlink():
        dst.unlink()
    elif dst.exists():
        if os.name == "nt":
            try:
                os.rmdir(dst)
            except OSError:
                shutil.rmtree(dst)
        else:
            shutil.rmtree(dst)
    if not portable and allow_junction and os.name == "nt":
        r = subprocess.run(["cmd", "/c", "mklink", "/J", str(dst), str(src)], capture_output=True)
        if r.returncode == 0:
            return
    shutil.copytree(src, dst)


def pack_output(
    out_dir: Path,
    exe_path: Path,
    tid: str,
    game_name: str,
    code_dir: Path,
    romfs_path: Path | None,
    spv_dir: Path | None,
    font_dir: Path | None,
    aoc_dir: Path | None,
    save_dir: Path,
    cache_file: Path,
    portable: bool,
    progress_mode: str,
    default_lang: str = "en-US",
) -> Path:
    out_dir.mkdir(parents=True, exist_ok=True)
    emit(progress_mode, {"ev": "step", "step": "pack", "pct": 88, "msg": f"Packing Windows x64 bundle -> {out_dir}"})

    out_exe = out_dir / exe_path.name
    shutil.copy2(exe_path, out_exe)

    stage_dir(code_dir, out_dir / "code", portable=True)
    if font_dir and font_dir.is_dir():
        stage_dir(font_dir, out_dir / "font", portable=True)
    if aoc_dir and aoc_dir.is_dir():
        out_aoc = out_dir / "aoc"
        out_aoc.mkdir(parents=True, exist_ok=True)
        for f in aoc_dir.iterdir():
            if f.is_file():
                link_or_copy_file(f, out_aoc / f.name, portable)

    staged_romfs: Path | None = None
    if romfs_path and romfs_path.exists():
        if romfs_path.is_file():
            staged_romfs = out_dir / "RomFS.img"
            link_or_copy_file(romfs_path, staged_romfs, portable)
        else:
            staged_romfs = out_dir / "RomFS"
            stage_dir(romfs_path, staged_romfs, portable=portable, allow_junction=True)

    staged_spv: Path | None = None
    if spv_dir and spv_dir.is_dir():
        staged_spv = out_dir / "spv"
        stage_dir(spv_dir, staged_spv, portable=portable, allow_junction=True)

    save_dir.mkdir(parents=True, exist_ok=True)
    cache_file.parent.mkdir(parents=True, exist_ok=True)

    manifest = {
        "schemaVersion": 1,
        "engine": "windows_x64",
        "titleId": tid,
        "gameName": game_name,
        "executable": out_exe.name,
        "codeDir": "code",
        "romfsPath": staged_romfs.name if staged_romfs else None,
        "spvDir": "spv" if staged_spv else None,
        "fontDir": "font" if (out_dir / "font").is_dir() else None,
        "aocDir": "aoc" if (out_dir / "aoc").is_dir() else None,
        "saveDir": str(save_dir),
        "pipelineCachePath": str(cache_file),
        "defaultLang": default_lang,
    }
    (out_dir / "dm-win-x64.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    bat = f"""@echo off
chcp 65001 >nul
setlocal
set "ROOT=%~dp0"
set "DM_ROMFS=%ROOT%{staged_romfs.name if staged_romfs else 'RomFS.img'}"
set "DM_SPV_DIR=%ROOT%spv"
set "DM_FONT_DIR=%ROOT%font"
if exist "%ROOT%aoc" set "DM_AOC_DIR=%ROOT%aoc"
set "DM_SAVE={save_dir}"
set "DM_PIPELINE_CACHE={cache_file}"
set "DM_AUDIO=1"
set "DM_OPMODE=1"
if not defined DM_LANG set "DM_LANG={default_lang}"
"%ROOT%{out_exe.name}" "%ROOT%code" %*
"""
    (out_dir / "Launch.bat").write_text(bat, encoding="utf-8", newline="\r\n")
    (out_dir / "README-SELF-USE-ONLY.txt").write_text(
        "Windows 11 x64 exported bundle (dm/windows_x64 dynarmic host)\n"
        "=============================================================\n"
        f"Game: {game_name} ({tid})\n"
        f"Save directory (DM_SAVE): {save_dir}\n"
        "Notice: For personal use with your own legally dumped game files only. Do not share or redistribute.\n",
        encoding="utf-8",
    )
    emit(progress_mode, {"ev": "done", "pct": 100, "outputDir": str(out_dir), "executable": str(out_exe), "msg": f"Windows x64 bundle ready: {out_exe}"})
    return out_exe


def parse_args(argv: list[str]) -> argparse.Namespace:
    ap = argparse.ArgumentParser(description="Build & pack a Switch game for Windows 11 x64 (dm/windows_x64).")
    ap.add_argument("input", nargs="?", help="Game NSP/XCI/NUP folder or an existing <TID>_build folder")
    ap.add_argument("-k", "--keys", help="Path to prod.keys (not needed for .nup or existing <TID>_build)")
    ap.add_argument("--title-id", help="Override 16-hex Title ID")
    ap.add_argument("--out", help="Output bundle folder (default: <work-dir>/windows_x64/<Game>)")
    ap.add_argument("--save-dir", help="DM_SAVE directory (default: <work-dir>/windows_x64/saves/<TID>/save)")
    ap.add_argument("--work-dir", help="Working build directory (default: <TID>_build)")
    ap.add_argument("--llvm-mingw", help="Path to llvm-mingw root (containing bin/x86_64-w64-mingw32-clang.exe)")
    ap.add_argument("--dynarmic", help="Path to dynarmic install prefix (include/ + lib/libdynarmic.a)")
    ap.add_argument("--dynarmic-build", help="Path to dynarmic build directory (for libZycore.a if outside install)")
    ap.add_argument("--cmake", help="Path to cmake executable")
    ap.add_argument("--ninja", help="Path to ninja executable")
    ap.add_argument("--glslc", help="Path to glslc shader compiler")
    ap.add_argument("--gfx", choices=("vk", "null"), default="vk", help="Graphics replay backend (default: vk)")
    ap.add_argument("--lang", help="Default Horizon DM_LANG written to Launch.bat (default: auto-detect host UI language)")
    ap.add_argument("--portable", action="store_true", help="Copy RomFS.img and spv/ instead of hardlinking/junctioning")
    ap.add_argument("--no-build", action="store_true", help="Only rewrite modules and check inputs without compiling host exe")
    ap.add_argument("--check", action="store_true", help="Print discovered Windows x64 toolchain JSON and exit")
    ap.add_argument("--progress", choices=("text", "json"), default="text")
    ap.add_argument("--experimental", action="store_true", help="Allow provisional profile for games without dm/games/<TID>")
    return ap.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)
    tc_root = default_toolchain_root()
    tc = discover_toolchains(args, tc_root)

    if args.check:
        report = {
            "ready": all(k in tc for k in ("cc", "cxx", "dynarmic", "cmake", "ninja")) and (args.gfx != "vk" or "glslc" in tc),
            "toolchainRoot": str(tc_root),
            "toolchains": {k: str(v) for k, v in tc.items()},
        }
        print(json.dumps(report, ensure_ascii=False, indent=2))
        return 0 if report["ready"] else 1

    if not args.input:
        print("error: input path is required (or pass --check)", file=sys.stderr)
        return 2

    input_path = Path(args.input).expanduser().resolve()
    info = resolve_existing_build(input_path, args.title_id)
    if info is None:
        info = extract_and_translate_packages(input_path, args.keys, args.title_id, args.experimental, args.progress)

    tid = info["title_id"]
    game_name = info["game_name"]
    work_dir = Path(args.work_dir).expanduser().resolve() if args.work_dir else info["work_dir"]
    games_dir: Path | None = None
    if not (REPO / "dm" / "games" / tid).is_dir():
        prov = work_dir / "profile"
        if args.experimental and prov.is_dir():
            games_dir = prov
        else:
            raise RuntimeError(f"No game profile dm/games/{tid}; pass --experimental if using a provisional profile")
    elif (work_dir / "profile" / tid / "game.tsv").is_file():
        games_dir = work_dir / "profile"

    code_dir = rewrite_x64_modules(
        info["exefs_dir"],
        work_dir / f"patched_x64_{info['version']}",
        tid,
        args.progress,
        games_dir=games_dir,
    )
    font_dir = ensure_fonts(info["font_dir"] or (work_dir / "font"))
    default_lang = detect_default_dm_lang(args.lang)

    if args.no_build:
        emit(args.progress, {"ev": "done", "pct": 100, "msg": f"Dry check complete for {game_name} ({tid})"})
        return 0

    host_build_dir = work_dir / "windows_x64_host" / f"host-{args.gfx}"
    exe_path = build_host_exe(tid, host_build_dir, tc, args.gfx, games_dir, args.progress)

    win_root = work_dir / "windows_x64"
    out_dir = Path(args.out).expanduser().resolve() if args.out else win_root / sanitize_filename(game_name)
    save_dir = Path(args.save_dir).expanduser().resolve() if args.save_dir else win_root / "saves" / tid / "save"
    cache_file = win_root / "cache" / tid / "pipeline.cache"

    pack_output(
        out_dir=out_dir,
        exe_path=exe_path,
        tid=tid,
        game_name=game_name,
        code_dir=code_dir,
        romfs_path=info["romfs_path"],
        spv_dir=info["spv_dir"],
        font_dir=font_dir,
        aoc_dir=info["aoc_dir"],
        save_dir=save_dir,
        cache_file=cache_file,
        portable=args.portable,
        progress_mode=args.progress,
        default_lang=default_lang,
    )
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        raise SystemExit(1) from exc
