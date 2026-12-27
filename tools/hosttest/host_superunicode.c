#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../superunicode/suf/include/suf/suf_parser.h"
#include "ow_terminal_font.h"

#include "../../superunicode/include/suas/suas_sktc.h"
#include "../../superunicode/include/suas/suas_sucha.h"
#include "../../superunicode/include/suas/suas_stx.h"
#include "../../superunicode/include/sutr/sutr_sfs.h"
#include "../../superunicode/include/sutr/sutr_sie.h"
#include "../../superunicode/include/sutr/sutr_sim.h"
#include "../../superunicode/include/sutr/sutr_skc.h"
#include "../../superunicode/sutf/include/sutf.h"
#include "../../superunicode/sust/include/sust.h"
#include "../../superunicode/include/suas/suas_stim.h"
#include "../../superunicode/include/suas/suas_sdf.h"
#include "../../superunicode/include/suas/suas_sncs.h"
#include "../../superunicode/include/suts/suts_susn.h"
#include "../../superunicode/include/suas/suas_sucd.h"
#include "../../superunicode/include/suas/suas_ssp.h"
#include "../../superunicode/superunicode/include/superunicode/sucs_types.h"
#include "../../superunicode/superunicode/include/superunicode/sucs_mutability.h"
#include "../../inc/ow_superunicode.h"
#include "../../inc/ow_syscall.h"
#include "../../inc/ow_vfs.h"

static int check_impl(bool condition, int *passed, int line)
{
    if (condition) {
        ++*passed;
        return 0;
    }
    printf("[FAIL] host_superunicode check at line %d\n", line);
    return 1;
}
#define check(condition, passed) check_impl((condition), (passed), __LINE__)

static unsigned glyph_bit_count(const uint8_t *bitmap)
{
    unsigned bits = 0u;
    unsigned i;
    for (i = 0u; i < 16u; ++i) {
        uint8_t row = bitmap[i];
        while (row != 0u) {
            bits += (unsigned)(row & 1u);
            row >>= 1;
        }
    }
    return bits;
}

static bool framebuffer_matches_glyph(const uint32_t *framebuffer,
                                      uint32_t pitch, uint32_t x, uint32_t y,
                                      const uint8_t *bitmap, uint32_t fg,
                                      uint32_t bg)
{
    uint32_t row;
    for (row = 0u; row < 16u; ++row) {
        uint32_t col;
        for (col = 0u; col < 8u; ++col) {
            uint32_t expected = (bitmap[row] & (0x80u >> col)) != 0u ? fg : bg;
            if (framebuffer[(y + row) * pitch + x + col] != expected) {
                return false;
            }
        }
    }
    return true;
}

