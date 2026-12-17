# OpenWindows SuperUnicode Adoption Matrix

This matrix is the implementation record for the OpenWindows reference
kernel. “Partial” means that the SuperUnicode reference implementation is
compiled and at least one OpenWindows path uses the relevant API, but the
document's complete data corpus, userspace surface, or runtime evidence is
not yet complete. It is not a compliance claim.

SuperUnicode is OpenWindows' encoding standard, not a companion to
Unicode: kernel text is SUCS codepoints in SUTF (1–6 bytes, native
5/6-byte planes included), measured by SGW, segmented by STS,
normalized by SUCF at name ingress, input through STIM, styled by SCP
directives, rendered from SUF fonts, formatted by SUSICL (the
SuperUnicode ICU counterpart), and versioned by STRATA/SUVMP instead
of any stability freeze. There is no Unicode text path in the kernel.

## SUAS standards

| ID | Title | OpenWindows implementation and integration | Evidence | Status | Remaining work |
|---|---|---|---|---|---|
| SUAS-001 | Structural Directional Framing (SDF) | `superunicode/src/suas/suas_sdf.c`; SDF SCP directives drive the console isolate stack in `lib/ow_superunicode.c` (`OwSuperUnicodeBidiDepth/Dir`); paragraph visual resolution is centralized in `OwSuperUnicodeResolveParagraphVisual()` (AUTO or recorded base direction, L2 order, odd-paragraph flip, mirroring, and explicit isolate directives reconstructed from per-entry depth changes recorded in spare SCTS attr bits for dir/depth). The framebuffer renderer resolves each row as a paragraph, the vertical renderer resolves each column, and the HAL VGA mirror line-buffers entries (cp + attr + dir/depth) and flushes through the same resolver (`OwHalVgaFlushLine`, flushing before `\r`/`\n`/`\b`/`\t`), so Hebrew/Arabic runs display in visual order on every surface, including explicit embeddings | SuperUnicode SDF tests; hosttest SDF push/RTL/pop + pure-RTL and mixed-direction pixel checks + explicit-isolate depth/dir assertions; `make qemu` boot (mirror flush path exercised by every log line) | Partial | Full UBA character classes beyond the isolate model (NSM/AN/EN resolution) are outside SDF's scope; no further SDF consumer is missing in the kernel |
| SUAS-002 | System Glyph Width (SGW) | `suas_sgw.c` via STRS (`suts_strs_width` in `OwSuperUnicodeTextWidth()`/CpTextInfo); SCTS plane width path; shell erase/motion widths; HAL VGA mirror cell count | SGW/SCTS tests; hosttest text-metric checks | Partial | Full font/grid profile |
| SUAS-003 | System Boundary and Line Break Rules (SBR) | `suas_sbr.c`; SCTS wrapping; SUSICL break iterator drives shell word motion (Ctrl+Left/Right, ANSI word keys) and sentence motion (Ctrl+Up/Down), with Up/Down line-history recall in the editor | SBR/SCTS tests; hosttest word-length checks | Partial | Dedicated line-break opportunities in the editor beyond wrapping |
| SUAS-004 | SuperUnicode Canonical Forms (SUCF) | `suas_sucf.c`; SUCF-C normalization applied in the SKTO adapter (`kapi/ow_skto_name.c` via `OwSuperUnicodeNormalizeSutfC()`/SUSICL NFC) so equivalent name spellings admit identically; userspace normalization via `OW_SYS_SU_TEXT_BUFFER` OP_NORMALIZE | SUCF tests; hosttest decomposed→composed SKTO cases + buffer-op normalize check | Partial | Console display deliberately preserves STS clusters instead of normalizing |
| SUAS-005 | System Script Property (SSP) | `suas_ssp.c`; script queries via `OwSuperUnicodeCpScript()`; script-based font routing in the SUF font chain (each registered font's distinct SSP scripts computed at registration; lookup prefers a covering font whose repertoire includes the codepoint's script, then registration order, then the SISR fallback target); SUCD records carry the SSP script id per codepoint | SSP tests; hosttest script-distinction and script-routed font-chain checks; SUCD script-id assertions | Partial | Script data remains the curated Bridge subset (upstream `sucd/Scripts.txt` is the source of truth for expansion) |
| SUAS-006 | System Text Segmentation (STS) | `suas_sts.c`; STX/SCTS path; STX drives forward cluster stepping in the editor while SUSCIL grapheme/word/sentence boundary tables drive backward, word, and sentence motion (`OwSuperUnicodePrev/NextClusterLength`, `Prev/NextWordLength`, `Prev/NextSentenceLength`; Ctrl+Left/Right and Ctrl+Up/Down) | STS tests; hosttest cluster/word/sentence-length checks | Partial | Full extended grapheme clusters beyond the implemented STS subset |
| SUAS-007 | System Identifiers and Syntax (SIS) | `suas_sis.c`; SKTO/SFS admission; full SIS XID structure exposed as `OwSuperUnicodeValidIdentifier()` for config-style identifiers (names legitimately contain `.`, `-`, `_` and leading digits, so object names use the SCSS overlay instead) | SIS and SKTO tests; hosttest identifier checks | Partial | A shared identifier profile for every configuration surface |
| SUAS-008 | System Named Character Sequences (SNCS) | `suas_sncs.c`; resolution via `OwSuperUnicodeResolveNamedSequence()`, `OW_SYS_SU_TEXT_BUFFER` OP_NAMEDSEQ, and the shell `char` command | SNCS tests; hosttest dynamic registry-entry round-trip (façade + syscall) | Partial | Registry expansion upstream |
| SUAS-009 | System Ideographic Properties (SIP) | `suas_sip.c`; property consumer via `OwSuperUnicodeCpIdeographicProps()` (radical/strokes), reported per codepoint by the shell `char` command | SIP tests; hosttest ideographic-property checks | Partial | Ideographic rendering (composition/placement) consumers |
| SUAS-010 | Specification Registry (SSRE) | `suas_ssre.c`; build and registry surfaces; OKTP citation verification against the registry runs at boot (phase 4b) | SSRE tests and doc verifier; boot `[OKTP]` verification line | Partial | Registry data expansion as SuperUnicode documents are added |
| SUAS-011 | Character Manifest and Schema (SCMS) | `suas_scms.c`; SUCD load gated on the SCMS schema link (`suas_sucd_verify_schema_link` SUAS-011 1.0 mandatory) in `OwSuperUnicodeInitialize()` | SCMS tests; hosttest SUCD bound check | Partial | Kernel image/data manifest admission beyond the SUCD link |
| SUAS-012 | SuperUnicode Character Database (SUCD) | `suas_sucd.c`; SUCHA authority adapter; generated UCD baseline name database compiled in (`sucs_ucd_names.c`) so SUVMP baseline names resolve at HEAD; SUCD binary image generated by `tools/gen_sucd.py` from the adapted UCD with SuperUnicode's published SUVMutations.txt/SUCSData.txt overrides applied and the SSP script id populated per record from `suas_ssp.h`/`SSP_SCRIPT_TABLE`/`SSP_COMMON_TABLE` (same precedence as `suas_ssp_get_script()`, script kept for deleted coordinates), embedded (`assets/sucd.bin`), loaded+verified (bound) at boot (`suas_sucd_init`) | SUCD tests; hosttest CharNameAtHead('A') + SUCD record/plane/script-id checks; upstream `suas_sucd_verify_image` runs on the generated image at mount | Partial | SUCD image regeneration/updates through stratum migrations |
| SUAS-013 | Ideographic Source Registry (SISR) | `suas_sisr.c`; glyph fallback chain consults `suas_sisr_fallback_target()` when no registered font covers a codepoint | SISR tests; font-chain hosttest checks | Partial | Variation-link rendering consumers (blocked: the terminal font is a boot bitmap; SIVD glyph ids belong to vector font bundles) |
| SUAS-014 | Vertical Text Layout (SUVTL) | `suas_suvtl.c`; `OwSuperUnicodeRenderPlaneVertical()` places glyphs by SUVTL orientation (rotated 90° CW or upright), resolving each column as an SDF paragraph so RTL runs order visually top-down | SUVTL tests; hosttest vertical pixel-count check | Partial | Dirty-row vertical flush for the bound framebuffer |
| SUAS-015 | Arabic Mark Rendering (SUAMR) | `suas_suamr.c`; mark clusters reordered in place (AMTRA) by the shaping pass over decoded text, which also consumes variation selectors (SIVD glyph ids are vector-bundle-relative, so the base glyph is kept and SUMS FVS resolves base+FVS to the variant codepoint) | SUAMR tests; hosttest shaping checks | Partial | Arabic glyph rendering: the VGA-style source font tables contain no Arabic glyphs |
| SUAS-016 | Egyptian Hieroglyph Database (SUKEMET) | `suas_sukemet.c`; property consumer via `OwSuperUnicodeCpHieroglyphInfo()` (Gardiner code, core sign, kind flags), reported by the shell `char` command | SUKEMET tests; hosttest hieroglyph-property checks | Partial | Hieroglyph rendering (no Egyptian glyphs in the VGA-style font source) |
| SUAS-017 | East Asian Script Data (SUEASD) | `suas_sueasd.c`; column units exposed via `OwSuperUnicodeCpColumnUnits()` and reported by the shell `char` command | SUEASD tests; hosttest column-unit checks | Partial | East Asian spacing in the renderer layout (column units are exposed, not yet consumed for placement) |
| SUAS-018 | System Kernel Text Objects (SKTO) | `ow_skto_name.c` and `suas_skto.c`; VFS boundary; ALPC port-name admission in `core/alpc.c` | SKTO and host boundary tests | Partial | Generalize descriptors beyond names |
| SUAS-019 | System Text Input Model (STIM) | `suas_stim.c`; HAL PS/2 key events (`OwHalKbdReadEvent`, incl. AltGr/Ctrl tracking) resolved through the kernel STIM layout in `lib/ow_superunicode.c` into the shell, with AltGr dead-key compositions (grave/acute + vowels), extended-key/ANSI cursor operations, Up/Down line-history recall, Ctrl+Up/Down sentence motion and Ctrl+Left/Right word motion in the line editor; STIM-sourced codepoints are queued to SUTR-015 | STIM tests; hosttest layout checks (plain/shift/caps/repeat/release/dead-key compose+flush) | Partial | Dead-key composition set beyond grave/acute + vowels; keyboard layouts beyond the kernel layout |
| SUAS-020 | SuperUnicode Character Authority (SUCHA) | `suas_sucha.c`; OpenWindows authority adapter; bound SUCD image + SCMS schema link gate the authority surface at boot | subsystem tests; hosttest SUCD checks | Partial | Production SUCD image lifecycle (regeneration policy) |
| SUAS-021 | System Text Services (STX) | `suas_stx.c`; drives forward cluster stepping in the shell editor (SUSCIL boundary tables handle backward, word and sentence steps) | subsystem tests; hosttest cluster checks | Partial | STX-based backward/word/sentence segmentation |
| SUAS-022 | System Kernel Test and Conformance (SKTC) | `suas_sktc.c`; boot-time mandatory gate `OwSuperUnicodeConformanceGate()` in phase 4b (SUTF round-trips, SUCF composition, SGW, SUCD, STRATA, STIM, OKTP verify, SDF pure-RTL + explicit-isolate reconstruction, collation, regex, SIDN, SULDF, SSP/SIP/SUKEMET, SCSS, SIVD/SUAMR/SUMS, the SSRE registry, the SUSCH token stream, SUF header admission, SUSICL date/currency/transliteration, STX clusters, and the SUSN catalog) failing the SuperUnicode phase on any miss | subsystem tests; hosttest gate check; boot `[SKTC]` lines (host + QEMU) | Partial | Wider mandatory check corpus |
| SUAS-023 | STRATA Character Version Control | STRATA repository in `lib/ow_superunicode.c` (caller storage over STRATA+SUVMP TUs); 0.1.0 baseline committed at boot; console/glyph codepoints resolve against HEAD; snapshot persisted to `strata.bin` on the primary volume after every façade commit and loaded after VFS mount; branches/checkout/merge exposed via façade (`OwSuperUnicodeStrataMerge`) + shell `strata` command | hosttest STRATA allocate/relocate/resolve + persist/load + branch/checkout/merge checks; boot `[STRATA]` lines (host + QEMU) | Partial | Stratum versioning policy for volume migrations |

