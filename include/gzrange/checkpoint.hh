// SPDX-License-Identifier: Apache-2.0
// Adapted from CellShard (9f0a57f) for gzrange.
#pragma once

#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>
#include <zlib.h>

namespace gzrange {

inline constexpr uint32_t history_bytes = 32768;
inline constexpr size_t io_bytes = 256*1024;

// Position immediately before a DEFLATE block. The compressed offset includes
// the last partially consumed byte. The bits field counts its unused high bits.
// The history buffer holds history_size preceding decoded bytes, oldest first.
struct Checkpoint {
    uint64_t decoded, compressed;
    uint32_t bits, history_size;
    unsigned char history[history_bytes];
};

// Physical input (including read-ahead) and inflated bytes (including skips).
struct Stats {
    uint64_t compressed_bytes = 0, decoded_bytes = 0;
};

// Find the last restart point at or before a decoded offset. Points
// must belong to one file and be ordered by decoded position.
inline const Checkpoint *preceding(const Checkpoint *points, size_t count, uint64_t offset) noexcept {
    size_t first = 0;
    while (first < count) {
        const size_t mid = first+(count-first)/2;
        if (points[mid].decoded <= offset) first = mid+1;
        else count = mid;
    }
    return first ? points+first-1 : nullptr;
}

namespace detail {

// Read at a byte offset without moving the descriptor shared by other readers.
inline ssize_t read_bytes(int fd, uint64_t offset, unsigned char *out, size_t count) noexcept {
    static_assert(sizeof(off_t) >= sizeof(int64_t));
    if (offset > uint64_t(INT64_MAX)) return -1;
    ssize_t got;
    do { got = pread(fd, out, count, off_t(offset)); } while (got < 0 && errno == EINTR);
    return got;
}

// Keep unconsumed input. Otherwise read the next block and count physical I/O.
inline bool refill(z_stream &stream, int fd, uint64_t &end, unsigned char *input,
            Stats &stats) noexcept {
    if (stream.avail_in) return true;
    const ssize_t got = read_bytes(fd, end, input, io_bytes);
    if (got <= 0) return false;
    end += uint64_t(got);
    stats.compressed_bytes += uint64_t(got);
    stream.next_in = input;
    stream.avail_in = uInt(got);
    return true;
}

} // namespace detail

} // namespace gzrange
