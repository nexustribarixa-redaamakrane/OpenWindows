#include "../inc/ow_superunicode.h"
#include "../inc/ow_hal.h"
#include "../inc/ow_vfs.h"
#include "../../superunicode/sutf/include/sutf8.h"
#include "../../superunicode/superunicode/include/superunicode/sucs_types.h"
#include "../../superunicode/suf/include/suf/suf_parser.h"
#include "../../superunicode/include/suas/suas_sgw.h"
#include "../../superunicode/include/suas/suas_stim.h"
#include "../../superunicode/include/stdic/stdic_types.h"
#include "../../superunicode/include/stdic/stdic_number.h"
#include "../../superunicode/include/stdic/stdic_normalization.h"
#include "../../superunicode/include/stdic/stdic_break.h"
#include "../../superunicode/include/stdic/stdic_collation.h"
#include "../../superunicode/include/stdic/stdic_encoding.h"
#include "../../superunicode/include/stdic/stdic_locale.h"
#include "../../superunicode/include/stdic/stdic_regex.h"
#include "../../superunicode/include/stdic/stdic_datetime.h"
#include "../../superunicode/include/stdic/stdic_transliteration.h"
#include "../../superunicode/include/suas/suas_sis.h"
#include "../../superunicode/include/suas/suas_sip.h"
#include "../../superunicode/include/suas/suas_sukemet.h"
#include "../../superunicode/include/suas/suas_suamr.h"
#include "../../superunicode/include/suas/suas_stx.h"
#include "../../superunicode/include/suas/suas_ssre.h"
#include "../../superunicode/include/suts/suts_scss.h"
#include "../../superunicode/include/suts/suts_suldf.h"
#include "../../superunicode/include/suts/suts_sivd.h"
#include "../../superunicode/include/suts/suts_susch.h"
#include "../../superunicode/include/suts/suts_sueps.h"
#include "../../superunicode/include/sutr/sutr_sueas.h"
#include "../../superunicode/include/sutr/sutr_sums.h"
#include "../../superunicode/include/suas/suas_sdf.h"
#include "../../superunicode/include/suas/suas_sktc.h"
#include "../../superunicode/include/suas/suas_sncs.h"
#include "../../superunicode/include/suas/suas_ssp.h"
#include "../../superunicode/include/suas/suas_sisr.h"
#include "../../superunicode/include/suas/suas_suvtl.h"
#include "../../superunicode/include/suts/suts_sidn.h"
#include "../../superunicode/include/suts/suts_strs.h"
#include "../../superunicode/include/suts/suts_susn.h"
#include "../../superunicode/include/strata/strata_persist.h"
#include "../../superunicode/include/suts/suts_sldf_numbers.h"
#include "../../superunicode/include/strata/strata.h"
#include "../../superunicode/include/suas/suas_sucd.h"
#include "ow_terminal_font.h"
#include "sucd_image.h"

/* SuperUnicode is the kernel's encoding standard: SUTF transport, SUAS
 * semantics, SUSICL services, SUF fonts, and STRATA/SUVMP versioning.
 * This TU is the single façade every kernel text path goes through. */

static sutr_sie_queue_t g_input;
static sutr_sim_channel_t g_messages;
static sutr_skc_buffer_t g_console;
static scts_cell_t g_cells[25u * 80u];
static scts_plane_t g_plane;
static scte_term_t g_terminal;
static bool g_initialized;
static bool g_font_ready;

/* SUF font service: caller-owned font images in registration order. */
#define OW_SU_FONT_MAX 4u
#define OW_SU_DEFAULT_FG 7u
#define OW_SU_DEFAULT_BG 0u
typedef struct {
    const uint8_t *data;
    size_t size;
    /* Distinct SSP script ids present in the cmap (bounded set computed
     * at registration): script-based routing prefers a covering font
     * whose repertoire includes the codepoint's script. */
    uint32_t scripts[16];
    uint8_t script_count;
    bool scripts_overflow; /* repertoire has >16 scripts (routing is
                              best-effort then; coverage still decides) */
} ow_su_font_t;
static ow_su_font_t g_fonts[OW_SU_FONT_MAX];
static size_t g_font_count;

/* SCP inline-formatting state for the console plane. */
static bool g_scp_bold;
static bool g_scp_italic;
static uint64_t g_scp_directives;
static uint64_t g_scp_bancodes_dropped;
static uint64_t g_scp_unsupported;
static uint64_t g_bell_count;

/* Kernel default locale (SLDF tag) for SUSCIL formatting/collation. */
static char g_locale[32] = "root";

/* SDF directional framing state for the console (SUAS-001). */
static suas_sdf_state_t g_sdf_state;

/* Compiled regex scratch (SUSCIL regex over SRE; non-reentrant). */
static stdic_regex_t g_regex;

/* Console pre-resolution carry: complete SUTF sequences are held here
 * until the stratum resolve + SCTE feed can run on whole codepoints. */
static uint8_t g_console_carry[6];
static size_t g_console_carry_len;
static uint32_t g_console_color_skip;

/* UART input decoder carry (shell byte stream -> codepoints). */
static uint8_t g_input_carry[6];
static size_t g_input_carry_len;

/* STRATA repository over caller-owned kernel storage.  Capacities are
 * deliberately small: the boot stratum is the 0.1.0 baseline plus the
 * allocations the kernel config layer commits. */
static strata_revision_t g_strata_revisions[16];
static strata_change_t g_strata_changes[64];
static strata_change_t g_strata_staged[16];
static char g_strata_name_pool[1024];
static strata_branch_t g_strata_branches[4];
static strata_tag_t g_strata_tags[8];
static sucs_suvmp_rule_t g_strata_scratch_rules[64];
static strata_rev_id_t g_strata_walk[64];
static strata_repo_t g_strata_repo;
static bool g_strata_ready;
static bool g_sucd_ready;
static uint8_t g_strata_snapshot[8192];

/* Bound linear-framebuffer console sink (physical styled rendering). */
static uint32_t *g_fb;
static uint32_t g_fb_width;
static uint32_t g_fb_height;
static uint32_t g_fb_pitch;
static void ow_su_flush_bound_framebuffer(void);
static void ow_su_font_compute_scripts(ow_su_font_t *font);

/* Per-cell SDF direction recorded in the spare SCTS attribute bits
 * (bits 10-12; fg/bg/wide use 0x03FF).  Attributes travel with cells
 * through scrolls and are reset by clears, so the recording stays
 * aligned with the plane content by construction. */
#define OW_SU_DIR_SHIFT 10u
#define OW_SU_DIR_MASK (7u << OW_SU_DIR_SHIFT)
/* Isolate depth at placement (bits 13-15, clamped 1..7; 0 = unrecorded).
 * The paragraph resolver reconstructs explicit isolate directives from
 * depth changes between consecutive entries. */
#define OW_SU_LVL_SHIFT 13u
#define OW_SU_LVL_MASK (7u << OW_SU_LVL_SHIFT)
#define OW_SU_DIR_LVL_MASK (OW_SU_DIR_MASK | OW_SU_LVL_MASK)

/* Standard 16-color VGA palette (0xAARRGGBB). */
static const uint32_t g_ow_su_palette[16] = {
    0xFF000000u, 0xFF0000AAu, 0xFF00AA00u, 0xFF00AAAAu,
    0xFFAA0000u, 0xFFAA00AAu, 0xFFAA5500u, 0xFFAAAAAAu,
    0xFF555555u, 0xFF5555FFu, 0xFF55FF55u, 0xFF55FFFFu,
    0xFFFF5555u, 0xFFFF55FFu, 0xFFFFFF55u, 0xFFFFFFFFu
};

/* COLOR_RGB payload capture (console policy: the SCTS palette is
 * 4-bit, so a 24-bit payload is quantized to the nearest entry). */
static uint8_t g_color_payload[3];
static uint32_t g_color_payload_count;

/* STIM layout/state for the PS/2 keyboard (SUAS-019). */
static stim_binding_t g_stim_bindings[STIM_MAX_BINDINGS];
static stim_composition_t g_stim_compositions[32];
static stim_layout_t g_stim_layout;
static stim_state_t g_stim_state;
static bool g_stim_ready;

/* Scratch for grapheme-cluster measurement (shell editor only; the
 * kernel is single-CPU and this façade is non-reentrant by contract). */
static sucs_ex_char_t g_cluster_cps[512];
static size_t g_cluster_offsets[513];
static uint16_t g_cluster_byte_offsets[513];

static bool ow_su_font_valid(const uint8_t *data, size_t size) {
    suf_header_t header;
    return data != (const uint8_t *)0 && size != 0u &&
           suf_validate_header(data, size, &header) == SUF_OK &&
           (header.flags & SUF_FLAG_BOOT_BITMAP) != 0u &&
           header.boot_bitmap_width == 8u &&
           header.boot_bitmap_height == 16u &&
           header.boot_bitmap_bpp == 1u;
}

/* Byte length SUTF says a lead byte starts; 0 = not a lead byte. */
static size_t ow_su_sutf_expected(uint8_t lead) {
    if (lead < 0x80u) return 1u;
    if (lead < 0xC0u) return 0u;
    if (lead < 0xE0u) return 2u;
    if (lead < 0xF0u) return 3u;
    if (lead < 0xF8u) return 4u;
    if (lead < 0xFCu) return 5u;
    if (lead < 0xFEu) return 6u;
    return 0u;
}

/* SUTF-8 codec via SUSCIL (stdic_encoding, base regime): the kernel's
 * text transport is SuperUnicode's own format through the system text
 * library, exactly as a hosted OS would call its ICU. */
static size_t ow_su_decode_cp(const uint8_t *bytes, size_t length,
                              uint32_t *cp) {
    sucs_ex_char_t decoded;
    size_t consumed = 0u;

    if (stdic_encoding_decode_cp(bytes, length, 0, &decoded,
                                 &consumed) != STDIC_OK ||
        decoded > (sucs_ex_char_t)SUCS_MAX_CODEPOINT) {
        return 0u;
    }
    *cp = (uint32_t)decoded;
    return consumed;
}

static size_t ow_su_encode_cp(uint32_t cp, uint8_t *out, size_t cap) {
    size_t written = 0u;

    if (stdic_encoding_encode_cp((sucs_ex_char_t)cp, 0, out, cap,
                                 &written) != STDIC_OK) {
        return 0u;
    }
    return written;
}

/* --- STRATA/SUVMP boot stratum ---------------------------------------- */

static bool ow_su_strata_commit_change(sucs_suvmp_action_t action,
                                       uint32_t source_cp,
                                       uint32_t target_cp,
                                       const char *name,
                                       uint16_t name_length,
                                       sucs_suvmp_reason_t reason,
                                       const char *message,
                                       uint16_t message_length) {
    strata_change_t change;
    strata_scratch_t scratch;

    change.action = action;
    change.reason = reason;
    change.source_cp = (sucs_char_t)source_cp;
    change.target_cp = (sucs_char_t)target_cp;
    change.name = name;
    change.name_length = name_length;

    if (strata_stage(&g_strata_repo, &change) != STRATA_OK) {
        return false;
    }
    scratch.rules = g_strata_scratch_rules;
    scratch.rule_capacity = sizeof(g_strata_scratch_rules) /
                            sizeof(g_strata_scratch_rules[0]);
    scratch.walk = g_strata_walk;
    scratch.walk_capacity = sizeof(g_strata_walk) / sizeof(g_strata_walk[0]);
    if (strata_commit_ex(&g_strata_repo, SUCS_VERSION_CURRENT, 0u,
                         message, message_length,
                         "OpenWindows kernel", 18u, &scratch,
                         (strata_rev_id_t *)0) != STRATA_OK) {
        return false;
    }
    /* The stratum is durable state: snapshot it to the volume whenever
     * one is mounted (silent no-op during early boot). */
    (void)OwSuperUnicodeStrataPersist();
    return true;
}

static void ow_su_strata_initialize(void) {
    static const char baseline_msg[] =
        "OpenWindows SuperUnicode 0.1.0 baseline";
    if (strata_repo_init(&g_strata_repo,
                         g_strata_revisions,
                         sizeof(g_strata_revisions) /
                             sizeof(g_strata_revisions[0]),
                         g_strata_changes,
                         sizeof(g_strata_changes) / sizeof(g_strata_changes[0]),
                         g_strata_name_pool, sizeof(g_strata_name_pool),
                         g_strata_staged,
                         sizeof(g_strata_staged) / sizeof(g_strata_staged[0]),
                         g_strata_branches,
                         sizeof(g_strata_branches) /
                             sizeof(g_strata_branches[0]),
                         g_strata_tags,
                         sizeof(g_strata_tags) / sizeof(g_strata_tags[0])) !=
            STRATA_OK) {
        return;
    }
    if (strata_create_baseline(&g_strata_repo, 0u, baseline_msg,
                               (uint16_t)(sizeof(baseline_msg) - 1u),
                               "OpenWindows kernel", 18u,
                               (strata_rev_id_t *)0) != STRATA_OK) {
        return;
    }
    g_strata_ready = true;
}

/* --- STIM PS/2 layout --------------------------------------------------- */

static void ow_su_stim_bind(uint32_t keycode, uint16_t required,
                            uint16_t forbidden, uint32_t cp) {
    (void)suas_stim_layout_bind(&g_stim_layout, keycode, required, forbidden,
                                STIM_BIND_TEXT, &cp, 1u);
}

static void ow_su_stim_initialize(void) {
    uint32_t sc;

    if (suas_stim_layout_init(&g_stim_layout, g_stim_bindings,
                              STIM_MAX_BINDINGS, g_stim_compositions,
                              sizeof(g_stim_compositions) /
                                  sizeof(g_stim_compositions[0])) != STIM_OK) {
        return;
    }
    /* Dead keys first (STIM takes the first match): AltGr+grave and
     * AltGr+apostrophe arm a pending accent that composes with the next
     * vowel or flushes as its spacing form.  These must precede the
     * plain bindings for the same keys below. */
    {
        uint32_t grave = 0x60u;
        uint32_t acute = 0x00B4u;
        (void)suas_stim_layout_bind(&g_stim_layout, 0x29u, STIM_MOD_ALTGR, 0u,
                                   STIM_BIND_DEAD, &grave, 1u);
        (void)suas_stim_layout_bind(&g_stim_layout, 0x28u, STIM_MOD_ALTGR, 0u,
                                   STIM_BIND_DEAD, &acute, 1u);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x60u, (uint32_t)'a', 0x00E0u);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x60u, (uint32_t)'e', 0x00E8u);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x60u, (uint32_t)'i', 0x00ECu);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x60u, (uint32_t)'o', 0x00F2u);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x60u, (uint32_t)'u', 0x00F9u);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x60u, (uint32_t)'A', 0x00C0u);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x60u, (uint32_t)'E', 0x00C8u);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x60u, (uint32_t)'I', 0x00CCu);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x60u, (uint32_t)'O', 0x00D2u);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x60u, (uint32_t)'U', 0x00D9u);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x00B4u, (uint32_t)'a', 0x00E1u);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x00B4u, (uint32_t)'e', 0x00E9u);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x00B4u, (uint32_t)'i', 0x00EDu);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x00B4u, (uint32_t)'o', 0x00F3u);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x00B4u, (uint32_t)'u', 0x00FAu);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x00B4u, (uint32_t)'y', 0x00FDu);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x00B4u, (uint32_t)'A', 0x00C1u);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x00B4u, (uint32_t)'E', 0x00C9u);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x00B4u, (uint32_t)'I', 0x00CDu);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x00B4u, (uint32_t)'O', 0x00D3u);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x00B4u, (uint32_t)'U', 0x00DAu);
        (void)suas_stim_layout_compose(&g_stim_layout, 0x00B4u, (uint32_t)'Y', 0x00DDu);
    }
    /* One layout for the standard PC keyboard.  Binding order per key is
     * significant (STIM takes the first match): caps-without-shift, then
     * shift, then plain -- so caps+shift yields the shifted glyph, which
     * for letters is the uppercase the legacy HAL tables produced. */
    for (sc = 0u; sc < 128u; sc++) {
        uint32_t plain = (uint32_t)(uint8_t)OwHalKbdPlain[sc];
        uint32_t shifted = (uint32_t)(uint8_t)OwHalKbdShift[sc];
        bool is_lower = plain >= (uint32_t)'a' && plain <= (uint32_t)'z';

        if (is_lower) {
            uint32_t upper =
                (shifted >= (uint32_t)'A' && shifted <= (uint32_t)'Z')
                    ? shifted
                    : plain - (uint32_t)'a' + (uint32_t)'A';
            ow_su_stim_bind(sc, STIM_MOD_CAPS, STIM_MOD_SHIFT, upper);
        }
        if (shifted != 0u) {
            ow_su_stim_bind(sc, STIM_MOD_SHIFT, 0u, shifted);
        }
        if (plain != 0u) {
            ow_su_stim_bind(sc, 0u,
                            is_lower ? (uint16_t)(STIM_MOD_SHIFT | STIM_MOD_CAPS)
                                     : (uint16_t)STIM_MOD_SHIFT,
                            plain);
        }
    }
    if (suas_stim_init(&g_stim_state, &g_stim_layout) == STIM_OK) {
        g_stim_ready = true;
    }
}

