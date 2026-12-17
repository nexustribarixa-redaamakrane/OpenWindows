#ifndef OW_SUPERUNICODE_H
#define OW_SUPERUNICODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../../superunicode/include/sutr/sutr_sie.h"
#include "../../superunicode/include/sutr/sutr_sim.h"
#include "../../superunicode/include/sutr/sutr_skc.h"
#include "../../superunicode/include/sutr/sutr_oktp.h"
#include "../../superunicode/include/suts/suts_scts.h"
#include "../../superunicode/include/suts/suts_scte.h"

void OwSuperUnicodeInitialize(void);
bool OwSuperUnicodeInputPush(uint32_t event);
bool OwSuperUnicodeInputPop(uint32_t *event);
bool OwSuperUnicodeMessageSend(const void *data, size_t length);
bool OwSuperUnicodeMessageReceive(void *data, size_t capacity, size_t *length);
bool OwSuperUnicodeConsoleWrite(const char *text, size_t length);
bool OwSuperUnicodeValidateSutf(const uint8_t *bytes, size_t length);
bool OwSuperUnicodeFontReady(void);
const uint8_t *OwSuperUnicodeFontGlyph(uint32_t codepoint);
const sutr_skc_buffer_t *OwSuperUnicodeConsoleBuffer(void);
bool OwSuperUnicodeRenderSutf(const uint8_t *bytes, size_t length);
const scts_plane_t *OwSuperUnicodeTextPlane(void);

/* Rasterize the live SCTS text plane through the embedded SUF boot bitmap.
 *
 * framebuffer is a 32bpp XRGB pixel buffer with `pitch` pixels per row.  Cells
 * whose codepoint has no cmap entry render with the font's notdef/fallback
 * glyph (glyph 0).  Returns true when at least one 8x16 cell was drawn. */
bool OwSuperUnicodeRenderPlane(uint32_t *framebuffer, uint32_t width,
                               uint32_t height, uint32_t pitch,
                               uint32_t fg_color, uint32_t bg_color);

/* =========================================================================
 * SUTR-014 OKTP - OpenWindows Kernel Text Integration Profile
 *
 * The OKTP is the informative, machine-readable adoption profile for the
 * OpenWindows kernel's SuperUnicode integration.  It reports the adoption
 * matrix, the cumulative KT levels (KT-0 encoding, KT-1 bounded text,
 * KT-2 conformant console), the observed gaps, and the verification gates.
 * All calls are zero-allocation and freestanding.
 * ========================================================================= */

const char *OwSuperUnicodeOkTpVersion(void);

const char *OwSuperUnicodeOkTpStatusName(oktp_status_t st);
const char *OwSuperUnicodeOkTpAdoptionName(oktp_adoption_t a);
const char *OwSuperUnicodeOkTpAdoptionMeaning(oktp_adoption_t a);
const char *OwSuperUnicodeOkTpTierName(oktp_tier_t t);
const char *OwSuperUnicodeOkTpTierMeaning(oktp_tier_t t);
const char *OwSuperUnicodeOkTpLevelName(oktp_level_id_t l);

/* Matrix introspection */
size_t OwSuperUnicodeOkTpMatrixCount(void);
const oktp_matrix_entry_t *OwSuperUnicodeOkTpMatrixAt(size_t index);
const oktp_matrix_entry_t *OwSuperUnicodeOkTpMatrixFind(const char *subsystem);
bool OwSuperUnicodeOkTpEntryCites(const oktp_matrix_entry_t *entry,
                                  const char *doc_id);
size_t OwSuperUnicodeOkTpMatrixDocCount(const char *doc_id);

/* Levels */
const oktp_level_t *OwSuperUnicodeOkTpLevel(oktp_level_id_t level);
const oktp_level_t *OwSuperUnicodeOkTpLevelFind(const char *id);
bool OwSuperUnicodeOkTpLevelMet(oktp_level_id_t level);

/* Gaps */
size_t OwSuperUnicodeOkTpGapCount(void);
const oktp_gap_t *OwSuperUnicodeOkTpGapAt(size_t index);
const oktp_gap_t *OwSuperUnicodeOkTpGapFind(const char *id);

