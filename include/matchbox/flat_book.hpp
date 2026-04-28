#pragma once
// FlatBook: the optimized price-time-priority book.
//
// Same semantics as MapBook (the differential fuzzer enforces this bit-for-
// bit); different machinery, chosen for cache behavior:
//
//   * Price levels live in one contiguous array per side covering a band of
//     ticks around the first traded price. Level lookup is `px - base`
//     arithmetic instead of a red-black-tree walk: no pointer chasing, and
//     adjacent levels share cache lines.
//   * A bitmap (one bit per level) finds the next non-empty level with
//     count-trailing-zeros instructions instead of tree iteration.
//   * Orders are nodes in a pooled std::vector, linked into per-level FIFO
//     queues by 32-bit indices. Adding/canceling an order never calls
//     malloc: nodes come from a free list.
//   * id -> node lookup is an open-addressing hash table with backward-shift
//     deletion (no tombstone rot under the add/cancel churn that dominates
//     real order flow).
//   * Prices outside the band go to a std::map overflow (cold path). Real
//     feeds do contain $0.01 and $199,999 placeholder orders; correctness
//     must not depend on every price fitting the band.

#include "types.hpp"

#include <cassert>
#include <cstddef>
#include <map>
#include <optional>
#include <vector>

namespace matchbox {

namespace detail {

// Open-addressing u64 -> u32 map, linear probing, backward-shift erase.
// Precondition: insert() requires the key not to be present -- like the book
// itself, it trusts externally-unique order ids and does not check.
class IdMap {
public:
    IdMap() { rehash(1024); }

    void insert(u64 key, u32 val) {
        if ((size_ + 1) * 10 > cap_ * 7) rehash(cap_ * 2);   // load factor 0.7
        std::size_t i = home(key);
        while (slots_[i].used) i = (i + 1) & mask_;
        slots_[i] = {key, val, true};
        ++size_;
    }

    // returns pointer to value or nullptr
    u32* find(u64 key) {
        std::size_t i = home(key);
        while (slots_[i].used) {
            if (slots_[i].key == key) return &slots_[i].val;
            i = (i + 1) & mask_;
        }
        return nullptr;
    }

    bool erase(u64 key) {
        std::size_t i = home(key);
        while (slots_[i].used && slots_[i].key != key) i = (i + 1) & mask_;
        if (!slots_[i].used) return false;
        // backward-shift: pull later cluster members into the hole so probes
        // never cross an empty slot they used to pass over
        std::size_t hole = i;
        std::size_t j = i;
        while (true) {
            j = (j + 1) & mask_;
            if (!slots_[j].used) break;
            std::size_t h = home(slots_[j].key);
            if (((j - h) & mask_) >= ((j - hole) & mask_)) {
                slots_[hole] = slots_[j];
                hole = j;
            }
        }
        slots_[hole].used = false;
        --size_;
        return true;
    }

    std::size_t size() const { return size_; }

private:
    struct Slot {
        u64 key;
        u32 val;
        bool used = false;
    };
    std::vector<Slot> slots_;
    std::size_t cap_ = 0, mask_ = 0, size_ = 0;

    std::size_t home(u64 k) const {
        // splitmix64 finalizer: cheap, well-distributed
        k ^= k >> 30; k *= 0xbf58476d1ce4e5b9ULL;
        k ^= k >> 27; k *= 0x94d049bb133111ebULL;
        k ^= k >> 31;
        return static_cast<std::size_t>(k) & mask_;
    }

    void rehash(std::size_t new_cap) {
        std::vector<Slot> old = std::move(slots_);
        slots_.assign(new_cap, Slot{});
        cap_ = new_cap;
        mask_ = new_cap - 1;
        size_ = 0;
        for (auto& s : old)
            if (s.used) insert(s.key, s.val);
    }
};

} // namespace detail

class FlatBook {
public:
    explicit FlatBook(unsigned band_bits = 18)
        : cap_(std::size_t{1} << (band_bits < 6 ? 6 : band_bits)),   // >= one bitmap word
          bid_lv_(cap_), ask_lv_(cap_),
          bid_bits_(cap_ / 64, 0), ask_bits_(cap_ / 64, 0) {
        pool_.reserve(4096);
    }

    void add_limit(u64 id, Side side, i64 px, i64 qty, TIF tif, u32 owner,
                   std::vector<Trade>& out) {
        assert(qty > 0 && refs_.find(id) == nullptr);
        if (tif == TIF::FOK && !fok_fillable(side, px, qty, owner)) return;
        i64 remaining = qty;
        match(id, owner, remaining, side, /*limit=*/true, px, out);
        if (remaining > 0 && tif == TIF::GTC) rest(id, side, px, remaining, owner);
    }

