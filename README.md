# matchbox

A dependency-free C++20 limit order book / matching engine. Two
implementations of the same price-time-priority book sit behind one API: a
straightforward `std::map` reference book, and an optimized flat-array book
that runs 2-4x faster. The reference book exists so the fast one can be
checked against it: the two are differential-fuzzed against each other, and the
optimized book is also validated by replaying a full day of real NASDAQ
order flow.

```
423,285,709 ITCH messages (12.95 GB) replayed in 19.4 s  ->  21.8M msgs/s
0 unresolved order references, 0 crossed books during continuous trading
160M differential-fuzz ops: both books byte-identical
```

## Design

- **`MapBook`** ([include/matchbox/map_book.hpp](include/matchbox/map_book.hpp)) is
  the textbook design: `std::map` price levels, `std::list` FIFO queues,
  `std::unordered_map` id lookup. Started as my earlier `lob_engine` project;
  matchbox extends it to full exchange semantics and keeps it as the
  executable spec and benchmark baseline.
- **`FlatBook`** ([include/matchbox/flat_book.hpp](include/matchbox/flat_book.hpp)) is
  the optimized engine. A contiguous banded array of price levels (level
  lookup is `px - base` arithmetic), a per-level occupancy bitmap scanned
  with `ctz`/`clz` to find the next best level, intrusive FIFO queues over a
  pooled node vector so the hot path never allocates, an open-addressing id
  table with backward-shift deletion, and a `std::map` overflow for prices
  outside the band. The overflow path matters: real feeds carry $0.01 and
  $199k placeholder orders, and correctness can't depend on a band guess.

Semantics covered by both books: price priority then strict FIFO, partial
fills, trades printing at the maker's price, GTC/IOC/FOK, market orders,
reduce-keeps-priority vs. replace-loses-it, and self-match prevention with a
cancel-resting policy.

## Correctness

Three layers of testing:

1. **Semantic unit tests** ([tests/test_book.cpp](tests/test_book.cpp)),
   templated over the book type so both implementations pass the same suite.
   Debug builds re-check structural invariants (sorted levels, never crossed,
   conserved order counts, no duplicate ids) after every operation.
2. **Differential fuzzing** ([src/fuzz.cpp](src/fuzz.cpp)). Both books consume
   the same seeded random op stream (adds, cancels, reduces, replaces,
   IOC/FOK, market orders, self-match-prevention owners, far prices that
   force the overflow path) and must produce identical trade streams and
   book states. 160M ops across 16 seeds, plus 4M under ASan+UBSan. Any
   divergence is a bug in one of them.
3. **A real exchange day** ([src/replay.cpp](src/replay.cpp)). A streaming
   zlib reader and binary ITCH 5.0 parser
   ([include/matchbox/itch.hpp](include/matchbox/itch.hpp)) replay NASDAQ's
   full 2020-01-30 TotalView feed. The feed itself acts as the oracle: every
   execution, cancel, delete, and replace must resolve against a tracked live
   order with sufficient shares, and the reconstructed book must never cross
   during continuous trading. Zero violations across 9.25M events on
   AAPL/MSFT/TSLA/SPY, all books drain to exactly zero live orders at end of
   feed, and hourly top-of-book checkpoints match the public record (AAPL
   ~$320-323; TSLA ~$640, the day after Q4-2019 earnings).

## Performance

Apple M3 Pro, `-O3`, single-threaded, identical pre-materialized op streams
for both books. Timing is batch-of-32 because the ~41ns clock granularity is
close to a single book op, so percentiles below are over batch means. The
`itch_mix` workload uses the message-type ratios measured from the replayed
day.

| workload | MapBook p50 / p99 | FlatBook p50 / p99 | speedup |
|---|---|---|---|
| add/cancel churn, 10k resting | 87 / 159 ns | 44 / 66 ns | 2.0x |
| add/cancel churn, 100k resting | 156 / 458 ns | 39 / 79 ns | 4.4x |
| measured ITCH mix | 116 / 267 ns | 42 / 69 ns | 3.0x |
| matching-heavy (20% crossing IOC) | 135 / 335 ns | 64 / 188 ns | 2.0x |

![latency distributions](results/bench_hist.png)

The interesting result is the depth sweep. MapBook gets slower as the book
deepens (bigger tree, more pointer-chasing cache misses; p99.9 hits 6.3us at
100k resting orders). FlatBook is depth-insensitive (39ns median at 100k
orders, slightly faster than at 10k) because the banded level array stays
cache-resident and the bitmap scan replaces tree iteration.

These are not production HFT numbers: this is macOS with no core isolation,
no IRQ tuning, and a wall-clock timer. The claim is the relative effect of
data-structure design under identical conditions, not an absolute latency
record.

## Market-making simulation

[src/mm_sim.cpp](src/mm_sim.cpp) runs an Avellaneda-Stoikov quoter as a client
of the engine, against simulated noise flow around a random-walking reference
price.
Sweeping the risk-aversion parameter gamma reproduces the expected trade-off,
measured end-to-end through the matching engine:

| gamma | fills | final PnL | mean \|inventory\| | max \|inventory\| | % time beyond 150 |
|---|---|---|---|---|---|
| 0.002 | 9.5k | 270k ticks | 81 | 219 | 19.5% |
| 0.01 | 10.3k | 244k ticks | 64 | 218 | 12.5% |
| 0.05 | 13.2k | 150k ticks | 28 | 113 | 0% |

![gamma sweep](results/mm_sim.png)

Higher gamma buys inventory control and pays for it in expected PnL. Fill count
rises with gamma because the optimal spread tightens. PnL is positive across the
board only because the simulated flow has no informed traders; the trade-off
between rows is the result, not the level.

## Building and running

```
include/matchbox/   types, map_book, flat_book, checker, itch parser
src/                fuzz.cpp, replay.cpp, bench.cpp, mm_sim.cpp
tests/              templated semantic suite
analysis/           benchmark and simulation plots (matplotlib)
results/            reports, CSVs, plots

make test           # semantic suite, both books, ASan+UBSan
make fuzz           # 4M differential ops under sanitizers
make fuzz-long      # 160M differential ops at release speed
make bench          # latency benchmarks -> results/bench.csv
make replay         # needs data/01302020.NASDAQ_ITCH50.gz
                    #   (free from emi.nasdaq.com/ITCH/, ~5.6 GB)
make mm             # market-maker simulation -> results/mm_sim.csv
python3 analysis/plots.py && python3 analysis/mm_plots.py
```

No external dependencies (zlib ships with macOS and is linked only by the
replay tool). Fuzz seeds, benchmark streams, and simulation runs are all
deterministic.

## References

- NASDAQ TotalView-ITCH 5.0 specification (Nasdaq, 2014)
- M. Avellaneda & S. Stoikov, *High-frequency trading in a limit order book*,
  Quantitative Finance 8(3), 2008
- Backward-shift deletion: D. Knuth, TAOCP vol. 3, section 6.4 (open addressing)
