/* helper-check, the application core's side: checks a BSP's helper cores (contract 1.6) on the
 * board, each helper in turn. Compiled by the BSP, without LTO; the helpers' side, helper_lib.c,
 * comes in an LTO archive (build-lib), the way crypto-benchmark links its library.
 *   HC_MASKED=1  the application core runs every check with its interrupts masked
 *   HC_FAULT=1   after the checks, helper 1 executes an undefined instruction
 *   HC_FAULT=2   after the checks, helper 1 overflows its stack (only where the core has a stack
 *                limit: elsewhere the overflow overwrites whatever lies below the stack)
 * The last line is "helper-check done" when every check passed, "helper-check FAILED" otherwise.
 * With HC_FAULT, the application core then masks its interrupts and spins for 1 s calling nothing
 * but bsp_cycle_count, where a BSP that can interrupt it reports at once, then calls
 * bsp_helper_busy, where the others report; app_on_fault checks the report, says which it was and
 * prints "helper-check fault reported". No timeouts: the host's run has one. */
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "bsp_api.h"
#include "hc.h"

#ifndef LEAN_BSP_HELPERS
#error "helper-check needs a target with helpers (lean-bsp defines LEAN_BSP_HELPERS)"
#endif
#ifndef HC_MASKED
#define HC_MASKED 0
#endif
#ifndef HC_FAULT
#define HC_FAULT 0
#endif

#define HC_STACK 4096u
static uint8_t helper_stack[HC_STACK] __attribute__((aligned(16))); /* one helper runs at a time */
static unsigned failures;
static volatile bool fault_wait_calls; /* the application core now calls bsp_helper_busy */

static void say(const char *s) { bsp_uart_tx(0, s, strlen(s)); }

static void sayf(const char *fmt, ...) {
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    say(line);
}

