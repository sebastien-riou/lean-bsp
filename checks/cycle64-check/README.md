# cycle64-check

The check a BSP that offers the 64-bit cycle count (lean-bsp contract 1.8, primitive `cpu_cycle_counter64`)
goes through on its board. With interrupts masked throughout, it checks that `bsp_cycle_count64`:

- reads `bsp_cycle_count`'s counter: the low 32 bits of each reading fall between the two `bsp_cycle_count()`
  readings around it, 1000 times;
- only moves forward, over 1000 readings;
- times a span longer than 2^32 cycles: `bsp_delay_ms` for the time of 1.25 × 2^32 cycles at `bsp_cpu_freq_hz()`
  must read as that many cycles within 1 %, and its low 32 bits must agree with `bsp_cycle_count`'s
  difference, which wrapped.

````
cd checks/cycle64-check
lbsp build-load-run --bsp mpfs-disco-kit --target e51 --until 'cycle64-check done' --timeout 60
````

The span is about 9 s at 600 MHz; on a slower clock it grows in proportion. It relies on `bsp_delay_ms` keeping
time with interrupts masked, as it does on `mpfs-disco-kit` (a busy wait on `mtime`). Each check prints `ok` or
`FAIL`, figures print as `info`, and the last line is `cycle64-check done` when every check passed,
`cycle64-check FAILED` otherwise. Defines, with `--define`:

| Define | What it changes |
|---|---|
| `CC_SPAN_MS=<ms>` | the span's length, instead of the time of 1.25 × 2^32 cycles |
