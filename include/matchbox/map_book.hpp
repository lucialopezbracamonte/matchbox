#pragma once
// MapBook: the baseline price-time-priority limit order book.
//
// This is deliberately the "textbook" design -- the same structure my earlier
// lob_engine project used, kept as (a) the executable specification that
// the optimized FlatBook is differentially fuzzed against, and (b) the
// baseline every benchmark in the README is measured from.
//
// Data structures:
//   bids_ : std::map<price, FIFO list, std::greater>  -- best bid = begin()
//   asks_ : std::map<price, FIFO list, std::less>     -- best ask = begin()
//   refs_ : std::unordered_map<id, (side, price, list iterator)> -- O(1) locate
//
// Complexity (P = live price levels, F = fills generated):
//   add_limit : O(log P + F)
//   cancel    : O(1) hash + O(log P) level erase when the level empties
//   reduce    : O(1)
//
// Matching rules implemented (and unit-tested in tests/test_book.cpp):
//   * price priority, then strict FIFO time priority within a level
//   * trades print at the RESTING order's price (taker gets the improvement)
//   * GTC remainder rests; IOC remainder dies; FOK is all-or-nothing
//   * market orders never rest
//   * reduce (cancel-partial) keeps queue priority; replace loses it
//   * self-match prevention: an aggressing order never trades with a resting
//     order of the same non-zero owner -- the resting order is canceled
//     instead (the "cancel resting" SMP policy most venues default to)

#include "types.hpp"

#include <cassert>
#include <list>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

namespace matchbox {

class MapBook {
public:
    void add_limit(u64 id, Side side, i64 px, i64 qty, TIF tif, u32 owner,
                   std::vector<Trade>& out) {
        assert(qty > 0 && !refs_.count(id));
        if (tif == TIF::FOK && !fok_fillable(side, px, qty, owner)) return;
        i64 remaining = qty;
        if (side == Side::Buy) {
            match(id, owner, remaining, asks_, [px](i64 lvl) { return lvl <= px; }, out);
        } else {
            match(id, owner, remaining, bids_, [px](i64 lvl) { return lvl >= px; }, out);
        }
        if (remaining > 0 && tif == TIF::GTC) rest(id, side, px, remaining, owner);
    }

    void add_market(u64 id, Side side, i64 qty, u32 owner, std::vector<Trade>& out) {
        assert(qty > 0);
        i64 remaining = qty;
        if (side == Side::Buy) {
            match(id, owner, remaining, asks_, [](i64) { return true; }, out);
        } else {
            match(id, owner, remaining, bids_, [](i64) { return true; }, out);
        }
        // unfilled remainder of a market order evaporates
    }

    // Insert a resting order WITHOUT attempting to match. Feed-reconstruction
    // entry point: an ITCH 'A' message describes an order that NASDAQ already
    // decided rests (executions arrive as separate 'E' messages, and pre-open
    // adds legitimately cross the book), so replay must not re-match it.
    void insert_resting(u64 id, Side side, i64 px, i64 qty, u32 owner = kNoOwner) {
        assert(qty > 0 && !refs_.count(id));
        rest(id, side, px, qty, owner);
    }

    // Feed-reconstruction replace (ITCH 'U'): side/owner inherited from the
    // old order, new order rests without matching, loses time priority.
    bool replace_resting(u64 old_id, u64 new_id, i64 new_px, i64 new_qty) {
        auto it = refs_.find(old_id);
        if (it == refs_.end()) return false;
        Side side = it->second.side;
        u32 owner = it->second.it->owner;
        unlink(it);
        rest(new_id, side, new_px, new_qty, owner);
        return true;
    }

    bool cancel(u64 id) {
        auto it = refs_.find(id);
        if (it == refs_.end()) return false;
        unlink(it);
        return true;
    }

    // Cancel `dec` shares, keeping queue priority (ITCH 'X' semantics).
    // Reducing to zero (or below) removes the order.
    bool reduce(u64 id, i64 dec) {
        auto it = refs_.find(id);
        if (it == refs_.end()) return false;
        if (it->second.it->qty > dec) {
            it->second.it->qty -= dec;
        } else {
            unlink(it);
        }
        return true;
    }

    // Cancel old_id and enter new_id at a new price/qty (ITCH 'U' semantics:
    // the replacement is a brand-new order and loses time priority).
    bool replace(u64 old_id, u64 new_id, i64 new_px, i64 new_qty, TIF tif,
                 std::vector<Trade>& out) {
        auto it = refs_.find(old_id);
        if (it == refs_.end()) return false;
        Side side = it->second.side;
        u32 owner = it->second.it->owner;
        unlink(it);
        add_limit(new_id, side, new_px, new_qty, tif, owner, out);
        return true;
    }