    void add_market(u64 id, Side side, i64 qty, u32 owner, std::vector<Trade>& out) {
        assert(qty > 0);
        i64 remaining = qty;
        match(id, owner, remaining, side, /*limit=*/false, 0, out);
    }

    // Feed-reconstruction entry points; see MapBook counterparts.
    void insert_resting(u64 id, Side side, i64 px, i64 qty, u32 owner = kNoOwner) {
        assert(qty > 0 && refs_.find(id) == nullptr);
        rest(id, side, px, qty, owner);
    }

    bool replace_resting(u64 old_id, u64 new_id, i64 new_px, i64 new_qty) {
        u32* n = refs_.find(old_id);
        if (!n) return false;
        Side side = pool_[*n].side;
        u32 owner = pool_[*n].owner;
        remove_node(*n);
        rest(new_id, side, new_px, new_qty, owner);
        return true;
    }

    bool cancel(u64 id) {
        u32* n = refs_.find(id);
        if (!n) return false;
        remove_node(*n);
        return true;
    }

    bool reduce(u64 id, i64 dec) {
        u32* n = refs_.find(id);
        if (!n) return false;
        Node& node = pool_[*n];
        if (node.qty > dec) {
            node.qty -= dec;
            level_of(node).agg -= dec;
        } else {
            remove_node(*n);
        }
        return true;
    }

    bool replace(u64 old_id, u64 new_id, i64 new_px, i64 new_qty, TIF tif,
                 std::vector<Trade>& out) {
        u32* n = refs_.find(old_id);
        if (!n) return false;
        Side side = pool_[*n].side;
        u32 owner = pool_[*n].owner;
        remove_node(*n);
        add_limit(new_id, side, new_px, new_qty, tif, owner, out);
        return true;
    }

    std::optional<i64> best_bid() const { return best_px(Side::Buy); }
    std::optional<i64> best_ask() const { return best_px(Side::Sell); }

    std::size_t order_count() const { return refs_.size(); }

    // total resting shares at a price level (0 if the level doesn't exist)
    i64 depth_at(Side side, i64 px) const {
        if (in_band(px))
            return level_at(side, static_cast<std::size_t>(px - base_)).agg;
        if (side == Side::Buy) {
            auto it = bid_of_.find(px);
            return it == bid_of_.end() ? 0 : it->second.agg;
        }
        auto it = ask_of_.find(px);
        return it == ask_of_.end() ? 0 : it->second.agg;
    }

    template <typename F>
    void for_each_order(Side side, F f) const {
        if (side == Side::Buy) for_each_impl(side, bid_of_, f);
        else                   for_each_impl(side, ask_of_, f);
    }

private:
    template <typename OfMap, typename F>
    void for_each_impl(Side side, const OfMap& of, F& f) const {
        // merge in-band levels (bitmap scan) with overflow levels (sorted map)
        // in price-priority order
        auto of_it = of.begin();
        i64 idx = first_inband(side);
        while (true) {
            bool have_ib = idx >= 0;
            bool have_of = of_it != of.end();
            if (!have_ib && !have_of) break;
            bool take_of;
            if (!have_ib) take_of = true;
            else if (!have_of) take_of = false;
            else if (side == Side::Buy) take_of = of_it->first > base_ + idx;
            else                        take_of = of_it->first < base_ + idx;
            if (take_of) {
                walk_level(of_it->second, of_it->first, f);
                ++of_it;
            } else {
                walk_level(level_at(side, static_cast<std::size_t>(idx)),
                           base_ + idx, f);
                idx = next_inband(side, idx);
            }
        }
    }

    static constexpr u32 kNull = 0xFFFFFFFF;

    struct Node {
        u64  id;
        i64  qty;
        i64  px;
        u32  owner;
        u32  prev, next;
        Side side;
    };

    struct Level {
        u32 head = kNull, tail = kNull;
        i64 agg = 0;
        bool empty() const { return head == kNull; }
    };

    // ---- storage ----
    std::size_t cap_;
    i64  base_ = 0;
    bool banded_ = false;

    std::vector<Level> bid_lv_, ask_lv_;
    std::vector<u64>   bid_bits_, ask_bits_;
    i64 bid_best_ = -1, ask_best_ = -1;       // in-band best level index, -1 = none

    std::map<i64, Level, std::greater<i64>> bid_of_;   // overflow, best first
    std::map<i64, Level>                    ask_of_;

    std::vector<Node> pool_;
    u32 free_head_ = kNull;
    detail::IdMap refs_;

    // ---- pool ----
    u32 alloc_node() {
        if (free_head_ != kNull) {
            u32 n = free_head_;
            free_head_ = pool_[n].next;
            return n;
        }
        pool_.push_back({});
        return static_cast<u32>(pool_.size() - 1);
    }
    void free_node(u32 n) {
        pool_[n].next = free_head_;
        free_head_ = n;
    }

