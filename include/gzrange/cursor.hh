// SPDX-License-Identifier: Apache-2.0
// Adapted from CellShard (9f0a57f) for gzrange.
#pragma once

#include <gzrange/checkpoint.hh>

namespace gzrange {

// Random access from a published checkpoint in an unchanged file. A cursor
// may run while the scan continues. Only the scan checks the member trailer.
class Cursor {
public:
    // The cursor owns its compressed input buffer and decoder.
    Cursor() noexcept = default;
    ~Cursor() noexcept;
    Cursor(const Cursor&) = delete;
    Cursor& operator=(const Cursor&) = delete;

    // Borrow a descriptor and at least io_bytes of disjoint scratch until destruction.
    [[nodiscard]] bool initialize(int fd, unsigned char *discard, size_t capacity) noexcept;
    // After initialization, reuse decoder storage for another file. Reset position and counters.
    void rebind(int fd) noexcept { fd_ = fd; started_ = false; stats_ = {}; }
    // Read exactly count bytes at the decoded offset. The checkpoint must
    // belong to this file and precede the range. On failure discard the output.
    [[nodiscard]] bool read_at(const Checkpoint&, uint64_t offset, void *out, size_t count) noexcept;
    // Totals since initialization or the last rebind.
    Stats stats() const noexcept { return stats_; }

private:
    // Seed a raw DEFLATE decoder with the preceding bits and history.
    bool restart(const Checkpoint&) noexcept;
    // Advance by count decoded bytes, failing on a short read.
    bool decode(unsigned char *out, size_t count) noexcept;

    z_stream stream_{};
    int fd_ = -1;
    uint64_t input_end_ = 0, decoded_ = 0;
    Stats stats_{};
    bool started_ = false, ended_ = false;
    unsigned char *discard_ = nullptr;
    unsigned char input_[io_bytes];
};

inline Cursor::~Cursor() noexcept {
    if (stream_.state) inflateEnd(&stream_);
}

inline bool Cursor::initialize(int fd, unsigned char *discard, size_t capacity) noexcept {
    if (fd < 0 || !discard || capacity < io_bytes || stream_.state || inflateInit2(&stream_, -MAX_WBITS) != Z_OK) return false;
    // A one-byte dictionary provisions the full zlib window. The first restart resets it.
    const unsigned char seed = 0;
    if (inflateSetDictionary(&stream_, &seed, 1) != Z_OK) return false;
    fd_ = fd;
    discard_ = discard;
    return true;
}

inline bool Cursor::restart(const Checkpoint &point) noexcept {
    if (inflateReset(&stream_) != Z_OK) return false;
    stream_.avail_in = 0;
    if (point.bits) {
        unsigned char previous;
        if (detail::read_bytes(fd_, point.compressed - 1, &previous, 1) != 1) return false;
        ++stats_.compressed_bytes;
        if (inflatePrime(&stream_, int(point.bits), previous >> (8 - point.bits)) != Z_OK)
            return false;
    }
    if (point.history_size &&
        inflateSetDictionary(&stream_, point.history, point.history_size) != Z_OK) return false;
    input_end_ = point.compressed;
    decoded_ = point.decoded;
    ended_ = false;
    return true;
}

inline bool Cursor::decode(unsigned char *out, size_t count) noexcept {
    while (count) {
        if (ended_ || !detail::refill(stream_, fd_, input_end_, input_, stats_)) return false;
        const uInt capacity = count > UINT_MAX ? UINT_MAX : uInt(count);
        stream_.next_out = out;
        stream_.avail_out = capacity;
        const int status = inflate(&stream_, Z_NO_FLUSH);
        if (status != Z_OK && status != Z_STREAM_END) return false;
        const uInt produced = capacity - stream_.avail_out;
        stats_.decoded_bytes += produced;
        decoded_ += produced;
        out += produced;
        count -= produced;
        ended_ = status == Z_STREAM_END;
    }
    return true;
}

inline bool Cursor::read_at(const Checkpoint &point, uint64_t offset,
                         void *out, size_t count) noexcept {
    if (fd_ < 0 || !discard_ || point.decoded > offset || point.compressed > uint64_t(INT64_MAX) ||
        point.bits > 7 || (point.bits && !point.compressed) ||
        point.history_size > history_bytes || count > UINT64_MAX - offset || (count && !out))
        return false;
    if (!count) return true;
    if (!started_ || offset < decoded_ || decoded_ < point.decoded) {
        started_ = restart(point);
        if (!started_) return false;
    }
    while (decoded_ < offset) {
        const uint64_t skip = offset - decoded_;
        if (!decode(discard_, skip < io_bytes ? size_t(skip) : io_bytes)) {
            started_ = false;
            return false;
        }
    }
    started_ = decode(static_cast<unsigned char*>(out), count);
    return started_;
}

} // namespace gzrange