    std::optional<i64> best_bid() const {
        return bids_.empty() ? std::nullopt : std::optional(bids_.begin()->first);
    }
    std::optional<i64> best_ask() const {
        return asks_.empty() ? std::nullopt : std::optional(asks_.begin()->first);
    }

    std::size_t order_count() const { return refs_.size(); }

    // total resting shares at a price level (0 if the level doesn't exist)
    i64 depth_at(Side side, i64 px) const {
        i64 sum = 0;
        if (side == Side::Buy) {
            auto it = bids_.find(px);
            if (it != bids_.end())
                for (const auto& o : it->second) sum += o.qty;
        } else {
            auto it = asks_.find(px);
            if (it != asks_.end())
                for (const auto& o : it->second) sum += o.qty;
        }
        return sum;
    }

    // Visit every resting order in book order (price priority, then FIFO).
    // Used by the invariant checker and the differential fuzzer.
    template <typename F>
    void for_each_order(Side side, F f) const {
        if (side == Side::Buy) {
            for (const auto& [px, lvl] : bids_)
                for (const auto& o : lvl) f(px, o.id, o.qty, o.owner);
        } else {
            for (const auto& [px, lvl] : asks_)
                for (const auto& o : lvl) f(px, o.id, o.qty, o.owner);
        }
    }

private:
    struct Node {
        u64 id;
        i64 qty;
        u32 owner;
    };
    using Level = std::list<Node>;

    struct Ref {
        Side side;
        i64 px;
        Level::iterator it;
    };

    std::map<i64, Level, std::greater<i64>> bids_;
    std::map<i64, Level>                    asks_;
    std::unordered_map<u64, Ref>            refs_;

    template <typename Map, typename Crosses>
    void match(u64 taker_id, u32 taker_owner, i64& remaining, Map& passive,
               Crosses crosses, std::vector<Trade>& out) {
        while (remaining > 0 && !passive.empty()) {
            auto lvl_it = passive.begin();
            if (!crosses(lvl_it->first)) break;
            Level& lvl = lvl_it->second;
            while (remaining > 0 && !lvl.empty()) {
                Node& maker = lvl.front();
                if (taker_owner != kNoOwner && maker.owner == taker_owner) {
                    refs_.erase(maker.id);   // self-match: cancel resting order
                    lvl.pop_front();
                    continue;
                }
                i64 fill = std::min(remaining, maker.qty);
                out.push_back({taker_id, maker.id, lvl_it->first, fill});
                remaining -= fill;
                maker.qty -= fill;
                if (maker.qty == 0) {
                    refs_.erase(maker.id);
                    lvl.pop_front();
                }
            }
            if (lvl.empty()) passive.erase(lvl_it);
        }
    }

    // Can `qty` be fully filled at prices acceptable to a FOK order?
    // (Self-match makers don't count -- they would be canceled, not filled.)
    bool fok_fillable(Side side, i64 px, i64 qty, u32 taker_owner) const {
        i64 avail = 0;
        auto scan = [&](const auto& passive, auto crosses) {
            for (const auto& [lvl_px, lvl] : passive) {
                if (!crosses(lvl_px) || avail >= qty) break;
                for (const auto& o : lvl)
                    if (taker_owner == kNoOwner || o.owner != taker_owner) avail += o.qty;
            }
        };
        if (side == Side::Buy) scan(asks_, [px](i64 l) { return l <= px; });
        else                   scan(bids_, [px](i64 l) { return l >= px; });
        return avail >= qty;
    }

    void rest(u64 id, Side side, i64 px, i64 qty, u32 owner) {
        Level& lvl = (side == Side::Buy) ? bids_[px] : asks_[px];
        lvl.push_back({id, qty, owner});
        refs_[id] = {side, px, std::prev(lvl.end())};
    }

    void unlink(std::unordered_map<u64, Ref>::iterator it) {
        const Ref& r = it->second;
        if (r.side == Side::Buy) {
            auto lvl_it = bids_.find(r.px);
            lvl_it->second.erase(r.it);
            if (lvl_it->second.empty()) bids_.erase(lvl_it);
        } else {
            auto lvl_it = asks_.find(r.px);
            lvl_it->second.erase(r.it);
            if (lvl_it->second.empty()) asks_.erase(lvl_it);
        }
        refs_.erase(it);
    }
};

} // namespace matchbox
