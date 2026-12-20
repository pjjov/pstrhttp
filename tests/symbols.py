# SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
# SPDX-License-Identifier: Apache-2.0

"""Checks that the library exports exactly what its headers declare.

usage: symbols.py NM LIBRARY HEADER...
"""

import re
import subprocess
import sys

nm, library, *headers = sys.argv[1:]

declared = set()
for header in headers:
    with open(header, encoding="utf-8") as f:
        text = re.sub(r"/\*.*?\*/", "", f.read(), flags=re.S)
    for declaration in re.findall(r"^PSTR_API\b[^;]*;", text, flags=re.M):
        declared.add(re.search(r"(\w+)\s*\(", declaration[8:]).group(1))

output = subprocess.run(
    [nm, "-D", "--defined-only", library],
    check=True, capture_output=True, text=True,
).stdout
exported = {line.split()[-1].split("@")[0] for line in output.splitlines()}

for name in sorted(declared - exported):
    print(f"declared but not exported: {name}")
for name in sorted(exported - declared):
    print(f"exported but not declared: {name}")
if not declared:
    print("no declarations found")
sys.exit(declared != exported or not declared)