int test_superunicode_run(int *out_passed)
{
    int passed = 0;
    int failures = 0;
    suas_sktc_report_t report;
    sutr_sie_queue_t events;
    sutr_sim_channel_t channel;
    sutr_skc_buffer_t console;
    uint32_t event = 0;
    char payload[8] = {0};
    size_t payload_length = 0;
    uint8_t transport[8];
    sucs_char_t decoded = SUCS_INVALID_CODEPOINT;
    sucs_ex_char_t extended_decoded = 0;
    suas_stx_state_t text_state;
    static const uint8_t terminal_text[] = "OpenWindows SUTF console\r\n";
    static const uint8_t clear_screen[] = "\x1b[2J\x1b[H";

    if (out_passed == NULL) {
        return 1;
    }

    /* SUCD data is an optional runtime image in this hosted harness; verify
     * the authority surface without requiring that image to be mounted. */
    failures += check(suas_sucha_version_string() != NULL, &passed);
    failures += check(sutr_sfs_valid_name("kernel", 6), &passed);
    failures += check(!sutr_sfs_valid_name("bad/name", 8), &passed);
    failures += check(suas_stx_version_string() != NULL, &passed);
    suas_stx_init(&text_state);
    failures += check(suas_stx_feed(&text_state, (sucs_ex_char_t)'A'),
                      &passed);

    sutr_sie_init(&events);
    failures += check(sutr_sie_push(&events, 0x41u), &passed);
    failures += check(sutr_sie_pop(&events, &event) && event == 0x41u, &passed);

    sutr_sim_init(&channel);
    failures += check(sutr_sim_send(&channel, "boot", 4), &passed);
    failures += check(sutr_sim_receive(&channel, payload, sizeof(payload),
                                       &payload_length) &&
                     payload_length == 4 && payload[0] == 'b', &passed);

    sutr_skc_init(&console);
    failures += check(sutr_skc_write(&console, "SuperUnicode", 12) &&
                     console.length == 12, &passed);
    failures += check(OwSuperUnicodeConsoleWrite("kernel SUTF\r\n", 12),
                      &passed);
    failures += check(OwSuperUnicodeFontReady(), &passed);
    failures += check(OwSuperUnicodeFontGlyph((uint32_t)'A') != NULL, &passed);
    failures += check(OwSuperUnicodeValidateSutf(
                          (const uint8_t *)"valid", 5u),
                      &passed);
    failures += check(sutf8_encode_char((sucs_char_t)'A', transport,
                                        sizeof(transport)) == 1u,
                      &passed);
    failures += check(sutf8_decode_char(transport, 1u, &decoded) == 1u &&
                     decoded == (sucs_char_t)'A', &passed);
    failures += check(sust64_encode((sucs_ex_char_t)0x1234u, transport,
                                    sizeof(transport)) == SUST64_BYTES,
                      &passed);
    failures += check(sust64_decode(transport, sizeof(transport),
                                    &extended_decoded) == SUST64_BYTES &&
                     extended_decoded == (sucs_ex_char_t)0x1234u, &passed);
    {
        static const uint8_t malformed[] = {0xFFu};
        failures += check(!OwSuperUnicodeValidateSutf(malformed,
                                                       sizeof(malformed)),
                          &passed);
    }
    failures += check(OwSuperUnicodeRenderSutf(
                          terminal_text, sizeof(terminal_text) - 1u),
                      &passed);
    failures += check(OwSuperUnicodeTextPlane()->writes > 0u, &passed);

    /* --- Embedded SUF font: header, cmap, lookups, and fallback --------- */
    {
        suf_header_t font_header;
        uint32_t cmap_count = 0u;
        bool printable_complete = true;
        bool representative_ok = true;
        const char *family = NULL;
        size_t family_len = 0u;
        const uint8_t *fallback;
        uint32_t fallback_gid = 0xFFFFFFFFu;
        uint32_t cp;
        unsigned i;
        static const uint32_t representative_cps[] = {
            0x20u, 0x21u, 0x2Eu, 0x30u, 0x39u, 0x41u, 0x5Au, 0x7Eu
        };
        static const uint32_t representative_gids[] = {
            1u, 2u, 15u, 17u, 26u, 34u, 59u, 95u
        };
        static const unsigned representative_bits[] = {
            0u, 24u, 4u, 48u, 35u, 39u, 36u, 10u
        };

        failures += check(sizeof(ow_terminal_font_data) ==
                              ow_terminal_font_size,
                          &passed);
        failures += check(ow_terminal_font_size == 114352u, &passed);
        failures += check(suf_validate_header(ow_terminal_font_data,
                                              ow_terminal_font_size,
                                              &font_header) == SUF_OK,
                          &passed);
        failures += check(font_header.magic == SUF_MAGIC, &passed);
        failures += check(font_header.version == SUF_VERSION_CURRENT, &passed);
        failures += check((font_header.flags & SUF_FLAG_BOOT_BITMAP) != 0u,
                          &passed);
        failures += check(font_header.glyph_count == 2775u, &passed);
        failures += check(font_header.checksum == 0x8EC5BB0Au, &passed);
        failures += check(font_header.boot_bitmap_width == 8u, &passed);
        failures += check(font_header.boot_bitmap_height == 16u, &passed);
        failures += check(font_header.boot_bitmap_bpp == 1u, &passed);
        failures += check(font_header.boot_bitmap_size ==
                              2775u * 16u,
                          &passed);

        failures += check(font_header.cmap_size %
                              sizeof(suf_cmap_entry_t) == 0u,
                          &passed);
        cmap_count = font_header.cmap_size /
                     (uint32_t)sizeof(suf_cmap_entry_t);
        failures += check(cmap_count == 3172u, &passed);

        /* Every cmap key is a SUCS codepoint in the 31-bit SUCS cmap form
         * (no ExtSUCS flag): valid in the SUCS taxonomy, sorted, unique,
         * with an in-range glyph id.  The key space is SUCS (not Unicode),
         * so it includes native-plane SUCSData prototype entries
         * (0x120000+) and the System Control Plane characters defined by
         * OpenWindows/SuperUnicode (0x00110000-0x0011FFFF). */
        {
            bool cmap_sucs_ok =
                (font_header.flags & SUF_FLAG_EXTSUCS) == 0u;
            uint32_t prev_cp = 0u;

            for (i = 0u; i < cmap_count; i++) {
                suf_cmap_entry_t entry;

                memcpy(&entry,
                       ow_terminal_font_data + font_header.cmap_offset +
                           (size_t)i * sizeof(entry),
                       sizeof(entry));
                if (!sucs_is_valid((sucs_char_t)entry.codepoint) ||
                    entry.glyph_id >= font_header.glyph_count ||
                    (i > 0u && entry.codepoint <= prev_cp)) {
                    cmap_sucs_ok = false;
                }
                prev_cp = entry.codepoint;
            }
            failures += check(cmap_sucs_ok, &passed);
        }
        /* System Control Plane characters defined by OpenWindows and
         * SuperUnicode must be present in the SUCS-keyed cmap and resolve
         * to real VGA-style control pictures (non-empty glyph bitmaps).
         * These are control-plane codepoints, not text: they get visible
         * glyphs so the font can render them diagnostically. */
        {
            static const uint32_t scp_defined[] = {
                0x110000u, 0x110001u, 0x110002u, 0x110003u, 0x110010u, 0x110020u, 0x110021u, 0x110022u,
                0x110040u, 0x110041u, 0x110042u, 0x1100FFu, 0x110101u, 0x110102u, 0x110104u, 0x110108u,
                0x112000u, 0x112001u, 0x112002u, 0x112003u, 0x112004u, 0x112005u, 0x112006u, 0x112007u,
                0x112008u, 0x112009u, 0x11200Au, 0x11200Bu, 0x11200Cu, 0x11200Du, 0x11200Eu, 0x11200Fu,
                0x112010u, 0x112011u, 0x112012u, 0x112013u, 0x11A000u, 0x11A001u, 0x11A002u, 0x11A003u,
                0x11A004u, 0x11A005u, 0x11A006u, 0x11A008u, 0x11A009u, 0x11A00Au, 0x11A00Bu, 0x11A00Cu,
                0x11A00Du, 0x11A3E0u, 0x11A800u, 0x11A801u, 0x11A802u, 0x11A803u, 0x11A804u, 0x11A805u,
                0x11A806u, 0x11A807u, 0x11AC01u, 0x11AC02u, 0x11AC03u, 0x11AC04u, 0x11AC05u, 0x11AC06u,
                0x11AC07u, 0x11AC08u, 0x11AC09u, 0x11AC0Au, 0x11AC0Bu, 0x11AC0Cu, 0x11AC0Du, 0x11AC0Eu,
                0x11AC0Fu, 0x11AC10u, 0x11AC11u, 0x11AC12u, 0x11AC13u, 0x11AC14u, 0x11AC15u, 0x11AE00u,
                0x11AE01u, 0x11AE02u, 0x11AE03u, 0x11AEE0u, 0x11AEE1u, 0x11AEE2u, 0x11AEE3u, 0x11AEE4u,
                0x11AEE9u, 0x11AEEAu, 0x11AEF0u, 0x11AEF1u, 0x11AEF2u, 0x11AEF3u, 0x11AEF4u, 0x11AEF5u,
                0x11AEF6u, 0x11AEF7u, 0x11AF01u, 0x11AF02u, 0x11AF03u, 0x11AF04u, 0x11AF05u, 0x11AF06u,
                0x11AF07u, 0x11AF08u, 0x11AF09u, 0x11AF10u, 0x11AF11u, 0x11AF12u, 0x11AF13u, 0x11AF14u,
                0x11AF15u, 0x11AF16u, 0x11AF17u
            };
            size_t scp_defined_count = sizeof(scp_defined) / sizeof(scp_defined[0]);
            size_t scp_cmap_count = 0u;
            bool scp_ok = true;
            uint32_t prev_scp = 0u;

            for (i = 0u; i < cmap_count; i++) {
                suf_cmap_entry_t entry;
                memcpy(&entry,
                       ow_terminal_font_data + font_header.cmap_offset +
                           (size_t)i * sizeof(entry),
                       sizeof(entry));
                if (entry.codepoint >= SUCS_SCP_MIN &&
                    entry.codepoint <= SUCS_SCP_MAX) {
                    scp_cmap_count++;
                }
            }
            failures += check(scp_cmap_count == scp_defined_count, &passed);

            for (i = 0u; i < scp_defined_count; i++) {
                const uint8_t *glyph = NULL;
                size_t glyph_bytes = 0u;
                uint32_t gid = 0xFFFFFFFFu;
                uint32_t cp = scp_defined[i];
                bool has_ink = false;
                size_t b;

                if (i > 0u && cp <= prev_scp) {
                    scp_ok = false;
                    break;
                }
                prev_scp = cp;
                if (suf_lookup_glyph_id(ow_terminal_font_data,
                                        ow_terminal_font_size,
                                        cp, &gid) != SUF_OK ||
                    suf_get_boot_bitmap(ow_terminal_font_data,
                                        ow_terminal_font_size,
                                        gid, &glyph, &glyph_bytes) != SUF_OK ||
                    glyph == NULL || glyph_bytes < 16u) {
                    scp_ok = false;
                    break;
                }
                for (b = 0u; b < 16u; b++) {
                    if (glyph[b] != 0u) {
                        has_ink = true;
                        break;
                    }
                }
                if (!has_ink) {
                    scp_ok = false;
                    break;
                }
            }
            failures += check(scp_ok, &passed);
            failures += check(scp_defined_count == 115u, &passed);
        }

        /* Hebrew block (IBM VGA-style glyphs from the Ginux Uni2 table):
         * letters and final forms resolve to real bitmaps. */
        {
            static const uint32_t hebrew_cps[] = {0x5D0u, 0x5E9u, 0x5DAu,
                                                  0x5DDu, 0x5DFu, 0x5E3u,
                                                  0x5E5u, 0x5EAu};
            bool hebrew_ok = true;
            unsigned hi;

            for (hi = 0u; hi < sizeof(hebrew_cps) / sizeof(hebrew_cps[0]);
                 hi++) {
                const uint8_t *bm =
                    OwSuperUnicodeFontGlyph(hebrew_cps[hi]);
                if (bm == NULL || glyph_bit_count(bm) == 0u) {
                    hebrew_ok = false;
                }
            }
            failures += check(hebrew_ok, &passed);
        }

        /* Full Uni2-VGA16 repertoire (Greek/Cyrillic/box/fullwidth): */
        {
            static const uint32_t uni2_cps[] = {0x3B1u, 0x3A9u, 0x430u,
                                                0x444u, 0x2500u, 0x2550u,
                                                0xFF21u, 0x20ACu, 0x3C1u};
            bool uni2_ok = true;
            unsigned ui;

            for (ui = 0u; ui < sizeof(uni2_cps) / sizeof(uni2_cps[0]);
                 ui++) {
                const uint8_t *bm =
                    OwSuperUnicodeFontGlyph(uni2_cps[ui]);
                if (bm == NULL || glyph_bit_count(bm) == 0u) {
                    uni2_ok = false;
                }
            }
            /* SUVMP DELETE 0x0149 must stay absent despite Uni2 having
             * a bitmap for it; MERGE 0x212B shares the angstrom glyph. */
            failures += check(uni2_ok &&
                                  OwSuperUnicodeFontGlyph(0x149u) == NULL &&
                                  OwSuperUnicodeFontGlyph(0x212Bu) ==
                                      OwSuperUnicodeFontGlyph(0xC5u),
                              &passed);
        }

        /* SUVMP 0.1.0 rectifications applied to the cmap (see
         * tools/edit_terminal_font.py): merged sources resolve to their
         * target glyphs, deleted codepoints have no entry, and the
         * SUCSData native prototypes map to their initial letters. */
        {
            static const uint32_t merge_pairs[][2] = {
                {0x2126u, 0x3A9u}, /* OHM SIGN -> GREEK CAPITAL OMEGA */
                {0x212Au, 0x4Bu},  /* KELVIN SIGN -> LATIN CAPITAL K */
                {0x212Bu, 0xC5u},  /* ANGSTROM SIGN -> LATIN CAPITAL A RING */
                {0x2329u, 0x3008u}, /* LEFT ANGLE BRACKET -> CJK */
                {0x232Au, 0x3009u}, /* RIGHT ANGLE BRACKET -> CJK */
            };
            uint32_t gid_seal = 0xFFFFFFFFu;
            uint32_t gid_s = 0xFFFFFFFFu;
            uint32_t gid_deleted = 0xFFFFFFFFu;
            bool merges_ok = true;
            unsigned mi;

            for (mi = 0u; mi < sizeof(merge_pairs) / sizeof(merge_pairs[0]);
                 mi++) {
                uint32_t gid_source = 0xFFFFFFFFu;
                uint32_t gid_target = 0xFFFFFFFFu;

                if (suf_lookup_glyph_id(ow_terminal_font_data,
                                        ow_terminal_font_size,
                                        merge_pairs[mi][0],
                                        &gid_source) != SUF_OK ||
                    suf_lookup_glyph_id(ow_terminal_font_data,
                                        ow_terminal_font_size,
                                        merge_pairs[mi][1],
                                        &gid_target) != SUF_OK ||
                    gid_source != gid_target) {
                    merges_ok = false;
                }
            }
            failures += check(merges_ok, &passed);
            failures += check(
                suf_lookup_glyph_id(ow_terminal_font_data,
                                    ow_terminal_font_size, 0x120000u,
                                    &gid_seal) == SUF_OK &&
                suf_lookup_glyph_id(ow_terminal_font_data,
                                    ow_terminal_font_size, (uint32_t)'S',
                                    &gid_s) == SUF_OK &&
                gid_seal == gid_s, &passed);
            failures += check(
                suf_lookup_glyph_id(ow_terminal_font_data,
                                    ow_terminal_font_size, 0x149u,
                                    &gid_deleted) == SUF_ERR_GLYPH_NOT_FOUND,
                &passed);
        }

        for (cp = 0x20u; cp <= 0x7Eu; ++cp) {
            uint32_t glyph_id = 0xFFFFFFFFu;
            const uint8_t *bitmap = NULL;
            size_t bitmap_size = 0u;
            if (suf_lookup_glyph_id(ow_terminal_font_data,
                                    ow_terminal_font_size, cp,
                                    &glyph_id) != SUF_OK ||
                suf_get_boot_bitmap(ow_terminal_font_data,
                                    ow_terminal_font_size, glyph_id,
                                    &bitmap, &bitmap_size) != SUF_OK ||
                bitmap_size != 16u || bitmap == NULL ||
                OwSuperUnicodeFontGlyph(cp) == NULL ||
                memcmp(OwSuperUnicodeFontGlyph(cp), bitmap, 16u) != 0) {
                printable_complete = false;
            }
        }
        failures += check(printable_complete, &passed);

        for (i = 0u; i < sizeof(representative_cps) /
                            sizeof(representative_cps[0]); ++i) {
            uint32_t glyph_id = 0xFFFFFFFFu;
            const uint8_t *bitmap = OwSuperUnicodeFontGlyph(
                representative_cps[i]);
            if (suf_lookup_glyph_id(ow_terminal_font_data,
                                    ow_terminal_font_size,
                                    representative_cps[i],
                                    &glyph_id) != SUF_OK ||
                glyph_id != representative_gids[i] || bitmap == NULL ||
                glyph_bit_count(bitmap) != representative_bits[i]) {
                representative_ok = false;
            }
        }
        failures += check(representative_ok, &passed);

        failures += check(suf_lookup_glyph_id(ow_terminal_font_data,
                                              ow_terminal_font_size, 0u,
                                              &fallback_gid) == SUF_OK &&
                              fallback_gid == 0u,
                          &passed);
        fallback = OwSuperUnicodeFontGlyph(0u);
        failures += check(fallback != NULL &&
                              glyph_bit_count(fallback) == 54u &&
                              fallback[0] == 0xFFu && fallback[15] == 0x00u,
                          &passed);
        failures += check(OwSuperUnicodeFontGlyph(0x10FFFFu) == NULL, &passed);

        failures += check(suf_get_name(ow_terminal_font_data,
                                       ow_terminal_font_size, 1u,
                                       &family, &family_len) == SUF_OK &&
                              family != NULL && family_len == 24u &&
                              strncmp(family, "OpenWindows Terminal SUF",
                                      family_len) == 0,
                          &passed);
        printf("[SUF] embedded=%lu bytes magic=0x%08lX glyphs=%lu "
               "bitmap=%ux%u/%ubpp cmap=%lu checksum=0x%08lX family=%.*s\n",
               (unsigned long)ow_terminal_font_size,
               (unsigned long)font_header.magic,
               (unsigned long)font_header.glyph_count,
               (unsigned)font_header.boot_bitmap_width,
               (unsigned)font_header.boot_bitmap_height,
               (unsigned)font_header.boot_bitmap_bpp,
               (unsigned long)cmap_count,
               (unsigned long)font_header.checksum,
               (int)(family != NULL ? family_len : 0u),
               family != NULL ? family : "(missing)");
        printf("[SUF] fallback: cp=0x0 gid=%lu bitmap_bytes=16 bits=%u\n",
               (unsigned long)fallback_gid,
               fallback != NULL ? glyph_bit_count(fallback) : 0u);
    }

    /* --- CLI bytes travel through SCTE into the SCTS cell plane --------- */
    {
        static const uint8_t cli_text[] = "CLI> ";
        const scts_plane_t *plane;

        failures += check(OwSuperUnicodeRenderSutf(clear_screen,
                                                   sizeof(clear_screen) - 1u),
                          &passed);
        failures += check(OwSuperUnicodeConsoleWrite((const char *)cli_text,
                                                     sizeof(cli_text) - 1u),
                          &passed);
        plane = OwSuperUnicodeTextPlane();
        failures += check(plane->rows == 25u && plane->cols == 80u, &passed);
        failures += check(plane->cursor_row == 0u &&
                              plane->cursor_col == sizeof(cli_text) - 1u,
                          &passed);
        failures += check(plane->cells[0].cp == (uint32_t)'C' &&
                              plane->cells[1].cp == (uint32_t)'L' &&
                              plane->cells[2].cp == (uint32_t)'I' &&
                              plane->cells[3].cp == (uint32_t)'>' &&
                              plane->cells[4].cp == (uint32_t)' ',
                          &passed);
        printf("[SUF] CLI->SCTE->SCTS: row=%u col=%u cells=\"CLI> \"\n",
               (unsigned)plane->cursor_row, (unsigned)plane->cursor_col);
    }

    /* --- The renderer draws the actual SUF bitmap into the framebuffer --- */
    {
        static const uint8_t proof_text[] = "AZ09? ~az";
        static uint32_t framebuffer[2775u * 16u];
        const size_t proof_len = sizeof(proof_text) - 1u;
        const uint32_t fg = 0xFF00FF00u;
        const uint32_t bg = 0xFF000000u;
        const scts_plane_t *plane;
        const uint8_t *fallback;
        uint8_t unknown[8];
        size_t unknown_len;
        bool cells_ok = true;
        bool pixels_ok = true;
        unsigned pixel_cells = 0u;
        unsigned i;

        failures += check(OwSuperUnicodeRenderSutf(clear_screen,
                                                   sizeof(clear_screen) - 1u),
                          &passed);
        failures += check(OwSuperUnicodeRenderSutf(
                              proof_text, proof_len), &passed);
        unknown_len = sutf8_encode_char((sucs_char_t)0x10FFFFu, unknown,
                                        sizeof(unknown));
        failures += check(unknown_len == 4u, &passed);
        failures += check(OwSuperUnicodeRenderSutf(unknown, unknown_len),
                          &passed);

        plane = OwSuperUnicodeTextPlane();
        failures += check(plane->cursor_row == 0u &&
                              plane->cursor_col == proof_len + 1u,
                          &passed);
        for (i = 0u; i < proof_len; ++i) {
            if (plane->cells[i].cp != (uint32_t)proof_text[i]) {
                cells_ok = false;
            }
        }
        if (plane->cells[proof_len].cp != 0x10FFFFu) {
            cells_ok = false;
        }
        failures += check(cells_ok, &passed);

        for (i = 0u; i < sizeof(framebuffer) /
                            sizeof(framebuffer[0]); ++i) {
            framebuffer[i] = 0xDEADBEEFu;
        }
        failures += check(OwSuperUnicodeRenderPlane(framebuffer, 640u, 16u,
                                                    640u, fg, bg),
                          &passed);

        for (i = 0u; i < proof_len; ++i) {
            const uint8_t *glyph = OwSuperUnicodeFontGlyph(
                (uint32_t)proof_text[i]);
            if (glyph == NULL ||
                !framebuffer_matches_glyph(framebuffer, 640u, i * 8u, 0u,
                                           glyph, fg, bg)) {
                pixels_ok = false;
            } else {
                ++pixel_cells;
            }
        }
        fallback = OwSuperUnicodeFontGlyph(0u);
        if (fallback == NULL ||
            !framebuffer_matches_glyph(framebuffer, 640u,
                                       (uint32_t)proof_len * 8u, 0u,
                                       fallback, fg, bg)) {
            pixels_ok = false;
        } else {
            ++pixel_cells;
        }
        failures += check(pixels_ok, &passed);
        printf("[SUF] renderer: %u/%u cells pixel-exact "
               "(\"%s\" + fallback cp=0x10FFFF -> gid 0)\n",
               pixel_cells, (unsigned)proof_len + 1u, (const char *)proof_text);
    }

    /* --- SUTR-014 OKTP: OpenWindows text integration profile ------------ */
    {
        const char *oktp_bad_doc = (const char *)"unset";
        size_t oktp_bad_index = 9999u;
        const oktp_matrix_entry_t *oktp_entry;
        const oktp_level_t *oktp_level0;
        const oktp_gap_t *oktp_gap1;
        const oktp_gate_t *oktp_gate_k1;

        failures += check(OwSuperUnicodeOkTpVersion() != NULL &&
                          strncmp(OwSuperUnicodeOkTpVersion(),
                                  "SUTR-014", 8u) == 0, &passed);
        failures += check(strcmp(OwSuperUnicodeOkTpStatusName(OKTP_OK),
                                 "OKTP_OK") == 0, &passed);

        failures += check(OwSuperUnicodeOkTpMatrixCount() > 0u, &passed);
        oktp_entry = OwSuperUnicodeOkTpMatrixFind("lib/sucs.c mode switching");
        failures += check(oktp_entry != NULL &&
                          OwSuperUnicodeOkTpEntryCites(oktp_entry, "SUTR-0") &&
                          OwSuperUnicodeOkTpEntryCites(oktp_entry, "SUTR-1") &&
                          !OwSuperUnicodeOkTpEntryCites(oktp_entry, "SUAS-018"),
                      &passed);
        failures += check(OwSuperUnicodeOkTpMatrixDocCount("SUAS-018") > 0u &&
                          OwSuperUnicodeOkTpMatrixDocCount("SUTS-012") > 0u,
                      &passed);
        failures += check(OwSuperUnicodeOkTpMatrixAt(
                              OwSuperUnicodeOkTpMatrixCount()) == NULL &&
                          OwSuperUnicodeOkTpMatrixFind("no/such/subsystem") == NULL,
                      &passed);

        oktp_level0 = OwSuperUnicodeOkTpLevel(OKTP_LEVEL_KT0);
        failures += check(oktp_level0 != NULL &&
                          OwSuperUnicodeOkTpLevelFind("KT-0") == oktp_level0 &&
                          OwSuperUnicodeOkTpLevelMet(OKTP_LEVEL_KT0),
                      &passed);

        failures += check(OwSuperUnicodeOkTpGapCount() > 0u, &passed);
        oktp_gap1 = OwSuperUnicodeOkTpGapFind("G-1");
        failures += check(oktp_gap1 != NULL &&
                          strcmp(oktp_gap1->closed_by, "SUAS-018") == 0,
                      &passed);

        failures += check(OwSuperUnicodeOkTpGateCount() > 0u, &passed);
        oktp_gate_k1 = OwSuperUnicodeOkTpGateFind("K-1");
        failures += check(oktp_gate_k1 != NULL &&
                          oktp_gate_k1->command != NULL &&
                          oktp_gate_k1->command[0] != '\0', &passed);

        failures += check(OwSuperUnicodeOkTpCheckCitation("SUAS-018") == OKTP_OK &&
                          OwSuperUnicodeOkTpCheckCitation("SUTS-012") == OKTP_OK &&
                          OwSuperUnicodeOkTpCheckCitation("SUTR-014") == OKTP_OK,
                      &passed);
        failures += check(OwSuperUnicodeOkTpCheckCitation("SUAS-999") ==
                          OKTP_E_CITATION &&
                          OwSuperUnicodeOkTpCheckCitation(NULL) == OKTP_E_NULL,
                      &passed);
        failures += check(OwSuperUnicodeOkTpVerify(&oktp_bad_doc,
                                                   &oktp_bad_index) == OKTP_OK &&
                          oktp_bad_doc == NULL, &passed);

        printf("[OKTP] %s matrix=%lu gaps=%lu gates=%lu KT-0=%u verify=%s\n",
               OwSuperUnicodeOkTpVersion(),
               (unsigned long)OwSuperUnicodeOkTpMatrixCount(),
               (unsigned long)OwSuperUnicodeOkTpGapCount(),
               (unsigned long)OwSuperUnicodeOkTpGateCount(),
               OwSuperUnicodeOkTpLevelMet(OKTP_LEVEL_KT0) ? 1u : 0u,
               OwSuperUnicodeOkTpStatusName(OKTP_OK));
    }

    /* --- SUSICL decimal formatting (root locale, ungrouped) ------------ */
    {
        static char num[32];

        failures += check(OwSuperUnicodeStdicVersion() != NULL, &passed);
        failures += check(OwSuperUnicodeFormatI64(num, sizeof(num), 0) &&
                          strcmp(num, "0") == 0, &passed);
        failures += check(OwSuperUnicodeFormatI64(num, sizeof(num),
                                                  1234567) &&
                          strcmp(num, "1234567") == 0, &passed);
        failures += check(OwSuperUnicodeFormatI64(
                              num, sizeof(num),
                              (-9223372036854775807LL - 1LL)) &&
                          strcmp(num, "-9223372036854775808") == 0, &passed);
        failures += check(OwSuperUnicodeFormatU64(
                              num, sizeof(num), 18446744073709551615ULL) &&
                          strcmp(num, "18446744073709551615") == 0, &passed);
        printf("[SUSICL] version=%s u64max=%s\n",
               OwSuperUnicodeStdicVersion(), num);
    }

    /* --- SUTF text metrics + grapheme-cluster measurement -------------- */
    {
        static const uint8_t clustered[] = {'a', 0xCC, 0x81, 'b'};
        static const uint8_t one_cluster[] = {'a', 0xCC, 0x81};
        static const uint8_t malformed[] = {0xFF};

        failures += check(OwSuperUnicodeTextCpLength(clustered,
                                                     sizeof(clustered)) == 3u,
                          &passed);
        failures += check(OwSuperUnicodePrevClusterLength(one_cluster,
                                                          sizeof(one_cluster)) ==
                              sizeof(one_cluster), &passed);
        failures += check(OwSuperUnicodePrevClusterLength(clustered,
                                                          sizeof(clustered)) ==
                              1u, &passed);
        failures += check(OwSuperUnicodeTextWidth(
                              (const uint8_t *)"abc", 3u) == 3u, &passed);
        failures += check(OwSuperUnicodeTextWidth(malformed,
                                                  sizeof(malformed)) ==
                              (size_t)-1, &passed);
        /* Cursor-motion measurements behind the shell editor. */
        failures += check(OwSuperUnicodeNextClusterLength(clustered,
                                                          sizeof(clustered)) ==
                              3u, &passed);
        failures += check(OwSuperUnicodePrevWordLength(
                              (const uint8_t *)"ab cd", 5u) == 2u &&
                          OwSuperUnicodeNextWordLength(
                              (const uint8_t *)"ab cd", 5u) == 2u, &passed);
    }

    /* --- SUCF-C normalization facade (SUSICL NFC) ----------------------- */
    {
        static const uint8_t decomposed[] = {0x65, 0xCC, 0x81};
        uint8_t normalized[16];
        size_t normalized_len = 0u;

        failures += check(OwSuperUnicodeNormalizeSutfC(
                              decomposed, sizeof(decomposed), normalized,
                              sizeof(normalized), &normalized_len) &&
                          normalized_len == 2u && normalized[0] == 0xC3u &&
                          normalized[1] == 0xA9u, &passed);
    }

    /* --- Byte-stream SUTF decoder (UART ingress) ------------------------ */
    {
        uint32_t cp = 0u;

        OwSuperUnicodeDecodeReset();
        failures += check(!OwSuperUnicodeDecodeByte(0xF0u, &cp), &passed);
        failures += check(!OwSuperUnicodeDecodeByte(0x90u, &cp), &passed);
        failures += check(!OwSuperUnicodeDecodeByte(0x80u, &cp), &passed);
        failures += check(OwSuperUnicodeDecodeByte(0x80u, &cp) &&
                          cp == 0x10000u, &passed);
        failures += check(OwSuperUnicodeDecodeByte((uint8_t)'A', &cp) &&
                          cp == (uint32_t)'A', &passed);
        failures += check(!OwSuperUnicodeDecodeByte(0xFFu, &cp), &passed);
        OwSuperUnicodeDecodeReset();
    }

    /* --- STIM keyboard layout (SUAS-019 over PS/2 set 1) ---------------- */
    {
        uint8_t out[16];
        size_t out_len = 0u;

        failures += check(OwSuperUnicodeInputKeyEvent(
                              0x1Eu, 0u, STIM_ACT_PRESS, out, sizeof(out),
                              &out_len) && out_len == 1u && out[0] == 'a',
                          &passed);
        failures += check(OwSuperUnicodeInputKeyEvent(
                              0x1Eu, STIM_MOD_SHIFT, STIM_ACT_PRESS, out,
                              sizeof(out), &out_len) && out_len == 1u &&
                          out[0] == 'A', &passed);
        failures += check(OwSuperUnicodeInputKeyEvent(
                              0x1Eu, STIM_MOD_CAPS, STIM_ACT_PRESS, out,
                              sizeof(out), &out_len) && out_len == 1u &&
                          out[0] == 'A', &passed);
        failures += check(OwSuperUnicodeInputKeyEvent(
                              0x1Eu, STIM_MOD_SHIFT | STIM_MOD_CAPS,
                              STIM_ACT_PRESS, out, sizeof(out), &out_len) &&
                          out_len == 1u && out[0] == 'A', &passed);
        failures += check(OwSuperUnicodeInputKeyEvent(
                              0x02u, STIM_MOD_CAPS, STIM_ACT_PRESS, out,
                              sizeof(out), &out_len) && out_len == 1u &&
                          out[0] == '1', &passed);
        failures += check(OwSuperUnicodeInputKeyEvent(
                              0x1Eu, 0u, STIM_ACT_REPEAT, out, sizeof(out),
                              &out_len) && out_len == 1u && out[0] == 'a',
                          &passed);
        failures += check(OwSuperUnicodeInputKeyEvent(
                              0x1Eu, 0u, STIM_ACT_RELEASE, out, sizeof(out),
                              &out_len) && out_len == 0u, &passed);
        /* Dead keys: AltGr+grave arms, next vowel composes (a -> à);
         * an uncomposable next key flushes the spacing accent. */
        failures += check(OwSuperUnicodeInputKeyEvent(
                              0x29u, STIM_MOD_ALTGR, STIM_ACT_PRESS, out,
                              sizeof(out), &out_len) && out_len == 0u,
                          &passed);
        failures += check(OwSuperUnicodeInputKeyEvent(
                              0x1Eu, 0u, STIM_ACT_PRESS, out, sizeof(out),
                              &out_len) && out_len == 2u && out[0] == 0xC3u &&
                          out[1] == 0xA0u, &passed);
        failures += check(OwSuperUnicodeInputKeyEvent(
                              0x28u, STIM_MOD_ALTGR, STIM_ACT_PRESS, out,
                              sizeof(out), &out_len) && out_len == 0u,
                          &passed);
        failures += check(OwSuperUnicodeInputKeyEvent(
                              0x30u, 0u, STIM_ACT_PRESS, out, sizeof(out),
                              &out_len) && out_len == 3u &&
                          out[0] == 0xC2u && out[1] == 0xB4u &&
                          out[2] == (uint8_t)'b', &passed);
    }

    /* --- SCP inline formatting + styled rendering ----------------------- */
    {
        static uint32_t styled_fb[2775u * 16u];
        const scts_plane_t *plane;
        uint8_t directive[8];
        size_t directive_len;
        uint64_t directives_before = OwSuperUnicodeScpDirectiveCount();
        uint64_t bancodes_before = OwSuperUnicodeScpBancodeDropped();
        const uint8_t *glyph_b;
        unsigned i;
        bool styled_ok = true;

        failures += check(OwSuperUnicodeRenderSutf(
                              clear_screen, sizeof(clear_screen) - 1u),
                          &passed);
        directive_len = sutf8_encode_char((sucs_char_t)SUCS_FMT_BOLD_ON,
                                          directive, sizeof(directive));
        failures += check(directive_len == 5u &&
                          OwSuperUnicodeRenderSutf(directive, directive_len) &&
                          OwSuperUnicodeScpBoldActive(), &passed);
        failures += check(OwSuperUnicodeRenderSutf(
                              (const uint8_t *)"B", 1u), &passed);
        directive_len = sutf8_encode_char((sucs_char_t)SUCS_FMT_BOLD_OFF,
                                          directive, sizeof(directive));
        failures += check(OwSuperUnicodeRenderSutf(directive, directive_len) &&
                          !OwSuperUnicodeScpBoldActive(), &passed);
        failures += check(OwSuperUnicodeRenderSutf(
                              (const uint8_t *)"c", 1u), &passed);
        directive_len = sutf8_encode_char((sucs_char_t)SUCS_FMT_RESET,
                                          directive, sizeof(directive));
        failures += check(OwSuperUnicodeRenderSutf(directive, directive_len),
                          &passed);
        /* A BANcode registry codepoint must never reach the text plane. */
        directive_len = sutf8_encode_char(
            (sucs_char_t)SUCS_BANCODE_RANGE_MIN, directive, sizeof(directive));
        failures += check(OwSuperUnicodeRenderSutf(directive, directive_len) &&
                          OwSuperUnicodeScpBancodeDropped() ==
                              bancodes_before + 1u, &passed);
        failures += check(OwSuperUnicodeRenderSutf(
                              (const uint8_t *)"d", 1u), &passed);
        failures += check(OwSuperUnicodeScpDirectiveCount() ==
                              directives_before + 4u, &passed);

        plane = OwSuperUnicodeTextPlane();
        failures += check(plane->cells[0].cp == (uint32_t)'B' &&
                          (plane->cells[0].attrs & SCTS_ATTR_FG_MASK) == 15u &&
                          plane->cells[1].cp == (uint32_t)'c' &&
                          (plane->cells[1].attrs & SCTS_ATTR_FG_MASK) ==
                              7u && /* console default fg */
                          plane->cells[2].cp == (uint32_t)'d', &passed);

        for (i = 0u; i < sizeof(styled_fb) / sizeof(styled_fb[0]); i++) {
            styled_fb[i] = 0xDEADBEEFu;
        }
        glyph_b = OwSuperUnicodeFontGlyph((uint32_t)'B');
        failures += check(glyph_b != NULL &&
                          OwSuperUnicodeRenderPlaneStyled(styled_fb, 640u,
                                                          16u, 640u) &&
                          framebuffer_matches_glyph(styled_fb, 640u, 0u, 0u,
                                                    glyph_b, 0xFFFFFFFFu,
                                                    0xFF000000u), &passed);
        (void)styled_ok;
        printf("[SCP] directives=%llu bancodes_dropped=%llu cells=B(fg=%u) "
               "c(fg=%u) d\n",
               (unsigned long long)OwSuperUnicodeScpDirectiveCount(),
               (unsigned long long)OwSuperUnicodeScpBancodeDropped(),
               (unsigned)(plane->cells[0].attrs & SCTS_ATTR_FG_MASK),
               (unsigned)(plane->cells[1].attrs & SCTS_ATTR_FG_MASK));

        /* COLOR_RGB payload (255,0,0) quantizes to palette red (idx 4)
         * and styles the following cell; payload codepoints never
         * reach the plane as text. */
        {
            static const uint32_t payload[4] = {SUCS_FMT_COLOR_RGB, 255u,
                                                0u, 0u};
            unsigned pi;
            bool color_ok = true;

            for (pi = 0u; pi < 4u; pi++) {
                directive_len = sutf8_encode_char(
                    (sucs_char_t)payload[pi], directive, sizeof(directive));
                if (!OwSuperUnicodeRenderSutf(directive, directive_len)) {
                    color_ok = false;
                }
            }
            failures += check(color_ok &&
                              OwSuperUnicodeRenderSutf(
                                  (const uint8_t *)"e", 1u), &passed);
            plane = OwSuperUnicodeTextPlane();
            failures += check(plane->cells[3].cp == (uint32_t)'e' &&
                              (plane->cells[3].attrs & SCTS_ATTR_FG_MASK) ==
                                  4u, &passed);
        }
    }

    /* --- SCP glyphs render directly to framebuffer (font path) ---------- */
    {
        static uint32_t scp_fb[2775u * 16u];
        size_t k;
        bool any_ink = false;
        for (k = 0u; k < 2775u * 16u; k++) scp_fb[k] = 0x00000000u;
        failures += check(OwSuperUnicodeRenderGlyphToFb(
                              SUCS_BANCODE_RANGE_MIN,
                              scp_fb, 64u, 16u, 64u, 0u, 0u,
                              0xFFFFFFFFu, 0x00000000u), &passed);
        for (k = 0u; k < 2775u * 16u; k++) {
            if (scp_fb[k] == 0xFFFFFFFFu) { any_ink = true; break; }
        }
        failures += check(any_ink, &passed);
        /* A defined SDF directive also renders as a VGA control picture. */
        for (k = 0u; k < 2775u * 16u; k++) scp_fb[k] = 0x00000000u;
        any_ink = false;
        failures += check(OwSuperUnicodeRenderGlyphToFb(
                              SUAS_SDF_DIR_BLOCK + 1u /* SCP_DIR_LTR */,
                              scp_fb, 64u, 16u, 64u, 0u, 0u,
                              0xFFFFFFFFu, 0x00000000u), &passed);
        for (k = 0u; k < 2775u * 16u; k++) {
            if (scp_fb[k] == 0xFFFFFFFFu) { any_ink = true; break; }
        }
        failures += check(any_ink, &passed);
        /* No glyph => false. */
        failures += check(!OwSuperUnicodeRenderGlyphToFb(
                              0x0011FFFFu, scp_fb, 64u, 16u, 64u, 0u, 0u,
                              0xFFFFFFFFu, 0x00000000u), &passed);
    }

    /* --- STRATA/SUVMP stratum: baseline, allocate, relocate ------------- */
    {
        uint32_t effective = 0u;
        char name_buf[64];
        size_t name_len = 0u;

        failures += check(OwSuperUnicodeStrataReady() &&
                          OwSuperUnicodeStrataHeadRev() != 0u, &passed);
        /* The generated UCD baseline name database is compiled in:
         * compat-zone names resolve at HEAD through STRATA/SUVMP. */
        failures += check(OwSuperUnicodeCharNameAtHead(
                              (uint32_t)'A', name_buf, sizeof(name_buf),
                              &name_len) &&
                          strcmp(name_buf, "LATIN CAPITAL LETTER A") == 0,
                          &passed);
        failures += check(OwSuperUnicodeResolveCp((uint32_t)'A',
                                                  &effective) &&
                          effective == (uint32_t)'A', &passed);
        failures += check(OwSuperUnicodeResolveCp(0x00110000u, &effective) &&
                          effective == 0x00110000u, &passed);
        failures += check(OwSuperUnicodeStrataAllocate(
                              0x120001u, "OPENWINDOWS TEST GLYPH"), &passed);
        failures += check(OwSuperUnicodeCharNameAtHead(
                              0x120001u, name_buf, sizeof(name_buf),
                              &name_len) &&
                          strcmp(name_buf, "OPENWINDOWS TEST GLYPH") == 0,
                          &passed);
        failures += check(OwSuperUnicodeStrataRelocate(0x120001u, 0x120002u),
                          &passed);
        failures += check(OwSuperUnicodeResolveCp(0x120001u, &effective) &&
                          effective == 0x120002u, &passed);
        failures += check(OwSuperUnicodeResolveCp(0x120002u, &effective) &&
                          effective == 0x120002u, &passed);
        /* Persistence: façade commits auto-snapshot to the volume;
         * explicit persist + load round-trips the committed stratum. */
        {
            static uint8_t snapshot[8192];
            uint32_t got;

            failures += check(OwSuperUnicodeStrataPersist(), &passed);
            got = OwVfsReadFile("strata.bin", snapshot, sizeof(snapshot));
            failures += check(got >= 8u &&
                              memcmp(snapshot, "STRATA1", 7u) == 0, &passed);
            failures += check(OwSuperUnicodeStrataLoad() &&
                              OwSuperUnicodeResolveCp(0x120001u,
                                                      &effective) &&
                              effective == 0x120002u, &passed);
        }
        printf("[STRATA] head=0x%llX state(0x120001)=%s relocated->0x120002\n",
               (unsigned long long)OwSuperUnicodeStrataHeadRev(),
               OwSuperUnicodeStrataStateName(SUCS_SUVMP_STATE_RELOCATED_FROM));
    }

    /* --- SUCD character database: mounted+verified embedded image ------- */
    {
        sucd_record_t rec;

        failures += check(OwSuperUnicodeSucdReady() &&
                          suas_sucd_is_loaded(), &passed);
        failures += check(suas_sucd_get_record((uint32_t)'A', &rec) &&
                          rec.general_category == SUCD_GC_LU &&
                          (rec.property_mask & SUCD_PROP_PRINTABLE) != 0u &&
                          (rec.property_mask & SUCD_PROP_ALPHABETIC) != 0u,
                          &passed);
        failures += check(suas_sucd_plane_of(0x120000u) == SUCD_PLANE_NATIVE &&
                          suas_sucd_plane_of(0x160000u) == SUCD_PLANE_RNUR &&
                          suas_sucd_plane_of(0x110000u) == SUCD_PLANE_SCP,
                          &passed);
        failures += check(suas_sucd_get_record(0x7FFFFFFFu, &rec) &&
                          (rec.property_mask & SUCD_PROP_SENTINEL_VALUE) != 0u &&
                          suas_sucd_get_record(0x11A000u, &rec) &&
                          (rec.property_mask & SUCD_PROP_DIAGNOSTIC_BAN) != 0u,
                          &passed);
        /* SUCD script_id is the SSP script of the coordinate (SUAS-005). */
        failures += check(suas_sucd_get_record((uint32_t)'A', &rec) &&
                          rec.script_id ==
                              (uint8_t)suas_ssp_get_script((uint32_t)'A') &&
                          suas_sucd_get_record(0x05D0u, &rec) &&
                          rec.script_id == (uint8_t)SUAS_SCRIPT_HEBREW &&
                          suas_sucd_get_record(0x4E2Du, &rec) &&
                          rec.script_id == (uint8_t)SUAS_SCRIPT_HAN &&
                          suas_sucd_get_record(0x0300u, &rec) &&
                          rec.script_id == (uint8_t)SUAS_SCRIPT_COMMON &&
                          suas_sucd_get_record(0x0378u, &rec) &&
                          rec.script_id == (uint8_t)SUAS_SCRIPT_UNKNOWN,
                          &passed);
        printf("[SUCD] mounted records=%u\n",
               suas_sucd_header() ? suas_sucd_header()->total_records : 0u);
    }

    /* --- Userspace SUSICL surface (OW_SYS_SU_TEXT_INFO via OwApi) ------- */
    {
        uint8_t raw[128];
        uint32_t needed = 0u;
        OW_SU_TEXT_INFO *hdr = (OW_SU_TEXT_INFO *)raw;

        failures += check(OwApiSuTextInfo((uint32_t)'A', raw, sizeof(raw),
                                          &needed) == OW_SUCCESS &&
                          needed == 39u && hdr->EffectiveCp == (uint32_t)'A' &&
                          hdr->Width == 1u && hdr->NameLength == 23u &&
                          strcmp((const char *)raw + 16,
                                 "LATIN CAPITAL LETTER A") == 0, &passed);
        failures += check(OwApiSuTextInfo(0x120001u, raw, sizeof(raw),
                                          &needed) == OW_SUCCESS &&
                          hdr->EffectiveCp == 0x120002u &&
                          hdr->State ==
                              (uint32_t)SUCS_SUVMP_STATE_RELOCATED_FROM,
                          &passed);
        failures += check(OwApiSuTextInfo(0x7FFFFFFFu, raw, sizeof(raw),
                                          &needed) == OW_ERR_INVALID_PARAM,
                          &passed);
        failures += check(OwApiSuTextInfo((uint32_t)'A', raw, 4u, &needed) ==
                              OW_ERR_INVALID_PARAM, &passed);
    }

    /* --- Userspace OKTP + locale services (SUTR-014/SUTS-015) ------------- */
    {
        uint8_t raw[128];
        OW_SU_OKTP_INFO *oinfo = (OW_SU_OKTP_INFO *)raw;
        char tag[32];
        uint32_t needed = 0u;
        char saved_locale[32];

        failures += check(OwApiSuOkTp(raw, sizeof(raw), &needed) ==
                              OW_SUCCESS &&
                          oinfo->MatrixCount > 0u &&
                          needed == (uint32_t)sizeof(OW_SU_OKTP_INFO) +
                                        oinfo->VersionLength &&
                          (oinfo->LevelMetMask & 1u) != 0u /* KT0 met */,
                          &passed);
        printf("[OKTP] matrix=%u gaps=%u gates=%u mask=0x%X verlen=%u\n",
               oinfo->MatrixCount, oinfo->GapCount, oinfo->GateCount,
               oinfo->LevelMetMask, oinfo->VersionLength);
        /* Locale get/set round-trip through the syscall surface. */
        failures += check(OwApiSuLocaleGet(tag, sizeof(tag), &needed) ==
                              OW_SUCCESS &&
                          needed == (uint32_t)strlen(tag) + 1u, &passed);
        {
            size_t li;
            for (li = 0u; li < sizeof(saved_locale) - 1u && tag[li] != '\0';
                 li++) {
                saved_locale[li] = tag[li];
            }
            saved_locale[li] = '\0';
        }
        failures += check(OwApiSuLocaleSet("en") == OW_SUCCESS &&
                          OwApiSuLocaleGet(tag, sizeof(tag), (uint32_t *)0) ==
                              OW_SUCCESS &&
                          strcmp(tag, "en") == 0 &&
                          OwApiSuLocaleSet("bogus-locale-xyz") !=
                              OW_SUCCESS &&
                          OwApiSuLocaleSet(saved_locale) == OW_SUCCESS &&
                          OwApiSuLocaleGet(tag, sizeof(tag), (uint32_t *)0) ==
                              OW_SUCCESS &&
                          strcmp(tag, saved_locale) == 0, &passed);
    }

    /* --- SKTC conformance gate + locale service + property queries ------ */
    {
        static char num_buf[32];

        failures += check(OwSuperUnicodeConformanceGate(), &passed);
        failures += check(OwSuperUnicodeSetLocale("en") &&
                          strcmp(OwSuperUnicodeGetLocale(), "en") == 0 &&
                          OwSuperUnicodeFormatI64(num_buf, sizeof(num_buf),
                                                  1234567) &&
                          strcmp(num_buf, "1234567") == 0, &passed);
        failures += check(!OwSuperUnicodeSetLocale("bogus-locale-xyz") &&
                          OwSuperUnicodeSetLocale("root"), &passed);
        failures += check(OwSuperUnicodeCpGc((uint32_t)'A') == 1u &&
                          OwSuperUnicodeCpScript((uint32_t)'A') !=
                              OwSuperUnicodeCpScript(0x4E2Du), &passed);
    }

    /* --- SUSCIL date/currency/transliteration + SUSCH/SULDF/SSRE ------ */
    {
        ow_su_datetime_t dt;
        uint8_t bytes[160];
        size_t produced = 0u;
        ow_su_link_span_t spans[4];

        dt.year = 2026;
        dt.month = 12u;
        dt.day = 16u;
        dt.hour = 12u;
        dt.minute = 30u;
        dt.second = 5u;
        dt.nanosecond = 0u;
        dt.tz_offset_minutes = 0;
        failures += check(OwSuperUnicodeFormatDateTime(
                              &dt, OW_SU_DATETIME_DATE, OW_SU_STYLE_SHORT,
                              bytes, sizeof(bytes), &produced) &&
                          produced > 0u, &passed);
        printf("[DATE] short=%.*s\n", (int)produced, bytes);
        failures += check(OwSuperUnicodeFormatDateTime(
                              &dt, OW_SU_DATETIME_TIME, OW_SU_STYLE_SHORT,
                              bytes, sizeof(bytes), &produced) &&
                          produced > 0u, &passed);
        failures += check(OwSuperUnicodeFormatCurrency(
                              "1234.5", "USD", bytes, sizeof(bytes),
                              &produced) && produced > 0u &&
                          memchr(bytes, '$', produced) != NULL, &passed);
        failures += check(OwSuperUnicodeTransliterateFold(
                              (const uint8_t *)"caf\xC3\xA9", 5u, false,
                              bytes, sizeof(bytes), &produced) &&
                          produced == 4u && memcmp(bytes, "cafe", 4u) == 0,
                          &passed);
        /* ß folds to ss (two codepoints from one rule). */
        failures += check(OwSuperUnicodeTransliterateFold(
                              (const uint8_t *)"a\xC3\x9F" "b", 4u, false,
                              bytes, sizeof(bytes), &produced) &&
                          produced == 4u && memcmp(bytes, "assb", 4u) == 0,
                          &passed);
        failures += check(OwSuperUnicodeScanLinks(
                              (const uint8_t *)"See https://example.com/a on",
                              28u, spans, 4u) == 1u &&
                          spans[0].start_cp == 4u && spans[0].end_cp == 25u,
                          &passed);
        printf("[SULDF] link span kind=%u [%u,%u)\n", spans[0].kind,
               spans[0].start_cp, spans[0].end_cp);
    }

    /* --- Identifier policy (SIS + SCSS) ---------------------------------- */
    {
        static const uint8_t spoof[] = {0x61, 0xD0, 0xB0};
        static const uint8_t hidden[] = {0x61, 0xE2, 0x80, 0x8B, 0x62};

        failures += check(OwSuperUnicodeValidIdentifier(
                              (const uint8_t *)"abc123", 6u) &&
                          OwSuperUnicodeValidIdentifier(
                              (const uint8_t *)"caf\xC3\xA9", 5u) &&
                          !OwSuperUnicodeValidIdentifier(
                              (const uint8_t *)"1abc", 4u) &&
                          !OwSuperUnicodeValidIdentifier(spoof,
                                                         sizeof(spoof)) &&
                          !OwSuperUnicodeValidIdentifier(hidden,
                                                         sizeof(hidden)),
                          &passed);
        failures += check(OwSuperUnicodeScssNameSafe(
                              (const uint8_t *)"file-name_2.txt", 15u) &&
                          !OwSuperUnicodeScssNameSafe(spoof,
                                                      sizeof(spoof)),
                          &passed);
    }

    /* --- Property queries (SIP/SUKEMET/SUEAS/SUEPS/SUMS/SIVD) ------------ */
    {
        uint16_t radical = 0u;
        uint8_t strokes = 0u;
        uint8_t gardiner = 0u;
        uint8_t core = 0u;
        uint32_t hflags = 0u;
        uint32_t pflags = 0u;
        uint32_t glyph = 0u;

        failures += check(OwSuperUnicodeCpIdeographicProps(0x4E00u, &radical,
                                                           &strokes,
                                                           (uint32_t *)0) &&
                          radical != 0u, &passed);
        failures += check(OwSuperUnicodeCpHieroglyphInfo(0x13000u, &gardiner,
                                                         &core, &hflags) &&
                          (hflags & OW_SU_HIERO_REGISTERED) != 0u &&
                          !OwSuperUnicodeCpHieroglyphInfo(
                              (uint32_t)'A', (uint8_t *)0, (uint8_t *)0,
                              (uint32_t *)0), &passed);
        failures += check(OwSuperUnicodeCpColumnUnits(0x4E2Du) == 2u &&
                          OwSuperUnicodeCpColumnUnits((uint32_t)'a') == 1u,
                          &passed);
        failures += check(OwSuperUnicodeCpPresentation(0x1F600u, &pflags) &&
                              (pflags & OW_SU_PRES_EMOJI) != 0u &&
                          OwSuperUnicodeCpPresentation((uint32_t)'a',
                                                       &pflags) &&
                              (pflags & OW_SU_PRES_EMOJI) == 0u, &passed);
        failures += check(OwSuperUnicodeMongolianForm(0u, 0x1820u, 0u) ==
                              (uint8_t)0u /* isolated */ &&
                          OwSuperUnicodeMongolianForm(0x1820u, 0x1820u,
                                                      0x1820u) ==
                              (uint8_t)2u /* medial */, &passed);
        failures += check(OwSuperUnicodeVariationGlyph(0x4E00u, 0xE0102u,
                                                       &glyph) &&
                          !OwSuperUnicodeVariationGlyph(0x4E01u, 0xE0100u,
                                                        &glyph), &passed);
        printf("[PROPS] glyph U+4E00+VS=%u radical=%u strokes=%u\n", glyph,
               radical, strokes);
    }

    /* --- Sentence segmentation + shared paragraph resolution ------------- */
    {
        static const uint8_t text[] = "One. Two three!";
        static const uint32_t rtl_cps[3] = {0x5D0u, 0x5D1u, 0x5D2u};
        static const uint32_t mix_cps[4] = {(uint32_t)'a', 0x5D0u, 0x5D1u,
                                            (uint32_t)'b'};
        static const uint8_t mix_dirs[4] = {1u, 2u, 2u, 1u};
        static const uint8_t mix_depths[4] = {1u, 2u, 2u, 1u};
        int vis[8];

        failures += check(OwSuperUnicodeNextSentenceLength(text, 15u) > 0u &&
                          OwSuperUnicodePrevSentenceLength(text, 15u) > 0u,
                          &passed);
        failures += check(OwSuperUnicodeResolveParagraphVisual(
                              rtl_cps, (const uint8_t *)0, (const uint8_t *)0,
                              3u, vis, (uint8_t *)0, (uint8_t *)0) &&
                          vis[0] == 2 && vis[1] == 1 && vis[2] == 0,
                          &passed);
        failures += check(OwSuperUnicodeResolveParagraphVisual(
                              mix_cps, mix_dirs, mix_depths, 4u, vis,
                              (uint8_t *)0, (uint8_t *)0) && vis[0] == 0 &&
                          vis[1] == 2 && vis[2] == 1 && vis[3] == 3, &passed);
    }

    /* --- STRATA merge (SUAS-023) ------------------------------------------ */
    {
        uint32_t conflicts = 0u;
        uint32_t head_cp = 0u;

        failures += check(OwSuperUnicodeStrataBranchCreate("mergetest") &&
                          OwSuperUnicodeStrataCheckoutBranch("mergetest") &&
                          OwSuperUnicodeStrataAllocate(0x1200AAu,
                                                       "MERGE-TEST-GLYPH") &&
                          OwSuperUnicodeStrataCheckoutBranch("main") &&
                          OwSuperUnicodeStrataMerge("mergetest",
                                                    &conflicts), &passed);
        /* The branch allocation is now visible at main HEAD. */
        failures += check(OwSuperUnicodeResolveCp(0x1200AAu, &head_cp) &&
                          head_cp == 0x1200AAu, &passed);
        printf("[STRATA] merge conflicts=%u\n", conflicts);
    }

    /* --- Named sequences (SNCS), regex (SUSCIL/SRE), set membership ----- */
    {
        suas_named_sequence_t seq0;
        uint8_t seq_bytes[64];
        size_t seq_len = 0u;
        bool flag = false;
        bool all_inside = false;
        const susn_set_descriptor_t *cat0;

        failures += check(suas_sncs_sequence_at(0u, &seq0) &&
                          OwSuperUnicodeResolveNamedSequence(
                              seq0.name, seq_bytes, sizeof(seq_bytes),
                              &seq_len) && seq_len > 0u, &passed);
        failures += check(OwSuperUnicodeRegexTest(
                              (const uint8_t *)"a+b", 3u,
                              (const uint8_t *)"xaabx", 5u, &flag) && flag &&
                          OwSuperUnicodeRegexTest(
                              (const uint8_t *)"a+b", 3u,
                              (const uint8_t *)"ac", 2u, &flag) && !flag,
                          &passed);
        cat0 = suts_susn_catalog_at(0u);
        failures += check(cat0 != (const susn_set_descriptor_t *)0 &&
                          OwSuperUnicodeSetContainsText(
                              cat0->set_id, (const uint8_t *)"A", 1u,
                              &all_inside) &&
                          all_inside ==
                              suts_susn_contains(cat0, (uint32_t)'A'),
                          &passed);
        failures += check(OwSuperUnicodeValidDomainLabel(
                              (const uint8_t *)"example", 7u) &&
                          !OwSuperUnicodeValidDomainLabel(
                              (const uint8_t *)"-bad-", 5u), &passed);
    }

    /* --- Bell sink + SDF direction stack ---------------------------------- */
    {
        uint64_t bells_before = OwSuperUnicodeBellCount();
        uint8_t directive[8];
        size_t directive_len;

        failures += check(OwSuperUnicodeRenderSutf((const uint8_t *)"\a",
                                                   1u) &&
                          OwSuperUnicodeBellCount() == bells_before + 1u,
                          &passed);
        failures += check(OwSuperUnicodeBidiDepth() == 1, &passed);
        directive_len = sutf8_encode_char(
            (sucs_char_t)(SUAS_SDF_DIR_BLOCK + 0x04u), directive,
            sizeof(directive)); /* SCP_DIR_ISOLATE_PUSH */
        failures += check(OwSuperUnicodeRenderSutf(directive, directive_len) &&
                          OwSuperUnicodeBidiDepth() == 2, &passed);
        directive_len = sutf8_encode_char(
            (sucs_char_t)(SUAS_SDF_DIR_BLOCK + 0x02u), directive,
            sizeof(directive)); /* SCP_DIR_RTL */
        failures += check(OwSuperUnicodeRenderSutf(directive, directive_len) &&
                          OwSuperUnicodeBidiDir() == (uint32_t)SUAS_DIR_RTL,
                          &passed);
        directive_len = sutf8_encode_char(
            (sucs_char_t)(SUAS_SDF_DIR_BLOCK + 0x08u), directive,
            sizeof(directive)); /* SCP_DIR_ISOLATE_POP */
        failures += check(OwSuperUnicodeRenderSutf(directive, directive_len) &&
                          OwSuperUnicodeBidiDepth() == 1, &passed);
    }

    /* --- Vertical rendering (SUVTL orientations) -------------------------- */
    {
        static uint32_t vertical_fb[640u * 480u];
        const uint8_t *glyph_a;
        unsigned fg_pixels = 0u;
        unsigned i;

        failures += check(OwSuperUnicodeRenderSutf(
                              clear_screen, sizeof(clear_screen) - 1u) &&
                          OwSuperUnicodeRenderSutf((const uint8_t *)"A",
                                                   1u), &passed);
        for (i = 0u; i < sizeof(vertical_fb) / sizeof(vertical_fb[0]); i++) {
            vertical_fb[i] = 0xFF000000u;
        }
        glyph_a = OwSuperUnicodeFontGlyph((uint32_t)'A');
        failures += check(glyph_a != NULL &&
                          OwSuperUnicodeRenderPlaneVertical(
                              vertical_fb, 640u, 480u, 640u, 0xFF00FF00u,
                              0xFF000000u), &passed);
        for (i = 0u; i < sizeof(vertical_fb) / sizeof(vertical_fb[0]); i++) {
            if (vertical_fb[i] == 0xFF00FF00u) {
                fg_pixels++;
            }
        }
        failures += check(fg_pixels == glyph_bit_count(glyph_a), &passed);
        printf("[SUVTL] vertical 'A' fg_pixels=%u (glyph bits=%u)\n",
               fg_pixels, glyph_bit_count(glyph_a));
    }

    /* --- Bidi visual reordering in the renderer (SDF) --------------------- */
    {
        static uint32_t bidi_fb[2775u * 16u];
        uint8_t stream[32];
        size_t stream_len = 0u;
        const uint8_t *glyph_alef;
        const uint8_t *glyph_bet;
        const uint8_t *glyph_gimel;
        unsigned i;
        bool pure_ok = true;
        bool mixed_ok = true;

        /* Logical order alef-bet-gimel displays gimel-bet-alef. */
        for (i = 0u; i < 3u; i++) {
            static const uint32_t hebrew3[3] = {0x5D0u, 0x5D1u, 0x5D2u};
            stream_len += sutf8_encode_char((sucs_char_t)hebrew3[i],
                                            stream + stream_len,
                                            sizeof(stream) - stream_len);
        }
        failures += check(OwSuperUnicodeRenderSutf(
                              clear_screen, sizeof(clear_screen) - 1u),
                          &passed);
        /* Reset plane style left at palette idx 4 by the COLOR_RGB test. */
        stream_len = sutf8_encode_char((sucs_char_t)SUCS_FMT_RESET, stream,
                                       sizeof(stream));
        failures += check(OwSuperUnicodeRenderSutf(stream, stream_len),
                          &passed);
        stream_len = 0u;
        for (i = 0u; i < 3u; i++) {
            static const uint32_t hebrew3[3] = {0x5D0u, 0x5D1u, 0x5D2u};
            stream_len += sutf8_encode_char((sucs_char_t)hebrew3[i],
                                            stream + stream_len,
                                            sizeof(stream) - stream_len);
        }
        failures += check(OwSuperUnicodeRenderSutf(stream, stream_len),
                          &passed);
        glyph_alef = OwSuperUnicodeFontGlyph(0x5D0u);
        glyph_bet = OwSuperUnicodeFontGlyph(0x5D1u);
        glyph_gimel = OwSuperUnicodeFontGlyph(0x5D2u);
        for (i = 0u; i < sizeof(bidi_fb) / sizeof(bidi_fb[0]); i++) {
            bidi_fb[i] = 0xFF000000u;
        }
        failures += check(glyph_alef != NULL && glyph_bet != NULL &&
                          glyph_gimel != NULL &&
                          OwSuperUnicodeRenderPlaneStyled(bidi_fb, 640u, 16u,
                                                          640u) &&
                          framebuffer_matches_glyph(bidi_fb, 640u, 0u, 0u,
                                                    glyph_gimel, 0xFFAAAAAAu,
                                                    0xFF000000u) &&
                          framebuffer_matches_glyph(bidi_fb, 640u, 8u, 0u,
                                                    glyph_bet, 0xFFAAAAAAu,
                                                    0xFF000000u) &&
                          framebuffer_matches_glyph(bidi_fb, 640u, 16u, 0u,
                                                    glyph_alef, 0xFFAAAAAAu,
                                                    0xFF000000u), &passed);
        (void)pure_ok;

        /* Mixed paragraph: a + alef-bet + b displays a, bet, alef, b. */
        stream_len = 0u;
        stream_len += sutf8_encode_char((sucs_char_t)'a', stream,
                                        sizeof(stream));
        stream_len += sutf8_encode_char((sucs_char_t)0x5D0u,
                                        stream + stream_len,
                                        sizeof(stream) - stream_len);
        stream_len += sutf8_encode_char((sucs_char_t)0x5D1u,
                                        stream + stream_len,
                                        sizeof(stream) - stream_len);
        stream_len += sutf8_encode_char((sucs_char_t)'b',
                                        stream + stream_len,
                                        sizeof(stream) - stream_len);
        failures += check(OwSuperUnicodeRenderSutf(
                              clear_screen, sizeof(clear_screen) - 1u) &&
                          OwSuperUnicodeRenderSutf(stream, stream_len),
                          &passed);
        for (i = 0u; i < sizeof(bidi_fb) / sizeof(bidi_fb[0]); i++) {
            bidi_fb[i] = 0xFF000000u;
        }
        failures += check(
            OwSuperUnicodeRenderPlaneStyled(bidi_fb, 640u, 16u, 640u) &&
            framebuffer_matches_glyph(bidi_fb, 640u, 0u, 0u,
                                      OwSuperUnicodeFontGlyph((uint32_t)'a'),
                                      0xFFAAAAAAu, 0xFF000000u) &&
            framebuffer_matches_glyph(bidi_fb, 640u, 8u, 0u, glyph_bet,
                                      0xFFAAAAAAu, 0xFF000000u) &&
            framebuffer_matches_glyph(bidi_fb, 640u, 16u, 0u, glyph_alef,
                                      0xFFAAAAAAu, 0xFF000000u) &&
            framebuffer_matches_glyph(bidi_fb, 640u, 24u, 0u,
                                      OwSuperUnicodeFontGlyph((uint32_t)'b'),
                                      0xFFAAAAAAu, 0xFF000000u), &passed);
        (void)mixed_ok;
        printf("[SDF] bidi visual order verified (pure RTL + mixed)\n");
    }

    /* --- STRATA branches ---------------------------------------------------- */
    {
        uint64_t head_before = OwSuperUnicodeStrataHeadRev();
        uint64_t branch_head = 0u;

        failures += check(OwSuperUnicodeStrataBranchCreate("testlane") &&
                          OwSuperUnicodeStrataBranchHead("testlane",
                                                         &branch_head) &&
                          branch_head == head_before, &passed);
        failures += check(OwSuperUnicodeStrataCheckoutBranch("testlane") &&
                          OwSuperUnicodeStrataHeadRev() == branch_head &&
                          OwSuperUnicodeStrataCheckoutBranch("main"),
                          &passed);
    }

    /* --- Userspace buffer ops (OW_SYS_SU_TEXT_BUFFER via OwApi) ----------- */
    {
        OW_SU_TEXT_BUFFER_CALL call;
        uint8_t out[128];
        static const uint8_t decomp[3] = {0x65, 0xCC, 0x81};
        suas_named_sequence_t seq0;
        char set_id_text[16];
        const susn_set_descriptor_t *cat0 = suts_susn_catalog_at(0u);

        memset(&call, 0, sizeof(call));
        call.Op = OW_SU_TEXT_OP_NORMALIZE;
        call.InA = (uint64_t)(uintptr_t)decomp;
        call.InALen = 3u;
        call.Out = (uint64_t)(uintptr_t)out;
        call.OutCap = sizeof(out);
        failures += check(OwApiSuTextBuffer(&call) == OW_SUCCESS &&
                          call.OutLen == 2u && out[0] == 0xC3u &&
                          out[1] == 0xA9u, &passed);

        memset(&call, 0, sizeof(call));
        call.Op = OW_SU_TEXT_OP_COLLATE;
        call.InA = (uint64_t)(uintptr_t)"apple";
        call.InALen = 5u;
        call.InB = (uint64_t)(uintptr_t)"Banana";
        call.InBLen = 6u;
        failures += check(OwApiSuTextBuffer(&call) == OW_SUCCESS &&
                          call.Result == -1, &passed);

        failures += check(suas_sncs_sequence_at(0u, &seq0), &passed);
        memset(&call, 0, sizeof(call));
        call.Op = OW_SU_TEXT_OP_NAMEDSEQ;
        call.InA = (uint64_t)(uintptr_t)seq0.name;
        call.InALen = (uint32_t)strlen(seq0.name);
        call.Out = (uint64_t)(uintptr_t)out;
        call.OutCap = sizeof(out);
        failures += check(OwApiSuTextBuffer(&call) == OW_SUCCESS &&
                          call.OutLen > 0u, &passed);

        memset(&call, 0, sizeof(call));
        call.Op = OW_SU_TEXT_OP_REGEX;
        call.InA = (uint64_t)(uintptr_t)"a+b";
        call.InALen = 3u;
        call.InB = (uint64_t)(uintptr_t)"xaabx";
        call.InBLen = 5u;
        failures += check(OwApiSuTextBuffer(&call) == OW_SUCCESS &&
                          call.Result == 1, &passed);

        snprintf(set_id_text, sizeof(set_id_text), "%u",
                 cat0 ? cat0->set_id : 0u);
        memset(&call, 0, sizeof(call));
        call.Op = OW_SU_TEXT_OP_SETMATCH;
        call.InA = (uint64_t)(uintptr_t)set_id_text;
        call.InALen = (uint32_t)strlen(set_id_text);
        call.InB = (uint64_t)(uintptr_t)"A";
        call.InBLen = 1u;
        failures += check(cat0 != (const susn_set_descriptor_t *)0 &&
                          OwApiSuTextBuffer(&call) == OW_SUCCESS &&
                          call.Result ==
                              (suts_susn_contains(cat0, (uint32_t)'A') ? 1 : 0),
                          &passed);

        memset(&call, 0, sizeof(call));
        call.Op = OW_SU_TEXT_OP_DOMAINLABEL;
        call.InA = (uint64_t)(uintptr_t)"example";
        call.InALen = 7u;
        failures += check(OwApiSuTextBuffer(&call) == OW_SUCCESS &&
                          call.Result == 1, &passed);
    }

    /* --- SUSICL collation (directory listing order) --------------------- */
    {
        failures += check(OwSuperUnicodeCollateCompare(
                              (const uint8_t *)"apple", 5u,
                              (const uint8_t *)"Banana", 6u) < 0, &passed);
        failures += check(OwSuperUnicodeCollateCompare(
                              (const uint8_t *)"Banana", 6u,
                              (const uint8_t *)"apple", 5u) > 0, &passed);
        failures += check(OwSuperUnicodeCollateCompare(
                              (const uint8_t *)"abc", 3u,
                              (const uint8_t *)"abc", 3u) == 0, &passed);
        failures += check(OwSuperUnicodeCollateCompare(
                              (const uint8_t *)"abd", 3u,
                              (const uint8_t *)"abc", 3u) > 0, &passed);
    }

    /* --- SUF font service: validation + fallback chain ------------------ */
    {
        size_t fonts_before = OwSuperUnicodeFontCount();

        failures += check(fonts_before >= 1u &&
                          !OwSuperUnicodeFontRegister(
                              (const uint8_t *)"garbage", 7u), &passed);
        failures += check(OwSuperUnicodeFontRegister(ow_terminal_font_data,
                                                     ow_terminal_font_size) &&
                          OwSuperUnicodeFontCount() == fonts_before + 1u &&
                          OwSuperUnicodeFontGlyph((uint32_t)'A') != NULL,
                          &passed);
    }

    suas_sktc_reset(&report);
    failures += check(suas_sktc_record(&report, failures == 0), &passed);
    failures += check(suas_sktc_complete(&report), &passed);

    *out_passed = passed;
    return failures;
}
