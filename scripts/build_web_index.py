#!/usr/bin/env python3
"""Regenerate components/b48_display_controller/b48_web_index.h from b48_web_ui.html (gzip + C array).

Run after editing the web UI:  python3 scripts/build_web_index.py
"""

import gzip
from pathlib import Path

COMPONENT = Path(__file__).resolve().parent.parent / "components" / "b48_display_controller"
SOURCE = COMPONENT / "b48_web_ui.html"
TARGET = COMPONENT / "b48_web_index.h"


def main() -> None:
    # mtime=0 keeps the output reproducible (no timestamp in the gzip header)
    data = gzip.compress(SOURCE.read_bytes(), compresslevel=9, mtime=0)
    rows = [", ".join(f"0x{b:02x}" for b in data[i : i + 16]) for i in range(0, len(data), 16)]
    body = ",\n  ".join(rows)
    TARGET.write_text(
        "#pragma once\n\n"
        "// Generated from b48_web_ui.html by scripts/build_web_index.py - do not edit by hand.\n\n"
        '#include "esphome/core/defines.h"\n\n'
        "#ifdef USE_B48_WEB_UI\n\n"
        "#include <cstddef>\n#include <cstdint>\n\n"
        f"// {len(data)} bytes (gzip), served with Content-Encoding: gzip\n"
        f"static const uint8_t B48_WEB_INDEX_HTML[] = {{\n  {body},\n}};\n"
        f"static const size_t B48_WEB_INDEX_HTML_SIZE = {len(data)};\n\n"
        "#endif  // USE_B48_WEB_UI\n"
    )
    print(f"{TARGET.name}: {len(data)} bytes")


if __name__ == "__main__":
    main()
