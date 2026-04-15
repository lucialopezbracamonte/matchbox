// Semantic tests for the matching rules. Written as a template over the book
// type so the exact same suite runs against every implementation -- when
// FlatBook lands (M2), it must pass this file unchanged.

#include "harness.hpp"
#include "matchbox/checker.hpp"
#include "matchbox/flat_book.hpp"
#include "matchbox/map_book.hpp"

#include <algorithm>
#include <random>
#include <vector>

using namespace matchbox;

namespace {

template <typename B>
std::vector<Trade> lim(B& b, u64 id, Side s, i64 px, i64 qty,
                        TIF tif = TIF::GTC, u32 owner = kNoOwner) {
    std::vector<Trade> out;
    b.add_limit(id, s, px, qty, tif, owner, out);
    check_invariants(b, "after add_limit");
    return out;
}

template <typename B>
std::vector<Trade> mkt(B& b, u64 id, Side s, i64 qty, u32 owner = kNoOwner) {
    std::vector<Trade> out;
    b.add_market(id, s, qty, owner, out);
    check_invariants(b, "after add_market");
    return out;
}

template <typename B>
i64 total(const std::vector<Trade>& ts) {
    i64 q = 0;
    for (auto& t : ts) q += t.qty;
    return q;
}

// ---- the actual semantics, templated ------------------------------------

template <typename B>
void fifo_priority_within_level() {
    B b;
    lim(b, 1, Side::Buy, 100, 5);
    lim(b, 2, Side::Buy, 100, 5);
    auto ts = mkt(b, 3, Side::Sell, 5);
    CHECK_EQ(ts.size(), 1u);
    CHECK_EQ(ts[0].maker_id, 1u);   // first in, first filled
    CHECK_EQ(ts[0].price, 100);
}

template <typename B>
void price_priority_across_levels() {
    B b;
    lim(b, 1, Side::Buy, 99, 5);
    lim(b, 2, Side::Buy, 101, 5);   // better bid, arrived later
    auto ts = mkt(b, 3, Side::Sell, 5);
    CHECK_EQ(ts[0].maker_id, 2u);
    CHECK_EQ(ts[0].price, 101);
}

template <typename B>
void partial_fill_leaves_remainder() {
    B b;
    lim(b, 1, Side::Sell, 105, 10);
    auto ts = lim(b, 2, Side::Buy, 105, 4);
    CHECK_EQ(total<B>(ts), 4);
    CHECK_EQ(b.order_count(), 1u);          // 6 shares still resting
    auto ts2 = lim(b, 3, Side::Buy, 105, 6);
    CHECK_EQ(total<B>(ts2), 6);
    CHECK_EQ(b.order_count(), 0u);
}

template <typename B>
void taker_gets_price_improvement() {
    B b;
    lim(b, 1, Side::Sell, 100, 5);
    auto ts = lim(b, 2, Side::Buy, 103, 5);  // willing to pay 103
    CHECK_EQ(ts[0].price, 100);              // executes at resting price
}

template <typename B>
void limit_sweeps_then_rests() {
    B b;
    lim(b, 1, Side::Sell, 100, 3);
    lim(b, 2, Side::Sell, 101, 3);
    lim(b, 3, Side::Sell, 104, 3);           // beyond the taker's limit
    auto ts = lim(b, 4, Side::Buy, 102, 10);
    CHECK_EQ(total<B>(ts), 6);               // filled 100s and 101s only
    CHECK_EQ(*b.best_bid(), 102);            // remainder (4) rests at 102
    CHECK_EQ(*b.best_ask(), 104);
}

template <typename B>
void ioc_remainder_dies() {
    B b;
    lim(b, 1, Side::Sell, 100, 3);
    auto ts = lim(b, 2, Side::Buy, 100, 10, TIF::IOC);
    CHECK_EQ(total<B>(ts), 3);
    CHECK(!b.best_bid());                    // nothing rested
    CHECK_EQ(b.order_count(), 0u);
}

template <typename B>
void fok_all_or_nothing() {
    B b;
    lim(b, 1, Side::Sell, 100, 3);
    lim(b, 2, Side::Sell, 101, 3);

    auto fail = lim(b, 3, Side::Buy, 101, 7, TIF::FOK);   // only 6 available
    CHECK_EQ(fail.size(), 0u);
    CHECK_EQ(b.order_count(), 2u);           // book untouched

    auto ok = lim(b, 4, Side::Buy, 101, 6, TIF::FOK);     // exactly enough
    CHECK_EQ(total<B>(ok), 6);
    CHECK_EQ(b.order_count(), 0u);
}

template <typename B>
void market_sweeps_multiple_levels() {
    B b;
    lim(b, 1, Side::Buy, 100, 2);
    lim(b, 2, Side::Buy, 99, 2);
    lim(b, 3, Side::Buy, 98, 2);
    auto ts = mkt(b, 4, Side::Sell, 5);
    CHECK_EQ(total<B>(ts), 5);
    CHECK_EQ(ts.size(), 3u);
    CHECK_EQ(*b.best_bid(), 98);             // 1 share left on the last level
}

template <typename B>
void market_remainder_evaporates() {
    B b;
    lim(b, 1, Side::Buy, 100, 2);
    auto ts = mkt(b, 2, Side::Sell, 10);
    CHECK_EQ(total<B>(ts), 2);
    CHECK_EQ(b.order_count(), 0u);
    CHECK(!b.best_bid() && !b.best_ask());
}

template <typename B>
void cancel_each_queue_position() {
    for (int victim = 1; victim <= 3; ++victim) {
        B b;
        lim(b, 1, Side::Buy, 100, 1);
        lim(b, 2, Side::Buy, 100, 2);
        lim(b, 3, Side::Buy, 100, 3);
        CHECK(b.cancel((u64)victim));        // head, middle, tail
        check_invariants(b, "after cancel");
        CHECK_EQ(b.order_count(), 2u);
        CHECK(!b.cancel(99));                // unknown id
    }
}

template <typename B>
void reduce_keeps_priority_replace_loses_it() {
    B b;
    lim(b, 1, Side::Buy, 100, 10);
    lim(b, 2, Side::Buy, 100, 10);

    CHECK(b.reduce(1, 5));                   // order 1 shrinks to 5, stays first
    auto ts = mkt(b, 3, Side::Sell, 5);
    CHECK_EQ(ts[0].maker_id, 1u);

    // now order 2 is alone; replace it and add a competitor first
    std::vector<Trade> out;
    lim(b, 4, Side::Buy, 100, 1);
    CHECK(b.replace(2, 5, 100, 10, TIF::GTC, out));
    auto ts2 = mkt(b, 6, Side::Sell, 1);
    CHECK_EQ(ts2[0].maker_id, 4u);           // replacement went to the back
}

template <typename B>
void reduce_to_zero_removes() {
    B b;
    lim(b, 1, Side::Buy, 100, 5);
    CHECK(b.reduce(1, 5));
    CHECK_EQ(b.order_count(), 0u);
    CHECK(!b.reduce(1, 1));                  // already gone
}

template <typename B>
void replace_can_cross() {
    B b;
    lim(b, 1, Side::Sell, 105, 5);
    lim(b, 2, Side::Buy, 100, 5);
    std::vector<Trade> out;
    CHECK(b.replace(2, 3, 105, 5, TIF::GTC, out));  // repriced to cross
    check_invariants(b, "after crossing replace");
    CHECK_EQ(out.size(), 1u);
    CHECK_EQ(out[0].maker_id, 1u);
    CHECK_EQ(out[0].price, 105);
    CHECK_EQ(b.order_count(), 0u);
    CHECK(!b.replace(42, 43, 100, 1, TIF::GTC, out));  // unknown old id
}

template <typename B>
void self_match_prevention_cancels_resting() {
    B b;
    lim(b, 1, Side::Sell, 100, 5, TIF::GTC, /*owner=*/7);
    lim(b, 2, Side::Sell, 100, 5, TIF::GTC, /*owner=*/8);
    auto ts = lim(b, 3, Side::Buy, 100, 5, TIF::GTC, /*owner=*/7);
    CHECK_EQ(ts.size(), 1u);
    CHECK_EQ(ts[0].maker_id, 2u);            // own order canceled, not traded
    CHECK_EQ(b.order_count(), 0u);           // order 1 gone (SMP), 2 filled

    // owner 0 = anonymous: SMP disabled, self-trade allowed
    B b2;
    lim(b2, 1, Side::Sell, 100, 5);
    auto ts2 = lim(b2, 2, Side::Buy, 100, 5);
    CHECK_EQ(ts2.size(), 1u);
}

template <typename B>
void fok_probe_ignores_own_orders() {
    B b;
    lim(b, 1, Side::Sell, 100, 5, TIF::GTC, /*owner=*/7);
    lim(b, 2, Side::Sell, 100, 2, TIF::GTC, /*owner=*/8);
    // 7 shares visible but only 2 are fillable for owner 7 -> FOK must reject
    auto ts = lim(b, 3, Side::Buy, 100, 5, TIF::FOK, /*owner=*/7);
    CHECK_EQ(ts.size(), 0u);
    CHECK_EQ(b.order_count(), 2u);           // probe-only: nothing canceled
}

template <typename B>
void best_and_counts_track() {
    B b;
    CHECK(!b.best_bid() && !b.best_ask());
    lim(b, 1, Side::Buy, 99, 1);
    lim(b, 2, Side::Sell, 101, 1);
    CHECK_EQ(*b.best_bid(), 99);
    CHECK_EQ(*b.best_ask(), 101);
    b.cancel(1);
    CHECK(!b.best_bid());
    auto ts = mkt(b, 3, Side::Buy, 1);
    CHECK_EQ(total<B>(ts), 1);
    CHECK(!b.best_ask());
}

template <typename B>
void run_suite() {
    fifo_priority_within_level<B>();
    price_priority_across_levels<B>();
    partial_fill_leaves_remainder<B>();
    taker_gets_price_improvement<B>();
    limit_sweeps_then_rests<B>();
    ioc_remainder_dies<B>();
    fok_all_or_nothing<B>();
    market_sweeps_multiple_levels<B>();
    market_remainder_evaporates<B>();
    cancel_each_queue_position<B>();
    reduce_keeps_priority_replace_loses_it<B>();
    reduce_to_zero_removes<B>();
    replace_can_cross<B>();
    self_match_prevention_cancels_resting<B>();
    fok_probe_ignores_own_orders<B>();
    best_and_counts_track<B>();
}

} // namespace

