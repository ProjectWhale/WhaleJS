/*
 * WebAssembly extension test.
 *
 * Build and run:  xmake run whale_wasm_test
 *
 * The module bytes below are assembled by hand, so the test needs no fixture
 * file and no wat2wasm. Each module's shape is described above its array.
 *
 * Two paths are exercised throughout: the translator (wasm -> C -> the
 * engine's TinyCC) for the functions it can handle, and wasm3 for the rest.
 * A function the translator declines is not a failure - it just runs slower -
 * so the checks are on values, not on which path produced them.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "quickjs.h"
#include "whalejs.h"

static int failures;

#define CHECK(cond)                                                           \
    do {                                                                      \
        if (!(cond)) {                                                        \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
            failures++;                                                       \
        }                                                                     \
    } while (0)

/*
 * (module
 *   (import "env" "log"    (func (param i32)))
 *   (import "env" "zero"   (func (result i32)))
 *   (import "env" "addtwo" (func (param i32 i32) (result i32)))
 *   (memory (export "memory") 1 2)
 *   (func (export "add")     (param i32 i32) (result i32))   i32.add
 *   (func (export "poke")    (param i32 i32))                i32.store
 *   (func (export "peek")    (param i32) (result i32))       i32.load8_u
 *   (func (export "grow")    (param i32) (result i32))       memory.grow
 *   (func (export "callimp") (param i32) (result i32))       call log; +100
 *   (func (export "dbl")     (param f64) (result f64))       f64.add
 *   (func (export "inc64")   (param i64) (result i64))       i64.add 1
 *   (func (export "impzero") (result i32))                   call zero
 *   (func (export "impadd")  (param i32 i32) (result i32))   call addtwo
 * )
 */
static const unsigned char MODULE[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x23, 0x07, 0x60,
    0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x02, 0x7f, 0x7f, 0x01,
    0x7f, 0x60, 0x02, 0x7f, 0x7f, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60,
    0x01, 0x7c, 0x01, 0x7c, 0x60, 0x01, 0x7e, 0x01, 0x7e, 0x02, 0x23, 0x03,
    0x03, 0x65, 0x6e, 0x76, 0x03, 0x6c, 0x6f, 0x67, 0x00, 0x00, 0x03, 0x65,
    0x6e, 0x76, 0x04, 0x7a, 0x65, 0x72, 0x6f, 0x00, 0x01, 0x03, 0x65, 0x6e,
    0x76, 0x06, 0x61, 0x64, 0x64, 0x74, 0x77, 0x6f, 0x00, 0x02, 0x03, 0x0a,
    0x09, 0x02, 0x03, 0x04, 0x04, 0x04, 0x05, 0x06, 0x01, 0x02, 0x05, 0x04,
    0x01, 0x01, 0x01, 0x02, 0x07, 0x50, 0x0a, 0x03, 0x61, 0x64, 0x64, 0x00,
    0x03, 0x04, 0x70, 0x6f, 0x6b, 0x65, 0x00, 0x04, 0x04, 0x70, 0x65, 0x65,
    0x6b, 0x00, 0x05, 0x04, 0x67, 0x72, 0x6f, 0x77, 0x00, 0x06, 0x07, 0x63,
    0x61, 0x6c, 0x6c, 0x69, 0x6d, 0x70, 0x00, 0x07, 0x03, 0x64, 0x62, 0x6c,
    0x00, 0x08, 0x05, 0x69, 0x6e, 0x63, 0x36, 0x34, 0x00, 0x09, 0x07, 0x69,
    0x6d, 0x70, 0x7a, 0x65, 0x72, 0x6f, 0x00, 0x0a, 0x06, 0x69, 0x6d, 0x70,
    0x61, 0x64, 0x64, 0x00, 0x0b, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79,
    0x02, 0x00, 0x0a, 0x4d, 0x09, 0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0x6a,
    0x0b, 0x09, 0x00, 0x20, 0x00, 0x20, 0x01, 0x36, 0x00, 0x00, 0x0b, 0x07,
    0x00, 0x20, 0x00, 0x2d, 0x00, 0x00, 0x0b, 0x06, 0x00, 0x20, 0x00, 0x40,
    0x00, 0x0b, 0x0c, 0x00, 0x20, 0x00, 0x10, 0x00, 0x20, 0x00, 0x41, 0xe4,
    0x00, 0x6a, 0x0b, 0x07, 0x00, 0x20, 0x00, 0x20, 0x00, 0xa0, 0x0b, 0x07,
    0x00, 0x20, 0x00, 0x42, 0x01, 0x7c, 0x0b, 0x04, 0x00, 0x10, 0x01, 0x0b,
    0x08, 0x00, 0x20, 0x00, 0x20, 0x01, 0x10, 0x02, 0x0b,
};

/* (module (import "env" "fn" (func (result i32)))
 *         (func (export "g") (result i32) call fn)) */
static const unsigned char THROW_MODULE[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    0x01, 0x05, 0x01, 0x60, 0x00, 0x01, 0x7f,
    0x02, 0x0a, 0x01, 0x03, 0x65, 0x6e, 0x76, 0x02, 0x66, 0x6e, 0x00, 0x00,
    0x03, 0x02, 0x01, 0x00,
    0x07, 0x05, 0x01, 0x01, 0x67, 0x00, 0x01,
    0x0a, 0x06, 0x01, 0x04, 0x00, 0x10, 0x00, 0x0b,
};

/*
 * Exported globals.
 *
 * (module
 *   (global $acc (export "acc") (mut i32) (i32.const 5))
 *   (global $k   (export "k")   f64 (f64.const 1.5))
 *   (func (export "getacc") (result i32) global.get $acc)
 * )
 */
static const unsigned char GLOBAL_MODULE[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    /* type: () -> i32 */
    0x01, 0x05, 0x01, 0x60, 0x00, 0x01, 0x7f,
    /* funcs: one, type 0 */
    0x03, 0x02, 0x01, 0x00,
    /* globals: (mut i32)=5, (f64)=1.5 */
    0x06, 0x12, 0x02,
    0x7f, 0x01, 0x41, 0x05, 0x0b,
    0x7c, 0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf8, 0x3f, 0x0b,
    /* exports: acc(global 0), k(global 1), getacc(func 0) */
    0x07, 0x14, 0x03,
    0x03, 0x61, 0x63, 0x63, 0x03, 0x00,
    0x01, 0x6b, 0x03, 0x01,
    0x06, 0x67, 0x65, 0x74, 0x61, 0x63, 0x63, 0x00, 0x00,
    /* code: global.get 0; end */
    0x0a, 0x06, 0x01, 0x04, 0x00, 0x23, 0x00, 0x0b,
};

/*
 * A module with a custom section, for Module.customSections.
 *
 * (module
 *   (custom "producer" "ABC")
 * )
 * The custom section is id 0: name length 8, "producer", then 3 payload bytes.
 */
static const unsigned char CUSTOM_MODULE[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x0c, 0x08, 0x70, 0x72, 0x6f, 0x64, 0x75, 0x63, 0x65, 0x72,
    0x41, 0x42, 0x43,
};

/*
 * Store widths.
 *
 * (module
 *   (memory (export "memory") 1)
 *   (func (export "st32")  (param i32 i32) i32.store)
 *   (func (export "st8")   (param i32 i32) i32.store8)
 *   (func (export "st16")  (param i32 i32) i32.store16)
 *   (func (export "stf64") (param i32 f64) f64.store)
 *   (func (export "ld32")  (param i32) (result i32) i32.load)
 *   (func (export "ldf64") (param i32) (result f64) f64.load)
 * )
 *
 * The opcode numbers are the spec's: 0x36 i32.store, 0x37 i64.store,
 * 0x38 f32.store, 0x39 f64.store, 0x3a i32.store8, 0x3b i32.store16. The
 * translator read them shifted by two, so `i32.store` emitted a one-byte store
 * and the upper three bytes were silently lost - which is what corrupted
 * es-module-lexer's offset table under Vite.
 */
/* div_s / div_u / rem_s / rem_u, all on i32.
 *
 * The translator's opcode table had the signed and unsigned halves of
 * division swapped: div_s ran a plain C `/` on the unsigned operand (no zero
 * check either, so a zero divisor raised SIGFPE instead of trapping) and div_u
 * called the signed helper. A negative dividend is what tells them apart, and
 * it is also what every compiler emits div_s/rem_s for.
 */
static const unsigned char DIV_MODULE[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    0x01, 0x07, 0x01, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f,
    0x03, 0x05, 0x04, 0x00, 0x00, 0x00, 0x00,
    0x07, 0x1d, 0x04,
    0x04, 0x64, 0x69, 0x76, 0x75, 0x00, 0x00,
    0x04, 0x64, 0x69, 0x76, 0x73, 0x00, 0x01,
    0x04, 0x72, 0x65, 0x6d, 0x75, 0x00, 0x02,
    0x04, 0x72, 0x65, 0x6d, 0x73, 0x00, 0x03,
    0x0a, 0x21, 0x04,
    0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0x6e, 0x0b,
    0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0x6d, 0x0b,
    0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0x70, 0x0b,
    0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0x6f, 0x0b,
};

