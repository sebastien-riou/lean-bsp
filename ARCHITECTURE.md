# lean-bsp Architecture

This document turns the concept in [README.md](README.md) into a concrete
design. It started from three project families, `../cm-trace`,
`../crypto-benchmark` and `../lean-ftl`, which shared the pattern described
in [CLAUDE.md](CLAUDE.md): a generic core library buildable for several CPU
types, plus project-specific BSP repos (one per board, named
`<project>-<board>`) that implemented the missing hardware functions and
owned the startup file and `main()`. That pattern scales across boards but
not across projects — a BSP repo is tied to one project, and every core repo
re-implements the same per-CPU build scaffolding. All three are lean-bsp
applications now, and their old board repositories are archived.

lean-bsp inverts the relationship: the **application** becomes the generic,
portable artifact (a library with a small number of unimplemented/weak
symbols), and the **BSP** becomes the reusable, project-agnostic piece that
owns `main()`, the startup file, the linker script, and the hardware
primitives — shared across any application that needs that board. The
split follows one rule: the vendor-generated HAL configuration, clock tree,
pin mux, CMSIS headers, startup file and memory map are the board's, and so
are silicon sequences such as a flash controller's erase and program;
anything that encodes what the firmware *does* (test loops, benchmark
calls, which NVM regions an application uses and how) is the
application's.

## 1. The BSP ↔ application contract

The legacy repos already tried three different override mechanisms, and each
has a known failure mode:

- **cm-trace** mixes true `__attribute__((weak))` symbols (`cmtrace_com_tx`,
  `cmtrace_com_rx`, `cmtrace_clear_caches`) with functions that have *no*
  weak attribute at all (`cmtrace_timer_init/start/stop/read/irq_ack`,
  defaulted in `libcmtrace/source/dwt.c`) and rely instead on static-archive
  link-order semantics — whether a board's own definition wins depends on
  object file ordering, not on the interface. This is fragile and easy to
  get wrong.
- **crypto-benchmark** declares the board functions its core library needs
  (`com_tx`, `com_rx`, plus lean-benchmark's `LBMK_get_cpu_timestamp`,
  `LBMK_init_heap_usage` and `LBMK_get_heap_usage`) as plain `extern`.
  Default implementations exist only for the emulated and host targets
  (`target/<cpu>/` for the Renode CPUs, `target/linux/`), alongside a test
  harness (`test/source/main.c`) that adds `init`, `led1`, `button` and
  `delay_ms`. Each real board reimplements its share in its own `main.c`,
  and nothing checks that the two sides agree. They already don't:
  `lean-benchmark.h` declares `uint64_t LBMK_get_cpu_timestamp()`, while
  `../crypto-benchmark-stm32u5` and `../crypto-benchmark-m5531` define it
  as returning `uint32_t`. Those BSPs never include the header, so no
  compiler sees the mismatch, and the cycle counts come out right only
  because `lbmk.c` truncates `end - start` to 32 bits — the emulated and
  real behavior can silently disagree.
- **lean-ftl** wraps its NVM primitives (`nvm_erase`, `nvm_write`,
  `nvm_read`) behind a function-pointer struct, `lftl_ctx_t`, populated by
  the application. This is the most robust of the three because
  substitutability is explicit, typed data — but the default weak
  implementation is selected and compiled *into the core library itself* at
  build time via a CMake variable (`LFTL_ACCESSORS`), which defeats the goal
  of a BSP owning its own hardware code.

lean-bsp uses a **hybrid, chosen per direction** rather than one mechanism
for everything:

