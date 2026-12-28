#!/usr/bin/env python3
"""Build-time internal RAM budget guard for the StackChan C firmware.

Parses build/stackchan-pure.elf (via `nm --print-size`) plus build/stackchan-pure.map
to enforce the static internal (.dram0.data + .dram0.bss) budget and the rule
that no large static lives in internal DRAM unless it is a DMA buffer.

Usage:
    python3 tools/check_mem_budget.py [path/to/stackchan-pure.elf]

Exit code 0 = pass, 1 = budget violated, 2 = inputs unparsable. Never requires
xtensa tooling; only `nm` (present on the host) and the link map.

See docs/MEMORY.md for the budget rules.
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

# Budgets from docs/MEMORY.md §3. The section-header sum (`.dram0.data` +
# `.dram0.bss` from the link map) is the authoritative static-internal total;
# the symbol sum is only a reference (nm named lines miss `.rodata` and
# prebuilt-library statics that the linker folds into the sections).
STATIC_INTERNAL_BUDGET_KIB = 56
STATIC_INTERNAL_WARN_KIB = 52
BIG_SYMBOL_THRESHOLD = 4096

# Statics allowed to stay in internal DRAM while exceeding BIG_SYMBOL_THRESHOLD.
# Only a DMA source or a prebuilt-library constant (that this repo cannot
# re-annotate) may be allowlisted; every entry needs a justification.
INTERNAL_BIG_ALLOWLIST = {
    # bsp_display blit band: source passed straight to esp_lcd_panel_draw_bitmap (DMA).
    "band$0": "DMA source for esp_lcd_panel_draw_bitmap",
    # Prebuilt esp-sr library constant (.data of libdl_lib.a dl_nn_activation.c);
    # cannot be EXT_RAM_BSS_ATTR without rebuilding that library, out of repo scope.
    "sigmoid_table_5_8": "prebuilt esp-sr libdl_lib.a constant, not relocatable from this repo",
}

# nm symbol types that occupy data/bss memory. Lowercase = local, uppercase =
# global; 'C'/'c' are common symbols (rare in IDF output).
_DRAM_TYPES = frozenset({"B", "b", "D", "d", "C", "c"})

_SECTION_RE = re.compile(
    r"^(?P<name>\.dram0\.(?:data|bss))\s+0x(?P<addr>[0-9a-fA-F]+)\s+0x(?P<size>[0-9a-fA-F]+)\s*$"
)
_EXT_RAM_RE = re.compile(
    r"^\.ext_ram\.bss\s+0x(?P<addr>[0-9a-fA-F]+)\s+0x(?P<size>[0-9a-fA-F]+)\s*$"
)
_SYMBOL_RE = re.compile(
    r"^(?P<addr>[0-9a-fA-F]+)\s+(?P<size>[0-9a-fA-F]+)\s+(?P<type>\w+)\s+(?P<name>\S+)\s*$"
)


def parse_sections(map_path: Path):
    """Return (dram sections [(name, start, size)], (ext_start, ext_size) or None)."""
    dram = []
    ext = None
    for line in map_path.read_text(errors="replace").splitlines():
        m = _SECTION_RE.match(line)
        if m:
            dram.append((m.group("name"), int(m.group("addr"), 16), int(m.group("size"), 16)))
            continue
        m = _EXT_RAM_RE.match(line)
        if m:
            ext = (int(m.group("addr"), 16), int(m.group("size"), 16))
    return dram, ext


def parse_symbols(elf_path: Path):
    """Return [(size, addr, type, name)] for every data/bss symbol."""
    out = subprocess.run(
        ["nm", "--print-size", str(elf_path)],
        capture_output=True,
        text=True,
        check=True,
    ).stdout
    syms = []
    for line in out.splitlines():
        m = _SYMBOL_RE.match(line)
        if not m or m.group("type") not in _DRAM_TYPES:
            continue
        syms.append(
            (int(m.group("size"), 16), int(m.group("addr"), 16), m.group("type"), m.group("name"))
        )
    return syms


def main(argv):
    elf = Path(argv[0]) if argv else Path("build/stackchan-pure.elf")
    # idf.py writes <target>.map next to the elf (build/stackchan-pure.map), not
    # <elf>.map.
    map_path = elf.parent / (elf.stem + ".map")
    if not map_path.exists():
        # Legacy fallback: some toolchains append the elf name directly.
        map_path = elf.parent / (elf.name + ".map")
    if not map_path.exists():
        print(f"error: link map not found: {map_path}", file=sys.stderr)
        return 2

    dram, ext = parse_sections(map_path)
    if not dram:
        print(f"error: no .dram0 section header in {map_path}", file=sys.stderr)
        return 2
    if ext is None:
        print(f"error: no .ext_ram.bss section header in {map_path}", file=sys.stderr)
        return 2
    win_start = min(s for _, s, _ in dram)
    win_end = max(s + z for _, s, z in dram)
    ext_start, ext_size = ext

    in_window = [x for x in parse_symbols(elf) if win_start <= x[1] < win_end]
    sym_sum = sum(s for s, *_ in in_window)
    big = sorted((x for x in in_window if x[0] >= BIG_SYMBOL_THRESHOLD), reverse=True)
    # Authoritative static internal total from the section headers: what the
    # linker actually placed in internal DRAM (includes .rodata and prebuilt
    # statics that nm's named lines do not capture).
    section_total = sum(size for _, _, size in dram)


    print(f"elf:  {elf}")
    print(f"map:  {map_path}")
    for name, start, size in dram:
        print(f"{name:<12s} 0x{start:08x} + 0x{size:x} ({size / 1024:.1f} KiB)")
    print(f"{'.ext_ram.bss':<12s} 0x{ext_start:08x} + 0x{ext_size:x} "
          f"({ext_size / 1024:.1f} KiB)")
    print(f"static internal (section headers): {section_total} B = "
          f"{section_total / 1024:.1f} KiB "
          f"(budget {STATIC_INTERNAL_BUDGET_KIB} KiB, "
          f"warn {STATIC_INTERNAL_WARN_KIB} KiB)")
    print(f"internal symbol sum (reference): {sym_sum} B = "
          f"{sym_sum / 1024:.1f} KiB")
    print()

    if big:
        print(f"internal statics >= {BIG_SYMBOL_THRESHOLD} B:")
        for size, addr, typ, name in big:
            why = INTERNAL_BIG_ALLOWLIST.get(name)
            mark = f"allowed: {why}" if why else "NOT ALLOWLISTED"
            print(f"  {size:>7} B  0x{addr:08x}  {typ}  {name:<24s} {mark}")
        print()
    else:
        print(f"no internal static >= {BIG_SYMBOL_THRESHOLD} B")

    violations = []
    if section_total > STATIC_INTERNAL_BUDGET_KIB * 1024:
        violations.append(
            f"static internal {section_total / 1024:.1f} KiB exceeds the "
            f"{STATIC_INTERNAL_BUDGET_KIB} KiB budget"
        )
    elif section_total > STATIC_INTERNAL_WARN_KIB * 1024:
        print(f"WARN: static internal {section_total / 1024:.1f} KiB is above "
              f"the {STATIC_INTERNAL_WARN_KIB} KiB warn line (docs/MEMORY.md §3)")
    for size, addr, typ, name in big:
        if name not in INTERNAL_BIG_ALLOWLIST:
            violations.append(
                f"{name} ({size} B, 0x{addr:08x}) sits in .dram0 but is not a "
                f"DMA buffer; move it to EXT_RAM_BSS_ATTR (docs/MEMORY.md §2)"
            )

    if violations:
        print("FAIL")
        for v in violations:
            print(f"  - {v}")
        return 1
    print("PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
