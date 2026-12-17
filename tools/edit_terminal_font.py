"""Apply SuperUnicode modifications to the OpenWindows terminal SUF font.

Reads assets/openwindows-terminal.suf and rewrites it in place with:

  * SUVMutations.txt (SUVMP 0.1.0) applied to the cmap: MERGE sources
    map to their target glyph (creating the target glyph when the font
    lacks it), DELETE codepoints lose their cmap entry, RELOCATE moves
    the entry, RENAME leaves the cmap unchanged.
  * SUCSData.txt native prototype allocations (0x120000..) gain cmap
    entries pointing at initial-letter glyphs already in the font.
  * The full Ginux Uni2-VGA16-derived repertoire
    (Pictures/ginux/kernel/src/console_font.rs) gains glyphs: IBM
    VGA-style 8x16 bitmaps keyed by codepoint -- Latin Extended,
    Greek, Cyrillic, Hebrew (accents and points included), symbols,
    box drawing and fullwidth forms.  SUVMP DELETE sources, MERGE
    sources and RELOCATE sources never gain a glyph of their own;
    identical bitmaps share a glyph id.
  * System Control Plane characters (0x00110000-0x0011FFFF) defined by
    SuperUnicode or OpenWindows -- formatting, SBR/STS break and SDF
    directional directives, script-context directives, and the
    BAN/WARN/COM/SOFT/error registry blocks -- gain VGA-style control
    pictures composed from IBM VGA ROM pixels (see the SCP section).

The font is based on the classic IBM VGA 8x16 ROM font throughout:
the 95 printable-ASCII glyphs are verified byte-identical to the
Modular-Bootloader efi_font.h table, and glyphs outside that range
come from the full 256-glyph CP437 table inside SeaVGABIOS
(vgabios.bin, located by matching the known ASCII glyphs), with the
CJK angle brackets mapped to the VGA guillemets (CP437 0xAE/0xAF),
the closest glyphs the VGA repertoire has.  The file is rebuilt with
recomputed section offsets and the SUF CRC32 checksum (standard
CRC-32 over everything after the 128-byte header).  Running the tool
twice is a no-op (existing mappings are detected).

Usage: edit_terminal_font.py [vgabios.bin] [suf path] [ginux console_font.rs]
Defaults: <qemu share>/vgabios.bin, assets/openwindows-terminal.suf,
%USERPROFILE%/Pictures/ginux/kernel/src/console_font.rs.
"""

import binascii
import pathlib
import re
import shutil
import struct
import sys

HEADER_SIZE = 128

# SuperUnicode codepoint -> CP437 index in the IBM VGA 8x16 table.
# CJK angle brackets have no VGA glyph; the guillemets are the closest
# repertoire equivalents and are what a VGA text console would show.
CP437_MAP = {0x00C5: 0x8F, 0x03A9: 0xEA, 0x3008: 0xAE, 0x3009: 0xAF}


def parse_header(data):
    u = lambda off, fmt: struct.unpack_from(fmt, data, off)[0]  # noqa: E731
    return {
        "magic": u(0x00, "<I"), "version": u(0x04, "<H"),
        "flags": u(0x06, "<H"), "glyph_count": u(0x08, "<I"),
        "cmap_off": u(0x20, "<I"), "cmap_sz": u(0x24, "<I"),
        "met_off": u(0x28, "<I"), "met_sz": u(0x2C, "<I"),
        "bmp_off": u(0x30, "<I"), "bmp_sz": u(0x34, "<I"),
        "outlines_sz": u(0x3C, "<I"), "names_off": u(0x6C, "<I"),
        "names_sz": u(0x70, "<I"), "checksum": u(0x60, "<I"),
    }


