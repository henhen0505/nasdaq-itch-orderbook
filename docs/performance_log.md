# Performance Log — Order-Book Engine Benchmarking Study

## Abstract

This log reports three benchmarking experiments run against a C++ NASDAQ
ITCH 5.0 order-book engine backed by MySQL: (A) insert-throughput
comparison across three persistence strategies, (B) analytical query
latency before and after adding composite indexes, and (C) parser and
order-book processing throughput. All numbers are measured, not modeled or
estimated, on a single Windows 11 development machine against a real
274,452,074-byte NASDAQ ITCH sample and the project's live schema. The
headline results are that transaction batching yields an ~36x insert
throughput improvement over unbatched autocommit, that only one of six
analytical queries shows an index-attributable access-path change at the
current data volume, and that per-message order-book maintenance cost is
not distinguishable from measurement noise at this scale. Each finding is
reported with its supporting evidence and, where the result runs counter
to intuition, an explicit account of what was ruled out before accepting
it. Source: `bench/bench_inserts.cpp` (A), `bench/bench_queries.cpp` (B),
`bench/bench_throughput.cpp` (C).

## 1. Motivation and Research Questions

The engine's write path (`IngestWriter`) was designed around batched,
transacted inserts on the a priori assumption that batching would
dominate other candidate strategies. The analytics layer's indexing
migration (`sql/002_indexes.sql`) was designed around the assumption that
composite `(stock_locate, timestamp_ns)` indexes would measurably help the
six analytical queries it was built for. The order-book layer
(`BookManager`) was assumed to add negligible incremental cost over
parsing alone. This benchmarking pass exists to test those three design
assumptions against measurement rather than take them as given.

- **RQ1 (Part A):** How do unbatched autocommit, transaction-batched, and
  multi-row `INSERT` strategies compare in sustained insert throughput
  against the live schema, and does the ranking match the intuition that
  motivated `IngestWriter`'s design?
- **RQ2 (Part B):** Does adding `sql/002_indexes.sql`'s three composite
  indexes produce a measurable, access-path-level improvement in the six
  analytical queries at the data volume currently loaded (order 10^3-10^4
  rows per table)?
- **RQ3 (Part C):** What is the marginal CPU cost of incremental
  order-book maintenance (`BookManager::process()`) over parsing alone,
  and is that cost resolvable at the current data volume (55,748
  messages)?

## 2. Methodology

- **Dataset:** the real ~100 MB-compressed / 274,452,074-byte-decompressed
  NASDAQ ITCH 5.0 sample (`data/itch_sample_12302019_100mb.bin`), a
  truncated HTTP range-request download (parsing throws
  `BufferUnderrunError` at the exact truncation point — expected, not a
  crash). 55,748 messages are retained for the 5-ticker allowlist (AAPL,
  MSFT, GOOGL, AMZN, NVDA). Part A's synthetic insert rows are generated
  in-process by `bench_inserts.cpp` under a dedicated `stock_locate`
  (65000, confirmed outside the range of any real symbol's locate in this
  dataset); they are not derived from the ITCH file.
- **Repetition and reported statistics:** Parts A and C each report 3
  repetitions per measurement, with mean and sample standard deviation
  (n-1 denominator, matching this project's own `STDDEV_SAMP` convention
  in `sql/003_analytics.sql`). Part B is single-run-before/single-run-after
  within one program execution — indexing is a one-time schema change, not
  a repeatable treatment in the same sense as A and C — so its numbers
  carry more run-to-run variance risk than Parts A/C; this is treated as a
  limitation (Section 6), not smoothed over.
- **Environment:** a single machine, single-session measurement on
  ordinary Windows 11 hardware, with no CPU core isolation, no Turbo
  Boost/frequency-scaling control, and no quiescing of background
  processes. Numbers are real and reproducible to within the reported
  standard deviations on this machine, in this state, but are not
  precise enough to support sub-percent performance-engineering claims.
- **Data-integrity controls:** because Parts A and B write against the
  live `market_data_engine` database rather than a synthetic or
  disposable one, every run verifies real-data row counts
  (`symbols`=8,906, `messages`=55,748, `trades`=1,856,
  `book_snapshots`=934) before and after, and Part A additionally
  self-heals stray state from any prior interrupted run before capturing
  a baseline. Two integrity incidents were caught by these controls during
  development rather than by static inspection; see Appendix A for the
  detail, since the mechanism (not just the postmortem) is relevant to
  anyone extending these benchmarks against live data.

## 3. Results

### 3.1 Part A — Insert throughput by persistence strategy

100,000 rows/method, 3 runs/method, against the real `messages` table
under `stock_locate`=65000.

| Method | Rows | Mean rows/sec | Std dev | Runs |
|---|---|---|---|---|
| 1. Unbatched (autocommit) | 100,000 | 132.37 | 8.64 | 3 |
| 2. Batched (transaction, 5,000 rows/tx) | 100,000 | 4,771.27 | 54.01 | 3 |
| 3. Multi-row `INSERT` (5,000 rows/batch) | 100,000 | 131.08 | 1.14 | 3 |

Real-data row counts matched exactly before and after every run.

### 3.2 Part B — Analytical query latency before/after indexing

All 6 queries run with `EXPLAIN` before and after applying
`sql/002_indexes.sql` to the live database.

| Query | Before (ms) | After (ms) | Speedup | EXPLAIN plan changed? |
|---|---|---|---|---|
| Q1 VWAP by minute | 24.756 | 5.879 | 4.21x | No — both `type=ALL` (full scan) |
| Q2 Rolling midpoint volatility | 23.257 | 12.087 | 1.92x | No — both `type=ALL` |
| Q3 Spread/depth by 1s bucket | 16.216 | 12.315 | 1.32x | No — both `type=ALL` |
| Q4 Order-to-trade ratio | 251.391 | 223.589 | 1.12x | **Yes** — `messages` full scan (54,634 est. rows) → indexed `ref` lookup via `idx_messages_locate_time` (6 est. rows) |
| Q5 Imbalance regime vs. forward move | 14.446 | 9.605 | 1.50x | No — both `type=ALL` |
| Q6 Intraday volume profile | 5.934 | 8.101 | 0.73x (slower) | No — both `type=ALL`, identical plan |

### 3.3 Part C — Parser and order-book throughput

No database involved. Run directly against the real
274,452,074-byte ITCH sample; 55,748 messages retained per run in both
conditions, matching the real load count exactly.

| Measurement | Mean | Std dev | Runs | MB/sec | Messages/sec |
|---|---|---|---|---|---|
| Parser only (no book, no DB) | 0.500551 s | 0.007309 s | 3 | 548.30 | 111,373 |
| Parser + order-book (`BookManager::process()`, no DB) | 0.493574 s | 0.004498 s | 3 | 556.05 | 112,948 |

Per-run elapsed times — parser only: 0.495353 s, 0.497392 s, 0.508909 s;
parser + order-book: 0.494110 s, 0.497780 s, 0.488831 s.

## 4. Discussion

**RQ1 — batching dominates, and the mechanism matters more than the
magnitude.** The ~36x gap between unbatched and batched (132 vs. 4,771
rows/sec) is consistent with one `start_transaction()`/`commit()` per
5,000 rows eliminating the implicit per-row transaction/fsync overhead
that dominates Method 1. This confirms the assumption behind
`IngestWriter`'s design. The more informative result is what did *not*
help: Method 3 (multi-row `INSERT`, same 5,000-row batch granularity as
Method 2) performed no better than the unbatched baseline, contradicting
the general expectation that fewer round trips should always help. A
standalone check isolated the cause to the client side: a single
`.bind(vector<mysqlx::Value>)` call carrying 5,000 rows' worth of
parameters (35,000 individual values) took 32.68 seconds on its own,
independent of server-side execution cost. This is a specific,
falsifiable claim about `mysql-connector-cpp` 9.7.0's X DevAPI parameter
serialization, not a general claim about multi-row `INSERT` — see Section
5 for how to test that distinction directly.

**RQ2 — indexing helped exactly where it was expected to, and nowhere
else, at this scale.** Only Q4 shows an `EXPLAIN`-visible access-path
change, and its estimated row count per join iteration dropped four
orders of magnitude (54,634 → 6) — but wall-clock improvement for that
same query was only 1.12x, smaller than several queries whose plan didn't
change at all. The likely explanation is that Q4's cost is dominated by
something downstream of the join (`Using temporary; Using filesort` on a
wide conditional-aggregation `GROUP BY`, present in both plans), so a
cheaper join path does not translate proportionally into wall-clock time.
For Q1, Q2, Q3, and Q5, `EXPLAIN` reports an identical access path
(`type=ALL`, no `key` used) before and after, yet wall-clock time still
improved 1.3x-4.2x — consistent with buffer-pool/page-cache warming
between the "before" and "after" runs within the same program execution,
not with the indexes, since these tables (934-1,856 rows for
`book_snapshots`/`trades`) are small enough that MySQL's optimizer
correctly judges a full scan cheaper than an index lookup regardless. Q6's
nominal 0.73x "slowdown" is noise against a byte-for-byte identical plan,
and was predicted in `sql/002_indexes.sql`'s design comments before this
benchmark ran: Q6 filters on timestamp only, with no `stock_locate`
predicate, so none of the three composite indexes added here are expected
to serve it.

**RQ3 — the order book's incremental cost is real but unresolved, not
zero.** The measured delta (parser+book faster than parser-only by 1.39%)
is smaller than the per-condition standard deviation (1-1.5% of the ~0.5 s
mean), so the two conditions are not statistically distinguishable at this
sample size and data volume. The correct reading is "no *measurable*
order-book overhead within a ~1.5% noise floor at 55,748 messages," which
is a claim about the resolution of this experiment, not a claim that
`BookManager::process()` is free — it does real work (O(log n) map
operations per book mutation across ~46,842 book-mutating messages) that
this benchmark is simply not powered to detect.

## 5. Open Questions

1. **Is the multi-row `INSERT` slowness connector-specific or
   protocol-inherent?** The 32.68-second single-call cost was attributed
   to client-side parameter serialization in `mysql-connector-cpp`
   9.7.0's X DevAPI, but this was not compared against the `libmysql`
   plain C API path (`mysql_real_connect`, prepared statements with
   array binding) that this project pre-validated but never used. Does
   the same batch size perform comparably under `libmysql`, or is the
   cost specific to X DevAPI's `bind(vector<Value>)` implementation?
2. **What is the actual scaling curve of `bind()` cost vs. parameter
   count?** Only one batch size (5,000 rows / 35,000 values) was
   measured. Is the client-side cost linear, superlinear, or does it have
   a cliff at some threshold? A sweep across batch sizes (e.g., 100, 500,
   1,000, 2,500, 5,000, 10,000 rows) would distinguish "multi-row INSERT
   is always this bad" from "multi-row INSERT is fine below some batch
   size and pathological above it" — the latter would materially change
   the practical recommendation.
3. **At what table size would the composite indexes actually win?** The
   current tables (934-55,748 rows) are small enough that MySQL's
   optimizer rationally prefers full scans for 5 of 6 queries. What row
   count is the crossover point where `idx_messages_locate_time` and its
   siblings start changing `EXPLAIN` plans for Q1, Q2, Q3, and Q5? This is
   directly testable by reloading a larger ITCH sample (or synthetically
   scaling the existing one) and re-running Part B.
4. **Is Q4's join-path-vs-wall-clock disconnect really the `GROUP BY`
   filesort, or something else?** The hypothesis in Section 4 was not
   isolated — no query was run with the aggregation stripped out to
   confirm the join alone is now cheap and the filesort is what remains
   expensive. `EXPLAIN ANALYZE` (unavailable in the connector path used
   here, but available via the MySQL CLI) would give per-operation timing
   instead of a plan-shape inference.
5. **How much of Part B's "improvement" on the unindexed-plan queries is
   genuinely cache warming, and would randomizing before/after order
   change the result?** The current design always runs "before" first,
   so warming and index effects are confounded by construction. Running
   the two conditions in randomized order across repetitions (with a
   cache-drop or a warm-up pass before each) would separate them.
6. **Does the order-book overhead become resolvable at higher message
   volume, or does it stay within noise proportionally?** RQ3 is
   currently underpowered, not negative. A back-of-envelope power
   calculation — given the current ~0.005 s per-run std dev and a assumed
   true effect size, how many runs or how much more data would be needed
   to resolve it at p<0.05 — has not been done and would clarify whether
   this is worth re-measuring at all.

