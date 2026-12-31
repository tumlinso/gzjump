// SPDX-License-Identifier: Apache-2.0
// Adapted from CellShard (9f0a57f) for gzrange.
#pragma once

#include <gzrange/checkpoint.hh>
#if defined(GZRANGE_LIBDEFLATE_CRC)
#include <libdeflate.h>
#endif

namespace gzrange {

// The point is valid during the callback only. Returning false aborts the scan.
using Emit = bool (*)(void*, const Checkpoint&) noexcept;

// Sequential validation and checkpointing of one complete gzip file.
// A failed read requires rewind. Verify finish before trusting a new index.
class Scan {
public:
    // The scan owns both I/O buffers and the inflater, never the descriptor.
    Scan() noexcept = default;
    ~Scan() noexcept;
    Scan(const Scan&) = delete;
    Scan& operator=(const Scan&) = delete;

    // Borrow a seekable descriptor and callback context. Emit the first block
    // and later block starts at least checkpoint_spacing_bytes decoded bytes apart.
    // UINT64_MAX requests just the first point and continuous inflation thereafter.
    [[nodiscard]] bool initialize(int fd, uint64_t checkpoint_spacing_bytes, Emit emit, void *context) noexcept;
    // Start another member at byte zero, keeping the initialized decoder storage.
    [[nodiscard]] bool rewind(int fd) noexcept;
    // Supply count writable bytes disjoint from the scanner or null to skip.
    // Large spans decode directly into out. Discard partial writes on failure.
    // A short successful read denotes verified EOF.
    [[nodiscard]] bool read(void *out, size_t count, size_t &got) noexcept;
    // Check that the caller consumed the entire member. Rewind after failure.
    [[nodiscard]] bool finish() noexcept;
    // Totals since initialization or the last rewind.
    Stats stats() const noexcept { return stats_; }

private:
    // Inflate into either the staging buffer or a caller span until output or EOF.
    bool decode(unsigned char *out, uInt capacity, size_t &produced) noexcept;
    // Verify the member trailer and reject additional members or trailing data.
    bool verify_end() noexcept;