/* --- SCP directives (inline formatting codepoints) ---------------------- */

static void ow_su_bell_directive(uintptr_t token) {
    (void)token;
    g_bell_count++;
    OwHalBeep(880u, 120u);
}

static void ow_su_scp_directive(uintptr_t token, uint32_t cp) {
    (void)token;
    g_scp_directives++;
    /* BANcodes are damage-control registry values, never text: they are
     * routed here by SCTE precisely so consoles can refuse them. */
    if (cp >= SUCS_BANCODE_REGISTRY_MIN && cp <= SUCS_BANCODE_REGISTRY_MAX) {
        g_scp_bancodes_dropped++;
        return;
    }
    /* SDF directional framing directives drive the SDF isolate stack;
     * the grid plane itself is logical-order today, so the resolved
     * direction/depth are tracked and queryable rather than reordered
     * at the cell level. */
    if (cp >= SUAS_SDF_DIR_BLOCK && cp <= SUAS_SDF_DIR_BLOCK + 0xFFu) {
        suts32_framed_t framed;
        size_t produced = 0u;
        (void)suas_sdf_process_codepoint(&g_sdf_state, cp, &framed,
                                         &produced);
        return;
    }
    switch (cp) {
    case SUCS_FMT_BOLD_ON:
        g_scp_bold = true;
        (void)scts_plane_set_style(&g_plane,
                                   (uint16_t)(g_plane.fg | 8u), g_plane.bg);
        break;
    case SUCS_FMT_BOLD_OFF:
        g_scp_bold = false;
        (void)scts_plane_set_style(&g_plane,
                                   (uint16_t)(g_plane.fg & 7u), g_plane.bg);
        break;
    case SUCS_FMT_ITALIC_ON:
        g_scp_italic = true;
        break;
    case SUCS_FMT_ITALIC_OFF:
        g_scp_italic = false;
        break;
    case SUCS_FMT_RESET:
        g_scp_bold = false;
        g_scp_italic = false;
        (void)scts_plane_set_style(&g_plane, OW_SU_DEFAULT_FG,
                                   OW_SU_DEFAULT_BG);
        break;
    default:
        /* SUCS_FMT_COLOR_RGB reaches this callback without its payload
         * (the SCTE signature carries only the directive codepoint);
         * the feed layer consumes the three payload codepoints and
         * applies the quantized color, so the directive is counted
         * unsupported here but is functional end to end.  All other SCP
         * blocks (segmentation, script directives, ...) are likewise
         * counted, not placed. */
        g_scp_unsupported++;
        break;
    }
}

void OwSuperUnicodeInitialize(void) {
    if (g_initialized) {
        return;
    }
    sutr_sie_init(&g_input);
    sutr_sim_init(&g_messages);
    sutr_skc_init(&g_console);
    /* Embedded terminal SUF is font 0 of the font service. */
    if (ow_su_font_valid(ow_terminal_font_data, ow_terminal_font_size)) {
        g_fonts[g_font_count].data = ow_terminal_font_data;
        g_fonts[g_font_count].size = ow_terminal_font_size;
        g_font_count++;
        ow_su_font_compute_scripts(&g_fonts[g_font_count - 1u]);
    }
    g_font_ready = g_font_count != 0u;
    {
        scts_plane_options_t options;
        scts_plane_options_default(&options);
        (void)scts_plane_init(&g_plane, g_cells, 25u, 80u, &options);
        /* Default console style before the first clear so blank cells
         * carry fg/bg attributes the styled renderer can use. */
        (void)scts_plane_set_style(&g_plane, OW_SU_DEFAULT_FG,
                                   OW_SU_DEFAULT_BG);
        (void)scts_plane_clear(&g_plane);
        (void)suts_scte_init(&g_terminal, &g_plane, ow_su_scp_directive,
                             ow_su_bell_directive, (uintptr_t)0);
    }
    ow_su_strata_initialize();
    ow_su_stim_initialize();
    suas_sdf_init(&g_sdf_state, SUAS_DIR_LTR);
    suas_sncs_init_registry();
    suas_sisr_init_registry();
    suts_susn_init_engine();
    suts_sidn_init_engine();
    /* Load+verify the embedded SUCD character-database image, then
     * gate the binding on its SCMS schema link (SUAS-011). */
    suas_sucd_init_engine();
    g_sucd_ready = suas_sucd_init(sucd_image_data, sucd_image_size);
    if (g_sucd_ready) {
        sucd_schema_link_t link;
        link.schema_spec_id = "SUAS-011";
        link.schema_major = 1u;
        link.schema_minor = 0u;
        link.schema_mandatory = true;
        if (!suas_sucd_verify_schema_link(&link)) {
            g_sucd_ready = false;
        }
    }

    g_initialized = true;
}

bool OwSuperUnicodeFontReady(void) {
    OwSuperUnicodeInitialize();
    return g_font_ready;
}

/* Distinct SSP scripts in a font cmap, computed once at registration by
 * scanning its (already validated) cmap section. */
static void ow_su_font_compute_scripts(ow_su_font_t *font) {
    suf_header_t header;
    size_t entries;
    size_t i;
    size_t s;

    font->script_count = 0u;
    font->scripts_overflow = false;
    if (suf_validate_header(font->data, font->size, &header) != SUF_OK) {
        return;
    }
    entries = header.cmap_size / 8u;
    for (i = 0u; i < entries; i++) {
        const uint8_t *e = font->data + header.cmap_offset + i * 8u;
        uint32_t cp = (uint32_t)e[0] | ((uint32_t)e[1] << 8) |
                      ((uint32_t)e[2] << 16) | ((uint32_t)e[3] << 24);
        uint32_t script = (uint32_t)suas_ssp_get_script((sucs_ex_char_t)cp);
        bool seen = false;
        for (s = 0u; s < font->script_count; s++) {
            if (font->scripts[s] == script) {
                seen = true;
                break;
            }
        }
        if (seen) {
            continue;
        }
        if (font->script_count < sizeof(font->scripts) /
                                      sizeof(font->scripts[0])) {
            font->scripts[font->script_count++] = script;
        } else {
            font->scripts_overflow = true;
        }
    }
}

static bool ow_su_font_has_script(const ow_su_font_t *font,
                                  uint32_t script) {
    size_t s;

    if (font->scripts_overflow) {
        return true; /* unrouted: coverage decides (see compute) */
    }
    for (s = 0u; s < font->script_count; s++) {
        if (font->scripts[s] == script) {
            return true;
        }
    }
    return false;
}

/* Script-routed font lookup (SUAS-005): among fonts covering cp, prefer
 * the first whose cmap repertoire includes cp's SSP script; fall back to
 * plain registration-order coverage.  When no font covers cp, the SISR
 * ideographic fallback target (SUAS-013) is tried once before giving up. */
static const ow_su_font_t *ow_su_find_glyph_font(uint32_t cp,
                                                 uint32_t *glyph_id) {
    size_t f;
    uint32_t target = cp;
    int attempt;

    for (attempt = 0; attempt < 2; attempt++) {
        uint32_t fallback = 0u;
        uint32_t script = (uint32_t)suas_ssp_get_script((sucs_ex_char_t)target);
        for (f = 0u; f < g_font_count; f++) {
            if (!ow_su_font_has_script(&g_fonts[f], script)) {
                continue;
            }
            if (suf_lookup_glyph_id(g_fonts[f].data, g_fonts[f].size, target,
                                    glyph_id) == SUF_OK) {
                return &g_fonts[f];
            }
        }
        for (f = 0u; f < g_font_count; f++) {
            if (suf_lookup_glyph_id(g_fonts[f].data, g_fonts[f].size, target,
                                    glyph_id) == SUF_OK) {
                return &g_fonts[f];
            }
        }
        if (!suas_sisr_fallback_target(target, &fallback) ||
            fallback == target) {
            break;
        }
        target = fallback;
    }
    return (const ow_su_font_t *)0;
}

const uint8_t *OwSuperUnicodeFontGlyph(uint32_t codepoint) {
    uint32_t glyph_id;
    uint32_t effective = codepoint;
    const ow_su_font_t *font;
    const uint8_t *bitmap;
    size_t bitmap_size;

    if (!OwSuperUnicodeFontReady()) {
        return (const uint8_t *)0;
    }
    (void)OwSuperUnicodeResolveCp(codepoint, &effective);
    font = ow_su_find_glyph_font(effective, &glyph_id);
    if (!font ||
        suf_get_boot_bitmap(font->data, font->size, glyph_id, &bitmap,
                            &bitmap_size) != SUF_OK ||
        bitmap_size != 16u) {
        return (const uint8_t *)0;
    }
    return bitmap;
}

bool OwSuperUnicodeFontRegister(const uint8_t *data, size_t size) {
    OwSuperUnicodeInitialize();
    if (!ow_su_font_valid(data, size) || g_font_count >= OW_SU_FONT_MAX) {
        return false;
    }
    g_fonts[g_font_count].data = data;
    g_fonts[g_font_count].size = size;
    g_font_count++;
    ow_su_font_compute_scripts(&g_fonts[g_font_count - 1u]);
    g_font_ready = true;
    return true;
}

size_t OwSuperUnicodeFontCount(void) {
    OwSuperUnicodeInitialize();
    return g_font_count;
}

bool OwSuperUnicodeInputPush(uint32_t event) {
    OwSuperUnicodeInitialize();
    return sutr_sie_push(&g_input, event);
}

bool OwSuperUnicodeInputPop(uint32_t *event) {
    OwSuperUnicodeInitialize();
    return sutr_sie_pop(&g_input, event);
}

bool OwSuperUnicodeMessageSend(const void *data, size_t length) {
    OwSuperUnicodeInitialize();
    return sutr_sim_send(&g_messages, data, length);
}

bool OwSuperUnicodeMessageReceive(void *data, size_t capacity, size_t *length) {
    OwSuperUnicodeInitialize();
    return sutr_sim_receive(&g_messages, data, capacity, length);
}

/* Console ingress: decode whole SUTF codepoints (carrying partial
 * sequences across calls), resolve each through the current STRATA
 * stratum, then feed SCTE.  Malformed sequences are flushed raw so
 * SCTE's encoding-error accounting stays authoritative. */
static bool ow_su_feed_resolved(const uint8_t *bytes, size_t length) {
    bool ok = true;
    size_t i;

    for (i = 0u; i < length; i++) {
        size_t expected;
        sucs_char_t cp = 0u;
        size_t consumed;

        g_console_carry[g_console_carry_len++] = bytes[i];
        expected = ow_su_sutf_expected(g_console_carry[0]);
        if (expected == 0u) {
            if (suts_scte_feed(&g_terminal, g_console_carry, 1u) != SCTE_OK) {
                ok = false;
            }
            g_console_carry_len = 0u;
            continue;
        }
        if (g_console_carry_len < expected) {
            continue;
        }
        consumed = ow_su_decode_cp(g_console_carry, g_console_carry_len, &cp);
        if (consumed == 0u) {
            if (suts_scte_feed(&g_terminal, g_console_carry,
                               g_console_carry_len) != SCTE_OK) {
                ok = false;
            }
        } else if ((uint32_t)cp == SUCS_FMT_COLOR_RGB) {
            if (suts_scte_feed(&g_terminal, g_console_carry, consumed) !=
                SCTE_OK) {
                ok = false;
            }
            g_console_color_skip = 3u;
            g_color_payload_count = 0u;
        } else if (g_console_color_skip != 0u) {
            /* Payload codepoint (R, then G, then B as byte values): the
             * SCTE callback signature cannot deliver these, so the feed
             * layer consumes them here and quantizes on completion. */
            if (g_color_payload_count < 3u) {
                g_color_payload[g_color_payload_count++] =
                    (uint8_t)((uint32_t)cp & 0xFFu);
            }
            g_console_color_skip--;
            if (g_console_color_skip == 0u && g_color_payload_count == 3u) {
                uint32_t best = 0u;
                uint32_t best_dist = 0xFFFFFFFFu;
                uint32_t idx;
                for (idx = 0u; idx < 16u; idx++) {
                    int32_t dr = (int32_t)g_color_payload[0] -
                                 (int32_t)((g_ow_su_palette[idx] >> 16) & 0xFFu);
                    int32_t dg = (int32_t)g_color_payload[1] -
                                 (int32_t)((g_ow_su_palette[idx] >> 8) & 0xFFu);
                    int32_t db = (int32_t)g_color_payload[2] -
                                 (int32_t)(g_ow_su_palette[idx] & 0xFFu);
                    uint32_t dist = (uint32_t)(dr * dr + dg * dg + db * db);
                    if (dist < best_dist) {
                        best_dist = dist;
                        best = idx;
                    }
                }
                (void)scts_plane_set_style(&g_plane, (uint16_t)best,
                                           g_plane.bg);
            }
        } else {
            uint32_t effective = (uint32_t)cp;
            size_t cell_index = (size_t)-1;
            bool fed = false;

            (void)OwSuperUnicodeResolveCp((uint32_t)cp, &effective);
            /* Record the SDF direction in effect for this placement
             * into the target cell's spare attribute bits (after the
             * feed, so wraps/scrolls settle).  The renderer uses the
             * first explicit direction in a row as its paragraph base. */
            if (g_plane.initialized && g_plane.cursor_col < g_plane.cols &&
                g_plane.cursor_row < g_plane.rows) {
                cell_index = (size_t)g_plane.cursor_row *
                                 (size_t)g_plane.cols +
                             (size_t)g_plane.cursor_col;
            }
            if (effective != (uint32_t)cp) {
                uint8_t encoded[6];
                size_t encoded_len = ow_su_encode_cp(
                    (sucs_char_t)effective, encoded, sizeof(encoded));
                if (encoded_len == 0u) {
                    ok = false;
                } else if (suts_scte_feed(&g_terminal, encoded,
                                          encoded_len) != SCTE_OK) {
                    ok = false;
                } else {
                    fed = true;
                }
            } else if (suts_scte_feed(&g_terminal, g_console_carry,
                                      consumed) != SCTE_OK) {
                ok = false;
            } else {
                fed = true;
            }
            if (fed && cell_index != (size_t)-1 &&
                g_plane.cells[cell_index].cp != SCTS_MARK_BLANK &&
                g_plane.cells[cell_index].cp != SCTS_MARK_CONT) {
                uint16_t dir = (uint16_t)(suas_sdf_current_dir(&g_sdf_state) &
                                          7u);
                int depth = suas_sdf_depth(&g_sdf_state);
                uint16_t lvl = (uint16_t)(depth < 1 ? 1 : (depth > 7 ? 7 :
                                                            depth));
                scts_cell_t *placed = &g_plane.cells[cell_index];
                placed->attrs = (uint16_t)(
                    (placed->attrs & ~OW_SU_DIR_LVL_MASK) |
                    (uint16_t)(dir << OW_SU_DIR_SHIFT) |
                    (uint16_t)(lvl << OW_SU_LVL_SHIFT));
            }
        }
        g_console_carry_len = 0u;
    }
    ow_su_flush_bound_framebuffer();
    return ok;
}