## 6. Limitations / Threats to Validity

- **Single machine, single session, uncontrolled environment.** No core
  pinning, no frequency-scaling lockout, no isolation from OS/background
  load. Results are internally consistent (reproducible within reported
  std devs on this machine) but not portable performance claims.
- **Small n (3 runs) for Parts A and C.** Sufficient to report a mean and
  sample std dev, not sufficient for tight confidence intervals or to
  rule out a heavy-tailed run-time distribution.
- **Part B is not repeated.** Single before/after pair per query means
  its numbers are the least statistically defensible in this log, despite
  being reported to millisecond precision. Treat the *direction* and
  *EXPLAIN*-plan findings as reliable; treat the specific ms values and
  speedup ratios as indicative only.
- **Data volume is small relative to the engine's design target.** 55,748
  messages / ≤55,748-row tables is orders of magnitude below what a
  production order-book pipeline would ingest per session. Several
  conclusions here (index non-benefit, order-book noise floor) are
  properties of *this data volume*, not general properties of the
  design — Section 5's open questions largely follow from this.
- **No profiling instrumentation.** All timing is wall-clock at the
  operation level (`std::chrono` around `execute()`/`process()` calls),
  not sampled or instrumented profiling. Attributions of cost to specific
  sub-operations (e.g., "the filesort is what's expensive in Q4") are
  inferences from `EXPLAIN` output, not direct measurement.

## 7. Future Work / Possible Improvements

- Re-run Part A's Method 3 against the `libmysql` C API path with
  prepared-statement array binding, to separate "X DevAPI's `bind()` is
  slow for large vectors" from "multi-row `INSERT` from C++ against MySQL
  is inherently slow at this batch size."
- Sweep batch size for Method 3 (100 through 10,000+ rows) to find the
  actual client-side scaling curve rather than reporting a single point.
- Reload a substantially larger ITCH sample (or synthetically replicate
  the existing one) specifically to find the row-count crossover where
  `sql/002_indexes.sql`'s indexes start changing `EXPLAIN` plans for the
  five queries that currently show no access-path change.
- Use `EXPLAIN ANALYZE` via the MySQL CLI (bypassing the connector,
  which doesn't expose it) to get per-operation timing for Q4 and confirm
  or reject the filesort-dominates hypothesis directly.
- Randomize before/after run order in Part B, or add an explicit warm-up
  pass before each condition, to separate cache-warming effects from
  index effects.
- Run a power calculation for Part C given the observed noise floor, to
  determine whether more runs or more data would ever resolve the
  order-book's incremental cost, or whether it is genuinely negligible at
  any volume this engine is likely to see.
- Consider a controlled benchmarking environment (pinned cores, disabled
  frequency scaling, dedicated machine or isolated cloud instance) if any
  of the above experiments are meant to produce externally comparable
  numbers rather than internally consistent ones.

## 8. Conclusion

Of the three design assumptions this pass set out to test, one was
confirmed as expected (batching), one was partially confirmed in a way
that surfaces new questions rather than closing them (indexing helps
exactly one query, for query-shape reasons this log did not fully
isolate), and one remains genuinely open (order-book overhead is
unresolved, not disproven). The most actionable near-term finding is the
multi-row `INSERT` result: it is specific, reproducible, and worth
verifying against the `libmysql` path before treating it as a general
property of the approach rather than of this connector version.

## Appendix A: Data-integrity controls (incident log)

Two incidents surfaced during Part A's development, caught by this
project's own verification discipline rather than by code review alone.
Recorded here because the *mechanism* — real-data row-count checks before
and after every benchmark run — is what caught both, and is relevant to
anyone extending these benchmarks against live data rather than a
disposable database.

1. **Out-of-range `stock_locate` collided with a real symbol's primary
   key.** `kBenchStockLocate` was originally `70000`, outside
   `stock_locate`'s actual `SMALLINT UNSIGNED` (0-65535) column range.
   C++ silently truncated the constant to `4464` at compile time (70000
   mod 65536) — a real symbol's actual locate (Johnson & Johnson,
   `JNJ`). The benchmark's `ON DUPLICATE KEY UPDATE` and per-run cleanup
   `DELETE` then operated on `JNJ`'s real row instead of a disposable one.
   Caught by the post-run row-count check (`messages` came back at
   55,747, not 55,748), not by inspection. Fixed by setting
   `kBenchStockLocate = 65000`, checked against the real data's actual
   max locate (8,906) rather than assumed safe, and restoring the real
   data from `data/itch_sample_12302019_100mb.bin`.
2. **An interrupted run left stray state that a later run misread as
   corruption.** A run terminated externally (service/session
   interruption, not program logic) skipped its own cleanup path, leaving
   a stray `symbols` row and partial `messages` rows at the bench locate.
   The next run's "capture baseline, then compare after cleanup" logic
   had no way to distinguish that leftover state from real data and
   failed with a confusing mismatch despite the real data being intact.
   Fixed by making `bench_inserts.cpp` defensively clean any stray bench
   rows *before* capturing baseline, so it is self-healing across an
   external interruption rather than requiring manual investigation each
   time; a related race (two instances retrying against the same locate
   before the first had fully exited) was resolved by confirming only one
   instance runs at a time.

## Stage 6: SPSC ring buffer + two-thread parser -> book pipeline

Branch `v2-concurrency`. Benchmark: `bench/bench_pipeline.cpp`, no database.

**Expectation stated before running:** single-threaded would likely win or tie.
The parser does the heavy lifting and the book adds little, so a second thread
has little to overlap. This measures the per-message cost of the thread
handoff, not an optimization.

**Method.** The 274,452,074-byte sample is read into memory once, outside all
timers; every variant parses that buffer. Threaded variants create both
threads before the timer and wait on an atomic start flag; the timer starts
after both arrive and the flag is released, and stops after both are joined.
3 runs per variant, mean and sample stddev (n-1). After every run all
stock_locate books are compared to the single-threaded oracle (best bid/ask,
qty at best, unresolved_reference_count, quantity_anomaly_count); all 9 runs
matched on both platforms. Queue capacity 4096 for both queues. The mutex
baseline is mutex + condition_variable + std::queue (allocates in the deque).
`sizeof(ItchMessage)` = 64 bytes. Retained messages per run: 55,748 (the parser
applies the 5-ticker allowlist, so only these cross the queue; the rest of the
file is parsed and discarded on the producer side).

**Hardware:** AMD Ryzen 7 8840U (16 logical CPUs), Windows 11 Home.
**Caveats:** no CPU pinning; WSL2 is virtualized. Each run is only ~65-200 ms
and stddev is 2-18% of the mean, so differences of under ~10% are not
distinguishable from noise with n=3.

### WSL2 (Ubuntu 24.04, kernel 6.6.87.2-microsoft-standard-WSL2)

g++ 13.3.0, preset `wsl-gcc-release`, `-O3 -DNDEBUG`, MDE_WITH_MYSQL=OFF.

| Variant | mean s | stddev s | msg/s | MB/s | max occupancy | empty polls (per run) | full spins |
|---|---|---|---|---|---|---|---|
| single_threaded | 0.0733 | 0.0041 | 760,905 | 3,746 | - | - | - |
| spsc_pipeline | 0.0655 | 0.0008 | 850,931 | 4,189 | 1,068-1,604 | 3.39M-3.68M | 0 |
| mutex_pipeline | 0.0965 | 0.0072 | 577,851 | 2,845 | 970-1,412 | 2,888-3,587 (condvar waits) | 0 |

Mean delta vs single-threaded: spsc -7.8 ms (-139 ns/message), mutex +23.2 ms
(+416 ns/message). SPSC faster here is a producer/consumer overlap of the book
work with parsing (the book thread runs concurrently), not a cheaper
operation; the 7.8 ms gap is about 2 single-threaded stddevs at n=3, so it is
suggestive, not established. Empty polls are high because the consumer spins
while the parser works through non-retained messages.

**Do not compare with Stage 5.** The Stage 5 parser-only figure (~111k msg/s,
111,373 msg/s above) included file I/O in the timed region; this benchmark
pre-loads the buffer outside the timers. The 760,905 msg/s single_threaded
figure is therefore not comparable to it, and the difference is not a speedup.

### MSVC (preset `msvc-release`, Visual Studio 17 2022, /O2, Release)

| Variant | mean s | stddev s | msg/s | MB/s |
|---|---|---|---|---|
| single_threaded | 0.2040 | 0.0362 | 273,322 | 1,346 |
| spsc_pipeline | 0.1908 | 0.0135 | 292,221 | 1,439 |
| mutex_pipeline | 0.1794 | 0.0024 | 310,708 | 1,530 |

On MSVC all three are within noise of each other (single-threaded stddev is
18% of its mean); no ordering can be claimed. MSVC ran against the Windows
filesystem copy of the sample. MSVC max-occupancy/spin counters were not
recorded in this table.

### Tests (core_tests, DB-free): 61 passed under wsl-gcc-release, wsl-gcc-tsan, wsl-gcc-asan, and MSVC Release; TSan reported no races.

## Stage 7: pool allocator for order-book internals

Change: `OrderBookImpl<Policy>` / `BookManagerImpl<Policy>`. `StdPolicy` is the
original `std::list<Order>` per price level; `PoolPolicy` (the `OrderBook` /
`BookManager` alias) keeps each level's FIFO as an index-linked intrusive list
over an `OrderPool` (chunked slab, free list, grows in chunks, never drops).
One pool per `BookManager`. Default 65,536 slots assumes the parser ticker
allowlist is active (5 symbols sharing one pool); `growth_count()` was 0 on
every pool run. `bench_pool` = Std/Pool x single-threaded/SPSC, real sample
(274,452,074 bytes, 55,748 retained messages), 3 runs per variant, mean and
sample stddev, buffer pre-loaded outside the timers, oracle equality (6 fields
per stock_locate) against an untimed StdPolicy run on all 12 runs.