def load_ginux_glyphs(path):
    """Codepoint -> 8x16 bitmap from Ginux's generated console_font.rs
    (Uni2-VGA16 PSF extraction: IBM VGA-style glyphs keyed by codepoint)."""
    text = path.read_text(encoding="utf-8")
    glyphs = {}
    for m in re.finditer(
            r"codepoint:\s*0x([0-9a-fA-F]+),\s*bits:\s*\[([^\]]+)\]", text):
        rows = [int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", m.group(2))]
        if len(rows) == 16:
            glyphs[int(m.group(1), 16)] = bytes(rows)
    return glyphs


def load_efi_glyphs(efi_font_h):
    """The 95-glyph IBM VGA table (0x20..0x7E) from efi_font.h."""
    text = efi_font_h.read_text(encoding="utf-8")
    glyphs = {}
    for m in re.finditer(r"/\*\s*0x([0-9A-Fa-f]{2}).*?\*/\s*\{([^}]+)\}", text):
        glyphs[int(m.group(1), 16)] = bytes(
            int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]{2}", m.group(2)))
    return glyphs


def locate_vga_table(vgabios_path, efi_glyphs):
    """Find the 256-glyph VGA 8x16 table inside SeaVGABIOS by matching
    the known efi_font ASCII glyphs; returns (data, base_offset)."""
    data = vgabios_path.read_bytes()
    needle = efi_glyphs[0x41]
    start = 0
    best = None
    while True:
        idx = data.find(needle, start)
        if idx < 0:
            break
        for base_cp in (0x00, 0x20):
            base = idx - (0x41 - base_cp) * 16
            if base < 0:
                continue
            matches = sum(
                1 for cp, g in efi_glyphs.items()
                if data[base + (cp - base_cp) * 16:
                        base + (cp - base_cp) * 16 + 16] == g)
            if best is None or matches > best[0]:
                best = (matches, base, base_cp)
        start = idx + 1
    if best is None or best[0] < 80:
        raise SystemExit(
            f"VGA table not found in {vgabios_path} (best match "
            f"{0 if best is None else best[0]}/95)")
    matches, base, base_cp = best
    print(f"VGA table: {vgabios_path} base={base:#x} glyph0=U+{base_cp:02X} "
          f"({matches}/95 ASCII glyphs match efi_font.h)")
    # Normalize to a cp-indexed accessor over the 256-glyph table.
    table_base = base - base_cp * 16
    return data, table_base





# --- System Control Plane (SCP) -------------------------------------------
# The control plane is the machine-instruction registry of Base SUCS
# (sudat/control/SCP.txt): directives in 0x00110000-0x00119FFF, then the
# BAN/WARN/COM/SOFT code blocks, then the reserved error range OpenWindows
# also uses.  Every SCP character defined by SuperUnicode or OpenWindows
# gets a VGA-style control picture, composed from IBM VGA ROM pixels.
SCP_MIN = 0x00110000
SCP_MAX = 0x0011FFFF
SCP_SCRIPT_BASE = 0x00112000
SCP_SCRIPT_COUNT = 20  # curated Bridge scripts in SSP 0.1.0
SCP_SBR_BASE = 0x00110020
SCP_STS_BASE = 0x00110040
SCP_SDF_BASE = 0x00110100


def scp_family(cp):
    """Family glyph name for an SCP codepoint by its registry block."""
    if 0x0011A000 <= cp <= 0x0011A7FF:
        return "ban"
    if 0x0011A800 <= cp <= 0x0011ABFF:
        return "warn"
    if 0x0011AC00 <= cp <= 0x0011ADFF:
        return "com"
    if 0x0011AE00 <= cp <= 0x0011AEFF:
        return "soft"
    if 0x0011AF00 <= cp <= SCP_MAX:
        return "err"
    return {
        0x00110000: "bold_on",
        0x00110001: "bold_off",
        0x00110002: "italic_on",
        0x00110003: "italic_off",
        0x00110010: "color",
        0x001100FF: "reset",
    }.get(cp, "plain")


def scp_literals(path):
    """0x0011xxxx codepoint constants defined in a header.  Range bounds,
    block bases and masks name spans/metadata, not characters."""
    found = []
    text = pathlib.Path(path).read_text(encoding="utf-8", errors="replace")
    for m in re.finditer(r"#define\s+(\w+)\s+0x0011([0-9A-Fa-f]{4})U?L?\b",
                         text):
        if re.search(r"_(MIN|MAX|START|END|BASE|MASK|SHIFT|BLOCK|"
                     r"SUPPLEMENT|RANGE|LIMIT)$", m.group(1)):
            continue
        found.append((0x110000 + int(m.group(2), 16), m.group(1)))
    return found


def load_scp_definitions(ow_root, su_root):
    """cp -> family glyph for every SCP character defined by the two
    codebases: codepoint constants in the authoritative SCP-definition
    headers, the registered BANcodes, and the directive families
    expressed over a block base.  Only SCP-definition sources are
    scanned (not the whole tree) so unrelated 0x0011xxxx block bases in
    other subsystems cannot leak in as SCP characters."""
    defs = {}

    def take(cp, family):
        if SCP_MIN <= cp <= SCP_MAX:
            defs.setdefault(cp, family)

    scan_files = [
        su_root / "superunicode" / "include" / "superunicode" / "sucs_types.h",
        ow_root / "inc" / "ow_diag.h",
        ow_root / "inc" / "ow_types.h",
    ]
    for header in sorted((ow_root / "inc" / "bancode").rglob("*.h")):
        scan_files.append(header)
    suas = su_root / "include" / "suas"
    if suas.is_dir():
        for header in sorted(suas.rglob("*.h")):
            scan_files.append(header)
    for path in scan_files:
        if not path.is_file():
            continue
        for cp, _name in scp_literals(path):
            take(cp, scp_family(cp))
    for m in re.finditer(
            r"\{\s*0x0011([0-9A-Fa-f]{4})U,",
            (ow_root / "bancode" / "bancode.c").read_text(encoding="utf-8")):
        cp = 0x110000 + int(m.group(1), 16)
        take(cp, scp_family(cp))
    for offset, name in enumerate(("sbr_mandatory", "sbr_prohibited",
                                  "sbr_opportunistic")):
        defs[SCP_SBR_BASE + offset] = name
    for offset, name in enumerate(("sts_force", "sts_block", "sts_allow")):
        defs[SCP_STS_BASE + offset] = name
    for offset, name in ((1, "dir_ltr"), (2, "dir_rtl"),
                         (4, "dir_push"), (8, "dir_pop")):
        defs[SCP_SDF_BASE + offset] = name
    for script in range(SCP_SCRIPT_COUNT):
        defs[SCP_SCRIPT_BASE + script] = "script"
    return defs


def build_scp_glyphs(vga_data, vga_base):
    """Control pictures for the SCP families, 8x16 1bpp like the VGA ROM.

    The glyph body is copied verbatim from the IBM VGA table (letters,
    arrows, box pieces); only the framing bars are added rows, so every
    pixel still comes from the authentic ROM repertoire."""
    def rows(idx):
        start = vga_base + idx * 16
        return bytes(vga_data[start:start + 16])

    def plaque(letter, extra):
        """A VGA letter between a top and bottom bar."""
        out = [0x00, 0xFF] + list(rows(ord(letter)))[2:12] + extra
        return bytes(out + [0x00] * (16 - len(out)))

    def picture(idx, extra):
        out = [0x00, 0x00] + list(rows(idx))[2:12] + extra
        return bytes(out + [0x00] * (16 - len(out)))

    return {
        # SUCS_FMT_* inline formatting
        "bold_on": plaque("B", [0xFF, 0xFF]),
        "bold_off": plaque("B", [0xFF]),
        "italic_on": plaque("I", [0xFF, 0xFF]),
        "italic_off": plaque("I", [0xFF]),
        "color": picture(0x03, [0x54]),          # heart + R G B dots
        "reset": plaque("R", [0xAA, 0x55]),      # dissolving frame
        # SBR / STS break directives
        "sbr_mandatory": rows(0x13),             # double bang
        "sbr_prohibited": rows(0x16),            # solid bar
        "sbr_opportunistic": rows(0x1D),         # left-right arrow
        "sts_force": rows(0x13),
        "sts_block": rows(0x16),
        "sts_allow": rows(0x1D),
        # SDF directional directives
        "dir_ltr": rows(0x10),                   # right arrow
        "dir_rtl": rows(0x11),                   # left arrow
        "dir_push": rows(0x5B),                  # '[' opens a scope
        "dir_pop": rows(0x5D),                   # ']' closes a scope
        # SSP script-context directive (id encoded in the codepoint)
        "script": picture(0x41, [0x00, 0x54]),   # 'A' + three dots
        # Registry blocks
        "ban": plaque("B", [0xFF, 0x81]),
        "warn": plaque("W", [0xFF, 0x81]),
        "com": plaque("C", [0xFF, 0x81]),
        "soft": plaque("S", [0xFF, 0x81]),
        "err": plaque("E", [0xFF, 0x81]),
        "plain": plaque("E", [0xFF, 0x81]),
    }


def main():
    here = pathlib.Path(__file__).resolve().parent
    repo = here.parent
    if len(sys.argv) > 1:
        vgabios = pathlib.Path(sys.argv[1])
    else:
        qemu = shutil.which("qemu-system-x86_64")
        vgabios = pathlib.Path(qemu).parent / "share" / "vgabios.bin"
    suf_path = pathlib.Path(sys.argv[2]) if len(sys.argv) > 2 else \
        repo / "assets" / "openwindows-terminal.suf"
    docs_root = here.parent.parent
    sucd_dir = docs_root / "superunicode" / "superunicode" / \
        "Public" / "0.1.0" / "sucd"
    efi_font_h = docs_root / "Modular-Bootloader" / "include" / "efi_font.h"
    efi_glyphs = load_efi_glyphs(efi_font_h)
    vga_data, vga_base = locate_vga_table(vgabios, efi_glyphs)

    def glyph_bitmap(cp):
        idx = CP437_MAP[cp]
        start = vga_base + idx * 16
        return vga_data[start:start + 16]

    data = suf_path.read_bytes()
    hdr = parse_header(data)
    assert hdr["magic"] == 0x53554631 and hdr["version"] == 1, "not SUF v1"
    assert hdr["flags"] == 0x0001, f"expected boot-bitmap-only font, flags={hdr['flags']:#x}"
    stored_crc = hdr["checksum"]
    actual_crc = binascii.crc32(data[HEADER_SIZE:]) & 0xFFFFFFFF
    assert stored_crc == actual_crc, \
        f"checksum mismatch: stored {stored_crc:08X} actual {actual_crc:08X}"

    glyph_count = hdr["glyph_count"]
    cmap = {}
    for i in range(hdr["cmap_sz"] // 8):
        cp, gid = struct.unpack_from("<II", data, hdr["cmap_off"] + i * 8)
        cmap[cp] = gid
    metrics = [data[hdr["met_off"] + i * 16:hdr["met_off"] + (i + 1) * 16]
               for i in range(glyph_count)]
    bitmaps = [data[hdr["bmp_off"] + i * 16:hdr["bmp_off"] + (i + 1) * 16]
               for i in range(glyph_count)]
    names_blob = data[hdr["names_off"]:hdr["names_off"] + hdr["names_sz"]]

    # The font is based on the IBM VGA 8x16 table: existing ASCII
    # glyphs must already match efi_font.h byte-for-byte.
    mismatched = [cp for cp, g in efi_glyphs.items()
                  if cp in cmap and bitmaps[cmap[cp]] != g]
    assert not mismatched, \
        f"ASCII glyphs differ from IBM VGA table at {[hex(c) for c in mismatched]}"
    print("ASCII glyphs verified byte-identical to IBM VGA 8x16 (efi_font.h)")

    def add_glyph(cp, bitmap):
        gid = len(bitmaps)
        bitmaps.append(bitmap)
        ref = metrics[cmap[0x41]]  # 'A' metric as the template
        metrics.append(ref[:12] + struct.pack("<I", gid * 16))
        cmap[cp] = gid
        return gid

    def ensure_glyph(cp):
        """Glyph id for cp, taking the bitmap from the VGA table."""
        if cp in cmap:
            return cmap[cp]
        if cp not in CP437_MAP:
            raise SystemExit(f"no IBM VGA glyph for U+{cp:04X} "
                             f"(not in CP437 map {sorted(CP437_MAP)})")
        bitmap = glyph_bitmap(cp)
        gid = add_glyph(cp, bitmap)
        print(f"  new glyph U+{cp:04X} -> gid {gid} "
              f"bits={sum(bin(b).count('1') for b in bitmap)}")
        return gid

    # Replace any previously rasterized non-VGA bitmaps for the
    # CP437-mapped glyphs with authentic VGA table bytes.
    for cp in CP437_MAP:
        if cp in cmap:
            gid = cmap[cp]
            fresh = glyph_bitmap(cp)
            if bitmaps[gid] != fresh:
                bitmaps[gid] = fresh
                print(f"  U+{cp:04X} bitmap replaced with IBM VGA glyph "
                      f"(CP437 {CP437_MAP[cp]:02X})")

    # --- SUVMutations ------------------------------------------------------
    mutations = sucd_dir / "SUVMutations.txt"
    merges = deletes = relocates = 0
    mutation_skips = set()  # cps that must never gain their own glyph
    for line in mutations.read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"):
            continue
        fields = line.split(";")
        action, source_s, target_s = fields[0], fields[3], fields[4]
        source = int(source_s, 16)
        target = int(target_s, 16) if target_s else 0
        if action == "MERGE":
            mutation_skips.add(source)
            gid = ensure_glyph(target)
            if cmap.get(source) != gid:
                cmap[source] = gid
                merges += 1
        elif action == "DELETE":
            mutation_skips.add(source)
            if source in cmap:
                del cmap[source]
                deletes += 1
        elif action == "RELOCATE":
            mutation_skips.add(source)
            if source in cmap:
                cmap[target] = cmap.pop(source)
                relocates += 1
        # RENAME: cmap unchanged by definition.

    # --- SUCSData native prototypes ---------------------------------------
    prototypes = []
    for line in (sucd_dir / "SUCSData.txt").read_text(
            encoding="utf-8").splitlines():
        if not line or line.startswith("#"):
            continue
        fields = line.split(";")
        if len(fields) != 3 or "-" in fields[0] or fields[2] != "0":
            continue
        cp = int(fields[0], 16)
        if cp >= 0x120000:
            prototypes.append(cp)
    prototypes.sort()
    letters = "SVDRMLBC"  # SEAL VERSION DEPRECATED RELOCATE MUTABILITY LEGACY BOUNDARY REVISION
    for i, cp in enumerate(prototypes):
        gid = cmap[ord(letters[i])]
        if cmap.get(cp) != gid:
            cmap[cp] = gid
            print(f"  prototype U+{cp:06X} -> glyph of '{letters[i]}' (gid {gid})")

    # --- Full Ginux Uni2-VGA16 repertoire -----------------------------------
    ginux_rs = pathlib.Path(sys.argv[3]) if len(sys.argv) > 3 else \
        pathlib.Path.home() / "Pictures" / "ginux" / "kernel" / "src" / \
        "console_font.rs"
    if not ginux_rs.exists():
        raise SystemExit(f"Ginux console font table not found: {ginux_rs}")
    ginux_glyphs = load_ginux_glyphs(ginux_rs)
    # Identical bitmaps share a glyph id (cmap is many-to-one by design,
    # as the SUVMP merges and native prototypes already rely on).
    bitmap_gid = {}
    for gid, bitmap in enumerate(bitmaps):
        bitmap_gid.setdefault(bitmap, gid)
    added = reused = 0
    for cp in sorted(ginux_glyphs):
        if cp in cmap or cp in mutation_skips:
            continue
        bitmap = ginux_glyphs[cp]
        if bitmap in bitmap_gid:
            cmap[cp] = bitmap_gid[bitmap]
            reused += 1
        else:
            gid = add_glyph(cp, bitmap)
            bitmap_gid[bitmap] = gid
            added += 1
    print(f"Ginux Uni2 repertoire: {added} new glyphs, {reused} shared "
          f"bitmap ids, {len(ginux_glyphs)} codepoints in source table")

    # --- System Control Plane characters ------------------------------------
    # Every SCP character defined by SuperUnicode or OpenWindows, keyed by
    # its SUCS codepoint and drawn as a VGA-style control picture.
    scp_bitmaps = build_scp_glyphs(vga_data, vga_base)
    scp_defs = load_scp_definitions(repo, docs_root / "superunicode")
    # Drop stale SCP cmap entries that are no longer defined (keeps the
    # font in sync when registry slots are intentionally left empty).
    stale_scp = [cp for cp in cmap
                 if SCP_MIN <= cp <= SCP_MAX and cp not in scp_defs]
    for cp in stale_scp:
        del cmap[cp]
    bitmap_gid = {}
    for gid, bitmap in enumerate(bitmaps):
        bitmap_gid.setdefault(bitmap, gid)
    scp_added = scp_shared = 0
    for cp in sorted(scp_defs):
        if cp in cmap:
            continue
        bitmap = scp_bitmaps[scp_defs[cp]]
        if bitmap in bitmap_gid:
            cmap[cp] = bitmap_gid[bitmap]
            scp_shared += 1
        else:
            gid = add_glyph(cp, bitmap)
            bitmap_gid[bitmap] = gid
            scp_added += 1
    scp_families = {}
    for family in scp_defs.values():
        scp_families[family] = scp_families.get(family, 0) + 1
    print(f"SCP: {len(scp_defs)} codepoints ({scp_added} new glyphs, "
          f"{scp_shared} shared, {len(stale_scp)} stale removed): " +
          ", ".join(f"{k}={v}" for k, v in sorted(scp_families.items())))

    # --- Rebuild ------------------------------------------------------------
    glyph_count = len(bitmaps)
    cmap_blob = b"".join(struct.pack("<II", cp, cmap[cp])
                         for cp in sorted(cmap))
    metrics_blob = b"".join(metrics)
    bitmaps_blob = b"".join(bitmaps)

    out = bytearray(data[:HEADER_SIZE])  # copy header, patch fields below
    cmap_off = HEADER_SIZE
    body = bytearray(cmap_blob)
    pad = (-len(body)) % 16
    body += bytes(pad)
    met_off = HEADER_SIZE + len(body)
    body += metrics_blob
    bmp_off = met_off + len(metrics_blob)
    body += bitmaps_blob
    names_off = bmp_off + len(bitmaps_blob)
    body += names_blob
    while (HEADER_SIZE + len(body)) % 16:
        body += b"\x00"

    def put(off, fmt, value):
        struct.pack_into(fmt, out, off, value)

    put(0x08, "<I", glyph_count)
    put(0x20, "<I", cmap_off)
    put(0x24, "<I", len(cmap_blob))
    put(0x28, "<I", met_off)
    put(0x2C, "<I", len(metrics_blob))
    put(0x30, "<I", bmp_off)
    put(0x34, "<I", len(bitmaps_blob))
    put(0x6C, "<I", names_off)
    put(0x70, "<I", len(names_blob))
    full = bytes(out) + bytes(body)
    checksum = binascii.crc32(full[HEADER_SIZE:]) & 0xFFFFFFFF
    full = bytearray(full)
    struct.pack_into("<I", full, 0x60, checksum)

    suf_path.write_bytes(bytes(full))
    print(f"SUVMutations: merges={merges} deletes={deletes} "
          f"relocates={relocates}; prototypes={len(prototypes)}")
    print(f"font: glyphs={glyph_count} cmap={len(cmap)} "
          f"size={len(full)} checksum={checksum:08X} -> {suf_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