bool OwSuperUnicodeConsoleWrite(const char *text, size_t length) {
    bool rendered;
    OwSuperUnicodeInitialize();
    if (!text) {
        return false;
    }
    /* g_console is a bounded capture of recent console bytes, not the console
     * itself.  The kernel formatter feeds every character through here, so once
     * the 512-byte capture is full a failure return must not disable all later
     * console output.  Keep rendering unconditionally and let the raw SKC
     * contract report overflow to callers that write to it directly. */
    (void)sutr_skc_write(&g_console, text, length);
    rendered = ow_su_feed_resolved((const uint8_t *)text, length);
    return rendered;
}

bool OwSuperUnicodeValidateSutf(const uint8_t *bytes, size_t length) {
    size_t offset = 0u;
    OwSuperUnicodeInitialize();
    if (!bytes && length != 0u) {
        return false;
    }
    while (offset < length) {
        sucs_char_t codepoint;
        size_t consumed = ow_su_decode_cp(bytes + offset, length - offset,
                                            &codepoint);
        if (consumed == 0u || !sucs_is_valid(codepoint)) {
            return false;
        }
        offset += consumed;
    }
    return true;
}

const sutr_skc_buffer_t *OwSuperUnicodeConsoleBuffer(void) {
    OwSuperUnicodeInitialize();
    return &g_console;
}

bool OwSuperUnicodeRenderSutf(const uint8_t *bytes, size_t length) {
    OwSuperUnicodeInitialize();
    if (!bytes && length != 0u) {
        return false;
    }
    return ow_su_feed_resolved(bytes, length);
}

const scts_plane_t *OwSuperUnicodeTextPlane(void) {
    OwSuperUnicodeInitialize();
    return &g_plane;
}

/* Row paragraph scratch for visual (bidi) reordering at render time.
 * The plane stores logical order; each rendered row is resolved as one
 * paragraph through SDF (SUAS-001) and drawn in visual order, so RTL
 * runs (e.g. Hebrew) display correctly while LTR text is unchanged.
 * Non-reentrant render scratch (single-CPU kernel). */
#define OW_SU_RENDER_MAX_COLS 256u
static uint32_t g_row_cps[OW_SU_RENDER_MAX_COLS];
static uint16_t g_row_src_cols[OW_SU_RENDER_MAX_COLS];
static uint8_t g_row_widths[OW_SU_RENDER_MAX_COLS];
static uint8_t g_row_blank[OW_SU_RENDER_MAX_COLS];
static int g_row_visual[OW_SU_RENDER_MAX_COLS];
static uint8_t g_row_dirs[OW_SU_RENDER_MAX_COLS];
static uint8_t g_row_depths[OW_SU_RENDER_MAX_COLS];
static uint32_t g_row_glyph_cps[OW_SU_RENDER_MAX_COLS];
static uint8_t g_row_mirrored[OW_SU_RENDER_MAX_COLS];
static uint8_t g_row_removed[OW_SU_RENDER_MAX_COLS];
static uint8_t g_row_skip[OW_SU_RENDER_MAX_COLS];

/* Shaping pass over one collected paragraph (logical order): fills
 * g_row_glyph_cps (the codepoint whose glyph to draw per entry) and
 * g_row_skip (entries consumed by shaping: variation selectors and
 * Mongolian free variation selectors, which select a variant glyph for
 * the preceding base instead of drawing).
 *  - SIVD (SUTS-004): a variation selector is consumed; the base glyph
 *    stands (SIVD glyph ids are font-bundle relative to vector bundles
 *    this boot font is not part of -- see OwSuperUnicodeVariationGlyph).
 *  - SUMS (SUTR-011): base + FVS resolves through sutr_sums to the
 *    variant codepoint, drawn in the base's slot.
 *  - SUAMR (SUAS-015): Arabic mark clusters reorder in place (AMTRA)
 *    so stacked marks compose over the correct base position. */
static void ow_su_shape_glyph_cps(size_t entries) {
    size_t i;
    int last_base = -1;

    for (i = 0u; i < entries; i++) {
        g_row_glyph_cps[i] = g_row_cps[i];
        g_row_skip[i] = 0u;
    }
    for (i = 0u; i < entries; i++) {
        uint32_t cp = g_row_cps[i];
        if (sivd_is_variation_selector((sucs_ex_char_t)cp)) {
            g_row_skip[i] = 1u;
            continue;
        }
        if (sutr_sums_is_fvs(cp) && last_base >= 0 &&
            sutr_sums_is_mongolian(g_row_cps[last_base])) {
            sums_shaping_entry_t entry;
            if (sutr_sums_resolve_variant(g_row_cps[last_base], cp,
                                          &entry)) {
                g_row_glyph_cps[last_base] = entry.codepoint;
            }
            g_row_skip[i] = 1u;
            continue;
        }
        last_base = (int)i;
    }
    i = 0u;
    while (i < entries) {
        size_t start;
        size_t end;
        if (g_row_skip[i] != 0u) {
            i++;
            continue;
        }
        start = i;
        end = i + 1u;
        while (end < entries && g_row_skip[end] == 0u &&
               suas_suamr_is_mark(g_row_cps[end])) {
            end++;
        }
        if (end - start > 1u) {
            suamr_reorder_status_t status;
            (void)suas_suamr_reorder_cluster(&g_row_glyph_cps[start],
                                             end - start, &status);
        }
        i = end;
    }
}

static uint32_t ow_su_mirrored_cp(uint32_t cp, bool mirrored) {
    uint32_t paired = cp;
    int is_mirrored = 0;

    if (!mirrored) {
        return cp;
    }
    suas_sdf_bidi_mirror(cp, &paired, &is_mirrored);
    return is_mirrored ? paired : cp;
}

static bool ow_su_draw_glyph(const ow_su_font_t *font, uint32_t glyph_id,
                             uint32_t *framebuffer, uint32_t width,
                             uint32_t height, uint32_t pitch, uint32_t x,
                             uint32_t y, uint32_t fg, uint32_t bg) {
    return suf_render_boot_glyph_to_fb(font->data, font->size, glyph_id,
                                       framebuffer, width, height, pitch, x,
                                       y, fg, bg) == SUF_OK;
}

static bool ow_su_render_plane(uint32_t *framebuffer, uint32_t width,
                               uint32_t height, uint32_t pitch,
                               uint32_t fg_color, uint32_t bg_color,
                               bool styled, uint32_t row_begin,
                               uint32_t row_end) {
    uint32_t row;
    uint32_t drawn = 0u;

    if (!g_font_ready || !framebuffer || width == 0u || height == 0u) {
        return false;
    }
    if (pitch == 0u) {
        pitch = width;
    }
    if (pitch < width) {
        return false;
    }

    /* The SUF boot bitmap is 8x16 at 1bpp; the cell grid is a direct mapping,
     * so a terminal row/column is a pixel rectangle, not a guess. */
    for (row = row_begin; row < row_end && row < g_plane.rows &&
                        row * 16u < height; ++row) {
        if (g_plane.cols > OW_SU_RENDER_MAX_COLS) {
            /* Wider-than-scratch planes keep the logical-order path. */
            uint32_t col;
            for (col = 0u; col < g_plane.cols && col * 8u < width; ++col) {
                const scts_cell_t *cell =
                    &g_plane.cells[(size_t)row * (size_t)g_plane.cols +
                                   (size_t)col];
                uint32_t codepoint = cell->cp;
                uint32_t glyph_id = 0u;
                uint32_t effective;
                const ow_su_font_t *font;
                uint32_t cell_fg = fg_color;
                uint32_t cell_bg = bg_color;

                if (codepoint == SCTS_MARK_CONT) {
                    continue;
                }
                if (codepoint == SCTS_MARK_BLANK) {
                    codepoint = (uint32_t)' ';
                }
                effective = codepoint;
                (void)OwSuperUnicodeResolveCp(codepoint, &effective);
                font = ow_su_find_glyph_font(effective, &glyph_id);
                if (!font) {
                    font = &g_fonts[0];
                    glyph_id = 0u;
                }
                if (styled) {
                    cell_fg = g_ow_su_palette[cell->attrs & SCTS_ATTR_FG_MASK];
                    cell_bg = g_ow_su_palette[(cell->attrs & SCTS_ATTR_BG_MASK) >>
                                              SCTS_ATTR_BG_SHIFT];
                }
                if (!ow_su_draw_glyph(font, glyph_id, framebuffer, width,
                                      height, pitch, col * 8u, row * 16u,
                                      cell_fg, cell_bg)) {
                    continue;
                }
                ++drawn;
            }
            continue;
        }

        {
            uint32_t col;
            size_t entries = 0u;
            size_t v;
            uint32_t slot_col = 0u;
            uint32_t first_dir = 0u;

            for (col = 0u; col < g_plane.cols; ++col) {
                const scts_cell_t *cell =
                    &g_plane.cells[(size_t)row * (size_t)g_plane.cols +
                                   (size_t)col];
                uint32_t codepoint = cell->cp;
                bool blank = false;
                uint32_t effective;

                if (codepoint == SCTS_MARK_CONT) {
                    continue;
                }
                if (codepoint == SCTS_MARK_BLANK) {
                    codepoint = (uint32_t)' ';
                    blank = true;
                }
                effective = codepoint;
                (void)OwSuperUnicodeResolveCp(codepoint, &effective);
                g_row_cps[entries] = effective;
                g_row_src_cols[entries] = (uint16_t)col;
                g_row_blank[entries] = blank ? 1u : 0u;
                g_row_widths[entries] =
                    (col + 1u < g_plane.cols &&
                     g_plane.cells[(size_t)row * (size_t)g_plane.cols +
                                   (size_t)(col + 1u)]
                                       .cp == SCTS_MARK_CONT)
                        ? 2u
                        : 1u;
                if (!blank && first_dir == 0u) {
                    first_dir =
                        (uint32_t)((cell->attrs >> OW_SU_DIR_SHIFT) & 7u);
                }
                g_row_dirs[entries] =
                    (uint8_t)((cell->attrs >> OW_SU_DIR_SHIFT) & 7u);
                g_row_depths[entries] =
                    (uint8_t)((cell->attrs >> OW_SU_LVL_SHIFT) & 7u);
                entries++;
            }
            /* Trailing padding blanks are not paragraph content. */
            while (entries > 0u && g_row_blank[entries - 1u]) {
                entries--;
            }
            if (entries == 0u) {
                continue;
            }
            {
                size_t i;
                /* Shape first (variation/FVS consumption, Arabic mark
                 * reorder), then resolve visual order through the shared
                 * paragraph service: recorded per-cell isolate
                 * direction/depth reconstructs explicit embeddings,
                 * with the first recorded direction as the base when the
                 * leading entry recorded none. */
                ow_su_shape_glyph_cps(entries);
                if (g_row_dirs[0] == 0u && first_dir != 0u) {
                    g_row_dirs[0] = (uint8_t)first_dir;
                }
                if (!OwSuperUnicodeResolveParagraphVisual(
                        g_row_cps, g_row_dirs, g_row_depths, entries,
                        g_row_visual, g_row_mirrored, g_row_removed)) {
                    for (i = 0u; i < entries; i++) {
                        g_row_visual[i] = (int)i;
                        g_row_mirrored[i] = 0u;
                        g_row_removed[i] = 0u;
                    }
                }
            }
            for (v = 0u; v < entries; v++) {
                int logical = g_row_visual[v];
                const scts_cell_t *cell;
                uint32_t glyph_id = 0u;
                const ow_su_font_t *font;
                uint32_t cell_fg = fg_color;
                uint32_t cell_bg = bg_color;

                if (logical < 0 || (size_t)logical >= entries ||
                    g_row_removed[logical] != 0u ||
                    g_row_skip[logical] != 0u) {
                    continue;
                }
                cell = &g_plane.cells[(size_t)row * (size_t)g_plane.cols +
                                      (size_t)g_row_src_cols[logical]];
                font = ow_su_find_glyph_font(
                    ow_su_mirrored_cp(g_row_glyph_cps[logical],
                                      g_row_mirrored[logical] != 0u),
                    &glyph_id);
                if (!font) {
                    /* Same fallback rule as a shaping engine: an
                     * unencoded codepoint draws as the notdef glyph. */
                    font = &g_fonts[0];
                    glyph_id = 0u;
                }
                if (styled) {
                    cell_fg = g_ow_su_palette[cell->attrs & SCTS_ATTR_FG_MASK];
                    cell_bg = g_ow_su_palette[(cell->attrs & SCTS_ATTR_BG_MASK) >>
                                              SCTS_ATTR_BG_SHIFT];
                }
                if (slot_col * 8u < width &&
                    ow_su_draw_glyph(font, glyph_id, framebuffer, width,
                                     height, pitch, slot_col * 8u,
                                     row * 16u, cell_fg, cell_bg)) {
                    ++drawn;
                }
                slot_col += g_row_widths[logical];
            }
        }
    }

    return drawn != 0u;
}

bool OwSuperUnicodeRenderPlane(uint32_t *framebuffer, uint32_t width,
                               uint32_t height, uint32_t pitch,
                               uint32_t fg_color, uint32_t bg_color) {
    OwSuperUnicodeInitialize();
    return ow_su_render_plane(framebuffer, width, height, pitch, fg_color,
                              bg_color, false, 0u, 0xFFFFFFFFu);
}

bool OwSuperUnicodeRenderPlaneStyled(uint32_t *framebuffer, uint32_t width,
                                     uint32_t height, uint32_t pitch) {
    OwSuperUnicodeInitialize();
    return ow_su_render_plane(framebuffer, width, height, pitch, 0u, 0u,
                              true, 0u, 0xFFFFFFFFu);
}

bool OwSuperUnicodeRenderGlyphToFb(uint32_t cp, uint32_t *framebuffer,
                                   uint32_t width, uint32_t height,
                                   uint32_t pitch, uint32_t px, uint32_t py,
                                   uint32_t fg, uint32_t bg) {
    const uint8_t *glyph;
    uint32_t row;
    uint32_t col;

    if (!framebuffer || width == 0u || height == 0u) {
        return false;
    }
    if (pitch == 0u) {
        pitch = width;
    }
    if (pitch < width) {
        return false;
    }
    if (px >= width || py >= height) {
        return false;
    }
    glyph = OwSuperUnicodeFontGlyph(cp);
    if (glyph == NULL) {
        return false;
    }
    /* Boot-bitmap font is 8x16 1bpp (same as the console renderer). */
    for (row = 0u; row < 16u; row++) {
        uint32_t y = py + row;
        uint8_t bits;
        if (y >= height) {
            break;
        }
        bits = glyph[row];
        for (col = 0u; col < 8u; col++) {
            uint32_t x = px + col;
            uint8_t mask = (uint8_t)(0x80u >> col);
            if (x >= width) {
                break;
            }
            framebuffer[(size_t)y * (size_t)pitch + (size_t)x] =
                (bits & mask) != 0u ? fg : bg;
        }
    }
    return true;
}