/* Gates */
size_t OwSuperUnicodeOkTpGateCount(void);
const oktp_gate_t *OwSuperUnicodeOkTpGateAt(size_t index);
const oktp_gate_t *OwSuperUnicodeOkTpGateFind(const char *id);

/* Verification */
oktp_status_t OwSuperUnicodeOkTpCheckCitation(const char *doc_id);
oktp_status_t OwSuperUnicodeOkTpVerify(const char **out_doc,
                                       size_t *out_index);

/* =========================================================================
 * SuperUnicode is OpenWindows' encoding standard -- not a companion to
 * Unicode.  Kernel text is SUCS codepoints carried in SUTF (1-6 bytes,
 * including the native 5/6-byte planes above 0x10FFFF), measured by SGW
 * (SUAS-002), segmented by STS (SUAS-006), normalized by SUCF (SUAS-004),
 * admitted by SKTO (SUAS-018), input through STIM (SUAS-019), styled by
 * SCP directives, rendered from SUF fonts, formatted by SUSICL
 * (SUStdIClib, the ICU counterpart), and versioned by STRATA/SUVMP
 * (SUAS-023) instead of any stability freeze.  The declarations below are
 * the kernel façade for those engines; callers must not reach into the
 * sibling repository directly.
 * ========================================================================= */

/* --- SUSICL (SUStdIClib) services -------------------------------------- */

const char *OwSuperUnicodeStdicVersion(void);

/* Decimal formatting through SUSICL/SLDF (root locale, no grouping
 * separators in kernel output).  Writes a NUL-terminated ASCII decimal
 * string; false when the buffer cannot hold it or SUSICL fails, in which
 * case the caller falls back to hand-rolled conversion.  Hex formatting
 * stays hand-rolled: SUSICL (like ICU) has no hexadecimal presentation. */
bool OwSuperUnicodeFormatI64(char *out, size_t cap, long long value);
bool OwSuperUnicodeFormatU64(char *out, size_t cap,
                             unsigned long long value);

/* SUCF-C (NFC) normalization of a bounded SUTF byte string through
 * SUSICL.  Writes the normalized SUTF bytes (not NUL-terminated);
 * *out_len receives the byte count.  False on malformed SUTF, invalid
 * codepoints (trap/sentinel), or insufficient capacity -- never a
 * truncated prefix.  Input already in SUCF-C is copied byte-exact. */
bool OwSuperUnicodeNormalizeSutfC(const uint8_t *in, size_t length,
                                  uint8_t *out, size_t cap,
                                  size_t *out_len);

/* --- Bounded SUTF text metrics (shell editor + diagnostics) ------------- */

/* SUCS codepoint count; (size_t)-1 on malformed SUTF. */
size_t OwSuperUnicodeTextCpLength(const uint8_t *bytes, size_t length);

/* Display width in grid cells (SGW over the decoded codepoints, zero
 * for combining/control/SCP); (size_t)-1 on malformed SUTF. */
size_t OwSuperUnicodeTextWidth(const uint8_t *bytes, size_t length);

/* Byte length of the last grapheme cluster (SUSICL break over STS);
 * 0 when the text is empty or malformed.  Backspace deletes a cluster,
 * never a partial SUTF sequence. */
size_t OwSuperUnicodePrevClusterLength(const uint8_t *bytes, size_t length);
size_t OwSuperUnicodeNextClusterLength(const uint8_t *bytes, size_t length);
size_t OwSuperUnicodePrevWordLength(const uint8_t *bytes, size_t length);
size_t OwSuperUnicodeNextWordLength(const uint8_t *bytes, size_t length);

/* Encode one SUCS codepoint as SUTF; false for trap/sentinel or when
 * the buffer is too small. */
bool OwSuperUnicodeEncodeCp(uint32_t cp, uint8_t *out, size_t cap,
                            size_t *out_len);

/* Stateful SUTF-8 stream decoder for byte-at-a-time sources (UART):
 * feed each byte; returns true exactly when a codepoint completed into
 * *cp.  Malformed sequences are dropped whole and decoding resyncs at
 * the next lead byte.  OwSuperUnicodeDecodeReset() abandons a partial
 * sequence. */