## SUTS specifications

| ID | Title | Implementation and integration | Evidence | Status | Remaining work |
|---|---|---|---|---|---|
| SUTS-001 | SuperUnicode Collation Algorithm (SUCA) | `suts_suca.c`; via SUSCIL collation for OWFS directory listings | SUCA tests; hosttest collation checks | Partial | Search/configuration collation consumers |
| SUTS-002 | SuperUnicode Regular Expressions (SRE) | `suts_sre.c`; via SUSCIL regex (`OwSuperUnicodeRegexTest`, `OW_SYS_SU_TEXT_BUFFER` OP_REGEX) and the shell `regex` command; the same engine filters directory listings in the shell `find` command (`OwFsOwfsListFiltered`) | SRE tests; hosttest façade + syscall regex checks | Partial | Regex consumers in configuration and developer tooling |
| SUTS-003 | System Locale Data and Formatting (SLDF) | Full split SLDF (core/general/numbers/dates/collation/person-names/messageformat/keyboards/supplemental + generated data) compiled into OS; SUSICL number formatting backs `lib/kprintf.c` decimal conversions; date/currency formatting via `OwSuperUnicodeFormatDateTime()`/`OwSuperUnicodeFormatCurrency()` (shell `date` and `money` commands); locale state served to userspace by `OW_SYS_SU_LOCALE` | SLDF tests; hosttest SUSICL format checks incl. LLONG_MIN/U64-max, date/currency checks, locale get/set round-trip | Partial | Locale data consumers in configuration and network surfaces |
| SUTS-004 | System Ideographic Variation Database (SIVD) | `suts_sivd.c`; variation sequences consumed by the shaping pass (base glyph kept; SUMS FVS resolves base+FVS to the variant codepoint) | SIVD tests; hosttest shaping checks | Partial | Renderer variation selection (blocked: SIVD glyph ids are vector-bundle-relative; the terminal font is a boot bitmap) |
| SUTS-005 | System Character Security (SCSS) | `suts_scss.c`; SKTO name admission applies the SCSS overlay (restricted codepoints, intra-name confusables, script-boundary mixing) in `kapi/ow_skto_name.c`, and the shell `write` command checks names too; full SIS XID structure is exposed separately as `OwSuperUnicodeValidIdentifier()` | SCSS tests; hosttest spoof/hidden-codepoint name cases | Partial | SCSS on every identifier class (only object names are gated) |
| SUTS-006 | Internationalized Domain and Identifier Network (SIDN) | `suts_sidn.c`; label validation via `OwSuperUnicodeValidDomainLabel()` + `OW_SYS_SU_TEXT_BUFFER` OP_DOMAINLABEL; the router's hostname surface (`OwNetSetHostname`/`OwNetGetHostname`) validates with it, driven by the shell `hostname` command | SIDN tests; hosttest domain-label checks; shell hostname set/get | Partial | IDNA processing for full domain names (only labels are validated) |
| SUTS-007 | Emoji and Presentation (SUEPS) | `suts_sueps.c`; STRS dependency | SUEPS tests | Partial | Renderer presentation selection |
| SUTS-008 | Source Code Handling (SUSCH) | `suts_susch.c`; compiled into OS | SUSCH tests | Partial | Build/developer tools |
| SUTS-009 | Link Detection and Formatting (SULDF) | `suts_suldf.c`; link spans scanned by `OwSuperUnicodeScanLinks()`, consumed by the shell `link` command | SULDF tests; shell link scan | Partial | Terminal hyperlink rendering/activation (spans are detected and reported only) |
| SUTS-011 | Set Notation (SUSN) | `suts_susn.c`; compiled into OS | SUSN tests | Partial | Query and tooling consumer |
| SUTS-012 | System Console Text Service (SCTS) | SCTS plane and `OwSuperUnicodeConsoleWrite()` in `lib/ow_superunicode.c`; kernel formatter path; `OwSuperUnicodeRenderPlane()` rasterizes cells with the embedded 8x16 SUF boot bitmap (font built by `tools/edit_terminal_font.py` from the two authentic VGA-style tables, IBM VGA ROM and Ginux Uni2-VGA16: 2688 glyphs / 3066 cmap entries covering Latin-Ext, Greek, Cyrillic, Hebrew, symbols, box drawing and fullwidth forms; SUVMP merges share the target glyph, deleted codepoints are absent, SUCSData native prototypes are mapped, identical bitmaps share glyph ids, and the tool is idempotent); the cmap is SUCS-keyed (31-bit SUCS entries, no ExtSUCS flag) and includes the native-plane SUCSData prototype entries and the 115 System Control Plane characters defined by OpenWindows/SuperUnicode (SUCS_FMT formatting, SBR/STS break, SDF directional, SSP script directives, and the defined BAN/WARN/COM/SOFT/ERR registry codepoints) as VGA-style control pictures composed from IBM VGA ROM pixels, validated entry by entry in hosttest; `OwSuperUnicodeRenderPlaneStyled()` draws per-cell fg/bg attributes; Multiboot1 direct-RGB framebuffer discovered at boot (`OwMemBootFrameBuffer`, video-mode header in `boot/boot.S`/`boot/qboot.S`) and bound as the physical sink with dirty-row flush; HAL VGA mirror is a declared lossy L0 sink decoding SUTF codepoints, line-buffered with SDF visual-order flush and per-entry attributes; all HAL UART output fans out into the plane exactly once | OpenWindows hosttest (header/cmap/glyph/pixel assertions incl. styled SCP pixels and the 115 defined SCP control-picture glyphs); `sufrender_host`; `openwinkrnl_pe` build; `make qemu` boot validation + monitor screendump of the physical console | Partial | QEMU 11.1 Multiboot1 writes no linear-framebuffer fields for the video-mode header (verified: type 255 at 640x480 and 800x600), so linear-fb pixel evidence awaits a type-1 provider (e.g. GRUB gfxmode); VGA text remains the sink there |
| SUTS-013 | System Console Terminal Emulation (SCTE) | SCTE terminal and incremental kernel output in `lib/ow_superunicode.c`/`lib/kprintf.c`; SCP callback implements bold/italic/reset plane styles, drops BANcode directives, drives SDF isolate state and the bell sink (PC speaker via `OwHalBeep`); COLOR_RGB payload codepoints are consumed by the feed layer and quantized to the nearest palette color; console ingress pre-resolves codepoints through the STRATA stratum; userspace UART_WRITE text is range-validated, copied, and routed through the same console fan-out | OpenWindows hosttest (SCP cell-attribute, directive-count, COLOR_RGB quantization, bell-count, and SDF depth/dir assertions); `openwinkrnl_pe` build | Partial | Upstream COLOR_RGB payload contract (OpenWindows policy consumes R,G,B codepoints) |
| SUTS-014 | Identifier and Collation Layer (SUICL) | `suts_suicl.c`; compiled into OS; SUSICL collation orders OWFS directory listings (`storage/owdisk.c` via `OwSuperUnicodeCollateCompare()`) | subsystem tests; hosttest collation checks | Partial | Identifier policy wiring (SIS/SCSS) |
| SUTS-015 | Locale and Presentation (SULP) | `suts_sulp.c`; kernel locale state (SLDF canonicalization/availability via SUSCIL, shell `locale` command, served to userspace by `OW_SYS_SU_LOCALE`) backing SUSCIL formatting/collation | subsystem tests; hosttest locale set/format checks and syscall round-trip | Partial | Locale-aware presentation beyond formatting (text direction defaults, UI strings) |
| SUTS-016 | Text Rendering Subsystem (STRS) | `suts_strs.c`; `suts_strs_width` backs text width queries; SUF font chain + styled/vertical renderers are the hardware backend | subsystem tests; hosttest width/vertical checks | Partial | GLYPH backend beyond boot bitmaps (outlines/variations) |

