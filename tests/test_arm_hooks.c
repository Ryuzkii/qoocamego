#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <dlfcn.h>
#include "../src/thumb_hook.h"

/* Target function 1: clean Thumb-2 prologue */
__attribute__((noinline, aligned(4)))
static int target_clean(int a, int b) {
    volatile int x = a * 3 + b * 7;
    return x + 11;
}

/* Target function 2: forces a literal pool LDR + ADD pc in first 8 bytes */
static volatile int g_magic_val = 4200;
__attribute__((noinline, aligned(4)))
static int target_pcrel(int a) {
    /* Large constant forces Thumb LDR rX, [pc, #imm] */
    volatile int k = 0x1234567;
    return a + g_magic_val + (k & 0xFF);
}

static thumb_hook_t hk1, hk2;

static int hook_clean(int a, int b) {
    typedef int (*fn_t)(int, int);
    int orig = ((fn_t)hk1.trampoline)(a, b);
    return orig + 1000;
}

static int hook_pcrel(int a) {
    typedef int (*fn_t)(int);
    int orig = ((fn_t)hk2.trampoline)(a);
    return orig + 500;
}

static int diopter_t_to_mm(double t, int min_mm, int max_mm) {
    double inv_min = 1.0 / (double)min_mm;
    double inv_max = 1.0 / (double)max_mm;
    double inv_d   = inv_min * (1.0 - t) + inv_max * t;
    int mm = (int)lround(1.0 / inv_d);
    if (mm < min_mm) mm = min_mm;
    if (mm > max_mm) mm = max_mm;
    return mm;
}

static double diopter_mm_to_t(int mm, int min_mm, int max_mm) {
    double inv_min = 1.0 / (double)min_mm;
    double inv_max = 1.0 / (double)max_mm;
    return (inv_min - 1.0 / (double)mm) / (inv_min - inv_max);
}

int main(void) {
    printf("[TEST] Starting ARMv7 Thumb-2 egomod verification under camera glibc 2.30...\n");

    /* 1. Verify Thumb-2 inline hook + trampoline on clean function */
    int orig1 = target_clean(5, 6);
    uintptr_t addr1 = (uintptr_t)&target_clean & ~(uintptr_t)1;
    int r1 = thumb_hook_install(&hk1, addr1, (void *)&hook_clean, 1);
    if (r1 != 0) {
        fprintf(stderr, "FAIL: thumb_hook_install(target_clean) rc=%d\n", r1);
        return 1;
    }
    int hooked1 = target_clean(5, 6);
    if (hooked1 != orig1 + 1000) {
        fprintf(stderr, "FAIL: hooked1=%d expected=%d\n", hooked1, orig1 + 1000);
        return 1;
    }
    printf("  [PASS] Thumb-2 clean prologue hook & trampoline: orig=%d -> hooked=%d\n", orig1, hooked1);

    /* 2. Verify Thumb-2 inline hook + PC-rel relocation */
    int orig2 = target_pcrel(10);
    uintptr_t addr2 = (uintptr_t)&target_pcrel & ~(uintptr_t)1;
    int r2 = thumb_hook_install(&hk2, addr2, (void *)&hook_pcrel, 1);
    if (r2 != 0) {
        fprintf(stderr, "FAIL: thumb_hook_install(target_pcrel) rc=%d\n", r2);
        return 1;
    }
    int hooked2 = target_pcrel(10);
    if (hooked2 != orig2 + 500) {
        fprintf(stderr, "FAIL: hooked2=%d expected=%d\n", hooked2, orig2 + 500);
        return 1;
    }
    printf("  [PASS] Thumb-2 PC-rel prologue hook & trampoline: orig=%d -> hooked=%d\n", orig2, hooked2);

    /* 3. Verify optical diopter curve (80mm..5000mm) monotonicity & round-trip */
    int prev = 0;
    for (int i = 0; i <= 100; i++) {
        double t = (double)i / 100.0;
        int mm = diopter_t_to_mm(t, 80, 5000);
        if (mm < prev) {
            fprintf(stderr, "FAIL: non-monotonic at i=%d: %d < %d\n", i, mm, prev);
            return 1;
        }
        prev = mm;
    }
    if (diopter_t_to_mm(0.0, 80, 5000) != 80 || diopter_t_to_mm(1.0, 80, 5000) != 5000) {
        fprintf(stderr, "FAIL: endpoints mismatch\n");
        return 1;
    }
    double rt_t = diopter_mm_to_t(300, 80, 5000);
    int rt_mm = diopter_t_to_mm(rt_t, 80, 5000);
    if (abs(rt_mm - 300) > 1) {
        fprintf(stderr, "FAIL: round-trip 300mm -> t=%.4f -> %dmm\n", rt_t, rt_mm);
        return 1;
    }
    printf("  [PASS] Optical diopter curve [80mm..5000mm]: t=0->80mm, t=0.5->%dmm, t=0.8->%dmm, t=1->5000mm\n",
           diopter_t_to_mm(0.5, 80, 5000), diopter_t_to_mm(0.8, 80, 5000));

    /* 4. Verify dlopen of both .so libraries against camera rootfs glibc 2.30 (RTLD_NOW!) */
    void *h1 = dlopen("./build/libegomod_eagle.so", RTLD_NOW);
    if (!h1) {
        fprintf(stderr, "FAIL: dlopen(libegomod_eagle.so): %s\n", dlerror());
        return 1;
    }
    void *h2 = dlopen("./build/libegomod_cardv.so", RTLD_NOW);
    if (!h2) {
        fprintf(stderr, "FAIL: dlopen(libegomod_cardv.so): %s\n", dlerror());
        return 1;
    }
    printf("  [PASS] dlopen(RTLD_NOW) succeeded for libegomod_eagle.so & libegomod_cardv.so on camera glibc 2.30!\n");
    dlclose(h2);
    dlclose(h1);
    return 0;
}