/* Render only dirty SCTS rows to the bound physical framebuffer. */
static void ow_su_flush_bound_framebuffer(void) {
    uint32_t first;
    uint32_t last;
    uint32_t row;

    if (!g_fb || !g_plane.initialized) {
        return;
    }
    if (g_plane.dirty_all) {
        first = 0u;
        last = g_plane.rows;
    } else {
        first = g_plane.rows;
        last = 0u;
        for (row = 0u; row < g_plane.rows && row < 64u; row++) {
            if ((g_plane.dirty & (1ull << row)) != 0u) {
                if (row < first) {
                    first = row;
                }
                last = row + 1u;
            }
        }
        if (first >= g_plane.rows) {
            return;
        }
    }
    (void)ow_su_render_plane(g_fb, g_fb_width, g_fb_height, g_fb_pitch, 0u,
                             0u, true, first, last);
    scts_plane_clear_dirty(&g_plane);
}

void OwSuperUnicodeBindFramebuffer(uint32_t *framebuffer, uint32_t width,
                                   uint32_t height, uint32_t pitch) {
    OwSuperUnicodeInitialize();
    if (!framebuffer || width == 0u || height == 0u) {
        return;
    }
    if (pitch == 0u) {
        pitch = width;
    }
    if (pitch < width) {
        return;
    }
    g_fb = framebuffer;
    g_fb_width = width;
    g_fb_height = height;
    g_fb_pitch = pitch;
    g_plane.dirty_all = true;
    ow_su_flush_bound_framebuffer();
}

bool OwSuperUnicodeFramebufferBound(void) {
    OwSuperUnicodeInitialize();
    return g_fb != (uint32_t *)0;
}

/* =========================================================================
 * SUTR-014 OKTP wrappers
 *
 * Thin zero-allocation wrappers over the OKTP reference implementation so
 * the kernel can report its own SuperUnicode adoption state without any
 * callers reaching directly into the sibling repo.
 * ========================================================================= */

const char *OwSuperUnicodeOkTpVersion(void) {
    OwSuperUnicodeInitialize();
    return sutr_oktp_version_string();
}

const char *OwSuperUnicodeOkTpStatusName(oktp_status_t st) {
    return sutr_oktp_status_name(st);
}

const char *OwSuperUnicodeOkTpAdoptionName(oktp_adoption_t a) {
    return sutr_oktp_adoption_name(a);
}

const char *OwSuperUnicodeOkTpAdoptionMeaning(oktp_adoption_t a) {
    return sutr_oktp_adoption_meaning(a);
}

const char *OwSuperUnicodeOkTpTierName(oktp_tier_t t) {
    return sutr_oktp_tier_name(t);
}

const char *OwSuperUnicodeOkTpTierMeaning(oktp_tier_t t) {
    return sutr_oktp_tier_meaning(t);
}

const char *OwSuperUnicodeOkTpLevelName(oktp_level_id_t l) {
    return sutr_oktp_level_name(l);
}

size_t OwSuperUnicodeOkTpMatrixCount(void) {
    OwSuperUnicodeInitialize();
    return sutr_oktp_matrix_count();
}

const oktp_matrix_entry_t *OwSuperUnicodeOkTpMatrixAt(size_t index) {
    OwSuperUnicodeInitialize();
    return sutr_oktp_matrix_at(index);
}

const oktp_matrix_entry_t *OwSuperUnicodeOkTpMatrixFind(const char *subsystem) {
    OwSuperUnicodeInitialize();
    return sutr_oktp_matrix_find(subsystem);
}

bool OwSuperUnicodeOkTpEntryCites(const oktp_matrix_entry_t *entry,
                                  const char *doc_id) {
    return sutr_oktp_entry_cites(entry, doc_id);
}

size_t OwSuperUnicodeOkTpMatrixDocCount(const char *doc_id) {
    OwSuperUnicodeInitialize();
    return sutr_oktp_matrix_doc_count(doc_id);
}

const oktp_level_t *OwSuperUnicodeOkTpLevel(oktp_level_id_t level) {
    OwSuperUnicodeInitialize();
    return sutr_oktp_level(level);
}

const oktp_level_t *OwSuperUnicodeOkTpLevelFind(const char *id) {
    OwSuperUnicodeInitialize();
    return sutr_oktp_level_find(id);
}

bool OwSuperUnicodeOkTpLevelMet(oktp_level_id_t level) {
    OwSuperUnicodeInitialize();
    return sutr_oktp_level_met(level);
}

size_t OwSuperUnicodeOkTpGapCount(void) {
    OwSuperUnicodeInitialize();
    return sutr_oktp_gap_count();
}

const oktp_gap_t *OwSuperUnicodeOkTpGapAt(size_t index) {
    OwSuperUnicodeInitialize();
    return sutr_oktp_gap_at(index);
}

const oktp_gap_t *OwSuperUnicodeOkTpGapFind(const char *id) {
    OwSuperUnicodeInitialize();
    return sutr_oktp_gap_find(id);
}

size_t OwSuperUnicodeOkTpGateCount(void) {
    OwSuperUnicodeInitialize();
    return sutr_oktp_gate_count();
}

const oktp_gate_t *OwSuperUnicodeOkTpGateAt(size_t index) {
    OwSuperUnicodeInitialize();
    return sutr_oktp_gate_at(index);
}

const oktp_gate_t *OwSuperUnicodeOkTpGateFind(const char *id) {
    OwSuperUnicodeInitialize();
    return sutr_oktp_gate_find(id);
}

oktp_status_t OwSuperUnicodeOkTpCheckCitation(const char *doc_id) {
    OwSuperUnicodeInitialize();
    return sutr_oktp_check_citation(doc_id);
}

oktp_status_t OwSuperUnicodeOkTpVerify(const char **out_doc,
                                       size_t *out_index) {
    OwSuperUnicodeInitialize();
    return sutr_oktp_verify(out_doc, out_index);
}

/* =========================================================================
 * SUSICL (SUStdIClib) kernel services
 * ========================================================================= */

const char *OwSuperUnicodeStdicVersion(void) {
    OwSuperUnicodeInitialize();
    return stdic_version_string();
}

/* Encode a SUSICL codepoint buffer as plain ASCII decimal text, dropping
 * SLDF grouping separators: kernel diagnostics are machine-read, so the
 * root-locale presentation grouping is not part of the value. */
static bool ow_su_format_cps(const sucs_ex_char_t *cps, size_t length,
                             char *out, size_t cap) {
    sucs_ex_char_t separator =
        sldf_numbers_group_separator(g_locale, (const char *)0);
    size_t i;
    size_t written = 0u;

    if (!out || cap == 0u) {
        return false;
    }
    for (i = 0u; i < length; i++) {
        if (separator != 0u && cps[i] == separator) {
            continue;
        }
        if (cps[i] > 0x7Fu || written + 1u >= cap) {
            out[0] = '\0';
            return false;
        }
        out[written++] = (char)cps[i];
    }
    out[written] = '\0';
    return true;
}

bool OwSuperUnicodeFormatI64(char *out, size_t cap, long long value) {
    sucs_ex_char_t buf[40];
    size_t length = 0u;

    OwSuperUnicodeInitialize();
    if (!out || cap == 0u) {
        return false;
    }
    if (stdic_number_format_integer(g_locale, (const char *)0, value, buf,
                                    sizeof(buf) / sizeof(buf[0]),
                                    &length) != STDIC_OK) {
        return false;
    }
    return ow_su_format_cps(buf, length, out, cap);
}

bool OwSuperUnicodeFormatU64(char *out, size_t cap,
                             unsigned long long value) {
    if (value <= 0x7FFFFFFFFFFFFFFFULL) {
        return OwSuperUnicodeFormatI64(out, cap, (long long)value);
    }
    /* SUSICL integer formatting takes long long; values above its range
     * use the same ASCII decimal rendering directly. */
    {
        char reversed[24];
        size_t n = 0u;
        size_t i;

        OwSuperUnicodeInitialize();
        if (!out || cap == 0u) {
            return false;
        }
        while (value != 0u) {
            reversed[n++] = (char)('0' + (value % 10u));
            value /= 10u;
        }
        if (n == 0u) {
            reversed[n++] = '0';
        }
        if (n + 1u > cap) {
            return false;
        }
        for (i = 0u; i < n; i++) {
            out[i] = reversed[n - 1u - i];
        }
        out[n] = '\0';
        return true;
    }
}

/* Non-reentrant normalize scratch (single-CPU kernel façade). */
static sucs_ex_char_t g_norm_cps[256];
static sucs_ex_char_t g_norm_out[256];

bool OwSuperUnicodeNormalizeSutfC(const uint8_t *in, size_t length,
                                  uint8_t *out, size_t cap,
                                  size_t *out_len) {
    size_t offset = 0u;
    size_t count = 0u;
    size_t i;
    size_t written = 0u;

    OwSuperUnicodeInitialize();
    if (!out || !out_len || cap == 0u || (!in && length != 0u)) {
        return false;
    }
    while (offset < length) {
        sucs_char_t cp;
        size_t consumed = ow_su_decode_cp(in + offset, length - offset, &cp);
        if (consumed == 0u || !sucs_is_valid(cp) || count >= 256u) {
            return false;
        }
        g_norm_cps[count++] = (sucs_ex_char_t)cp;
        offset += consumed;
    }
    if (stdic_is_normalized(STDIC_NORM_NFC, g_norm_cps, count)) {
        if (length >= cap) {
            return false;
        }
        for (i = 0u; i < length; i++) {
            out[i] = in[i];
        }
        *out_len = length;
        return true;
    }
    if (stdic_normalize(STDIC_NORM_NFC, g_norm_cps, count, g_norm_out,
                        sizeof(g_norm_out) / sizeof(g_norm_out[0]),
                        &written) != STDIC_OK) {
        return false;
    }
    offset = 0u;
    for (i = 0u; i < written; i++) {
        size_t encoded;
        if (g_norm_out[i] > (sucs_ex_char_t)SUCS_MAX_CODEPOINT) {
            return false;
        }
        encoded = ow_su_encode_cp((sucs_char_t)g_norm_out[i], out + offset,
                                    cap - offset);
        if (encoded == 0u) {
            return false;
        }
        offset += encoded;
    }
    *out_len = offset;
    return true;
}

/* =========================================================================
 * Bounded SUTF text metrics
 * ========================================================================= */

size_t OwSuperUnicodeTextCpLength(const uint8_t *bytes, size_t length) {
    size_t offset = 0u;
    size_t count = 0u;

    OwSuperUnicodeInitialize();
    if (!bytes && length != 0u) {
        return (size_t)-1;
    }
    while (offset < length) {
        sucs_char_t cp;
        size_t consumed = ow_su_decode_cp(bytes + offset, length - offset,
                                            &cp);
        if (consumed == 0u || !sucs_is_valid(cp)) {
            return (size_t)-1;
        }
        offset += consumed;
        count++;
    }
    return count;
}

size_t OwSuperUnicodeTextWidth(const uint8_t *bytes, size_t length) {
    size_t offset = 0u;
    size_t width = 0u;

    OwSuperUnicodeInitialize();
    if (!bytes && length != 0u) {
        return (size_t)-1;
    }
    while (offset < length) {
        sucs_char_t cp;
        size_t consumed = ow_su_decode_cp(bytes + offset, length - offset,
                                            &cp);
        if (consumed == 0u || !sucs_is_valid(cp)) {
            return (size_t)-1;
        }
        width += (size_t)suts_strs_width((uint32_t)cp, false);
        offset += consumed;
    }
    return width;
}

/* Shared decode + boundary computation for cluster/word measurement.
 * Fills the static scratch arrays and *boundary_count segment-start
 * offsets (length included as the end sentinel). */
static bool ow_su_break_boundaries(const uint8_t *bytes, size_t length,
                                   stdic_break_level_t level,
                                   size_t *out_count,
                                   size_t *boundary_count) {
    size_t offset = 0u;
    size_t count = 0u;

    if (!bytes && length != 0u) {
        return false;
    }
    while (offset < length) {
        sucs_char_t cp;
        size_t consumed = ow_su_decode_cp(bytes + offset, length - offset,
                                          &cp);
        if (consumed == 0u || !sucs_is_valid(cp) || count >= 512u) {
            return false;
        }
        g_cluster_byte_offsets[count] = (uint16_t)offset;
        g_cluster_cps[count] = (sucs_ex_char_t)cp;
        count++;
        offset += consumed;
    }
    if (count == 0u) {
        return false;
    }
    g_cluster_byte_offsets[count] = (uint16_t)length;
    if (stdic_break_boundaries((const char *)0, level, g_cluster_cps, count,
                               g_cluster_offsets, count + 1u,
                               boundary_count) != STDIC_OK ||
        *boundary_count == 0u) {
        return false;
    }
    *out_count = count;
    return true;
}

static size_t ow_su_segment_length(const uint8_t *bytes, size_t length,
                                   stdic_break_level_t level, bool last) {
    size_t count = 0u;
    size_t boundary_count = 0u;
    size_t start_cp;
    size_t end_cp;

    OwSuperUnicodeInitialize();
    if (!ow_su_break_boundaries(bytes, length, level, &count,
                                &boundary_count)) {
        /* Fallback: one codepoint, never a partial sequence. */
        if (count == 0u || length == 0u) {
            return 0u;
        }
        return (size_t)(g_cluster_byte_offsets[count] -
                        g_cluster_byte_offsets[last ? count - 1u : 0u]);
    }
    if (last) {
        end_cp = g_cluster_offsets[boundary_count - 1u];
        start_cp = boundary_count >= 2u
                       ? g_cluster_offsets[boundary_count - 2u]
                       : 0u;
    } else {
        start_cp = 0u;
        end_cp = g_cluster_offsets[0];
    }
    if (end_cp > count || start_cp > end_cp) {
        return 0u;
    }
    return (size_t)(g_cluster_byte_offsets[end_cp] -
                    g_cluster_byte_offsets[start_cp]);
}

size_t OwSuperUnicodePrevClusterLength(const uint8_t *bytes, size_t length) {
    return ow_su_segment_length(bytes, length, STDIC_BREAK_GRAPHEME, true);
}

size_t OwSuperUnicodeNextClusterLength(const uint8_t *bytes, size_t length) {
    /* Direct STX feeding (SUAS-021): the editor's forward cluster step
     * drives the STX segmentation state machine codepoint by
     * codepoint and stops at the first boundary it reports, instead of
     * computing the whole break table.  Backward steps keep the SUSCIL
     * boundary table (STX is a forward-only transducer); the two agree
     * because both sit on the same STS grapheme rules. */
    suas_stx_state_t stx;
    size_t offset = 0u;
    size_t count = 0u;
    size_t i;

    OwSuperUnicodeInitialize();
    if (!bytes && length != 0u) {
        return 0u;
    }
    while (offset < length) {
        sucs_char_t cp;
        size_t consumed = ow_su_decode_cp(bytes + offset, length - offset,
                                          &cp);
        if (consumed == 0u || !sucs_is_valid(cp) || count >= 512u) {
            return ow_su_segment_length(bytes, length,
                                        STDIC_BREAK_GRAPHEME, false);
        }
        g_cluster_byte_offsets[count] = (uint16_t)offset;
        g_cluster_cps[count] = (sucs_ex_char_t)cp;
        count++;
        offset += consumed;
    }
    if (count == 0u) {
        return 0u;
    }
    g_cluster_byte_offsets[count] = (uint16_t)length;
    suas_stx_init(&stx);
    for (i = 0u; i < count; i++) {
        bool boundary = suas_stx_feed(&stx, g_cluster_cps[i]);
        /* STS reports the boundary *before* the fed codepoint, so the
         * first cluster is the span [0, i) when feeding cp i breaks. */
        if (boundary && i > 0u) {
            return (size_t)(g_cluster_byte_offsets[i] -
                            g_cluster_byte_offsets[0]);
        }
    }
    return length;
}