    z_stream stream_{};
    int fd_ = -1;
    Emit emit_ = nullptr;
    void *context_ = nullptr;
    uint64_t input_end_ = 0, last_checkpoint_ = 0, checkpoint_spacing_bytes_ = 0;
    Stats stats_{};
    size_t next_ = 0, size_ = 0;
    bool indexed_ = false, ended_ = false, failed_ = false;
    uint32_t crc_ = 0;
    unsigned char input_[io_bytes], output_[io_bytes];
};

inline Scan::~Scan() noexcept {
    if (stream_.state) inflateEnd(&stream_);
}

inline bool Scan::initialize(int fd, uint64_t checkpoint_spacing_bytes, Emit emit, void *context) noexcept {
    if (fd < 0 || !emit || stream_.state || inflateInit2(&stream_, MAX_WBITS + 16) != Z_OK)
        return false;
    fd_ = fd;
    checkpoint_spacing_bytes_ = checkpoint_spacing_bytes;
    emit_ = emit;
    context_ = context;
    return true;
}

inline bool Scan::rewind(int fd) noexcept {
    if (fd < 0 || !stream_.state || inflateReset2(&stream_, MAX_WBITS + 16) != Z_OK) return false;
    fd_ = fd;
    stream_.avail_in = 0;
    input_end_ = last_checkpoint_ = 0;
    stats_ = {};
    next_ = size_ = 0;
    indexed_ = ended_ = failed_ = false;
    crc_ = 0;
    return true;
}

inline bool Scan::verify_end() noexcept {
#if defined(GZRANGE_LIBDEFLATE_CRC)
    // Raw inflation leaves the little-endian CRC32 and ISIZE in the input.
    // Either word can straddle refills. ISIZE is modulo 2^32.
    uint32_t trailer[2]{};
    for (unsigned i = 0; i < 8; ++i) {
        if (!detail::refill(stream_, fd_, input_end_, input_, stats_)) return false;
        trailer[i / 4] |= uint32_t(*stream_.next_in++) << (8 * (i % 4));
        --stream_.avail_in;
    }
    if (trailer[0] != crc_ || trailer[1] != uint32_t(stats_.decoded_bytes)) return false;
#endif
    unsigned char extra;
    return indexed_ && !stream_.avail_in && detail::read_bytes(fd_, input_end_, &extra, 1) == 0;
}

inline bool Scan::decode(unsigned char *out, uInt capacity, size_t &produced) noexcept {
    produced = 0;
    while (!produced && !ended_) {
        if (!detail::refill(stream_, fd_, input_end_, input_, stats_)) return false;
        stream_.next_out = out;
        stream_.avail_out = capacity;
        const bool continuous = indexed_ && checkpoint_spacing_bytes_ == UINT64_MAX;
        const int status = inflate(&stream_, continuous ? Z_NO_FLUSH : Z_BLOCK);
        if (status != Z_OK && status != Z_STREAM_END) return false;
        produced = capacity - stream_.avail_out;
        stats_.decoded_bytes += produced;
#if defined(GZRANGE_LIBDEFLATE_CRC)
        if (produced) crc_ = libdeflate_crc32(crc_, out, produced);
#endif

        // At a block boundary, data_type exposes the held bits in the last consumed byte.
        if (!continuous && (stream_.data_type & 192) == 128 &&
            (!indexed_ || stats_.decoded_bytes - last_checkpoint_ >= checkpoint_spacing_bytes_)) {
            Checkpoint point{};
            uInt history_size = 0;
            if (inflateGetDictionary(&stream_, point.history, &history_size) != Z_OK) return false;
            point.decoded = stats_.decoded_bytes;
            point.compressed = input_end_ - stream_.avail_in;
            point.bits = uint32_t(stream_.data_type & 7);
            point.history_size = uint32_t(history_size);
            if (!emit_(context_, point)) return false;
#if defined(GZRANGE_LIBDEFLATE_CRC)
            // Z_BLOCK stops after zlib validates the entire gzip header, including
            // optional fields and FHCRC. Switch at this byte-aligned boundary so
            // only libdeflate computes the payload checksum.
            if (!indexed_ && (point.bits || produced || inflateReset2(&stream_, -MAX_WBITS) != Z_OK))
                return false;
#endif
            last_checkpoint_ = point.decoded;
            indexed_ = true;
        }
        if (status == Z_STREAM_END) {
            if (!verify_end()) return false;
            ended_ = true;
        }
    }
    return true;
}

inline bool Scan::read(void *out, size_t count, size_t &got) noexcept {
    got = 0;
    if (fd_ < 0 || failed_) return false;
    auto *dst = static_cast<unsigned char*>(out);
    while (got < count) {
        if (next_ == size_) {
            if (ended_) break;
            const size_t remaining = count - got;
            const bool direct = dst && remaining >= io_bytes;
            const uInt capacity = direct ? (remaining > UINT_MAX ? UINT_MAX : uInt(remaining)) : io_bytes;
            size_t produced;
            if (!decode(direct ? dst + got : output_, capacity, produced)) {
                failed_ = true;
                return false;
            }
            if (direct) {
                got += produced;
                continue;
            }
            next_ = 0;
            size_ = produced;
        }
        if (next_ == size_) break;
        const size_t available = size_ - next_;
        const size_t take = count - got < available ? count - got : available;
        if (dst) __builtin_memcpy(dst + got, output_ + next_, take);
        next_ += take;
        got += take;
    }
    return true;
}

inline bool Scan::finish() noexcept {
    size_t got;
    if (read(nullptr,1,got) && !got) return true;
    failed_ = true;
    return false;
}

} // namespace gzrange