/* Exactly-on-the-edge memory access, one page.
 *
 * The translated check used to compare against `memsize - (width - 1)`, so a
 * 1-byte access at address `memsize` and a 4-byte access at `memsize - 3` were
 * let through - an out-of-bounds read/write the interpreter never performed.
 * 65535 is the last valid byte of a one-page memory. The values below are the
 * ones Node's WebAssembly produces for this module.
 */
static const unsigned char BOUND_MODULE[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0f, 0x03, 0x60,
    0x01, 0x7f, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x02, 0x7f, 0x7f,
    0x00, 0x03, 0x04, 0x03, 0x00, 0x00, 0x02, 0x05, 0x03, 0x01, 0x00, 0x01,
    0x07, 0x1d, 0x04, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00,
    0x03, 0x6c, 0x64, 0x38, 0x00, 0x00, 0x04, 0x6c, 0x64, 0x33, 0x32, 0x00,
    0x01, 0x03, 0x73, 0x74, 0x38, 0x00, 0x02, 0x0a, 0x1b, 0x03, 0x07, 0x00,
    0x20, 0x00, 0x2d, 0x00, 0x00, 0x0b, 0x07, 0x00, 0x20, 0x00, 0x28, 0x02,
    0x00, 0x0b, 0x09, 0x00, 0x20, 0x00, 0x20, 0x01, 0x3a, 0x00, 0x00, 0x0b,
};

/* The eight saturating truncations, which live behind the 0xfc prefix.
 *
 * They used to make the translator give up on the whole function (there was no
 * 0xfc arm at all), so any module using them fell back to the interpreter.
 * Saturating is not truncating: NaN gives 0 and out-of-range clamps, where the
 * trapping truncations raise. The values below are Node's WebAssembly's.
 */
static const unsigned char SAT_MODULE[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x15, 0x04, 0x60,
    0x01, 0x7d, 0x01, 0x7f, 0x60, 0x01, 0x7c, 0x01, 0x7f, 0x60, 0x01, 0x7d,
    0x01, 0x7e, 0x60, 0x01, 0x7c, 0x01, 0x7e, 0x03, 0x09, 0x08, 0x00, 0x00,
    0x01, 0x01, 0x02, 0x02, 0x03, 0x03, 0x07, 0x71, 0x08, 0x0b, 0x73, 0x61,
    0x74, 0x33, 0x32, 0x5f, 0x73, 0x5f, 0x66, 0x33, 0x32, 0x00, 0x00, 0x0b,
    0x73, 0x61, 0x74, 0x33, 0x32, 0x5f, 0x75, 0x5f, 0x66, 0x33, 0x32, 0x00,
    0x01, 0x0b, 0x73, 0x61, 0x74, 0x33, 0x32, 0x5f, 0x73, 0x5f, 0x66, 0x36,
    0x34, 0x00, 0x02, 0x0b, 0x73, 0x61, 0x74, 0x33, 0x32, 0x5f, 0x75, 0x5f,
    0x66, 0x36, 0x34, 0x00, 0x03, 0x0b, 0x73, 0x61, 0x74, 0x36, 0x34, 0x5f,
    0x73, 0x5f, 0x66, 0x33, 0x32, 0x00, 0x04, 0x0b, 0x73, 0x61, 0x74, 0x36,
    0x34, 0x5f, 0x75, 0x5f, 0x66, 0x33, 0x32, 0x00, 0x05, 0x0b, 0x73, 0x61,
    0x74, 0x36, 0x34, 0x5f, 0x73, 0x5f, 0x66, 0x36, 0x34, 0x00, 0x06, 0x0b,
    0x73, 0x61, 0x74, 0x36, 0x34, 0x5f, 0x75, 0x5f, 0x66, 0x36, 0x34, 0x00,
    0x07, 0x0a, 0x39, 0x08, 0x06, 0x00, 0x20, 0x00, 0xfc, 0x00, 0x0b, 0x06,
    0x00, 0x20, 0x00, 0xfc, 0x01, 0x0b, 0x06, 0x00, 0x20, 0x00, 0xfc, 0x02,
    0x0b, 0x06, 0x00, 0x20, 0x00, 0xfc, 0x03, 0x0b, 0x06, 0x00, 0x20, 0x00,
    0xfc, 0x04, 0x0b, 0x06, 0x00, 0x20, 0x00, 0xfc, 0x05, 0x0b, 0x06, 0x00,
    0x20, 0x00, 0xfc, 0x06, 0x0b, 0x06, 0x00, 0x20, 0x00, 0xfc, 0x07, 0x0b,
};

/* A real emcc -O2 module, 745 bytes, built from
 *
 *   uint32_t mix(uint32_t x, uint32_t n) {
 *       uint32_t i, h = x;
 *       for (i = 0; i < n; i++) {
 *           h ^= h >> 7;                      // i32.shr_u
 *           h += h << 3;                      // i32.shl
 *           h ^= (uint32_t)((int32_t)h >> 5); // i32.shr_s
 *           h = (h << 11) | (h >> 21);        // i32.rotl
 *       }
 *       return h;
 *   }
 *   uint64_t mix64(uint64_t x, uint32_t n) { ... }
 *   uint32_t sum8(uint32_t n) { uint32_t i, s = 0;
 *                               for (i = 0; i < n; i++) s += (uint8_t)i;
 *                               return s; }
 *
 * with  emcc -O2 emccshift.c -o emccshift.wasm --no-entry -s STANDALONE_WASM=1
 *
 * Three bugs lived behind this file, all invisible because a translation
 * failure falls back to the interpreter and the answer stays right:
 *
 *  - `i32.shr_u` emitted `>>>`, which TinyCC has no token for, so the whole
 *    unit failed to parse and every function in the module stayed on wasm3.
 *  - a deferred `local.get` is a reference, not a value: a later
 *    `local.set` on the same slot changed what the pending read meant.
 *  - a `loop` emitted as `for(;;)` has no exit, so a conditional back edge
 *    spun forever once its condition went false.
 *
 * The expected values are Node's WebAssembly's for this exact file.
 */
/* emcc -O2, from temp/emccshift.c (see the test for the source).
 * 745 bytes. */