static void check(bool ok, const char *fmt, ...) {
    char what[120];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(what, sizeof what, fmt, ap);
    va_end(ap);
    sayf("helper-check: %s %s\r\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

static uint32_t irq_off(void) {
#ifdef __arm__
    uint32_t primask;
    __asm volatile("mrs %0, primask\n\tcpsid i" : "=r"(primask)::"memory");
    return primask;
#else
    uint32_t mstatus;
    __asm volatile("csrrci %0, mstatus, 8" : "=r"(mstatus)::"memory");
    return mstatus & 8u;
#endif
}

static void irq_restore(uint32_t saved) {
#ifdef __arm__
    if (!saved) __asm volatile("cpsie i" ::: "memory");
#else
    if (saved) __asm volatile("csrsi mstatus, 8" ::: "memory");
#endif
}

/* A wait that needs no interrupt, unlike bsp_delay_ms on some BSPs. */
static void spin_ms(uint32_t ms) {
    const uint32_t cycles = bsp_cpu_freq_hz() / 1000u * ms;
    const uint32_t c0 = bsp_cycle_count();
    while (bsp_cycle_count() - c0 < cycles) {
    }
}

static bool start(unsigned h, hc_shared_t *s) {
    memset(helper_stack, 0xA5, sizeof helper_stack); /* painted, to see how much of it was used */
    return bsp_helper_start(h, helper_stack, sizeof helper_stack, s);
}

static unsigned stack_used(void) {
    unsigned i = 0;
    while (i < sizeof helper_stack && helper_stack[i] == 0xA5) i++;
    return (unsigned)sizeof helper_stack - i;
}

static void wait_parked(unsigned h) {
    while (bsp_helper_busy(h)) {
    }
}

static void stop_and_wait(unsigned h, hc_shared_t *s) {
    __atomic_store_n(&s->stop, 1u, __ATOMIC_SEQ_CST);
    HC_SEV();
    wait_parked(h);
}

/* ---- the contract's rules, on helper h ---- */

static void t_refusals(void) {
    hc_shared_t s = {.op = HC_OP_RETURN};
    bool none_busy = !bsp_helper_busy(0) && !bsp_helper_busy(LEAN_BSP_HELPERS + 1);
    for (unsigned h = 1; h <= LEAN_BSP_HELPERS; h++) none_busy = none_busy && !bsp_helper_busy(h);
    check(none_busy, "nothing busy before the first start");
    check(bsp_core_index() == 0, "bsp_core_index() is 0 on the application core");
    check(!bsp_helper_start(0, helper_stack, HC_STACK, &s) &&
              !bsp_helper_start(LEAN_BSP_HELPERS + 1, helper_stack, HC_STACK, &s),
          "no helper 0, no helper %u", LEAN_BSP_HELPERS + 1);
    check(!bsp_helper_start(1, helper_stack + 8, HC_STACK - 16, &s), "a stack not 16-byte aligned is refused");
    check(!bsp_helper_start(1, helper_stack, HC_STACK - 8, &s), "a size not a multiple of 16 is refused");
    check(!bsp_helper_start(1, NULL, HC_STACK, &s), "no stack is refused");
    check(!bsp_helper_busy(1), "still nothing busy");
}

static void t_return(unsigned h, const char *when) {
    hc_shared_t s = {.op = HC_OP_RETURN, .core_index = 99};
    const bool started = start(h, &s);
    wait_parked(h);
    check(started && s.core_index == h, "helper %u, %s: app_helper_main (LTO archive) runs on it and returns", h, when);
    sayf("helper-check: info stack used by that start: %u bytes\r\n", stack_used());
}

static void t_busy(unsigned h) {
    hc_shared_t s = {.op = HC_OP_PINGPONG, .n = 1};
    const bool started = start(h, &s);
    const bool busy_at_once = bsp_helper_busy(h);
    const bool second = bsp_helper_start(h, helper_stack, HC_STACK, &s); /* not start(): no repaint */
    __atomic_store_n(&s.turn, 1u, __ATOMIC_SEQ_CST);
    HC_SEV();
    while (__atomic_load_n(&s.turn, __ATOMIC_SEQ_CST) != 0u) HC_WFE();
    wait_parked(h);
    check(started && busy_at_once && !second, "helper %u: busy from the start call, a second start refused while busy", h);
}

static void t_count(unsigned h) {
    hc_shared_t s = {.op = HC_OP_COUNT, .n = 100000u}; /* in this frame, on the application core's stack */
    const bool started = start(h, &s);
    while (started && !s.running) {
    }
    for (uint32_t i = 0; i < s.n; i++) __atomic_fetch_add(&s.counter, 1u, __ATOMIC_SEQ_CST);
    wait_parked(h);
    sayf("helper-check: info counter %lu, expected %lu; stack used %u bytes\r\n", (unsigned long)s.counter,
         2ul * s.n, stack_used());
    check(started && s.counter == 2u * s.n, "helper %u: a counter in the caller's frame, incremented atomically by both cores", h);
}

static void t_pingpong(unsigned h) {
    hc_shared_t s = {.op = HC_OP_PINGPONG, .n = 10000u};
    const bool started = start(h, &s);
    const uint32_t c0 = bsp_cycle_count();
    for (uint32_t r = 0; started && r < s.n; r++) {
        __atomic_store_n(&s.turn, 1u, __ATOMIC_SEQ_CST);
        HC_SEV();
        while (__atomic_load_n(&s.turn, __ATOMIC_SEQ_CST) != 0u) HC_WFE();
    }
    const uint32_t cycles = bsp_cycle_count() - c0;
    wait_parked(h);
    check(started, "helper %u: 10000 rounds of ping-pong through the caller's frame, WFE and SEV both ways", h);
    sayf("helper-check: info %lu cycles per round\r\n", (unsigned long)(cycles / s.n));
}

/* The helper times a loop with its own counter while the application core times the same span with
 * its own, from the helper's marks, interrupts masked: both see whatever slows the loop (the two cores
 * sharing flash), so they must agree to within the marks' latency. */
static void t_cycles(unsigned h) {
    hc_shared_t s = {.op = HC_OP_CYCLES};
    const uint32_t saved = irq_off();
    const bool started = start(h, &s);
    while (started && __atomic_load_n(&s.phase, __ATOMIC_SEQ_CST) != 1u) {
    }
    const uint32_t c0 = bsp_cycle_count();
    while (started && __atomic_load_n(&s.phase, __ATOMIC_SEQ_CST) != 2u) {
    }
    const uint32_t mine = bsp_cycle_count() - c0;
    irq_restore(saved);
    wait_parked(h);
    sayf("helper-check: info busy loop: helper %lu cycles at %lu Hz, application core %lu cycles at %lu Hz"
         " over the same span\r\n",
         (unsigned long)s.cycles, (unsigned long)s.freq, (unsigned long)mine, (unsigned long)bsp_cpu_freq_hz());
    const uint32_t diff = s.cycles > mine ? s.cycles - mine : mine - s.cycles;
    check(started && s.cycles && s.freq == bsp_cpu_freq_hz() && diff <= mine / 100u,
          "helper %u: its own cycle counter and clock agree with the application core's", h);
}

static void t_spurious(unsigned h) {
    for (int i = 0; i < 1000; i++) HC_SEV();
    spin_ms(2);
    check(!bsp_helper_busy(h), "helper %u: parked, woken by 1000 events, stays parked", h);
}

/* While the helper sums a table in flash: cache clears, and (helper 1 only) an erase and a write of
 * NVM region 0's last page. Those either both fail, on a BSP whose flash stops serving code while it
 * is programmed, or both succeed, and the helper's sums must stay right; the page is erased again. */
static void t_flash(unsigned h) {
    hc_shared_t s = {.op = HC_OP_FLASH, .expected_sum = hc_flash_sum()};
    const bool started = start(h, &s);
    while (started && s.sums == 0u) {
    }
    for (int i = 0; i < 20000; i++) bsp_clear_caches();
    const bsp_capabilities_t *caps = bsp_get_capabilities();
    const bsp_nvm_region_t *r = caps->n_nvm_regions ? &caps->nvm_regions[0] : NULL;
    static const uint8_t zeros[256];
    const bool nvm = h == 1 && r && r->erase && r->write && r->write_size <= sizeof zeros;
    uint8_t *last = NULL;
    uint8_t e = BSP_NVM_OK, w = BSP_NVM_OK;
    if (nvm) {
        last = (uint8_t *)r->base_address + r->size - r->page_size;
        e = r->erase(last, 1);
        w = r->write(last, zeros, r->write_size);
    }
    stop_and_wait(h, &s);
    sayf("helper-check: info %lu sums from flash during the cache clears%s, %lu wrong\r\n", (unsigned long)s.sums,
         nvm ? " and NVM erase and write" : "", (unsigned long)s.wrong_sums);
    check(started && s.sums > 0u && s.wrong_sums == 0u, "helper %u: 20000 cache clears while it sums a table from flash", h);
    if (!nvm) return;
    if (e == BSP_NVM_OK && w == BSP_NVM_OK) {
        (void)r->erase(last, 1);
        check(true, "NVM erase and write went through while a helper ran from flash");
    } else {
        check(e != BSP_NVM_OK && w != BSP_NVM_OK, "NVM erase and write both fail while a helper is busy (erase %u, write %u)",
              (unsigned)e, (unsigned)w);
    }
}

/* ---- a parked helper costs the application core nothing ---- */

#define RUNS 15
#define N_WORK 2

typedef struct {
    uint32_t min, med, max;
} hc_stat_t;

static uint32_t sram_buf[1024];
static const uint32_t flash_table[8192] = {[0] = 1u, [4095] = 2u, [8191] = 3u}; /* 32 KiB, past small caches */
static volatile uint32_t sink;

__attribute__((noinline)) static uint32_t kernel(const uint32_t *buf, unsigned n) {
    uint32_t x = 2166136261u;
    for (unsigned r = 0; r < 4; r++)
        for (unsigned i = 0; i < n; i++) {
            x ^= buf[i];
            x *= 16777619u;
            x = (x << 5) | (x >> 27);
        }
    return x;
}

static const struct {
    const char *name;
    const uint32_t *buf;
    unsigned n;
} work[N_WORK] = {
    {"code in flash, data in SRAM", sram_buf, 1024},
    {"code in flash, data in flash", flash_table, 8192},
};

static void measure(const char *phase, hc_stat_t st[N_WORK]) {
    for (unsigned w = 0; w < N_WORK; w++) {
        uint32_t t[RUNS];
        const uint32_t saved = irq_off();
        sink = kernel(work[w].buf, work[w].n);
        for (int r = 0; r < RUNS; r++) {
            const uint32_t c0 = bsp_cycle_count();
            sink = kernel(work[w].buf, work[w].n);
            t[r] = bsp_cycle_count() - c0;
        }
        irq_restore(saved);
        for (int i = 1; i < RUNS; i++)
            for (int j = i; j > 0 && t[j - 1] > t[j]; j--) {
                const uint32_t v = t[j];
                t[j] = t[j - 1];
                t[j - 1] = v;
            }
        st[w] = (hc_stat_t){t[0], t[RUNS / 2], t[RUNS - 1]};
        sayf("helper-check: info timing %-8s %-29s min=%lu med=%lu max=%lu\r\n", phase, work[w].name,
             (unsigned long)t[0], (unsigned long)t[RUNS / 2], (unsigned long)t[RUNS - 1]);
    }
}

static void same_as_before(const char *phase, const hc_stat_t before[N_WORK], const hc_stat_t now[N_WORK]) {
    for (unsigned w = 0; w < N_WORK; w++) {
        const uint32_t diff = now[w].med > before[w].med ? now[w].med - before[w].med : before[w].med - now[w].med;
        const uint32_t allowed = before[w].max - before[w].min + before[w].med / 1000u;
        check(diff <= allowed, "%s helper costs the application core nothing: %s", phase, work[w].name);
    }
}

/* Controls, to show the measurement sees interference: helper 1 running code from flash, then
 * waiting for events. Only reported: whether they slow the application core depends on the chip. */
static void control(const char *phase, uint32_t op, const hc_stat_t before[N_WORK]) {
    hc_shared_t s = {.op = op};
    hc_stat_t st[N_WORK];
    if (!start(1, &s)) return;
    while (!s.running) {
    }
    measure(phase, st);
    stop_and_wait(1, &s);
    for (unsigned w = 0; w < N_WORK; w++) {
        const long permille = (long)(((int64_t)st[w].med - (int64_t)before[w].med) * 1000 / (int64_t)before[w].med);
        const long a = permille < 0 ? -permille : permille;
        sayf("helper-check: info with helper 1 %s: %s %c%ld.%ld %%\r\n", phase, work[w].name, permille < 0 ? '-' : '+',
             a / 10, a % 10);
    }
}

/* ---- faults ---- */

static char *put_hex(char *p, uint32_t v) {
    for (int i = 28; i >= 0; i -= 4) *p++ = "0123456789abcdef"[(v >> i) & 15u];
    return p;
}

/* No printf here: a fault report keeps to the simplest code. */
void app_on_fault(uint32_t reason, uintptr_t pc) {
    char line[80];
    char *p = line;
    memcpy(p, "helper-check: fault reason=", 27);
    p = put_hex(p + 27, reason);
    memcpy(p, " pc=", 4);
    p = put_hex(p + 4, (uint32_t)pc);
    memcpy(p, " core=", 6);
    p = put_hex(p + 6, bsp_core_index());
    memcpy(p, "\r\n", 3);
    say(line);
    say(fault_wait_calls ? "helper-check: info reported at a helper call\r\n"
                         : "helper-check: info reported at once, the application core calling nothing\r\n");
    bool ok = HC_FAULT && reason == APP_FAULT_HELPER && bsp_core_index() == 0u;
#if HC_FAULT == 1
    ok = ok && pc == ((uintptr_t)hc_fault_point & ~(uintptr_t)1u);
    say(ok ? "helper-check: ok   reported by the application core, at hc_fault_point\r\n"
           : "helper-check: FAIL reported by the application core, at hc_fault_point\r\n");
#elif HC_FAULT == 2
    say(ok ? "helper-check: ok   reported by the application core\r\n"
           : "helper-check: FAIL reported by the application core\r\n");
#endif
    say(ok ? "helper-check fault reported\r\n" : "helper-check FAILED\r\n");
}

int app_main(void) {
    say("helper-check start\r\n");
    /* Some boards serve their USB serial port only from an interrupt (the Pico 2): masked from the
     * start, the firmware would not answer the reset lean-bsp's `run` sends just after a flash. */
    if (HC_MASKED) spin_ms(1000);
    if (HC_MASKED) (void)irq_off();
    sayf("helper-check: %u helper(s), interrupts %s on the application core\r\n", (unsigned)LEAN_BSP_HELPERS,
         HC_MASKED ? "masked" : "on");
    for (unsigned i = 0; i < 1024; i++) sram_buf[i] = i * 2654435761u;
    hc_stat_t before[N_WORK], parked[N_WORK];
    measure("before", before); /* before any helper was ever started */
    t_refusals();
    for (unsigned h = 1; h <= LEAN_BSP_HELPERS; h++) {
        t_return(h, "first start");
        t_busy(h);
        t_count(h);
        t_pingpong(h);
        t_cycles(h);
        t_spurious(h);
        t_flash(h);
        t_return(h, "after the others");
    }
    measure("parked", parked);
    same_as_before("a parked", before, parked);
    control("spinning", HC_OP_SPIN, before);
    control("waiting", HC_OP_WAIT, before);
    measure("parked2", parked);
    same_as_before("again, a parked", before, parked);
    sayf("helper-check: %u failure(s)\r\n", failures);
#if HC_FAULT
    hc_shared_t s = {.op = HC_FAULT == 1 ? HC_OP_FAULT : HC_OP_OVERFLOW};
    say(HC_FAULT == 1 ? "helper-check: helper 1 faults next\r\n" : "helper-check: helper 1 overflows its stack next\r\n");
    start(1, &s);
    (void)irq_off();
    spin_ms(1000);
    fault_wait_calls = true;
    for (;;) (void)bsp_helper_busy(1);
#endif
    say(failures ? "helper-check FAILED\r\n" : "helper-check done\r\n");
    return 0;
}
