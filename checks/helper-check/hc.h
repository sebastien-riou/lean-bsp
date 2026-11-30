/* helper-check: what the application core (app_main.c) and the helpers (helper_lib.c, an LTO
 * archive) share. The shared object lives in a stack frame of the application core, as a two-core
 * library keeps objects in its caller's frames. */
#pragma once
#include <stdint.h>

enum {
    HC_OP_RETURN,   /* return at once */
    HC_OP_COUNT,    /* increment `counter` atomically, n times */
    HC_OP_PINGPONG, /* n rounds: wait for turn == 1 (WFE), set it to 0, SEV */
    HC_OP_FLASH,    /* sum a table in flash with code in flash, until stop; count wrong sums */
    HC_OP_CYCLES,   /* time a busy loop with this core's cycle counter, marking its start and end */
    HC_OP_SPIN,     /* run code in flash until stop */
    HC_OP_WAIT,     /* wait for events (WFE) until stop */
    HC_OP_FAULT,    /* execute hc_fault_point */
    HC_OP_OVERFLOW, /* recurse until the stack overflows */
};

typedef struct {
    uint32_t op;
    uint32_t n;
    volatile uint32_t running; /* set first thing by app_helper_main */
    volatile uint32_t counter;
    volatile uint32_t turn;
    volatile uint32_t stop;
    volatile uint32_t sums, wrong_sums, expected_sum;
    volatile uint32_t phase; /* HC_OP_CYCLES: 1 while the helper times its loop, then 2 */
    volatile uint32_t core_index, cycles, freq;
} hc_shared_t;

#define HC_LOOP 100000u /* the busy loop HC_OP_CYCLES times */

uint32_t hc_busy_loop(uint32_t n); /* helper_lib.c: in flash */
uint32_t hc_flash_sum(void);       /* helper_lib.c: in flash, over a table in flash */
void     hc_fault_point(void);     /* helper_lib.c: its first instruction is an undefined one */

/* Wait for and send events. Off Arm, the Hazard3's h3.block and h3.unblock: hints that do nothing on
 * other RISC-V cores, where the loops around them then spin, as the contract allows (events may be
 * spurious). */
#ifdef __arm__
#define HC_WFE() __asm volatile("wfe" ::: "memory")
#define HC_SEV() __asm volatile("sev" ::: "memory")
#else
#define HC_WFE() __asm volatile("slt x0, x0, x0" ::: "memory")
#define HC_SEV() __asm volatile("slt x0, x0, x1" ::: "memory")
#endif
