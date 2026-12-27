#ifndef EGOMOD_THUMB_HOOK_H
#define EGOMOD_THUMB_HOOK_H

#include <stdint.h>
#include <stddef.h>

/*
 * Lightweight ARMv7 Thumb-2 inline hooker for ET_EXEC targets.
 *
 * Installs an 8-byte Thumb-2 absolute jump at a 4-byte-aligned Thumb function:
 *   ldr.w pc, [pc, #0]    ; 0xf8df 0xf000
 *   .word (replacement | 1)
 *
 * Copies a complete instruction-aligned prefix (>= 8 bytes) into an executable
 * trampoline, relocating PC-relative Thumb LDR (T1/T2) if encountered, and
 * appends a jump back to (target + copied_len) | 1.
 */
typedef struct {
    uintptr_t target_addr;    /* Even address of Thumb function */
    void     *trampoline;     /* Callable Thumb function pointer (bit 0 set) */
    uint8_t   orig_bytes[16];
    size_t    copied_len;
    int       active;
} thumb_hook_t;

/*
 * Install an inline hook at even Thumb address `target_even`.
 * `replacement` is a normal C function pointer (compiled as Thumb or ARM).
 * Returns 0 on success, negative on error.
 * If `need_trampoline` is 0, skips building a trampoline (for full replacements).
 */
int thumb_hook_install(thumb_hook_t *hk,
                       uintptr_t target_even,
                       void *replacement,
                       int need_trampoline);

#endif /* EGOMOD_THUMB_HOOK_H */