TEST(map_book_semantics) { run_suite<MapBook>(); }
TEST(flat_book_semantics) { run_suite<FlatBook>(); }

// FlatBook-specific: prices outside the banded array must behave identically
// (cold-path overflow map), including when overflow prices are BETTER than
// every in-band price.
TEST(flat_book_overflow_band) {
    FlatBook b(8);                            // 256-tick band
    lim(b, 1, Side::Buy, 10000, 5);           // centers band near 10000
    lim(b, 2, Side::Buy, 500, 5);             // far below band
    lim(b, 3, Side::Buy, 10120, 5);           // in-band, near top
    lim(b, 4, Side::Buy, 50000, 5);           // far above band -> best bid!
    CHECK_EQ(*b.best_bid(), 50000);

    auto ts = mkt(b, 100, Side::Sell, 5);
    CHECK_EQ(ts[0].maker_id, 4u);             // overflow level matched first
    CHECK_EQ(*b.best_bid(), 10120);

    auto ts2 = mkt(b, 101, Side::Sell, 10);   // sweeps in-band 10120 then 10000
    CHECK_EQ(ts2.size(), 2u);
    CHECK_EQ(ts2[0].maker_id, 3u);
    CHECK_EQ(ts2[1].maker_id, 1u);
    CHECK_EQ(*b.best_bid(), 500);
    CHECK(b.cancel(2));
    CHECK(!b.best_bid());

    // ask-side overflow better than in-band ask
    FlatBook a(8);
    lim(a, 10, Side::Sell, 10050, 5);
    lim(a, 11, Side::Sell, 200, 5);           // overflow, but the best ask
    CHECK_EQ(*a.best_ask(), 200);
    auto ts3 = mkt(a, 102, Side::Buy, 5);
    CHECK_EQ(ts3[0].maker_id, 11u);
    CHECK_EQ(ts3[0].price, 200);
    CHECK_EQ(*a.best_ask(), 10050);
}

