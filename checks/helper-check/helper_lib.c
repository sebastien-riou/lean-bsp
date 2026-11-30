/* helper-check, the helpers' side: app_helper_main and what it runs, compiled with -flto into an
 * archive (build-lib), the way crypto-benchmark's library defines app_helper_main. If the archive's
 * definition lost to the BSP's weak default, a helper would return at once and the checks of
 * app_main.c would fail. On a helper, only bsp_cycle_count, bsp_cpu_freq_hz and bsp_core_index are
 * called. */
#include "bsp_api.h"
#include "hc.h"

static const uint32_t table[2048] = {[0] = 1u, [1] = 2u, [2047] = 3u}; /* 8 KiB in flash */

__attribute__((noinline)) uint32_t hc_flash_sum(void) {
    uint32_t sum = 0;
    for (unsigned i = 0; i < sizeof table / sizeof table[0]; i++) sum = sum * 31u + table[i] + i;
    return sum;
}

__attribute__((noinline)) uint32_t hc_busy_loop(uint32_t n) {
    uint32_t x = 1;
    for (uint32_t i = 0; i < n; i++) {
        x = x * 1664525u + 1013904223u;
        __asm volatile("" : "+r"(x));
    }
    return x;
}

/* The faulting instruction is the function's first, so the application core knows which pc the
 * fault report must give. */
__attribute__((naked, noinline)) void hc_fault_point(void) {
#ifdef __arm__
    __asm volatile("udf #0x42");
#else
    __asm volatile(".word 0");
#endif
}

__attribute__((noinline)) static uint32_t deep(uint32_t n) {
    volatile uint8_t frame[64];
    frame[0] = (uint8_t)n;
    return n ? deep(n - 1) + frame[0] : 0;
}

void app_helper_main(unsigned helper, void *ctx) {
    hc_shared_t *s = ctx;
    (void)helper;
    s->core_index = bsp_core_index();
    s->running = 1u;
    switch (s->op) {
    case HC_OP_COUNT:
        for (uint32_t i = 0; i < s->n; i++) __atomic_fetch_add(&s->counter, 1u, __ATOMIC_SEQ_CST);
        break;
    case HC_OP_PINGPONG:
        for (uint32_t r = 0; r < s->n; r++) {
            while (__atomic_load_n(&s->turn, __ATOMIC_SEQ_CST) != 1u) HC_WFE();
            __atomic_store_n(&s->turn, 0u, __ATOMIC_SEQ_CST);
            HC_SEV();
        }
        break;
    case HC_OP_FLASH:
        while (!__atomic_load_n(&s->stop, __ATOMIC_SEQ_CST)) {
            if (hc_flash_sum() != s->expected_sum) s->wrong_sums++;
            s->sums++;
        }
        break;
    case HC_OP_CYCLES: {
        __atomic_store_n(&s->phase, 1u, __ATOMIC_SEQ_CST);
        const uint32_t c0 = bsp_cycle_count();
        (void)hc_busy_loop(HC_LOOP);
        const uint32_t c1 = bsp_cycle_count();
        __atomic_store_n(&s->phase, 2u, __ATOMIC_SEQ_CST);
        s->cycles = c1 - c0;
        s->freq = bsp_cpu_freq_hz();
        break;
    }
    case HC_OP_SPIN:
        while (!__atomic_load_n(&s->stop, __ATOMIC_SEQ_CST)) (void)hc_busy_loop(16u);
        break;
    case HC_OP_WAIT:
        while (!__atomic_load_n(&s->stop, __ATOMIC_SEQ_CST)) HC_WFE();
        break;
    case HC_OP_FAULT:
        hc_fault_point();
        break;
    case HC_OP_OVERFLOW:
        s->counter = deep(1000000u);
        break;
    default:
        break;
    }
}