static const unsigned char EMCC_MODULE[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x22, 0x07, 0x60,
    0x00, 0x00, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x02, 0x7e, 0x7f,
    0x01, 0x7e, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x00, 0x60,
    0x00, 0x01, 0x7f, 0x60, 0x02, 0x7f, 0x7f, 0x00, 0x03, 0x08, 0x07, 0x00,
    0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x04, 0x05, 0x01, 0x70, 0x01, 0x02,
    0x02, 0x05, 0x06, 0x01, 0x01, 0x82, 0x02, 0x82, 0x02, 0x06, 0x08, 0x01,
    0x7f, 0x01, 0x41, 0x90, 0x88, 0x04, 0x0b, 0x07, 0x8f, 0x01, 0x09, 0x06,
    0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x03, 0x6d, 0x69, 0x78,
    0x00, 0x01, 0x05, 0x6d, 0x69, 0x78, 0x36, 0x34, 0x00, 0x02, 0x04, 0x73,
    0x75, 0x6d, 0x38, 0x00, 0x03, 0x19, 0x5f, 0x5f, 0x69, 0x6e, 0x64, 0x69,
    0x72, 0x65, 0x63, 0x74, 0x5f, 0x66, 0x75, 0x6e, 0x63, 0x74, 0x69, 0x6f,
    0x6e, 0x5f, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x01, 0x00, 0x0b, 0x5f, 0x69,
    0x6e, 0x69, 0x74, 0x69, 0x61, 0x6c, 0x69, 0x7a, 0x65, 0x00, 0x00, 0x08,
    0x73, 0x65, 0x74, 0x54, 0x68, 0x72, 0x65, 0x77, 0x00, 0x06, 0x19, 0x5f,
    0x65, 0x6d, 0x73, 0x63, 0x72, 0x69, 0x70, 0x74, 0x65, 0x6e, 0x5f, 0x73,
    0x74, 0x61, 0x63, 0x6b, 0x5f, 0x72, 0x65, 0x73, 0x74, 0x6f, 0x72, 0x65,
    0x00, 0x04, 0x1c, 0x65, 0x6d, 0x73, 0x63, 0x72, 0x69, 0x70, 0x74, 0x65,
    0x6e, 0x5f, 0x73, 0x74, 0x61, 0x63, 0x6b, 0x5f, 0x67, 0x65, 0x74, 0x5f,
    0x63, 0x75, 0x72, 0x72, 0x65, 0x6e, 0x74, 0x00, 0x05, 0x09, 0x07, 0x01,
    0x00, 0x41, 0x01, 0x0b, 0x01, 0x00, 0x0a, 0xfc, 0x03, 0x07, 0x02, 0x00,
    0x0b, 0x82, 0x01, 0x01, 0x02, 0x7f, 0x02, 0x40, 0x20, 0x01, 0x45, 0x0d,
    0x00, 0x20, 0x01, 0x41, 0x01, 0x47, 0x04, 0x40, 0x20, 0x01, 0x41, 0x01,
    0x71, 0x21, 0x02, 0x20, 0x01, 0x41, 0x7e, 0x71, 0x21, 0x03, 0x41, 0x00,
    0x21, 0x01, 0x03, 0x40, 0x20, 0x00, 0x41, 0x07, 0x76, 0x20, 0x00, 0x73,
    0x41, 0x09, 0x6c, 0x22, 0x00, 0x41, 0x05, 0x75, 0x20, 0x00, 0x73, 0x41,
    0x0b, 0x77, 0x22, 0x00, 0x41, 0x07, 0x76, 0x20, 0x00, 0x73, 0x41, 0x09,
    0x6c, 0x22, 0x00, 0x41, 0x05, 0x75, 0x20, 0x00, 0x73, 0x41, 0x0b, 0x77,
    0x21, 0x00, 0x20, 0x01, 0x41, 0x02, 0x6a, 0x22, 0x01, 0x20, 0x03, 0x47,
    0x0d, 0x00, 0x0b, 0x20, 0x02, 0x45, 0x0d, 0x01, 0x0b, 0x20, 0x00, 0x41,
    0x07, 0x76, 0x20, 0x00, 0x73, 0x41, 0x09, 0x6c, 0x22, 0x00, 0x41, 0x05,
    0x75, 0x20, 0x00, 0x73, 0x41, 0x0b, 0x77, 0x21, 0x00, 0x0b, 0x20, 0x00,
    0x0b, 0xbe, 0x01, 0x01, 0x03, 0x7e, 0x02, 0x40, 0x20, 0x01, 0x45, 0x0d,
    0x00, 0x20, 0x01, 0xad, 0x22, 0x02, 0x42, 0x03, 0x83, 0x21, 0x03, 0x20,
    0x01, 0x41, 0x04, 0x4f, 0x04, 0x40, 0x20, 0x02, 0x42, 0xfc, 0xff, 0xff,
    0xff, 0x0f, 0x83, 0x21, 0x04, 0x42, 0x00, 0x21, 0x02, 0x03, 0x40, 0x20,
    0x00, 0x42, 0x0d, 0x88, 0x20, 0x00, 0x85, 0x42, 0x81, 0x01, 0x7e, 0x22,
    0x00, 0x42, 0x09, 0x87, 0x20, 0x00, 0x85, 0x22, 0x00, 0x42, 0x0d, 0x88,
    0x20, 0x00, 0x85, 0x42, 0x81, 0x01, 0x7e, 0x22, 0x00, 0x42, 0x09, 0x87,
    0x20, 0x00, 0x85, 0x22, 0x00, 0x42, 0x0d, 0x88, 0x20, 0x00, 0x85, 0x42,
    0x81, 0x01, 0x7e, 0x22, 0x00, 0x42, 0x09, 0x87, 0x20, 0x00, 0x85, 0x22,
    0x00, 0x42, 0x0d, 0x88, 0x20, 0x00, 0x85, 0x42, 0x81, 0x01, 0x7e, 0x22,
    0x00, 0x42, 0x09, 0x87, 0x20, 0x00, 0x85, 0x21, 0x00, 0x20, 0x02, 0x42,
    0x04, 0x7c, 0x22, 0x02, 0x20, 0x04, 0x52, 0x0d, 0x00, 0x0b, 0x20, 0x03,
    0x50, 0x0d, 0x01, 0x0b, 0x42, 0x00, 0x21, 0x02, 0x03, 0x40, 0x20, 0x00,
    0x42, 0x0d, 0x88, 0x20, 0x00, 0x85, 0x42, 0x81, 0x01, 0x7e, 0x22, 0x00,
    0x42, 0x09, 0x87, 0x20, 0x00, 0x85, 0x21, 0x00, 0x20, 0x02, 0x42, 0x01,
    0x7c, 0x22, 0x02, 0x20, 0x03, 0x52, 0x0d, 0x00, 0x0b, 0x0b, 0x20, 0x00,
    0x0b, 0x89, 0x01, 0x01, 0x06, 0x7f, 0x20, 0x00, 0x45, 0x04, 0x40, 0x41,
    0x00, 0x0f, 0x0b, 0x20, 0x00, 0x41, 0x07, 0x71, 0x21, 0x03, 0x02, 0x40,
    0x20, 0x00, 0x41, 0x08, 0x4f, 0x04, 0x40, 0x20, 0x00, 0x41, 0x78, 0x71,
    0x21, 0x06, 0x03, 0x40, 0x20, 0x02, 0x20, 0x01, 0x41, 0xf8, 0x01, 0x71,
    0x22, 0x00, 0x6a, 0x20, 0x00, 0x6a, 0x20, 0x00, 0x6a, 0x20, 0x00, 0x6a,
    0x20, 0x00, 0x6a, 0x20, 0x00, 0x6a, 0x20, 0x00, 0x6a, 0x20, 0x00, 0x6a,
    0x41, 0x1c, 0x6a, 0x21, 0x02, 0x20, 0x01, 0x41, 0x08, 0x6a, 0x21, 0x01,
    0x20, 0x05, 0x41, 0x08, 0x6a, 0x22, 0x05, 0x20, 0x06, 0x47, 0x0d, 0x00,
    0x0b, 0x20, 0x03, 0x45, 0x0d, 0x01, 0x0b, 0x03, 0x40, 0x20, 0x02, 0x20,
    0x01, 0x41, 0xff, 0x01, 0x71, 0x6a, 0x21, 0x02, 0x20, 0x01, 0x41, 0x01,
    0x6a, 0x21, 0x01, 0x20, 0x04, 0x41, 0x01, 0x6a, 0x22, 0x04, 0x20, 0x03,
    0x47, 0x0d, 0x00, 0x0b, 0x0b, 0x20, 0x02, 0x0b, 0x06, 0x00, 0x20, 0x00,
    0x24, 0x00, 0x0b, 0x04, 0x00, 0x23, 0x00, 0x0b, 0x1c, 0x00, 0x41, 0x80,
    0x08, 0x28, 0x02, 0x00, 0x45, 0x04, 0x40, 0x41, 0x84, 0x08, 0x20, 0x01,
    0x36, 0x02, 0x00, 0x41, 0x80, 0x08, 0x20, 0x00, 0x36, 0x02, 0x00, 0x0b,
    0x0b,
};

/* (func (export "reuse") (param i32) (result i32)
 *   local.get 0 i32.const 5 local.set 0 i32.add)
 *
 * reuse(10) is 15: the value on the stack is the one local.get read, not
 * whatever the slot holds by the time the add runs. A deferred local read
 * prints the slot, so it reads 5 + 5 unless the read is spilled first.
 */
/* (func (export "reuse") (param i32) (result i32)
 *   local.get 0 i32.const 7 local.set 0 i32.const 0 i32.add i32.add)
 *
 * reuse(10) is 15: the value on the stack is the one local.get read, not
 * whatever the slot holds by the time the add runs. A deferred local read
 * prints the slot, so it reads 5 + 5 unless the read is spilled first.
 */
static const unsigned char REUSE_MODULE[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60,
    0x01, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x09, 0x01, 0x05,
    0x72, 0x65, 0x75, 0x73, 0x65, 0x00, 0x00, 0x0a, 0x10, 0x01, 0x0e, 0x00,
    0x20, 0x00, 0x41, 0x05, 0x41, 0x07, 0x21, 0x00, 0x41, 0x00, 0x6a, 0x6a,
    0x0b,
};

/* A function that grows the memory and then keeps using it.
 *
 *   (func (export "growStore") (param i32 i32 i32) (result i32)
 *     local.get 0  memory.grow  drop      ;; grow by p0
 *     local.get 1  local.get 2  i32.store ;; write at p1
 *     local.get 1  i32.load)              ;; read it back
 *
 * 65 bytes. growStore(1, 70000, 12345) must be 12345: 70000 is
 * past the first page, so the store only lands if the grow refreshed the
 * generated function's own `mem` / `memsize`. */
static const unsigned char GROW_MODULE[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x01, 0x60,
    0x03, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03,
    0x01, 0x00, 0x01, 0x07, 0x0d, 0x01, 0x09, 0x67, 0x72, 0x6f, 0x77, 0x53,
    0x74, 0x6f, 0x72, 0x65, 0x00, 0x00, 0x0a, 0x15, 0x01, 0x13, 0x00, 0x20,
    0x00, 0x40, 0x00, 0x1a, 0x20, 0x01, 0x20, 0x02, 0x36, 0x02, 0x00, 0x20,
    0x01, 0x28, 0x02, 0x00, 0x0b,
};

/* An i64 constant whose high half matters.
 *
 *   (func (export "mask64") (param i64) (result i64)
 *     local.get 0  i64.const 0xfffffffc  i64.and)
 *   (func (export "allone") (result i64) i64.const -1)
 *
 * 66 bytes. mask64(0x123456789) must be 0x123456788: the constant is
 * `fc ff ff ff 0f`, i.e. -4 sign-extended, and clang emits exactly this to
 * round a count down to a multiple of four. Two things used to lose it - the
 * immediate was read into an int32_t (so the high half vanished) and the
 * emitter printed 64-bit constants through a `double` literal, where anything
 * above 2^53 rounds. Either one turns the mask into 2^64-4 and a
 * `for (i = 0; i < n; i += 4)` loop never terminates - which is what mix64
 * in EMCC_MODULE did.
 */