size_t OwSuperUnicodePrevSentenceLength(const uint8_t *bytes, size_t length) {
    return ow_su_segment_length(bytes, length, STDIC_BREAK_SENTENCE, true);
}

size_t OwSuperUnicodeNextSentenceLength(const uint8_t *bytes, size_t length) {
    return ow_su_segment_length(bytes, length, STDIC_BREAK_SENTENCE, false);
}

size_t OwSuperUnicodePrevWordLength(const uint8_t *bytes, size_t length) {
    return ow_su_segment_length(bytes, length, STDIC_BREAK_WORD, true);
}

size_t OwSuperUnicodeNextWordLength(const uint8_t *bytes, size_t length) {
    return ow_su_segment_length(bytes, length, STDIC_BREAK_WORD, false);
}

bool OwSuperUnicodeEncodeCp(uint32_t cp, uint8_t *out, size_t cap,
                            size_t *out_len) {
    size_t encoded;

    OwSuperUnicodeInitialize();
    if (!out || !out_len || !sucs_is_valid((sucs_char_t)cp)) {
        return false;
    }
    encoded = ow_su_encode_cp((sucs_char_t)cp, out, cap);
    if (encoded == 0u) {
        return false;
    }
    *out_len = encoded;
    return true;
}

bool OwSuperUnicodeDecodeByte(uint8_t byte, uint32_t *cp) {
    size_t expected;

    OwSuperUnicodeInitialize();
    if (!cp) {
        return false;
    }
    g_input_carry[g_input_carry_len++] = byte;
    expected = ow_su_sutf_expected(g_input_carry[0]);
    if (expected == 0u) {
        g_input_carry_len = 0u;
        return false;
    }
    if (g_input_carry_len < expected) {
        return false;
    }
    {
        sucs_char_t decoded;
        size_t consumed = ow_su_decode_cp(g_input_carry,
                                            g_input_carry_len, &decoded);
        g_input_carry_len = 0u;
        if (consumed == 0u || !sucs_is_valid(decoded)) {
            return false;
        }
        *cp = (uint32_t)decoded;
        return true;
    }
}

void OwSuperUnicodeDecodeReset(void) {
    OwSuperUnicodeInitialize();
    g_input_carry_len = 0u;
}

/* =========================================================================
 * STIM keyboard input (SUAS-019)
 * ========================================================================= */

bool OwSuperUnicodeInputKeyEvent(uint32_t keycode, uint16_t modifiers,
                                 uint8_t action, uint8_t *out, size_t cap,
                                 size_t *out_len) {
    stim_event_t event;
    stim_output_t desc;
    size_t offset = 0u;

    OwSuperUnicodeInitialize();
    if (!g_stim_ready || !out || !out_len || cap == 0u) {
        return false;
    }
    event.keycode = keycode;
    event.modifiers = modifiers;
    event.action = action;
    event.reserved = 0u;
    if (suas_stim_feed(&g_stim_state, &event, out, cap, &desc) != STIM_OK) {
        return false;
    }
    *out_len = desc.len;
    /* SUTR-015 queue carries codepoints, not layout bytes. */
    while (offset < desc.len) {
        sucs_char_t cp;
        size_t consumed = ow_su_decode_cp(out + offset, desc.len - offset,
                                            &cp);
        if (consumed == 0u) {
            break;
        }
        (void)sutr_sie_push(&g_input, (uint32_t)cp);
        offset += consumed;
    }
    return true;
}

/* =========================================================================
 * SCP console state
 * ========================================================================= */

uint64_t OwSuperUnicodeScpDirectiveCount(void) {
    OwSuperUnicodeInitialize();
    return g_scp_directives;
}

uint64_t OwSuperUnicodeScpBancodeDropped(void) {
    OwSuperUnicodeInitialize();
    return g_scp_bancodes_dropped;
}

uint64_t OwSuperUnicodeScpUnsupportedCount(void) {
    OwSuperUnicodeInitialize();
    return g_scp_unsupported;
}

bool OwSuperUnicodeScpBoldActive(void) {
    OwSuperUnicodeInitialize();
    return g_scp_bold;
}

bool OwSuperUnicodeScpItalicActive(void) {
    OwSuperUnicodeInitialize();
    return g_scp_italic;
}

/* =========================================================================
 * STRATA / SUVMP repertoire versioning (SUAS-023)
 * ========================================================================= */

bool OwSuperUnicodeStrataReady(void) {
    OwSuperUnicodeInitialize();
    return g_strata_ready;
}

bool OwSuperUnicodeSucdReady(void) {
    OwSuperUnicodeInitialize();
    return g_sucd_ready;
}

uint64_t OwSuperUnicodeStrataHeadRev(void) {
    OwSuperUnicodeInitialize();
    if (!g_strata_ready) {
        return 0u;
    }
    return (uint64_t)strata_current_rev(&g_strata_repo);
}

const char *OwSuperUnicodeStrataStateName(uint32_t state) {
    return sucs_suvmp_state_name((sucs_suvmp_state_t)state);
}

/* Shared HEAD resolution record; false when no stratum resolution ran
 * (not ready, invalid codepoint, SCP, or scratch capacity exceeded). */
static bool ow_su_resolve_record(uint32_t cp,
                                 sucs_suvmp_resolution_t *resolution) {
    OwSuperUnicodeInitialize();
    if (!g_strata_ready || !sucs_is_valid((sucs_char_t)cp) ||
        (cp >= SUCS_SCP_MIN && cp <= SUCS_SCP_MAX)) {
        return false;
    }
    return strata_resolve_at(&g_strata_repo,
                             strata_current_rev(&g_strata_repo),
                             (sucs_char_t)cp, g_strata_scratch_rules,
                             sizeof(g_strata_scratch_rules) /
                                 sizeof(g_strata_scratch_rules[0]),
                             resolution) == STRATA_OK;
}

bool OwSuperUnicodeResolveCp(uint32_t cp, uint32_t *effective_cp) {
    sucs_suvmp_resolution_t resolution;

    if (!effective_cp) {
        return false;
    }
    *effective_cp = cp;
    if (!ow_su_resolve_record(cp, &resolution)) {
        return true;
    }
    if ((resolution.state == SUCS_SUVMP_STATE_RELOCATED_FROM ||
         resolution.state == SUCS_SUVMP_STATE_MERGED_FROM) &&
        resolution.redirect_cp != SUCS_INVALID_CODEPOINT) {
        *effective_cp = (uint32_t)resolution.redirect_cp;
    }
    return true;
}

bool OwSuperUnicodeCpTextInfo(uint32_t cp, uint32_t *effective_cp,
                              uint32_t *width, uint32_t *state,
                              char *name_buf, size_t name_cap,
                              size_t *name_length) {
    sucs_suvmp_resolution_t resolution;
    size_t i;

    if (!effective_cp || !width || !state || !name_length) {
        return false;
    }
    OwSuperUnicodeInitialize();
    if (!sucs_is_valid((sucs_char_t)cp)) {
        return false;
    }
    *effective_cp = cp;
    *width = (uint32_t)suts_strs_width(cp, false);
    *state = (uint32_t)SUCS_SUVMP_STATE_UNALLOCATED;
    *name_length = 0u;
    if (name_buf && name_cap > 0u) {
        name_buf[0] = '\0';
    }
    if (!ow_su_resolve_record(cp, &resolution)) {
        return true;
    }
    *state = (uint32_t)resolution.state;
    if ((resolution.state == SUCS_SUVMP_STATE_RELOCATED_FROM ||
         resolution.state == SUCS_SUVMP_STATE_MERGED_FROM) &&
        resolution.redirect_cp != SUCS_INVALID_CODEPOINT) {
        *effective_cp = (uint32_t)resolution.redirect_cp;
    }
    if (resolution.name && resolution.name_length != 0u) {
        *name_length = (size_t)resolution.name_length + 1u;
        if (name_buf && name_cap >= *name_length) {
            for (i = 0u; i < (size_t)resolution.name_length; i++) {
                name_buf[i] = resolution.name[i];
            }
            name_buf[resolution.name_length] = '\0';
        }
    }
    return true;
}

bool OwSuperUnicodeStrataAllocate(uint32_t cp, const char *name) {
    static const char message[] = "OpenWindows SUVMP allocation";
    uint16_t name_length = 0u;

    OwSuperUnicodeInitialize();
    if (!g_strata_ready || !sucs_is_valid((sucs_char_t)cp)) {
        return false;
    }
    if (name) {
        while (name[name_length] != '\0') {
            name_length++;
        }
    }
    return ow_su_strata_commit_change(SUCS_SUVMP_ACTION_ALLOCATE, cp, cp, name,
                                      name_length,
                                      SUCS_SUVMP_REASON_VERSIONED_ALLOC,
                                      message,
                                      (uint16_t)(sizeof(message) - 1u));
}

bool OwSuperUnicodeStrataRelocate(uint32_t source_cp, uint32_t target_cp) {
    static const char message[] = "OpenWindows SUVMP relocation";

    OwSuperUnicodeInitialize();
    if (!g_strata_ready || !sucs_is_valid((sucs_char_t)source_cp) ||
        !sucs_is_valid((sucs_char_t)target_cp) || source_cp == target_cp) {
        return false;
    }
    return ow_su_strata_commit_change(SUCS_SUVMP_ACTION_RELOCATE, source_cp,
                                      target_cp, (const char *)0, 0u,
                                      SUCS_SUVMP_REASON_REORGANIZED, message,
                                      (uint16_t)(sizeof(message) - 1u));
}

bool OwSuperUnicodeCharNameAtHead(uint32_t cp, char *out, size_t cap,
                                  size_t *out_len) {
    const char *name = (const char *)0;
    uint16_t name_length = 0u;
    size_t i;

    OwSuperUnicodeInitialize();
    if (!g_strata_ready || !out || cap == 0u ||
        !sucs_is_valid((sucs_char_t)cp)) {
        return false;
    }
    if (strata_name_at(&g_strata_repo, strata_current_rev(&g_strata_repo),
                       (sucs_char_t)cp, g_strata_scratch_rules,
                       sizeof(g_strata_scratch_rules) /
                           sizeof(g_strata_scratch_rules[0]),
                       &name, &name_length) != STRATA_OK ||
        !name) {
        return false;
    }
    if (out_len) {
        *out_len = (size_t)name_length + 1u;
    }
    if ((size_t)name_length + 1u > cap) {
        return false;
    }
    for (i = 0u; i < (size_t)name_length; i++) {
        out[i] = name[i];
    }
    out[name_length] = '\0';
    return true;
}

/* --- STRATA persistence (volume snapshot) ------------------------------- */

#define OW_SU_STRATA_PATH "strata.bin"

bool OwSuperUnicodeStrataPersist(void) {
    size_t need = 0u;
    int rc;
    OW_STATUS status;

    OwSuperUnicodeInitialize();
    if (!g_strata_ready || !OwVfsIsPrimaryMounted()) {
        return false;
    }
    rc = strata_serialize(&g_strata_repo, (unsigned char *)0, 0u, &need);
    if (rc != STRATA_OK && rc != STRATA_ERR_CAPACITY) {
        return false;
    }
    if (need == 0u || need > sizeof(g_strata_snapshot)) {
        return false;
    }
    rc = strata_serialize(&g_strata_repo, g_strata_snapshot,
                          sizeof(g_strata_snapshot), &need);
    if (rc != STRATA_OK) {
        return false;
    }
    (void)OwVfsCreateFile(OW_SU_STRATA_PATH, 0u);
    status = OwVfsWriteFile(OW_SU_STRATA_PATH, g_strata_snapshot,
                            (uint32_t)need);
    return ow_status_success(status);
}

bool OwSuperUnicodeStrataLoad(void) {
    uint32_t got;
    int rc;

    OwSuperUnicodeInitialize();
    if (!g_strata_ready || !OwVfsIsPrimaryMounted()) {
        return false;
    }
    got = OwVfsReadFile(OW_SU_STRATA_PATH, g_strata_snapshot,
                        (uint32_t)sizeof(g_strata_snapshot));
    if (got == 0u) {
        return false;
    }
    rc = strata_deserialize(g_strata_snapshot, got, &g_strata_repo);
    return rc == STRATA_OK;
}

/* --- SUSICL collation ----------------------------------------------------- */

static int ow_su_byte_compare(const uint8_t *a, size_t a_length,
                              const uint8_t *b, size_t b_length) {
    size_t limit = a_length < b_length ? a_length : b_length;
    size_t i;

    for (i = 0u; i < limit; i++) {
        if (a[i] != b[i]) {
            return a[i] < b[i] ? -1 : 1;
        }
    }
    if (a_length == b_length) {
        return 0;
    }
    return a_length < b_length ? -1 : 1;
}

static bool ow_su_decode_cps(const uint8_t *bytes, size_t length,
                             sucs_ex_char_t *out, size_t cap, size_t *count) {
    size_t offset = 0u;
    size_t n = 0u;

    while (offset < length) {
        sucs_char_t cp;
        size_t consumed = ow_su_decode_cp(bytes + offset, length - offset,
                                            &cp);
        if (consumed == 0u || !sucs_is_valid(cp) || n >= cap) {
            return false;
        }
        out[n++] = (sucs_ex_char_t)cp;
        offset += consumed;
    }
    *count = n;
    return true;
}

int OwSuperUnicodeCollateCompare(const uint8_t *a, size_t a_length,
                                 const uint8_t *b, size_t b_length) {
    static sucs_ex_char_t cp_a[256];
    static sucs_ex_char_t cp_b[256];
    size_t count_a = 0u;
    size_t count_b = 0u;
    int result = 0;

    OwSuperUnicodeInitialize();
    if ((!a && a_length != 0u) || (!b && b_length != 0u) ||
        !ow_su_decode_cps(a, a_length, cp_a, 256u, &count_a) ||
        !ow_su_decode_cps(b, b_length, cp_b, 256u, &count_b)) {
        return ow_su_byte_compare(a ? a : (const uint8_t *)"",
                                  a ? a_length : 0u,
                                  b ? b : (const uint8_t *)"",
                                  b ? b_length : 0u);
    }
    if (stdic_collation_compare(g_locale, (const char *)0, cp_a, count_a, cp_b,
                                count_b, &result) != STDIC_OK) {
        return ow_su_byte_compare(a, a_length, b, b_length);
    }
    return result;
}

/* =========================================================================
 * Locale service, property queries, named sequences, regex, set
 * membership, domain labels, STRATA branches, vertical rendering,
 * and the SKTC conformance gate.
 * ========================================================================= */

bool OwSuperUnicodeSetLocale(const char *tag) {
    char canon[32];
    size_t i;

    OwSuperUnicodeInitialize();
    if (!tag || tag[0] == '\0') {
        return false;
    }
    if (stdic_locale_canonicalize(tag, canon, sizeof(canon)) != STDIC_OK ||
        !stdic_locale_is_available(canon)) {
        return false;
    }
    for (i = 0u; i < sizeof(g_locale) - 1u && canon[i] != '\0'; i++) {
        g_locale[i] = canon[i];
    }
    g_locale[i] = '\0';
    return true;
}

const char *OwSuperUnicodeGetLocale(void) {
    OwSuperUnicodeInitialize();
    return g_locale;
}

uint32_t OwSuperUnicodeCpScript(uint32_t cp) {
    OwSuperUnicodeInitialize();
    return (uint32_t)suas_ssp_get_script((sucs_ex_char_t)cp);
}

