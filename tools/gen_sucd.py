"""Generate the SUCD binary character-database image (SUAS-012).

Reads a UnicodeData.txt (field layout: codepoint;name;general-category;
combining-class;bidi-class;...) and emits the §5 binary image:
header, page directory, dense per-codepoint indexes for mixed pages,
and the coalesced range-record array.  Classification for the bridge
plane comes from the UCD fields; property bits that UnicodeData alone
cannot supply are derived by the documented approximations below
(Alphabetic ~= L*/Nl, Mirrored = unset).  The SSP script id is read from
the authoritative SUAS-005 tables (suas_ssp.h enum + the
SSP_SCRIPT_TABLE/SSP_COMMON_TABLE ranges in suas_ssp.c), applying the
same precedence as suas_ssp_get_script(): explicit ranges first, then
Common.  A codepoint with no range is UNKNOWN, and SUVMP-deleted
coordinates keep their coordinate's script (script describes the
codepoint, not its allocation state).

SCP, native, RNUR, trap, and sentinel records are synthesized from
the SUCS plane taxonomy (suas_sucd.h §4.2/§4.3).

Usage: gen_sucd.py [UnicodeData.txt] [output.sucd]
Defaults: ../../UnicodeData.txt (Documents root next to the repos),
assets/sucd.bin.
"""

import pathlib
import re
import struct
import sys
from array import array

GC_NAMES = [
    "Cn", "Lu", "Ll", "Lt", "Lm", "Lo", "Mn", "Mc", "Me", "Nd", "Nl",
    "No", "Pc", "Pd", "Ps", "Pe", "Pi", "Pf", "Po", "Sm", "Sc", "Sk",
    "So", "Zs", "Zl", "Zp", "Cc", "Cf", "Cs", "Co",
]
GC = {name: i for i, name in enumerate(GC_NAMES)}

P_BRIDGED = 0x00001
P_CONTROL_PLANE = 0x00002
P_PRINTABLE = 0x00004
P_DIAG_BAN = 0x00008
P_DIAG_WARN = 0x00010
P_DIAG_COM = 0x00020
P_DIAG_SOFT = 0x00040
P_TRAP = 0x00080
P_SENTINEL = 0x00100
P_ALPHABETIC = 0x00200
P_CONTROL = 0x00400
P_LTR = 0x00800
P_RTL = 0x01000
P_ARABIC_AL = 0x02000
P_NEUTRAL = 0x04000
P_WHITESPACE = 0x10000

F_CONTROL = 1
F_PRINTABLE = 2

PAGE_SHIFT = 16
PAGE_SIZE = 1 << PAGE_SHIFT
PAGE_MASK = PAGE_SIZE - 1
DIRECTORY_SIZE = 32768
NO_PAGE = 0xFFFFFFFF
UNIFORM_TAG = 0x80000000
MAGIC = 0x53554344
VERSION = (1 << 16)  # SUAS_SUCD_VERSION 1.0.0 packed major<<16|minor<<8|patch


def parse_script_enum(header_path):
    """SUAS_SCRIPT_* values from the suas_script_t enum (explicit or
    implicit sequential assignment, exactly as the C compiler sees them)."""
    text = pathlib.Path(header_path).read_text(encoding="utf-8")
    match = re.search(r"typedef\s+enum\s*\{(.*?)\}\s*suas_script_t;",
                      text, re.S)
    if not match:
        raise SystemExit(f"no suas_script_t enum in {header_path}")
    values = {}
    next_value = 0
    for entry in re.finditer(
            r"SUAS_SCRIPT_([A-Z0-9_]+)\s*(?:=\s*(0x[0-9A-Fa-f]+|\d+))?",
            match.group(1)):
        if entry.group(2):
            next_value = int(entry.group(2), 0)
        values[entry.group(1)] = next_value
        next_value += 1
    return values


def parse_script_ranges(source_path, table_name, enum_values):
    """(lo, hi, script) rows of one ssp_range_t[] table in suas_ssp.c."""
    text = pathlib.Path(source_path).read_text(encoding="utf-8")
    match = re.search(re.escape(table_name) + r"\[\]\s*=\s*\{(.*?)\n\};",
                      text, re.S)
    if not match:
        raise SystemExit(f"no {table_name} in {source_path}")
    rows = []
    for row in re.finditer(
            r"\{\s*(0x[0-9A-Fa-f]+)\s*,\s*(0x[0-9A-Fa-f]+)\s*,\s*"
            r"SUAS_SCRIPT_([A-Z0-9_]+)\s*\}", match.group(1)):
        rows.append((int(row.group(1), 16), int(row.group(2), 16),
                     enum_values[row.group(3)]))
    return rows