static const unsigned char MASK64_MODULE[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x02, 0x60,
    0x01, 0x7e, 0x01, 0x7e, 0x60, 0x00, 0x01, 0x7e, 0x03, 0x03, 0x02, 0x00,
    0x01, 0x07, 0x13, 0x02, 0x06, 0x6d, 0x61, 0x73, 0x6b, 0x36, 0x34, 0x00,
    0x00, 0x06, 0x61, 0x6c, 0x6c, 0x6f, 0x6e, 0x65, 0x00, 0x01, 0x0a, 0x12,
    0x02, 0x0b, 0x00, 0x20, 0x00, 0x42, 0xfc, 0xff, 0xff, 0xff, 0x0f, 0x83,
    0x0b, 0x04, 0x00, 0x42, 0x7f, 0x0b,
};

static const unsigned char STORE_MODULE[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    /* types: (i32,i32)->(), (i32,f64)->(), (i32)->i32, (i32)->f64 */
    0x01, 0x15, 0x04,
    0x60, 0x02, 0x7f, 0x7f, 0x00,
    0x60, 0x02, 0x7f, 0x7c, 0x00,
    0x60, 0x01, 0x7f, 0x01, 0x7f,
    0x60, 0x01, 0x7f, 0x01, 0x7c,
    /* functions */
    0x03, 0x07, 0x06, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03,
    /* memory: 1 page */
    0x05, 0x03, 0x01, 0x00, 0x01,
    /* exports */
    0x07, 0x35, 0x07,
    0x04, 0x73, 0x74, 0x33, 0x32, 0x00, 0x00,             /* st32 */
    0x03, 0x73, 0x74, 0x38, 0x00, 0x01,                   /* st8 */
    0x04, 0x73, 0x74, 0x31, 0x36, 0x00, 0x02,             /* st16 */
    0x05, 0x73, 0x74, 0x66, 0x36, 0x34, 0x00, 0x03,       /* stf64 */
    0x04, 0x6c, 0x64, 0x33, 0x32, 0x00, 0x04,             /* ld32 */
    0x05, 0x6c, 0x64, 0x66, 0x36, 0x34, 0x00, 0x05,       /* ldf64 */
    0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, /* memory */
    /* code */
    0x0a, 0x39, 0x06,
    0x09, 0x00, 0x20, 0x00, 0x20, 0x01, 0x36, 0x02, 0x00, 0x0b,  /* i32.store  */
    0x09, 0x00, 0x20, 0x00, 0x20, 0x01, 0x3a, 0x00, 0x00, 0x0b,  /* i32.store8 */
    0x09, 0x00, 0x20, 0x00, 0x20, 0x01, 0x3b, 0x01, 0x00, 0x0b,  /* i32.store16*/
    0x09, 0x00, 0x20, 0x00, 0x20, 0x01, 0x39, 0x03, 0x00, 0x0b,  /* f64.store  */
    0x07, 0x00, 0x20, 0x00, 0x28, 0x02, 0x00, 0x0b,              /* i32.load   */
    0x07, 0x00, 0x20, 0x00, 0x2b, 0x03, 0x00, 0x0b,              /* f64.load   */
};

/*
 * Cross-function calls, globals, and signatures wider than two parameters.
 *
 * (module
 *   (memory (export "memory") 1)
 *   (global $acc (mut i32) (i32.const 5))
 *   (global $k   (mut f64) (f64.const 1.5))
 *   (func $outer (param i32 i32) (result i32)      ; calls $inner twice,
 *         (i32.add (call $inner ..) (call $inner ..)))  ; which is declared later
 *   (func $inner (param i32 i32) (result i32) (i32.mul (i32.add ..) 2))
 *   (func (export "sum3")  (param i32 i32 i32) (result i32))
 *   (func (export "sum4")  (param i32 i32 i32 i32) (result i32))
 *   (func (export "mix")   (param i32 f64 i64) (result f64))
 *   (func (export "bump")  (param i32) (result i32))   acc += n
 *   (func (export "getk")  (result f64))
 *   (func (export "setk")  (param f64) (result f64))
 *   (func (export "zero")  (result i32))               no params, calls $inner
 *   (func (export "pages") (result i32))               memory.size
 *   (func (export "outer") (param i32 i32) (result i32))
 * )
 *
 * $outer calls $inner, which is defined *after* it: the translator refuses a
 * call to a function it has not compiled yet, so this module only translates
 * fully if the binding iterates to a fixpoint.
 */
static const unsigned char XFUNC_MODULE[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x2f, 0x08, 0x60,
    0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x03, 0x7f, 0x7f, 0x7f, 0x01, 0x7f,
    0x60, 0x04, 0x7f, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x03, 0x7f, 0x7c,
    0x7e, 0x01, 0x7c, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7c,
    0x60, 0x01, 0x7c, 0x01, 0x7c, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x0d, 0x0c,
    0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x07, 0x00, 0x01,
    0x05, 0x03, 0x01, 0x00, 0x01, 0x06, 0x12, 0x02, 0x7f, 0x01, 0x41, 0x05,
    0x0b, 0x7c, 0x01, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf8, 0x3f,
    0x0b, 0x07, 0x50, 0x0b, 0x04, 0x73, 0x75, 0x6d, 0x33, 0x00, 0x02, 0x04,
    0x73, 0x75, 0x6d, 0x34, 0x00, 0x03, 0x03, 0x6d, 0x69, 0x78, 0x00, 0x04,
    0x04, 0x62, 0x75, 0x6d, 0x70, 0x00, 0x05, 0x04, 0x67, 0x65, 0x74, 0x6b,
    0x00, 0x06, 0x04, 0x73, 0x65, 0x74, 0x6b, 0x00, 0x07, 0x04, 0x7a, 0x65,
    0x72, 0x6f, 0x00, 0x08, 0x05, 0x70, 0x61, 0x67, 0x65, 0x73, 0x00, 0x09,
    0x05, 0x6f, 0x75, 0x74, 0x65, 0x72, 0x00, 0x0a, 0x03, 0x73, 0x65, 0x6c,
    0x00, 0x0b, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x0a,
    0x81, 0x01, 0x0c, 0x0f, 0x00, 0x20, 0x00, 0x20, 0x01, 0x10, 0x01, 0x20,
    0x01, 0x20, 0x00, 0x10, 0x01, 0x6a, 0x0b, 0x0a, 0x00, 0x20, 0x00, 0x20,
    0x01, 0x6a, 0x41, 0x02, 0x6c, 0x0b, 0x0a, 0x00, 0x20, 0x00, 0x20, 0x01,
    0x6a, 0x20, 0x02, 0x6a, 0x0b, 0x0d, 0x00, 0x20, 0x00, 0x20, 0x01, 0x6a,
    0x20, 0x02, 0x6a, 0x20, 0x03, 0x6a, 0x0b, 0x0c, 0x00, 0x20, 0x00, 0xb7,
    0x20, 0x01, 0x20, 0x02, 0xb9, 0xa0, 0xa0, 0x0b, 0x0b, 0x00, 0x23, 0x00,
    0x20, 0x00, 0x6a, 0x24, 0x00, 0x23, 0x00, 0x0b, 0x04, 0x00, 0x23, 0x01,
    0x0b, 0x08, 0x00, 0x20, 0x00, 0x24, 0x01, 0x23, 0x01, 0x0b, 0x08, 0x00,
    0x41, 0x03, 0x41, 0x04, 0x10, 0x01, 0x0b, 0x04, 0x00, 0x3f, 0x00, 0x0b,
    0x08, 0x00, 0x20, 0x00, 0x20, 0x01, 0x10, 0x00, 0x0b, 0x0d, 0x00, 0x41,
    0xe3, 0x00, 0x1a, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0x1b, 0x0b,
};

/* Translator regressions found with vite's embedded oxc module.
 *
 * (module
 *   ;; br_if 0 to a block that carries a value: the condition is popped, the
 *   ;; value stays on the stack for the fallthrough.
 *   (func (export "count_block") (param i32) (result i32)
 *     block (result i32)
 *       i32.const 7
 *       local.get 0
 *       br_if 0
 *       drop
 *       i32.const 9
 *     end)
 *   ;; two functions with loops in one module: their C labels must not collide
 *   (func (export "loop_a") (param i32 i32) (result i32) ... sum 0..n)
 *   (func (export "loop_b") (param i32 i32) (result i32) ... sum 3*i)
 *   ;; br 1 targets the function block, which has no label - it must be a return
 *   (func (export "br_to_body") (param i32) (result i32)
 *     local.get 0
 *     if
 *       i32.const 5
 *       br 1
 *     end
 *     i32.const 6)
 *   ;; a block whose end lands right before the function's `}`
 *   (func (export "label_at_end") (result i32) block end i32.const 11)
 * )
 */
