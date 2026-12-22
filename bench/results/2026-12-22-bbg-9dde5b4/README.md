# On-target run of 1.2.0 on a BeagleBone Green

The packages of `9dde5b4` (the 1.2.0 release PR, #69; `armhf-release` preset)
on a BeagleBone **Green**: the same AM335x as the Black at 1000 MHz, 481 MB of RAM,
Debian trixie, kernel `6.18.39-bone44-preditor.5`. The board was idle, and
its governor was already `performance`. Channels in `/dev/shm`.

| File | Run |
|---|---|
| `bench.csv` | `psmsgr-bench --csv` |
| `bench-batch100.csv` | `--batch 100 --iterations 1000 --seconds 1` |
| `bench-fifo.csv` | `chrt -f 50`, RT throttling at its default (950000) |
| `torture-1s.log`, `torture-60s.log` | `test_torture`, seconds per variant |
| `board.txt` | the board before the run; its host name, which holds a serial number, is replaced with `bbg` |

The torture test passed 7 of 7 tests in both runs, with no bad read, and
with the sequence check turned off it still detected torn reads.

## Against 1.0.0 (`2026-09-25-bbb-adea019`)

The library, the board (Green, not Black) and the kernel (`preditor.5`, not
`preditor.2`) all differ. The library's part since 1.1.2, measured on this
board, is in [`2026-12-22-bbg-1.1.2-1.2.0`](../2026-12-22-bbg-1.1.2-1.2.0/README.md):
about 0.1 µs per small `publish` with notify and about 2.5 µs per wake-up.
Medians:

| Row | `bench.csv` | batch 100 | `chrt -f 50` |
|---|---|---|---|
| `publish` 16 B | 5.71 → 5.92 µs | 4.54 → 4.63 µs | 5.71 → 5.83 µs |
| `publish` 256 B | 5.92 → 6.17 µs | 4.77 → 4.88 µs | 5.92 → 6.13 µs |
| `publish` 4 KiB | 10.50 → 10.83 µs | 9.09 → 9.19 µs | 10.29 → 10.54 µs |
| `read` 4 KiB | 6.04 → 5.83 µs | 3.47 → 3.84 µs | 5.96 → 5.83 µs |
| `read (writer active)` 4 KiB | 6.67 → 6.38 µs | 5.75 → 6.13 µs | 6.46 → 6.50 µs |
| `wait wake-up` | 148 → 159 µs | 148 → 151 µs | 130 → 134 µs |
| `poll wake-up (100 us)` | 104 → 78 µs | 106 → 101 µs | 81 → 83 µs |

- `publish` with notify is 1 to 4% slower up to 4 KiB and within 1% at 64 KiB.
  `publish NO_NOTIFY` is within 2% at every size.
- The p99 of `wait wake-up` went from 159 to 243 µs in `bench.csv`; in the
  other two runs it moved by 3% or less.
- `read` of 16 B in the batch run went from 0.46 to 0.43 µs. Every other row
  is within 5%.