def script_table(header_path, source_path, limit):
    """Per-codepoint SSP script id for [0, limit), matching
    suas_ssp_get_script(): explicit table first, Common only as fallback."""
    enum_values = parse_script_enum(header_path)
    explicit = parse_script_ranges(source_path, "SSP_SCRIPT_TABLE",
                                   enum_values)
    common = parse_script_ranges(source_path, "SSP_COMMON_TABLE",
                                 enum_values)
    scripts = array("H", bytes(2 * limit))
    for lo, hi, script in explicit:
        for cp in range(lo, min(hi, limit - 1) + 1):
            scripts[cp] = script
    for lo, hi, script in common:
        for cp in range(lo, min(hi, limit - 1) + 1):
            if scripts[cp] == 0:  # explicit ranges win
                scripts[cp] = script
    return scripts


def classify(cp, gc_name, bidi, script):
    gc = GC[gc_name]
    props = P_BRIDGED
    if gc_name not in ("Cn", "Cc", "Cf", "Cs"):
        props |= P_PRINTABLE
    if gc_name == "Cc":
        props |= P_CONTROL
    if gc_name in ("Lu", "Ll", "Lt", "Lm", "Lo", "Nl"):
        props |= P_ALPHABETIC
    if bidi == "L":
        props |= P_LTR
    elif bidi == "R":
        props |= P_RTL
    elif bidi == "AL":
        props |= P_ARABIC_AL
    elif bidi == "WS":
        props |= P_NEUTRAL | P_WHITESPACE
    else:
        props |= P_NEUTRAL
    if gc_name in ("Zs", "Zl", "Zp"):
        props |= P_WHITESPACE
    flags = F_CONTROL if (gc_name == "Cc" or cp < 0x20
                          or 0x7F <= cp <= 0x9F) else F_PRINTABLE
    return (gc, props, flags, script)


