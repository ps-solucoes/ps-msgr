# 1.1.2 against 1.2.0 on one BeagleBone Green

`psmsgr-bench` from the released 1.1.2 packages and from those of `9dde5b4`
(the 1.2.0 release PR, #69), alternating on the same board, three rounds each
(`ab.sh`). The board and kernel are those of
[`2026-12-22-bbg-9dde5b4`](../2026-12-22-bbg-9dde5b4/README.md).

- `fifo-<version>-<round>.csv`: `chrt -f 50`, 30000 iterations, 4 s per run
- `batch-<version>-<round>.csv`: `--batch 100 --iterations 1000 --seconds 1`

Each figure is the middle one of the three medians. A row is **separate**
when no run of one version overlaps the other's. With three runs each, about
one unchanged row in ten is separate by chance, so a single row says little;
the first five below are the ones that repeat across sizes or modes.

| Row | batch 100 | `chrt -f 50` |
|---|---|---|
| `publish` 16 B | 4.549 → 4.630 µs, +1.8%, separate | 5.875 → 5.916 µs, +0.7% |
| `publish` 256 B | 4.745 → 4.879 µs, +2.8%, separate | 6.083 → 6.125 µs, +0.7% |
| `publish NO_NOTIFY`, 16 B to 4 KiB | +1.4 to +2.9%, separate | 0 to +1.4% |
| `wait wake-up` | 149.0 → 151.6 µs, +1.8%, separate | 131.5 → 134.0 µs, +1.9%, separate |
| `peek` | -5 to -9%, separate | -2%, separate except at 16 B |
| `publish` 4 KiB | -2.5% | +1.2% |
| `publish` 64 KiB | +0.4%, separate | +0.1% |
| `read` 256 B | 0.589 → 0.621 µs, +5.4%, separate | 0.0% |
| `read` 4 KiB | 3.32 → 3.57 µs, +7.6% | 6.00 → 5.79 µs, -3.5%, separate |
| `read` 64 KiB | -0.1% | -1.7%, separate |

So 1.2.0 adds about 0.1 µs to a small `publish` with notify and about 2.5 µs
to a wake-up, and `peek` is faster. `read` of 4 KiB in the batch runs varies
too much to compare: 3.30 to 3.94 µs with 1.1.2, 3.31 to 4.06 µs with 1.2.0.
`psmsgr-bench` without `chrt` and without batches was not repeated here.
