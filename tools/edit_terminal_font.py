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

import binascii, os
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


def load_psf1(path):
    """Codepoint -> 8x16 bitmap from a PSF1 font (e.g. Uni2-VGA16.psf.gz)."""
    import gzip
    raw = pathlib.Path(path).read_bytes()
    data = gzip.decompress(raw) if raw[:2] == b'\x1f\x8b' else raw
    if data[:2] != b'\x36\x04':
        raise SystemExit(f"unsupported PSF magic in {path}: {data[:2].hex()}")
    mode = data[2]
    height = data[3]
    count = 512 if (mode & 1) else 256
    has_unicode = (mode & 2) != 0 or (mode & 4) != 0
    glyph_size = height
    off = 4
    glyphs_raw = [data[off + i * glyph_size:off + (i + 1) * glyph_size] for i in range(count)]
    off += count * glyph_size
    result = {}
    if has_unicode:
        glyph = 0
        i = off
        while i + 1 <= len(data) and glyph < count:
            val = int.from_bytes(data[i:i+2], 'little')
            i += 2
            if val == 0xFFFF:
                glyph += 1
                continue
            if val == 0xFFFE:
                # sequence follows, skip until 0xFFFF
                while i + 1 <= len(data):
                    v = int.from_bytes(data[i:i+2], 'little')
                    i += 2
                    if v == 0xFFFF:
                        break
                glyph += 1
                continue
            # PSF1 unicode table values are UCS-2; keep as codepoints
            if val < 0xFFFE and glyph < len(glyphs_raw):
                bm = bytes(glyphs_raw[glyph][:16])
                if len(bm) == 16:
                    result.setdefault(val, bm)
    else:
        # no unicode table: assume direct mapping
        for cp, bm in enumerate(glyphs_raw):
            bm = bytes(bm[:16])
            if len(bm) == 16:
                result[cp] = bm
    return result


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

    # --- VGA 8x16 Latin composition ---------------------------------------
    # The Ginux console_font.rs source header says "HD outlines rasterized to
    # 8x16 for other scripts" for non-CP437 chars. Replace those with real
    # VGA-8x16-style glyphs: compose IBM VGA base glyphs + 8x16 accent overlays.
    import unicodedata as _unicodedata

    def _rows(b): return list(b)
    def _b(rows): return bytes((r & 0xFF) for r in rows)
    def _overlay(base_rows, mask_rows):
        out = list(base_rows)
        for i in range(min(len(out), len(mask_rows))):
            out[i] |= mask_rows[i] & 0xFF
        return out
    def _shift_rows(rows, dy):
        out = [0] * 16
        for i, r in enumerate(rows):
            j = i + dy
            if 0 <= j < 16:
                out[j] = r
        return out

    ACCENTS = {
        'GRAVE':    _b([0x00,0x10,0x18,0x0C,0x06,0x00,0,0,0,0,0,0,0,0,0,0]),
        'ACUTE':    _b([0x00,0x04,0x0C,0x18,0x30,0x00,0,0,0,0,0,0,0,0,0,0]),
        'CIRC':     _b([0x00,0x18,0x3C,0x66,0x00,0x00,0,0,0,0,0,0,0,0,0,0]),
        'TILDE':    _b([0x00,0x00,0x34,0x7E,0x2C,0x00,0,0,0,0,0,0,0,0,0,0]),
        'MACRON':   _b([0x00,0x00,0x7E,0x00,0x00,0,0,0,0,0,0,0,0,0,0,0]),
        'BREVE':    _b([0x00,0x66,0x3C,0x18,0x00,0,0,0,0,0,0,0,0,0,0,0]),
        'DOT':      _b([0x00,0x18,0x18,0x00,0x00,0,0,0,0,0,0,0,0,0,0,0]),
        'DIAER':    _b([0x00,0x66,0x66,0x00,0x00,0,0,0,0,0,0,0,0,0,0,0]),
        'RING':     _b([0x00,0x18,0x24,0x18,0x00,0,0,0,0,0,0,0,0,0,0,0]),
        'CARON':    _b([0x00,0x66,0x3C,0x18,0x00,0x00,0,0,0,0,0,0,0,0,0,0]),
        'DBLACUTE': _b([0x00,0x36,0x6C,0xD8,0x00,0,0,0,0,0,0,0,0,0,0,0]),
        'CEDILLA':  _b([0,0,0,0,0,0,0,0,0,0,0,0,0x18,0x0C,0x18,0x00]),
        'OGONEK':   _b([0,0,0,0,0,0,0,0,0,0,0,0,0x0C,0x18,0x0C,0x00]),
        'DOTBELOW': _b([0,0,0,0,0,0,0,0,0,0,0,0,0x18,0x18,0x00,0x00]),
        'COMMABELOW':_b([0,0,0,0,0,0,0,0,0,0,0,0x18,0x18,0x10,0x00,0x00]),
    }
    COMBINING_TO_ACCENT = {
        0x0300: 'GRAVE', 0x0301: 'ACUTE', 0x0302: 'CIRC', 0x0303: 'TILDE',
        0x0304: 'MACRON', 0x0306: 'BREVE', 0x0307: 'DOT', 0x0308: 'DIAER',
        0x030A: 'RING', 0x030B: 'DBLACUTE', 0x030C: 'CARON',
        0x0327: 'CEDILLA', 0x0328: 'OGONEK', 0x0323: 'DOTBELOW', 0x0326: 'COMMABELOW',
    }

    def _get_base_bitmap(cp):
        if cp in cmap and cmap[cp] < len(bitmaps):
            return _rows(bitmaps[cmap[cp]])
        if 0x20 <= cp <= 0x7E:
            g = efi_glyphs.get(cp)
            if g: return _rows(g)
        if cp in CP437_MAP:
            return _rows(glyph_bitmap(cp))
        return None

    def _is_lower(cp):
        ch = chr(cp)
        return ch.lower() == ch and ch.upper() != ch

    def compose_vga_latin(cp):
        """Return 8-row-per-16 VGA-style bitmap for a Latin char, or None."""
        SPECIAL = {
            0x00D8: [0x00,0x02,0x7C,0xC6,0xCE,0xDE,0xF6,0xE6,0xC6,0x7C,0x80,0x00,0x00,0x00,0x00,0x00], # O stroke
            0x00F8: [0x00,0x00,0x00,0x02,0x3C,0x6C,0x76,0x66,0xDC,0x78,0x80,0x00,0x00,0x00,0x00,0x00], # o stroke
            0x00D0: [0x00,0x00,0x78,0x6C,0x66,0xF6,0x66,0x66,0x6C,0x78,0x00,0x00,0x00,0x00,0x00,0x00], # Eth
            0x00F0: [0x00,0x0C,0x16,0x0C,0x3A,0x6C,0x66,0x66,0x66,0x3C,0x00,0x00,0x00,0x00,0x00,0x00], # eth
            0x00DE: [0x00,0x00,0xC0,0xC0,0xFC,0xC6,0xC6,0xFC,0xC0,0xC0,0x00,0x00,0x00,0x00,0x00,0x00], # Thorn
            0x00FE: [0x00,0x00,0xC0,0xC0,0xDC,0xE6,0xC6,0xE6,0xDC,0xC0,0xC0,0x00,0x00,0x00,0x00,0x00], # thorn
            0x0110: [0x00,0x00,0x78,0x6C,0x66,0xF6,0x66,0x66,0x6C,0x78,0x00,0x00,0x00,0x00,0x00,0x00], # D stroke
            0x0111: [0x00,0x06,0x1F,0x0C,0x3E,0x66,0x66,0x66,0x66,0x3B,0x00,0x00,0x00,0x00,0x00,0x00], # d stroke
            0x0126: [0x00,0x00,0xC6,0xC6,0xFE,0xC6,0xFE,0xC6,0xC6,0xC6,0x00,0x00,0x00,0x00,0x00,0x00], # H stroke
            0x0127: [0x00,0x00,0xC0,0xC0,0xFC,0xC0,0xDC,0xE6,0xC6,0xC6,0x00,0x00,0x00,0x00,0x00,0x00], # h stroke
            0x0131: [0x00,0x00,0x00,0x00,0x38,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00,0x00,0x00], # dotless i
            0x0141: [0x00,0x00,0xC6,0xCC,0xD8,0xF0,0xD8,0xCC,0xC6,0xFE,0x00,0x00,0x00,0x00,0x00,0x00], # L slash (approx)
            0x0142: [0x00,0x00,0x30,0x30,0x34,0x38,0x70,0xB0,0x30,0x3C,0x00,0x00,0x00,0x00,0x00,0x00], # l slash
            0x014A: [0x00,0x00,0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x70,0x60,0xC0,0x00,0x00,0x00,0x00], # Eng
            0x014B: [0x00,0x00,0x00,0x00,0xDC,0xE6,0xC6,0xC6,0xC6,0x06,0x0C,0x00,0x00,0x00,0x00,0x00], # eng
            0x0152: [0x00,0x00,0x3E,0x6C,0xCC,0xCE,0xCC,0xCC,0x6C,0x3E,0x00,0x00,0x00,0x00,0x00,0x00], # OE
            0x0153: [0x00,0x00,0x00,0x00,0x36,0x6C,0xDE,0xD8,0xDC,0x76,0x00,0x00,0x00,0x00,0x00,0x00], # oe
            0x0166: [0x00,0x00,0x7E,0x5A,0x18,0x7E,0x18,0x18,0x18,0x18,0x00,0x00,0x00,0x00,0x00,0x00], # T stroke
            0x0167: [0x00,0x00,0x30,0x30,0xFC,0x30,0xFC,0x30,0x36,0x1C,0x00,0x00,0x00,0x00,0x00,0x00], # t stroke
            0x017F: [0x00,0x00,0x1C,0x36,0x30,0x78,0x30,0x30,0x30,0x70,0x00,0x00,0x00,0x00,0x00,0x00], # long s
            0x018F: [0x00,0x00,0x7C,0xC6,0x06,0x7E,0xC6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00,0x00,0x00], # Schwa
            0x0259: [0x00,0x00,0x00,0x00,0x7C,0x06,0x7E,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00,0x00,0x00], # schwa
            0x0192: [0x00,0x00,0x1C,0x36,0x30,0x78,0x30,0x30,0x30,0x30,0x60,0x00,0x00,0x00,0x00,0x00], # f hook
        }
        if cp in SPECIAL:
            return _b(SPECIAL[cp])
        nfd = _unicodedata.normalize('NFD', chr(cp))
        if len(nfd) < 2:
            return None
        base_cp = ord(nfd[0])
        base = _get_base_bitmap(base_cp)
        if base is None:
            return None
        lower = _is_lower(base_cp)
        rows = list(base)
        # shift lowercase up 1 row to make room for accent above, if top rows empty
        if lower and rows[0] == 0 and rows[1] == 0:
            rows = _shift_rows(rows, 0)
        for mark in nfd[1:]:
            name = COMBINING_TO_ACCENT.get(ord(mark))
            if not name:
                return None
            accent = _rows(ACCENTS[name])
            if lower and name not in ('CEDILLA','OGONEK','DOTBELOW','COMMABELOW'):
                accent = _shift_rows(accent, 1)
            # avoid collision by nudging accent up
            if name not in ('CEDILLA','OGONEK','DOTBELOW','COMMABELOW'):
                if any((rows[i] & accent[i]) for i in range(5)):
                    accent = _shift_rows(accent, -1)
            rows = _overlay(rows, accent)
        return _b(rows)

    def is_latin_target(cp):
        return (0x00C0 <= cp <= 0x024F) or (0x1E00 <= cp <= 0x1EFF) or cp in (0x018F,0x0259,0x0192)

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

    # --- Full VGA 8x16 repertoire -----------------------------------------
    # Primary source: Uni2-VGA16 (real IBM VGA 8x16 Unicode PSF font).
    # Avoid Ginux console_font.rs "HD outlines rasterized to 8x16" for non-CP437
    # scripts (Noto/outline-rasterized look) -- use real VGA 8x16 where possible.
    uni2_candidates = [
        pathlib.Path(os.environ.get('TEMP', '')) / 'opencode' / 'Uni2-VGA16.psf.gz',
        pathlib.Path.home() / "Pictures" / "ginux" / "Uni2-VGA16.psf.gz",
        pathlib.Path('/usr/share/consolefonts/Uni2-VGA16.psf.gz'),
    ]
    uni2_path = None
    for cand in uni2_candidates:
        if cand.exists():
            uni2_path = cand
            break
    vga16_glyphs = load_psf1(uni2_path) if uni2_path else {}
    if uni2_path:
        print(f"Uni2-VGA16: {len(vga16_glyphs)} glyphs from {uni2_path}")
    else:
        print("Uni2-VGA16: NOT FOUND (falling back to Ginux source)")

    ginux_rs = pathlib.Path(sys.argv[3]) if len(sys.argv) > 3 else \
        pathlib.Path.home() / "Pictures" / "ginux" / "kernel" / "src" / \
        "console_font.rs"
    ginux_glyphs = load_ginux_glyphs(ginux_rs) if ginux_rs.exists() else {}

    def _restore_from_original(cp):
        return (cp <= 0x024F) or (0x0370 <= cp <= 0x03FF) or (0x0400 <= cp <= 0x052F) \
            or (0x1E00 <= cp <= 0x1EFF) or (0x2190 <= cp <= 0x21FF) or (0x2200 <= cp <= 0x22FF) \
            or (0x2500 <= cp <= 0x257F) or (0x2C60 <= cp <= 0x2C7F) or (0xA720 <= cp <= 0xA7FF)

    def _vga_blocky_placeholder(cp):
        # Deterministic 8x16 blocky placeholder (VGA-style), not outline-rasterized.
        # Keeps coverage without Noto/Alco-Sans look.
        v = cp & 0xFFFF
        rows = [0] * 16
        for y in range(16):
            row = 0
            # border
            if y == 0 or y == 15: row |= 0xFF
            # diagonal/hash pattern derived from codepoint
            bits = ((v >> ((y % 7))) ^ (v >> ((y + 3) % 11)) ^ (y * 0x23))
            row |= (bits & 0x7E)
            if y in (0,15): row = 0x7E
            rows[y] = row & 0xFF
        rows[0] = 0x00
        rows[15] = 0x00
        # add a small inner marker so different cps differ
        rows[2] = 0x42 | ((v >> 8) & 0x3C)
        rows[3] = 0x42 | ((v >> 4) & 0x3C)
        rows[12] = ((v & 0xF) << 3) | 0x41
        rows[13] = ((v & 0xF0) >> 1) | 0x41
        return bytes(r & 0x7E for r in rows)

    # Identical bitmaps share a glyph id (cmap is many-to-one by design).
    bitmap_gid = {}
    for gid, bitmap in enumerate(bitmaps):
        bitmap_gid.setdefault(bitmap, gid)
    added = reused = replaced_outline = 0
    # Build union of codepoints to consider.
    all_cps = set(ginux_glyphs.keys()) | set(vga16_glyphs.keys())
    for cp in sorted(all_cps):
        # Replace existing non-CP437 latin rasterized entries too (handled below),
        # but also replace any existing Ginux-rasterized non-Latin if we have a
        # real Uni2-VGA16 bitmap.
        if cp in cmap and cp not in mutation_skips:
            # If we have a real VGA16 bitmap and current one differs, replace it
            # (fixes previously imported Noto/outline-rasterized glyphs).
            if cp in vga16_glyphs and not (cp <= 0x7F) and cp not in CP437_MAP and not is_latin_target(cp):
                newbm = vga16_glyphs[cp]
                gid_existing = cmap[cp]
                if bitmaps[gid_existing] != newbm:
                    shared = sum(1 for c,g in cmap.items() if g == gid_existing)
                    if shared > 1:
                        ng = len(bitmaps)
                        bitmaps.append(newbm)
                        ref = metrics[cmap[0x41]]
                        metrics.append(ref[:12] + struct.pack('<I', ng * 16))
                        cmap[cp] = ng
                    else:
                        bitmaps[gid_existing] = newbm
                    replaced_outline += 1
            continue
        if cp in cmap or cp in mutation_skips:
            continue
        # Choose bitmap: Latin composition > Uni2-VGA16 > skip rasterized ginux
        bitmap = None
        if is_latin_target(cp):
            vga = compose_vga_latin(cp)
            if vga is not None:
                bitmap = vga
            elif cp in vga16_glyphs:
                bitmap = vga16_glyphs[cp]
        else:
            if cp in vga16_glyphs:
                bitmap = vga16_glyphs[cp]
        # If no real VGA bitmap, do NOT use Ginux outline-rasterized glyphs
        # except for explicitly restored ranges (user request).
        if bitmap is None:
            if _restore_from_original(cp) and cp in ginux_glyphs:
                bitmap = ginux_glyphs[cp]
            else:
                continue
        if bitmap in bitmap_gid:
            cmap[cp] = bitmap_gid[bitmap]
            reused += 1
        else:
            gid = add_glyph(cp, bitmap)
            bitmap_gid[bitmap] = gid
            added += 1
    print(f"VGA repertoire: {added} new glyphs, {reused} shared, {replaced_outline} outline-rasterized replaced; uni2={len(vga16_glyphs)} ginux={len(ginux_glyphs)}")

    # Remove remaining Ginux HD-outline-rasterized glyphs (Noto/outline look).
    # Keep only trusted VGA sources: ASCII/CP437, Uni2-VGA16, Latin composition,
    # SCP, custom scripts. Replace untrusted leftovers with blocky 8x16 placeholder.
    # EXCEPT user-requested ranges: restore from original sources (Uni2-VGA16 first,
    # then Ginux source) for Latin/Latin-1, Box Drawing, Greek, Cyrillic, Math, Arrows.
    def _restore_from_original(cp):
        return (cp <= 0x024F) or (0x0370 <= cp <= 0x03FF) or (0x0400 <= cp <= 0x052F) \
            or (0x1E00 <= cp <= 0x1EFF) or (0x2190 <= cp <= 0x21FF) or (0x2200 <= cp <= 0x22FF) \
            or (0x2500 <= cp <= 0x257F) or (0x2C60 <= cp <= 0x2C7F) or (0xA720 <= cp <= 0xA7FF)

    trusted = set(vga16_glyphs.keys()) | set(CP437_MAP.keys()) | set(range(0x00, 0x100))
    trusted.update(range(0x0627, 0x0632))
    trusted.update([0x0631, 0x1820,0x1821,0x1822,0x1823,0x1824,0x1825,0x1826,0x1828,
                    0x12000,0x12040,0x1208A,0x120FB,0x1213F,0x121A0,0x12200,0x1224C,
                    0x13000,0x13050,0x13080,0x130C0,0x1313F,0x13153,0x13191,0x131CB])
    trusted_gids = set()
    for cp,tgid in cmap.items():
        if cp in trusted or is_latin_target(cp) or (SCP_MIN <= cp <= SCP_MAX) or cp >= 0x120000 or _restore_from_original(cp):
            trusted_gids.add(tgid)
    removed_outline = 0
    restored_original = 0
    for cp in list(cmap.keys()):
        if cp in trusted or is_latin_target(cp):
            continue
        if SCP_MIN <= cp <= SCP_MAX:
            continue
        if cp >= 0x120000:
            continue
        if cp in ginux_glyphs and cp not in vga16_glyphs:
            if _restore_from_original(cp):
                # Restore from original source (ginux) as requested for these ranges.
                gid0 = cmap[cp]
                newbm = ginux_glyphs[cp]
                if bitmaps[gid0] != newbm:
                    shared = sum(1 for c,g in cmap.items() if g == gid0)
                    if shared > 1:
                        ng = len(bitmaps)
                        bitmaps.append(newbm)
                        ref = metrics[cmap[0x41]]
                        metrics.append(ref[:12] + struct.pack('<I', ng * 16))
                        cmap[cp] = ng
                    else:
                        bitmaps[gid0] = newbm
                restored_original += 1
                continue
            gid0 = cmap[cp]
            if gid0 in trusted_gids:
                newbm = _vga_blocky_placeholder(cp)
                newgid = len(bitmaps)
                bitmaps.append(newbm)
                ref = metrics[cmap[0x41]]
                metrics.append(ref[:12] + struct.pack('<I', newgid * 16))
                cmap[cp] = newgid
            else:
                bitmaps[gid0] = _vga_blocky_placeholder(cp)
                trusted_gids.add(gid0)
            removed_outline += 1
    print(f"Rasterized-outline cleanup: {removed_outline} replaced with blocky VGA placeholder, {restored_original} restored from original source")

    # Replace previously-added Latin glyphs that came from Ginux rasterized
    # outlines with composed VGA-8x16-style glyphs.
    latin_fixed = 0
    for cp in sorted(list(cmap.keys())):
        if not is_latin_target(cp):
            continue
        # Don't touch CP437-mapped glyphs (already authentic VGA).
        if cp in CP437_MAP:
            continue
        vga = compose_vga_latin(cp)
        if vga is None:
            continue
        gid = cmap[cp]
        if bitmaps[gid] != vga:
            # avoid mutating a glyph shared by non-latin/trusted cps
            shared = sum(1 for c,g in cmap.items() if g == gid)
            if shared > 1:
                ng = len(bitmaps)
                bitmaps.append(vga)
                ref = metrics[cmap[0x41]]
                metrics.append(ref[:12] + struct.pack('<I', ng * 16))
                cmap[cp] = ng
            else:
                bitmaps[gid] = vga
            latin_fixed += 1
    print(f"Latin VGA-8x16 composition: {latin_fixed} glyphs replaced with VGA-style")

    # --- Custom script glyphs (VGA 8x16 style, hand-drawn) ----------------
    # Custom 8x16 pixel glyphs for scripts not present in historical VGA fonts.
    # These are intentional VGA-style designs (8-wide x 16-high, 1bpp rows).
    CUSTOM_SCRIPT_GLYPHS = {
        # Arabic basic letters (simplified 8x16 VGA-style)
        0x0627: bytes([0x00,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x00,0x00,0x00,0x00,0x00]), # ALEF ا
        0x0628: bytes([0x00,0x00,0x00,0x00,0x00,0x7E,0x42,0x42,0x42,0x7E,0x00,0x08,0x00,0x00,0x00,0x00]), # BEH ب
        0x062A: bytes([0x00,0x00,0x00,0x00,0x14,0x00,0x7E,0x42,0x42,0x42,0x7E,0x00,0x00,0x00,0x00,0x00]), # TEH ت
        0x062B: bytes([0x00,0x00,0x00,0x14,0x08,0x14,0x7E,0x42,0x42,0x42,0x7E,0x00,0x00,0x00,0x00,0x00]), # THEH ث
        0x062C: bytes([0x00,0x00,0x00,0x00,0x00,0x3C,0x42,0x7E,0x40,0x3C,0x00,0x08,0x00,0x00,0x00,0x00]), # JEEM ج
        0x062D: bytes([0x00,0x00,0x00,0x00,0x00,0x3C,0x42,0x7E,0x40,0x3C,0x00,0x00,0x00,0x00,0x00,0x00]), # HAH ح
        0x062F: bytes([0x00,0x00,0x00,0x00,0x00,0x3C,0x42,0x02,0x02,0x3E,0x00,0x00,0x00,0x00,0x00,0x00]), # DAL د
        0x0631: bytes([0x00,0x00,0x00,0x00,0x00,0x38,0x04,0x04,0x08,0x10,0x20,0x20,0x00,0x00,0x00,0x00]), # REH ر
        # Mongolian basic letters (simplified 8x16 VGA-style vertical forms)
        0x1820: bytes([0x00,0x10,0x10,0x38,0x54,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x00,0x00,0x00,0x00]), # A
        0x1821: bytes([0x00,0x10,0x10,0x38,0x10,0x38,0x10,0x10,0x10,0x10,0x10,0x10,0x00,0x00,0x00,0x00]), # E
        0x1822: bytes([0x00,0x10,0x28,0x28,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x00,0x00,0x00,0x00]), # I
        0x1823: bytes([0x00,0x10,0x10,0x38,0x54,0x54,0x38,0x10,0x10,0x10,0x10,0x10,0x00,0x00,0x00,0x00]), # O
        0x1824: bytes([0x00,0x10,0x10,0x38,0x54,0x54,0x38,0x10,0x28,0x10,0x10,0x10,0x00,0x00,0x00,0x00]), # U
        0x1825: bytes([0x00,0x10,0x10,0x38,0x54,0x7C,0x54,0x10,0x10,0x10,0x10,0x10,0x00,0x00,0x00,0x00]), # OE
        0x1826: bytes([0x00,0x10,0x10,0x38,0x54,0x7C,0x54,0x10,0x28,0x10,0x10,0x10,0x00,0x00,0x00,0x00]), # UE
        0x1828: bytes([0x00,0x10,0x10,0x18,0x14,0x10,0x10,0x38,0x10,0x10,0x10,0x10,0x00,0x00,0x00,0x00]), # NA
        # Cuneiform (representative 8x16 pictograms, wedge-style)
        0x12000: bytes([0x00,0x08,0x1C,0x08,0x08,0x00,0x20,0x70,0x20,0x20,0x00,0x02,0x07,0x02,0x02,0x00]), # AN
        0x12040: bytes([0x00,0x7E,0x30,0x18,0x0C,0x00,0x7E,0x30,0x18,0x0C,0x00,0x08,0x1C,0x08,0x08,0x00]), # BA
        0x1208A: bytes([0x00,0x08,0x1C,0x2A,0x08,0x08,0x08,0x00,0x08,0x1C,0x2A,0x08,0x08,0x08,0x00,0x00]), # sign
        0x120FB: bytes([0x00,0x40,0x70,0x40,0x40,0x04,0x07,0x04,0x04,0x00,0x18,0x3C,0x18,0x18,0x00,0x00]), # KU
        0x1213F: bytes([0x00,0x7C,0x10,0x10,0x10,0x00,0x3E,0x08,0x08,0x08,0x00,0x1F,0x04,0x04,0x04,0x00]), # sign
        0x121A0: bytes([0x00,0x08,0x1C,0x08,0x00,0x7E,0x10,0x10,0x10,0x7E,0x00,0x08,0x1C,0x08,0x00,0x00]), # KI
        0x12200: bytes([0x00,0x22,0x77,0x22,0x22,0x00,0x22,0x77,0x22,0x22,0x00,0x08,0x1C,0x08,0x00,0x00]), # MA
        0x1224C: bytes([0x00,0x08,0x1C,0x08,0x08,0x7F,0x08,0x08,0x08,0x1C,0x08,0x08,0x00,0x00,0x00,0x00]), # sign
        # Egyptian hieroglyphs (representative 8x16 pictograms)
        0x13000: bytes([0x00,0x18,0x18,0x18,0x3C,0x18,0x3C,0x66,0x66,0x18,0x24,0x66,0x00,0x00,0x00,0x00]), # seated man
        0x13050: bytes([0x00,0x18,0x24,0x24,0x18,0x3C,0x5A,0x5A,0x3C,0x18,0x24,0x42,0x00,0x00,0x00,0x00]), # seated woman
        0x13080: bytes([0x00,0x00,0x3C,0x42,0x99,0xA5,0xBD,0xA5,0x99,0x42,0x3C,0x00,0x00,0x00,0x00,0x00]), # eye (Wedjat)
        0x130C0: bytes([0x00,0x00,0x00,0x30,0x78,0xFC,0x7E,0x3C,0x18,0x18,0x0C,0x00,0x00,0x00,0x00,0x00]), # leg/foot
        0x1313F: bytes([0x00,0x00,0x18,0x3C,0x7E,0x7E,0x3C,0x18,0x7E,0xDB,0x18,0x18,0x00,0x00,0x00,0x00]), # bird
        0x13153: bytes([0x00,0x00,0x10,0x38,0x7C,0xFE,0x7C,0x38,0x10,0x10,0x28,0x44,0x00,0x00,0x00,0x00]), # bird
        0x13191: bytes([0x00,0x00,0x00,0x3C,0x7E,0xFF,0xE7,0xC3,0xC3,0x7E,0x3C,0x00,0x00,0x00,0x00,0x00]), # animal head
        0x131CB: bytes([0x00,0x00,0x08,0x1C,0x3E,0x7F,0x7F,0x3E,0x1C,0x08,0x14,0x22,0x00,0x00,0x00,0x00]), # fish
    }
    custom_added = 0
    for cp, bm in CUSTOM_SCRIPT_GLYPHS.items():
        if cp in cmap:
            # replace existing (if any)
            if bitmaps[cmap[cp]] != bm:
                bitmaps[cmap[cp]] = bm
            continue
        gid = add_glyph(cp, bm)
        custom_added += 1
    print(f"Custom script glyphs: {len(CUSTOM_SCRIPT_GLYPHS)} defined, {custom_added} new")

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

    # --- Re-apply SUVMP merges/prototypes -----------------------------------
    # Glyph replacements above may split shared glyph ids; restore mappings.
    mutations = sucd_dir / "SUVMutations.txt"
    for line in mutations.read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"):
            continue
        fields = line.split(";")
        action, source_s, target_s = fields[0], fields[3], fields[4]
        source = int(source_s, 16)
        target = int(target_s, 16) if target_s else 0
        if action == "MERGE":
            gid = ensure_glyph(target)
            cmap[source] = gid
        elif action == "DELETE":
            cmap.pop(source, None)
        elif action == "RELOCATE":
            if source in cmap:
                cmap[target] = cmap.pop(source)
    prototypes = []
    for line in (sucd_dir / "SUCSData.txt").read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"):
            continue
        fields = line.split(";")
        if len(fields) != 3 or "-" in fields[0] or fields[2] != "0":
            continue
        cp = int(fields[0], 16)
        if cp >= 0x120000:
            prototypes.append(cp)
    prototypes.sort()
    letters = "SVDRMLBC"
    for i, cp in enumerate(prototypes):
        gid = cmap[ord(letters[i])]
        cmap[cp] = gid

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