| Relationship | Mechanism | Rationale |
|---|---|---|
| BSP → app hooks (`app_*`) | weak symbols, default owned by the BSP | Exactly one strong definition can exist per link (one app per BSP build), which is the precondition under which weak override is actually safe. |
| app → BSP simple primitives (UART, LED, button, cycle count, CPU frequency, delay, reset, cache clear, heap use) | plain strong `extern`, **mandatory** for every conforming BSP | No weak fallback exists on this side, so there's nothing for a real board to silently diverge from (crypto-benchmark's failure mode) and no link-order ambiguity (cm-trace's failure mode). |
| app → BSP flash/NVM | function-pointer struct, reusing lean-ftl's proven shape | The one primitive that legitimately needs interchangeable backends and multiple regions; an app can feed a BSP's region list straight into an FTL-style consumer with no new abstraction. |

### `bsp_api.h`

This header is shipped by the lean-bsp framework and included by every BSP
and every application. The canonical copy ships inside the lean-bsp package
(`leanbsp/data/contract/<version>/bsp_api.h`), and every BSP keeps its own copy at
`include/bsp_api.h`, so its vendor IDE project builds and debugs without
lean-bsp installed. `lean-bsp check` fails if a BSP's copy differs from the
canonical one for its `lean_bsp_contract_version`.

```c
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* ---- BSP -> app hooks: app_main required; weak do-nothing defaults for the
 * others live in the BSP's sources, not here (see below) ---- */
int  app_main(void);
void app_init(void);                              /* one-time, IRQs still masked */
void app_tick(uint32_t tick_ms);                  /* called from the BSP tick ISR, every millisecond */
void app_on_fault(uint32_t reason, uintptr_t pc); /* last chance before the BSP's terminal action */
void app_on_exit(int code);                       /* app_main returned code */

enum {
    APP_FAULT_HARD = 0, APP_FAULT_ASSERT, APP_FAULT_STACK_OVERFLOW,
    APP_FAULT_WATCHDOG, APP_FAULT_UNKNOWN
};

/* ---- app -> BSP primitives: strong, BSP-owned, mandatory ---- */
void      bsp_uart_tx(unsigned port, const void *buf, size_t len);   /* blocking */
size_t    bsp_uart_rx(unsigned port, void *buf, size_t len);          /* non-blocking, returns n */
void      bsp_led_set(unsigned id, bool on);
bool      bsp_button_get(unsigned id);
uint32_t  bsp_cycle_count(void);
uint32_t  bsp_cpu_freq_hz(void);
void      bsp_delay_ms(uint32_t ms);
void      bsp_reset(void);
void      bsp_clear_caches(void);        /* invalidate I/D caches and flash prefetch; no-op without caches */
void      bsp_heap_usage_reset(void);    /* the bytes live now become the baseline */
size_t    bsp_heap_usage(void);          /* the most live bytes since the reset, minus the baseline (1.4) */

/* ---- flash/NVM: function-pointer struct, lean-ftl-compatible shape ---- */
typedef uint8_t (*bsp_nvm_erase_t)(void *base_address, unsigned n_pages);
typedef uint8_t (*bsp_nvm_write_t)(void *dst, const void *src, uintptr_t size);
typedef uint8_t (*bsp_nvm_read_t )(void *dst, const void *src, uintptr_t size);

typedef struct {
    const char       *name;             /* e.g. "internal-flash" */
    void             *base_address;
    uintptr_t         size;
    uintptr_t         page_size;
    bsp_nvm_erase_t   erase;
    bsp_nvm_write_t   write;
    bsp_nvm_read_t    read;
} bsp_nvm_region_t;

/* ---- capability introspection: runtime, const, BSP-populated ---- */
typedef struct {
    const char             *board_name;
    unsigned                n_uarts, n_leds, n_buttons;
    bool                    has_cycle_counter;
    unsigned                n_nvm_regions;
    const bsp_nvm_region_t *nvm_regions;    /* NULL if n_nvm_regions == 0 */
} bsp_capabilities_t;

const bsp_capabilities_t *bsp_get_capabilities(void);
```

The hooks are declared without `__attribute__((weak))` on purpose. GCC
carries a weak declaration over to any definition in the same translation
unit, so an application that includes this header and defines `app_init`
would get a weak definition too; with two weak definitions, link order
picks the winner — cm-trace's failure mode. The BSP marks only its own
default definitions weak.

The last three primitives come straight from the legacy projects. Both
cm-trace (`cmtrace_clear_caches`) and crypto-benchmark (lean-benchmark's
`LBMK_clear_caches`) need the board to flush its caches before a measured
run; on `../crypto-benchmark-stm32u5` that means invalidating ICACHE and
DCACHE and toggling the flash prefetch buffer — silicon knowledge that
belongs in the BSP. crypto-benchmark also reports peak heap usage through
`LBMK_init_heap_usage`/`LBMK_get_heap_usage`, which its board repositories
implement with one shared count of the bytes requested from `malloc` and
its kin (`common/lbmk_heap.c`). In lean-bsp that count is the contract's
own file, which every BSP links in (contract 1.4, below), so the figure is
the same on every board.

When an application's code was written against another library's hook
names, the application — not the BSP — carries a one-line shim in a file
that includes both headers:

```c
#include <lean-benchmark/lean-benchmark.h>
#include "bsp_api.h"
uint64_t LBMK_get_cpu_timestamp(void) { return bsp_cycle_count(); }
```

That placement is what rules out the return-type mismatch described above:
the shim sees lean-benchmark's prototype, so declaring it with the wrong
type is a compile error instead of a silent ABI mismatch.

Standard output and input are UART 0 on every BSP: the BSP routes `printf`
and friends through `bsp_uart_tx(0, ...)` and `bsp_uart_rx(0, ...)` (newlib's
`_write`/`_read` on bare metal), so an application can use either and get
the same bytes on the same wire. On `linux-host`, UART 0 is the process's
own stdin/stdout when `run` waits for it, and a pseudo-terminal reported as
`com_device` when it runs with `--detach` (§5).

### Contract versions, and the cycle timer (1.1)

A contract only grows within a major version: a BSP serves applications
written for its own version or an earlier minor version of the same major
(`lbsp check`), and keeps the canonical header of the version it
implements. Contract 1.1 adds one optional primitive to 1.0, `cycle_timer`,
for cm-trace:

```c
typedef void (*bsp_cycle_timer_handler_t)(void);
void      bsp_cycle_timer_init(bsp_cycle_timer_handler_t handler);
void      bsp_cycle_timer_start(uint32_t cycles);
void      bsp_cycle_timer_stop(void);
uint32_t  bsp_cycle_timer_read(void);
void      bsp_cycle_timer_ack(void);
```

A one-shot timer counting CPU cycles, whose interrupt preempts everything
else the BSP runs and enters `handler` as the interrupt's own exception
handler, so the handler may rewrite the interrupted context; one more in
`cycles` delays the interrupt by exactly one cycle, and the BSP holds off its
own other interrupts (its tick) while the timer runs. cm-trace's
`cmtrace_timer_*` map onto it one for one. On `nucleo-f207` it is TIM5, which
counts the core clock there, with the handler placed in a RAM copy of the
vector table rather than by editing the vendor startup file. A Cortex-M BSP
could also build it on the DWT comparator and DebugMonitor, as
`libcmtrace/source/dwt.c` does, but that one refuses to run once a debugger
has left halting debug enabled, which every ST-LINK reset does. On RISC-V,
where a trap saves nothing, `handler` stays a plain C function: the BSP's
trap entry saves the registers a call may change and calls it, so the same
handler serves every core. The interrupted pc is `mepc`, which the handler
may read and rewrite; the interrupted registers are out of its reach, the
one thing it has on Cortex-M and not there. The entry is fixed code, so the
contract's one-cycle step holds: `pico2` checks it on its Hazard3 cores
and its Cortex-M33, which share one timer, the RP2350's RISC-V platform
timer (64 bits, so any 32-bit count). `nucleo-f207`, `nucleo-u5a5` (both
on TIM5) and `pico2` (both targets) offer the cycle timer so far.

### NVM regions (1.2)

Contract 1.2 completes the flash/NVM part of 1.0 for lean-ftl, the first
application that uses it. A region is flash the firmware image never
occupies; the application may erase and program all of it. `bsp_nvm_region_t`
gains the two properties an FTL cannot work without, `write_size` (the
program unit) and `zero_overwrite` (whether zeros may be programmed over a
programmed unit), and the callbacks get their rules: what alignment they may
assume, `BSP_NVM_OK`, and `BSP_NVM_REFUSED` for a program the flash refused
without programming anything (lean-ftl's EWLF areas step over such a unit;
1.3, below, corrects that last part).

An application often needs the geometry at compile time, to lay its areas
out. So the BSP declares its regions in `bsp.toml`:

```toml
[[bsp.nvm_regions]]
name = "bank2"
base = 0x08200000
size = 0x200000
page_size = 8192
write_size = 16
zero_overwrite = true
```

and lean-bsp passes them to the application's compilation:
`LEAN_BSP_NVM_REGIONS`, then `LEAN_BSP_NVM<N>_BASE`, `_SIZE`, `_PAGE_SIZE`,
`_WRITE_SIZE` and `_ZERO_OVERWRITE` for each region (`lbsp show-bsp` lists
them). The BSP's linker script gathers the sections named `.bsp_nvm<N>` at the
start of region N without loading anything there, so that an application can
place its data in a region at link time; at run time
`bsp_get_capabilities()->nvm_regions` gives the same regions with their
callbacks. A target offering `flash_read`, `flash_erase` or `flash_write`
must declare at least one region, and only a BSP at contract 1.2 or later may
declare any.

### What a refused write leaves (1.3)

Contract 1.3 changes only the comment on the status codes, and corrects 1.2
there. 1.2 said a refused write programmed nothing. A flash controller that
programs unit by unit, as the STM32U5's and STM32L5's do, cannot promise that:
it refuses a unit that is not erased only when it reaches it, after the units
below it in the same call are programmed. The two Nucleo BSPs never kept the
1.2 promise. 1.3 says what they can keep:

- `BSP_NVM_REFUSED` is the flash refusing to program a unit that is not
  erased. `zero_overwrite` says when it may accept zeros there, not that it
  always does: lean-ftl measured both parts refusing zeros over a unit that
  already reads all zeros. Nothing is programmed at or above the refused unit;
  the units of the call below it may be programmed, as a power cut there would
  have left them. lean-ftl's EWLF and large areas step over the position.
- Only a write returns it. An erase that fails returns a failure, as does a
  write the controller stopped for any other reason (write protection, a
  sequence or alignment error): an application must not step over those. On
  the STM32U5 and STM32L5 a refusal sets PROGERR and PGSERR together, as
  lean-ftl measured (its `FLASH.md`); the BSPs report any other flag, or
  PGSERR alone, as a failure.

1.3 weakens what an application may assume, which a minor version normally
does not; it stays a minor version because no BSP that can produce the case
ever met the 1.2 text, and lean-ftl, the only application using NVM, never
relied on it. Every 1.2 BSP meets the 1.3 text: programming nothing is its
strictest case. `lean-bsp-nucleo-u5a5` and `lean-bsp-nucleo-l552` implement
1.3; `lean-bsp-numaker-m5531` and `lean-bsp-pico2`, which check that the
whole destination reads erased before programming anything, stay on 1.2. So
does lean-ftl's `app.toml`, so that all four BSPs serve it.

### Heap use (1.4)

Up to 1.3, `bsp_heap_usage` was how far the heap's end had moved since the
last reset, read from each BSP's `_sbrk`. That figure depends on the
allocator (newlib's, newlib-nano's, pico-sdk's wrappers), on the order of
the requests and on what the C library allocates for itself, so the same
code gave different figures on different boards. crypto-benchmark, which
publishes heap figures, replaced it with a count of the bytes requested
(`common/lbmk_heap.c`), and 1.4 makes that the contract's meaning:

- Live bytes are the sizes requested from `malloc`, `calloc` and `realloc`
  for the blocks not freed yet. `bsp_heap_usage_reset()` takes the live
  bytes as the baseline; `bsp_heap_usage()` is the most they have been
  since, minus the baseline, and `SIZE_MAX` when a block could not be
  recorded since then.
- Every BSP counts them with the same file, `bsp_heap.c`, shipped next to
  the header (`leanbsp/data/contract/<version>/`). A BSP keeps a
  byte-identical copy at `src/bsp_heap.c`, which `lbsp check` verifies as
  it verifies `include/bsp_api.h`, links with
  `-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free`
  (`leanbsp.backends.gcc.HEAP_WRAP_FLAGS`), and wraps these functions no
  other way: `pico2` leaves pico-sdk's own wrappers out
  (`SKIP_PICO_MALLOC`). The file's head gives the rules (blocks live at the
  reset, `realloc`, a full table of 256 blocks, what is not counted).
- The heap itself stays the BSP's: newlib's, grown by its `_sbrk` up to the
  limit the BSP sets.

A meaning changes in a minor version, as in 1.3, because nobody relied on
the old one: hello-world, its only user, prints the figure. A 1.4 BSP gives
an application written for an earlier version the new meaning. Every BSP
is at 1.7 or later, which includes 1.4.

### Part numbers (1.5)

The contract abstracts little hardware, on purpose: a UART, LEDs, a
counter, NVM regions. An application that needs more drives the hardware
itself, and for that it must know what it runs on. ST's STM32PQC library is
the first case: it does nothing until the CRC unit's clock is on, which is
one register write whose address depends on the STM32 family. Up to 1.4 a
BSP names its chip only in the free text of `description`, so such an
application would keep its own table of board names, out of date with each
new BSP. From 1.5 the BSP says what the board is made of, in `bsp.toml`:

```toml
[bsp.mcu]                            # the device the application runs on
vendor = "ST"
part = "STM32U5A5ZJT6Q"              # its ordering code
families = ["STM32", "STM32U5", "STM32U5A5"]   # the vendor's names for what it belongs to, widest first
checked = false                      # true: the BSP checks at startup what the device says of itself
reserved = ["RCC", "PWR", "FLASH", "ICACHE", "DCACHE1", "SysTick", "DWT", "TIM5", "USART1"]

[[bsp.parts]]                        # a part outside the MCU (this one is the Pico 2's)
role = "flash"                       # what the board uses it for; unique within the BSP
vendor = "Winbond"
part = "W25Q32RV"
checked = true                       # the BSP reads its JEDEC ID at startup
```

- `[bsp.mcu]` is required of every BSP at 1.5 that drives a board.
  `linux-host`, whose targets all run as a native process, has none.
- `part` is the ordering code, taken from the board vendor's documentation,
  never guessed from the board's name. An application rarely matches on it:
  it matches on one of `families`, the vendor's own names from the widest
  down (here any STM32, the STM32U5 series, the STM32U5A5 line), so that a
  second board with a chip of the same family needs no change in the
  application.
- `[[bsp.parts]]` lists at least the parts outside the MCU that hold the
  application's code or data: memories first. A BSP may list any other part
  an application could drive (a sensor, a secure element). A debug probe or
  a level shifter is not listed.

lean-bsp derives everything else from these tables, so that no two places
can disagree:

- `lbsp show-bsp` and `lbsp capabilities --json` give them as they are.
  `capabilities --json` also gives, for each target, the compiler and the
  `gcc-ar` it builds with (`cc`, `ar`; `toolchain_problem` when they are
  not found), found as every BSP finds them (`leanbsp/toolchain.py`), so
  that an application building its own archive uses the same ones.
- The application's compilation gets them as defines, as it gets the NVM
  geometry: the strings `LEAN_BSP_MCU_VENDOR` and `LEAN_BSP_MCU_PART`, and
  `LEAN_BSP_MCU_IS_<NAME>` defined to 1 for the part and for each family;
  for each outside part, the strings `LEAN_BSP_PART_<ROLE>` and
  `LEAN_BSP_PART_<ROLE>_VENDOR`, and `LEAN_BSP_PART_<ROLE>_IS_<NAME>` for
  the part and for its `families`, which an outside part may list too.
  `<NAME>` and `<ROLE>` are the manifest's value in upper case, with `_`
  for every character outside `A-Z` and `0-9`:

  ```c
  #if defined(LEAN_BSP_MCU_IS_STM32U5)
  /* the STM32U5's CRC clock enable */
  #endif
  ```

- `bsp_api.h` gains no function: the string macros serve an application
  that reports the names at run time. The 1.5 header differs from the 1.4
  one by the comment that lists the macros.
- An application's archive (`[app.build]`, §5) is built before lean-bsp
  runs, so it gets no define from lean-bsp; the application's sources,
  linked with it, do. Its builder reads `lbsp capabilities --json`, as
  crypto-benchmark's `benchmark.py` does for STM32PQC's family.

How far the names can be trusted. The manifest says what the BSP was
written for and tested on. The board's name fixes the MCU; it does not fix
the outside parts, which a later batch of the same board may replace.
`checked = true`, on the MCU or on a part, means the BSP reads at startup
what the part says of itself (a device ID register, a flash's JEDEC ID)
and, when the answer is not the declared part's, reports it on UART 0 and
stops before `app_init`: an application built for one part never runs on
another. Such an answer identifies a family or a die, not a whole ordering
code (the package and the temperature range are not in it), so `checked`
covers what software can tell apart. `checked = false` means declared only.
The silicon revision is not in the manifest, since two samples of one board
may differ in it.

Knowing the chip is half of what an application needs to touch it. The
other half is what the BSP keeps for itself:

- `reserved` lists the peripherals the BSP drives, under their names in the
  vendor's reference manual. An application may read them and leaves them
  as they are. Everything else belongs to the application, and the BSP does
  not touch it once `bsp_init` has returned. lean-bsp checks nothing here:
  the list is for people, and `lbsp show-bsp` prints it.
- On a board, the application runs in the CPU's most privileged mode
  (privileged thread mode on Arm, machine mode on RISC-V), as on every BSP
  so far. On an Armv8-M CPU with TrustZone a peripheral has two addresses,
  and which one works depends on the security state, so a target with such
  a CPU says it: `trustzone = "off"`, `"secure"` or `"non-secure"`, passed
  on as `LEAN_BSP_TRUSTZONE_OFF`, `_SECURE` or `_NON_SECURE`.
- The rest of the state the BSP leaves (clock tree, power supply mode) is
  in its README.

1.5 only adds to 1.4: an application written for an earlier version sees
nothing new. Left out until an application needs it: an `app.requires` key
that would make `lbsp check` refuse a BSP outside a family (crypto-benchmark
needs STM32 for one of its libraries only, and its runner sees to it).

What each BSP declares. No BSP checks a part at startup yet (`checked =
false` everywhere):

| BSP | MCU part, families | Outside parts | TrustZone | Still to establish |
|---|---|---|---|---|
| `nucleo-u5a5` | STM32U5A5ZJT6Q; STM32, STM32U5, STM32U5A5 | none | off: the image runs from the flash's non-secure alias, which a secure image could not execute from | nothing |
| `nucleo-l552` | STM32L552ZET6Q; STM32, STM32L5, STM32L552 | none | off, likewise | nothing |
| `nucleo-f207` | STM32F207ZGT6; STM32, STM32F2, STM32F207 | none | (a Cortex-M3) | nothing |
| `nucleo-l011` | STM32L011K4T6; STM32, STM32L0, STM32L011 | none | (a Cortex-M0+) | nothing |
| `numaker-m5531` | M5531H2LJAE; NuMicro, M5531 | none | secure: the image runs from the secure aliases of flash and DTCM | nothing |
| `pico2` | RP2350A; RP2350 | flash: Winbond W25Q32RV | secure on the Cortex-M33 (pico-sdk's `rp2350-arm-s`) | nothing: both as Raspberry Pi's Pico 2 datasheet names them. The RP2350's marking adds the package revision and the die stepping, which vary between boards: the bench board's reads RP2350A0A2 (`SYSINFO.PACKAGE_SEL` 1, QFN-60; `CHIP_ID.REVISION` 2, stepping A2), its flash JEDEC ID `EF 40 16` (Winbond, 32 Mbit) |
| `mpfs-disco-kit` | MPFS095T-1FCSG325E; PolarFire SoC, MPFS095T | none: the HAL trains the DDR, which holds nothing of the application's | (RISC-V) | why the bench kit's Microchip-signed device certificate names MPFS095TS, the device with the User Cryptoprocessor enabled, where the kit's user guide names MPFS095T |
| `linux-host` | none (a native process) | none | | |

The STM32 ordering codes come from the boards' STM32CubeMX projects
(`Mcu.CPN`), the M5531's from its device pack, the Pico 2's and the
PolarFire's from the boards' documentation (Raspberry Pi's Pico 2
datasheet, Microchip's kit user guide). A code there stands for every
board of that kind, so it leaves out what varies from one board to the
next, such as the RP2350's die stepping.

### Helper cores (1.6)

Contract 1.6 adds one optional primitive, `helper_cores`, for
crypto-benchmark's sets of several cores: the application core hands work to
other cores of its CPU, its *helpers*.

```c
void     app_helper_main(unsigned helper, void *ctx);  /* hook: runs on the helper */
bool     bsp_helper_start(unsigned helper, void *stack, size_t stack_bytes, void *ctx);
bool     bsp_helper_busy(unsigned helper);
unsigned bsp_core_index(void);
```

A target says how many helpers it has (`helpers` in `bsp.toml`, §5), and
lean-bsp passes that number to the application's compilation as
`LEAN_BSP_HELPERS`. The rules (what a helper may call, shared memory,
events, a parked helper that sleeps, faults) are in §3, "Helper cores".
1.6 only adds to 1.5: `APP_FAULT_HELPER` comes after the existing reasons,
so their values stay, and `bsp_heap.c` is unchanged.

A board BSP compiles the application's sources with `-ffunction-sections
-fdata-sections` and links with `--gc-sections`, as lean-bsp's `gcc`
backend (§5) and pico-sdk do, so that code the application compiles in
but never calls costs nothing. Helpers make that matter: glue that
defines `app_helper_main` and starts a helper is compiled for every target
that has one, and a one-core run never calls it. Without those flags the
linker keeps all of it, `bsp_helper_start` and what that brings in too:
on the Pico 2, pico-sdk's launch of core 1, 0.6 to 0.8 KB of flash, plus
the stack the glue reserves. lean-bsp-pico2 compiled the application's
sources without them until 2026-11-30. `linux-host`, which has no helpers
and where size matters little, does without.

### Application compiler flags (1.7)

Contract 1.7 changes nothing in `bsp_api.h`. Its BSPs compile the
application's sources with the application's own compiler flags, `cflags`
in `[app.sources]` and, for one CPU, `cflags_by_cpu`:

```toml
[app.sources]
files = ["glue.c"]
cflags = ["-O2"]

[app.sources.cflags_by_cpu]
cortex-m33 = ["-flto"]
```

lean-bsp passes those of the target's CPU in `app.json` (`cflags`). The BSP
adds them after all of its own flags for those sources (the target's, its
optimisation level, `-Og -g`, or `-Os -g` on `mpfs-disco-kit`, its warnings
and section flags), so that they win; its own sources never see them. They choose an
optimisation level, `-flto`, warnings, never the CPU or the ABI: lean-bsp
refuses `-mcpu`, `-march`, `-mabi`, `-mfloat-abi`, `-mfpu`, `-mthumb`,
`-marm` and the endianness flags, which are the target's (`cflags` in
`bsp.toml`), since objects built for another ABI would not link with the
BSP's, or would link wrong. An application that gives any declares
contract 1.7 or later: no older BSP, which would compile without them,
then serves it, and no older lean-bsp, which would ignore them, builds it.
`[app.sources]` refuses keys it does not know, so a misspelt `cflags` is
an error, not a build without them. Every BSP implements 1.7 or later.

### 64-bit cycle count (1.8)

Contract 1.8 adds one optional primitive, `cpu_cycle_counter64`, for
crypto-benchmark: on the PolarFire SoC's E51 its slowest calls last longer
than 2^32 cycles, 7.2 s at 600 MHz.

```c
uint64_t  bsp_cycle_count64(void);
```

It reads the counter `bsp_cycle_count` reads, at its full width: the low
32 bits are the same count, at the same rate, `bsp_cpu_freq_hz()`, so an
application may mix the two. It does not wrap while the board runs, and it
keeps counting with interrupts masked for any length of time. So no BSP
may maintain it from an interrupt, its tick or a counter's overflow, since
crypto-benchmark masks interrupts around the calls it times. lean-bsp
passes `LEAN_BSP_CYCLE_COUNT64=1` to the application's compilation when
the target offers it, so that one application compiles for every target
and times at 64 bits only where it can. Elsewhere a span stays the
`uint32_t` difference of two `bsp_cycle_count()` readings, right up to
2^32 − 1 cycles. A target that offers it offers `cpu_cycle_counter` too.

`mpfs-disco-kit` offers it on both targets: `mcycle`, which its 64-bit
harts read in one instruction. The Cortex-M BSPs count with the DWT's
32-bit `CYCCNT` and do not offer it. The Pico 2's Hazard3 cores could,
from `mcycle` and `mcycleh` (high, low, then high again), but nothing
needs it there yet. `mpfs-disco-kit` moved to 1.8 for it, and
`nucleo-l011`, a Cortex-M0+ without it, started at 1.8. The other BSPs
have nothing to add and stay at 1.7: they serve every application written
for 1.7 or earlier. [`checks/cycle64-check`](checks/cycle64-check/README.md) checks
the primitive on a board.

### The glue sequence

The entire contract surface inside `main()` is four lines, owned by the BSP:

```c
int main(void) {
    /* vendor-generated bring-up: HAL_Init(), SystemClock_Config(), MX_*_Init() ... */

    /* USER CODE BEGIN 2 */
    bsp_init();                 /* lean-bsp glue: tick timer, cycle counter, capabilities */
    app_init();                 /* weak; IRQs still masked here, deterministic ordering */
    __enable_irq();
    int rc = app_main();
    app_on_exit(rc);             /* weak default: nothing on bare metal, exit(rc) on linux-host */
    /* USER CODE END 2 */

    for (;;) {}
}
```

Returning from `app_main` on a board therefore parks the CPU rather than
resetting it: an application that has finished — a benchmark that has
printed its results — must not start over on its own. One that wants a
restart calls `bsp_reset()` itself.

`app_on_fault` is called from the BSP's own fault handlers (`HardFault_Handler`,
an assert macro, a stack-overflow guard, etc.) immediately before the BSP's
own default terminal action. It is a last-chance-to-react hook — it cannot
resume execution, since the BSP owns the vector table and the decision of
what "recovery" means for that board. `pc` is the address of the faulting
instruction where the BSP can tell, else 0: on Cortex-M the PC the core
stacked, which only an entry in assembly can find; on RISC-V `mepc`.
lean-bsp makes test and demo firmware, so a BSP reports a fault and stops;
it does not recover. The STM32 BSPs report a flash ECC double error's NMI
the same way.

On an Arm core with an FPU, the FPU is on before `bsp_init` (CMSIS
`SystemInit` or the startup code on the STM32s and the M5531, pico-sdk's
per-core runtime initialisation on the Pico 2), so code built for
`softfp` or `hard` may use it from `app_init` on.

## 2. Linker script decomposition

Today each board hand-rolls one linker script (see
`../cm-trace-stm32f207/STM32F207XX_FLASH.ld`), mixing a
board-specific memory map with boilerplate section layout that's identical
across boards of the same architecture family. lean-bsp splits this into
standard-named fragment files inside each generic BSP's `linker/` directory:

- `linker/memory.ld` — `ENTRY(Reset_Handler)`, the `MEMORY { RAM ... FLASH ... }`
  block, `_estack`, `_Min_Heap_Size`, `_Min_Stack_Size`. The one genuinely
  board-specific file.
- `linker/sections_head.ld` — `.isr_vector` through `.fini_array` (everything
  before `.data`), boilerplate shared across boards in the same family.
- `linker/sections_data.ld` — the `.data` section alone, kept separate
  because applications most often need to customize RAM-function or TCM
  placement right around here.
- `linker/sections_tail.ld` — `.bss`, `._user_heap_stack`, `/DISCARD/`.
- `linker/default.ld` — ready to use as-is:

  ```
  INCLUDE memory.ld
  SECTIONS {
      INCLUDE sections_head.ld
      INCLUDE sections_data.ld
      INCLUDE sections_tail.ld
  }
  ```

An application that needs a custom section copies `default.ld` into its own
repo (e.g. as `app.ld`) and inserts its section between the includes:

```
INCLUDE memory.ld
SECTIONS {
    INCLUDE sections_head.ld
    .my_special_data : { *(.my_special_data) } >RAM
    INCLUDE sections_data.ld
    INCLUDE sections_tail.ld
}
```

GNU ld's `INCLUDE` directive is valid anywhere a script line is, including
inside `SECTIONS {}`, so this directly realizes the README's "a default,
modular, linker script ... made up of several files with standard names such
that an application can make a custom linker script which include them."

The `sections_head/data/tail.ld` triplet is architecture-family boilerplate
(a Cortex-M variant today; a RISC-V variant would need its own set, mirroring
the existing split between `gcc-arm-none-eabi.cmake` and
`gcc-riscv-none-elf.cmake`) and belongs to the reusable, cross-project BSP
content — it should never again be hand-rolled per board.

## 3. CPU-type variation

A BSP is per-board, and a board implies a fixed set of available CPUs — for
the common single-core case, exactly one — so **all CPU-specific
scaffolding — compiler flags, the startup file, CMSIS device headers,
cache-control asm — moves entirely into each generic BSP repo**. lean-bsp
itself no longer needs to be CPU-portable the way the legacy core repos
were; that job now belongs to the BSP.

What does stay shared at the framework level is the *toolchain-family*
layer, not the CPU layer. `cmake/gcc-arm-none-eabi.cmake` is byte-identical
in `../cm-trace` and `../lean-ftl`; `../crypto-benchmark` carries its own
copy under `target/`, which has already drifted from the other two (LTO
flags, `gcc-ar`/`gcc-ranlib`). That drift is exactly the duplication
problem this design removes. None of the three copies carries an `-mcpu`
flag: they only set up compiler/archiver/linker plumbing common to *any*
Cortex-M target. lean-bsp ships one such file per toolchain family
(arm-none-eabi, riscv-none-elf, host gcc for `lean-bsp-linux-host`), and each
BSP's own build picks the matching toolchain file and layers its CPU flags,
startup file, and CMSIS headers on top. The CPU flags themselves are declared
once per target, in `bsp.toml` (`cflags`, §5), so the BSP's own build and an
application that builds its own library compile with the same flags.

Consequence for applications: an app library must never bake in
architecture flags of its own and should never need `#ifdef` per CPU for
ordinary logic — it receives its compiler and flags from the BSP target it
is built for. What an app may legitimately need is the CPU's *name* at build
time, to pick prebuilt per-CPU dependencies: crypto-benchmark links
third-party libraries built separately for each CPU (lean-benchmark,
pqmicrolib, wolfssl, PQRV, …), selected by CPU name in `link_ext.py`, and
some exist only for some CPUs (PQRV is RISC-V only). Each target therefore
declares its `cpu`, and lean-bsp hands it to the application's build (§5).
Where an app genuinely needs runtime numbers, `bsp_cpu_freq_hz()` and
`bsp_get_capabilities()->board_name` cover it.

Declaring the flags once matters in practice. Today crypto-benchmark
compiles its core with its own `target/<cpu>.cmake` flags while each BSP
compiles the rest of the firmware with its own, and the two already differ:
the core library linked into the RP2350 RISC-V firmware is built with
`-march=rv32imc_zbb_zbc_zbs_zbkb_zbkc_zbkx_zicsr`, while pico-sdk builds the
firmware around it with `-march=rv32imac_zicsr_zifencei_zba_zbb_zbs_zbkb`.
Nothing checks that such pairs are compatible.

### AMP SoCs with multiple cores

Some SoCs are AMP (Asymmetric Multi Processor): multiple cores, not all of
the same type, and/or with access to different resources. lean-bsp's scope
for them is deliberately narrow: **exactly one core runs the application's
`app_main`**, the one the chosen `target` names: the *application core*. The
BSP may run code of its own on the other cores, where the board cannot do
without it (companion code, below), and the application may hand work to
the other cores a target offers (helper cores, contract 1.6, below); otherwise they are left in their low-power/parked boot state. Out of
scope: several applications at once, threads and a scheduler, and SMP
(several identical cores running one program as equals).

The simplest case needs nothing on the other cores, and is how the RP2350 is
handled today, confirmed in
`../crypto-benchmark-rp2350/`. That chip has 2
Cortex-M33 and 2 RV32IMC (Hazard3) cores, of which only one pair — and
within it, only one core — is ever active for this project. A single BSP
repo covers both architectures: its `buildit` script maps a CLI argument to
pico-sdk variables (`rv32imcb` → `PICO_PLATFORM=rp2350-riscv`,
`PICO_GCC_TRIPLE=riscv-none-elf`; `cortex-m33` → `PICO_PLATFORM=rp2350-arm-s`,
`PICO_GCC_TRIPLE=arm-none-eabi`), doing a full `rm -rf build` + reconfigure
per target rather than building both in one tree. No code explicitly parks
or disables the sibling core — it simply stays in its boot-time reset state
because the app never calls the pico-sdk's `multicore_launch_core1()`.
crypto-benchmark's `hardware-platforms/rp2350.py` modelled this at the
tooling level as one board offering two selectable `sw_targets()`
(`cortex-m33`, `rv32imcb`); its successor, `pico2.py`, takes them from
lean-bsp. This case maps directly onto the
`[[bsp.targets]]` array defined in §5, since each entry carries its own
`toolchain`, `cpu` and `cflags`.

The harder case is two cores of the **same** architecture with **different**
resource access (e.g. two Cortex-M33 cores where core 0 and core 1 see
different peripheral or memory maps). Here, `toolchain` and `cpu` can't
disambiguate the targets. Rather than forking into a separate BSP repo per
core — which would fragment one SoC's board-support code across multiple
repos and registry entries for no reason other than a naming collision — a
`target`'s identity should be decoupled from its CPU architecture: its
`name` identifies a *physical core / resource set*, and `toolchain` and
`cpu` are just attributes of it, not the disambiguator. Two `targets`
entries may share the same `toolchain` and `cpu` while differing in
`linker_fragments` (a
different memory map) and in a `primitives_override` table (different
peripheral/resource access) — both already part of the `bsp.toml` schema in
§5.

#### Cores that cannot run alone: companion code

On some boards the core an application wants cannot start by itself:

- **PolarFire SoC** (one E51 monitor hart, four U54 application harts): the
  E51 always boots first, sets up clocks, DDR and I/O, and is the one that
  wakes a U54.
- **STM32H745** (a Cortex-M7 and a Cortex-M4 sharing one flash): each core
  boots from its own flash address, and the M7 normally sets up clocks and
  power for the M4.

The rule above still holds: one core runs the application. What the other
cores must run to make that possible is **companion code**, and it is the
BSP's: it has no application hooks, prints nothing, brings the board up,
starts the application core, then parks. The BSP's own `build` and `load`
produce and load it together with the application, so lean-bsp never sees a
second application, `bsp_api.h` gains nothing, and an application is the
same portable library on such a board as on any other. UART 0, the LEDs and
buttons, the tick and `bsp_reset()` belong to the application core;
`bsp_reset()` restarts the whole board, companions included.

Companion code comes in two shapes:

| Shape | Example | What the BSP's `build` produces |
|---|---|---|
| Same image | PolarFire SoC: Microchip's HAL is one program for all harts, which dispatches on the hart's number | one ELF: the application's hart runs `app_main`, the E51 runs the HAL's hardware setup and wakes it |
| Separate images | STM32H745: the two cores differ in CPU flags and flash address | the application's ELF, plus the BSP's own ELF for the other core |

The same-image shape needs nothing new from lean-bsp or from the loading
tools. The separate-images shape needs a build result that carries several
images and a loader that writes them in one operation, since a second
load would otherwise erase the first; both are added with the first board
that needs them.

On PolarFire SoC, one consequence of the same-image shape is accepted as
Microchip's own arrangement: for a U54 target the whole ELF is compiled for
the U54 (rv64gc), including the HAL code the E51 executes. That code uses no
floating point, and an instruction the E51 lacks traps at once.

#### Describing the cores

`targets` alone is enough for lean-bsp's own operations (build, load,
run, compatibility checking) — it never needs anything more than the target
list. The optional `[[bsp.cores]]` catalog exists one level up: it describes
the board's cores (`id`, `cpu`, `cflags`, `count`, `description`), and a
target's `core_id` names the one its application runs on. That serves two
things `targets` doesn't do on its own:

- **Avoiding duplicated metadata when the same physical core has more than
  one `target`.** This isn't limited to AMP — it also happens on a
  single-core chip that can boot from more than one source. A core that can
  boot from internal NOR flash or from external QSPI flash needs two
  `targets` (`core0_nor`, `core0_qspi`: different `linker_fragments`,
  possibly different `primitives_override` for flash access), but they're
  still the same physical core with the same `cpu`, `cflags` and
  `description`. A shared `core_id` lets both reference one `[[bsp.cores]]`
  entry and inherit those from it, instead of repeating that metadata.
- **Hardware topology independent of build targets.** `targets` only
  lists what's currently *buildable*. A board's physical topology can be
  broader than that — e.g. an SoC with a spare core that has no `target`
  yet because nothing builds for it today. `[[bsp.cores]]` lets
  `lean-bsp show-bsp`/`capabilities` describe "this SoC has these physical
  cores" as its own piece of information, without waiting for every core to
  gain a corresponding buildable target.

`[[bsp.cores]]` is optional — not something every BSP must populate. RP2350
doesn't need it (its two `targets` are already fully self-describing, each
with its own `cpu`); a board with companion code, the same-arch AMP example
and the NOR/QSPI boot-source example all gain from it.

Whichever case applies, what the other cores do — stay unstarted, as on the
RP2350, or run the BSP's companion code and then park — is the BSP's
responsibility for the chosen `target`, and needs nothing in `bsp_api.h`.
Only helper cores, where the application itself runs code on another core,
are part of the contract (below).

Three illustrative `bsp.toml` fragments — the RP2350 case (targets
disambiguated by architecture), PolarFire SoC (companion code, same image)
and a hypothetical same-arch AMP case (targets disambiguated by `core_id`
and resource overrides):

```toml
# RP2350: two cores of different architectures, same BSP repo
# (cflags as pico-sdk's own toolchain files set them)
[[bsp.targets]]
name = "cortex-m33"
cpu = "cortex-m33"
toolchain = "arm-none-eabi"
cflags = ["-mcpu=cortex-m33", "-mthumb", "-march=armv8-m.main+fp+dsp"]
linker_fragments = ["memory-arm.ld"]
run_mode = "auto-after-load"

[[bsp.targets]]
name = "rv32imcb"
cpu = "rv32imcb"                     # the name apps already use for this core's prebuilt libraries
toolchain = "riscv-none-elf"
cflags = ["-march=rv32imac_zicsr_zifencei_zba_zbb_zbs_zbkb", "-mabi=ilp32"]
linker_fragments = ["memory-riscv.ld"]
run_mode = "auto-after-load"
```

```toml
# PolarFire SoC: the application on the E51, or on the first U54 with the E51 as its companion
[[bsp.cores]]
id = "e51"
cpu = "rv64imac"
description = "monitor hart: boots first, sets the board up, wakes the others"

[[bsp.cores]]
id = "u54"
cpu = "rv64gc"
count = 4
description = "application harts, started by the E51"

[[bsp.targets]]
name = "e51"
core_id = "e51"
toolchain = "riscv-none-elf"
cflags = ["-march=rv64imac_zicsr_zifencei", "-mabi=lp64", "-mcmodel=medany", "-mstrict-align"]
run_mode = "auto-after-load"

[[bsp.targets]]
name = "u54"                         # hart 1; harts 2 to 4 stay parked
core_id = "u54"
toolchain = "riscv-none-elf"
cflags = ["-march=rv64gc", "-mabi=lp64d", "-mcmodel=medany", "-mstrict-align"]
run_mode = "auto-after-load"
```

```toml
# Hypothetical SoC: two same-architecture cores with different resources
[[bsp.cores]]
id = "core0"
cpu = "cortex-m33"
cflags = ["-mcpu=cortex-m33", "-mthumb"]
description = "application core: full peripheral set, external flash"

[[bsp.cores]]
id = "core1"
cpu = "cortex-m33"
cflags = ["-mcpu=cortex-m33", "-mthumb"]
description = "radio core: BLE controller registers, no external flash"

[[bsp.targets]]
name = "core0-app"
core_id = "core0"                    # cpu and cflags inherited from the core
toolchain = "arm-none-eabi"
linker_fragments = ["memory-core0.ld"]
run_mode = "auto-after-load"
[bsp.targets.primitives_override]
flash_read = true
flash_write = true

[[bsp.targets]]
name = "core1-radio"
core_id = "core1"
toolchain = "arm-none-eabi"
linker_fragments = ["memory-core1.ld"]
run_mode = "auto-after-load"
[bsp.targets.primitives_override]
flash_read = false
flash_write = false
```

### Helper cores (contract 1.6)

*Checked with crypto-benchmark's session on 2026-11-29; done on the Pico 2
and used by crypto-benchmark since 2026-11-30 (the steps below).*

crypto-benchmark benchmarks a library on a *core set* (`cortex-m33`,
`2xcortex-m33`, ...): the library is called on the first core, where time
is measured, and may hand parts of its work to the others. A library that
uses the RP2350's second Cortex-M33 this way exists. The old Pico 2 board
repository linked pico-sdk's `pico_multicore` for it, so that the library
could start that core with `multicore_launch_core1`, which ties it to one
SDK. Helper cores give it a portable way.

Terms: the *application core* runs `app_main`; a *helper* is another core
on which the application runs code of its own when the application core
asks; *companion code* stays the BSP's own (above). A core is never both a
helper and a companion.

Sketch of what contract 1.6 adds to `bsp_api.h`:

```c
/* ---- helper cores: optional, bsp.toml primitive helper_cores (since contract 1.6) ----
 * Cores besides the application core that the application may run code on, numbered from 1; the
 * application core is 0. lean-bsp passes LEAN_BSP_HELPERS, their number, to the application's
 * compilation (not defined when the target offers none). A helper starts parked.
 * bsp_helper_start(h, stack, stack_bytes, ctx) makes helper h enter app_helper_main(h, ctx) on that
 * stack, which the application owns: 16-byte aligned, a multiple of 16 bytes. It returns at once,
 * without waiting for the helper to get there; bsp_helper_busy(h) is true from the call. When
 * app_helper_main returns, the helper parks again and may be started again. A parked helper
 * sleeps. */
void     app_helper_main(unsigned helper, void *ctx);  /* BSP -> app hook: runs on the helper */
bool     bsp_helper_start(unsigned helper, void *stack, size_t stack_bytes, void *ctx);
                                                       /* false if h is not parked or does not exist */
bool     bsp_helper_busy(unsigned helper);             /* from the start until app_helper_main returns */
unsigned bsp_core_index(void);                         /* 0 on the application core, h on helper h */
/* and app_on_fault's reasons gain APP_FAULT_HELPER, after APP_FAULT_UNKNOWN */
```

The rules around it:

- **What a helper may call:** `bsp_cycle_count` (its own core's counter),
  `bsp_cycle_count64` where the target offers it (likewise, since 1.8),
  `bsp_cpu_freq_hz` (its own clock) and `bsp_core_index`, besides the
  application's own code and data. Everything else is the application
  core's: UART 0, LEDs, buttons, delays, reset, caches, the heap count, the
  cycle timer, NVM. A helper does not allocate: newlib's `malloc` is not
  shared between cores, and the heap count is the application core's.
- **While a helper runs**, the application core may still call every
  primitive, `bsp_clear_caches` included, with the helper executing from
  flash: clearing a cache never stops another core's code. The one
  exception is NVM on a board where erasing or writing the flash stops it
  serving code (the Pico 2): there `erase` and `write` fail while a helper
  is busy. A parked helper, asleep outside flash, is never in the way.
- **Events:** the application may use the CPU's wait-for-event and
  send-event instructions to idle and wake cores (WFE and SEV on Arm; on
  the RP2350's Hazard3, the `h3.block` and `h3.unblock` hints that
  pico-sdk's `__wfe` and `__sev` use), including WFE on a helper with its
  interrupts off. On a board that offers helpers, an event sent on one core
  wakes a core waiting on another. Events may be spurious, from the BSP or
  from the application: a waiting core re-checks what it waits for, and a
  parked helper woken by the application's event goes back to sleep.
- **A parked helper sleeps:** between wake-ups it executes nothing, and the
  little it executes when woken sits in RAM or ROM, never in flash, so a
  parked helper costs the application core nothing, its flash fetches
  included. This holds before the first start (the core may stay where the
  chip's boot left it, if it sleeps there: the RP2350's boot ROM waits in
  WFE) and after each return. It matters to every application, not only
  those with helpers: on the Pico 2 a second core idling in a
  10-instruction poll loop in flash made the operations on the first core
  about 15 % slower (5 % with the loop in RAM), and asleep in WFE it cost
  nothing measurable (crypto-benchmark, 2026-11-17). A BSP moving to 1.6
  must leave its one-core figures unchanged.
- **What runs there:** interrupts are off; no tick, no `app_init`, no
  `app_tick`. The BSP sets the core up as far as the application's code
  needs it (on Cortex-M, the FPU on) and, where the core has a stack limit
  register, sets it to the bottom of the stack given, so that an overflow
  faults instead of overwriting.
- **Memory:** every RAM the application reaches is shared with its helpers
  and coherent, the application core's stack included (a helper may work on
  objects in the caller's stack frames, so a board that puts that stack in
  a bank another core cannot reach offers no helpers): what one core
  stores, the others see after a C11 fence,
  without cache maintenance, and C11 atomics on 32-bit objects work across
  cores. A board whose caches make that false (the STM32H745's Cortex-M7
  data cache) offers no helpers until the contract says how to share
  memory there.
- **One CPU, one image:** a helper is a core of the application core's
  `cpu`, running code from the same image. A helper of another CPU needs an
  image of its own, which comes with the first board that needs it (the
  STM32H745: a Cortex-M7 caller, a Cortex-M4 helper), together with the
  separate-images companion shape. That is why `app_helper_main` is a hook
  rather than a function pointer handed to `bsp_helper_start`: a pointer
  cannot cross images, a symbol can. Its weak default and the code that
  calls it are the BSP's, built without LTO, so §5's trap with LTO
  archives does not apply when an application's archive overrides it.
- **Time:** the application core measures. A helper's `bsp_cycle_count` is
  its own core's counter: the same rate where the cores share a clock, not
  the same origin.
- **Reset:** `bsp_reset()` restarts the whole board, helpers included.
- **A fault on a helper** parks the helper, and the application core
  reports it: `app_on_fault(APP_FAULT_HELPER, pc)`, `pc` the helper's
  faulting instruction, then the BSP's terminal action, as for any fault.
  The report path stays the application core's (UART 0, and on the Pico 2
  the USB stack polled by hand), and that core may be spinning on shared
  RAM for work that will never come, so the BSP interrupts it: at once
  where the chip lets one core interrupt the other in a way the
  application cannot mask (on the Pico 2's Cortex-M33s, the SIO's
  interrupt routed to the NMI, confirmed in step 2), else at the
  application core's next tick or helper call. `APP_FAULT_HELPER` follows
  `APP_FAULT_UNKNOWN`, so the earlier values stay; which helper faulted is
  not told, the first boards having one.
- **The stack:** the application owns it, so the stack counts in the
  application's static RAM (crypto-benchmark reports helpers' RAM in its
  footprint) and the application measures its use by painting it, as
  lean-benchmark does below the caller's stack pointer. A stack the BSP
  owned, sized from `app.toml`, would shorten `bsp_helper_start` but need
  `bsp.toml`/`app.toml` plumbing and a way to find the stack to paint it.

Two ways of using a helper both work. Either one `bsp_helper_start` per
piece of work, the helper parking in between, each start costing a wake-up;
or a serve loop: `app_helper_main` runs the library's own loop on a context
in shared RAM, takes the work the application core posts there, and returns
when told to stop. The second is how crypto-benchmark's two-core library
works: started once, it sleeps in WFE between pieces of work, the
application core wakes it with SEV, and a library call never waits for it.

In `bsp.toml`, a target that offers helpers says how many, with
`helper_cores = true` among its primitives (or in its
`primitives_override`):

```toml
[[bsp.targets]]
name = "cortex-m33"
cpu = "cortex-m33"
# ...
helpers = 1                          # the pair's second core
```

`lbsp show-bsp` and `capabilities --json` list each target's helpers (in
the JSON, `helpers` in each entry of `targets`, 0 when none). An
application that cannot do without them requires `helper_cores` in
`[app.requires]`; one that uses them when present compiles that code under
`#ifdef LEAN_BSP_HELPERS`, so it still builds for targets without them.
crypto-benchmark derives its core sets from that list: `cortex-m33` and
`2xcortex-m33` on `pico2`. A target's helpers are cores of its own `cpu`,
so a count is enough; helpers of another CPU will need the
`[[bsp.cores]]` id they run on.