def parse_unicode_data(path, scripts):
    assigned = {}
    range_start = None
    with open(path, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            fields = line.rstrip("\n").split(";")
            if len(fields) < 5:
                continue
            cp = int(fields[0], 16)
            name = fields[1]
            cls = classify(cp, fields[2], fields[4],
                           scripts[cp] if cp < len(scripts) else 0)
            if name.endswith(", First>"):
                range_start = (cp, cls)
            elif name.endswith(", Last>") and range_start is not None:
                first_cp, first_cls = range_start
                for point in range(first_cp, cp + 1):
                    assigned[point] = first_cls
                range_start = None
            else:
                assigned[cp] = cls
    return assigned


def bridge_records(assigned):
    """Coalesce bridge-plane classifications into page-split runs."""
    unassigned = (GC["Cn"], 0, F_PRINTABLE, 0)
    records = []
    run_first = 0
    run_cls = assigned.get(0, unassigned)
    for cp in range(1, 0x110000):
        cls = assigned.get(cp, unassigned)
        if cls != run_cls or (cp & PAGE_MASK) == 0:
            records.append((run_first, cp - 1, run_cls))
            run_first = cp
            run_cls = cls
    records.append((run_first, 0x10FFFF, run_cls))
    return records


def synthetic_records():
    """SCP / native / RNUR / trap / sentinel records (SUCS taxonomy)."""
    out = []

    def add(first, last, props, gc_name, flags):
        # No script is mounted on the Control Plane / native / RNUR ranges,
        # so they carry the UNKNOWN script id.
        out.append((first, last, (GC[gc_name], props, flags, 0)))

    add(0x110000, 0x119FFF, P_CONTROL_PLANE, "Cn", F_CONTROL)
    add(0x11A000, 0x11A7FF, P_CONTROL_PLANE | P_DIAG_BAN, "Cn", F_CONTROL)
    add(0x11A800, 0x11ABFF, P_CONTROL_PLANE | P_DIAG_WARN, "Cn", F_CONTROL)
    add(0x11AC00, 0x11ADFF, P_CONTROL_PLANE | P_DIAG_COM, "Cn", F_CONTROL)
    add(0x11AE00, 0x11AEFF, P_CONTROL_PLANE | P_DIAG_SOFT, "Cn", F_CONTROL)
    add(0x11AF00, 0x11FFFF, P_CONTROL_PLANE, "Cn", F_CONTROL)
    add(0x120000, 0x15FFFF, P_PRINTABLE, "Co", F_PRINTABLE)
    add(0x160000, 0x16FFFF, P_PRINTABLE, "Co", F_PRINTABLE)  # RNUR carve
    add(0x170000, 0x7FFFFFEF, P_PRINTABLE, "Co", F_PRINTABLE)
    add(0x7FFFFFF0, 0x7FFFFFFE, P_TRAP, "Cn", F_CONTROL)
    add(0x7FFFFFFF, 0x7FFFFFFF, P_SENTINEL, "Cn", F_CONTROL)
    return out


def load_overrides(sucd_dir):
    """Bridge-plane overrides from the published SuperUnicode dataset:
    SUVMutations.txt DELETE/MERGE sources and SUCSData.txt type-1
    bridge singles become unallocated control records (Cn, cursor
    does not advance), matching the SUCSData type column."""
    deleted = (GC["Cn"], P_BRIDGED, F_CONTROL)
    overrides = {}
    mutations = sucd_dir / "SUVMutations.txt"
    if mutations.exists():
        for line in mutations.read_text(encoding="utf-8").splitlines():
            if not line or line.startswith("#"):
                continue
            fields = line.split(";")
            if fields[0] in ("DELETE", "MERGE"):
                overrides[int(fields[3], 16)] = deleted
    sucs_data = sucd_dir / "SUCSData.txt"
    if sucs_data.exists():
        for line in sucs_data.read_text(encoding="utf-8").splitlines():
            if not line or line.startswith("#"):
                continue
            fields = line.split(";")
            if len(fields) != 3 or "-" in fields[0] or fields[2] != "1":
                continue
            cp = int(fields[0], 16)
            if cp < 0x110000:
                overrides[cp] = deleted
    return overrides


def main():
    here = pathlib.Path(__file__).resolve().parent
    source = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else \
        here.parent.parent / "UnicodeData.txt"
    target = pathlib.Path(sys.argv[2]) if len(sys.argv) > 2 else \
        here.parent / "assets" / "sucd.bin"
    repo = here.parent.parent / "superunicode"
    sucd_dir = repo / "superunicode" / "Public" / "0.1.0" / "sucd"

    scripts = script_table(repo / "include" / "suas" / "suas_ssp.h",
                           repo / "src" / "suas" / "suas_ssp.c", 0x110000)
    print(f"sucd: SSP script ids for "
          f"{sum(1 for s in scripts if s)} bridge codepoints")
    assigned = parse_unicode_data(source, scripts)
    overrides = load_overrides(sucd_dir)
    for cp, cls in overrides.items():
        # Script describes the coordinate, not the allocation state, so a
        # deleted/merged codepoint keeps the script suas_ssp_get_script()
        # reports for it.
        assigned[cp] = cls + (scripts[cp] if cp < len(scripts) else 0,)
    print(f"sucd: applied {len(overrides)} SUVMP/SUCSData bridge overrides")
    runs = bridge_records(assigned) + synthetic_records()
    records = [(first, last, cls[1], cls[0], cls[3], cls[2])
               for (first, last, cls) in runs]

    for i in range(1, len(records)):
        assert records[i][0] > records[i - 1][0], "records unordered"
        assert records[i][0] > records[i - 1][1], "records overlap"
    assert len(records) <= 65535, f"record overflow: {len(records)}"

    directory = array("I", bytes(4 * DIRECTORY_SIZE))
    dense = array("H")
    dense_pages = 0
    rec_cursor = 0
    for page in range(DIRECTORY_SIZE):
        lo = page << PAGE_SHIFT
        hi = lo | PAGE_MASK
        while rec_cursor < len(records) and records[rec_cursor][1] < lo:
            rec_cursor += 1
        overlapping = []
        idx = rec_cursor
        while idx < len(records) and records[idx][0] <= hi:
            overlapping.append(idx)
            idx += 1
        if not overlapping:
            directory[page] = NO_PAGE
            continue
        if len(overlapping) == 1:
            only = records[overlapping[0]]
            if only[0] <= lo and only[1] >= hi:
                directory[page] = UNIFORM_TAG | overlapping[0]
                continue
        offset = len(dense)
        page_index = array("H", bytes(2 * PAGE_SIZE))
        for rec_idx in overlapping:
            first, last = records[rec_idx][0], records[rec_idx][1]
            seg_lo = max(first, lo)
            seg_hi = min(last, hi)
            start = seg_lo - lo
            count = seg_hi - seg_lo + 1
            page_index[start:start + count] = array("H", [rec_idx]) * count
        dense.extend(page_index)
        directory[page] = offset
        dense_pages += 1

    header = struct.pack("<IIIIII", MAGIC, VERSION, len(records), 0x3F,
                         DIRECTORY_SIZE, 0x01)
    body = bytearray(header)
    body += directory.tobytes()
    body += dense.tobytes()
    for (first, last, props, gc, script, flags) in records:
        body += struct.pack("<IIIHBB", first, last, props, gc, script, flags)

    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(bytes(body))
    print(f"sucd: {len(assigned)} assigned cps -> {len(records)} records, "
          f"{dense_pages} dense pages, {len(body)} bytes -> {target}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