bool OwSuperUnicodeDecodeByte(uint8_t byte, uint32_t *cp);
void OwSuperUnicodeDecodeReset(void);

/* --- STIM keyboard input (SUAS-019) ------------------------------------- */

/* Resolve one physical key event (keycode = PS/2 set-1 make code,
 * modifiers = OW_KBD_MOD_* bits, action = OW_KBD_ACT_*) through the
 * kernel STIM layout into bounded SUTF bytes.  Emitted codepoints are
 * also pushed to the SUTR-015 input queue.  *out_len receives the byte
 * count (0 for releases, modifiers, and unmapped keys). */
bool OwSuperUnicodeInputKeyEvent(uint32_t keycode, uint16_t modifiers,
                                 uint8_t action, uint8_t *out, size_t cap,
                                 size_t *out_len);

/* --- SCP inline formatting state (console) ------------------------------ */

uint64_t OwSuperUnicodeScpDirectiveCount(void);
uint64_t OwSuperUnicodeScpBancodeDropped(void);
uint64_t OwSuperUnicodeScpUnsupportedCount(void);
bool OwSuperUnicodeScpBoldActive(void);
bool OwSuperUnicodeScpItalicActive(void);

/* --- SUF font service ----------------------------------------------------- */

/* Register an additional SUF font image (caller-owned bytes, must
 * outlive the kernel).  Fonts are consulted in registration order; the
 * embedded terminal font is registered at initialization.  Only fonts
 * with an 8x16 1bpp boot bitmap are accepted. */
bool OwSuperUnicodeFontRegister(const uint8_t *data, size_t size);
size_t OwSuperUnicodeFontCount(void);

/* Like OwSuperUnicodeRenderPlane, but each cell is drawn with its own
 * SCTS attributes (fg/bg nibbles) through the 16-color VGA palette --
 * this is where SCP bold/reset styling becomes visible. */
bool OwSuperUnicodeRenderPlaneStyled(uint32_t *framebuffer, uint32_t width,
                                     uint32_t height, uint32_t pitch);

/* Render one font glyph (any SUCS codepoint, including SCP control
 * pictures) directly to an RGBA framebuffer at pixel position (px,py).
 * This bypasses the SCTS text-cell plane (which rejects SCP as cell
 * content by contract) so diagnostic/control glyphs can still be shown. */
bool OwSuperUnicodeRenderGlyphToFb(uint32_t cp, uint32_t *framebuffer,
                                   uint32_t width, uint32_t height,
                                   uint32_t pitch, uint32_t px, uint32_t py,
                                   uint32_t fg, uint32_t bg);

/* --- STRATA / SUVMP repertoire versioning (SUAS-023) -------------------- */

bool OwSuperUnicodeStrataReady(void);

/* SUCD character-database image loaded+verified (bound) at
 * initialization (embedded assets/sucd.bin via tools/gen_sucd.py). */
bool OwSuperUnicodeSucdReady(void);
uint64_t OwSuperUnicodeStrataHeadRev(void);
const char *OwSuperUnicodeStrataStateName(uint32_t state);

/* Resolve a codepoint at the current stratum (HEAD).  *effective_cp
 * receives the codepoint text denotes now: the input itself unless an
 * SUVMP relocate/merge rule redirects it.  SCP and invalid codepoints
 * are never redirected.  Returns false only on a NULL out-pointer;
 * resolution failures fall back to identity so display never depends on
 * repo capacity. */
bool OwSuperUnicodeResolveCp(uint32_t cp, uint32_t *effective_cp);

/* One-shot codepoint text query at HEAD for the userspace SUSICL surface:
 * effective codepoint, SGW width, SUVMP state (numeric
 * sucs_suvmp_state_t), and the effective name (copied when it fits;
 * *name_length always receives the full length including the NUL).
 * False only for invalid codepoints (trap/sentinel/out-of-range). */
bool OwSuperUnicodeCpTextInfo(uint32_t cp, uint32_t *effective_cp,
                              uint32_t *width, uint32_t *state,
                              char *name_buf, size_t name_cap,
                              size_t *name_length);

