# Stream C — Throughput at scale: method plan, rev 1

Date: 2026-12-22. Branch: v2-concurrency. Nothing built yet (stream A owns the repo while it runs).
Rev 1 folds in lead-risk S/D plan check (no CRITICAL, W1-W8 as conditions, notes).
Marked [W#]/[N] where a change came from that review.

## Question

Primary: with the book thread doing real work, does `run_spsc_pipeline<4096, M>` beat
`run_single_threaded<M>` on wall time over the same in-memory ITCH buffer? Two threads vs
one; closed-loop replay. Honest null is acceptable.

Pre-registered cells [W2]:
- PRIMARY: StdBookManager, all symbols, WSL.
- CO-PRIMARY: StdBookManager top-256 WSL, and BookManager (Pool) top-256 WSL.
- Everything else (other N, MSVC, mutex, pinning) is DESCRIPTIVE. No crossover N is picked
  after seeing results. Every claim names manager, N, platform and "two threads".

## Sample facts (read-only Python scan, scratchpad/scan_itch.py)

274,452,074 bytes; 8,015,810 frames; 03:04:32-09:30:15 ET. Book msgs (A/F/E/C/X/D/U)
6,680,804 over 8,890 locates. fixed5 allowlist = 46,842 book msgs (0.70%). Top-5 679,853;
top-25 2,104,301; top-100 3,841,204; top-256 4,625,514; all 6,680,804. R = 8,906, S = 3.
These are the cross-check counts for W6.

## Code changes

1. `src/parser/` (Henry-approved scope extension): `MessageParser` ticker filter (explicit
   set, or all symbols); default ctor and `parse_buffer()` unchanged. All-symbols mode skips
   the locate lookup. Tests in `tests/test_parser.cpp`: set admits exactly its locates;
   all admits every known-type frame; empty set admits only 'R'; default unchanged;
   tickers matched after the same `trim_itch_text` the parser uses.
2. `bench/bench_pipeline.cpp`: CLI args (`--tickers fixed5|top:N|all`, `--manager std|pool`,
   `--runs`, `--invocation-seed`, `--csv <path>`, `--variants`, `--pilot`); no args = exact
   Stage 6 behaviour. `--manager pool` with N > 256 or all is rejected up front [W7].
   N = 0 and N > locates rejected.
3. `bench/scale_analysis.py` (stdlib only): reads the per-run CSVs, computes the W4
   statistics, `--selftest` on synthetic data with a known answer [W8].
4. `bench/run_scale.sh` (+ a .ps1 for MSVC): exact args, tunables, environment capture [W8].
5. `bench/results/`: committed raw per-run CSVs [W8].
No change to src/pipeline, src/orderbook, CMakeLists.txt (Henry decided 2026-12-22:
pooled cells end-to-end only).

## Ticker selection

Untimed pre-pass with the all-symbols parser (so tickers come from the same trim path [W6]):
book msgs per locate, top-N by count, ties by locate ascending. Print N, selected book-msg
total, first 10 tickers. Selecting by activity in the same sample is deliberate and stated.
Cells: fixed5, top-5, top-25, top-100, top-256, all. Nested cells are correlated: not
independent evidence of a trend [N].

## Managers

- StdBookManager: every cell. `fixed5 --manager std` is the like-for-like with Stage 6
  (Stage 6 ran the pre-Stage-7 std::list book) [N].
- BookManager (Pool): cells up to top-256. Reported as END-TO-END REPLAY INCLUDING BOOK
  CONSTRUCTION (Henry decided 2026-12-22: no pipeline.h move, no pooled steady-state claim).
- First touch, corrected [W3]: only FlatOrderMap is zero-filled (flat_order_map.h:175); the
  PMR arena is uninitialised (pmr_map_state.h:73). Each book's index is 2 x pool capacity
  AT BOOK CREATION (order_book.cpp:24), so books created after pool growth get >= 6.3 MB
  tables. Direction: inflates SPSC's advantage only while B < P; once B > P it is added to
  both S and T and pulls the speedup toward 1.
- Pool growth itself is cheap (`new PoolOrder[]` uninitialised); the in-window cost that
  matters is FlatOrderMap rebuild [N]. Stale comment at order_book.cpp:21-23 (says the
  table never grows; tombstones count toward 70%) is noted, not fixed here (not C's file).

## Variants per cell

- `parse_only` P(N), `book_only` B(N) (pre-parsed vector, freed before S/T runs [W7]),
  `single` S(N), `spsc` T(N), `mutex` (Pool, N <= 256, descriptive only).
- EVERY variant, including oracle/parse_only/book_only/single, runs on a freshly spawned and
  joined `std::thread`; the timer stays inside run_* so spawn cost is excluded, as it
  already is for spsc [W1(i)].
- Pooled diagnostics (untimed) [W3]: F(N) = cost of creating N pooled books on a fresh
  manager via one synthetic Add+Delete per locate on a worker thread; and, in an untimed
  book_only pass, `pool()->capacity()` logged when each locate's book first appears.
  F(N)/S(N) printed next to every pooled ratio.

## Environment and per-run telemetry

- WSL: every invocation under
  `GLIBC_TUNABLES=glibc.malloc.arena_max=1:glibc.malloc.mmap_threshold=33554432:glibc.malloc.trim_threshold=<several GiB>`,
  printed in the output [W1(ii)].
- Per run [W1(iii)]: minor faults, voluntary + involuntary context switches, process CPU
  time (user+sys) via getrusage on WSL; PageFaultCount (K32GetProcessMemoryInfo) and
  GetProcessTimes on MSVC. CPU time is reported next to wall time: spsc burns two cores [N].
- Acceptance [W1]: after warm-up, single vs spsc page-fault deltas agree within noise per
  cell; otherwise the cell is flagged CONFOUNDED.
- Per run also: retained count, books created, truncated flag, max_occupancy, empty_polls,
  full_spins (bottleneck side per cell [W3]), pool/FlatOrderMap growth counters, ru_maxrss.
- Record: CPU (Ryzen 7 8840U 8C/16T), RAM (15 GB host / 7 GB WSL), kernel, glibc version,
  THP setting, Windows power mode, compiler + flags, queue capacity 4096 (only setting
  tested [N]), sizeof(ItchMessage) = 64. OneDrive sync paused during runs (repo and MSVC
  build/ live there) [N]. Streams A and B not running.

## Silent-failure guards, per cell [W6]

- Assert retained count == pre-pass expected count (book msgs + 8,906 R + 3 S).
- Cross-check against the Python scan: fixed5 46,842; top-5 679,853; top-25 2,104,301;
  top-100 3,841,204; top-256 4,625,514; all 6,680,804 book msgs.
- Assert books created == N (8,890 for all); `truncated` identical across runs.
- Oracle = untimed `run_single_threaded<StdBookManager>` with the same filter;
  `compare_books` against every timed run; any mismatch aborts.

## Memory [W7]

Pilot invocation logs ru_maxrss per cell; abort a cell above ~5 GB. Keep only the oracle and
one live result at a time; free the pre-parsed vector before S/T.

## Prediction (written before the main matrix) [W5][N]

A separate P/B-only pilot invocation (excluded from the evidence) gives P(N), B(N). Written
down per N before any T(N) is measured: approximate ceiling S/max(P,B), labelled
APPROXIMATE, not an upper bound (single shares one core's caches across parse+book; spsc
gets two L2s, so T can legitimately beat it). Also report S - (P+B). If S/T exceeds
S/max(P,B) beyond its CI, treat as a measurement bug and investigate before reporting.

## Run protocol and decision rule [W4]

- Per cell: one discarded warm-up, then n = 10 PAIRS (single, spsc) with order within each
  pair randomised by a seeded RNG (seed logged). Cell order randomised per invocation.
- 3 invocations per platform; at least one after `wsl --shutdown` (WSL) / a fresh boot or
  at least a fresh process tree (MSVC).
- Statistic: d_i = ln(S_i / T_i). Report geometric-mean speedup exp(mean d) with a t(9) 95%
  CI, exact sign-flip p-value (all 1,024 flips), median d, lag-1 autocorrelation of d.
- Claim "spsc faster" for a cell/platform iff: CI lower bound > 1.0 in ALL 3 invocations
  AND pooled (30-pair) geometric mean >= 1.05 AND median d has the same sign in all 3.
  Mirror rule for "single faster". Otherwise "no measurable difference", reported with the
  CI and the minimum detectable effect.
- Quote the pooled estimate with all three per-invocation CIs, never the best invocation.
- No outlier removal (pre-registered).
- Requiring 3 invocations protects against noise, not bias: W1 and W3 controls are the
  bias protection.
- Pinning sensitivity [N]: on MSVC native via `start /affinity` to two physical cores (no
  SMT siblings), primary + co-primary cells only. On WSL any taskset run is labelled
  "vCPU pinning" (physical placement not verifiable).

## Correctness gates [W7]

- core_tests green under wsl-gcc-release, wsl-gcc-tsan, wsl-gcc-asan, MSVC Release
  (with new parser tests).
- TSan bench runs (correctness only): spsc at Std all AND Pool top-256 (FlatOrderMap
  rebuild and pool chunk growth have never run on real data).
- ASan bench runs: Pool top-256 and Std all (compare_books checks top of book only).
- `scale_analysis.py --selftest` passes.

## Claims forbidden

- "Nx faster" without manager, N, platform, "two threads".
- Any latency claim or capacity claim at live arrival rates (closed-loop replay).
- A pooled steady-state claim (Henry chose end-to-end only, 2026-12-22).
- Crossover N extrapolated beyond "top-N busiest symbols of 2019-12-30, 03:04-09:30 ET".
- Cross-platform comparison; comparison with Stage 5; "scales with cores".

## Doc fix noted

performance_log.md:592-593 says the timed region includes manager construction; the code
builds the manager before the timer (only book creation is inside). Fix in C's new section
by stating it correctly; the old Stage 8a text is not C's to rewrite (flag to Henry).

## Results registry

Row added when the first result is measured (status OPEN until lead-risk reviews the
results), next free MDE ID at that time.

## Prediction from the WSL pilot (written 2026-12-22, before any main-matrix run)

Pilot: `bash bench/run_scale.sh --invocation pilot --seed 100 --pilot` (wsl_pilot.csv,
wsl_pilot.log). Excluded from the evidence. Medians over 10 blocks, seconds:

| cell | P parse_only | B book_only | approx ceiling (P+B)/max(P,B) |
|---|---|---|---|
| std fixed5 | 0.0529 | 0.0041 | 1.08 |
| std top:5 | 0.0704 | 0.0341 | 1.48 |
| std top:25 | 0.0873 | 0.1074 | 1.81 |
| std top:100 | 0.1031 | 0.2483 | 1.42 |
| std top:256 | 0.1184 | 0.3629 | 1.33 |
| std all | 0.1114 | 1.4387 | 1.08 |
| pool fixed5 | 0.0543 | 0.0051 | 1.09 |
| pool top:5 | 0.0621 | 0.0486 | 1.78 |
| pool top:25 | 0.0904 | 0.1745 | 1.52 |
| pool top:100 | 0.1029 | 0.3876 | 1.27 |
| pool top:256 | 0.1203 | 0.6287 | 1.19 (F(256) = 0.0387) |

Pooled creation profile: every book in every pool cell is created at pool capacity
65,536; created_after_first_growth = 0, so no book gets an enlarged index table (the W3
enlarged-table concern does not occur on this sample).

Predictions (the handoff cost per message h is unmeasured; it adds h*M to the book side):
- PRIMARY std all: B is ~13x P, ceiling ~1.08 before handoff cost; with 6.69M messages
  crossing the queue, predicted verdict "no measurable difference", with "single faster"
  possible. "spsc faster" (>= 1.05 pooled) would be a surprise.
- CO-PRIMARY std top:256: ceiling ~1.33 before handoff; predicted speedup roughly
  0.95-1.20; verdict uncertain.
- CO-PRIMARY pool top:256 (end-to-end): ceiling ~1.19 before handoff; predicted roughly
  0.95-1.10, most likely "no measurable difference".
- Descriptive: the largest gains, if any, where P ~= B (std top:25, pool top:5/top:25).
Unplanned observation (descriptive only, not pre-registered): pool book_only is slower than
std book_only at every N >= 5 (top:256 0.629 vs 0.363 s).
