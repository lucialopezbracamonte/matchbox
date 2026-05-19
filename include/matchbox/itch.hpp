#pragma once
// Streaming NASDAQ TotalView-ITCH 5.0 reader.
//
// The feed is a sequence of [2-byte big-endian length][message] frames; the
// first byte of each message is its type. All integers are big-endian;
// timestamps are 48-bit nanoseconds since midnight; prices are 32-bit with
// four implied decimal places (1 unit = $0.0001).
//
// The file on disk is gzip-compressed (a full day is ~12 GB raw), so this
// reader inflates through zlib in a streaming fashion -- the uncompressed
// day never touches disk or memory at once. Handles multi-member gzip
// (inflateReset on Z_STREAM_END) for robustness.
//
// Reference: "NASDAQ TotalView-ITCH 5.0" specification, Nasdaq, 2014.

#include "types.hpp"

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include <zlib.h>

namespace matchbox::itch {

// ---- big-endian field readers ----------------------------------------------

inline u64 be16(const unsigned char* p) { return (u64(p[0]) << 8) | p[1]; }
inline u64 be32(const unsigned char* p) {
    return (u64(p[0]) << 24) | (u64(p[1]) << 16) | (u64(p[2]) << 8) | p[3];
}
inline u64 be48(const unsigned char* p) {
    return (be16(p) << 32) | be32(p + 2);
}
inline u64 be64(const unsigned char* p) {
    return (be32(p) << 32) | be32(p + 4);
}

// ---- streaming gzip frame reader --------------------------------------------

class GzFeed {
public:
    explicit GzFeed(const std::string& path)
        : file_(std::fopen(path.c_str(), "rb")) {
        if (!file_) throw std::runtime_error("cannot open " + path);
        std::memset(&z_, 0, sizeof z_);
        if (inflateInit2(&z_, 15 + 16) != Z_OK)   // 15+16 = gzip wrapper
            throw std::runtime_error("inflateInit2 failed");
        in_.resize(1 << 20);
        out_.resize(1 << 22);
    }

    ~GzFeed() {
        inflateEnd(&z_);
        if (file_) std::fclose(file_);
    }

    GzFeed(const GzFeed&) = delete;
    GzFeed& operator=(const GzFeed&) = delete;

    // Next framed message; returns nullptr at clean end of feed.
    // The pointer is valid until the next call. len_out = message length.
    const unsigned char* next(std::size_t& len_out) {
        if (!ensure(2)) return nullptr;
        std::size_t len = static_cast<std::size_t>(be16(&out_[pos_]));
        if (!ensure(2 + len)) throw std::runtime_error("truncated final frame");
        const unsigned char* msg = &out_[pos_ + 2];
        pos_ += 2 + len;
        len_out = len;
        return msg;
    }

    u64 raw_bytes_out() const { return total_out_; }

private:
    std::FILE* file_;
    z_stream z_{};
    std::vector<unsigned char> in_, out_;
    std::size_t pos_ = 0, avail_ = 0;   // window of decoded bytes in out_
    bool eof_ = false;
    u64 total_out_ = 0;

    // make at least n decoded bytes available at out_[pos_..]
    bool ensure(std::size_t n) {
        while (avail_ - pos_ < n) {
            if (pos_ > 0) {                       // compact
                std::memmove(out_.data(), out_.data() + pos_, avail_ - pos_);
                avail_ -= pos_;
                pos_ = 0;
            }
            if (eof_) return avail_ >= n;
            if (z_.avail_in == 0) {
                std::size_t got = std::fread(in_.data(), 1, in_.size(), file_);
                if (got == 0) { eof_ = true; continue; }
                z_.next_in = in_.data();
                z_.avail_in = static_cast<uInt>(got);
            }
            z_.next_out = out_.data() + avail_;
            z_.avail_out = static_cast<uInt>(out_.size() - avail_);
            int rc = inflate(&z_, Z_NO_FLUSH);
            std::size_t produced = (out_.size() - avail_) - z_.avail_out;
            avail_ += produced;
            total_out_ += produced;
            if (rc == Z_STREAM_END) {
                if (inflateReset(&z_) != Z_OK) eof_ = true;   // multi-member
                if (z_.avail_in == 0 && std::feof(file_)) eof_ = true;
            } else if (rc != Z_OK && rc != Z_BUF_ERROR) {
                throw std::runtime_error("inflate error " + std::to_string(rc));
            }
        }
        return true;
    }
};

// ---- decoded message views ---------------------------------------------------
// Only the fields replay needs; offsets per the ITCH 5.0 spec (offset 0 = the
// message-type byte).

struct AddOrder {              // 'A' (and 'F', which appends an MPID)
    u64  locate, ts, ref;
    Side side;
    i64  shares, price;
    static AddOrder parse(const unsigned char* m) {
        return {be16(m + 1), be48(m + 5), be64(m + 11),
                m[19] == 'B' ? Side::Buy : Side::Sell,
                static_cast<i64>(be32(m + 20)),
                static_cast<i64>(be32(m + 32))};
    }
};

struct OrderExecuted {         // 'E' ('C' shares the prefix; price ignored for book state)
    u64 locate, ts, ref;
    i64 shares;
    static OrderExecuted parse(const unsigned char* m) {
        return {be16(m + 1), be48(m + 5), be64(m + 11),
                static_cast<i64>(be32(m + 19))};
    }
};

struct OrderCancel {           // 'X' (partial cancel)
    u64 locate, ts, ref;
    i64 shares;
    static OrderCancel parse(const unsigned char* m) {
        return {be16(m + 1), be48(m + 5), be64(m + 11),
                static_cast<i64>(be32(m + 19))};
    }
};

struct OrderDelete {           // 'D'
    u64 locate, ts, ref;
    static OrderDelete parse(const unsigned char* m) {
        return {be16(m + 1), be48(m + 5), be64(m + 11)};
    }
};

struct OrderReplace {          // 'U'
    u64 locate, ts, old_ref, new_ref;
    i64 shares, price;
    static OrderReplace parse(const unsigned char* m) {
        return {be16(m + 1), be48(m + 5), be64(m + 11), be64(m + 19),
                static_cast<i64>(be32(m + 27)),
                static_cast<i64>(be32(m + 31))};
    }
};

struct StockDirectory {        // 'R'
    u64 locate;
    char stock[9];             // space-padded on the wire, NUL-terminated here
    static StockDirectory parse(const unsigned char* m) {
        StockDirectory d{be16(m + 1), {}};
        std::memcpy(d.stock, m + 11, 8);
        d.stock[8] = '\0';
        for (int i = 7; i >= 0 && d.stock[i] == ' '; --i) d.stock[i] = '\0';
        return d;
    }
};

struct SystemEvent {           // 'S'
    u64 ts;
    char code;                 // O,S,Q,M,E,C  (Q = market open, M = market close)
    static SystemEvent parse(const unsigned char* m) {
        return {be48(m + 5), static_cast<char>(m[11])};
    }
};

} // namespace matchbox::itch