The first boards:

| BSP | Target | Helpers |
|---|---|---|
| `pico2` | `cortex-m33` | 1: the second Cortex-M33 |
| `pico2` | `rv32imcb` | 1: the second Hazard3 |
| `mpfs-disco-kit` | `u54` | 3: harts 2 to 4, later |
| `mpfs-disco-kit` | `e51` | none: the U54s are another CPU |

Steps:

1. Done (2026-11-29): lean-bsp's contract 1.6, 1.5 plus the block above;
   `helpers` and the `helper_cores` primitive in the manifest, which
   refuses helpers without the primitive, the primitive without helpers,
   and either below 1.6; `LEAN_BSP_HELPERS` for the application's
   compilation; the helpers in `show-bsp` and `capabilities` (`helpers` in
   each JSON target); tests. The other BSPs stay at 1.5 until they need
   more.
2. `lean-bsp-pico2` at 1.6, both targets. Core 1 stays in the boot ROM's
   wait, asleep, until the first start. Each start resets it into that
   wait and launches it on the application's stack through the ROM's FIFO
   protocol (pico-sdk's `multicore_reset_core1` and
   `multicore_launch_core1_with_stack`); after each return it parks in a
   BSP loop in RAM, asleep in WFE. A fault on core 1 rings an SIO doorbell
   to core 0, routed to its NMI on the Cortex-M33. `linker/default.ld`
   keeps including pico-sdk's `memmap_default.ld`, so code an application
   puts in `.time_critical.*` runs from RAM on either core. A helper-check
   application (now `checks/helper-check` in this repository, for every
   BSP that offers helpers):
   - a counter both cores increment atomically, and a ping-pong through
     shared RAM, both ways woken by SEV, with objects in the caller's
     stack frames;
   - the helper's stack painted, both cores' cycle counts, a second start
     after a return, a spurious event sent to a parked helper;
   - `bsp_clear_caches` in a loop on the application core while the
     helper runs from flash, and an NVM write refused while it is busy;
   - a helper that faults and one that overflows its stack, each reported
     by the application core while it spins with interrupts masked;
   - `app_helper_main` defined in an LTO archive, as crypto-benchmark's
     will be;
   - a timed loop on the application core with the helper parked, before
     its first start and after a return, against the same firmware on the
     1.5 BSP: the figures must not move.

   Checked on the board for both targets, interrupts on and masked on the
   application core. crypto-benchmark's session then runs a one-core
   benchmark before and after the BSP's move to 1.6.

   Done on the board (2026-11-29), both targets: every check passes, with
   interrupts on and masked. A ping-pong round takes 25 cycles on the
   Cortex-M33 and 32 on the Hazard3; pico-sdk's set-up and the BSP's
   entry use 48 and 68 bytes of the helper's stack. A helper's fault is
   reported by core 0 as `APP_FAULT_HELPER` with the faulting instruction,
   on the Cortex-M33 through the NMI while core 0 spins with interrupts
   masked and calls nothing; a stack overflow there is reported with `pc`
   0. The parked helper costs nothing: code in flash and code in RAM on
   SRAM data take exactly as many cycles as on the 1.5 BSP, before the
   first start and after a return (45,113 on the Cortex-M33; 53,302 and
   49,203 on the Hazard3), and code in flash on flash data stays
   within its run-to-run spread of 0.3 %. The controls show the
   measurement sees interference: a helper spinning in flash makes code in
   flash 6.8 % slower on the Cortex-M33 and 7.7 % on the Hazard3, one
   spinning in RAM makes code in RAM 4.5 % and 3.1 % slower, and one asleep
   in WFE costs nothing. One lesson for tests: with interrupts masked the
   Pico 2 serves USB only while it prints, so a firmware that masks at
   once may miss the reset lean-bsp's `run` sends just after a flash.

   crypto-benchmark's one-core benchmark (2026-11-30), both targets: 10
   calls of 7 libraries, 34 operations, two rounds on each BSP,
   interleaved. Stack and heap are identical in every trial, and the
   benchmarked code is identical apart from its addresses: the BSP's
   growth moves it in flash (+152 bytes of code on the Cortex-M33, +84
   or +86 on the Hazard3). The run-to-run spread is at most 0.09 % per
   operation. Most changes stay within 0.05 %; a few calls whose code
   runs from flash shift by up to 0.43 %, either way, well beyond the
   spread. That is placement in the XIP cache, which any change of the
   BSP's size brings, not a cost of the helper: for one core the 1.6 BSP
   is neutral, and an application moving to it may see figures of code
   in flash move by a few tenths of a percent.
