// Replay a full NASDAQ TotalView-ITCH 5.0 day through FlatBook.
//
// Reconstruction is mechanical: 'A'/'F' insert resting orders, 'E'/'C'/'X'
// reduce, 'D' deletes, 'U' replaces. The matcher is deliberately NOT run --
// the feed already tells us every execution, and pre-open adds legitimately
// cross. What the replay *proves*:
//
//   F1  every E/C/X/D/U resolves against an order we are tracking, with
//       enough shares (a parser or book bug breaks this within seconds)
//   F2  the reconstructed book is never crossed during continuous trading
//       (between system events 'Q' and 'M') -- NASDAQ's displayed book
//       can't cross itself, so if ours does, the bug is ours
//   F3  top-of-book checkpoints are printable against the public record
//
// Usage: replay <file.gz> [SYM1,SYM2,...]

#include "matchbox/flat_book.hpp"
#include "matchbox/itch.hpp"

#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace matchbox;

namespace {

struct SymStats {
    std::string name;
    std::unique_ptr<FlatBook> book;
    u64 adds = 0, execs = 0, exec_shares = 0, cancels = 0, deletes = 0,
        replaces = 0, missing_refs = 0, crossed_events = 0;
    i64 max_orders = 0;
};

std::string fmt_px(i64 p) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%lld.%04lld", (long long)(p / 10000),
                  (long long)(p % 10000));
    return buf;
}