uint32_t OwSuperUnicodeCpGc(uint32_t cp) {
    sucd_record_t record;

    OwSuperUnicodeInitialize();
    if (!g_sucd_ready || !suas_sucd_get_record(cp, &record)) {
        return 0u; /* SUCD_GC_CN */
    }
    return (uint32_t)record.general_category;
}

bool OwSuperUnicodeResolveNamedSequence(const char *name, uint8_t *out,
                                        size_t cap, size_t *out_len) {
    suas_named_sequence_t seq;
    size_t offset = 0u;
    uint32_t i;

    OwSuperUnicodeInitialize();
    if (!name || !out || !out_len || cap == 0u) {
        return false;
    }
    if (!suas_sncs_resolve_sequence(name, &seq)) {
        return false;
    }
    for (i = 0u; i < (uint32_t)seq.length; i++) {
        size_t encoded;
        if (seq.codepoints[i] > (sucs_ex_char_t)SUCS_MAX_CODEPOINT) {
            return false;
        }
        encoded = ow_su_encode_cp((uint32_t)seq.codepoints[i], out + offset,
                                  cap - offset);
        if (encoded == 0u) {
            return false;
        }
        offset += encoded;
    }
    *out_len = offset;
    return true;
}

bool OwSuperUnicodeRegexTest(const uint8_t *pattern, size_t pattern_length,
                             const uint8_t *text, size_t text_length,
                             bool *matched) {
    static sucs_ex_char_t text_cps[512];
    size_t count = 0u;

    OwSuperUnicodeInitialize();
    if (!matched || !pattern || !text) {
        return false;
    }
    *matched = false;
    if (!ow_su_decode_cps(text, text_length, text_cps,
                         sizeof(text_cps) / sizeof(text_cps[0]), &count)) {
        return false;
    }
    if (stdic_regex_compile((const char *)pattern, pattern_length, 0u,
                            &g_regex) != STDIC_OK) {
        return false;
    }
    *matched = stdic_regex_test(&g_regex, text_cps, count);
    return true;
}

bool OwSuperUnicodeSetContainsText(uint32_t set_id, const uint8_t *text,
                                   size_t text_length, bool *all_inside) {
    static sucs_ex_char_t cps[512];
    size_t count = 0u;
    size_t i;
    const susn_set_descriptor_t *set;

    OwSuperUnicodeInitialize();
    if (!all_inside || !text) {
        return false;
    }
    *all_inside = false;
    set = suts_susn_catalog_find(set_id);
    if (!set || !ow_su_decode_cps(text, text_length, cps,
                                  sizeof(cps) / sizeof(cps[0]), &count)) {
        return false;
    }
    *all_inside = count > 0u;
    for (i = 0u; i < count; i++) {
        if (!suts_susn_contains(set, (uint32_t)cps[i])) {
            *all_inside = false;
            break;
        }
    }
    return true;
}

bool OwSuperUnicodeValidDomainLabel(const uint8_t *bytes, size_t length) {
    static sucs_ex_char_t cps[256];
    static uint32_t stream[256];
    size_t count = 0u;
    size_t i;
    sidn_label_descriptor_t descriptor;
    sidn_status_code_t error;

    OwSuperUnicodeInitialize();
    if (!bytes && length != 0u) {
        return false;
    }
    if (!ow_su_decode_cps(bytes, length, cps,
                         sizeof(cps) / sizeof(cps[0]), &count)) {
        return false;
    }
    for (i = 0u; i < count; i++) {
        stream[i] = (uint32_t)cps[i];
    }
    return suts_sidn_validate_label(stream, count, &descriptor, &error);
}

/* =========================================================================
 * SUSICL date/currency/transliteration, identifier policy, property
 * queries, link scan, and shared paragraph resolution (SUTS-003/005/009,
 * SUAS-006/007/009/016, SUTR-011/013)
 * ========================================================================= */

/* Encode a codepoint array out as SUTF; false when it does not fit or a
 * codepoint is out of range (never a truncated prefix). */
static bool ow_su_cps_to_sutf(const sucs_ex_char_t *cps, size_t count,
                              uint8_t *out, size_t cap, size_t *out_len) {
    size_t offset = 0u;
    size_t i;

    if (!out || !out_len || !cps) {
        return false;
    }
    for (i = 0u; i < count; i++) {
        size_t encoded;
        if (cps[i] > (sucs_ex_char_t)SUCS_MAX_CODEPOINT) {
            return false;
        }
        encoded = ow_su_encode_cp((uint32_t)cps[i], out + offset,
                                  cap - offset);
        if (encoded == 0u) {
            return false;
        }
        offset += encoded;
    }
    *out_len = offset;
    return true;
}

bool OwSuperUnicodeFormatDateTime(const ow_su_datetime_t *value,
                                  uint32_t part, uint32_t style,
                                  uint8_t *out, size_t cap,
                                  size_t *out_len) {
    static sucs_ex_char_t cps[192];
    sldf_datetime_t dt;
    size_t written = 0u;
    stdic_status_t rc;

    OwSuperUnicodeInitialize();
    if (!value || !out_len || style > (uint32_t)OW_SU_STYLE_SHORT) {
        return false;
    }
    dt.year = value->year;
    dt.month = value->month;
    dt.day = value->day;
    dt.hour = value->hour;
    dt.minute = value->minute;
    dt.second = value->second;
    dt.nanosecond = value->nanosecond;
    dt.timezone_offset_minutes = value->tz_offset_minutes;
    if (!stdic_datetime_valid(&dt)) {
        return false;
    }
    if (part == (uint32_t)OW_SU_DATETIME_DATE) {
        rc = stdic_datetime_format_date(g_locale, (stdic_date_style_t)style,
                                        &dt, cps,
                                        sizeof(cps) / sizeof(cps[0]),
                                        &written);
    } else if (part == (uint32_t)OW_SU_DATETIME_TIME) {
        rc = stdic_datetime_format_time(g_locale, (stdic_time_style_t)style,
                                        &dt, cps,
                                        sizeof(cps) / sizeof(cps[0]),
                                        &written);
    } else if (part == (uint32_t)OW_SU_DATETIME_BOTH) {
        rc = stdic_datetime_format_datetime(g_locale,
                                            (stdic_date_style_t)style,
                                            (stdic_time_style_t)style, &dt, cps,
                                            sizeof(cps) / sizeof(cps[0]),
                                            &written);
    } else {
        return false;
    }
    if (rc != STDIC_OK) {
        return false;
    }
    return ow_su_cps_to_sutf(cps, written, out, cap, out_len);
}

bool OwSuperUnicodeFormatCurrency(const char *decimal_value,
                                  const char *currency_code, uint8_t *out,
                                  size_t cap, size_t *out_len) {
    static sucs_ex_char_t cps[128];
    size_t written = 0u;

    OwSuperUnicodeInitialize();
    if (!decimal_value || !currency_code || !out_len) {
        return false;
    }
    if (stdic_number_format_currency(g_locale, (const char *)0,
                                     decimal_value, currency_code, cps,
                                     sizeof(cps) / sizeof(cps[0]),
                                     &written) != STDIC_OK) {
        return false;
    }
    return ow_su_cps_to_sutf(cps, written, out, cap, out_len);
}

/* Letter-fold rules for transliteration (SUSICL mechanism, kernel data):
 * accented Latin letters fold to their base letter(s); Greek letters to
 * their conventional Latin transliteration. */
typedef struct {
    sucs_ex_char_t from;
    sucs_ex_char_t to[2];
    uint8_t to_len;
} ow_su_fold_entry_t;

#define OW_SU_FOLD1(cp, dst) { (cp), { (dst), 0u }, 1u }
#define OW_SU_FOLD2(cp, a, b) { (cp), { (a), (b) }, 2u }
static const ow_su_fold_entry_t g_fold_table[] = {
    OW_SU_FOLD1(0x00C0u, 'A'), OW_SU_FOLD1(0x00C1u, 'A'),
    OW_SU_FOLD1(0x00C2u, 'A'), OW_SU_FOLD1(0x00C3u, 'A'),
    OW_SU_FOLD1(0x00C4u, 'A'), OW_SU_FOLD1(0x00C5u, 'A'),
    OW_SU_FOLD2(0x00C6u, 'A', 'E'), OW_SU_FOLD1(0x00C7u, 'C'),
    OW_SU_FOLD1(0x00C8u, 'E'), OW_SU_FOLD1(0x00C9u, 'E'),
    OW_SU_FOLD1(0x00CAu, 'E'), OW_SU_FOLD1(0x00CBu, 'E'),
    OW_SU_FOLD1(0x00CCu, 'I'), OW_SU_FOLD1(0x00CDu, 'I'),
    OW_SU_FOLD1(0x00CEu, 'I'), OW_SU_FOLD1(0x00CFu, 'I'),
    OW_SU_FOLD1(0x00D0u, 'D'), OW_SU_FOLD1(0x00D1u, 'N'),
    OW_SU_FOLD1(0x00D2u, 'O'), OW_SU_FOLD1(0x00D3u, 'O'),
    OW_SU_FOLD1(0x00D4u, 'O'), OW_SU_FOLD1(0x00D5u, 'O'),
    OW_SU_FOLD1(0x00D6u, 'O'), OW_SU_FOLD1(0x00D8u, 'O'),
    OW_SU_FOLD1(0x00D9u, 'U'), OW_SU_FOLD1(0x00DAu, 'U'),
    OW_SU_FOLD1(0x00DBU, 'U'), OW_SU_FOLD1(0x00DCU, 'U'),
    OW_SU_FOLD1(0x00DDu, 'Y'), OW_SU_FOLD2(0x00DEu, 'T', 'h'),
    OW_SU_FOLD2(0x00DFu, 's', 's'),
    OW_SU_FOLD1(0x00E0u, 'a'), OW_SU_FOLD1(0x00E1u, 'a'),
    OW_SU_FOLD1(0x00E2u, 'a'), OW_SU_FOLD1(0x00E3u, 'a'),
    OW_SU_FOLD1(0x00E4u, 'a'), OW_SU_FOLD1(0x00E5u, 'a'),
    OW_SU_FOLD2(0x00E6u, 'a', 'e'), OW_SU_FOLD1(0x00E7u, 'c'),
    OW_SU_FOLD1(0x00E8u, 'e'), OW_SU_FOLD1(0x00E9u, 'e'),
    OW_SU_FOLD1(0x00EAu, 'e'), OW_SU_FOLD1(0x00EBu, 'e'),
    OW_SU_FOLD1(0x00ECu, 'i'), OW_SU_FOLD1(0x00EDu, 'i'),
    OW_SU_FOLD1(0x00EEu, 'i'), OW_SU_FOLD1(0x00EFu, 'i'),
    OW_SU_FOLD1(0x00F0u, 'd'), OW_SU_FOLD1(0x00F1u, 'n'),
    OW_SU_FOLD1(0x00F2u, 'o'), OW_SU_FOLD1(0x00F3u, 'o'),
    OW_SU_FOLD1(0x00F4u, 'o'), OW_SU_FOLD1(0x00F5u, 'o'),
    OW_SU_FOLD1(0x00F6u, 'o'), OW_SU_FOLD1(0x00F8u, 'o'),
    OW_SU_FOLD1(0x00F9u, 'u'), OW_SU_FOLD1(0x00FAu, 'u'),
    OW_SU_FOLD1(0x00FBu, 'u'), OW_SU_FOLD1(0x00FCu, 'u'),
    OW_SU_FOLD1(0x00FDu, 'y'), OW_SU_FOLD1(0x00FFu, 'y'),
    OW_SU_FOLD2(0x00FEu, 't', 'h'),
    OW_SU_FOLD2(0x0152u, 'O', 'E'), OW_SU_FOLD2(0x0153u, 'o', 'e'),
    OW_SU_FOLD1(0x0160u, 'S'), OW_SU_FOLD1(0x0161u, 's'),
    OW_SU_FOLD1(0x0178u, 'Y'), OW_SU_FOLD1(0x017Du, 'Z'),
    OW_SU_FOLD1(0x017Eu, 'z'), OW_SU_FOLD1(0x0192u, 'f'),
    /* Greek capitals + lowercase basics. */
    OW_SU_FOLD1(0x0391u, 'A'), OW_SU_FOLD1(0x0392u, 'B'),
    OW_SU_FOLD1(0x0395u, 'E'), OW_SU_FOLD1(0x0396u, 'Z'),
    OW_SU_FOLD1(0x0397u, 'H'), OW_SU_FOLD1(0x0399u, 'I'),
    OW_SU_FOLD1(0x039Au, 'K'), OW_SU_FOLD1(0x039Cu, 'M'),
    OW_SU_FOLD1(0x039Du, 'N'), OW_SU_FOLD1(0x039Fu, 'O'),
    OW_SU_FOLD1(0x03A1u, 'P'), OW_SU_FOLD1(0x03A4u, 'T'),
    OW_SU_FOLD1(0x03A5u, 'Y'), OW_SU_FOLD1(0x03A7u, 'X'),
    OW_SU_FOLD1(0x03B1u, 'a'), OW_SU_FOLD1(0x03B2u, 'b'),
    OW_SU_FOLD1(0x03B5u, 'e'), OW_SU_FOLD1(0x03B6u, 'z'),
    OW_SU_FOLD1(0x03B7u, 'i'), OW_SU_FOLD2(0x03B8u, 't', 'h'),
    OW_SU_FOLD1(0x03B9u, 'i'), OW_SU_FOLD1(0x03BAu, 'k'),
    OW_SU_FOLD1(0x03BCu, 'm'), OW_SU_FOLD1(0x03BDu, 'n'),
    OW_SU_FOLD1(0x03BEu, 'x'), OW_SU_FOLD1(0x03BFu, 'o'),
    OW_SU_FOLD1(0x03C0u, 'p'), OW_SU_FOLD1(0x03C1u, 'r'),
    OW_SU_FOLD1(0x03C3u, 's'), OW_SU_FOLD1(0x03C4u, 't'),
    OW_SU_FOLD1(0x03C5u, 'y'), OW_SU_FOLD2(0x03C6u, 'p', 'h'),
    OW_SU_FOLD2(0x03C7u, 'c', 'h'), OW_SU_FOLD2(0x03C8u, 'p', 's'),
    OW_SU_FOLD1(0x03C9u, 'o'),
};
#undef OW_SU_FOLD1
#undef OW_SU_FOLD2

static stdic_translit_rule_t g_fold_rules[sizeof(g_fold_table) /
                                          sizeof(g_fold_table[0])];
static bool g_fold_built;

bool OwSuperUnicodeTransliterateFold(const uint8_t *in, size_t length,
                                     bool reverse, uint8_t *out, size_t cap,
                                     size_t *out_len) {
    static sucs_ex_char_t in_cps[512];
    static sucs_ex_char_t out_cps[1024];
    size_t count = 0u;
    size_t written = 0u;
    size_t i;
    stdic_status_t rc;

    OwSuperUnicodeInitialize();
    if (!in || !out_len) {
        return false;
    }
    if (!g_fold_built) {
        for (i = 0u; i < sizeof(g_fold_table) / sizeof(g_fold_table[0]);
             i++) {
            g_fold_rules[i].from = &g_fold_table[i].from;
            g_fold_rules[i].from_len = 1u;
            g_fold_rules[i].to = g_fold_table[i].to;
            g_fold_rules[i].to_len = g_fold_table[i].to_len;
        }
        g_fold_built = true;
    }
    if (!ow_su_decode_cps(in, length, in_cps,
                         sizeof(in_cps) / sizeof(in_cps[0]), &count)) {
        return false;
    }
    if (reverse) {
        rc = stdic_transliterate_reverse(
            g_fold_rules, sizeof(g_fold_rules) / sizeof(g_fold_rules[0]),
            in_cps, count, out_cps,
            sizeof(out_cps) / sizeof(out_cps[0]), &written);
    } else {
        stdic_translit_options_t opts;
        opts.reverse = false;
        rc = stdic_transliterate(
            g_fold_rules, sizeof(g_fold_rules) / sizeof(g_fold_rules[0]),
            &opts, in_cps, count, out_cps,
            sizeof(out_cps) / sizeof(out_cps[0]), &written);
    }
    if (rc != STDIC_OK) {
        return false;
    }
    return ow_su_cps_to_sutf(out_cps, written, out, cap, out_len);
}