SUTS-010 remains the deliberate specification gap and is not implemented.

## SUTR technical reports

| ID | Title | Implementation/evidence | Status |
|---|---|---|---|
| SUTR-0 | SUCS Core (+ SUVMP mutability registry) | `sutr_sucem.c`, SUCS boot mode; SUVMP registry TU compiled for STRATA resolution (no stability freeze; allocations versioned) | Partial |
| SUTR-1 | SUTF Encoding Forms | `sutf` sources, CIS and VFS SUTF paths; shell UART/SUTF stream decoder and HAL VGA SUTF mirror decode whole codepoints incl. 5/6-byte native planes | Partial |
| SUTR-2 | SUCA | SUTS-001 implementation | Partial |
| SUTR-3 | SuperUnicode Storage | OpenWindows-Storage plus SFS boundary | Partial |
| SUTR-4 | ExtSUCS Transport | ExtSUCS + vSUTF sources compiled (SUSICL encoding engine) | Partial |
| SUTR-5 | Plugin Lifecycle and Blob Format | reference sources compiled | Partial |
| SUTR-6 | Compatibility Bridge | SUTF/SUCS bridge paths | Partial |
| SUTR-7 | SUCEM | `sutr_sucem.c` and tests | Partial |
| SUTR-8 | SUCPM | `sutr_sucpm.c` and tests | Partial |
| SUTR-9 | SUMNLS | `sutr_sumnls.c` and tests | Partial |
| SUTR-10 | SUCM Conformance Model | `sutr_sucm.c`, SKTC | Partial |
| SUTR-11 | SUMS Mongolian Shaping | `sutr_sums.c` and tests | Partial |
| SUTR-012 | SUCSL Cuneiform Sign Lists | `sutr_sucsl.c` and tests | Partial |
| SUTR-013 | SUEAS East Asian Spacing | `sutr_sueas.c` and tests | Partial |
| SUTR-014 | OKTP OpenWindows Integration Profile | `sutr_oktp.c` compiled; `sutr_oktp.h` included in `inc/ow_superunicode.h`; OKTP wrappers in `lib/ow_superunicode.c`; OKTP version, KT-0 level, and citation/level verification reported in the SuperUnicode boot phase; `oktp` Ring-0 shell command reports KT levels and matrix/gap/gate counts; OKTP matrix/level/gap/gate/citation/verify assertions in `tools/hosttest/host_superunicode.c`; `OW_SYS_SU_OKTP` exposes the profile to userspace (matrix/gap/gate counts, level-met mask, version string; KT-1/KT-2 evidence still open) | Partial |
| SUTR-015 | System Input Events | `sutr_sie.c`; input adapter; STIM/UART-decoded codepoints queued by the shell and façade | Partial |
| SUTR-016 | System Filesystem | `sutr_sfs.c`; VFS admission | Partial |
| SUTR-017 | System IPC and Messaging | `sutr_sim.c`; IPC adapter | Partial |
| SUTR-018 | System Kernel Console | `sutr_skc.c`; `OwSuperUnicodeConsoleWrite()`; kernel formatter path; SUF glyph rasterization via `OwSuperUnicodeRenderPlane()`/`OwSuperUnicodeRenderPlaneStyled()` over a registered font chain | Partial |