    // ---- band / bitmap helpers ----
    bool in_band(i64 px) const {
        return banded_ && px >= base_ && px < base_ + static_cast<i64>(cap_);
    }
    std::vector<u64>&       bits(Side s)       { return s == Side::Buy ? bid_bits_ : ask_bits_; }
    const std::vector<u64>& bits(Side s) const { return s == Side::Buy ? bid_bits_ : ask_bits_; }
    Level& level_at(Side s, std::size_t i)       { return s == Side::Buy ? bid_lv_[i] : ask_lv_[i]; }
    const Level& level_at(Side s, std::size_t i) const { return s == Side::Buy ? bid_lv_[i] : ask_lv_[i]; }

    void set_bit(Side s, std::size_t i)   { bits(s)[i >> 6] |=  (u64{1} << (i & 63)); }
    void clear_bit(Side s, std::size_t i) { bits(s)[i >> 6] &= ~(u64{1} << (i & 63)); }

    // lowest set bit index >= from, or -1
    i64 scan_up(const std::vector<u64>& b, i64 from) const {
        if (from < 0) from = 0;
        std::size_t w = static_cast<std::size_t>(from) >> 6;
        if (w >= b.size()) return -1;
        u64 word = b[w] & (~u64{0} << (from & 63));
        while (true) {
            if (word) return static_cast<i64>((w << 6) + __builtin_ctzll(word));
            if (++w == b.size()) return -1;
            word = b[w];
        }
    }
    // highest set bit index <= from, or -1
    i64 scan_down(const std::vector<u64>& b, i64 from) const {
        if (from >= static_cast<i64>(cap_)) from = static_cast<i64>(cap_) - 1;
        if (from < 0) return -1;
        std::size_t w = static_cast<std::size_t>(from) >> 6;
        u64 word = b[w] & (~u64{0} >> (63 - (from & 63)));
        while (true) {
            if (word) return static_cast<i64>((w << 6) + 63 - __builtin_clzll(word));
            if (w == 0) return -1;
            word = b[--w];
        }
    }

    // best in-band level index for a side (bids want the highest px = highest
    // index; asks the lowest)
    i64 first_inband(Side s) const {
        return s == Side::Buy ? bid_best_ : ask_best_;
    }
    i64 next_inband(Side s, i64 idx) const {
        return s == Side::Buy ? scan_down(bits(s), idx - 1)
                              : scan_up(bits(s), idx + 1);
    }

    std::optional<i64> overflow_best(Side s) const {
        if (s == Side::Buy)
            return bid_of_.empty() ? std::nullopt
                                   : std::optional(bid_of_.begin()->first);
        return ask_of_.empty() ? std::nullopt
                               : std::optional(ask_of_.begin()->first);
    }

    std::optional<i64> best_px(Side s) const {
        i64 ib = first_inband(s);
        std::optional<i64> best;
        if (ib >= 0) best = base_ + ib;
        if (auto op = overflow_best(s)) {
            if (!best || (s == Side::Buy ? *op > *best : *op < *best)) best = *op;
        }
        return best;
    }

    // ---- FIFO chain ops ----
    template <typename F>
    void walk_level(const Level& lvl, i64 px, F& f) const {
        for (u32 n = lvl.head; n != kNull; n = pool_[n].next)
            f(px, pool_[n].id, pool_[n].qty, pool_[n].owner);
    }

    void push_back(Level& lvl, u32 n) {
        Node& node = pool_[n];
        node.prev = lvl.tail;
        node.next = kNull;
        if (lvl.tail != kNull) pool_[lvl.tail].next = n;
        else                   lvl.head = n;
        lvl.tail = n;
        lvl.agg += node.qty;
    }

    void unlink(Level& lvl, u32 n) {
        Node& node = pool_[n];
        if (node.prev != kNull) pool_[node.prev].next = node.next;
        else                    lvl.head = node.next;
        if (node.next != kNull) pool_[node.next].prev = node.prev;
        else                    lvl.tail = node.prev;
        lvl.agg -= node.qty;
    }

    Level& level_of(const Node& node) {
        if (in_band(node.px)) {
            std::size_t i = static_cast<std::size_t>(node.px - base_);
            return node.side == Side::Buy ? bid_lv_[i] : ask_lv_[i];
        }
        return node.side == Side::Buy ? bid_of_[node.px] : ask_of_[node.px];
    }

    // remove a resting order entirely (cancel path)
    void remove_node(u32 n) {
        Node& node = pool_[n];
        Level& lvl = level_of(node);
        unlink(lvl, n);
        if (lvl.empty()) retire_level(node.side, node.px);
        refs_.erase(node.id);
        free_node(n);
    }