/* Stage and commit a versioned allocation / relocation on HEAD at
 * SuperUnicode version 0.1.0 (the current release).  These are the
 * SUVMP operations the kernel config layer will drive once stratum
 * persistence is mounted; they exist so allocation policy is never
 * edited into the repertoire tables directly. */
bool OwSuperUnicodeStrataAllocate(uint32_t cp, const char *name);
bool OwSuperUnicodeStrataRelocate(uint32_t source_cp, uint32_t target_cp);

/* Effective character name at HEAD, copied NUL-terminated into out.
 * False when the codepoint has no name at HEAD or it does not fit
 * (*out_len then receives the required length including the NUL). */
bool OwSuperUnicodeCharNameAtHead(uint32_t cp, char *out, size_t cap,
                                  size_t *out_len);

/* STRATA persistence: snapshot the repository (strata_persist format)
 * to the primary volume as "strata.bin" (root catalog), and restore it.
 * Persist runs automatically after every façade commit when the volume
 * is mounted; Load is called by boot after VFS mount.  Both are silent
 * no-ops (false) before the primary volume is mounted. */
bool OwSuperUnicodeStrataPersist(void);
bool OwSuperUnicodeStrataLoad(void);

/* SUSICL collation compare of two bounded SUTF byte strings (root
 * locale): <0, 0, >0.  Malformed input falls back to byte order. */
int OwSuperUnicodeCollateCompare(const uint8_t *a, size_t a_length,
                                 const uint8_t *b, size_t b_length);

/* Bind a 32bpp linear framebuffer as the physical console sink: dirty
 * SCTS rows are rendered through the SUF font chain (styled) after
 * every console feed.  Without a binding, rendering stays available
 * on demand via OwSuperUnicodeRenderPlane[Styled] and the VGA text
 * mirror is the lossy L0 sink. */
void OwSuperUnicodeBindFramebuffer(uint32_t *framebuffer, uint32_t width,
                                   uint32_t height, uint32_t pitch);
bool OwSuperUnicodeFramebufferBound(void);

/* --- Locale service (SLDF/SUSICL) ---------------------------------------- */

/* Kernel default locale for SUSCIL formatting/collation.  SetLocale
 * canonicalizes and requires the tag to be available in SLDF data. */
bool OwSuperUnicodeSetLocale(const char *tag);
const char *OwSuperUnicodeGetLocale(void);

/* --- Codepoint property queries ------------------------------------------ */

uint32_t OwSuperUnicodeCpScript(uint32_t cp); /* SSP script id */
uint32_t OwSuperUnicodeCpGc(uint32_t cp);     /* SUCD general category */

bool OwSuperUnicodeResolveNamedSequence(const char *name, uint8_t *out,
                                        size_t cap, size_t *out_len);
bool OwSuperUnicodeRegexTest(const uint8_t *pattern, size_t pattern_length,
                             const uint8_t *text, size_t text_length,
                             bool *matched);
bool OwSuperUnicodeSetContainsText(uint32_t set_id, const uint8_t *text,
                                   size_t text_length, bool *all_inside);
bool OwSuperUnicodeValidDomainLabel(const uint8_t *bytes, size_t length);

/* --- SUSICL date / currency / transliteration (SUTS-003) ----------------- */

/* Broken-down local time for SUSCIL datetime formatting (SLDF). */
typedef struct _OW_SU_DATETIME {
    int32_t year;
    uint8_t month;    /* 1..12 */
    uint8_t day;      /* 1..31 */
    uint8_t hour;     /* 0..23 */
    uint8_t minute;   /* 0..59 */
    uint8_t second;   /* 0..59 */
    uint32_t nanosecond;
    int32_t tz_offset_minutes;
} ow_su_datetime_t;

#define OW_SU_DATETIME_BOTH 0u
#define OW_SU_DATETIME_DATE 1u
#define OW_SU_DATETIME_TIME 2u
#define OW_SU_STYLE_FULL    0u
#define OW_SU_STYLE_LONG    1u
#define OW_SU_STYLE_MEDIUM  2u
#define OW_SU_STYLE_SHORT   3u

/* Format a broken-down datetime in the kernel locale through SUSCIL
 * (SLDF date/time patterns).  Output is SUTF bytes (not terminated);
 * *out_len receives the full length.  False on invalid fields, SUSCIL
 * failure, or insufficient capacity. */