## SUSICL (SUStdIClib)

| Component | Title | OpenWindows integration | Status | Remaining work |
|---|---|---|---|---|
| SUSICL | SuperUnicode Standard International Components Library (ICU counterpart) | All 14 `src/stdic` modules compiled into kernel/host builds; live consumers: number formatting (`lib/kprintf.c` decimal paths), NFC normalization (SKTO ingress + buffer syscall OP_NORMALIZE), grapheme/word break iteration (shell editor), collation (OWFS listings + OP_COLLATE), regex (OP_REGEX), encoding codec (façade transport), locale state (shell `locale`, `OW_SYS_SU_LOCALE` get/set), date/currency formatting and transliteration folding (shell `date`/`money`/`fold`, `OwSuperUnicodeFormatDateTime`/`FormatCurrency`/`TransliterateFold`); userspace surfaces `OW_SYS_SU_TEXT_INFO` (codepoint query) and `OW_SYS_SU_TEXT_BUFFER` (normalize/collate/namedseq/regex/setmatch/domainlabel); version reported at boot and by `oktp` | Partial | Messageformat and person-name formatting consumers |

## SUTN technical notes

| ID | Title | Applied evidence | Status |
|---|---|---|---|
| SUTN-001 | Implementation Checklist | This matrix and host/build gates | Applied |
| SUTN-002 | Unicode Analog Crosswalk | Used to identify complete family coverage | Applied |
| SUTN-003 | Document Selection Guide | Used to preserve SUTS-010 gap | Applied |
| SUTN-004 | Character Data Provenance | SUCD is generated from the adapted UCD with SuperUnicode's published SUVMP/SUCSData overrides and SSP script ids, then bound at boot; STRATA carries later data migrations | Applied |
| SUTN-005 | Release Evidence Pack | Build and hosttest evidence recorded | Applied |
| SUTN-006 | Zero-Allocation Integration Patterns | Freestanding reference sources and fixed buffers | Applied |