/* SCSS overlay shared by identifier and object-name policy. */
static bool ow_su_scss_overlay(const sucs_ex_char_t *cps, size_t count) {
    size_t i;
    size_t j;

    for (i = 0u; i < count; i++) {
        if (scss_is_restricted(cps[i])) {
            return false;
        }
        for (j = i + 1u; j < count; j++) {
            if (cps[i] != cps[j] &&
                scss_confusable_with(cps[i], cps[j])) {
                return false;
            }
            if (!scss_script_compatible(cps[i], cps[j])) {
                return false;
            }
        }
    }
    return true;
}

bool OwSuperUnicodeValidIdentifier(const uint8_t *bytes, size_t length) {
    static sucs_ex_char_t cps[256];
    size_t count = 0u;
    size_t i;

    OwSuperUnicodeInitialize();
    if (!bytes || length == 0u ||
        !ow_su_decode_cps(bytes, length, cps,
                          sizeof(cps) / sizeof(cps[0]), &count) ||
        count == 0u) {
        return false;
    }
    if (!suas_sis_is_start(cps[0])) {
        return false;
    }
    for (i = 1u; i < count; i++) {
        if (!suas_sis_is_continue(cps[i])) {
            return false;
        }
    }
    return ow_su_scss_overlay(cps, count);
}

bool OwSuperUnicodeScssNameSafe(const uint8_t *bytes, size_t length) {
    static sucs_ex_char_t cps[256];
    size_t count = 0u;

    OwSuperUnicodeInitialize();
    if (!bytes || length == 0u ||
        !ow_su_decode_cps(bytes, length, cps,
                          sizeof(cps) / sizeof(cps[0]), &count)) {
        return false;
    }
    return ow_su_scss_overlay(cps, count);
}

bool OwSuperUnicodeCpIdeographicProps(uint32_t cp, uint16_t *radical,
                                      uint8_t *strokes, uint32_t *flags) {
    suas_glyph_prop_t prop;

    OwSuperUnicodeInitialize();
    if (!suas_sip_get_properties((sucs_ex_char_t)cp, &prop)) {
        return false;
    }
    if (radical) {
        *radical = prop.radical;
    }
    if (strokes) {
        *strokes = prop.strokes;
    }
    if (flags) {
        *flags = (uint32_t)prop.flags;
    }
    return true;
}

bool OwSuperUnicodeCpHieroglyphInfo(uint32_t cp, uint8_t *gardiner_category,
                                    uint8_t *core_class,
                                    uint32_t *kind_flags) {
    uint32_t flags = 0u;

    OwSuperUnicodeInitialize();
    if (!suas_sukemet_is_registered(cp)) {
        return false;
    }
    if (suas_sukemet_is_gardiner(cp)) flags |= OW_SU_HIERO_GARDINER;
    if (suas_sukemet_is_modifier(cp)) flags |= OW_SU_HIERO_MODIFIER;
    if (suas_sukemet_is_enclosure(cp)) flags |= OW_SU_HIERO_ENCLOSURE;
    if (suas_sukemet_is_composite(cp)) flags |= OW_SU_HIERO_COMPOSITE;
    if (suas_sukemet_is_core(cp)) flags |= OW_SU_HIERO_CORE;
    if (suas_sukemet_is_mirrorable(cp)) flags |= OW_SU_HIERO_MIRRORABLE;
    if (suas_sukemet_is_rotatable(cp)) flags |= OW_SU_HIERO_ROTATABLE;
    if (suas_sukemet_is_format_control(cp)) flags |= OW_SU_HIERO_FORMAT_CONTROL;
    if (gardiner_category) {
        *gardiner_category = suas_sukemet_gardiner_category(cp);
    }
    if (core_class) {
        *core_class = suas_sukemet_core_class(cp);
    }
    if (kind_flags) {
        *kind_flags = flags | OW_SU_HIERO_REGISTERED;
    }
    return true;
}

uint32_t OwSuperUnicodeCpColumnUnits(uint32_t cp) {
    OwSuperUnicodeInitialize();
    return (uint32_t)sutr_sueas_column_units(cp);
}

bool OwSuperUnicodeCpPresentation(uint32_t cp, uint32_t *flags) {
    uint32_t out = 0u;

    OwSuperUnicodeInitialize();
    if (!flags) {
        return false;
    }
    if (suts_sueps_is_emoji(cp)) out |= OW_SU_PRES_EMOJI;
    if (suts_sueps_is_emoji_presentation(cp)) {
        out |= OW_SU_PRES_EMOJI_PRESENTATION;
    }
    if (suts_sueps_is_text_default(cp)) out |= OW_SU_PRES_TEXT_DEFAULT;
    if (suts_sueps_is_modifier(cp)) out |= OW_SU_PRES_MODIFIER;
    if (suts_sueps_is_modifier_base(cp)) out |= OW_SU_PRES_MODIFIER_BASE;
    if (suts_sueps_is_component(cp)) out |= OW_SU_PRES_COMPONENT;
    if (suts_sueps_is_extended_pictographic(cp)) {
        out |= OW_SU_PRES_EXT_PICTOGRAPHIC;
    }
    if (suts_sueps_is_regional_indicator(cp)) out |= OW_SU_PRES_REGIONAL;
    if (suts_sueps_is_tag_character(cp)) out |= OW_SU_PRES_TAG;
    *flags = out;
    return true;
}

uint8_t OwSuperUnicodeMongolianForm(uint32_t prev, uint32_t cur,
                                    uint32_t next) {
    OwSuperUnicodeInitialize();
    return sutr_sums_positional_form(prev, cur, next);
}

bool OwSuperUnicodeVariationGlyph(uint32_t base, uint32_t selector,
                                  uint32_t *glyph_index) {
    OwSuperUnicodeInitialize();
    if (!glyph_index) {
        return false;
    }
    return sivd_resolve_variant((sucs_ex_char_t)base,
                                (sucs_ex_char_t)selector, glyph_index);
}

size_t OwSuperUnicodeScanLinks(const uint8_t *bytes, size_t length,
                               ow_su_link_span_t *out, size_t cap) {
    static sucs_ex_char_t cps[512];
    static uint32_t stream[512];
    static suldf_link_span_t spans[32];
    size_t count = 0u;
    size_t found;
    size_t i;

    OwSuperUnicodeInitialize();
    if (!bytes || !out || cap == 0u ||
        !ow_su_decode_cps(bytes, length, cps,
                          sizeof(cps) / sizeof(cps[0]), &count)) {
        return 0u;
    }
    for (i = 0u; i < count; i++) {
        stream[i] = (uint32_t)cps[i];
    }
    found = suts_suldf_scan_stream(stream, count, spans,
                                   sizeof(spans) / sizeof(spans[0]));
    if (found > cap) {
        found = cap;
    }
    for (i = 0u; i < found; i++) {
        out[i].start_cp = (uint32_t)spans[i].start;
        out[i].end_cp = (uint32_t)(spans[i].start + spans[i].length);
        out[i].kind = (uint32_t)spans[i].kind;
    }
    return found;
}

/* Shared paragraph resolution scratch (non-reentrant; single-CPU). */
#define OW_SU_PARA_MAX_ENTRIES 256u
#define OW_SU_PARA_MAX_EXPANDED 768u
static uint32_t g_para_cps[OW_SU_PARA_MAX_EXPANDED];
static int g_para_map[OW_SU_PARA_MAX_EXPANDED];
static suas_sdf_run_t g_para_runs[OW_SU_PARA_MAX_EXPANDED];
static int g_para_visual[OW_SU_PARA_MAX_EXPANDED];
static uint8_t g_para_seen[OW_SU_PARA_MAX_ENTRIES];

bool OwSuperUnicodeResolveParagraphVisual(const uint32_t *cps,
                                          const uint8_t *dirs,
                                          const uint8_t *depths,
                                          size_t count, int *visual,
                                          uint8_t *mirrored,
                                          uint8_t *removed) {
    suas_sdf_para_dir_t para = SUAS_SDF_PARA_AUTO;
    uint8_t para_level = 0u;
    size_t n = 0u;
    size_t i;
    size_t v;
    bool explicit_isolates = false;

    OwSuperUnicodeInitialize();
    if (!cps || !visual || count == 0u || count > OW_SU_PARA_MAX_ENTRIES) {
        return false;
    }
    if (mirrored) {
        for (i = 0u; i < count; i++) mirrored[i] = 0u;
    }
    if (removed) {
        for (i = 0u; i < count; i++) removed[i] = 0u;
    }
    if (dirs && dirs[0] != 0u) {
        if (dirs[0] == (uint8_t)SUAS_DIR_RTL ||
            dirs[0] == (uint8_t)SUAS_DIR_MIRRORED_RTL) {
            para = SUAS_SDF_PARA_RTL;
        } else if (dirs[0] == (uint8_t)SUAS_DIR_LTR ||
                   dirs[0] == (uint8_t)SUAS_DIR_MIRRORED_LTR) {
            para = SUAS_SDF_PARA_LTR;
        }
    }
    if (depths && depths[0] != 0u) {
        for (i = 1u; i < count; i++) {
            if (depths[i] != 0u && depths[i] != depths[0]) {
                explicit_isolates = true;
                break;
            }
        }
    }

    if (explicit_isolates) {
        /* Reconstruct isolate directives from recorded depth changes so
         * the resolver sees the explicit embeddings the stream carried:
         * depth +1 synthesizes LRI/RLI (by the entry's recorded
         * direction), depth -1 synthesizes PDI. */
        uint32_t cur_depth = depths[0];
        for (i = 0u; i < count; i++) {
            uint32_t want = depths[i] != 0u ? depths[i] : cur_depth;
            while (want > cur_depth) {
                bool rtl = dirs && dirs[i] != 0u &&
                           (dirs[i] == (uint8_t)SUAS_DIR_RTL ||
                            dirs[i] == (uint8_t)SUAS_DIR_MIRRORED_RTL);
                if (n >= OW_SU_PARA_MAX_EXPANDED) return false;
                g_para_cps[n] = rtl ? (uint32_t)SUAS_SDF_CP_RLI
                                    : (uint32_t)SUAS_SDF_CP_LRI;
                g_para_map[n] = -1;
                n++;
                cur_depth++;
            }
            while (want < cur_depth) {
                if (n >= OW_SU_PARA_MAX_EXPANDED) return false;
                g_para_cps[n] = (uint32_t)SUAS_SDF_CP_PDI;
                g_para_map[n] = -1;
                n++;
                cur_depth--;
            }
            if (n >= OW_SU_PARA_MAX_EXPANDED) return false;
            g_para_cps[n] = cps[i];
            g_para_map[n] = (int)i;
            n++;
        }
    } else {
        for (i = 0u; i < count; i++) {
            g_para_cps[i] = cps[i];
            g_para_map[i] = (int)i;
        }
        n = count;
    }

    if (suas_sdf_resolve_paragraph(g_para_cps, n, para, g_para_runs,
                                   g_para_visual,
                                   &para_level) != SUAS_SDF_BIDI_OK) {
        return false;
    }
    for (i = 0u; i < count; i++) {
        g_para_seen[i] = 0u;
    }
    v = 0u;
    for (i = 0u; i < n; i++) {
        int entry = g_para_map[g_para_visual[i]];
        if (entry < 0 || (size_t)entry >= count ||
            g_para_seen[entry] != 0u) {
            continue;
        }
        g_para_seen[entry] = 1u;
        visual[v++] = entry;
        if (mirrored) {
            mirrored[entry] = g_para_runs[g_para_visual[i]].mirrored ? 1u : 0u;
        }
        if (removed) {
            removed[entry] = g_para_runs[g_para_visual[i]].removed ? 1u : 0u;
        }
    }
    if (v != count) {
        return false; /* resolver output is not a permutation: refuse */
    }
    /* L2 reverses runs above the paragraph level; odd paragraphs are in
     * paragraph direction and need the whole placement flipped. */
    if ((para_level & 1u) != 0u && count > 1u) {
        size_t lo = 0u;
        size_t hi = count - 1u;
        while (lo < hi) {
            int tmp = visual[lo];
            visual[lo] = visual[hi];
            visual[hi] = tmp;
            lo++;
            hi--;
        }
    }
    return true;
}

static uint16_t ow_su_name_length(const char *name) {
    uint16_t n = 0u;
    while (name && name[n] != '\0') {
        n++;
    }
    return n;
}

bool OwSuperUnicodeStrataBranchCreate(const char *name) {
    int rc;

    OwSuperUnicodeInitialize();
    if (!g_strata_ready || !name || name[0] == '\0') {
        return false;
    }
    rc = strata_branch_create(&g_strata_repo, name, ow_su_name_length(name),
                              STRATA_REV_NONE);
    if (rc != STRATA_OK) {
        return false;
    }
    (void)OwSuperUnicodeStrataPersist();
    return true;
}

bool OwSuperUnicodeStrataCheckoutBranch(const char *name) {
    int rc;

    OwSuperUnicodeInitialize();
    if (!g_strata_ready || !name || name[0] == '\0') {
        return false;
    }
    rc = strata_checkout_branch(&g_strata_repo, name,
                                ow_su_name_length(name));
    if (rc != STRATA_OK) {
        return false;
    }
    (void)OwSuperUnicodeStrataPersist();
    return true;
}

bool OwSuperUnicodeStrataCheckoutRev(uint64_t rev) {
    int rc;

    OwSuperUnicodeInitialize();
    if (!g_strata_ready) {
        return false;
    }
    rc = strata_checkout(&g_strata_repo, (strata_rev_id_t)rev);
    if (rc != STRATA_OK) {
        return false;
    }
    (void)OwSuperUnicodeStrataPersist();
    return true;
}

bool OwSuperUnicodeStrataBranchHead(const char *name, uint64_t *head) {
    strata_rev_id_t rev = STRATA_REV_NONE;

    OwSuperUnicodeInitialize();
    if (!g_strata_ready || !name || !head ||
        strata_branch_head(&g_strata_repo, name, ow_su_name_length(name),
                           &rev) != STRATA_OK) {
        return false;
    }
    *head = (uint64_t)rev;
    return true;
}

uint32_t OwSuperUnicodeStrataRevisionCount(void) {
    OwSuperUnicodeInitialize();
    if (!g_strata_ready) {
        return 0u;
    }
    return (uint32_t)strata_revision_count(&g_strata_repo);
}

bool OwSuperUnicodeStrataMerge(const char *branch,
                               uint32_t *conflict_count) {
    static const char message[] = "OpenWindows kernel branch merge";
    static strata_conflict_t conflicts[16];
    strata_scratch_t scratch;
    size_t total = 0u;
    strata_rev_id_t rev = STRATA_REV_NONE;
    int rc;

    OwSuperUnicodeInitialize();
    if (conflict_count) {
        *conflict_count = 0u;
    }
    if (!g_strata_ready || !branch || branch[0] == '\0') {
        return false;
    }
    scratch.rules = g_strata_scratch_rules;
    scratch.rule_capacity = sizeof(g_strata_scratch_rules) /
                            sizeof(g_strata_scratch_rules[0]);
    scratch.walk = g_strata_walk;
    scratch.walk_capacity = sizeof(g_strata_walk) / sizeof(g_strata_walk[0]);
    rc = strata_merge_ex(&g_strata_repo, branch, ow_su_name_length(branch),
                         SUCS_VERSION_CURRENT, 0u, message,
                         (uint16_t)(sizeof(message) - 1u),
                         "OpenWindows kernel", 18u, &scratch, conflicts,
                         sizeof(conflicts) / sizeof(conflicts[0]), &total,
                         &rev);
    if (rc != STRATA_OK) {
        if (conflict_count) {
            *conflict_count = (uint32_t)total;
        }
        return false;
    }
    (void)OwSuperUnicodeStrataPersist();
    return true;
}