3. crypto-benchmark's side, by its session: core sets from
   `capabilities --json`, the glue's `app_helper_main` handing over to the
   library, and the helper's stack in the footprint.

   Done on the Pico 2 (2026-11-30): crypto-benchmark offers `cortex-m33`,
   `2xcortex-m33`, `rv32imcb` and `2xrv32imcb` there. Its glue's
   `app_helper_main` calls the entry point and argument a library hands
   over through `ctx`, and the library's helper stack is its own static
   array, so it counts in the footprint. The application stays at
   contract 1.5, so the 1.5 BSPs still serve it. It compiles its helper
   glue only for a set of several cores, so its one-core firmwares stayed
   byte for byte as they were; on the Pico 2, §1's rule on sections now
   makes that unnecessary. On two Cortex-M33 cores, a private library's
   ML-DSA-87 takes 21 % to 30 % fewer cycles than on one for each
   operation it splits across the cores, within 0.7 points of the same
   library on crypto-benchmark's earlier Pico 2 firmware. Helper faults
   and two Hazard3 cores were not exercised: no library uses them yet.

The helper's fault handling and the stack's owner were decided on
2026-11-29. The same day crypto-benchmark's session checked the draft
against its two-core library: it fits, and the rules on events, the
caller's stack, a sleeping parked helper and clearing caches while a helper
runs come from that check.