## Current conclusion

The complete available SUAS, SUTS, and SUTR reference source surface — now
including the split SLDF modules with generated data, SUSICL, ExtSUCS/vSUTF,
STRATA, and the SUVMP registry — is compiled into the OpenWindows kernel/host
build, and the SCTS/SCTE text pipeline is exercised by the OpenWindows host
test. Kernel text paths run on SuperUnicode semantics end to end: kprintf
decimal output is SUSICL-formatted, names are SKTO-admitted and SUCF-C
canonicalized, keyboard input resolves through STIM (incl. dead-key
compositions), shell editing moves by STS clusters and SUSCIL word
segments, console SCP directives style the SCTS plane and drive SDF/bell,
glyph lookup follows the registered SUF font chain with SISR fallback, and
console/glyph codepoints resolve through the boot STRATA stratum, which is
persisted to the volume and restored at boot; directory listings are
SUSICL-collation ordered; userspace can query codepoint info and run
SUSCIL buffer operations via `OW_SYS_SU_TEXT_INFO`/`OW_SYS_SU_TEXT_BUFFER`;
and the SKTC conformance gate runs in the SuperUnicode boot phase.
On top of that, the shell now offers line history and sentence motion,
`regex`, `find`, `date`, `money`, `fold`, `hostname`, `link`, `strata
merge` and per-codepoint property reports in `char`, and userspace can
read OKTP level evidence and get/set the locale through
`OW_SYS_SU_OKTP`/`OW_SYS_SU_LOCALE`. The
terminal SUF asset is embedded into the kernel image and validated at
runtime: header fields, the 8x16 1bpp boot bitmap, the complete printable
ASCII cmap, the fallback glyph, and pixel-exact rasterization through
`OwSuperUnicodeRenderPlane()` (including styled per-cell attributes) are
covered by `hosttest` and `sufrender_host`, and the kernel boots to its
shell under QEMU (`make qemu`) with the framebuffer discovery path active.
This is substantial adoption evidence, but it is **not yet full
SuperUnicode compliance**: the matrix deliberately records partial status
where runtime data updates (SUCD image regeneration through stratum
migrations), a linear-framebuffer boot provider for pixel evidence
(QEMU 11.1's Multiboot1 loader writes no framebuffer fields for the
video-mode header, verified at two resolutions), broader userspace
consumers, end-to-end evidence, glyph coverage for scripts absent from the VGA-style
font source tables (Arabic, Mongolian, cuneiform, Egyptian) or the
vector-font/GLYPH backend are still absent.