    // a level just became empty: clear its bitmap bit / map entry, fix hints
    void retire_level(Side s, i64 px) {
        if (in_band(px)) {
            i64 idx = px - base_;
            clear_bit(s, static_cast<std::size_t>(idx));
            if (s == Side::Buy && bid_best_ == idx) bid_best_ = scan_down(bid_bits_, idx - 1);
            if (s == Side::Sell && ask_best_ == idx) ask_best_ = scan_up(ask_bits_, idx + 1);
        } else {
            if (s == Side::Buy) bid_of_.erase(px);
            else                ask_of_.erase(px);
        }
    }

    void rest(u64 id, Side side, i64 px, i64 qty, u32 owner) {
        if (!banded_) {
            // center the band on the first resting price
            base_ = px - static_cast<i64>(cap_ / 2);
            banded_ = true;
        }
        u32 n = alloc_node();
        pool_[n] = {id, qty, px, owner, kNull, kNull, side};
        if (in_band(px)) {
            std::size_t idx = static_cast<std::size_t>(px - base_);
            Level& lvl = level_at(side, idx);
            bool was_empty = lvl.empty();
            push_back(lvl, n);
            if (was_empty) {
                set_bit(side, idx);
                i64 i = static_cast<i64>(idx);
                if (side == Side::Buy  && (bid_best_ < 0 || i > bid_best_)) bid_best_ = i;
                if (side == Side::Sell && (ask_best_ < 0 || i < ask_best_)) ask_best_ = i;
            }
        } else {
            Level& lvl = (side == Side::Buy) ? bid_of_[px] : ask_of_[px];
            push_back(lvl, n);
        }
        refs_.insert(id, n);
    }

    // ---- matching ----
    bool crosses(Side taker, i64 limit_px, bool is_limit, i64 maker_px) const {
        if (!is_limit) return true;
        return taker == Side::Buy ? maker_px <= limit_px : maker_px >= limit_px;
    }

    void match(u64 taker_id, u32 taker_owner, i64& remaining, Side taker,
               bool is_limit, i64 limit_px, std::vector<Trade>& out) {
        Side passive = opposite(taker);
        while (remaining > 0) {
            auto bp = best_px(passive);
            if (!bp || !crosses(taker, limit_px, is_limit, *bp)) break;
            i64 px = *bp;
            Level& lvl = in_band(px)
                ? level_at(passive, static_cast<std::size_t>(px - base_))
                : (passive == Side::Buy ? bid_of_[px] : ask_of_[px]);
            while (remaining > 0 && !lvl.empty()) {
                u32 h = lvl.head;
                Node& maker = pool_[h];
                if (taker_owner != kNoOwner && maker.owner == taker_owner) {
                    u64 mid = maker.id;
                    unlink(lvl, h);
                    refs_.erase(mid);
                    free_node(h);
                    continue;                        // SMP: cancel resting
                }
                i64 fill = remaining < maker.qty ? remaining : maker.qty;
                out.push_back({taker_id, maker.id, px, fill});
                remaining -= fill;
                maker.qty -= fill;
                lvl.agg -= fill;
                if (maker.qty == 0) {
                    u64 mid = maker.id;
                    unlink(lvl, h);
                    refs_.erase(mid);
                    free_node(h);
                }
            }
            if (lvl.empty()) retire_level(passive, px);
        }
    }

    bool fok_fillable(Side side, i64 px, i64 qty, u32 owner) const {
        Side passive = opposite(side);
        return passive == Side::Buy
            ? fok_impl(side, passive, px, qty, owner, bid_of_)
            : fok_impl(side, passive, px, qty, owner, ask_of_);
    }

    template <typename OfMap>
    bool fok_impl(Side side, Side passive, i64 px, i64 qty, u32 owner,
                  const OfMap& of) const {
        i64 avail = 0;
        // walk passive levels best-first, merging in-band and overflow
        auto of_it = of.begin();
        i64 idx = first_inband(passive);
        while (avail < qty) {
            bool have_ib = idx >= 0;
            bool have_of = of_it != of.end();
            if (!have_ib && !have_of) break;
            i64 ib_px = have_ib ? base_ + idx : 0;
            bool take_of;
            if (!have_ib) take_of = true;
            else if (!have_of) take_of = false;
            else if (passive == Side::Buy) take_of = of_it->first > ib_px;
            else                           take_of = of_it->first < ib_px;

            i64 lvl_px = take_of ? of_it->first : ib_px;
            if (!crosses(side, px, true, lvl_px)) break;

            const Level& lvl = take_of
                ? of_it->second
                : level_at(passive, static_cast<std::size_t>(idx));
            if (owner == kNoOwner) {
                avail += lvl.agg;
            } else {
                for (u32 n = lvl.head; n != kNull; n = pool_[n].next)
                    if (pool_[n].owner != owner) avail += pool_[n].qty;
            }
            if (take_of) ++of_it;
            else idx = next_inband(passive, idx);
        }
        return avail >= qty;
    }
};

} // namespace matchbox
