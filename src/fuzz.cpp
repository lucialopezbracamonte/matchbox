// Differential fuzzer: MapBook is the executable specification, FlatBook the
// implementation under test. Both receive the identical randomized op stream;
// after every op the emitted trades must be byte-identical, and periodically
// the full book states are compared order-by-order.
//
// The op mix approximates real displayed-book traffic (add/cancel dominate),
// deliberately sprinkles far-away prices to force FlatBook's overflow path,
// and uses a small owner space so self-match prevention fires constantly.
//
// Usage: fuzz [n_ops_per_seed] [n_seeds]
// On mismatch: prints seed + op index + op description, exits 1.

#include "matchbox/checker.hpp"
#include "matchbox/flat_book.hpp"
#include "matchbox/map_book.hpp"

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <tuple>
#include <vector>

using namespace matchbox;

namespace {

struct Rng {   // xorshift128+, deterministic and fast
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

using Dump = std::vector<std::tuple<i64, u64, i64, u32>>;   // px, id, qty, owner

template <typename B>
Dump dump(const B& b) {
    Dump d;
    for (Side s : {Side::Buy, Side::Sell})
        b.for_each_order(s, [&](i64 px, u64 id, i64 qty, u32 owner) {
            d.emplace_back(px, id, qty, owner);
        });
    return d;
}

struct Fail {
    u64 seed;
    u64 op_index;
    std::string what;
};

int run_seed(u64 seed, u64 n_ops) {
    Rng rng(seed);
    MapBook  ref;
    FlatBook fut(12);            // small band (4096 ticks) so overflow is hot
    std::vector<Trade> tr, tf;

    u64 next_id = 1;
    std::vector<u64> ids;        // candidate ids (some already dead; both books
                                 // must agree that dead ids fail identically)

    auto fail = [&](u64 op, const char* what) {
        std::fprintf(stderr,
                     "FUZZ MISMATCH seed=%" PRIu64 " op=%" PRIu64 ": %s\n",
                     seed, op, what);
        std::exit(1);
    };

    for (u64 op = 0; op < n_ops; ++op) {
        tr.clear();
        tf.clear();
        u64 roll = rng.below(100);

        if (roll < 40 || ids.empty()) {                     // add GTC limit
            u64 id = next_id++;
            Side s = rng.below(2) ? Side::Buy : Side::Sell;
            i64 px;
            if (rng.below(200) == 0)                        // far price: overflow path
                px = 10000 + (rng.below(2) ? 1 : -1) * i64(5000 + rng.below(500000));
            else
                px = 10000 + i64(rng.below(200)) - 100;
            if (px <= 0) px = 1;
            i64 qty = 1 + i64(rng.below(500));
            u32 owner = u32(rng.below(4));                  // 0 = no SMP
            ref.add_limit(id, s, px, qty, TIF::GTC, owner, tr);
            fut.add_limit(id, s, px, qty, TIF::GTC, owner, tf);
            ids.push_back(id);
        } else if (roll < 75) {                             // cancel
            u64 id = ids[rng.below(ids.size())];
            bool a = ref.cancel(id);
            bool b = fut.cancel(id);
            if (a != b) fail(op, "cancel result diverged");
        } else if (roll < 83) {                             // reduce
            u64 id = ids[rng.below(ids.size())];
            i64 dec = 1 + i64(rng.below(300));
            bool a = ref.reduce(id, dec);
            bool b = fut.reduce(id, dec);
            if (a != b) fail(op, "reduce result diverged");
        } else if (roll < 89) {                             // replace
            u64 old_id = ids[rng.below(ids.size())];
            u64 new_id = next_id++;
            i64 px = 10000 + i64(rng.below(200)) - 100;
            i64 qty = 1 + i64(rng.below(500));
            bool a = ref.replace(old_id, new_id, px, qty, TIF::GTC, tr);
            bool b = fut.replace(old_id, new_id, px, qty, TIF::GTC, tf);
            if (a != b) fail(op, "replace result diverged");
            if (a) ids.push_back(new_id);
        } else if (roll < 95) {                             // IOC / FOK limit
            u64 id = next_id++;
            Side s = rng.below(2) ? Side::Buy : Side::Sell;
            i64 px = 10000 + i64(rng.below(200)) - 100;
            i64 qty = 1 + i64(rng.below(800));
            TIF tif = rng.below(2) ? TIF::IOC : TIF::FOK;
            u32 owner = u32(rng.below(4));
            ref.add_limit(id, s, px, qty, tif, owner, tr);
            fut.add_limit(id, s, px, qty, tif, owner, tf);
        } else if (roll < 92) {                             // market
            u64 id = next_id++;
            Side s = rng.below(2) ? Side::Buy : Side::Sell;
            i64 qty = 1 + i64(rng.below(800));
            u32 owner = u32(rng.below(4));
            ref.add_market(id, s, qty, owner, tr);
            fut.add_market(id, s, qty, owner, tf);
        } else if (roll < 97) {                             // insert_resting
            // mechanical (feed-reconstruction) insert: place strictly inside
            // the spread so it can't create a crossed book, which the
            // invariant checker would (rightly) reject in trading mode
            auto bb = ref.best_bid();
            auto ba = ref.best_ask();
            if (bb && ba && *ba - *bb >= 2) {
                u64 id = next_id++;
                i64 px = *bb + 1 + i64(rng.below(u64(*ba - *bb - 1)));
                Side s = rng.below(2) ? Side::Buy : Side::Sell;
                i64 qty = 1 + i64(rng.below(500));
                u32 owner = u32(rng.below(4));
                ref.insert_resting(id, s, px, qty, owner);
                fut.insert_resting(id, s, px, qty, owner);
                ids.push_back(id);
            }
        } else {                                            // replace_resting
            auto bb = ref.best_bid();
            auto ba = ref.best_ask();
            if (!ids.empty() && bb && ba && *ba - *bb >= 2) {
                u64 old_id = ids[rng.below(ids.size())];
                u64 new_id = next_id++;
                i64 px = *bb + 1 + i64(rng.below(u64(*ba - *bb - 1)));
                i64 qty = 1 + i64(rng.below(500));
                bool a = ref.replace_resting(old_id, new_id, px, qty);
                bool b = fut.replace_resting(old_id, new_id, px, qty);
                if (a != b) fail(op, "replace_resting result diverged");
                if (a) ids.push_back(new_id);
            }
        }

        if (tr != tf) fail(op, "trade streams diverged");

        if (op % 8192 == 0) {
            check_invariants(ref, "fuzz ref");
            check_invariants(fut, "fuzz fut");
            if (dump(ref) != dump(fut)) fail(op, "book states diverged");
            if (ref.order_count() != fut.order_count())
                fail(op, "order counts diverged");
            // depth_at must agree around the touch on both sides
            auto bb = ref.best_bid();
            auto ba = ref.best_ask();
            for (i64 d = -2; d <= 2; ++d) {
                if (bb && ref.depth_at(Side::Buy, *bb + d) !=
                              fut.depth_at(Side::Buy, *bb + d))
                    fail(op, "bid depth_at diverged");
                if (ba && ref.depth_at(Side::Sell, *ba + d) !=
                              fut.depth_at(Side::Sell, *ba + d))
                    fail(op, "ask depth_at diverged");
            }
            // prune the dead-id list so cancels keep hitting live orders
            if (ids.size() > 20000) {
                Dump d = dump(ref);
                ids.clear();
                for (auto& [px, id, qty, owner] : d) ids.push_back(id);
            }
        }
    }

    // final deep compare
    if (dump(ref) != dump(fut)) fail(n_ops, "final book states diverged");
    check_invariants(ref, "fuzz ref final");
    check_invariants(fut, "fuzz fut final");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    u64 n_ops = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1000000;
    u64 n_seeds = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 4;
    for (u64 seed = 1; seed <= n_seeds; ++seed) {
        run_seed(seed, n_ops);
        std::printf("seed %" PRIu64 ": %" PRIu64 " ops, books identical\n",
                    seed, n_ops);
    }
    std::printf("differential fuzz PASSED: %" PRIu64 " seeds x %" PRIu64
                " ops\n", n_seeds, n_ops);
    return 0;
}