bool OwSuperUnicodeFormatDateTime(const ow_su_datetime_t *value,
                                  uint32_t part, uint32_t style,
                                  uint8_t *out, size_t cap,
                                  size_t *out_len);

/* Format an ASCII decimal literal as currency in the kernel locale
 * (e.g. "1234.5", "USD") through SUSCIL.  Output is SUTF bytes. */
bool OwSuperUnicodeFormatCurrency(const char *decimal_value,
                                  const char *currency_code, uint8_t *out,
                                  size_t cap, size_t *out_len);

/* Fold text to its base-script form through SUSCIL transliteration
 * rules (Latin-1/Greek letter folds: 'é' -> 'e', 'ß' -> 'ss').  With
 * reverse=true the rules apply backwards.  Output is SUTF bytes. */
bool OwSuperUnicodeTransliterateFold(const uint8_t *in, size_t length,
                                     bool reverse, uint8_t *out, size_t cap,
                                     size_t *out_len);

/* --- Sentence segmentation (SUAS-006 via SUSCIL) ------------------------- */

/* Byte length of the last/next sentence segment; 0 when empty/malformed.
 * Ctrl+Up/Down in the shell editor move by sentences. */
size_t OwSuperUnicodePrevSentenceLength(const uint8_t *bytes, size_t length);
size_t OwSuperUnicodeNextSentenceLength(const uint8_t *bytes, size_t length);

/* --- Identifier / object-name security policy (SUAS-007, SUTS-005) ------- */

/* SIS identifier structure (XID start/continue) plus the SCSS overlay:
 * no restricted codepoint, no two distinct codepoints confusable with
 * each other, no script-incompatible mixing. */
bool OwSuperUnicodeValidIdentifier(const uint8_t *bytes, size_t length);

/* SCSS overlay alone for SKTO object names (file/port names legitimately
 * contain '.', '-', '_' and leading digits that SIS structure forbids):
 * restricted codepoints, intra-name confusables and script-boundary
 * mixing are refused; everything else SKTO admits passes. */
bool OwSuperUnicodeScssNameSafe(const uint8_t *bytes, size_t length);

/* --- Codepoint property queries (SUAS-009/016/017, SUTS-004/007, SUTR-11) - */

bool OwSuperUnicodeCpIdeographicProps(uint32_t cp, uint16_t *radical,
                                      uint8_t *strokes, uint32_t *flags);
bool OwSuperUnicodeCpHieroglyphInfo(uint32_t cp, uint8_t *gardiner_category,
                                    uint8_t *core_class,
                                    uint32_t *kind_flags);
#define OW_SU_HIERO_REGISTERED    (1u << 0)
#define OW_SU_HIERO_GARDINER      (1u << 1)
#define OW_SU_HIERO_MODIFIER      (1u << 2)
#define OW_SU_HIERO_ENCLOSURE     (1u << 3)
#define OW_SU_HIERO_COMPOSITE     (1u << 4)
#define OW_SU_HIERO_CORE          (1u << 5)
#define OW_SU_HIERO_MIRRORABLE    (1u << 6)
#define OW_SU_HIERO_ROTATABLE     (1u << 7)
#define OW_SU_HIERO_FORMAT_CONTROL (1u << 8)

/* East Asian column units (SUTR-013 spacing): 1 or 2. */
uint32_t OwSuperUnicodeCpColumnUnits(uint32_t cp);

/* Emoji/presentation flags (SUTS-007): paired with the predicates below. */
#define OW_SU_PRES_EMOJI              (1u << 0)
#define OW_SU_PRES_EMOJI_PRESENTATION (1u << 1)
#define OW_SU_PRES_TEXT_DEFAULT       (1u << 2)
#define OW_SU_PRES_MODIFIER           (1u << 3)
#define OW_SU_PRES_MODIFIER_BASE      (1u << 4)
#define OW_SU_PRES_COMPONENT          (1u << 5)
#define OW_SU_PRES_EXT_PICTOGRAPHIC   (1u << 6)
#define OW_SU_PRES_REGIONAL           (1u << 7)
#define OW_SU_PRES_TAG                (1u << 8)
bool OwSuperUnicodeCpPresentation(uint32_t cp, uint32_t *flags);

