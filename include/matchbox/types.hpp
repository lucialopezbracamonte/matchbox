#pragma once
// matchbox: core types shared by every book implementation.
//
// Prices are integer ticks (never floating point -- exchanges don't compare
// doubles, and neither do we). NASDAQ ITCH quotes prices in units of 1/10000
// dollar; synthetic workloads can use any integer grid.

#include <cstdint>

namespace matchbox {

using u8  = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i64 = std::int64_t;

enum class Side : u8 { Buy = 0, Sell = 1 };

inline Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }

// Time-in-force.
//   GTC: unfilled remainder rests on the book.
//   IOC: fill what crosses immediately, kill the remainder.
//   FOK: execute the full quantity immediately or do nothing at all.
enum class TIF : u8 { GTC = 0, IOC = 1, FOK = 2 };

struct Trade {
    u64 taker_id;   // the incoming (aggressing) order
    u64 maker_id;   // the resting (passive) order
    i64 price;      // always the maker's price: price improvement goes to the taker
    i64 qty;

    bool operator==(const Trade&) const = default;
};

// owner == kNoOwner disables self-match prevention for that order.
inline constexpr u32 kNoOwner = 0;

} // namespace matchbox