// Feed-reconstruction entry points (used by ITCH replay): insert without
// matching, replace inheriting side/owner without matching, depth queries.
template <typename B>
void mechanical_entry_points() {
    // replace_resting loses time priority but keeps side
    B b;
    b.insert_resting(1, Side::Buy, 100, 5);
    b.insert_resting(2, Side::Buy, 100, 5);
    CHECK(b.replace_resting(1, 3, 100, 5));       // 1 -> 3, back of queue
    auto ts = mkt(b, 4, Side::Sell, 5);
    CHECK_EQ(ts[0].maker_id, 2u);                 // 2 is now first
    CHECK(!b.replace_resting(99, 100, 100, 5));   // unknown id

    CHECK_EQ(b.depth_at(Side::Buy, 100), 5);      // only order 3 remains
    CHECK_EQ(b.depth_at(Side::Buy, 101), 0);
    CHECK_EQ(b.depth_at(Side::Sell, 100), 0);

    // mechanical inserts may legitimately cross (pre-open state) -- no
    // matching, no trades, both orders rest
    B c;
    c.insert_resting(1, Side::Buy, 105, 5);
    c.insert_resting(2, Side::Sell, 100, 5);
    CHECK_EQ(c.order_count(), 2u);
    CHECK_EQ(*c.best_bid(), 105);
    CHECK_EQ(*c.best_ask(), 100);                 // crossed, by design
    CHECK(c.cancel(1));
    CHECK_EQ(c.order_count(), 1u);

    // replace_resting keeps the old side even when repriced across the book
    B d;
    d.insert_resting(1, Side::Buy, 100, 5);
    d.insert_resting(2, Side::Sell, 110, 7);
    CHECK(d.replace_resting(1, 3, 115, 5));       // still a BID, above the ask
    CHECK_EQ(*d.best_bid(), 115);                 // crossed, no trade
    CHECK_EQ(d.order_count(), 2u);
    CHECK_EQ(d.depth_at(Side::Buy, 115), 5);
}

TEST(mechanical_map)  { mechanical_entry_points<MapBook>(); }
TEST(mechanical_flat) { mechanical_entry_points<FlatBook>(); }

// The open-addressing map's backward-shift deletion under heavy churn.
TEST(idmap_churn) {
    matchbox::detail::IdMap m;
    constexpr int N = 50000;
    for (int i = 0; i < N; ++i) m.insert(u64(i) * 2654435761u, u32(i));

    std::mt19937 rng(7);
    std::vector<int> keys(N);
    for (int i = 0; i < N; ++i) keys[i] = i;
    std::shuffle(keys.begin(), keys.end(), rng);

    for (int i = 0; i < N / 2; ++i) CHECK(m.erase(u64(keys[i]) * 2654435761u));
    CHECK_EQ(m.size(), std::size_t(N - N / 2));

    for (int i = 0; i < N / 2; ++i)
        CHECK(m.find(u64(keys[i]) * 2654435761u) == nullptr);
    for (int i = N / 2; i < N; ++i) {
        u32* v = m.find(u64(keys[i]) * 2654435761u);
        CHECK(v && *v == u32(keys[i]));
    }
}

int main() { return harness::run_all(); }