static const unsigned char REGRESS_MODULE[] = {
0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x10, 0x03, 0x60,
    0x01, 0x7f, 0x01, 0x7f, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x00,
    0x01, 0x7f, 0x03, 0x06, 0x05, 0x00, 0x01, 0x01, 0x00, 0x02, 0x07, 0x3d,
    0x05, 0x0b, 0x63, 0x6f, 0x75, 0x6e, 0x74, 0x5f, 0x62, 0x6c, 0x6f, 0x63,
    0x6b, 0x00, 0x00, 0x06, 0x6c, 0x6f, 0x6f, 0x70, 0x5f, 0x61, 0x00, 0x01,
    0x06, 0x6c, 0x6f, 0x6f, 0x70, 0x5f, 0x62, 0x00, 0x02, 0x0a, 0x62, 0x72,
    0x5f, 0x74, 0x6f, 0x5f, 0x62, 0x6f, 0x64, 0x79, 0x00, 0x03, 0x0c, 0x6c,
    0x61, 0x62, 0x65, 0x6c, 0x5f, 0x61, 0x74, 0x5f, 0x65, 0x6e, 0x64, 0x00,
    0x04, 0x0a, 0x71, 0x05, 0x0e, 0x00, 0x02, 0x7f, 0x41, 0x07, 0x20, 0x00,
    0x0d, 0x00, 0x1a, 0x41, 0x09, 0x0b, 0x0b, 0x23, 0x01, 0x02, 0x7f, 0x02,
    0x40, 0x03, 0x40, 0x20, 0x01, 0x20, 0x00, 0x4e, 0x0d, 0x01, 0x20, 0x02,
    0x20, 0x01, 0x6a, 0x21, 0x02, 0x20, 0x01, 0x41, 0x01, 0x6a, 0x21, 0x01,
    0x0c, 0x00, 0x0b, 0x0b, 0x20, 0x02, 0x0b, 0x26, 0x01, 0x02, 0x7f, 0x02,
    0x40, 0x03, 0x40, 0x20, 0x01, 0x20, 0x00, 0x4e, 0x0d, 0x01, 0x20, 0x02,
    0x20, 0x01, 0x41, 0x03, 0x6c, 0x6a, 0x21, 0x02, 0x20, 0x01, 0x41, 0x01,
    0x6a, 0x21, 0x01, 0x0c, 0x00, 0x0b, 0x0b, 0x20, 0x02, 0x0b, 0x0d, 0x00,
    0x20, 0x00, 0x04, 0x40, 0x41, 0x05, 0x0c, 0x01, 0x0b, 0x41, 0x06, 0x0b,
    0x07, 0x00, 0x02, 0x40, 0x0b, 0x41, 0x0b, 0x0b,
};

/* (module
 *   (func (export "spin")   (param i32) (result i32) (local i32)
 *         loop { local.set 1 (+ 1); br 0 })       - never returns
 *   (func (export "spin_n") (param i32) (result i32) (local i32))
 *   (func (export "add")    (param i32 i32) (result i32)) )
 */
static const unsigned char SPIN_MODULE[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x02, 0x60,
    0x01, 0x7f, 0x01, 0x7f, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x04,
    0x03, 0x00, 0x00, 0x01, 0x07, 0x17, 0x03, 0x04, 0x73, 0x70, 0x69, 0x6e,
    0x00, 0x00, 0x06, 0x73, 0x70, 0x69, 0x6e, 0x5f, 0x6e, 0x00, 0x01, 0x03,
    0x61, 0x64, 0x64, 0x00, 0x02, 0x0a, 0x39, 0x03, 0x12, 0x01, 0x01, 0x7f,
    0x03, 0x40, 0x20, 0x01, 0x41, 0x01, 0x6a, 0x21, 0x01, 0x0c, 0x00, 0x0b,
    0x20, 0x01, 0x0b, 0x1c, 0x01, 0x01, 0x7f, 0x02, 0x40, 0x03, 0x40, 0x20,
    0x01, 0x20, 0x00, 0x4e, 0x0d, 0x01, 0x20, 0x01, 0x41, 0x01, 0x6a, 0x21,
    0x01, 0x0c, 0x00, 0x0b, 0x0b, 0x20, 0x01, 0x0b, 0x07, 0x00, 0x20, 0x00,
    0x20, 0x01, 0x6a, 0x0b,
};

/* The interrupt handler: stop after this many polls. A module that never exits
   has to be stoppable, and the count is what proves the poll actually ran
   instead of the loop happening to finish. */
static int interrupt_polls;
static int interrupt_budget;

static int on_interrupt(JSRuntime *rt, void *opaque)
{
    (void)rt; (void)opaque;
    interrupt_polls++;
    return interrupt_budget > 0 && interrupt_polls >= interrupt_budget;
}

/* Evaluate src and compare the result as a string. A promise is settled first:
 * WebAssembly.compile/instantiate return promises now (the spec's contract), so a
 * test that read the return value directly would only ever see "[object
 * Promise]". The work behind them is synchronous, so the promise is already
 * settled - draining the job queue is enough to see the value. */
static void eval_and_check_string(JSContext *ctx, const char *src,
                                  const char *expected, const char *what)
{
    JSValue v = JS_Eval(ctx, src, strlen(src), "<wasm-test>", JS_EVAL_TYPE_GLOBAL);
    const char *s;

    if (JS_IsException(v)) {
        JSValue e = JS_GetException(ctx);
        s = JS_ToCString(ctx, e);
        printf("FAIL %s: exception %s\n", what, s ? s : "?");
        if (s)
            JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, e);
        failures++;
        JS_FreeValue(ctx, v);
        return;
    }
    if (JS_IsPromise(v)) {
        JSContext *job_ctx = NULL;

        while (JS_ExecutePendingJob(JS_GetRuntime(ctx), &job_ctx) > 0)
            ;
        if (JS_PromiseState(ctx, v) == JS_PROMISE_REJECTED) {
            JSValue e = JS_PromiseResult(ctx, v);

            s = JS_ToCString(ctx, e);
            printf("FAIL %s: rejected %s\n", what, s ? s : "?");
            if (s)
                JS_FreeCString(ctx, s);
            JS_FreeValue(ctx, e);
            failures++;
            JS_FreeValue(ctx, v);
            return;
        }
        {
            JSValue r = JS_PromiseResult(ctx, v);

            JS_FreeValue(ctx, v);
            v = r;
        }
    }
    s = JS_ToCString(ctx, v);
    if (!s || strcmp(s, expected) != 0) {
        printf("FAIL %s: got %s, expected %s\n", what, s ? s : "(null)", expected);
        failures++;
    }
    if (s)
        JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, v);
}

/* Evaluate src, drain the promise job queue, then compare globalThis.__result.
 * The async APIs (compileStreaming / instantiateStreaming) resolve in a job, so
 * a synchronous read would only ever see "[object Promise]". */
static void eval_and_check_async(JSContext *ctx, const char *src,
                                 const char *expected, const char *what)
{
    JSValue v = JS_Eval(ctx, src, strlen(src), "<wasm-test>", JS_EVAL_TYPE_GLOBAL);
    JSValue global, r;
    const char *s;
    int jobs = 0;

    if (JS_IsException(v)) {
        JSValue e = JS_GetException(ctx);

        s = JS_ToCString(ctx, e);
        printf("FAIL %s: exception %s\n", what, s ? s : "?");
        if (s)
            JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, e);
        failures++;
        return;
    }
    JS_FreeValue(ctx, v);
    {
        JSContext *job_ctx = NULL;

        while (JS_ExecutePendingJob(JS_GetRuntime(ctx), &job_ctx) > 0) {
            if (++jobs > 10000)
                break;
        }
    }
    global = JS_GetGlobalObject(ctx);
    r = JS_GetPropertyStr(ctx, global, "__result");
    JS_FreeValue(ctx, global);
    s = JS_ToCString(ctx, r);
    if (!s || strcmp(s, expected) != 0) {
        printf("FAIL %s: got %s, expected %s\n", what, s ? s : "(null)", expected);
        failures++;
    }
    if (s)
        JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, r);
}

/* Settle `p` and return its value, or throw its rejection reason.

   The wasm APIs return promises now (the spec's contract), while these tests
   were written against the synchronous form. The work behind them is
   synchronous, so the promise is already settled when it arrives here - one
   drain of the job queue is enough, and the unwrap is exact rather than a
   re-implementation. A rejection becomes a throw, which is what the test's
   `try { ... } catch` arms expect from the old synchronous form. */
static JSValue js_wasm_sync(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    JSContext *job_ctx = NULL;
    JSPromiseStateEnum st;

    (void)this_val;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "__wasmSync: a promise is required");
    while (JS_ExecutePendingJob(JS_GetRuntime(ctx), &job_ctx) > 0)
        ;
    st = JS_PromiseState(ctx, argv[0]);
    if (st == JS_PROMISE_REJECTED) {
        JSValue e = JS_PromiseResult(ctx, argv[0]);

        JS_Throw(ctx, e);
        return JS_EXCEPTION;
    }
    if (st != JS_PROMISE_FULFILLED)
        return JS_ThrowTypeError(ctx, "__wasmSync: promise is not settled");
    return JS_PromiseResult(ctx, argv[0]);
}