**What the allocation numbers mean.** `operator_new` is the global hook count
over the whole timed region (parser, std::function, queue/thread setup, maps,
index nodes), summed over all threads, not just book nodes. 46,842 is the
count of book-mutating messages in the sample; it is NOT an allocation count.
The pool's own counters are the cross-check: 29,344 slot allocations
(= retained add-order messages incl. replaces), 20,550 frees, peak 8,817 live.
The hook delta (WSL: 29,376) matches the pool's 29,344 list-node allocations
plus 32 unrelated; the remainder of each run's count is untouched.
`orders_by_ref_` is still a `std::unordered_map`, so its per-order node
allocation (and the parser's) remain in both policies; `reserve()` only
removes rehashing. The pool removes list nodes, not all per-order allocation.

### WSL2 (Ubuntu 24.04, g++ 13.3.0, wsl-gcc-release, -O3, 16 logical CPUs)

| Variant | mean s | stddev s | msg/s | operator_new / run |
|---|---|---|---|---|
| std_single | 0.1323 | 0.0109 | 421,317 | 80,011 |
| pool_single | 0.2221 | 0.0670 | 251,057 | 50,635 |
| std_spsc | 0.1323 | 0.0406 | 421,403 | 80,015 |
| pool_spsc | 0.0911 | 0.0109 | 611,618 | 50,639 |

Allocation delta: -29,376 per run (single), -29,376 (SPSC), identical across
all 3 runs of every variant.

Throughput is within noise: stddevs are 8-31% of the mean in that invocation,
and two further full invocations of the same binary gave pool-vs-std means of
(single) 0.0745 vs 0.0684 s and 0.0888 vs 0.0949 s, (SPSC) 0.0606 vs 0.0622 s
and 0.0839 vs 0.0817 s, i.e. the sign of the difference flips between
invocations. No throughput claim is made. (The pool variants also pay for
pool + index-bucket setup inside the timed region.)

### MSVC (Visual Studio 17 2022, /O2, Release)

| Variant | mean s | stddev s | msg/s | operator_new / run |
|---|---|---|---|---|
| std_single | 0.2731 | 0.0227 | 204,110 | 101,279 |
| pool_single | 0.2889 | 0.0542 | 192,947 | 50,656 |
| std_spsc | 0.4019 | 0.0167 | 138,707 | 101,282 |
| pool_spsc | 0.3714 | 0.0080 | 150,085 | 50,659 |

Allocation delta -50,623 per run (MSVC's std::list/unordered_map node
allocation pattern differs from libstdc++, hence the different baseline).
Timing differences are within noise here too.

### Tests (core_tests, DB-free): 84 passed under wsl-gcc-release, wsl-gcc-tsan,
wsl-gcc-asan, and MSVC Release (was 61). TSan: no races; ASan/UBSan: clean.
The allocation hook is not built under sanitizers; there `bench_pool` prints
"allocation counting unavailable under sanitizer".

## Stage 8a: removing the remaining hot-path allocations

### Step 1: attribution BEFORE any change (WSL2, g++ 13.3.0, wsl-gcc-release, -O3)

Tool: `bench/bench_alloc_attribution.cpp` (global `operator new` hook, plus the
new thread_local counter and a thread_local size histogram in
`bench/alloc_counter.*`). Recorded before `orders_by_ref_` or the book maps
were touched. Real sample, 55,748 retained messages.

**Warmup boundary W (definition).** W = number of messages applied when, for
the first time, every book that exists at end of stream has at least one bid
level AND one ask level. Steady state = messages with 0-based index >= W. On the
real sample: 5 books, W_books (all 5 books exist) = 8,919, W = 8,947. The first
8,906 messages are Stock Directory ('R') no-ops for the book, which is why W is
large; the steady window is 46,801 messages (index 8,947..55,747).

Single-threaded, parser excluded (messages pre-parsed outside the window), per
phase, calling thread:

| Policy | manager ctor | warmup [0,W_books) | warmup [W_books,W) | steady [W,N) |
|---|---|---|---|---|
| StdPolicy | 0 | 48 | 56 | 79,897 |
| PoolPolicy | 3 | 35 | 37 | 50,550 |

PoolPolicy steady window by requested size: 32 B x 29,312 (the
`unordered_map<uint64_t, Location>` node: one per accepted order, matches the
pool's 29,344 slot allocations minus 32 in warmup) and 56 B x 21,238 (a
`std::map` node: one per price-level creation, not the few hundred first
expected). Nothing else. By message type (allocs / messages): A 42,155 /
24,920, F 904 / 612, U 7,491 / 3,780, and 0 for C, D, E, X. So 58% of the Pool
survivors are order-index nodes and 42% are price-level map nodes created and
destroyed as the book moves. `books_` node creation and the 5 bucket arrays
(512+ B) all land in warmup/setup, none in steady state.

SPSC, real parser on the producer thread (consumer numbers from the
thread_local counter via the pipeline's consumer hooks):

| Policy | global total | producer (parser) | consumer warmup [0,W) | consumer steady [W,N) | main thread other |
|---|---|---|---|---|---|
| StdPolicy | 80,015 | 10 | 104 | 79,897 | 4 |
| PoolPolicy | 50,639 | 10 | 72 | 50,550 | 7 |

The parser allocates only 10 times in a whole run (the allowlist set and
SSO-sized ticker strings), so the producer does not pollute the global counter
much on this sample; the thread_local counter is still the headline for the
consumer because it does not depend on that. The consumer thread owns >99.9% of
the Pool run's allocations.

### Step 2: changes

- `FlatOrderMap` (`src/orderbook/flat_order_map.h`): open-addressing order
  index for PoolPolicy (Fibonacci hash, linear probe bounded by capacity,
  tombstones; insert reclaims the first Deleted-or-Empty slot after confirming
  the key is absent; 70% live+tombstone limit; any reallocation increments
  `growth_count()`). Sized 2 x pool capacity = 131,072 entries x 24 B = 3.1 MB
  per book.
- Level maps (`bids_`/`asks_`) are `std::pmr::map` over a per-book
  `unsynchronized_pool_resource` -> counting resource -> `monotonic_buffer_resource`
  over a 256 KiB `new std::byte[]` buffer -> counting resource -> operator new
  (`src/orderbook/pmr_map_state.h`). Anything reaching operator new is counted
  as `pmr_overflow_allocs`. Peak chunk bytes actually taken from the arena per
  book on the real sample: 31-64 KB (WSL), 33-66 KB (MSVC), so 256 KiB leaves
  roughly 4x headroom.
- `OrderBookImpl<PoolPolicy>` is non-copyable and non-movable (explicit deleted
  ops in a base class, `static_assert`ed); `StdPolicy` books are unchanged and
  still movable. `BookManager` constructs books in place (`try_emplace`) in its
  `unordered_map`; manager move works and keeps book addresses. Compiles on
  g++ 13.3 and MSVC 19 (VS 2022).
- `BookManagerImpl<PoolPolicy>` does `books_.reserve(8)`.
- Observed library difference: libstdc++ takes the node pool's first chunk
  lazily (first level inserted), MSVC takes it at construction (its `std::map`
  allocates a sentinel node through the allocator). The warmup rule (one bid and
  one ask level per book) is sufficient on both.

### Step 3: after (same tool, same sample, WSL2 g++ 13.3.0 -O3)

Single-threaded, parser excluded, calling thread:

| Policy | manager ctor | warmup [0,W_books) | warmup [W_books,W) | steady [W,N) |
|---|---|---|---|---|
| StdPolicy (unchanged) | 0 | 48 | 56 | 79,897 |
| PoolPolicy before 8a | 3 | 35 | 37 | 50,550 |
| PoolPolicy after 8a | 4 | 15 | 0 | **0** |

SPSC (consumer = thread_local counter):

| Policy | global total | producer | consumer warmup | consumer steady | main thread |
|---|---|---|---|---|---|
| StdPolicy | 80,015 | 10 | 104 | 79,897 | 4 |
| PoolPolicy before 8a | 50,639 | 10 | 72 | 50,550 | 7 |
| PoolPolicy after 8a | **33** | 10 | 15 | **0** | 8 |

The steady-state window is 46,801 messages (W = 8,947 of 55,748); zero
`operator new` calls on the calling/consumer thread across all of them, by
message type A/F/U/C/D/E/X alike. MSVC gives the same shape: PoolPolicy steady
0 (single and SPSC), global 30 / 33 per run (StdPolicy 101,279 / 101,282).

**What still allocates (all outside the steady window), PoolPolicy WSL:**
- 15 consumer-side allocations in warmup = 3 per book x 5 books, all at the first
  message for that `stock_locate`: the book object (424 B node), its 3.1 MB
  FlatOrderMap table, its 256 KiB PMR arena buffer. They happen while the
  first 8,919 messages (mostly 8,906 'R' no-ops) are applied, i.e. before
  `W_books`.
- 4 in the manager constructor (pool object, its 2 MB chunk and chunk vector,
  `books_` bucket array) plus about 4 more on the main thread (queue, threads,
  `std::function`): 33 - 10 - 15 = 8 outside both pipeline threads' windows.
- 10 on the producer thread (parser allowlist set, ticker strings).
So the claim is: zero `operator new` on the consumer thread for the 46,801
messages after warmup on this sample. It is not "zero allocation in the
program". Books beyond the 8 reserved in `books_` (no allowlist) would rehash on
first sight, and each extra book costs about 3.4 MB, so the design assumes the
5-symbol allowlist (as Stage 7's pool already did).

Structural check (works under ASan/TSan, where the hook is off):
`pool.growth_count() == 0`, `FlatOrderMap::growth_count() == 0`, PMR
`overflow_allocs == 0` on synthetic, fixture and real sample, single-threaded
and SPSC; also asserted inside `bench_pool` for every pool run.

### bench_pool, real sample, 3 invocations x 3 runs each (3 runs per variant per invocation)

`operator_new` per run: WSL std 80,011 / 80,015 (single / SPSC), pool **29 / 33**
(Stage 7: 50,635 / 50,639). MSVC std 101,279 / 101,282, pool **30 / 33**
(Stage 7: 50,656 / 50,659). Oracle equality (6 fields) held for all 12 runs
per invocation on both platforms.

Throughput (mean seconds per run, msg/s in parentheses), per invocation:

| WSL2 | std_single | pool_single | std_spsc | pool_spsc |
|---|---|---|---|---|
| inv 1 | 0.0694 (802,964) | 0.0878 (634,774) | 0.0644 (866,061) | 0.0643 (866,779) |
| inv 2 | 0.0691 (806,975) | 0.0919 (606,412) | 0.0602 (926,573) | 0.0624 (893,998) |
| inv 3 | 0.0623 (894,842) | 0.0778 (716,873) | 0.0620 (898,558) | 0.0682 (816,834) |

| MSVC | std_single | pool_single | std_spsc | pool_spsc |
|---|---|---|---|---|
| inv 1 | 0.1875 (297,260) | 0.1632 (341,620) | 0.1621 (343,845) | 0.1720 (324,165) |
| inv 2 | 0.1722 (323,712) | 0.1865 (298,843) | 0.1795 (310,648) | 0.2168 (257,199) |
| inv 3 | 0.1784 (312,409) | 0.1739 (320,557) | 0.1608 (346,750) | 0.1655 (336,766) |

On WSL `pool_single` is slower than `std_single` in all three invocations
(0.078-0.092 s vs 0.062-0.069 s, stddev 3-13% of the mean) while the SPSC
variants are within noise of each other; MSVC shows no consistent ordering. The
timed region includes manager construction and first touch, which now means
zero-filling five 3.1 MB tables; that is a plausible reason for the single-thread
slowdown on WSL but it was NOT isolated by a measurement here. No throughput
improvement is claimed; the claim is the allocation count and the consumer
steady-state zero. The caveats from Stages 6-7 still apply: 55,748 messages is
tens of milliseconds per run, no CPU pinning, WSL2 is virtualised, hardware
AMD Ryzen 7 8840U, and the numbers here are not comparable to Stage 5 (that
timed file I/O). WSL and MSVC numbers are not comparable to each other.

### Tests (core_tests, DB-free)

110 under wsl-gcc-release and MSVC Release (was 84): +11 `FlatOrderMapTest`
(round trip, tombstone probing, no duplicate behind a tombstone, tombstone
reclaim, counted growth at the 45th entry of 64, counted tombstone rebuild with
bounded probes, bad-erase rejection, reserve, edge keys, and a randomised
differential test against `std::unordered_map` over 5 configurations x 20k-100k
ops with erase/reinsert churn); +5 `PoolBookTest` (pinned-book `static_assert`s,
books in `unordered_map` across rehashes via `try_emplace`/`operator[]`, manager
move, arena-overflow is counted, heavy level churn vs StdPolicy); +3
`WarmupBoundaryTest` (exact boundary with an off-by-one check against the
oracle, no-boundary streams, first-chunk behaviour); +2 structural
no-growth tests; +5 `AllocationTest` hook tests (negative control that the hook
sees StdPolicy, first-touch happens in warmup, zero steady state on synthetic
single and SPSC with two queue sizes, and on the real sample single and SPSC).
105 under wsl-gcc-tsan and wsl-gcc-asan (the 5 hook tests are not built there):
no races, no ASan/UBSan reports.

## Stage 8b: latency histogram, observer effect, jitter report

Hardware/toolchain as Stage 8a: AMD Ryzen 7 8840U, WSL2 Ubuntu 24.04, g++ 13.3.0
`wsl-gcc-release` (-O3), 16 logical CPUs; MSVC 17 Release /O2. Real sample
(55,748 messages), no pinning. Tool: `bench/bench_latency.cpp` (no DB). Numbers
below are from real runs; WSL and MSVC are not comparable to each other.

### What is measured, and what is not

Per message: (consumer `steady_clock` after `BookManager::process()`) minus
(producer `steady_clock` taken after parse, before the first push attempt), in ns,
recorded into a fixed-bucket `LatencyHistogram` (`src/pipeline/latency_histogram.h`:
1 ns..100 ms, exact below 128 ns, 64 sub-buckets per power of two above, so a reported
percentile is the bucket's upper edge, at most 1.56% above the true sample; 1408 buckets,
~11 KB, no heap). Percentile = nearest rank, ceil(p/100 * N), overflow samples ranked above
all in-range ones (returns `max`); defined in the header comment and unit-tested.
Signed deltas <= 0 are clamped to 1 ns and counted (`clamped_count`, 0 in all runs below on
WSL).

- This is per-message SERVICE TIME in a CLOSED-LOOP replay (parse-to-book-update = queue
  transit + `process()`, including any full-queue wait), not response time under a fixed arrival
  rate. Coordinated omission does not apply, because the producer is backpressure-limited, not
  rate-limited; the result does not predict latency under a rate-driven feed.
- The instrumented queue slot is `TimestampedMessage` (ItchMessage 64 B + int64 = 72 B), larger
  than the 64 B slot of Stages 6/7/8a. Instrumented throughput is NOT comparable with Stage
  6/7/8a numbers (same style of caveat as Stage 5 vs 6); the observer-effect table compares the
  two variants within one run, and its delta includes the larger slot as well as the clock reads
  and `record()`. `run_spsc_pipeline` (uninstrumented) is unchanged.
- The instrumented consumer loop is allocation-free after warmup (`AllocationTest.
  LatencyPipelineConsumerLoopIsZeroAllocAfterWarmup`, thread_local counter; `record()` also has
  a direct 1M-call zero-allocation test and structural static_asserts for sanitizer builds).

### Clock read cost (`steady_clock::now`, WSL2, 3 invocations)

Tight loop: 23.0 / 24.1 / 23.4 ns per call. Back-to-back delta (5M pairs): p50 19-20 ns,
p99 38-40 ns, p99.9 49-163 ns, max 0.26-0.59 ms (a preemption between the two reads).
MSVC: 23.0 ns/call in the loop, but `steady_clock` ticks at 100 ns there, so back-to-back deltas
are mostly 0 and the histogram's p50 of 1 ns is the clamp, not a read cost.
Latencies below are RAW; the median clock delta (19-20 ns on WSL) is not subtracted. The
measured interval contains parts of two reads, so p50 minus ~20 ns is only indicative.

### Observer effect (WSL2, 3 runs each, alternating, oracle `compare_books` equal on all runs)

| Invocation | Uninstrumented mean s (sd) | msg/s | Instrumented mean s (sd) | msg/s | Delta |
|---|---|---|---|---|---|
| A | 0.0629 (0.0035) | 885,944 | 0.0669 (0.0030) | 833,074 | +6.3% (72 ns/msg) |
| B | 0.0846 (0.0012) | 659,104 | 0.0904 (0.0036) | 616,595 | +6.9% (105 ns/msg) |
| C | 0.0693 (0.0035) | 804,896 | 0.0765 (0.0037) | 728,850 | +10.4% (130 ns/msg) |
| MSVC | 0.1658 (0.0095) | 336,239 | 0.1762 (0.0101) | 316,326 | +6.3% (187 ns/msg) |

Invocation-to-invocation variation of the uninstrumented mean (0.063-0.085 s) is as large as
the effect, so the delta is an order-of-magnitude figure (about 6-10%), not a precise one.

### Latency distribution (WSL2, queue capacity 4096, invocation A; ns, raw)

| Run | p50 | p99 | p99.9 | max | stddev | >10 x p50 | >100 x p50 | overflow | clamped |
|---|---|---|---|---|---|---|---|---|---|
| 1 | 1,015 | 9,306,111 | 9,764,512 | 9,764,512 | 2,126,936 | 14,799 | 6,172 | 0 | 0 |
| 2 | 1,007 | 9,306,111 | 9,601,251 | 9,601,251 | 2,097,497 | 13,464 | 6,588 | 0 | 0 |
| 3 | 1,135 | 9,043,967 | 9,395,699 | 9,395,699 | 2,069,724 | 12,508 | 8,105 | 0 | 0 |

(counts out of 55,748; threshold counts are bucket-resolution lower bounds.) Across the three
WSL invocations p50 was 0.9-1.2 us in every run, but p99 ranged 8.3-19.1 ms.
MSVC (one invocation): p50 0.40-0.50 us, p99 1.29-1.41 ms, p99.9 2.6-2.8 ms, max 2.7-2.9 ms.

**MSVC caveat:** MSVC `steady_clock` ticks at 100 ns, so many per-message deltas are 0 and are
clamped to 1 ns. MSVC percentiles below ~100 ns (including that p50) are therefore unreliable
(bimodal: clamp value plus 100 ns quanta) and should not be read as real latency. Only the
millisecond-scale tail and the wall-clock observer-effect row are usable from MSVC.

**What these numbers are NOT:** the producer timestamps each message before its first push
attempt, so the figures above are queue wait plus processing under backpressure from a replay
producer that outruns the consumer. They are not the processing cost of `process()` alone, and
the ms-scale p99 should not be quoted as book-update latency.

### Reading the tail

p50 (~1 us) is stable across runs and invocations. The p99 and above are NOT a stable
property of the code: they moved by 60x between invocations, and a message that waits in a
deep queue is charged for the wait. A queue-capacity diagnostic (1 run each, same data,
oracle checked; invocation A / B): capacity 64 gave p99 27.9 us / 92 us with full_spins
76k / 703k; capacity 4096 gave p99 2.2 ms / 2.5 ms; capacity 65536 gave p99 0.34 ms / 3.5 ms. A
small queue bounds the tail by backpressure; larger queues do not shrink it monotonically. The
stalls that fill the queue are consistent with scheduler/hypervisor preemption of an unpinned
thread on a WSL2 guest, but that cause was not isolated (no pinning, no isolcpus, no trace).
This is not a deterministic-latency result and no latency bound is claimed. The lowest max
across runs is not "the real" max. Thread affinity was not implemented.

### Tests

131 `core_tests` under wsl-gcc-release and MSVC Release (was 110): +16 `LatencyHistogramTest`
(bucket boundaries/monotonic/contiguous/round trip over 1..3M, percentile rank cases incl. the
99.9/100*1000 float64 case, empty, single sample, all-same, negative/zero clamp, overflow incl.
all-overflow, count_above, invalid p, reset, no-alloc) and +5 pipeline tests (4 `LatencyPipelineTest`
oracle/histogram/exception/real-sample, 1 hook-based `AllocationTest`). 124 under wsl-gcc-tsan and
wsl-gcc-asan (the 2 alloc-hook tests are not built there): no races, no ASan/UBSan reports.

### Stage 8b addendum: service time

Why: the end-to-end figures above include full-queue wait, so they give no clean processing cost.
`LatencyResult` now also carries `service_histogram` (same `LatencyHistogram` class, no allocation):
`steady_clock` is read on the consumer thread immediately before `BookManager::process()` (after
dequeue and after the optional test hook) and immediately after it returns; the delta is recorded.
The end-to-end histogram is unchanged in meaning (it reuses the same post-`process()` read, so the
consumer now does two clock reads per message instead of one; the observer-effect rows of this
addendum's runs, +5.1 / +8.0 / +14.0% for invocations B / A / C, are not comparable to the rows
above). The zero-allocation consumer-loop test still passes.

Caveats. Two clock reads (measured 19-21 ns median back-to-back delta, 22-23 ns/call in a tight
loop on WSL) bracket a sub-microsecond operation, so service-time values near that cost are not
meaningful; the ~165-185 ns p50 below is roughly 8x the clock cost, so it is readable but carries
a clock-sized bias, not subtracted. On MSVC `steady_clock` ticks at 100 ns, so service time is
unusable there: in one MSVC invocation 8,120-8,406 of 55,748 samples per run were clamped zeros and
the rest are multiples of 100 ns (the bench prints this warning on MSVC).

WSL2, wsl-gcc-release, capacity 4096, 3 invocations x 3 runs of the same binary on the real
sample (55,748 messages; ns, raw; clamped = overflow = 0 in all 18 histograms):

| Invocation | Run | Service p50 | p99 | p99.9 | max | End-to-end p50 | p99 | p99.9 | max |
|---|---|---|---|---|---|---|---|---|---|
| A | 1 | 165 | 727 | 5,695 | 3,957,195 | 1,055 | 16,646,143 | 17,072,831 | 17,072,831 |
| A | 2 | 165 | 791 | 7,359 | 3,096,753 | 1,087 | 14,417,919 | 15,184,394 | 15,184,394 |
| A | 3 | 157 | 695 | 3,775 | 160,655 | 999 | 557,055 | 647,167 | 657,446 |
| B | 1 | 175 | 767 | 7,679 | 2,550,917 | 1,199 | 9,568,255 | 10,073,152 | 10,073,152 |
| B | 2 | 185 | 1,103 | 11,007 | 3,276,659 | 1,327 | 4,456,447 | 4,849,663 | 4,877,713 |
| B | 3 | 175 | 855 | 5,503 | 4,386,544 | 1,167 | 20,447,231 | 21,066,434 | 21,066,434 |
| C | 1 | 165 | 727 | 5,119 | 3,205,617 | 1,015 | 14,155,775 | 14,658,423 | 14,658,423 |
| C | 2 | 183 | 1,135 | 9,087 | 3,527,709 | 1,343 | 12,451,839 | 12,951,408 | 12,951,408 |
| C | 3 | 185 | 1,407 | 9,471 | 3,613,878 | 1,247 | 17,301,503 | 17,612,513 | 17,612,513 |

Comparison. Service p50 is 157-185 ns against end-to-end p50 999-1,343 ns, so about 85% of the
typical end-to-end figure is not `process()` itself (queue transit and the producer/consumer
hand-off). Service p99 is 0.7-1.4 us against end-to-end p99 of 0.56-20.4 ms: the end-to-end p99
is 3-4 orders of magnitude above the service p99 and swings 36x across runs, while the service
p99 moves about 2x. Service p99.9 is 3.8-11 us. The service max, however, is 0.16-4.4 ms in 8 of 9
runs, i.e. a few single `process()` calls (plus the clock reads around them) took milliseconds.

Reading (evidence, not proof). The ms-scale end-to-end tail is not explained by the cost of
`process()` on the typical message: 99% of calls finish within ~1.4 us. It is consistent with
queue wait accumulating behind a small number of consumer stalls (the ms-scale service maxima are
the same order as the end-to-end tail, 3-4 ms vs 4-20 ms, and one stall lets up to 4,096 queued
messages age while it lasts). A stall inside the measured window could be cache or page misses in
book growth, or the consumer thread being descheduled between the two clock reads; this run does
not separate those, and no trace, pinning or isolcpus was used. It does not show that the producer
is not also stalling. The capacity table in the bench output (service p50/p99 for caps 64, 4096
and 65536 stayed 165-213 ns / 679-1,583 ns while end-to-end p99 ranged 0.03-14.5 ms) points the same
way: service time is insensitive to queue capacity, end-to-end tail is not.

Tests: `core_tests` 132 under wsl-gcc-release and MSVC Release (+1 `ServiceTimeIsBelowEndToEndOnFastProducer`:
service p50 and mean <= end-to-end p50 and mean with a fast producer and capacity 8, oracle equality,
count equality; `expect_latency_matches` now also checks the service histogram count, min/max and
clamped/overflow counters for both histograms); 125 under wsl-gcc-tsan and wsl-gcc-asan, no races and
no ASan/UBSan reports.


## Stage 9: shared-memory seqlock book-snapshot publisher (two processes)

Status: implemented and sanitizer-clean on the paths described below.
Code: `src/ipc/`, tests `tests/ipc/`, bench `bench/bench_ipc.cpp`.

What it is: the consumer thread of the SPSC pipeline publishes a fixed 192-byte `BookSnapshot`
(best bid/ask, qty at best, 5 depth levels per side, magic/version, checksum, repeated timestamp
word) for ONE tracked symbol into a named shared-memory region through a `Seqlock<BookSnapshot>`.
A separate process (`ipc_reader_helper`) maps the region read-only and polls it.

Design points that matter (each is tested):
- Payload is `std::atomic<uint64_t>` words placement-new'd in the region; writer relaxed stores,
  reader relaxed loads, no memcpy and no `reinterpret_cast` over non-atomic shared memory.
- Writer: seq relaxed odd, release fence, relaxed data stores, release fence, seq relaxed even.
  Reader: seq1 acquire LOAD, relaxed data loads, acquire fence, seq2 relaxed load, compare with `!=`.
- Reader counters are reader-local (`ReadStats`); the reader mapping is PROT_READ / FILE_MAP_READ.
- Reader never spins forever: 65 attempts then `Retry`, or `WriterDead` (odd seq + heartbeat older
  than the timeout + the same odd value seen twice).
- Out-of-band header (magic, version, size) is validated before the seqlock is touched; magic,
  version, checksum and the repeated timestamp are re-verified on every read.
- `OrderBook::depth(side, n, out_ptr)` writes into caller storage (both policies); with it the
  publish path calls no `operator new` (asserted on the consumer thread by the Stage 8a counter).
- `MDE_SEQLOCK_SEQ_CST` (TSan preset only) replaces the fences with seq_cst operations.

Tests (all pass): 44 new cases (8 Seqlock, 11 SharedMemory, 2 BookSnapshot, 5 SnapshotPublisher,
7 SnapshotReader, 1 thread stress over the real region, 2 multi-process, 6 fault injection, 2
pipeline-hook). `core_tests` totals at the time of writing: wsl-gcc-release 176, wsl-gcc-asan 167,
wsl-gcc-tsan 167 (the 9 extra in release are the tests that need the `operator new` counting hook,
which sanitizers cannot host; two of them are Stage 9: `PublishPathAllocatesNothing` and
`ConsumerThreadSteadyStateStaysAllocationFreeWithPublishing`). MSVC Release (MySQL OFF): 176 run, 175
pass, 1 skipped (`ExistingMappingSurvivesCreatorTeardownOnPosixOnly`, a POSIX-only property; a
Windows named mapping lives until its last handle closes). The multi-process and fault tests run
under ASan and under TSan too. Repeat run of the multi-process + fault + thread-stress cases, 40
iterations each in wsl-gcc-release and wsl-gcc-asan (real fence-based path): 0 failures.

Fault tests: writer process killed with the sequence odd (reader returns `Retry` while the heartbeat
is fresh, then `WriterDead`, never `Ok`; a second reader PROCESS exits with the same verdict);
reader process killed mid-read (writer keeps publishing, new reader attaches and finishes); zero-filled
and garbage-magic segments rejected; version mismatch rejected before any payload read; truncated
segment never accepted; reader started before the writer (bounded retry, then explicit exit code, and
a reader that starts first does attach once the writer appears); handshake failure times out
instead of hanging (every spawned child has a 5 s kill timer). Self-checking payload stress: zero
torn payloads accepted in the thread stress (3 readers, 300 ms) and in 2 reader processes x 300,000
publishes.

### Benchmark: `bench_ipc` (release builds, real sample, 55,748 messages, tracked symbol = busiest, 16,940 mutations)

Hardware: AMD Ryzen 7 8840U (16 hardware threads), Windows 11 host. Compilers: GCC 13.3.0 (CMake
Release, NDEBUG) on WSL2 Ubuntu 24.04; MSVC 19.44 Release on Windows. No pinning, no isolation, no
frequency control, other processes running. One run of each configuration; the +/- figures are the
run's own sample stddev over its repetitions.

A1. Isolated primitives, 3M iterations x 7 reps, same snapshot, hot caches (a lower bound, not a
per-message cost):

| Operation | WSL2 GCC mean (stddev) ns | Windows MSVC mean (stddev) ns |
|---|---|---|
| `Seqlock::store` (24 words, 2 fences, heartbeat clock read) | 47.4 (2.0) | 30.6 (1.7) |
| `publish_snapshot` (+ stamp clock read + checksum) | 100.3 (4.3) | 103.9 (4.7) |
| `publish(book)` (+ best bid/ask, two `depth(5)`) | 164.2 (5.5) | 170.5 (3.0) |

A2. Consumer-thread replay of the sample, publishing OFF vs ON, cadence 1, 22 timed reps:

| Platform | OFF ns/msg (stddev) | ON ns/msg (stddev) | delta per message | delta per publish |
|---|---|---|---|---|
| WSL2 GCC | 238.6 (25.7) | 293.3 (30.1) | 54.7 ns | 180 ns |
| Windows MSVC | 140.2 (13.3) | 202.1 (18.2) | 62.0 ns | 204 ns |

The per-publish figure (delta x messages / publishes) is the publish cost inside a real run:
roughly 180-200 ns, above the isolated 165-170 ns because the publish competes with the book for cache.
The target set before measuring was under 200 ns: met on the isolated figure, borderline in the replay.

A3. SPSC pipeline with the hook OFF vs ON (6 reps): WSL2 0.0829 s (0.0174) vs 0.0782 s (0.0111);
Windows 0.1692 s (0.0027) vs 0.1757 s (0.0101). The parser thread dominates and the delta
(-84 / +118 ns per message) is inside the noise: this experiment cannot resolve the publish cost, so
A2 is the number to quote. Do not read the negative WSL delta as publishing being free.

B/C. Cross-process observation latency (writer = bench process, reader = `ipc_reader_helper`
spinning; latency = reader steady_clock after a validated read minus the writer's stamp in the
snapshot, one sample per distinct sequence number seen). `retry/read` = (torn + odd-sequence +
exhausted retries) / successful reads. 0 corrupt snapshots and 0 sequence regressions in every row.

| Writer pace | Platform | published | seen | p50 ns | p99 ns | max ns | retry/read |
|---|---|---|---|---|---|---|---|
| 100 us | WSL2 | 20,000 | 99.7% | 267 | 9,087 | 10,186,601 | 0.0003 |
| 10 us | WSL2 | 100,000 | 98.4% | 259 | 1,711 | 9,362,028 | 0.0008 |
| 1 us | WSL2 | 200,000 | 96.8% | 279 | 467 | 10,416,830 | 0.0191 |
| unpaced | WSL2 | 500,000 | 96.2% | 219 | 343 | 10,943,664 | 0.0434 |
| 100 us | Windows | 20,000 | 99.9% | 303 | 1,807 | 30,949,900 | 0.0001 |
| 10 us | Windows | 100,000 | 99.7% | 201 | 607 | 25,999,900 | 0.0003 |
| 1 us | Windows | 200,000 | 98.9% | 303 | 1,311 | 26,818,100 | 0.0013 |
| unpaced | Windows | 500,000 | 97.4% | 303 | 403 | 27,416,500 | 0.0211 |

Reading: p50 around 200-300 ns end to end (publish stamp to reader having validated and copied the
snapshot). The 10-30 ms max is consistent with the scheduler descheduling the spinning reader or
writer (not traced, so not proven). On MSVC `steady_clock` ticks at 100 ns, so Windows values are
quantised to 100 ns steps.

### Caveats (must travel with the numbers)
- Same-host shared memory between two processes. Not network IPC; do not compare to TCP/UDP.
- Latency uses `steady_clock` in both processes (CLOCK_MONOTONIC on Linux, QPC on Windows), which is
  system-wide on one host. WSL2 is a VM and virtualises the TSC; bare-metal numbers may differ and a
  hypervisor with unsynchronised TSCs could skew a cross-process delta. Zero non-positive deltas
  ("clamped") were seen in these runs, which is consistent with agreeing clocks but does not prove it.
- The reader spins at 100% CPU; a deployment would use an event or adaptive back-off.
- "seen" below 100% is the reader skipping snapshots (latest-value semantics), by design.
- Isolated A1 numbers use one hot snapshot; they exclude book work and cache misses.
- One run per configuration on a laptop-class CPU with background load; treat differences of
  under 10-20% as noise.

### What may and may not be claimed
Can: cross-process seqlock over `shm_open`/`CreateFileMapping`; relaxed-atomic word copy with
documented fence placement; self-checking payloads (checksum + repeated timestamp) independent of the
sequence counter; bounded readers with an explicit `WriterDead`; fault-injection tests; the measured
numbers above with their caveats; allocation-free publish path on the consumer thread.
Must not: "formally verified" (no CDSChecker/GenMC/Relacy); "TSan validates the seqlock" (the TSan
build uses `MDE_SEQLOCK_SEQ_CST`, which checks retry logic, counters and the surrounding C++ only,
NOT fence placement; TSan does not model `atomic_thread_fence`); "lock-free reader" (bounded retry,
obstruction-free; the writer is wait-free); "production IPC"; "guaranteed latency". Stress plus
checksum on x86 (TSO) gives confidence on x86 only; ARM correctness rests on the fence analysis and
was not run (no ARM hardware or QEMU, no Relacy).

### Deviations from the original design
- Reader counters are reader-local (`ReadStats`) and `Seqlock::load` takes them as a parameter,
  instead of a `torn_read_retries()` member on the shared structure, so a read-only mapping is never written.
- Checksum is a 64-bit multiply/xor-fold hash with a murmur fmix64 finalizer, not a CRC. A first
  version ending in a plain xor-fold missed single-bit flips in the top bytes of the last word;
  `ChecksumIsRealAndCoversEveryByteExceptItself` (flips every bit position) caught it and it was fixed.
- One region = one symbol. The parent process creates and holds the region; the "writer killed" child
  attaches read-write to it (so a Windows mapping survives the kill).
- `SharedMemoryRegion::Mode::OpenReadOnly` added (the original design had only Create/Open). The mutable `data()` of a
  read-only region returns nullptr.
- Child stdout goes to a temp file rather than a pipe (no blocking on a full pipe); the child-to-parent
  "attached" signal is the line `ATTACHED`; all other handshakes go through the shared region.
- Pipeline hook: new optional last parameter `post_process_hook` on `run_spsc_pipeline` only (not on
  `run_latency_pipeline`).
- Windows `size()` is page-rounded, so the "segment too small" check is exact on POSIX only; on
  Windows a short segment is caught by the header magic/size check instead.
- The heartbeat is stored before the sequence goes odd, with relaxed ordering: on x86 a reader that
  sees the odd sequence sees at least that heartbeat; on weaker hardware it could see a stale one
  (the two-look check in `load()` narrows, not eliminates, the false-`WriterDead` window).

## Stage 10: MoldUDP64-format UDP feed handler (gap recovery, fault injection)

Status: implemented; sanitizer-clean on the paths described below.
Code: `src/feed/`, tests `tests/test_mold_*.cpp`,
`tests/test_packet_ring.cpp`, `tests/test_faulty_channel.cpp`, `tests/test_feed_integration.cpp`,
`tests/test_loopback_socket.cpp` (+ helpers in `tests/feed/`), bench `bench/bench_feed.cpp`.

What it is: a MoldUDP64 sender and receiver whose wire format was checked against the v1.00
specification (below); not a complete MoldUDP64 client. `MoldSender` packetizes raw length-prefixed ITCH
frames (configurable messages/packet and payload bytes, default 1452) into datagrams and keeps each in a
`PacketRing` before sending it. `MoldReceiver` is a single-threaded state machine: sequence tracking, a
sorted fixed-slot reorder buffer (not `seq % N`), duplicate and partial-overlap handling, gap detection
with LOGICAL tick timeouts (no clock read anywhere in the receiver), one retransmit request in flight
(and a new one for whatever a one-packet response left out), and an explicit `GapError` HALT for every
unrecoverable condition it detects (with intact datagram headers it never skips a message; see the limits
below). It plugs in as a `MessageSource` through `make_mold_source()`, so the same oracle (`compare_books`)
used in Stages 6-9 compares it with the direct `parse_buffer` run. Transports: in-memory `FaultyChannel`
(seeded drop / burst / duplicate / reorder / truncate / corrupt-length) and `LoopbackUdpSocket` (Winsock2 /
POSIX).

Numbers below are real runs on this machine. Nothing here is a claim about a production feed.

### Checked against the MoldUDP64 v1.00 specification (2026-12-22)

Source: NASDAQ, "MoldUDP64 Protocol Specification" V 1.00, nasdaqtrader.com (6-page PDF; revision table
11/2/04 to 8/2/24, the last entry "Updated formatting").

| Item | Spec | This code |
|---|---|---|
| Downstream header: session (10 bytes, alphanumeric), sequence (8, first message in the packet), count (2) | p.3 | matches (`mold_wire.h`) |
| Byte order of every number field | big-endian, p.2 | matches |
| Message block: 2-byte length that does not count itself, then the data, which may be zero length | p.4 | matches; a zero-length block takes a sequence number and delivers nothing |
| Heartbeat: count 0, carries the next expected sequence number | p.4 | matches (previously an unverified assumption) |
| End of session: count 0xFFFF, carries the next expected sequence, sent "for a short while"; re-requests may still be made | p.4 | matches: sent 3 times by default, and the receiver keeps requesting during it |
| Request packet: session, first requested sequence, requested message count | p.5 | matches |
| Response to a request: one downstream packet with only the requested messages that fit; the client requests the rest | p.5 | did not match; fixed and tested against the in-memory server, which resends whole stored packets (below) |
| Receiver example: a session that does not match aborts with an error | p.6 (a "typical" client) | did not match; fixed (below) |

Two fixes came out of the check:
- **Partial retransmit responses.** The receiver kept its one request in flight until the whole requested
  range had arrived, and the in-memory server answered a request with every stored datagram in the range, so
  each hid the other's assumption. With the server answering one packet per request, as the spec says, the old
  receiver recovered 0 of the 300 property-test seeds (it had recovered 109): any gap wider than one datagram
  waited until it timed out. A request now counts as settled as soon as any of it arrives, and the receiver
  requests the rest. This exposed a second assumption: a datagram that failed validation counted as
  "retransmit requested" as soon as any request covered it, so with one-packet responses its adjacent corrupt
  duplicate looked like a failed retransmit (89 seeds halted with `ParseFailureRepeated`). It now counts as
  requested only once a request starts inside it, and its range stays a known gap until it is delivered. With
  the one-packet server the property test is back to 109 matched and 191 explicit halts, the same distribution
  as before, with wrong books = 0.
- **Session change.** A datagram from another session used to reset the receiver (sequence back to 1, reorder
  buffer and allowlist cleared) and keep delivering into the same consumer, whose books still held the first
  session. One stray datagram was enough to make the receiver re-request and re-deliver the session prefix: a
  hand-built case delivered locates 1 2 3 1 1 2 3 4 5 (the stray message, then the prefix a second time). Any
  datagram from another session now halts with `GapError(SessionChanged)`.

Still true after the check (outside what it covers): no multicast join and no UDP request channel (the
retransmit client is in-memory); datagrams over 1,500 bytes are dropped as malformed (the spec leaves the
maximum payload to the sender); the receiver has to see the session from sequence 1 (no late join from a
configured start sequence); a lost request or response is not retried, the receiver halts after
`gap_timeout_ticks` (in-memory responses are only lost when a test drops them on purpose); message data must
be ITCH 5.0 frames of a known type and exact length, which is stricter than the spec.

Header fields are trusted (on a real network the UDP checksum is the only protection), and `FaultyChannel`
corrupts message-length fields only, so no test covers a corrupted header. An uncommitted probe showed what
one does: a datagram whose sequence changed from 6 to 5, with valid framing, made the receiver skip message 6
and deliver 10 twice, with no halt; a datagram that fails validation and carries a forged sequence far ahead
(100,000 in a 200-message stream) makes the receiver wait for messages that never come and halt with
`RetransmitRefused` after delivering everything. The second case is new with the "known gap" rule above.

The retransmit path has been tested only against a server that resends whole stored packets on their original
boundaries. A server that starts its response at the requested sequence, which is what the spec describes, is
untested; in an uncommitted probe with a corrupt original and a corrupt duplicate of it, the receiver halted
with `ParseFailureRepeated` where it could have continued.

### Benchmark: `bench_feed` (release builds, real sample)

Hardware: AMD Ryzen 7 8840U, 16 logical CPUs, laptop-class with background load. WSL2 Ubuntu 24.04,
g++ 13.3.0, `wsl-gcc-release` (-O3). MSVC: Visual Studio 17 2022, /O2, Release. Same binary logic, same
seeds. Every run is verified: count and an order-sensitive hash of the delivered messages equal the
direct `parse_buffer` baseline (55,748 retained messages), else the row would say FAILED/HALTED.
Callback = cheap hash, no order book, so this isolates the feed handler.

Re-run 2026-12-22 after the specification fixes. The server now resends one packet per request, so requests
equal datagrams resent. Loss levels run interleaved (each round runs 0%, 1%, 5%, 10%, 20% once, so slow drift
in the machine spreads over every level; `--sequential` gives the old order). Seeds 100, 101, ... per round,
the same on both platforms. These binaries predate the last receiver change (the "known gap" rule), which
only affects datagrams that fail validation; drop-only runs never produce one.

Stream A "compact" (all Stock Directory frames + every frame of the 5 target tickers, 1,868,971 bytes,
1,303 datagrams, same 55,748 retained messages as the full sample). Channel pre-filled on one thread
(untimed); only the receiver is timed. 7 runs per row, mean and sample stddev.

| platform | loss | mean s | sd s | retained msg/s | datagrams received | retransmit requests | datagrams resent |
|---|---|---|---|---|---|---|---|
| WSL g++ | 0% | 0.0020 | 0.0004 | 27,527,552 | 1303 | 0.0 | 0.0 |
| WSL g++ | 1% | 0.0019 | 0.0003 | 28,893,892 | 1303 | 15.0 | 15.0 |
| WSL g++ | 5% | 0.0019 | 0.0001 | 29,486,757 | 1303 | 62.6 | 62.6 |
| WSL g++ | 10% | 0.0019 | 0.0001 | 29,455,217 | 1303 | 128.7 | 128.7 |
| WSL g++ | 20% | 0.0022 | 0.0006 | 25,076,891 | 1303 | 269.7 | 269.7 |
| MSVC | 0% | 0.0029 | 0.0002 | 19,220,040 | 1303 | 0.0 | 0.0 |
| MSVC | 1% | 0.0031 | 0.0006 | 17,954,680 | 1303 | 15.0 | 15.0 |
| MSVC | 5% | 0.0029 | 0.0002 | 19,286,438 | 1303 | 62.6 | 62.6 |
| MSVC | 10% | 0.0030 | 0.0003 | 18,646,241 | 1303 | 128.7 | 128.7 |
| MSVC | 20% | 0.0030 | 0.0002 | 18,805,467 | 1303 | 269.7 | 269.7 |

Stream B "full" (the whole 274,452,074-byte sample: 8,015,810 frames, 191,766 datagrams, of
which 55,748 messages are retained by the parser; the rest are validated and skipped). Sender on its own
thread into a bounded 4,096-datagram queue; the timed window is sender + receiver wall clock. 8 runs per
row (`--runs-b 8`; the default is 3). `frames/s` = all frames sequenced (retained or not) per second.

| platform | loss | mean s | sd s | retained msg/s | frames/s | datagrams received | retransmit requests | datagrams resent |
|---|---|---|---|---|---|---|---|---|
| WSL g++ | 0% | 0.2537 | 0.0163 | 219,780 | 31,601,392 | 191,767 | 0.0 | 0.0 |
| WSL g++ | 1% | 0.2526 | 0.0155 | 220,694 | 31,732,752 | 191,767 | 1,909.4 | 1,909.4 |
| WSL g++ | 5% | 0.2520 | 0.0157 | 221,260 | 31,814,186 | 191,767 | 9,544.8 | 9,544.8 |
| WSL g++ | 10% | 0.2539 | 0.0092 | 219,575 | 31,571,882 | 191,767 | 19,112.8 | 19,112.8 |
| WSL g++ | 20% | 0.2597 | 0.0136 | 214,694 | 30,870,055 | 191,767 | 38,321.9 | 38,321.9 |
| MSVC | 0% | 0.2855 | 0.0142 | 195,235 | 28,072,215 | 191,767 | 0.0 | 0.0 |
| MSVC | 1% | 0.2938 | 0.0288 | 189,731 | 27,280,817 | 191,767 | 1,909.4 | 1,909.4 |
| MSVC | 5% | 0.2888 | 0.0134 | 193,036 | 27,755,936 | 191,767 | 9,544.8 | 9,544.8 |
| MSVC | 10% | 0.2917 | 0.0146 | 191,123 | 27,480,884 | 191,767 | 19,112.8 | 19,112.8 |
| MSVC | 20% | 0.2952 | 0.0162 | 188,818 | 27,149,444 | 191,767 | 38,321.9 | 38,321.9 |

Reading:
- On both platforms recovery cost is within noise of the clean run at every loss rate (stream B: g++
  0.252-0.260 s, MSVC 0.286-0.295 s, sd 0.009-0.029 s). The retransmit "round trip" is a mutex-protected queue
  insert on the same machine, so this measures the receiver's reorder/dedupe bookkeeping, not recovery
  latency. The counters grow with loss as expected.
- Request and resent counts are identical on both platforms for the same seeds, which is the point of the
  hand-rolled RNG mapping.
- "datagrams received" is the same 191,767 at every loss rate in B: each lost original is replaced by exactly
  one resent datagram (lost 20% of 191,766 = ~38,400 resent; 153,400 + 38,400 = 191,800). It also includes
  the end-of-session copies.
- Reorder buffer peak was 1 datagram in every lossy row (0 at 0%): a retransmit response is injected at the
  head of the queue, so the gap closes on the next receive. That is a property of this in-memory model, not of
  a network.
- Stream B retained msg/s is low because 99.9% of frames are filtered; frames/s (~31M/s on g++, ~28M/s on
  MSVC) is the meaningful rate there. Stream A is the cleaner "messages through the receiver" figure: ~25-29M
  retained msg/s on g++ and ~18-19M on MSVC, with a callback that only hashes.
- Absolute times move between sessions on this laptop by more than the differences inside a table (the same
  receiver code measured 0.52 s and 0.37 s for clean MSVC stream B in two sweeps about a minute apart; see
  below). Compare rows within one table, not across tables or sessions.

### The first run's MSVC slowdown at 5-20% loss did not reproduce

The first version of this section reported MSVC stream B slowing from 0.3555 s (0%) to 0.56-0.58 s (5-20%), 3
runs per level with the levels run one after another, and called it "not investigated". Re-run on the original
Stage 10 code (before the specification fixes), same machine and MSVC build, 8 runs per level, mean s (sd):

| loss | sequential (original order) | interleaved | interleaved, retransmit client attached at 0% |
|---|---|---|---|
| 0% | 0.3741 (0.0154) | 0.3844 (0.0396) | 0.3848 (0.0523) |
| 1% | 0.3988 (0.0307) | 0.3897 (0.0640) | 0.3686 (0.0481) |
| 5% | 0.3738 (0.0431) | 0.4050 (0.0657) | 0.3778 (0.0527) |
| 10% | 0.3638 (0.0131) | 0.4139 (0.0816) | 0.3692 (0.0392) |
| 20% | 0.3578 (0.0123) | 0.4221 (0.0712) | 0.3709 (0.0626) |

No loss level is slower than 0% beyond noise in any column. The interleaved column drifts up by 0.04 s from
0% to 20%, inside one standard deviation, and the sequential column on the same code drifts the other way. The
0% row used to be the only one without a retransmit client (`bench_feed` attached it only when loss > 0);
attaching it at 0% changes nothing. A 3-run sweep in the original configuration, one to two minutes before
these, measured 0.52-0.60 s at every level with no step. So the whole table moves by up to 40% between sweeps.
The original step was clear within its own sweep (3 runs per level) but did not reproduce on the same code in
8-run sweeps, sequential or interleaved. Its cause was not identified, and there is no evidence that it is a
code effect; a slow stretch of the machine during those nine back-to-back runs would explain it. The columns
come from `bench_feed --runs-b 8`, with `--sequential` for the first and `--client-at-zero` for the third.

### Caveats (must travel with the numbers)
- In-memory FaultyChannel removes kernel socket cost: these are receiver-logic numbers, not network I/O numbers.
- Loopback / in-memory only: no multicast, no real network latency, jitter, MTU effects or ICMP.
- 55,748 retained messages is a small stream; stream A runs in under 4 ms, so per-run timer noise is a visible
  fraction of the run. Stream B is the longer one.
- Recovery latency here is an in-memory queue insert, not an RTT. Do not read "no overhead" as a network claim.
- Do not compare with exchange feed handlers (kernel bypass, FPGA, hardware timestamping).
- One machine, laptop-class CPU, background load; differences under ~10-20% are noise.

### Tests
Stage 10 adds 114 test cases. `core_tests` totals: wsl-gcc-release 290/290 (1 new test needs the
`operator new` counting hook: `MoldReceiverAllocTest.SteadyStateReceiveDecodePathAllocatesNothing`, 0
allocations over the last 40,748 of 55,748 messages, counter verified live in the same test), wsl-gcc-asan
280/280, wsl-gcc-tsan 280/280 (the 10 fewer are the Stage 8/9/10 tests that need the allocation hook,
which sanitizers cannot host; the structural no-reallocation test `ReorderStorageIsPreallocatedAndNeverMoves`
runs everywhere). MSVC Release (MySQL layer on, DB tests not run): 290 run, 289 pass, 1 skipped (the
pre-existing POSIX-only `SharedMemoryTest.ExistingMappingSurvivesCreatorTeardownOnPosixOnly`). TSan and ASan
reported nothing. Wall times (ctest, whole suite): release 123 s, ASan 271 s, TSan 304 s.

After the specification check (2026-12-22): wsl-gcc-release 293/293, wsl-gcc-asan 283/283 (UBSan with
`halt_on_error=1`), wsl-gcc-tsan 283/283, MSVC Release 293 run, 292 pass, 1 skipped (the same POSIX-only test);
TSan, ASan and UBSan reported nothing. Wall times: release 82 s, ASan 154 s, TSan 216 s. Added:
`PartialRetransmitResponseIsFollowedByARequestForTheRest`,
`BadDatagramBehindAGapCountsAsRepeatedOnlyAfterItWasRequested`, `ZeroLengthMessageBlockTakesASequenceNumber`,
`DatagramFromAnotherSessionHalts`, `ControlPacketFromAnotherSessionHalts` (the last two replace the two
session-reset tests); T15 now asserts the `SessionChanged` halt after every session-A message and nothing from
B; the server test asserts one packet per request. Before the fixes, the partial-response test, both session
tests and T15 failed, and with the one-packet server the old receiver also failed T02-T04, T08 and T16 (0 of
300 seeds recovered); all 3 T16b seeds halted (out-of-window), which that test allows. The zero-length test
passed before and after (it pins existing behaviour), and the bad-datagram test was written for the second
fix, so it has no run against the original code.

Breakdown of the 114 cases Stage 10 first added: MoldWire 7, PacketRing 5 (incl. a writer-vs-reader thread
test for the mutex), FaultyChannel 21 (RNG golden values, fixed-seed fault-sequence golden hash, determinism,
each fault type, close/inject/bounded-sender wake-ups, a 3-thread race test), MoldSender 9, RetransmitServer 2,
MoldReceiver 39 (+1 alloc), MessageParser 2 (regression vs `parse_buffer` on the real sample: all 55,748
messages field-for-field identical; allowlist persistence), FeedIntegration 1, FeedMatrix 20 (the 16-row fault
matrix plus T01b, T14b, T14c, an oracle-sensitivity test and a consumer-failure test), FeedProperty 2,
LoopbackSocket 5.

Cross-compiler determinism: the RNG golden values and the fixed-seed fault-sequence hash were recorded on
g++ 13.3 and pass unchanged on MSVC; the 300-seed property run produced the identical outcome distribution
on both.

Property test T16 (300 seeds in release/MSVC, 120 under ASan/TSan; each seed draws its own random fault
configuration, packetization, retransmit availability/loss and receiver window): wrong books = 0 on every
platform. Release/MSVC outcome distribution: 109 matched the baseline (all after retransmit recovery), 191
halted with `GapError` (out-of-window 101, reorder-buffer-full 59, gap-timeout-no-retransmit 17,
retransmit-timeout 8, transport-closed 6). A large share of halts is by design of the random configs
(about a quarter of seeds have no retransmit server; some use a 8-datagram buffer). T16b adds 3 full-sample
seeds (1 under sanitizers) through the threaded path with 4% loss, 3% duplicates, 3% reorder, 1% truncation,
1% corrupt length: all 3 matched, with about 15,100 retransmit requests each (about 24,000 after the
specification fix, one packet per request). The oracle itself is checked by `OracleDetectsASingleDroppedMessage`
(one skipped Add Order must make `compare_books` non-empty).

### What may and may not be claimed
Can: a MoldUDP64 feed handler whose packet layout, heartbeat / end-of-session sequence and request packet
were checked against NASDAQ's v1.00 specification, with sequence tracking, bounded reordering, one-packet
retransmit responses with follow-up requests, and an explicit halt on an unrecoverable gap or a session
change; fault-injection tests over an in-memory transport and loopback UDP; across a randomized property test,
every seed either reproduced the baseline books or halted with an explicit `GapError`; allocation-free
receive->decode path after warmup (asserted with the operator-new counter in the non-sanitizer builds); the
numbers above with their caveats. Must not: "MoldUDP64 compliant" or "a complete MoldUDP64 client" (no
multicast, no UDP request channel, no late join, no request retry); "never skips a message" without "with
intact headers"; tested against a server that starts its response at the requested sequence; "production feed
handler"; "handles the real NASDAQ feed"; network-realistic performance; "formally verified gap recovery";
"TSan validates the socket path" (TSan models the FaultyChannel mutex/condvar and PacketRing mutex; socket
syscalls are opaque to it).

### Deviations from the original design (all deliberate)
- Heartbeat and end-of-session packets carry the NEXT message sequence. The original design ignored the
  end-of-session sequence; ignoring it makes a lost tail undetectable (the receiver would end "cleanly" with
  messages missing), which the property test would have caught. The v1.00 specification says the same (both
  "contain the next expected Sequence Number").
- A datagram from another session halts (`SessionChanged`). The original design reset and carried on, which
  could re-deliver messages into the same books (see the specification check above).
- The in-memory retransmit server answers each request with one stored packet, the one that holds the first
  requested sequence, and the receiver requests the rest (see the specification check above).
- End-of-session is sent 3 times (configurable) so one dropped copy does not strand the receiver. A transport
  that closes before any end-of-session arrives is a `GapError(TransportClosed)`, never a clean finish.
- Framing validation is stricter than `parse_buffer`: before a datagram is delivered or buffered, its blocks
  must tile the payload exactly, match the header count, and each block's length must equal the ITCH 5.0 length
  for its type byte (unknown types rejected). A flipped bit in a length field almost never yields a consistent
  chain, so corrupt datagrams are dropped whole. Consequence: a legitimate frame of an unlisted type would be
  rejected; the real sample passes entirely.
- Retransmit timeouts are logical: "ticks" = `recv()` returns, reset by every sequence advance, no wall clock.
  There is also an idle limit (consecutive `recv()` timeouts) so a silent feed cannot hang the receiver.
- `RetransmitClient::request` returning false (range evicted from the sender ring) halts at once with
  `RetransmitRefused`.
- `FaultyChannel` additions: `inject()` (fault-free, front-of-queue, models a fast retransmit response) and an
  optional queue bound; "reorder" means a packet overtakes up to N queued ones; a duplicate is an identical
  adjacent copy of the (possibly already corrupted) datagram.
- A parse failure is retried once only when a retransmit was actually requested for it, meaning a request
  that starts inside the failed datagram (a one-packet response to an earlier start cannot carry it); a second
  failure after that halts (`ParseFailureRepeated`). A parser exception on an already-validated datagram
  (unreachable) halts immediately, since earlier messages of that datagram were already delivered.
- `WinsockGuard` is reference-counted under a mutex (balanced `WSACleanup`), not a bare `std::once_flag`.
- `MoldSender::send_all` returns the bytes consumed and stops at a trailing partial frame (the real sample ends
  mid-frame); the packet is stored in the ring BEFORE it is sent.
- The request packet (`encode_request_packet`) is encoded and tested but there is no UDP request path: the
  retransmit client is in-memory only.
- The fault matrix and the many-seed property test run on a "compact" stream (every Stock Directory frame plus
  every frame of the 5 target tickers, from the real sample) that parses to exactly the same 55,748 retained
  messages; matrix test 1 and the T16b seeds use the raw 274 MB stream.
- Consumer abort: a Mold source notices a failed consumer only when a message is delivered, and a blocked
  `recv()` is only abandoned after `recv_timeout_ms`; coarser than the file source (documented on
  `MoldReceiver::run`).

## Pipeline throughput with real book work (wider allowlists)

Question: once the book thread has real work, does the two-thread SPSC parser -> book
pipeline (`run_spsc_pipeline`) beat the single-threaded run (`run_single_threaded`) on wall
time? Stage 6 could not answer this. The 5-ticker allowlist passes 46,842 of the sample's
6,680,804 book messages (0.70%) while the parser still walks all 8,015,810 frames; in this
section's fixed5 cell the book-only work is about 8% of the pipeline's wall time (WSL std
book: 0.0041 s of 0.0545 s), so the book thread mostly waits.

**Answer: not at the widest allowlists.** On the three pre-registered WSL cells (two threads
vs one) no cell met the decision rule in either direction. At the full feed the point
estimate leans toward single-threaded (0.967). Pooled top-256 was too noisy on WSL to be
informative. In descriptive cells spsc did meet the rule: WSL std top-5 and pooled
top-5/top-25; MSVC top-5/top-25 for both books and top-100/top-256 for the pooled book only.

### Pre-registration

Method, decision rule, cells and a written prediction are in
`bench/results/scale_preregistration.md`, SHA-256
`c1069890fbfd42830c5970a0034155ce85766cbee1ac59e3bafae363dee3844f`, fixed at
2026-12-22T09:23:11Z, before any main run (the hash still matched after the runs). Raw per-run
CSVs, logs, environment captures and the analysis output are in `bench/results/`;
`bench/scale_analysis.py` recomputes every number below (`python -I bench/scale_analysis.py
--sample data/itch_sample_12302019_100mb.bin --pilot bench/results/wsl_pilot.csv
bench/results/wsl_inv*.csv bench/results/msvc_inv*.csv`).

Pre-registered cells: PRIMARY std book, all symbols, WSL; CO-PRIMARY std top-256 and pooled
top-256, WSL. Everything else (other widths, MSVC, mutex, pinning) is descriptive.

### Method

- Parser change: `MessageParser` takes an explicit ticker set or `all_symbols()`; the default
  is still the 5 tickers, so every existing caller is unchanged.
- Allowlist widths: `fixed5` (the Stage 6 set), top-5, 25, 100, 256 by book-message count in
  this sample (ties by locate), and all 8,890 symbols. Selecting by activity in the same
  sample is deliberate: it maximises book work per symbol.
- Managers: `StdBookManager` (std::map levels, std::list orders, unordered_map index) at every
  width; `BookManager` (pooled, the default) up to top-256 (its guard). Pooled cells are
  END-TO-END replay: each pooled book zero-fills its 3.1 MB order index on first sight, inside
  the timed window. Measured separately on WSL as F(N): 0.039 s for 256 books, 4.6% of the
  single-threaded time (not measured on MSVC). Every pooled book was created before the
  shared pool grew, so none got an enlarged index.
- Every run (oracle, single, spsc, mutex, pilot variants) starts on a fresh, joined thread, so
  single and spsc both run the book on a non-main thread. WSL runs use
  `GLIBC_TUNABLES=glibc.malloc.arena_max=1:glibc.malloc.mmap_threshold=33554432:glibc.malloc.trim_threshold=4294967296`;
  minor page faults were at most 5 per timed run on WSL, both variants, every cell. MSVC has
  no equivalent knob: its runs took up to ~200k page faults each (fresh pages from the
  Windows heap), at matching levels for single and spsc.
- Per cell: one discarded warm-up block, then 10 blocks; within a block the variants run in a
  seeded random order. One process per cell; cell order shuffled per invocation. 3
  invocations per platform; WSL invocation 2 ran after `wsl --shutdown`.
- Guards on every run (abort on failure): oracle equality (6 fields per locate) against an
  untimed StdBookManager run with the same filter; retained count equal to the pre-pass
  count; books created equal to N on exactly the selected locates; truncation flag
  unchanged. Book-message counts matched an independent Python scan
  (`bench/results/scan_itch.py`) for every width.
- Statistic: d = ln(S/T) per block pair (S/T > 1 means spsc is faster). Per invocation: the
  geometric-mean speedup with a t 95% CI over its 10 pairs and an exact sign-flip p. Decision
  rule: "spsc faster" needs every invocation's CI lower bound > 1.0 AND pooled geo-mean >=
  1.05 AND the same median sign in all 3 invocations; mirror rule for "single faster";
  otherwise "no measurable difference". No outlier removal.
- Two summary CIs are reported. The pooled one treats all 30 pairs as independent; the
  invocation means vary more than that assumes, so it is too narrow. The invocation-level CI (t over the 3 invocation means, df = 2) is the more
  conservative one (only 3 clusters, so it is rough too); it was added after the runs and
  does not enter the rule.

**Hardware / toolchain:** AMD Ryzen 7 8840U (8 cores, 16 logical CPUs), 15.3 GB RAM, Windows
11 Home 10.0.26300, Balanced power plan, no pinning. WSL2 Ubuntu 24.04, kernel
6.6.87.2-microsoft-standard-WSL2, glibc 2.39, g++ 13.3.0, `wsl-gcc-release` (-O3), THP
madvise. MSVC 17 (VS 2022) `msvc-release` (/O2). Queue capacity 4096 (the only setting
tested), `sizeof(ItchMessage)` = 64. Same 274,452,074-byte sample, read into memory once,
outside all timers.

### Prediction (written before the main runs, from the pilot)

Pilot medians on WSL (seconds; excluded from the evidence): parse-only P and book-only B.

| cell | P | B | approx ceiling (P+B)/max(P,B) |
|---|---|---|---|
| std fixed5 | 0.053 | 0.004 | 1.08 |
| std top-5 | 0.070 | 0.034 | 1.48 |
| std top-25 | 0.087 | 0.107 | 1.81 |
| std top-100 | 0.103 | 0.248 | 1.42 |
| std top-256 | 0.118 | 0.363 | 1.33 |
| std all | 0.111 | 1.439 | 1.08 |
| pool top-5 | 0.062 | 0.049 | 1.78 |
| pool top-25 | 0.090 | 0.175 | 1.52 |
| pool top-100 | 0.103 | 0.388 | 1.27 |
| pool top-256 | 0.120 | 0.629 | 1.19 |

Predicted: std all "no measurable difference" (single faster possible); std top-256 roughly
0.95-1.20; pooled top-256 roughly 0.95-1.10. All three verdicts came out as predicted.

### Results: pre-registered cells (WSL)

| cell | pooled S/T [iid 95% CI] | invocation-level 95% CI | per-invocation S/T [95% CI] | median S / T wall (s) | verdict |
|---|---|---|---|---|---|
| std, all (PRIMARY) | 0.967 [0.944, 0.989] | [0.895, 1.043] | 0.981 [0.951, 1.012]; 0.933 [0.901, 0.966]; 0.987 [0.932, 1.045] | 1.789 / 1.858 | no measurable difference |
| std, top-256 | 0.978 [0.956, 1.000] | [0.911, 1.049] | 0.961 [0.925, 0.998]; 0.963 [0.938, 0.990]; 1.010 [0.959, 1.065] | 0.517 / 0.533 | no measurable difference |
| pool, top-256 (end-to-end) | 1.048 [0.980, 1.122] | [0.875, 1.256] | 1.095 [0.954, 1.258]; 1.091 [1.029, 1.156]; 0.964 [0.821, 1.131] | 0.847 / 0.815 | no measurable difference (inconclusive) |

What the nulls can and cannot say. The rule cannot declare any speedup under 1.05 by
construction, and the invocation-level CIs for the std cells reach about 0.90-1.05: the
pipeline is not faster by more than about 5% there, and could be up to about 10% slower. The
pooled-t minimum detectable effect (MDE) printed by the script (1.034 / 1.032 / 1.101) ignores the between-invocation
spread and is a lower bound on what was detectable. Pooled top-256 on WSL is too noisy to
rule out anything from about a 12% loss to about a 25% gain; it is inconclusive, not
evidence of no effect.

Pooled top-256 invocation 3: in block 10 the spsc run took 1.615 s and the mutex run 3.108 s
(typical 0.75 s and 1.95 s) while page faults stayed 0 and context switches normal, i.e. a
host-side event invisible to the guest counters. Kept, per the no-outlier rule. Without that
block the point estimate would be about 1.07 (descriptive only).

### Results: descriptive cells

Pooled S/T [iid 95% CI] over 30 pairs, verdict by the same rule; invocation-level CIs for
every cell are in `bench/results/scale_analysis_output.md`.

| width | WSL std | WSL pool | MSVC std | MSVC pool |
|---|---|---|---|---|
| fixed5 | 1.069 [1.044, 1.095] none | 1.093 [1.059, 1.128] none | 0.965 [0.942, 0.988] none | 0.984 [0.964, 1.004] none |
| top-5 | 1.146 [1.114, 1.179] spsc | 1.401 [1.372, 1.432] spsc | 1.081 [1.060, 1.103] spsc | 1.142 [1.121, 1.164] spsc |
| top-25 | 1.065 [1.032, 1.098] none | 1.186 [1.152, 1.222] spsc | 1.303 [1.283, 1.322] spsc | 1.311 [1.299, 1.322] spsc |
| top-100 | 0.991 [0.960, 1.023] none | 1.074 [1.037, 1.112] none | 1.049 [1.035, 1.062] none | 1.143 [1.125, 1.160] spsc |
| top-256 | (pre-registered) | (pre-registered) | 1.035 [1.024, 1.045] none | 1.134 [1.123, 1.145] spsc |
| all | (pre-registered) | - | 1.002 [0.992, 1.011] none | - |

("none" = no measurable difference; "spsc" = spsc faster by the rule.) No cell met "single
faster". No cell was flagged for a single-vs-spsc page-fault difference. On WSL no observed
S/T exceeded its pilot ceiling (there was no MSVC pilot). Every "spsc" cell also has an
invocation-level CI lower bound above 1.0.

Where the bottleneck sits (spsc, median per run): at fixed5 (both books) and with the std
book at top-5 the producer never found the queue full. The pooled book already filled it at
top-5 (WSL: 0.7M full spins per run). From top-25 up every cell sat at the 4096 cap (WSL std
all: 130M full spins per run), i.e. the book thread is the bottleneck.

Why the full feed does not benefit, roughly: on WSL the book side of the pipeline took
1.858 s (median T) against 1.439 s for book-only work in the pilot, about 63 ns per message
over 6.69M messages. That residual lumps together the per-message handoff, cross-core
transfer of each message, clock effects of two busy cores on a laptop part, and run-to-run
drift (the single-threaded medians alone moved between 1.69 and 1.87 s across invocations); the
pilot also ran 17 hours earlier over a contiguous pre-parsed vector. It is a plausibility
check, not a measured handoff cost. The single-threaded run pays S-(P+B) = +0.24 s for
sharing one core between parse and book; the pipeline avoids that and overlaps P, and gives
roughly the same back on the book side. The same residual is about 37 ns (std top-256) and
40 ns (pooled top-256).

Mutex + condvar baseline (pooled only, descriptive): slower than both single and spsc at
every width on both platforms, and the gap grows with width (WSL top-256: mutex 2.20 s,
single 0.85 s, spsc 0.81 s).

CPU cost: spsc used 1.4-2.1x the CPU time of single (both threads spin), e.g. WSL std all
3.68 s CPU vs 1.83 s.

MSVC pooled top-100/top-256: the pooled runs re-fault their 3.1 MB-per-book indexes from the
OS on every run (about 78k page faults per run at top-100 and 199k-203k at top-256, vs about 0 on WSL). That first-touch work sits
on the book thread and is a plausible MSVC-only contributor to the pooled 1.13-1.14x; it is
not a single-vs-spsc confound (the counts match between the two).

Unplanned observation (descriptive, not pre-registered): the pooled book was slower than the
std book on book-only work at every width (top-256: 0.629 vs 0.363 s on WSL), consistent
with Stage 8a's pool_single slowdown. Not investigated here.

### Deviations from the pre-registration

- Machine not fully idle: VS Code windows and a background tray process (about 5-12% of one
  core) stayed open; free RAM was 1.7-3.8 GB of 15.3 GB. Windows memory compression bursts
  followed WSL runs (one sample before WSL invocation 3 showed about 3.5 cores; the run started
  after it settled). Host-side paging of the WSL VM is invisible to the guest's fault
  counters. WSL timings are noisier than MSVC (median coefficient of variation per cell, invocation
  and variant: 0.064 vs 0.025). This
  pushes results toward a null, not toward a false "spsc faster". Host state before each
  invocation: `bench/results/host_state.txt`. OneDrive was shut down for all main runs.
- The pilot ran on a binary built before the feed-handler fixes (94d237a, 9e2f067) landed;
  `bench_pipeline` does not link the feed library, and the parser, pipeline and order-book
  sources are identical between the two, so the measured code was the same.
- The page-fault confound threshold (flag if single and spsc medians differ by > 20% and >
  1,000 faults) was set in the analysis script; the pre-registration only says "within noise".
  No cell comes near it.
- MSVC pinning sensitivity check (descriptive, one invocation of 10 blocks, fixed cell order):
  affinity mask 0x14 = logical CPUs 2 and 4, which `GetLogicalProcessorInformationEx` maps to
  physical cores 1 and 2 (no SMT siblings). Pinned vs unpinned S/T: std all 1.034
  [0.957, 1.118] vs 1.002; std top-256 1.054 [0.995, 1.116] vs 1.035; pool top-256 1.171
  [1.140, 1.202] vs 1.134. Pinning leans the same way; with n = 10 the pinned std CIs include
  1.0. On WSL any pinning would be vCPU pinning (physical placement not verifiable), so none
  was run. Data: `bench/results/msvc_pinned.csv`, `msvc_pinned.log`.

### Correctness

- `core_tests`: 298 pass on wsl-gcc-release; 288 on wsl-gcc-tsan and wsl-gcc-asan (the
  allocation-hook tests are not built under sanitizers); MSVC Release 297 pass, 1 skipped
  (POSIX-only shared-memory test). Includes 5 new `MessageParserFilterTest` cases.
- `bench_pipeline --scale` under TSan (with `setarch -R`) at std all (single, spsc) and pooled
  top-256 (single, spsc, mutex): exit 0, no reports, peak RSS 2.1 GB / 3.2 GB. Same cells
  under ASan/UBSan: exit 0, no reports. This is the first time the SPSC queue and the pool's
  chunk growth ran on 4.6-6.7M real messages under sanitizers. The FlatOrderMap rebuild
  (growth or tombstone) never triggered on this sample (`flatmap_growth` = 0 in every pooled
  run) and remains untested on real data. Log: `bench/results/sanitizer_runs.log`.
- `bench/scale_analysis.py --selftest` passes (known-ratio synthetic data, exact sign-flip p,
  hand-computed invocation-level CI). The bench CLI rejection paths (pooled with all or N > 256, mutex
  with the std book, top:0, N above the 8,890 locates, unknown flag, flags without `--scale`)
  were run by hand: each exits 1 with a message and writes no CSV. Neither they nor the
  analysis error paths (unpaired, duplicate, retained mismatch) have automated tests.

### What may and may not be claimed

May claim:
- With the std book, all 8,890 symbols (6.69M book messages), on WSL, the two-thread SPSC
  pipeline was not measurably faster than single-threaded: pooled S/T 0.967, invocation-level
  95% CI [0.895, 1.043], verdict "no measurable difference" under a pre-registered rule.
- Same for the std book at top-256 on WSL: 0.978, invocation-level CI [0.911, 1.049].

Inconclusive: pooled book at top-256 on WSL (1.048, invocation-level CI [0.875, 1.256]).

Descriptive only (not pre-registered; picked out of 19 descriptive cells, so each needs a
confirmatory run before it becomes a claim). spsc met the rule in these cells (two threads,
1.4-2.1x the CPU): WSL std top-5 1.15, pooled top-5 1.40, pooled top-25 1.19 (std top-25
1.07, not met); MSVC std/pooled top-5 1.08/1.14, top-25 1.30/1.31, pooled top-100 1.14,
pooled top-256 1.13.

May not claim:
- "Nx faster" without manager, width, platform and "two threads".
- That the pipeline is slower at the full feed (the rule's "single faster" was not met).
- Any latency claim, or capacity at live arrival rates (closed-loop replay).
- A pooled steady-state number (pooled cells include book construction).
- A crossover width beyond "the top-N busiest symbols of 2019-12-30, 03:04-09:30 ET".
- The ~63 ns figure as a measured handoff cost.
- Cross-platform comparisons, comparisons with Stage 5, or "scales with cores".

Sample caveats travel with every number: one trading day, 03:04-09:30 ET (pre-market heavy;
the busiest symbols are foreign ADRs and ETFs such as UN, RIO, QQQ), one machine.

Correction to Stage 8a (above): its text says the timed region includes manager
construction. The code builds the manager before the timer; only the first-touch creation of
each book falls inside it.
