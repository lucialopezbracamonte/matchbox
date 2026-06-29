// Avellaneda-Stoikov market maker running as a client of FlatBook.
//
// The quoter runs against simulated order flow inside the engine:
//
//   reservation price  r = mid - q * gamma * sigma^2
//   half-spread        d = gamma * sigma^2 / 2 + (1/gamma) * ln(1 + gamma/kappa)
//
// i.e. the stationary (infinite-horizon) simplification of Avellaneda &
// Stoikov (2008): inventory q pushes quotes away from the side that would
// grow it; sigma is estimated online (EWMA of mid changes); kappa is the
// fill-intensity parameter.
//
// The simulated flow: noise traders add/cancel passive orders around a
// slowly random-walking reference price and occasionally send market
// orders. The reference walk makes inventory genuinely risky (adverse
// selection): a marked-out position loses when the reference moves away.
//
// The experiment: sweep gamma (risk aversion) and watch
// the inventory/PnL trade-off -- higher gamma = tighter inventory control,
// lower PnL variance, and lower mean PnL (spread capture sacrificed).
//
// Output: results/mm_sim.csv (sampled paths per gamma) + summary on stdout.

#include "matchbox/flat_book.hpp"

#include <cmath>
#include <cstdio>
#include <deque>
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

constexpr u32 kMM = 1;          // the market maker's owner id
constexpr i64 kRef0 = 10000;

struct MMState {
    u64 bid_id = 0, ask_id = 0;         // live quote ids (0 = none)
    i64 bid_px = 0, ask_px = 0;
    u64 bid_placed_ev = 0, ask_placed_ev = 0;
    i64 bid_ahead = 0, ask_ahead = 0;   // shares ahead at placement
    i64 inventory = 0;
    double cash = 0;
    // stats
    u64 quotes = 0, fills = 0;
    double sum_queue_ahead_at_fill = 0, sum_events_to_fill = 0;
};

struct Config {
    double gamma;
    double kappa = 0.5;
    i64 quote_size = 20;
    i64 inv_cap = 200;
    u64 requote_every = 20;
    u64 n_events = 2000000;
};