int main(void)
{
    JSRuntime *rt;
    JSContext *ctx;
    JSValue v, global, mod_ab, bad_ab, throw_ab;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    rt = JS_NewRuntime();
    CHECK(rt != NULL);
    if (!rt)
        return 1;
    ctx = JS_NewContext(rt);
    CHECK(ctx != NULL);
    if (!ctx) {
        JS_FreeRuntime(rt);
        return 1;
    }

    /* installing more than once must be harmless */
    CHECK(JS_WhaleInstallWasm(ctx) == 0);
    CHECK(JS_WhaleInstallWasmRuntime(rt) == 0);
    CHECK(JS_WhaleInstallWasm(ctx) == 0);

    global = JS_GetGlobalObject(ctx);
    mod_ab = JS_NewArrayBufferCopy(ctx, MODULE, sizeof(MODULE));
    bad_ab = JS_NewArrayBufferCopy(ctx, (const uint8_t *)"nope", 4);
    throw_ab = JS_NewArrayBufferCopy(ctx, THROW_MODULE, sizeof(THROW_MODULE));
    JS_SetPropertyStr(ctx, global, "__mod", mod_ab);
    JS_SetPropertyStr(ctx, global, "__bad", bad_ab);
    JS_SetPropertyStr(ctx, global, "__throwmod", throw_ab);
    JS_SetPropertyStr(ctx, global, "__custom",
        JS_NewArrayBufferCopy(ctx, CUSTOM_MODULE, sizeof(CUSTOM_MODULE)));
    JS_SetPropertyStr(ctx, global, "__globals",
        JS_NewArrayBufferCopy(ctx, GLOBAL_MODULE, sizeof(GLOBAL_MODULE)));
    JS_SetPropertyStr(ctx, global, "__wasmSync",
        JS_NewCFunction(ctx, js_wasm_sync, "__wasmSync", 1));
    JS_FreeValue(ctx, global);

    /* The spec's compile/instantiate return promises, and the tests below were
       written against the synchronous form they used to have. Rather than
       rewrite thirty call sites (and lose the ability to see which one broke),
       the two entry points are wrapped once: the promise is settled by the time
       __wasmSync sees it - the work is synchronous - so unwrapping is exact.

       The promise contract itself is checked separately, further down. */
    eval_and_check_string(ctx,
        "(function () {\n"
        "  var raw = WebAssembly;\n"
        "  function unwrap(p) {\n"
        "    if (!p || typeof p.then !== 'function') return p;\n"
        "    return __wasmSync(p);\n"
        "  }\n"
        "  var c = raw.compile, i = raw.instantiate;\n"
        "  WebAssembly.compile = function (b) { return unwrap(c.call(raw, b)); };\n"
        "  WebAssembly.instantiate = function (a, b) { return unwrap(i.call(raw, a, b)); };\n"
        "  return 'wrapped';\n"
        "})()",
        "wrapped", "sync wrappers");

    eval_and_check_string(ctx,
        "WebAssembly.validate(__mod) + ',' + WebAssembly.validate(__bad)",
        "true,false", "validate");

    /* Every export, through whatever path it took. */
    eval_and_check_string(ctx,
        "var seen = -1;\n"
        "var imports = { env: {\n"
        "  log: function (v) { seen = v; },\n"
        "  zero: function () { return 1234; },\n"
        "  addtwo: function (a, b) { return a + b; }\n"
        "} };\n"
        "var mod = WebAssembly.compile(__mod);\n"
        "var inst = WebAssembly.instantiate(mod, imports);\n"
        "var e = inst.exports;\n"
        "var r = [];\n"
        "r.push(e.add(40, 2));\n"
        "e.poke(16, 0x44);\n"
        "var m = new Uint8Array(e.memory.buffer);\n"
        "r.push(m[16].toString(16));\n"
        "r.push(e.peek(16));\n"
        "r.push(e.dbl(21.5));\n"
        "r.push(e.callimp(7));\n"
        "r.push(seen);\n"
        "r.push(String(e.inc64(9007199254740993n)));\n"
        "r.push(e.impzero());\n"
        "r.push(e.impadd(20, 22));\n"
        "r.push(e.grow(1));\n"
        "r.push(new Uint8Array(e.memory.buffer).length);\n"
        "JSON.stringify(r)",
        "[42,\"44\",68,43,107,7,\"9007199254740994\",1234,42,1,131072]",
        "exports");

    /* the same Module can be instantiated again, independently. The second
       instantiate relocates the engine's TCC state, which moves every function
       the first one had already bound - so this also checks that the first
       instance still works afterwards. */
    eval_and_check_string(ctx,
        "var inst2 = WebAssembly.instantiate(mod, imports);\n"
        "inst2.exports.add(1, 2) + ':' + inst.exports.add(3, 4)",
        "3:7", "re-instantiate");

    /* instantiate(bytes) returns { module, instance } */
    eval_and_check_string(ctx,
        "var pair = WebAssembly.instantiate(__mod, imports);\n"
        "pair.instance.exports.add(20, 22)",
        "42", "instantiate(bytes)");

    /* an import that throws surfaces as a JS exception, not a trap string */
    eval_and_check_string(ctx,
        "var threw = 0;\n"
        "try {\n"
        "  var ti = WebAssembly.instantiate(__throwmod, {\n"
        "    env: { fn: function () { throw new Error('from import'); } }\n"
        "  }).instance;\n"
        "  ti.exports.g();\n"
        "} catch (err) { threw = String(err); }\n"
        "threw",
        "Error: from import", "import exception");

    /* a bad module must be rejected by compile() */
    eval_and_check_string(ctx,
        "var ok = 0;\n"
        "try { WebAssembly.compile(__bad); } catch (e) { ok = 1; }\n"
        "ok",
        "1", "bad module rejected");

    /* Module introspection: exports/imports are read from the bytes without
       instantiating anything, which is how a bundler inspects a module. */
    eval_and_check_string(ctx,
        "var mm = new WebAssembly.Module(__mod);\n"
        "var ex = WebAssembly.Module.exports(mm);\n"
        "var im = WebAssembly.Module.imports(mm);\n"
        "var names = ex.map(function (e) { return e.name + ':' + e.kind; }).join(',');\n"
        "var inames = im.map(function (e) { return e.module + '/' + e.name; }).join(',');\n"
        "names + '|' + inames",
        "add:0,poke:0,peek:0,grow:0,callimp:0,dbl:0,inc64:0,impzero:0,impadd:0,memory:2"
        "|env/log,env/zero,env/addtwo",
        "Module.exports/imports");

    /* customSections returns the matching custom sections' payloads. */
    eval_and_check_string(ctx,
        "var cm = new WebAssembly.Module(__custom);\n"
        "var s = WebAssembly.Module.customSections(cm, 'producer');\n"
        "s.length + ':' + s[0].length + ':' + s[0][0]",
        "1:3:65", "Module.customSections");

    /* an empty custom section name list must not throw */
    eval_and_check_string(ctx,
        "WebAssembly.Module.customSections(new WebAssembly.Module(__mod), 'nope').length",
        "0", "customSections missing name");

    /* Streaming API: source is anything with arrayBuffer() (a Response, a
       Blob), or a raw buffer. Both return promises. */
    eval_and_check_async(ctx,
        "var src = { arrayBuffer: function () { return Promise.resolve(__mod); } };\n"
        "WebAssembly.compileStreaming(src).then(function (m) {\n"
        "  globalThis.__result = WebAssembly.Module.exports(m).length;\n"
        "});",
        "10", "compileStreaming");

    eval_and_check_async(ctx,
        "var src2 = { arrayBuffer: function () { return Promise.resolve(__mod); } };\n"
        "WebAssembly.instantiateStreaming(src2, imports).then(function (r) {\n"
        "  globalThis.__result = r.instance.exports.add(20, 22) + ':' +\n"
        "    (r.module instanceof WebAssembly.Module);\n"
        "});",
        "42:true", "instantiateStreaming");

    /* A source that rejects must reject the returned promise. */
    eval_and_check_async(ctx,
        "var bad = { arrayBuffer: function () { return Promise.reject(new Error('nope')); } };\n"
        "WebAssembly.compileStreaming(bad).then(function () { globalThis.__result = 'resolved'; },\n"
        "                                     function (e) { globalThis.__result = 'rejected:' + e.message; });",
        "rejected:nope", "compileStreaming rejection");

    /* memory.grow detaches the old buffer and hands out a new one */
    eval_and_check_string(ctx,
        "var g = WebAssembly.instantiate(__mod, imports).instance;\n"
        "var b0 = g.exports.memory.buffer;\n"
        "var n0 = b0.byteLength;\n"
        "g.exports.grow(1);\n"
        "var b1 = g.exports.memory.buffer;\n"
        "(b0 !== b1) + ':' + b0.byteLength + ':' + n0 + ':' + b1.byteLength",
        "true:0:65536:131072", "grow detaches");

    /* memory.grow as a JS method: returns the previous page count. __mod
       declares (memory 1 2), so exactly one page of headroom. */
    eval_and_check_string(ctx,
        "var gi = WebAssembly.instantiate(__mod, imports).instance;\n"
        "var mem = gi.exports.memory;\n"
        "var before = mem.buffer.byteLength / 65536;\n"
        "var prev = mem.grow(1);\n"
        "var after = mem.buffer.byteLength / 65536;\n"
        "prev + ':' + before + ':' + after",
        "1:1:2", "Memory.grow method");

    /* growing past the declared maximum answers -1 (not an exception) */
    eval_and_check_string(ctx,
        "var gm = WebAssembly.instantiate(__mod, imports).instance;\n"
        "gm.exports.memory.grow(0) + ':' + gm.exports.memory.grow(100000)",
        "1:-1", "Memory.grow over the limit");

    /* ---- store widths ---- */
    {
        JSValue g4, sab;

        g4 = JS_GetGlobalObject(ctx);
        sab = JS_NewArrayBufferCopy(ctx, STORE_MODULE, sizeof(STORE_MODULE));
        JS_SetPropertyStr(ctx, g4, "__storemod", sab);
        JS_FreeValue(ctx, g4);

        /* Every store opcode writes the width its opcode names. This is the
           bug WhaleNode hit through es-module-lexer: the translator's store
           table was shifted by two, so `i32.store` (0x36) emitted a 1-byte
           store and everything above the low byte was lost. */
        eval_and_check_string(ctx,
            "var s = WebAssembly.instantiate(__storemod, {}).instance.exports;\n"
            "var m = new Uint8Array(s.memory.buffer);\n"
            "var r = [];\n"
            /* i32.store 0x11223344 -> 44 33 22 11 */
            "s.st32(0, 0x11223344);\n"
            "r.push([m[0],m[1],m[2],m[3]].map(function(x){return x.toString(16)}).join(' '));\n"
            "r.push(s.ld32(0).toString(16));\n"
            /* i32.store8 -> only byte 0 */
            "m.fill(0); s.st8(0, 0x11223344);\n"
            "r.push([m[0],m[1],m[2],m[3]].map(function(x){return x.toString(16)}).join(' '));\n"
            /* i32.store16 -> bytes 0,1 */
            "m.fill(0); s.st16(0, 0x11223344);\n"
            "r.push([m[0],m[1],m[2],m[3]].map(function(x){return x.toString(16)}).join(' '));\n"
            /* f64.store 1.5 -> 00 00 00 00 00 00 f8 3f */
            "m.fill(0); s.stf64(0, 1.5);\n"
            "r.push([m[0],m[7]].map(function(x){return x.toString(16)}).join(' '));\n"
            "r.push(s.ldf64(0));\n"
            "JSON.stringify(r)",
            "[\"44 33 22 11\",\"11223344\",\"44 0 0 0\",\"44 33 0 0\",\"0 3f\",1.5]",
            "store widths");

        /* A single-module process is the case that used to break: the first
           module instantiated got native code and every later one did not.
           Instantiating twice must give the same answers both times. */
        eval_and_check_string(ctx,
            "var a = WebAssembly.instantiate(__storemod, {}).instance.exports;\n"
            "var b = WebAssembly.instantiate(__storemod, {}).instance.exports;\n"
            "a.st32(0, 0x11223344); b.st32(0, 0x55667788);\n"
            "a.ld32(0).toString(16) + ':' + b.ld32(0).toString(16)",
            "11223344:55667788", "two instantiations both store correctly");

    /* ---- i32 division: signed and unsigned are not the same opcode ---- */
    {
        JSValue g5, dab;

        g5 = JS_GetGlobalObject(ctx);
        dab = JS_NewArrayBufferCopy(ctx, DIV_MODULE, sizeof(DIV_MODULE));
        JS_SetPropertyStr(ctx, g5, "__divmod", dab);
        JS_FreeValue(ctx, g5);

        eval_and_check_string(ctx,
            "var d = WebAssembly.instantiate(__divmod, {}).instance.exports;\n"
            /* -1 / 2 is 2147483647 unsigned and 0 signed; -7 % 2 is 1 unsigned
               and -1 signed. */
            "d.divu(-1, 2) + ' ' + d.divs(-7, 2) + ' ' +\n"
            "d.remu(-1, 2) + ' ' + d.rems(-7, 2)",
            "2147483647 -3 1 -1", "i32 div/rem signed vs unsigned");

        /* A zero divisor traps; it must not raise SIGFPE. Before the table was
           fixed, div_s was a bare C division and killed the process here. */
        eval_and_check_string(ctx,
            "var d = WebAssembly.instantiate(__divmod, {}).instance.exports;\n"
            "function t(f) { try { f(); return 'none'; }\n"
            "  catch (e) { return e instanceof WebAssembly.RuntimeError ? 'trap' : 'wrong'; } }\n"
            "t(function(){ d.divs(1, 0) }) + ' ' + t(function(){ d.divu(1, 0) })",
            "trap trap", "i32 division by zero traps");

        /* INT_MIN / -1 overflows in C but traps in wasm. */
        eval_and_check_string(ctx,
            "var d = WebAssembly.instantiate(__divmod, {}).instance.exports;\n"
            "function t(f) { try { f(); return 'none'; }\n"
            "  catch (e) { return e instanceof WebAssembly.RuntimeError ? 'trap' : 'wrong'; } }\n"
            "t(function(){ d.divs(-2147483648, -1) })",
            "trap", "i32 INT_MIN / -1 traps");

    /* ---- the bounds check is exactly `addr + width <= memsize` ---- */
    {
        JSValue g6, bab;

        g6 = JS_GetGlobalObject(ctx);
        bab = JS_NewArrayBufferCopy(ctx, BOUND_MODULE, sizeof(BOUND_MODULE));
        JS_SetPropertyStr(ctx, g6, "__boundmod", bab);
        JS_FreeValue(ctx, g6);

        eval_and_check_string(ctx,
            "var b = WebAssembly.instantiate(__boundmod, {}).instance.exports;\n"
            "function t(f) { try { f(); return 'none'; }\n"
            "  catch (e) { return e instanceof WebAssembly.RuntimeError ? 'trap' : 'wrong'; } }\n"
            "t(function(){ b.ld8(65535) }) + ' ' + t(function(){ b.ld8(65536) }) +\n"
            "' ' + t(function(){ b.ld8(65537) }) + ' ' + t(function(){ b.ld32(65532) }) +\n"
            "' ' + t(function(){ b.ld32(65533) }) + ' ' + t(function(){ b.st8(65536, 1) })",
            "none trap trap none trap trap", "bounds check off-by-one");
    /* ---- 0xfc saturating truncations ---- */
    {
        JSValue g7, sab2;

        g7 = JS_GetGlobalObject(ctx);
        sab2 = JS_NewArrayBufferCopy(ctx, SAT_MODULE, sizeof(SAT_MODULE));
        JS_SetPropertyStr(ctx, g7, "__satmod", sab2);
        JS_FreeValue(ctx, g7);

        eval_and_check_string(ctx,
            "var s = WebAssembly.instantiate(__satmod, {}).instance.exports;\n"
            "var f = Math.fround;\n"
            "s.sat32_s_f32(NaN) + ' ' + s.sat32_s_f32(Infinity) + ' ' +\n"
            "s.sat32_s_f32(-Infinity) + ' ' + s.sat32_s_f32(f(1e30)) + ' ' +\n"
            "s.sat32_u_f32(f(-1)) + ' ' + s.sat32_u_f32(f(1e30)) + ' ' +\n"
            "s.sat32_s_f64(1e300) + ' ' + s.sat32_u_f64(-1e300) + ' ' +\n"
            "String(s.sat64_s_f64(1e300)) + ' ' + String(s.sat64_u_f64(-1e300))",
            "0 2147483647 -2147483648 2147483647 0 -1 2147483647 0 "
            "9223372036854775807 0",
            "0xfc saturating truncations");
    }

    }

    }

    }

    /* ---- a deferred local read is a value, not a reference ---- */
    {
        JSValue g9, rab;

        g9 = JS_GetGlobalObject(ctx);
        rab = JS_NewArrayBufferCopy(ctx, REUSE_MODULE, sizeof(REUSE_MODULE));
        JS_SetPropertyStr(ctx, g9, "__reusemod", rab);
        JS_FreeValue(ctx, g9);

        /* local.get 0 pushes 10; local.tee 0 then writes 5 into the slot; the
           i32.add must still see the 10. Printing the slot where the value is
           used would give 5 + 5 = 10. */
        eval_and_check_string(ctx,
            "var u = WebAssembly.instantiate(__reusemod, {}).instance.exports;\r\n"
            "String(u.reuse(10))",
            "15", "a pending local read survives a write to its slot");
    }

    /* ---- memory.grow from translated code, then keep using the memory ---- */
    {
        JSValue gg, gab;

        gg = JS_GetGlobalObject(ctx);
        gab = JS_NewArrayBufferCopy(ctx, GROW_MODULE, sizeof(GROW_MODULE));
        JS_SetPropertyStr(ctx, gg, "__growmod", gab);
        JS_FreeValue(ctx, gg);

        /* 70000 is past the first page, so the store can only land if the grow
           wrote the new block back into the generated function's own mem and
           memsize locals. The old refusal cost the whole function. */
        eval_and_check_string(ctx,
            "var w = WebAssembly.instantiate(__growmod, {}).instance.exports;\n"
            "String(w.growStore(1, 70000, 12345))",
            "12345", "memory.grow then access");
    }

    /* ---- a real emcc module: shifts, a counted loop, a reused slot ---- */
    {
        JSValue g8, eab;

        g8 = JS_GetGlobalObject(ctx);
        eab = JS_NewArrayBufferCopy(ctx, EMCC_MODULE, sizeof(EMCC_MODULE));
        JS_SetPropertyStr(ctx, g8, "__emccmod", eab);
        JS_FreeValue(ctx, g8);

        eval_and_check_string(ctx,
            "var q = WebAssembly.instantiate(__emccmod, {}).instance.exports;\r\n"
            "String(q.mix(12345, 1000))",
            "-16653902", "emcc: shift right inside a loop");
        eval_and_check_string(ctx,
            "String(q.mix64(12345n, 1000))",
            "1905971249348226816", "emcc: 64-bit shift right");
        /* The loop exits through a conditional back edge, which is the shape
           that used to spin forever. */
        eval_and_check_string(ctx,
            "String(q.sum8(1000)) + ':' + String(q.sum8(0)) + ':' +"
            " String(q.sum8(1))",
            "124716:0:0", "emcc: a counted loop terminates");
    }

    /* ---- an i64 constant whose high half matters ---- */
    {
        JSValue gk, kab;

        gk = JS_GetGlobalObject(ctx);
        kab = JS_NewArrayBufferCopy(ctx, MASK64_MODULE, sizeof(MASK64_MODULE));
        JS_SetPropertyStr(ctx, gk, "__mask64", kab);
        JS_FreeValue(ctx, gk);

        /* 0xfffffffc has to survive as a 64-bit -4. Truncated to 32 bits it
           becomes 0, and printed through a double it becomes 2^64-4; either
           way the `i < (n & ~3)` loop it exists for stops terminating. */
        eval_and_check_string(ctx,
            "var k = WebAssembly.instantiate(__mask64, {}).instance.exports;\n"
            "String(k.mask64(0x123456789n)) + ':' + String(k.allone())",
            "591751048:-1", "i64.const with the high half set");
    }

    /* ---- cross-function calls, globals, wide signatures ---- */
    {
        JSValue g3, xab;

        g3 = JS_GetGlobalObject(ctx);
        xab = JS_NewArrayBufferCopy(ctx, XFUNC_MODULE, sizeof(XFUNC_MODULE));
        JS_SetPropertyStr(ctx, g3, "__xfunc", xab);
        JS_FreeValue(ctx, g3);

        /* $outer calls $inner, defined after it: this only translates if the
           binding iterates to a fixpoint. $inner(a,b) is (a+b)*2, so
           outer(1,2) = 6 + 6. */
        eval_and_check_string(ctx,
            "var xi = WebAssembly.instantiate(__xfunc, {}).instance;\n"
            "xi.exports.outer(1, 2)",
            "12", "call to a later sibling");

        /* Signatures the old hand-written dispatcher did not cover. */
        eval_and_check_string(ctx,
            "xi.exports.sum3(1, 2, 3) + ':' + xi.exports.sum4(1, 2, 3, 4)",
            "6:10", "3 and 4 parameters");

        /* A mixed signature in both directions: i32 -> f64 and i64 -> f64. */
        eval_and_check_string(ctx,
            "xi.exports.mix(2, 3.5, 4n)",
            "9.5", "mixed parameter types");

        /* Globals: read-modify-write across calls, so the shadow and wasm3's
           copy have to stay in step. acc starts at 5. */
        eval_and_check_string(ctx,
            "xi.exports.bump(10) + ':' + xi.exports.bump(1)",
            "15:16", "i32 global");

        eval_and_check_string(ctx,
            "xi.exports.getk() + ':' + xi.exports.setk(2.25) + ':' + xi.exports.getk()",
            "1.5:2.25:2.25", "f64 global");

        /* No parameters at all, with a call in the body. */
        eval_and_check_string(ctx,
            "xi.exports.zero() + ':' + xi.exports.pages()",
            "14:1", "zero-parameter function");

        /* drop and select, both of which clang emits constantly */
        eval_and_check_string(ctx,
            "xi.exports.sel(11, 22, 1) + ':' + xi.exports.sel(11, 22, 0)",
            "11:22", "drop and select");
    }

    /* Exported globals: a real WebAssembly.Global-shaped object with `.value`,
       which is what an emscripten/assemblyscript module exports as __heap_base
       and what vite's es-module-lexer reads on its first parse. */
    eval_and_check_string(ctx,
        "var xg = WebAssembly.instantiate(__globals, {}).instance.exports;\n"
        "xg.acc.value + ',' + xg.k.value + ',' + xg.getacc()",
        "5,1.5,5", "exported globals readable");

    /* a mutable exported global can be written and the wasm sees it */
    eval_and_check_string(ctx,
        "var xg2 = WebAssembly.instantiate(__globals, {}).instance.exports;\n"
        "xg2.acc.value = 40;\n"
        "xg2.acc.value + ',' + xg2.getacc()",
        "40,40", "mutable exported global");

    /* an immutable one ignores the write (silently in sloppy mode; the value
       stays what the module initialised it to) */
    eval_and_check_string(ctx,
        "var xg3 = WebAssembly.instantiate(__globals, {}).instance.exports;\n"
        "var before = xg3.k.value;\n"
        "var ok = 0;\n"
        "try { xg3.k.value = 1; } catch (e) { ok = 1; }\n"
        "ok + ':' + (xg3.k.value === before)",
        "0:true", "immutable exported global");


    /* ---- translator regressions (vite's embedded oxc module) ---- */
    {
        JSValue g4, rab;

        g4 = JS_GetGlobalObject(ctx);
        rab = JS_NewArrayBufferCopy(ctx, REGRESS_MODULE, sizeof(REGRESS_MODULE));
        JS_SetPropertyStr(ctx, g4, "__regress", rab);
        JS_FreeValue(ctx, g4);

        /* br_if 0 to a value-carrying block: taken -> 7, not taken -> 9 */
        eval_and_check_string(ctx,
            "var rg = WebAssembly.instantiate(__regress, {}).instance;\n"
            "rg.exports.count_block(1) + ':' + rg.exports.count_block(0)",
            "7:9", "br_if to a value-carrying block");

        /* two loops in one module: the second one's labels must not collide */
        eval_and_check_string(ctx,
            "rg.exports.loop_a(10, 0) + ':' + rg.exports.loop_b(10, 0)",
            "45:135", "two loops in one module");

        /* br to the function block becomes a return */
        eval_and_check_string(ctx,
            "rg.exports.br_to_body(1) + ':' + rg.exports.br_to_body(0)",
            "5:6", "br to the function block");

        /* a label that lands right before the closing brace */
        eval_and_check_string(ctx,
            "rg.exports.label_at_end()",
            "11", "label at end of block");
    }

    /* ---- interrupt: a wasm loop that never exits must be stoppable ---- */
    {
        JSValue spin_ab, g2;
        JSValue r;
        int32_t n;

        g2 = JS_GetGlobalObject(ctx);
        spin_ab = JS_NewArrayBufferCopy(ctx, SPIN_MODULE, sizeof(SPIN_MODULE));
        JS_SetPropertyStr(ctx, g2, "__spin", spin_ab);
        JS_FreeValue(ctx, g2);

        /* First: a finite loop under the same metering still returns the right
           answer. That is the control for the test below - if metering or the
           suspend/resume path broke ordinary execution, this would show it. */
        eval_and_check_string(ctx,
            "var si = WebAssembly.instantiate(__spin, {}).instance;\n"
            "si.exports.spin_n(100000) + ':' + si.exports.add(20, 22)",
            "100000:42", "metered loop still runs");

        /* Now the infinite one. The handler asks to stop after a few polls;
           without the poll the call never comes back at all. The error is
           deliberately uncatchable - the same as the engine's own interrupt -
           so it comes out of JS_Eval rather than into a JS catch block. */
        interrupt_polls = 0;
        interrupt_budget = 3;
        JS_SetInterruptHandler(rt, on_interrupt, NULL);

        r = JS_Eval(ctx,
            "var si2 = WebAssembly.instantiate(__spin, {}).instance;\n"
            "si2.exports.spin(1)",
            strlen("var si2 = WebAssembly.instantiate(__spin, {}).instance;\n"
                   "si2.exports.spin(1)"),
            "<wasm-test>", JS_EVAL_TYPE_GLOBAL);
        JS_SetInterruptHandler(rt, NULL, NULL);

        printf("interrupt: polls=%d (expected >=3)\n", interrupt_polls);
        CHECK(interrupt_polls >= 3);
        if (JS_IsException(r)) {
            JSValue e = JS_GetException(ctx);
            const char *s = JS_ToCString(ctx, e);
            const char *msg = s ? s : "";

            printf("  raised: %s\n", msg);
            CHECK(strstr(msg, "interrupted") != NULL);
            if (s)
                JS_FreeCString(ctx, s);
            JS_FreeValue(ctx, e);
        } else {
            printf("FAIL interrupt: the infinite loop returned\n");
            failures++;
        }
        JS_FreeValue(ctx, r);

        /* The stopped instance refuses further calls rather than resuming a
           half-executed frame; a fresh instantiation is unaffected. */
        eval_and_check_string(ctx,
            "var blocked = 0;\n"
            "try { si2.exports.spin_n(10); } catch (e) { blocked = 1; }\n"
            "blocked + ':' + WebAssembly.instantiate(__spin, {}).instance.exports.spin_n(10)",
            "1:10", "interrupted instance retired");
        (void)n;
    }

    /* drop everything: the finalizers have to release the wasm runtimes */
    v = JS_Eval(ctx,
                "mod = inst = inst2 = pair = g = e = m = si = si2 = null; 'ok'",
                strlen("mod = inst = inst2 = pair = g = e = m = si = si2 = null; 'ok'"),
                "<wasm-test>", JS_EVAL_TYPE_GLOBAL);
    JS_FreeValue(ctx, v);
    JS_RunGC(rt);

    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);

    if (failures) {
        printf("whale wasm test: %d FAILED\n", failures);
        return 1;
    }
    printf("whale wasm test: ok\n");
    return 0;
}
