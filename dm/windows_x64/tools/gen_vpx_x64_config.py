#!/usr/bin/env python3
"""Generate generic-C x86_64 libvpx config/RTCD headers from dm/third_party/libvpx/config."""
import re
import sys
from pathlib import Path


def rewrite_rtcd(text: str) -> str:
    out = []
    last_c = None
    for line in text.splitlines():
        m_c = re.match(r"^\s*[\w\s\*]+\b(\w+_c)\s*\(", line)
        if m_c:
            last_c = m_c.group(1)
        m_def = re.match(r"^(\s*#define\s+\w+\s+)(\w+_neon)\b(.*)$", line)
        if m_def and last_c:
            line = f"{m_def.group(1)}{last_c}{m_def.group(3)}"
        elif '#include "vpx_ports/arm.h"' in line:
            line = "/* generic x86_64 C build */"
        elif "int flags = arm_cpu_caps();" in line:
            line = "    int flags = 0;"
        out.append(line)
    return "\n".join(out) + "\n"


def main() -> None:
    if len(sys.argv) != 3:
        sys.exit("usage: gen_vpx_x64_config.py <src_config_dir> <dst_config_dir>")
    src = Path(sys.argv[1])
    dst = Path(sys.argv[2])
    dst.mkdir(parents=True, exist_ok=True)

    for p in sorted(src.glob("*.h")):
        text = p.read_text(encoding="utf-8")
        if p.name == "vpx_config.h":
            for old, new in [
                ("#define VPX_ARCH_ARM 1", "#define VPX_ARCH_ARM 0"),
                ("#define VPX_ARCH_AARCH64 1", "#define VPX_ARCH_AARCH64 0"),
                ("#define HAVE_NEON 1", "#define HAVE_NEON 0"),
                ("#define HAVE_PTHREAD_SETNAME_NP 1", "#define HAVE_PTHREAD_SETNAME_NP 0"),
            ]:
                text = text.replace(old, new)
        elif p.name.endswith("_rtcd.h"):
            text = rewrite_rtcd(text)
        (dst / p.name).write_text(text, encoding="utf-8")


if __name__ == "__main__":
    main()