void run_gamma(const Config& cfg, std::FILE* csv) {
    Rng rng(42);
    FlatBook book(14);
    std::vector<Trade> tr;
    tr.reserve(16);

    // Disjoint id spaces. The books assume externally-unique order ids (they
    // assert it in debug builds only), so overlapping ranges would silently
    // corrupt cancel/fill attribution in release builds.
    u64 next_id = u64{1} << 32;         // noise ids
    u64 next_mm_id = 1;                 // MM ids: 1 .. ~400k, far below 2^32
    std::vector<u64> noise_live;
    noise_live.reserve(4096);

    i64 ref = kRef0;                    // noise traders' reference price
    MMState mm;
    double sigma2 = 1.0;                // EWMA of squared mid changes
    double prev_mid = kRef0;

    auto mid_px = [&]() -> double {
        auto bb = book.best_bid();
        auto ba = book.best_ask();
        if (bb && ba) return 0.5 * (double(*bb) + double(*ba));
        return double(ref);
    };

    // apply any fills the MM's resting quotes just received
    auto absorb_fills = [&](const std::vector<Trade>& trades, u64 ev) {
        for (const Trade& t : trades) {
            if (mm.bid_id && t.maker_id == mm.bid_id) {
                mm.cash -= double(t.price) * double(t.qty);
                mm.inventory += t.qty;
                mm.fills++;
                mm.sum_queue_ahead_at_fill += double(mm.bid_ahead);
                mm.sum_events_to_fill += double(ev - mm.bid_placed_ev);
            }
            if (mm.ask_id && t.maker_id == mm.ask_id) {
                mm.cash += double(t.price) * double(t.qty);
                mm.inventory -= t.qty;
                mm.fills++;
                mm.sum_queue_ahead_at_fill += double(mm.ask_ahead);
                mm.sum_events_to_fill += double(ev - mm.ask_placed_ev);
            }
        }
    };

    // fills where the MM was the AGGRESSOR (its fresh quote crossed a stale
    // noise order at placement) -- maker-side accounting above won't see these
    auto absorb_taker_fills = [&](const std::vector<Trade>& trades, u64 id,
                                  Side side) {
        for (const Trade& t : trades) {
            if (t.taker_id != id) continue;
            if (side == Side::Buy) {
                mm.cash -= double(t.price) * double(t.qty);
                mm.inventory += t.qty;
            } else {
                mm.cash += double(t.price) * double(t.qty);
                mm.inventory -= t.qty;
            }
            mm.fills++;
        }
    };

    for (u64 ev = 0; ev < cfg.n_events; ++ev) {
        // ---- reference price random walk (adverse-selection source) ----
        if (rng.below(200) == 0) ref += rng.below(2) ? 1 : -1;

        // ---- noise flow ----
        u64 roll = rng.below(100);
        tr.clear();
        if (roll < 50 || noise_live.empty()) {
            Side s = rng.below(2) ? Side::Buy : Side::Sell;
            i64 off = 1 + i64(rng.below(12));
            i64 px = (s == Side::Buy) ? ref - off : ref + off;
            u64 id = next_id++;
            book.add_limit(id, s, px, 10 + i64(rng.below(190)), TIF::GTC,
                           kNoOwner, tr);
            noise_live.push_back(id);
        } else if (roll < 95) {
            std::size_t k = rng.below(noise_live.size());
            book.cancel(noise_live[k]);
            noise_live[k] = noise_live.back();
            noise_live.pop_back();
        } else {
            Side s = rng.below(2) ? Side::Buy : Side::Sell;
            book.add_market(next_id++, s, 10 + i64(rng.below(390)), kNoOwner, tr);
        }
        absorb_fills(tr, ev);

        // ---- MM requote ----
        if (ev % cfg.requote_every == 0) {
            double mid = mid_px();
            double dm = mid - prev_mid;
            sigma2 = 0.999 * sigma2 + 0.001 * dm * dm;
            prev_mid = mid;

            // pull stale quotes
            if (mm.bid_id) { book.cancel(mm.bid_id); mm.bid_id = 0; }
            if (mm.ask_id) { book.cancel(mm.ask_id); mm.ask_id = 0; }

            double g = cfg.gamma;
            double r = mid - double(mm.inventory) * g * sigma2;
            double d = g * sigma2 / 2.0 +
                       (1.0 / g) * std::log(1.0 + g / cfg.kappa);
            i64 bid = i64(std::floor(r - d));
            i64 ask = i64(std::ceil(r + d));
            if (ask <= bid) ask = bid + 1;

            if (mm.inventory < cfg.inv_cap && bid > 0) {
                mm.bid_id = next_mm_id++;
                mm.bid_px = bid;
                mm.bid_ahead = book.depth_at(Side::Buy, bid);
                mm.bid_placed_ev = ev;
                tr.clear();
                book.add_limit(mm.bid_id, Side::Buy, bid, cfg.quote_size,
                               TIF::GTC, kMM, tr);
                absorb_taker_fills(tr, mm.bid_id, Side::Buy);
                mm.quotes++;
            }
            if (mm.inventory > -cfg.inv_cap) {
                mm.ask_id = next_mm_id++;
                mm.ask_px = ask;
                mm.ask_ahead = book.depth_at(Side::Sell, ask);
                mm.ask_placed_ev = ev;
                tr.clear();
                book.add_limit(mm.ask_id, Side::Sell, ask, cfg.quote_size,
                               TIF::GTC, kMM, tr);
                absorb_taker_fills(tr, mm.ask_id, Side::Sell);
                mm.quotes++;
            }
        }

        // ---- sample the path ----
        if (ev % 10000 == 0) {
            double pnl = mm.cash + double(mm.inventory) * mid_px();
            std::fprintf(csv, "%.4f,%llu,%lld,%.1f\n", cfg.gamma,
                         (unsigned long long)ev, (long long)mm.inventory, pnl);
        }
    }

    double final_pnl = mm.cash + double(mm.inventory) * mid_px();
    std::printf("gamma=%.4f  quotes=%llu fills=%llu fill_rate=%.3f  "
                "final_pnl=%.0f  final_inv=%lld  "
                "avg_queue_ahead=%.0f  avg_events_to_fill=%.0f\n",
                cfg.gamma, (unsigned long long)mm.quotes,
                (unsigned long long)mm.fills,
                mm.quotes ? double(mm.fills) / double(mm.quotes) : 0.0,
                final_pnl, (long long)mm.inventory,
                mm.fills ? mm.sum_queue_ahead_at_fill / double(mm.fills) : 0.0,
                mm.fills ? mm.sum_events_to_fill / double(mm.fills) : 0.0);
}

} // namespace

int main() {
    std::FILE* csv = std::fopen("results/mm_sim.csv", "w");
    if (!csv) { std::fprintf(stderr, "cannot open results/mm_sim.csv\n"); return 1; }
    std::fprintf(csv, "gamma,event,inventory,pnl\n");
    for (double g : {0.002, 0.01, 0.05}) {
        Config cfg;
        cfg.gamma = g;
        run_gamma(cfg, csv);
    }
    std::fclose(csv);
    return 0;
}
