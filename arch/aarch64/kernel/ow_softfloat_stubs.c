/* ow_softfloat_stubs.c - minimal softfloat libcall stubs for AArch64
 * freestanding full build (-mgeneral-regs-only).  These should not be
 * on hot kernel paths; they exist to satisfy links when float-using
 * code is compiled without hardware FP. */
#include <stdint.h>
typedef uint32_t f32;
static f32 f32_zero(void) { return 0u; }
f32 __addsf3(f32 a, f32 b) { (void)a; (void)b; return f32_zero(); }
f32 __subsf3(f32 a, f32 b) { (void)a; (void)b; return f32_zero(); }
f32 __mulsf3(f32 a, f32 b) { (void)a; (void)b; return f32_zero(); }
f32 __divsf3(f32 a, f32 b) { (void)a; (void)b; return f32_zero(); }
int __ltsf2(f32 a, f32 b) { (void)a; (void)b; return 0; }
int __gtsf2(f32 a, f32 b) { (void)a; (void)b; return 0; }
int __lesf2(f32 a, f32 b) { (void)a; (void)b; return 0; }
int __gesf2(f32 a, f32 b) { (void)a; (void)b; return 0; }
int __eqsf2(f32 a, f32 b) { (void)a; (void)b; return 0; }
int __nesf2(f32 a, f32 b) { (void)a; (void)b; return 0; }
f32 __floatsisf(int a) { (void)a; return f32_zero(); }
int __fixsfsi(f32 a) { (void)a; return 0; }
