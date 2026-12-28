#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Check the Windows programs during native and cross builds."""
from pathlib import Path
import sys


for name in sys.argv[1:]:
    program = Path(name)
    data = program.read_bytes().lower()
    for prefix in ("c:/desktoparc", r"c:\desktoparc"):
        if any(prefix.encode(codec) in data for codec in ("ascii", "utf-16le")):
            sys.exit(f"{program.name} contains the old OpenSSL prefix")
