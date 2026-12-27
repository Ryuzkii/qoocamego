#include "thumb_hook.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

static uint8_t *g_tramp_page = NULL;
static size_t   g_tramp_used = 0;
static size_t   g_tramp_cap  = 0;

static int is_thumb32(uint16_t hw1) {
    uint16_t top = hw1 & 0xF800;
    return (top == 0xE800 || top == 0xF000 || top == 0xF800);
}

static void *alloc_tramp(size_t sz) {
    sz = (sz + 15) & ~(size_t)15;
    if (!g_tramp_page || g_tramp_used + sz > g_tramp_cap) {
        size_t page_sz = (size_t)sysconf(_SC_PAGESIZE);
        if (page_sz < 4096) page_sz = 4096;
        void *p = mmap(NULL, page_sz,
                       PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return NULL;
        g_tramp_page = (uint8_t *)p;
        g_tramp_used = 0;
        g_tramp_cap  = page_sz;
    }
    void *ret = g_tramp_page + g_tramp_used;
    g_tramp_used += sz;
    return ret;
}

static void emit_hw(uint8_t *buf, size_t *pos, uint16_t hw) {
    buf[*pos]     = (uint8_t)(hw & 0xFF);
    buf[*pos + 1] = (uint8_t)(hw >> 8);
    *pos += 2;
}

static void emit_u32(uint8_t *buf, size_t *pos, uint32_t w) {
    memcpy(buf + *pos, &w, 4);
    *pos += 4;
}

/* Emit Thumb-2 MOVW rD, #imm16 */
static void emit_movw(uint8_t *buf, size_t *pos, uint32_t rd, uint16_t imm16) {
    uint32_t imm4 = (imm16 >> 12) & 0xF;
    uint32_t i    = (imm16 >> 11) & 0x1;
    uint32_t imm3 = (imm16 >> 8)  & 0x7;
    uint32_t imm8 = imm16 & 0xFF;
    uint16_t hw1  = (uint16_t)(0xF240 | (i << 10) | imm4);
    uint16_t hw2  = (uint16_t)((imm3 << 12) | (rd << 8) | imm8);
    emit_hw(buf, pos, hw1);
    emit_hw(buf, pos, hw2);
}

/* Emit Thumb-2 MOVT rD, #imm16 */
static void emit_movt(uint8_t *buf, size_t *pos, uint32_t rd, uint16_t imm16) {
    uint32_t imm4 = (imm16 >> 12) & 0xF;
    uint32_t i    = (imm16 >> 11) & 0x1;
    uint32_t imm3 = (imm16 >> 8)  & 0x7;
    uint32_t imm8 = imm16 & 0xFF;
    uint16_t hw1  = (uint16_t)(0xF2C0 | (i << 10) | imm4);
    uint16_t hw2  = (uint16_t)((imm3 << 12) | (rd << 8) | imm8);
    emit_hw(buf, pos, hw1);
    emit_hw(buf, pos, hw2);
}

/* Emit Thumb-2 LDR.W PC, [PC, #0]; .word dst (ensures 4-byte alignment) */
static void emit_abs_jump(uint8_t *buf, size_t *pos, uint32_t dst) {
    if (((uintptr_t)(buf + *pos) & 3) != 0) {
        emit_hw(buf, pos, 0xBF00); /* NOP */
    }
    emit_hw(buf, pos, 0xF8DF);
    emit_hw(buf, pos, 0xF000);
    emit_u32(buf, pos, dst);
}

static int make_rwx(uintptr_t addr, size_t len) {
    size_t page_sz = (size_t)sysconf(_SC_PAGESIZE);
    uintptr_t start = addr & ~(page_sz - 1);
    uintptr_t end   = (addr + len + page_sz - 1) & ~(page_sz - 1);
    return mprotect((void *)start, end - start, PROT_READ | PROT_WRITE | PROT_EXEC);
}

int thumb_hook_install(thumb_hook_t *hk,
                       uintptr_t target_even,
                       void *replacement,
                       int need_trampoline) {
    if (!hk || (target_even & 3) != 0 || !replacement) {
        return -1;
    }
    memset(hk, 0, sizeof(*hk));
    hk->target_addr = target_even;

    const uint8_t *src = (const uint8_t *)target_even;
    size_t copied = 0;

    if (need_trampoline) {
        uint8_t *tramp = (uint8_t *)alloc_tramp(96);
        if (!tramp) return -2;
        size_t tpos = 0;
        uint32_t lit_val[16] = {0};
        uint8_t  lit_ok[16]  = {0};

        while (copied < 8) {
            uint16_t hw1;
            memcpy(&hw1, src + copied, 2);
            uintptr_t insn_pc = target_even + copied;

            if (is_thumb32(hw1)) {
                uint16_t hw2;
                memcpy(&hw2, src + copied + 2, 2);

                /* Check LDR.W rT, [pc, #+/-imm12] : hw1 = 1111 1000 U101 1111 */
                if ((hw1 & 0xFF7F) == 0xF85F) {
                    uint32_t u    = (hw1 >> 7) & 1;
                    uint32_t rt   = (hw2 >> 12) & 0xF;
                    uint32_t imm  = hw2 & 0xFFF;
                    uintptr_t base = (insn_pc + 4) & ~(uintptr_t)3;
                    uintptr_t pool = u ? (base + imm) : (base - imm);
                    uint32_t val;
                    memcpy(&val, (const void *)pool, 4);
                    lit_val[rt] = val;
                    lit_ok[rt]  = 1;
                    emit_movw(tramp, &tpos, rt, (uint16_t)(val & 0xFFFF));
                    emit_movt(tramp, &tpos, rt, (uint16_t)(val >> 16));
                } else {
                    emit_hw(tramp, &tpos, hw1);
                    emit_hw(tramp, &tpos, hw2);
                }
                copied += 4;
            } else {
                /* Check 16-bit LDR rT, [pc, #imm8*4] : 0100 1 rT imm8 */
                if ((hw1 & 0xF800) == 0x4800) {
                    uint32_t rt   = (hw1 >> 8) & 0x7;
                    uint32_t imm  = (hw1 & 0xFF) << 2;
                    uintptr_t pool = ((insn_pc + 4) & ~(uintptr_t)3) + imm;
                    uint32_t val;
                    memcpy(&val, (const void *)pool, 4);
                    lit_val[rt] = val;
                    lit_ok[rt]  = 1;
                    emit_movw(tramp, &tpos, rt, (uint16_t)(val & 0xFFFF));
                    emit_movt(tramp, &tpos, rt, (uint16_t)(val >> 16));
                } else if ((hw1 & 0xFF78) == 0x4478) {
                    /* 16-bit ADD rD, pc (Rm == 15): 0100 0100 DN 1111 Rd3 */
                    uint32_t rd = ((hw1 & 0x80) >> 4) | (hw1 & 0x7);
                    if (lit_ok[rd]) {
                        uint32_t resolved = (uint32_t)(insn_pc + 4 + lit_val[rd]);
                        emit_movw(tramp, &tpos, rd, (uint16_t)(resolved & 0xFFFF));
                        emit_movt(tramp, &tpos, rd, (uint16_t)(resolved >> 16));
                        lit_ok[rd] = 0;
                    } else {
                        emit_hw(tramp, &tpos, hw1);
                    }
                } else {
                    emit_hw(tramp, &tpos, hw1);
                }
                copied += 2;
            }
        }

        emit_abs_jump(tramp, &tpos, (uint32_t)((target_even + copied) | 1));
        __builtin___clear_cache((char *)tramp, (char *)(tramp + tpos));
        hk->trampoline = (void *)((uintptr_t)tramp | 1);
    } else {
        copied = 8;
    }

    memcpy(hk->orig_bytes, src, copied);
    hk->copied_len = copied;

    if (make_rwx(target_even, 16) != 0) {
        return -3;
    }

    uint8_t patch[8];
    size_t ppos = 0;
    emit_hw(patch, &ppos, 0xF8DF);
    emit_hw(patch, &ppos, 0xF000);
    emit_u32(patch, &ppos, (uint32_t)(uintptr_t)replacement);

    memcpy((void *)target_even, patch, 8);
    __builtin___clear_cache((char *)target_even, (char *)(target_even + 8));

    hk->active = 1;
    return 0;
}
