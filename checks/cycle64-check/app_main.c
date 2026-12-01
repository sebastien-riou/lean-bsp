/* cycle64-check: checks a BSP's 64-bit cycle count (contract 1.8, primitive cpu_cycle_counter64) on
 * the board, with interrupts masked throughout:
 *  - it is bsp_cycle_count's counter: the low 32 bits of each reading fall between the two
 *    bsp_cycle_count() readings around it;
 *  - it only moves forward;
 *  - it times one span longer than 2^32 cycles: bsp_delay_ms(CC_SPAN_MS), by default the time
 *    of 1.25 * 2^32 cycles at bsp_cpu_freq_hz(), must read as that many cycles within 1 %.
 * The last line is "cycle64-check done" when every check passed, "cycle64-check FAILED" otherwise.
 * No timeouts: the host's run has one. */
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>

#include "bsp_api.h"

#ifndef LEAN_BSP_CYCLE_COUNT64
#error "cycle64-check needs a target with the 64-bit cycle count (lean-bsp defines LEAN_BSP_CYCLE_COUNT64)"
#endif

static unsigned failures;

static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += !ok;
}

/* interrupts masked: the contract has no primitive for it, so per architecture */
static uint32_t irq_mask(void) {
#if defined(__arm__)
    uint32_t primask;
    __asm volatile("mrs %0, primask\n\tcpsid i" : "=r"(primask)::"memory");
    return primask;
#elif defined(__riscv)
    unsigned long mstatus;
    __asm volatile("csrrci %0, mstatus, 8" : "=r"(mstatus)::"memory");
    return (uint32_t)(mstatus & 8u);
#else
    return 0; /* a host process: nothing to mask */
#endif
}

static void irq_restore(uint32_t saved) {
#if defined(__arm__)
    __asm volatile("msr primask, %0" ::"r"(saved) : "memory");
#elif defined(__riscv)
    if (saved) __asm volatile("csrsi mstatus, 8" ::: "memory");
#else
    (void)saved;
#endif
}

static bool same_counter(unsigned rounds) {
    for (unsigned i = 0; i < rounds; i++) {
        uint32_t before = bsp_cycle_count();
        uint64_t wide = bsp_cycle_count64();
        uint32_t after = bsp_cycle_count();
        if ((uint32_t)wide - before > after - before) {
            printf("info %" PRIu32 " <= %" PRIu32 " <= %" PRIu32 " does not hold (modulo 2^32)\n", before,
                   (uint32_t)wide, after);
            return false;
        }
    }
    return true;
}

static bool forward(unsigned rounds) {
    uint64_t last = bsp_cycle_count64();
    for (unsigned i = 0; i < rounds; i++) {
        uint64_t now = bsp_cycle_count64();
        if (now < last) {
            printf("info 0x%016" PRIx64 " then 0x%016" PRIx64 "\n", last, now);
            return false;
        }
        last = now;
    }
    return true;
}

void app_init(void) {}

int app_main(void) {
    uint32_t freq = bsp_cpu_freq_hz();
#ifdef CC_SPAN_MS
    uint32_t span_ms = CC_SPAN_MS;
#else
    uint32_t span_ms = freq ? (uint32_t)((5ull << 30) * 1000u / freq + 1u) : 0; /* 1.25 * 2^32 cycles */
#endif
    printf("cycle64-check: bsp_cpu_freq_hz() = %" PRIu32 " Hz, a span of %" PRIu32 " ms, interrupts masked\n",
           freq, span_ms);
    check(freq != 0, "bsp_cpu_freq_hz() is known");

    uint32_t saved = irq_mask();
    bool same = same_counter(1000);
    bool fwd = forward(1000);
    uint64_t w0 = bsp_cycle_count64();
    uint32_t n0 = bsp_cycle_count();
    bsp_delay_ms(span_ms);
    uint64_t w1 = bsp_cycle_count64();
    uint32_t n1 = bsp_cycle_count();
    irq_restore(saved);

    check(same, "bsp_cycle_count64's low 32 bits are bsp_cycle_count's counter (1000 readings)");
    check(fwd, "bsp_cycle_count64 only moves forward (1000 readings)");
    uint64_t wide = w1 - w0;
    uint32_t narrow = n1 - n0;
    uint64_t expected = (uint64_t)span_ms * freq / 1000u;
    uint64_t error = wide > expected ? wide - expected : expected - wide;
    printf("info bsp_delay_ms(%" PRIu32 "): %" PRIu64 " cycles from bsp_cycle_count64, %" PRIu64
           " expected; %" PRIu32 " from bsp_cycle_count (wrapped)\n", span_ms, wide, expected, narrow);
    check(wide > 0xFFFFFFFFull, "the span is longer than 2^32 cycles");
    check(error * 100u <= expected, "the span reads as bsp_cpu_freq_hz() predicts, within 1 %");
    uint32_t apart = (uint32_t)wide - narrow; /* the readings are a few instructions apart */
    check(apart < 1000u || apart > 0xFFFFFFFFu - 1000u, "its low 32 bits agree with bsp_cycle_count's span");

    printf(failures ? "cycle64-check FAILED\n" : "cycle64-check done\n");
    return (int)failures;
}
