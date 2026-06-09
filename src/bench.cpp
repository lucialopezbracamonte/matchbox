// Latency benchmarks: MapBook vs FlatBook on identical, pre-materialized op
// streams.
//
// Methodology (also documented in the README):
//   * The op stream for each workload is generated once, deterministically,
//     before timing starts -- both books do exactly the same work, and RNG
//     cost never pollutes the measurement.
//   * Ops are timed in batches of 32: steady_clock on Apple silicon ticks at
//     ~41ns, comparable to a single book operation, so single-op timestamps
//     would mostly measure the clock. Batching amortizes timer overhead to
//     ~1ns/op at the cost of mildly smoothing the extreme tail (a batch mean
//     dilutes one slow op with 31 fast ones). Reported percentiles are
//     therefore percentiles of batch means.
//   * 10% warmup ops run untimed first (page faults, pool growth, branch
//     predictor warmup).
//   * Workload mix mirrors the measured 2020-01-30 ITCH message mix for the
//     book-shaping ops: ~44% adds, ~43% deletes, ~9% replaces, executions a
//     few percent.
//
// Output: summary CSV on stdout; per-batch samples in results/bench_samples.csv.

#include "matchbox/flat_book.hpp"
#include "matchbox/map_book.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace matchbox;

namespace {

struct Rng {
    u64 s0, s1;
    explicit Rng(u64 seed) {
        auto sm = [](u64& x) {
            x += 0x9e3779b97f4a7c15ULL;
            u64 z = x;
            z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
            z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
            return z ^ (z >> 31);
        };
        u64 x = seed;
        s0 = sm(x);
        s1 = sm(x);
    }
    u64 next() {
        u64 a = s0, b = s1;
        s0 = b;
        a ^= a << 23;
        s1 = a ^ b ^ (a >> 18) ^ (b >> 5);
        return s1 + b;
    }
    u64 below(u64 n) { return next() % n; }
};

enum class OpKind : u8 { AddGTC, AddIOC, Cancel, Reduce, Replace };

struct Op {
    OpKind kind;
    u64 id, id2;      // id2 = new id for replace
    Side side;
    i64 px, qty;
};

constexpr i64 kMid = 10000;

// Generate `warm` resting orders, then `n` steady-state ops.
// `taker_pct`: share of ops that are marketable IOC (crossing) orders.
std::vector<Op> gen_stream(u64 seed, std::size_t warm, std::size_t n,
                            unsigned add_pct, unsigned cancel_pct,
                            unsigned reduce_pct, unsigned replace_pct,
                            unsigned taker_pct) {
    Rng rng(seed);
    std::vector<Op> ops;
    ops.reserve(warm + n);
    std::vector<u64> live;
    live.reserve(warm + 1024);
    u64 next_id = 1;

    auto add = [&](bool warmup) {
        Side s = rng.below(2) ? Side::Buy : Side::Sell;
        // passive prices: away from the touch so warm adds never cross
        i64 off = 1 + i64(rng.below(64));
        i64 px = (s == Side::Buy) ? kMid - off : kMid + off;
        u64 id = next_id++;
        ops.push_back({OpKind::AddGTC, id, 0, s, px, 1 + i64(rng.below(200))});
        live.push_back(id);
        (void)warmup;
    };

    for (std::size_t i = 0; i < warm; ++i) add(true);

    unsigned c_add = add_pct;
    unsigned c_cancel = c_add + cancel_pct;
    unsigned c_reduce = c_cancel + reduce_pct;
    unsigned c_replace = c_reduce + replace_pct;
    unsigned c_taker = c_replace + taker_pct;

    for (std::size_t i = 0; i < n; ++i) {
        u64 roll = rng.below(100);
        if (roll < c_add || live.empty()) {
            add(false);
        } else if (roll < c_cancel) {
            std::size_t k = rng.below(live.size());
            ops.push_back({OpKind::Cancel, live[k], 0, Side::Buy, 0, 0});
            live[k] = live.back();
            live.pop_back();
        } else if (roll < c_reduce) {
            u64 id = live[rng.below(live.size())];
            ops.push_back({OpKind::Reduce, id, 0, Side::Buy, 0,
                           1 + i64(rng.below(100))});
        } else if (roll < c_replace) {
            std::size_t k = rng.below(live.size());
            u64 old_id = live[k];
            u64 new_id = next_id++;
            Side s = rng.below(2) ? Side::Buy : Side::Sell;
            i64 off = 1 + i64(rng.below(64));
            i64 px = (s == Side::Buy) ? kMid - off : kMid + off;
            ops.push_back({OpKind::Replace, old_id, new_id, s, px,
                           1 + i64(rng.below(200))});
            live[k] = new_id;
        } else if (roll < c_taker) {
            Side s = rng.below(2) ? Side::Buy : Side::Sell;   // aggressor
            i64 px = (s == Side::Buy) ? kMid + 4 : kMid - 4;  // crosses touch
            ops.push_back({OpKind::AddIOC, next_id++, 0, s, px,
                           50 + i64(rng.below(400))});
        } else {
            add(false);
        }
    }
    return ops;
}

template <typename B>
void apply(B& b, const Op& op, std::vector<Trade>& out) {
    switch (op.kind) {
    case OpKind::AddGTC:
        b.add_limit(op.id, op.side, op.px, op.qty, TIF::GTC, kNoOwner, out);
        break;
    case OpKind::AddIOC:
        out.clear();
        b.add_limit(op.id, op.side, op.px, op.qty, TIF::IOC, kNoOwner, out);
        break;
    case OpKind::Cancel:
        b.cancel(op.id);
        break;
    case OpKind::Reduce:
        b.reduce(op.id, op.qty);
        break;
    case OpKind::Replace:
        out.clear();
        b.replace(op.id, op.id2, op.px, op.qty, TIF::GTC, out);
        break;
    }
}

struct Result {
    double ops_per_sec;
    double p50, p90, p99, p999, max;
};

inline u64 now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

template <typename B>
Result run(B& book, const std::vector<Op>& ops, std::size_t warm,
           std::FILE* samples, const char* workload, const char* impl) {
    std::vector<Trade> out;
    out.reserve(64);

    for (std::size_t i = 0; i < warm; ++i) apply(book, ops[i], out);

    constexpr std::size_t kBatch = 32;
    std::size_t n = ops.size() - warm;
    std::vector<double> batch_ns;
    batch_ns.reserve(n / kBatch + 1);

    u64 t_start = now_ns();
    std::size_t i = warm;
    while (i + kBatch <= ops.size()) {
        u64 t0 = now_ns();
        for (std::size_t k = 0; k < kBatch; ++k) apply(book, ops[i + k], out);
        u64 t1 = now_ns();
        batch_ns.push_back(double(t1 - t0) / kBatch);
        i += kBatch;
    }
    u64 t_end = now_ns();

    for (double v : batch_ns)
        std::fprintf(samples, "%s,%s,%.2f\n", workload, impl, v);

    std::sort(batch_ns.begin(), batch_ns.end());
    auto pct = [&](double p) {
        return batch_ns[std::size_t(p * (batch_ns.size() - 1))];
    };
    double secs = double(t_end - t_start) / 1e9;
    return {double(i - warm) / secs, pct(0.50), pct(0.90), pct(0.99),
            pct(0.999), batch_ns.back()};
}

void bench_workload(const char* name, u64 seed, std::size_t warm,
                    std::size_t n, unsigned add, unsigned cancel,
                    unsigned reduce, unsigned replace, unsigned taker,
                    std::FILE* samples) {
    auto ops = gen_stream(seed, warm, n, add, cancel, reduce, replace, taker);
    {
        MapBook b;
        Result r = run(b, ops, warm, samples, name, "MapBook");
        std::printf("%s,MapBook,%zu,%zu,%.0f,%.1f,%.1f,%.1f,%.1f,%.1f\n", name,
                    warm, n, r.ops_per_sec, r.p50, r.p90, r.p99, r.p999, r.max);
    }
    {
        FlatBook b(12);
        Result r = run(b, ops, warm, samples, name, "FlatBook");
        std::printf("%s,FlatBook,%zu,%zu,%.0f,%.1f,%.1f,%.1f,%.1f,%.1f\n", name,
                    warm, n, r.ops_per_sec, r.p50, r.p90, r.p99, r.p999, r.max);
    }
    std::fflush(stdout);
}

} // namespace

int main() {
    std::FILE* samples = std::fopen("results/bench_samples.csv", "w");
    if (!samples) {
        std::fprintf(stderr, "cannot open results/bench_samples.csv\n");
        return 1;
    }
    std::fprintf(samples, "workload,impl,ns_per_op\n");
    std::printf("workload,impl,warm_orders,ops,ops_per_sec,p50_ns,p90_ns,"
                "p99_ns,p999_ns,max_ns\n");

    // add/cancel churn at two book depths -- the dominant real-flow pattern
    bench_workload("churn_10k", 1, 10000, 5000000, 50, 50, 0, 0, 0, samples);
    bench_workload("churn_100k", 2, 100000, 5000000, 50, 50, 0, 0, 0, samples);

    // measured ITCH mix (adds/deletes/replaces/reduces + a few % takers)
    bench_workload("itch_mix", 3, 50000, 5000000, 44, 43, 3, 8, 2, samples);

    // matching-heavy: every 5th op is a crossing IOC sweeping the touch
    bench_workload("match_heavy", 4, 20000, 2000000, 60, 20, 0, 0, 20, samples);

    std::fclose(samples);
    return 0;
}