uint64_t OwSuperUnicodeBellCount(void) {
    OwSuperUnicodeInitialize();
    return g_bell_count;
}

int OwSuperUnicodeBidiDepth(void) {
    OwSuperUnicodeInitialize();
    return suas_sdf_depth(&g_sdf_state);
}

uint32_t OwSuperUnicodeBidiDir(void) {
    OwSuperUnicodeInitialize();
    return (uint32_t)suas_sdf_current_dir(&g_sdf_state);
}

/* Vertical flow (SUAS-014): plane columns become vertical lines.  Each
 * cell's glyph is placed by its SUVTL orientation: rotated glyphs turn
 * 90 degrees clockwise in a 16x8 box advancing 8 down the column;
 * upright glyphs stay in an 8x16 box (centered in the 16-wide column)
 * advancing 16. */
bool OwSuperUnicodeRenderPlaneVertical(uint32_t *framebuffer, uint32_t width,
                                       uint32_t height, uint32_t pitch,
                                       uint32_t fg_color, uint32_t bg_color) {
    uint32_t col;
    uint32_t drawn = 0u;

    OwSuperUnicodeInitialize();
    if (!g_font_ready || !framebuffer || width == 0u || height == 0u) {
        return false;
    }
    if (pitch == 0u) {
        pitch = width;
    }
    if (pitch < width) {
        return false;
    }

    for (col = 0u; col < g_plane.cols; col++) {
        uint32_t x0 = col * 16u;
        uint32_t y = 0u;
        uint32_t row;
        size_t entries = 0u;
        size_t v;

        if (x0 >= width) {
            break;
        }
        if (g_plane.rows > OW_SU_RENDER_MAX_COLS) {
            continue;
        }
        /* Collect this column's logical entries, then resolve the column
         * as one paragraph so RTL runs also order visually top-down. */
        for (row = 0u; row < g_plane.rows; row++) {
            const scts_cell_t *cell =
                &g_plane.cells[(size_t)row * (size_t)g_plane.cols + (size_t)col];
            uint32_t codepoint = cell->cp;
            uint32_t effective;
            bool blank = false;

            if (codepoint == SCTS_MARK_CONT) {
                continue;
            }
            if (codepoint == SCTS_MARK_BLANK) {
                codepoint = (uint32_t)' ';
                blank = true;
            }
            effective = codepoint;
            (void)OwSuperUnicodeResolveCp(codepoint, &effective);
            g_row_cps[entries] = effective;
            g_row_blank[entries] = blank ? 1u : 0u;
            g_row_dirs[entries] =
                (uint8_t)((cell->attrs >> OW_SU_DIR_SHIFT) & 7u);
            g_row_depths[entries] =
                (uint8_t)((cell->attrs >> OW_SU_LVL_SHIFT) & 7u);
            entries++;
        }
        while (entries > 0u && g_row_blank[entries - 1u]) {
            entries--;
        }
        if (entries == 0u) {
            continue;
        }
        {
            size_t i;
            /* Same shaping + shared paragraph resolution as horizontal
             * rendering: FVS variants resolve here (Mongolian is the
             * vertical script), isolates come from recorded depths. */
            ow_su_shape_glyph_cps(entries);
            if (!OwSuperUnicodeResolveParagraphVisual(
                    g_row_cps, g_row_dirs, g_row_depths, entries,
                    g_row_visual, g_row_mirrored, g_row_removed)) {
                for (i = 0u; i < entries; i++) {
                    g_row_visual[i] = (int)i;
                    g_row_mirrored[i] = 0u;
                    g_row_removed[i] = 0u;
                }
            }
        }
        for (v = 0u; v < entries; v++) {
            int logical = g_row_visual[v];
            uint32_t glyph_id = 0u;
            const ow_su_font_t *font;
            const uint8_t *bitmap;
            size_t bitmap_size;
            uint16_t orient;
            uint32_t box_w;
            uint32_t box_h;
            uint32_t box_x;
            uint32_t sx;
            uint32_t sy;

            if (logical < 0 || (size_t)logical >= entries ||
                g_row_removed[logical] != 0u ||
                g_row_skip[logical] != 0u) {
                continue;
            }
            orient = suas_suvtl_orientation_of(
                         ow_su_mirrored_cp(g_row_glyph_cps[logical],
                                           g_row_mirrored[logical] != 0u)) &
                     SUVTL_ORIENT_MASK;
            font = ow_su_find_glyph_font(
                ow_su_mirrored_cp(g_row_glyph_cps[logical],
                                  g_row_mirrored[logical] != 0u),
                &glyph_id);
            if (!font) {
                font = &g_fonts[0];
                glyph_id = 0u;
            }
            if (suf_get_boot_bitmap(font->data, font->size, glyph_id, &bitmap,
                                   &bitmap_size) != SUF_OK ||
                bitmap_size != 16u) {
                continue;
            }
            if (orient == SUVTL_ORIENT_R || orient == SUVTL_ORIENT_TR) {
                box_w = 16u;
                box_h = 8u;
                box_x = x0;
            } else {
                box_w = 8u;
                box_h = 16u;
                box_x = x0 + 4u;
            }
            for (sy = 0u; sy < box_h; sy++) {
                for (sx = 0u; sx < box_w; sx++) {
                    uint32_t src_x;
                    uint32_t src_y;
                    uint32_t dx = box_x + sx;
                    uint32_t dy = y + sy;
                    uint32_t pixel = bg_color;

                    if (orient == SUVTL_ORIENT_R || orient == SUVTL_ORIENT_TR) {
                        src_y = 15u - sx;
                        src_x = sy;
                    } else {
                        src_x = sx;
                        src_y = sy;
                    }
                    if ((bitmap[src_y] & (uint8_t)(0x80u >> src_x)) != 0u) {
                        pixel = fg_color;
                    }
                    if (dx < width && dy < height && dx < pitch) {
                        framebuffer[(size_t)dy * pitch + dx] = pixel;
                    }
                }
            }
            y += box_h;
            drawn++;
            if (y >= height) {
                break;
            }
        }
    }
    return drawn != 0u;
}

bool OwSuperUnicodeConformanceGate(void) {
    suas_sktc_report_t report;
    bool ok = true;
    uint8_t buf[8];
    size_t encoded = 0u;
    uint32_t decoded = 0u;
    sucs_ex_char_t ex[1];
    sucd_record_t record;
    uint32_t effective = 0u;

    OwSuperUnicodeInitialize();
    suas_sktc_reset(&report);

    /* SUTF round-trip incl. a native-plane codepoint (SUSCIL codec). */
    encoded = ow_su_encode_cp(0x41u, buf, sizeof(buf));
    ok &= encoded == 1u &&
          ow_su_decode_cp(buf, encoded, &decoded) == 1u && decoded == 0x41u;
    suas_sktc_record(&report, ok);
    encoded = ow_su_encode_cp(0x120000u, buf, sizeof(buf));
    ok &= encoded == 5u &&
          ow_su_decode_cp(buf, encoded, &decoded) == 5u &&
          decoded == 0x120000u;
    suas_sktc_record(&report, ok);
    /* SUCF: ASCII is already canonical. */
    ex[0] = (sucs_ex_char_t)'A';
    ok &= stdic_is_normalized(STDIC_NORM_NFC, ex, 1u);
    suas_sktc_record(&report, ok);
    /* SGW via STRS: 'A' occupies one cell. */
    ok &= suts_strs_width((uint32_t)'A', false) == 1u;
    suas_sktc_record(&report, ok);
    /* SUCD bound and classifying. */
    ok &= g_sucd_ready && suas_sucd_get_record((uint32_t)'A', &record) &&
          record.general_category == SUCD_GC_LU;
    suas_sktc_record(&report, ok);
    /* STRATA resolved identity without rules. */
    ok &= g_strata_ready && OwSuperUnicodeResolveCp((uint32_t)'A',
                                                    &effective) &&
          effective == (uint32_t)'A';
    suas_sktc_record(&report, ok);
    /* STIM layout armed. */
    ok &= g_stim_ready;
    suas_sktc_record(&report, ok);
    /* Registry citations consistent (OKTP profile verification). */
    ok &= OwSuperUnicodeOkTpVerify((const char **)0,
                                   (size_t *)0) == OKTP_OK;
    suas_sktc_record(&report, ok);

    /* --- Widened corpus (SUAS-010/022): every record below is a live
     * consumer path of its subsystem through the façade. --- */
    {
        static const uint32_t rtl_cps[3] = {0x5D0u, 0x5D1u, 0x5D2u};
        static const uint32_t mix_cps[4] = {(uint32_t)'a', 0x5D0u, 0x5D1u,
                                            (uint32_t)'b'};
        static const uint8_t mix_dirs[4] = {1u, 2u, 2u, 1u};
        static const uint8_t mix_depths[4] = {1u, 2u, 2u, 1u};
        /* SDF AUTO pure-RTL paragraph reverses. */
        int vis[8];
        ok &= OwSuperUnicodeResolveParagraphVisual(rtl_cps, (const uint8_t *)0,
                                                   (const uint8_t *)0, 3u,
                                                   vis, (uint8_t *)0,
                                                   (uint8_t *)0) &&
              vis[0] == 2 && vis[1] == 1 && vis[2] == 0;
        suas_sktc_record(&report, ok);
        /* SDF explicit isolate reconstruction: a + RTL{a,b} + b. */
        ok &= OwSuperUnicodeResolveParagraphVisual(mix_cps, mix_dirs,
                                                   mix_depths, 4u, vis,
                                                   (uint8_t *)0,
                                                   (uint8_t *)0) &&
              vis[0] == 0 && vis[1] == 2 && vis[2] == 1 && vis[3] == 3;
        suas_sktc_record(&report, ok);
    }
    {
        /* SUCF: e + combining acute composes under NFC. */
        sucs_ex_char_t in[2] = {(sucs_ex_char_t)'e', (sucs_ex_char_t)0x301u};
        sucs_ex_char_t out[2] = {0u, 0u};
        size_t written = 0u;
        ok &= stdic_normalize(STDIC_NORM_NFC, in, 2u, out, 2u, &written) ==
                  STDIC_OK &&
              written == 1u && out[0] == (sucs_ex_char_t)0xE9u;
        suas_sktc_record(&report, ok);
    }
    /* SUSCIL collation / regex / SIDN / link scan. */
    ok &= OwSuperUnicodeCollateCompare((const uint8_t *)"a", 1u,
                                       (const uint8_t *)"b", 1u) < 0;
    suas_sktc_record(&report, ok);
    {
        bool matched = false;
        ok &= OwSuperUnicodeRegexTest((const uint8_t *)"a.c", 3u,
                                      (const uint8_t *)"abc", 3u, &matched) &&
              matched;
        suas_sktc_record(&report, ok);
    }
    ok &= OwSuperUnicodeValidDomainLabel((const uint8_t *)"gate", 4u);
    suas_sktc_record(&report, ok);
    {
        ow_su_link_span_t spans[4];
        ok &= OwSuperUnicodeScanLinks(
                  (const uint8_t *)"see https://example.com now", 27u, spans,
                  4u) >= 1u;
        suas_sktc_record(&report, ok);
    }
    /* SSP script distinction + SIP/SUKEMET registered samples. */
    ok &= OwSuperUnicodeCpScript(0x5D0u) !=
              OwSuperUnicodeCpScript((uint32_t)'A') &&
          OwSuperUnicodeCpIdeographicProps(0x4E00u, (uint16_t *)0,
                                           (uint8_t *)0, (uint32_t *)0) &&
          OwSuperUnicodeCpHieroglyphInfo(0x13000u, (uint8_t *)0,
                                         (uint8_t *)0, (uint32_t *)0);
    suas_sktc_record(&report, ok);
    /* SCSS skeleton prototype + identifier policy. */
    ok &= scss_resolve_skeleton((sucs_ex_char_t)0x430u) ==
              (sucs_ex_char_t)'a' &&
          OwSuperUnicodeValidIdentifier((const uint8_t *)"abc123", 6u) &&
          OwSuperUnicodeScssNameSafe((const uint8_t *)"file.txt", 8u);
    suas_sktc_record(&report, ok);
    /* SIVD registered pair + SUAMR mark predicate + SUMS form. */
    {
        uint32_t glyph = 0u;
        ok &= OwSuperUnicodeVariationGlyph(0x4E00u, 0xE0102u, &glyph) &&
              suas_suamr_is_mark(0x064Eu) &&
              OwSuperUnicodeMongolianForm(0x1820u, 0x1820u, 0x1820u) !=
                  (uint8_t)SUMS_FORM_ISOLATED;
        suas_sktc_record(&report, ok);
    }
    /* SSRE registry validity inside the gate (SUAS-010). */
    ok &= suas_ssre_is_registered("SUAS-001") &&
          suas_ssre_is_registered("SUTS-012");
    suas_sktc_record(&report, ok);
    /* SUSCH token-stream validation (SUTS-008). */
    {
        static const uint32_t token[3] = {(uint32_t)'a', (uint32_t)'b',
                                          (uint32_t)'c'};
        ok &= suts_susch_validate_token_stream(token, 3u);
        suas_sktc_record(&report, ok);
    }
    /* SCMS manifest admission beyond the SUCD link: the embedded
     * terminal font validates (header + CRC) at gate time. */
    {
        suf_header_t header;
        ok &= suf_validate_header(ow_terminal_font_data,
                                  ow_terminal_font_size, &header) == SUF_OK;
        suas_sktc_record(&report, ok);
    }
    /* SUSCIL date/currency/transliteration live paths. */
    {
        ow_su_datetime_t dt;
        uint8_t bytes[128];
        size_t produced = 0u;
        dt.year = 2026;
        dt.month = 12u;
        dt.day = 16u;
        dt.hour = 12u;
        dt.minute = 0u;
        dt.second = 0u;
        dt.nanosecond = 0u;
        dt.tz_offset_minutes = 0;
        ok &= OwSuperUnicodeFormatDateTime(&dt, OW_SU_DATETIME_DATE,
                                           OW_SU_STYLE_SHORT, bytes,
                                           sizeof(bytes), &produced) &&
              produced > 0u;
        suas_sktc_record(&report, ok);
        produced = 0u;
        ok &= OwSuperUnicodeFormatCurrency("1.5", "USD", bytes,
                                           sizeof(bytes), &produced) &&
              produced > 0u;
        suas_sktc_record(&report, ok);
        produced = 0u;
        ok &= OwSuperUnicodeTransliterateFold(
                  (const uint8_t *)"caf\xC3\xA9", 5u, false, bytes,
                  sizeof(bytes), &produced) &&
              produced == 4u && bytes[3] == (uint8_t)'e';
        suas_sktc_record(&report, ok);
    }
    /* STX-fed next-cluster: "e" + U+0301 is one cluster (3 SUTF bytes). */
    ok &= OwSuperUnicodeNextClusterLength(
              (const uint8_t *)"e\xCC\x81x", 4u) == 3u;
    suas_sktc_record(&report, ok);
    /* SUSN catalog live. */
    ok &= suts_susn_catalog_count() > 0u;
    suas_sktc_record(&report, ok);

    return ok && suas_sktc_complete(&report);
}
