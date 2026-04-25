#!/usr/bin/env python3
"""Report ntoskrnl imports required by a Windows/ReactOS .sys image."""

from __future__ import annotations

import argparse
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

try:
    import pefile
except ImportError:
    pefile = None


IMPLEMENTED_LIBNTOS_USER = {
    "ExAllocatePoolWithTag",
    "ExFreePool",
    "ExFreePoolWithTag",
    "IoCreateDevice",
    "IoDeleteDevice",
    "IofCallDriver",
    "IofCompleteRequest",
    "KeInitializeEvent",
    "KeSetEvent",
    "KeClearEvent",
    "KeResetEvent",
    "KeWaitForSingleObject",
}


PREFIX_GROUPS = {
    "Cc": "Cache Manager",
    "Dbg": "Debug",
    "Ex": "Executive",
    "Exp": "Executive",
    "FsRtl": "FsRtl",
    "Io": "I/O Manager",
    "Iof": "I/O Manager",
    "Ke": "Kernel",
    "Mm": "Memory Manager",
    "Ob": "Object Manager",
    "Obf": "Object Manager",
    "Probe": "Probe",
    "Rtl": "Runtime Library",
    "Zw": "System Services",
    "_": "CRT",
    "mem": "CRT",
    "wcs": "CRT",
}


def parse_imports_with_objdump(image: Path) -> dict[str, list[str]]:
    proc = subprocess.run(
        ["x86_64-w64-mingw32-objdump", "-p", str(image)],
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if proc.returncode != 0:
        sys.stderr.write(proc.stderr)
        raise SystemExit(proc.returncode)

    imports: dict[str, list[str]] = defaultdict(list)
    current_dll: str | None = None
    in_imports = False

    for line in proc.stdout.splitlines():
        stripped = line.strip()
        if stripped.startswith("The Import Tables"):
            in_imports = True
            continue
        if in_imports and stripped.startswith("The Export Tables"):
            break
        if in_imports and stripped.startswith("The Function Table"):
            break
        if not in_imports:
            continue
        if stripped.startswith("DLL Name:"):
            current_dll = stripped.split(":", 1)[1].strip()
            continue
        if current_dll and stripped:
            parts = stripped.split()
            if len(parts) >= 3 and parts[0].lower().startswith(("0x", "0")):
                imports[current_dll].append(parts[-1])

    return {dll: sorted(set(names)) for dll, names in imports.items()}


def parse_imports(image: Path) -> dict[str, list[str]]:
    if pefile is None:
        return parse_imports_with_objdump(image)

    pe = pefile.PE(str(image))
    imports: dict[str, list[str]] = defaultdict(list)
    for entry in getattr(pe, "DIRECTORY_ENTRY_IMPORT", []):
        dll = entry.dll.decode("ascii", errors="replace")
        for imported in entry.imports:
            if imported.name:
                imports[dll].append(imported.name.decode("ascii", errors="replace"))
            else:
                imports[dll].append(f"ordinal#{imported.ordinal}")

    return {dll: sorted(set(names)) for dll, names in imports.items()}


def group_name(symbol: str) -> str:
    for prefix in sorted(PREFIX_GROUPS, key=len, reverse=True):
        if symbol.startswith(prefix):
            return PREFIX_GROUPS[prefix]
    return "Other"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path, help="Path to .sys image")
    args = parser.parse_args()

    imports = parse_imports(args.image)
    if not imports:
        print(f"{args.image}: no imports found")
        return 1

    print(f"Image: {args.image}")
    for dll, names in imports.items():
        print(f"\n{dll}: {len(names)} imports")
        if dll.lower() == "ntoskrnl.exe":
            implemented = sorted(set(names) & IMPLEMENTED_LIBNTOS_USER)
            missing = sorted(set(names) - IMPLEMENTED_LIBNTOS_USER)
            print(f"  implemented in current libntos-user: {len(implemented)}")
            print(f"  missing from current libntos-user:   {len(missing)}")

            by_group: dict[str, list[str]] = defaultdict(list)
            for name in missing:
                by_group[group_name(name)].append(name)

            print("\n  Missing by group:")
            for group in sorted(by_group):
                print(f"    {group}: {len(by_group[group])}")

            print("\n  Missing symbols:")
            for name in missing:
                print(f"    {name}")
        else:
            for name in names:
                print(f"  {name}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
