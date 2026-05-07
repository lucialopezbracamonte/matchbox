#pragma once
// Structural invariants every book implementation must satisfy after every
// operation. Called from tests and the differential fuzzer (debug builds);
// never on the release hot path.
//
//   I1  bid prices strictly descending in book order; asks strictly ascending
//   I2  the book is never crossed: best_bid < best_ask when both exist
//   I3  every resting qty is positive
//   I4  order_count() equals the number of orders visited
//   I5  no order id appears twice

#include "types.hpp"

#include <cstdio>
#include <cstdlib>
#include <unordered_set>

namespace matchbox {

template <typename Book>
inline void check_invariants(const Book& b, const char* ctx = "") {
    auto fail = [&](const char* what) {
        std::fprintf(stderr, "INVARIANT VIOLATED [%s]: %s\n", ctx, what);
        std::abort();
    };

    std::unordered_set<u64> seen;
    std::size_t visited = 0;

    for (Side side : {Side::Buy, Side::Sell}) {
        bool first = true;
        i64 prev_px = 0;
        b.for_each_order(side, [&](i64 px, u64 id, i64 qty, u32) {
            if (qty <= 0) fail("non-positive resting qty");            // I3
            if (!seen.insert(id).second) fail("duplicate order id");   // I5
            ++visited;
            if (!first && px != prev_px) {
                bool ok = (side == Side::Buy) ? (px < prev_px) : (px > prev_px);
                if (!ok) fail("price levels out of order");            // I1
            }
            prev_px = px;
            first = false;
        });
    }

    if (visited != b.order_count()) fail("order_count mismatch");      // I4

    auto bb = b.best_bid();
    auto ba = b.best_ask();
    if (bb && ba && *bb >= *ba) fail("crossed book");                  // I2
}

} // namespace matchbox