## 4. Compatibility with silicon-vendor-generated code

This contract is designed to survive being dropped into a silicon vendor's
generated project almost verbatim, which the README requires ("BSP can be
based on Silicon vendors code generator" / "application can be opened with
Silicon vendor tools and debugged as such"). Confirmed against the real
generated files in `../cm-trace-stm32f207`:

- CubeMX wraps customization in `/* USER CODE BEGIN n */ ... /* USER CODE
  END n */` markers and preserves them verbatim across regeneration. The
  four-line glue sequence from §1 fits entirely inside one such block, so a
  generic BSP built from CubeMX stays regeneration-safe.
- `bsp_api.h` and the BSP's own `bsp_*.c` files are added as ordinary extra
  sources/includes — CubeIDE tolerates arbitrary added sources as long as
  generated files outside the USER CODE markers aren't hand-edited.
- The project's generated `*_FLASH.ld` is swapped for the BSP's
  `linker/default.ld` (or an app's custom `.ld`) at the build-configuration
  level, independent of CubeMX regeneration.
- The fault handlers (HardFault, MemManage, BusFault, UsageFault) are the
  BSP's own, with "Generate IRQ handler" unticked for them in the `.ioc`
  (NVIC, Code generation): a handler in C cannot find the frame the core
  stacked, so each enters through a few instructions of assembly that hand
  `app_on_fault` the faulting PC. The NMI keeps its generated handler; a BSP
  that reports it adds its calls inside the handler's USER CODE markers in
  `Core/Src/stm32*_it.c`.
- `bsp_uart_tx()` and friends are implemented in the BSP's own
  non-generated files on top of the vendor HAL (e.g. `HAL_UART_Transmit(...)`
  inside `bsp_uart.c`) — never by hijacking the vendor's own weak HAL
  callbacks, so the two weak-symbol namespaces stay orthogonal.
- Because the application is a plain static library with no `main()`,
  startup, or default linker script of its own, it folds into the vendor
  IDE project as an ordinary referenced library or extra source folder — the
  project remains one single project, openable and debuggable with vendor
  tools exactly as the README requires.

Debugging works that way today: `nucleo-f207`'s firmware, built by
lean-bsp, debugs in STM32CubeIDE 2.0.0, which imports the ELF and finds the
application's, the BSP's and the HAL's sources through its debug
information (that BSP's README has the steps). The IDE debugs; lean-bsp
keeps building.

The contract itself is pure C — one header plus a handful of `.c`/`.ld`
files — with no build-system dependency baked in (unlike lean-ftl's
`LFTL_ACCESSORS` CMake-variable selection, which forces a specific build
system). That means it plugs unchanged into every BSP build system already
observed across the legacy repos: plain STM32CubeMX-generated Makefiles,
CMake + vendor SDK (Raspberry Pi Pico SDK), and a hand-written Makefile
over CMSIS-Toolbox packs (`../crypto-benchmark-m5531`, which still keeps its
csolution/cproject YAML alongside) — without lean-bsp needing to pick a
winner.

## 5. The Python CLI, BSP adapter contract, and registry

### Process-boundary contract, not import-boundary

lean-bsp never imports a BSP's Python code in-process, and it never mandates
a shared build backend. This generalizes the closest prior art,
crypto-benchmark's `hardware-platforms/{stm32u5,rp2350,m5531}.py` (until
crypto-benchmark cab6524 replaced them with
`hardware-platforms/{nucleo-u5a5,numaker-m5531,pico2}.py` on
`leanbsp_platform.py`, which drive lean-bsp), where each board exposed
`sw_targets()`/`build_cmd()`/`load_cmd()`/`run_cmd()` functions that
*describe* a subprocess command rather than running vendor logic
in-process. The m5531 helper's `run_cmd()` still carried, commented out
since its `./run` script had become scriptable, an
`input("Start the firmware manually ... then press ENTER")` fallback from
when that board's run step needed a human.

Every BSP exposes:

1. A static manifest, **`bsp.toml`**, at the BSP repo root — pure data,
   parsed with the standard library's `tomllib`, so browsing and
   compatibility-checking a BSP requires no tool execution at all.
2. One executable **entry point** (declared in the manifest, e.g.
   `entry_point = "bsp_cli.py"`) that lean-bsp always invokes via
   `subprocess`, answering four verbs. Nothing requires the entry point to
   be Python — only that some runnable program answers these verbs. A
   `.py` entry point is run with lean-bsp's own interpreter, whatever its
   shebang would find, so it can import lean-bsp's helpers (below):

   | verb | invocation | result (last stdout line, JSON) |
   |---|---|---|
   | `capabilities` | `entry_point capabilities --json` | dynamic capability data, merged by lean-bsp with the static `bsp.toml` |
   | `build` | `entry_point build --app-json <path> --target <t> --bdir <dir>` | `{"status": "ok\|error\|manual", "artifact": {"elf": ..., "bin": ..., "hex": ...}}` |
   | `load` | `entry_point load --bdir <dir> [--target <t>]` | `{"status": "ok\|error\|manual"}` |
   | `run` | `entry_point run --bdir <dir> [--target <t>] [--detach] [--timeout <s>] [--until <text>]` | `{"status": "ok\|error\|manual", "com_device": ..., "exit_code": ...}` |

   `status: "manual"` formalizes that m5531-style workaround as a first-class
   outcome, not an ad hoc hack, for BSPs whose build/flash step genuinely
   requires a human (a vendor IDE with no headless mode, for instance).

   `--app-json` names the resolved application, which lean-bsp writes to
   `<bdir>/.lean-bsp/app.json` before every build: absolute paths of its
   source files and include directories, its defines (`app.toml`'s merged
   with `--define`), its custom linker script if any, and — for an
   application with `[app.build]` — the archive to link after its sources
   (`lib`) and the flags that needs (`link_flags`). A BSP reads that file rather than parsing `app.toml`, so no BSP
   carries its own `app.toml` parser and the schema can evolve without
   touching every BSP.

   `run` starts the firmware from reset. Where completion is observable —
   `run_mode` `native-process` or `emulator` — `run` waits for the app to
   exit, forwarding its output and reporting `exit_code`. On a board there is
   no general way to observe a bare-metal `app_main` returning, so
   `exit_code` is `null`; a board BSP that can follow its console (through
   lean-hwbridge, below) streams it instead, until the text given with
   `--until <text>` shows up, `--timeout` expires or Ctrl-C — the firmware
   keeps running either way, and `--until` failing to show up within the
   timeout is an error, so `lbsp build-load-run --until 'hello-world done'
   --timeout 60` is a test. `--detach` makes `run` return as soon as the app
   is running. `--timeout <s>` defaults to none (`-1` also means wait
   forever), so a debugger can sit on a breakpoint indefinitely.

   Board BSPs reach the hardware through
   [lean-hwbridge](https://github.com/sebastien-riou/lean-hwbridge) (`hwbridge`
   on PATH, or the command in `HWBRIDGE`): it flashes, resets, powers boards
   through a usbman hub and relays their serial ports, for a sandboxed
   session as for a terminal, and lets a BSP capture a boot report from its
   first byte. The board is the usbman nickname in `HWBRIDGE_BOARD`, by
   default the BSP name. Without a bridge, `load` and `run` report
   `manual`, with the command to run by hand. The bridge's report of the
   last `load` and of the last `run` (the programming tool's own output,
   or the error) stays in the build directory, `bridge-load.log` and
   `bridge-run.log`: on 2026-11-28 an ST-LINK flash and reset reported
   success without reaching the chip, and the programmer's output, which
   would have said what it talked to, was gone.

   `com_device` is the path a host-side tool opens to talk to the app's
   UART 0: a USB serial device on a board, or `hwbridge:<nickname>` when the
   BSP goes through lean-hwbridge; on `linux-host`, a
   pseudo-terminal when run with `--detach` (crypto-benchmark's own linux
   target already opens one through `/dev/ptmx` and prints its name) and
   `null` when `run` waits, since UART 0 is then the terminal; or `null`
   when nothing is reachable. Finding it is the BSP's job, as each crypto-benchmark BSP's
   `find-uart` script already does. `run` reports it rather than `load`,
   because a board whose USB serial port is provided by the MCU itself
   re-enumerates on every reset. A host-side tool connects only after `run`
   has returned: `load` may already have started an instance, and on the
   m5531 that instance boots while the debugger is still detaching, so its
   cycle counter reads zero (see the comment in
   `../crypto-benchmark/benchmark.py`). lean-bsp's own `run` and composite
   commands end their output with the BSP's JSON result line, so a
   host-side tool can script against `com_device` directly.

   After a successful build, lean-bsp — not the BSP — writes
   `<bdir>/.lean-bsp/build-result.json`, recording the artifact paths
   the BSP returned together with the build's provenance: the BSP's registry
   name and the local path it resolved to, the `target`, the application
   path, the `--define` values, and the contract version. That makes a build directory fully
   self-describing, which is what lets `load` and `run` work from
   `--bdir` alone. Keeping this bookkeeping on lean-bsp's side also
   spares every BSP author from reimplementing it — a BSP need not even know
   the registry name it was fetched under. If the recorded BSP path has since
   moved, lean-bsp re-resolves it from the recorded name.

lean-bsp mandates the *contract* (manifest + subprocess verbs) for every
BSP, which is what makes arbitrary build systems supportable from day one —
a legacy vendor Makefile, a CMSIS-Toolbox csolution, or a vendor IDE can all
be wrapped by a few lines of `entry_point` glue that shells out to `make`,
`cmake --build`, `cbuild`, or prints the manual-step message. It does **not**
mandate a specific build tool. For *new* BSPs, lean-bsp ships helper
modules, `leanbsp.backends`, so a new BSP's entry point can call into them
in a few lines rather than hand-rolling subprocess plumbing — while nothing
requires a BSP to use them:

- `board` answers the four verbs around a description of the board (its
  title, and how to flash and run it by hand) and a build function:
  results, the build directory's state, and `load`/`run` through
  lean-hwbridge. All the board BSPs are built on it; their
  `bsp_cli.py` is the board's data plus, for pico2, its CMake step.
- `gcc` is the plain gcc build four of them share: the BSP's sources and
  the application's compiled in parallel with the target's `cflags`, linked
  with one linker script, then the HEX and BIN images. `CROSS_COMPILE`
  names the toolchain and must match the target's `toolchain` triple.
- Later: `cmake_generic`, extracted from the confirmed near-identical
  `cmake/generic_binary.cmake` + `cmake/git_version.cmake` + toolchain-file
  scaffold duplicated across all three legacy repos.

### Manifest schemas

`bsp.toml`, in the BSP repo root:

```toml
[bsp]
name = "linux-host"
lean_bsp_contract_version = "1.5"    # version of the app_*/bsp_* contract this BSP implements
version = "0.3.0"
description = "Run/debug apps as a native Linux process"
maintainer = "sebastien.riou@pqshield.com"
entry_point = "bsp_cli.py"

[bsp.hardware]
flash_bytes = 0
ram_bytes = 0

# [bsp.mcu] and [[bsp.parts]]        # a BSP that drives a board names what it is made of (§1, 1.5);
                                     # linux-host, a native process, names nothing

[bsp.build]
backend = "custom"                   # cmake-generic | make | cmsis-toolbox | custom (informational only)
requires_tools = ["gcc", "make"]     # used by `lean-bsp doctor`

[bsp.setup]
steps = []                           # idempotent commands `lean-bsp fetch` runs from the BSP root,
                                     # e.g. ["./setup-pico-sdk", "./setup-picotool"] for rp2350

[bsp.primitives]                     # default primitive support; overridable per target
uart = true
led = false
button = false
cpu_cycle_counter = true
cpu_cycle_counter64 = false          # contract 1.8: bsp_cycle_count64, the same counter at 64 bits (§1)
cpu_frequency = true
cache_clear = false
heap_usage = true
flash_read = false
flash_erase = false
flash_write = false

[[bsp.targets]]
name = "native"
cpu = "native"                       # linux-host deliberately names no CPU architecture:
                                     # it builds and runs on whatever machine you are on
toolchain = "gcc"                    # host default compiler; or a full triple for a
                                     # cross-toolchain, e.g. "arm-none-eabi-gcc"
cflags = []                          # CPU/ABI flags for every object linked into this target,
                                     # the application's own library included
linker_fragments = []                # standard-named linker-script include files this target provides
run_mode = "native-process"          # native-process | auto-after-load | debugger-attach | manual | emulator
# trustzone = "off"                  # on an Armv8-M CPU with TrustZone: off | secure | non-secure (§1, 1.5)
# helpers = 1                        # other cores of this cpu the application may run code on, with
                                     # helper_cores = true among its primitives (§3, contract 1.6)
# core_id = "core0"                  # optional: the [[bsp.cores]] entry the application runs on, for AMP boards
                                     # where target identity isn't fully captured by name/cpu alone;
                                     # the target then inherits cpu and cflags from that core
# [bsp.targets.primitives_override]
# flash_write = true                 # overrides [bsp.primitives] for this target only
```

A `target` here is a build variant the BSP offers — a physical
core/resource-set on an AMP board, or a boot source on a single-core chip —
and its `name` identifies it. Note that this is neither of the two things
"target" usually means elsewhere: it is not an architecture triple (as in
`cargo build --target`) and not a build-system artifact (as in
`cmake --build . --target`). The CPU is merely one attribute of a target,
carried in `cpu`, alongside its compiler flags (`cflags`) and compiler
family (`toolchain`); the board is named by `--bsp`. Those three are
per-target rather than per-BSP because one board can offer several CPUs —
the RP2350 offers two. See §3's
"AMP SoCs with multiple cores" for the full rationale and worked examples,
including the optional `[[bsp.cores]]` catalog that a `core_id` can
reference.

`linux-host` is the one BSP where the CPU is deliberately left unspecified.
Its purpose is to build and run an application natively on the developer's
own machine, so the underlying architecture is whatever that machine
happens to be — x86-64, Arm, or anything else that runs Linux. It therefore
declares a single `native` target (`cpu = "native"`, no `cflags`) built with
the host's default compiler, and neither its manifest nor its registry entry
enumerates host architectures: there is nothing to choose between, and
listing specific ones would only imply a portability limit the BSP doesn't
have.

`app.toml`, in the application repo root:

```toml
[app]
name = "hello-world"
lean_bsp_contract_version = "1.1"
version = "0.1.0"
default_bsp = "linux-host"           # optional: which BSP to use when --bsp is not given

[app.requires]                       # subset of bsp.primitives this app actually calls
uart = true
cpu_cycle_counter = false

[app.sources]                        # the BSP's build compiles these files itself
files = ["app_main.c"]
include_dirs = ["."]
defines = []
# cflags = ["-O2"]                   # contract 1.7: after the BSP's flags, these files only (§1)
# [app.sources.cflags_by_cpu]
# cortex-m33 = ["-flto"]

# [app.build]                        # with or instead of [app.sources]: an archive the app
# lib = "build/{cpu}/libapp.a"       # built itself, which the BSP links (see below)
# link_flags = ["-flto"]
# [app.build.link_flags_by_cpu]
# rv32imcb = ["-Wl,--no-relax-gp"]

[app.linker]
custom_script = ""                   # optional path to an app-authored top-level .ld
```

`default_bsp` is a convenience, not a declaration of allegiance: it says
which BSP to use when the user names none, and nothing more — the
application remains buildable against any BSP whose primitives satisfy
`app.requires`. `linux-host` is the natural value for most applications,
since it is the one BSP that works on any developer's machine, so a fresh
clone builds and runs with no hardware attached and no options typed. An
application that is only meaningful on real hardware can of course name that
board instead, and one that would rather force an explicit choice simply
omits the key.

A BSP is therefore resolved from the first of: an explicit `--bsp`, the
`LEAN_BSP_DEFAULT_BSP` environment variable (so an engineer working on one
board all week can override every app's default once, in their shell), then
`app.toml`'s `default_bsp`. If none of the three yields a BSP, the command
fails and lists the BSPs available locally. If the resolved BSP is known to
the registry but not cloned yet, the error names the exact
`lbsp fetch <name>` command to run rather than fetching implicitly — a build
should not reach the network on its own.

A BSP *name* resolves to the directory `lean-bsp-<name>` in the workspace:
the directory that holds the application's repository (the parent of its
git root), which is where `fetch` clones it. `--bsp` also accepts a path,
for a BSP checked out anywhere else; a value containing `/` is a path.

Compatibility checking (for a chosen `target`): every key set to `true`
in `app.requires` must also be `true` in the BSP's effective primitives
(defaults merged with any per-`target` override),
`lean_bsp_contract_version` must match, and the BSP's `include/bsp_api.h`
must be identical to lean-bsp's canonical header for that version. A
mismatch fails fast, listing exactly which primitives, version or header
are wrong — this is the guard that
replaces crypto-benchmark's silent divergence between emulated and real
boards.

lean-bsp itself never generates a linker script or invokes a compiler
directly: it resolves `--app`/`--bsp` and the `target` (see below —
omitting `--target` is fine when the BSP declares only one), runs the
compatibility check, writes the resolved `app.json`, and invokes the BSP's
`entry_point build`. The BSP's own native build system does the actual
compiling and linking.

That covers an application small enough to be a list of sources. An
application with a build of its own builds its archive itself, before
lean-bsp runs, and names it in `[app.build]` — crypto-benchmark, for
instance, is a CMake project, run once per benchmarked configuration, that
links a crypto library and lean-benchmark into one archive per CPU, with
LTO objects on Arm:

- `lib` is the archive, relative to the application's root; `{cpu}` stands
  for the target's `cpu`. `lbsp build` fails, naming the path, when it does
  not exist: lean-bsp runs no build command of the application's.
- `link_flags`, and `link_flags_by_cpu` for one CPU, are what linking that
  archive needs (`-flto` for LTO objects; `-Wl,--no-relax-gp` on `rv32imcb`
  for assembly that uses `gp`).
- `[app.sources]` may still list files, which the BSP compiles as usual and
  links before the archive: the hooks the BSP defines weakly (`app_init`,
  `app_on_fault`, ...) belong there, since the linker takes from an archive
  only what something still needs.

lean-bsp records the archive and its flags in `app.json` (`lib`,
`link_flags`), and the BSP links them after the application's objects. The
archive must be built for the target it is linked for: with the target's
`cflags`, and with the compiler and `gcc-ar` that `lbsp capabilities --json`
names for it (`cc`, `ar`), since LTO objects link only with the GCC that
wrote them. This is the shape crypto-benchmark's board repositories already
use — each links `../crypto-benchmark/build/<cpu>/libcrypto-benchmark.a` —
except that the flags now flow from the BSP rather than from
crypto-benchmark's own `target/<cpu>.cmake`.

One trap comes with LTO archives on Arm. When the archive defines a weak
default for a hook and calls it, and `[app.sources]` overrides that hook,
the pinned Arm GCC 14.2.1 can keep the weak body at the call site:
link-time optimisation inlines it, although the linker did pick the
override (the resolution file says `PREEMPTED_REG`) and keeps it in the
ELF, unused. Nothing warns. crypto-benchmark met it with lean-benchmark's
`LBMK_clear_caches`, which never ran on Arm. A slim archive, linking the
object directly and `-flto-partition=none` all behave the same, while
riscv-none-elf GCC 15.2 and the host's GCC 15.2 keep the call. The other
direction is safe: a weak default in the BSP, which is built without LTO,
overridden from the archive, and the BSP's `malloc` wraps. The fix is on
the archive's side:

- mark each weak default the application may override
  `__attribute__((noipa))`, which keeps every caller from using its body
  (`noinline` was enough in the reproduction, but leaves other
  interprocedural optimisations free to drop a call to an empty default);
- or link without LTO (`-fno-lto` in `link_flags`), which needs fat LTO
  objects and changes the code being measured.

From contract 1.7 the application can also build the overriding sources
with `-flto` (`cflags_by_cpu`, for its Arm CPUs; §1), which leaves the
archive as it is.

A command form, in which lean-bsp would run the application's build itself
with the target's settings in its environment, waits until an application
needs it; `app.build.command` is refused meanwhile.

### CLI surface

```
lean-bsp list-bsps [--tag <t>] [--json]
lean-bsp show-bsp <name>
lean-bsp fetch <name> [--ref <tag|branch|sha>] [--dir <path>]
lean-bsp registry add <url-or-path>
lean-bsp registry list
lean-bsp doctor [--bsp <name>]
lean-bsp check [--app <path>] [--bsp <name-or-path>] [--target <t>]
lean-bsp build [--app <path>] [--bsp <name-or-path>] [--target <t>] [--bdir <dir>] [--define K=V]...
lean-bsp load  [--bdir <dir>] [--app <path>] [--bsp <name-or-path>] [--target <t>]
lean-bsp run   [--bdir <dir>] [--app <path>] [--bsp <name-or-path>] [--target <t>] [--detach] [--timeout <s>] [--until <text>]
lean-bsp build-load-run [--app <path>] [--bsp <name-or-path>] [--target <t>] [--bdir <dir>] [--define K=V]... [--detach] [--timeout <s>] [--until <text>]
lean-bsp load-run [--bdir <dir>] [--app <path>] [--bsp <name-or-path>] [--target <t>] [--detach] [--timeout <s>] [--until <text>]
lean-bsp capabilities [--bsp <name-or-path>] [--json]
```

Every one of these also answers to `lbsp`, a second console script for the
same entry point (see Packaging below), so `lbsp build --app ../lean-app-a
--bsp nucleo-u5a5` is the same command as `lean-bsp build ...`.

`--app` is optional, and defaults to the application enclosing the current
directory: lean-bsp looks for `app.toml` in the working directory and then
in its ancestors, stopping at the enclosing git repository — the same search
`git`, `cargo` and `npm` do for their own root files. That makes the
everyday workflow free of redundant paths:

```
git clone .../lean-app-hello-world && cd lean-app-hello-world
pipenv install .
pipenv run lbsp build        # app from the current directory, BSP from app.toml's default_bsp
pipenv run lbsp load-run     # → prints "hello world" on the developer's own machine
pipenv run lbsp build-load-run --bsp nucleo-u5a5      # same app, real hardware, one option
```

Two rules keep this default from ever guessing wrong. It never falls back to
a directory that has no `app.toml`: when the search finds none, the command
fails saying so, rather than proceeding with something unintended. And it
never displaces an explicit address — `--bdir` alone still names a build
directly, so `lbsp run --bdir <dir>` issued from inside an unrelated
application operates on the directory given, not on the enclosing app.

The `pipenv install .` step above implies the application repo carries a
small `pyproject.toml` of its own whose only dependency is `lean-bsp` — a
convenient way for an application to pin the tool version it is known to
build with. That is optional: a globally installed lean-bsp works the same.

`--target` is optional everywhere. When a BSP declares exactly one
`target` — the common case: a single-CPU MCU that always boots from
internal flash — lean-bsp resolves it automatically and the user never has
to name the only thing there is to choose. When a BSP declares more than
one, omitting `--target` is an error that lists the available targets
rather than guessing: silently picking the wrong core or the wrong boot
source would be worse than failing up front. Either way lean-bsp passes the
*resolved* target explicitly to the BSP's entry point, so the adapter
contract above never has to handle an unspecified target.

`--bdir` is optional too, and defaults to
`<app-dir>/build/<bsp>/<target>`. All three components matter: build
output belongs to the application (matching the legacy convention, where
cm-trace built into `cm-trace/build/<cpu>/`), one application may be built
for several BSPs, and one BSP may offer several targets. Keying the default
on the full `(app, bsp, target)` triple means builds of different apps,
BSPs or targets never clobber each other, so this sequence needs exactly two
builds and no rebuilds:

```
lean-bsp build --app ../lean-app-a --bsp nucleo-u5a5      # → ../lean-app-a/build/nucleo-u5a5/cortex-m33
lean-bsp build --app ../lean-app-b --bsp nucleo-u5a5      # → ../lean-app-b/build/nucleo-u5a5/cortex-m33
lean-bsp load-run --app ../lean-app-a --bsp nucleo-u5a5   # reuses app A's build
lean-bsp load-run --app ../lean-app-b --bsp nucleo-u5a5   # reuses app B's build
```

Builds that differ only in their `--define` values do share a directory,
each replacing the previous one. That suits a loop that builds, loads and
runs one variant at a time — which is what crypto-benchmark's benchmark
driver does for each `CRYPTO_LIB`/`ALGO`/`PSET`/`GOAL` combination — and
`build-result.json` records which defines the current build used. To keep
several variants side by side, give each its own `--bdir`.

The two composite commands differ in exactly this respect, and their names
say which is which. `build-load-run` always builds — it is the
`buildit && flash` equivalent, and a fresh build every time is the point.
`load-run` is the counterpart for alternating between existing builds, as
above: it uses whatever build is already in the directory and builds only if
there is none. Given `--bdir` alone, `load-run` requires an existing
build, since a bare directory carries no application or BSP to build from.

`load`, `run` and `load-run` all accept the same two ways of naming a build,
neither of which requires remembering a path or repeating an option:

- app + BSP (plus `--target` only for a multi-target BSP) — re-derives the
  same directory `build` used. Both halves resolve on their own: the app
  from `--app` or the current directory, the BSP from `--bsp`,
  `LEAN_BSP_DEFAULT_BSP` or `app.toml`. From inside an application whose
  `default_bsp` is the one you want, `lbsp load-run` is the whole command.
- `--bdir <dir>` alone — since `build-result.json` records the BSP, the
  target and the artifact, the directory identifies itself and nothing else
  need be given, not even `--bsp`.

An explicit `--bdir` is also how you step outside the default layout
entirely, for a read-only app checkout or a CI scratch area.

Example session:

```
lean-bsp fetch linux-host
lean-bsp build --app ../lean-app-hello-world --bsp linux-host   # one target: nothing to choose
lean-bsp run   --app ../lean-app-hello-world --bsp linux-host   # same app+bsp → same build dir

lean-bsp fetch stm32u5 --ref v1.2.0
lean-bsp build --app ../lean-app-hello-world --bsp nucleo-u5a5  # single CPU, boots from internal flash
lean-bsp load  --app ../lean-app-hello-world --bsp nucleo-u5a5

# pico2's RP2350 offers both an Arm and a RISC-V target, so the choice must be explicit
lean-bsp build --app ../lean-app-hello-world --bsp pico2 --target rv32imcb
```

### Registry and fetch

A built-in registry ships as package data, `leanbsp/data/registry.toml`:

```toml
[[bsp]]
name = "linux-host"
git = "https://github.com/sebastien-riou/lean-bsp-linux-host.git"
description = "Run/debug apps as a native Linux process; day-1 cross-platform target"
tags = ["host", "linux", "native"]
# no default_ref: fetch tracks the default branch

[[bsp]]
name = "nucleo-u5a5"
git = "https://github.com/sebastien-riou/lean-bsp-nucleo-u5a5.git"
default_ref = "v1.2.0"               # what fetch checks out when --ref is not given
description = "ST NUCLEO-U5A5ZJ-Q board"
tags = ["arm", "cortex-m33", "stm32u5"]
```

A BSP is named after its board, not its MCU — it is a *board* support
package, and two boards built around the same MCU still differ in pins,
clocks, LEDs, buttons and debug probe. The repo is `lean-bsp-<board>`
(`lean-bsp-nucleo-u5a5`, `lean-bsp-pico2`), the registry and `--bsp` name is
the board alone, and the MCU goes in `tags`, so
`lean-bsp list-bsps --tag stm32u5` still finds every board built around it.

`lean-bsp registry add <url|path>` appends an extra registry file, resolved
from `~/.config/lean-bsp/registry.d/*.toml` or the `LEAN_BSP_REGISTRY`
environment variable; built-in and extra registries are merged by name, with
an extra entry winning on collision (so an org can override or pin a public
entry). `lean-bsp fetch <name>` runs a plain
`git clone [--branch <ref>] <url> ../lean-bsp-<name>` — a sibling directory,
matching the convention README.md already states and that the existing
`lean-bsp-linux-host` / `lean-app-hello-world` placeholders already assume —
via `subprocess` calling the system `git` binary, with no GitPython
dependency. The ref is `--ref` if given, else the entry's `default_ref`,
else the repo's default branch. After cloning, `fetch` runs the BSP's
`[bsp.setup] steps` from the clone's root. Fetching a BSP that is already
cloned skips the clone but still runs those steps — which is why they must
be idempotent — and warns if the clone has local changes or is not at the
requested ref, so re-running `fetch` repairs a half-set-up BSP without
touching work in progress. The closest prior art is crypto-benchmark's own
`../crypto-benchmark/initial-setup`, driven by
`../crypto-benchmark/setup_manifest.py`: it already clones each BSP and
third-party library as a sibling repo (`git clone --depth=1 --branch
<pinned tag>`), builds https or ssh URLs from a per-host template, flags
entries that need `gitlab.pqsh.net` access as `internal`, and runs each
BSP's idempotent setup steps (`./setup-pico-sdk`, `./setup-picotool`,
`pipenv install`) even when the clone already exists. lean-bsp's fetch is
also deliberately simpler than lean-ftl's packaged-tarball fetch
(`get-lean-ftl` / `get-local-lean-ftl`); a `--release <version>`
variant reusing that idea remains a reasonable future addition for BSPs that
publish packaged releases, but sibling-repo-as-live-git-clone is the default.

**Open deployment question, not solvable by the tool itself:** the registry
entries above point at `github.com/sebastien-riou/...`, matching the
existing sibling repos' remotes, but this org's sandboxed CI environments
are documented as reaching PyPI/npm/crates.io/the Go module proxy/RubyGems
plus the internal `gitlab.pqsh.net`/`sw.pqsh.net` — not `github.com`. If
`fetch` needs to work unattended in such an environment, GitHub-hosted BSPs
need a `gitlab.pqsh.net` mirror, or the sandbox's network allowlist needs to
be extended. This is a decision for whoever operates that environment, not
something lean-bsp's design can paper over.

### Packaging

lean-bsp's own Python package follows the same convention already used by
`lean-com` and `lean-init`: `hatchling` + `hatch-vcs` as the build backend
(version derived from git tags), console-script entry points, and the same
ruff/black/mypy configuration block. Two entry points are declared, so the
tool answers to a short name as well as the canonical one:

```toml
[project.scripts]
lean-bsp = "leanbsp.cli:main"
lbsp     = "leanbsp.cli:main"
```

Both are real console scripts generated at install time, not shell aliases:
they work identically in scripts, Makefiles, CI and non-interactive shells,
on every platform, with no per-user shell configuration. `lean-bsp` stays
the canonical name used throughout this document and in the registry, and
`lbsp` is the equivalent short form for typing by hand — every command below
accepts either spelling. The only caveat is the usual one for short binary
names: if another installed package also ships an `lbsp` script, whichever
comes first on `PATH` wins.

`requires-python >= 3.11` is chosen specifically so the standard
library's `tomllib` can parse every manifest and registry file with zero
third-party TOML dependency; git fetch and BSP-adapter invocation both go
through the standard library's `subprocess`; the CLI itself is built on
`argparse` rather than click or typer. The target is an empty runtime
`dependencies = []`, with `[project.optional-dependencies] dev =
["pytest", "ruff", "black", "mypy"]` mirroring the sibling repos' dev
tooling.

### Module layout

```
lean-bsp/
  pyproject.toml            # hatchling + hatch-vcs, requires-python >= 3.11, [project.scripts]
  hatch.toml
  leanbsp/
    __init__.py
    __main__.py             # python -m leanbsp, same as lean-bsp / lbsp
    cli.py                  # argparse dispatch for the command surface above
    flow.py                 # which app/BSP/target/bdir a command means; build/load/run, app.json, build-result.json
    manifest.py             # tomllib-based loaders/validators for bsp.toml / app.toml
    registry.py             # load + merge built-in and extra registries, name lookup
    fetch.py                # subprocess git clone/checkout, then the BSP's [bsp.setup] steps
    adapter.py              # subprocess contract: invoke <bsp>/entry_point <verb> ..., parse trailing JSON line
    compat.py               # primitive / contract-version / bsp_api.h compatibility checks
    workspace.py            # app.toml discovery, sibling-directory resolution (../lean-bsp-<name>)
    errors.py
    toolchain.py            # the compiler and gcc-ar a target builds with (CROSS_COMPILE, PATH)
    backends/               # optional helpers for BSP entry points
      board.py              # the four verbs, build-directory state, load/run through lean-hwbridge
      gcc.py                # a plain gcc build: sources + application, one linker script, HEX and BIN
      cmake_generic.py      # later phase: the legacy repos' shared CMake scaffold
    data/
      registry.toml         # built-in known-BSP list
      contract/<version>/bsp_api.h  # canonical header, one directory per contract version (1.0 to 1.8)
  checks/                   # board checks, applications a BSP runs on its board (not in the package)
    helper-check/           # helper cores (contract 1.6): build-lib, then lbsp build-load-run
  test/
    conftest.py             # a throwaway workspace: an app repo next to a cloned fake BSP
    test_manifest.py
    test_registry.py
    test_compat.py
    test_adapter.py
    test_cli.py             # every command end to end against the fake BSP
    test_fetch.py           # fetch from a local git repository, no network
    test_linux_host.py      # hello-world on the real ../lean-bsp-linux-host, when cloned and gcc exists
    test_checks.py          # the board checks' manifests still load, and helper-check needs helpers
    fixtures/fake-bsp/{bsp.toml,bsp_cli.py}
```