std::string fmt_ts(u64 ns) {
    u64 s = ns / 1000000000ULL;
    char buf[16];
    std::snprintf(buf, sizeof buf, "%02llu:%02llu:%02llu",
                  (unsigned long long)(s / 3600),
                  (unsigned long long)((s / 60) % 60),
                  (unsigned long long)(s % 60));
    return buf;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: replay <file.gz> [SYM1,SYM2,...]\n");
        return 2;
    }
    std::string path = argv[1];
    std::string syms = argc > 2 ? argv[2] : "AAPL,MSFT,TSLA,SPY";

    // requested symbol set
    std::vector<std::string> wanted;
    for (std::size_t i = 0, j; i < syms.size(); i = j + 1) {
        j = syms.find(',', i);
        if (j == std::string::npos) j = syms.size();
        wanted.emplace_back(syms.substr(i, j - i));
    }

    std::vector<int> locate_to_slot(1 << 16, -1);
    std::vector<SymStats> stats;

    itch::GzFeed feed(path);
    u64 n_msgs = 0, n_tracked = 0;
    u64 market_open_ts = 0, market_close_ts = 0;
    bool continuous = false;
    u64 next_checkpoint = 10 * 3600ULL * 1000000000ULL;   // hourly from 10:00

    std::vector<u64> type_counts(256, 0);

    auto t0 = std::chrono::steady_clock::now();
    std::size_t len;
    while (const unsigned char* m = feed.next(len)) {
        ++n_msgs;
        type_counts[m[0]]++;
        switch (m[0]) {
        case 'R': {
            auto d = itch::StockDirectory::parse(m);
            for (std::size_t k = 0; k < wanted.size(); ++k)
                if (wanted[k] == d.stock) {
                    locate_to_slot[d.locate] = static_cast<int>(stats.size());
                    stats.push_back({wanted[k],
                                     std::make_unique<FlatBook>(20),
                                     0, 0, 0, 0, 0, 0, 0, 0, 0});
                }
            break;
        }
        case 'S': {
            auto e = itch::SystemEvent::parse(m);
            if (e.code == 'Q') { continuous = true;  market_open_ts = e.ts; }
            if (e.code == 'M') { continuous = false; market_close_ts = e.ts; }
            break;
        }
        case 'A': case 'F': {
            auto a = itch::AddOrder::parse(m);
            int s = locate_to_slot[a.locate];
            if (s < 0) break;
            ++n_tracked;
            SymStats& st = stats[s];
            st.book->insert_resting(a.ref, a.side, a.price, a.shares);
            ++st.adds;
            st.max_orders = std::max<i64>(st.max_orders,
                                          (i64)st.book->order_count());
            goto post_event_checks;
        }
        case 'E': case 'C': {
            auto e = itch::OrderExecuted::parse(m);
            int s = locate_to_slot[e.locate];
            if (s < 0) break;
            ++n_tracked;
            stats[s].execs++;
            stats[s].exec_shares += (u64)e.shares;
            if (!stats[s].book->reduce(e.ref, e.shares)) stats[s].missing_refs++;
            goto post_event_checks;
        }
        case 'X': {
            auto x = itch::OrderCancel::parse(m);
            int s = locate_to_slot[x.locate];
            if (s < 0) break;
            ++n_tracked;
            stats[s].cancels++;
            if (!stats[s].book->reduce(x.ref, x.shares)) stats[s].missing_refs++;
            goto post_event_checks;
        }
        case 'D': {
            auto d = itch::OrderDelete::parse(m);
            int s = locate_to_slot[d.locate];
            if (s < 0) break;
            ++n_tracked;
            stats[s].deletes++;
            if (!stats[s].book->cancel(d.ref)) stats[s].missing_refs++;
            goto post_event_checks;
        }
        case 'U': {
            auto u = itch::OrderReplace::parse(m);
            int s = locate_to_slot[u.locate];
            if (s < 0) break;
            ++n_tracked;
            stats[s].replaces++;
            if (!stats[s].book->replace_resting(u.old_ref, u.new_ref,
                                                u.price, u.shares))
                stats[s].missing_refs++;
            goto post_event_checks;
        }
        default:
            break;
        }
        continue;

    post_event_checks:
        // F2: during continuous trading the displayed book must never cross
        if (continuous) {
            // only check the symbol touched by this message; find it cheaply:
            // (we jumped here from a tracked-symbol case; locate is at m+1)
            int s = locate_to_slot[itch::be16(m + 1)];
            if (s >= 0) {
                auto bb = stats[s].book->best_bid();
                auto ba = stats[s].book->best_ask();
                if (bb && ba && *bb >= *ba) stats[s].crossed_events++;
            }
        }
        // F3: hourly top-of-book checkpoints
        {
            u64 ts = itch::be48(m + 5);
            if (ts >= next_checkpoint && ts < 16 * 3600ULL * 1000000000ULL) {
                std::printf("checkpoint %s:\n", fmt_ts(ts).c_str());
                for (auto& st : stats) {
                    auto bb = st.book->best_bid();
                    auto ba = st.book->best_ask();
                    std::printf("  %-5s bid %s  ask %s  (%zu live orders)\n",
                                st.name.c_str(),
                                bb ? fmt_px(*bb).c_str() : "-",
                                ba ? fmt_px(*ba).c_str() : "-",
                                st.book->order_count());
                }
                next_checkpoint += 3600ULL * 1000000000ULL;
            }
        }
    }
    auto t1 = std::chrono::steady_clock::now();
    double secs = std::chrono::duration<double>(t1 - t0).count();

    std::printf("\n==== replay report: %s ====\n", path.c_str());
    std::printf("messages: %" PRIu64 " total, %" PRIu64 " for tracked symbols\n",
                n_msgs, n_tracked);
    std::printf("uncompressed feed: %.2f GB\n", feed.raw_bytes_out() / 1e9);
    std::printf("wall time: %.1f s  |  throughput: %.1f M msgs/s\n",
                secs, n_msgs / secs / 1e6);
    std::printf("market open %s, close %s\n",
                fmt_ts(market_open_ts).c_str(), fmt_ts(market_close_ts).c_str());
    std::printf("\nmessage mix: A=%" PRIu64 " F=%" PRIu64 " E=%" PRIu64
                " C=%" PRIu64 " X=%" PRIu64 " D=%" PRIu64 " U=%" PRIu64
                " P=%" PRIu64 "\n",
                type_counts['A'], type_counts['F'], type_counts['E'],
                type_counts['C'], type_counts['X'], type_counts['D'],
                type_counts['U'], type_counts['P']);

    for (auto& st : stats) {
        std::printf("\n%s:\n", st.name.c_str());
        std::printf("  adds %" PRIu64 "  execs %" PRIu64 " (%" PRIu64
                    " shares)  partial-cancels %" PRIu64 "  deletes %" PRIu64
                    "  replaces %" PRIu64 "\n",
                    st.adds, st.execs, st.exec_shares, st.cancels, st.deletes,
                    st.replaces);
        std::printf("  peak live orders: %lld  end-of-feed live: %zu\n",
                    (long long)st.max_orders, st.book->order_count());
        std::printf("  F1 missing refs: %" PRIu64 "   F2 crossed during "
                    "continuous: %" PRIu64 "\n",
                    st.missing_refs, st.crossed_events);
    }
    return 0;
}