/* Mongolian positional form (SUTR-011 SUMS): isolated/initial/medial/final
 * for `cur` between its neighbours; SUMS form constants are passed
 * through unchanged. */
uint8_t OwSuperUnicodeMongolianForm(uint32_t prev, uint32_t cur,
                                    uint32_t next);

/* SIVD variation resolution (SUTS-004): font-bundle glyph index for a
 * base + variation-selector pair, or false when unregistered. */
bool OwSuperUnicodeVariationGlyph(uint32_t base, uint32_t selector,
                                  uint32_t *glyph_index);

/* --- Link detection (SUTS-009 SULDF) -------------------------------------- */

typedef struct _OW_SU_LINK_SPAN {
    uint32_t start_cp;  /* first codepoint of the link  */
    uint32_t end_cp;    /* one past the last codepoint  */
    uint32_t kind;      /* suldf_link_kind_t passthrough */
} ow_su_link_span_t;

/* Scan SUTF text for links (SULDF).  Writes up to `cap` spans; returns
 * the number written (0 on malformed SUTF). */
size_t OwSuperUnicodeScanLinks(const uint8_t *bytes, size_t length,
                               ow_su_link_span_t *out, size_t cap);

/* --- STRATA merge (SUAS-023) ---------------------------------------------- */

/* Merge a branch into the current HEAD.  On conflict returns false and
 * *conflict_count (when non-NULL) receives the conflict total; stage one
 * resolution per conflicted codepoint, then retry, to converge. */
bool OwSuperUnicodeStrataMerge(const char *branch, uint32_t *conflict_count);

/* --- Shared paragraph visual resolution (SUAS-001) ------------------------ */

/* Resolve one paragraph (logical-order codepoints with optional per-entry
 * SDF isolate direction/depth recording) to visual order.  `dirs` holds
 * suas_dir_type_t values, `depths` the isolate depths (1 = root); either
 * may be NULL for AUTO resolution.  When depths vary, isolate directives
 * are reconstructed between entries so explicit embeddings inside the
 * paragraph resolve through the upstream L1/L2 model.  visual[i] (when
 * non-NULL) receives, per output slot, the logical entry index to draw;
 * mirrored/removed (when non-NULL) receive per-logical-entry flags.
 * False on failure -- callers fall back to logical order. */
bool OwSuperUnicodeResolveParagraphVisual(const uint32_t *cps,
                                          const uint8_t *dirs,
                                          const uint8_t *depths,
                                          size_t count, int *visual,
                                          uint8_t *mirrored,
                                          uint8_t *removed);

/* --- STRATA branches ------------------------------------------------------ */

bool OwSuperUnicodeStrataBranchCreate(const char *name);
bool OwSuperUnicodeStrataCheckoutBranch(const char *name);
bool OwSuperUnicodeStrataCheckoutRev(uint64_t rev);
bool OwSuperUnicodeStrataBranchHead(const char *name, uint64_t *head);
uint32_t OwSuperUnicodeStrataRevisionCount(void);

/* --- Console extras -------------------------------------------------------- */

uint64_t OwSuperUnicodeBellCount(void);
int OwSuperUnicodeBidiDepth(void);   /* SDF isolate depth (root = 1) */
uint32_t OwSuperUnicodeBidiDir(void); /* SUAS_DIR_* at the current isolate */

/* Vertical-flow rendering (SUVTL orientations): plane columns become
 * vertical lines; rotated glyphs draw rotated 90 degrees clockwise. */
bool OwSuperUnicodeRenderPlaneVertical(uint32_t *framebuffer, uint32_t width,
                                       uint32_t height, uint32_t pitch,
                                       uint32_t fg_color, uint32_t bg_color);

/* --- Boot conformance gate (SKTC) ------------------------------------------ */

/* Mandatory SuperUnicode conformance checks recorded through SKTC:
 * SUTF round-trips (incl. native plane), SUCF quick check, SGW width,
 * SUCD record for 'A', STRATA resolution, STIM readiness, OKTP verify.
 * True only when every check and the SKTC completion pass. */
bool OwSuperUnicodeConformanceGate(void);

#endif
