# helper-check

The check a BSP that offers helper cores (lean-bsp contract 1.6, primitive `helper_cores`) goes through on its
board, as [lean-app-hello-world](https://github.com/sebastien-riou/lean-app-hello-world)'s report is for every
BSP. The application core starts each helper in turn and checks the contract's rules: a helper runs
`app_helper_main` and parks again, is busy from the start call, shares RAM and the caller's stack frames, wakes
and is woken by events, counts its own cycles, keeps running from flash while the application core clears
caches and, where the BSP allows it, programs NVM. Then it checks that a parked helper costs the application
core nothing, and, on request, that a helper's fault reaches `app_on_fault`.

`app_helper_main` comes from an archive of LTO objects, the way crypto-benchmark links its library, so the
check also shows that the BSP's weak default does not win over it. `build-lib` builds that archive first, with
the compiler, flags and `gcc-ar` that `lbsp capabilities --json` names for the target (set `CROSS_COMPILE`
when the compiler on PATH is not the one you mean):

````
cd checks/helper-check
./build-lib pico2 cortex-m33
lbsp build-load-run --bsp pico2 --target cortex-m33 --until 'helper-check done' --timeout 60
````

Each check prints `ok` or `FAIL`, figures print as `info`, and the last line is `helper-check done` when
every check passed, `helper-check FAILED` otherwise. Defines, with `--define`:

| Define | What it changes |
|---|---|
| `HC_MASKED=1` | the application core runs every check with its interrupts masked (after 1 s with them on, for boards whose USB serial port needs them while the firmware starts) |
| `HC_FAULT=1` | after the checks, helper 1 executes an undefined instruction; the report must name that instruction, come from the application core and say `APP_FAULT_HELPER`. Run with `--until 'helper-check fault reported'` |
| `HC_FAULT=2` | the same with a stack overflow, on cores with a stack limit only (Cortex-M33): elsewhere the overflow overwrites whatever lies below the stack |

With `HC_FAULT`, the application core masks its interrupts and calls nothing for 1 s, then calls
`bsp_helper_busy` until the report comes; the report says which of the two it came in. Where the BSP can
interrupt the application core (the Pico 2's Cortex-M33, through its NMI) it comes at once.

The timing part runs the same code before any helper was started, with a helper parked, with one running
code from flash and with one waiting for events, then parked again. Parked must match before, within the run
to run spread; the two others are controls, only reported, showing that the measurement does see a helper
that competes for flash.

On a board with an NVM region, helper 1's run erases and writes region 0's last page while the helper
reads flash. Either both fail, on a BSP whose flash stops serving code while it is programmed (the Pico 2), or
both succeed and the page is erased again.
