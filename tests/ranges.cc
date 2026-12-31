// SPDX-License-Identifier: Apache-2.0
// Adapted from CellShard (9f0a57f) for gzrange.
#include <gzrange/scan.hh>
#include <gzrange/cursor.hh>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

using namespace gzrange;
using Bytes = std::vector<unsigned char>;
using Points = std::vector<Checkpoint>;

static void check(bool valid) {
    if (!valid) std::abort();
}

// Generate a gzip member independently with the ordinary zlib writer.
static Bytes encode(const Bytes &src) {
    z_stream z{};
    check(deflateInit2(&z,4,Z_DEFLATED,MAX_WBITS+16,8,Z_DEFAULT_STRATEGY) == Z_OK);
    Bytes bytes(deflateBound(&z,src.size()));
    z.next_in = const_cast<Bytef*>(src.data());
    z.avail_in = uInt(src.size());
    z.next_out = bytes.data();
    z.avail_out = uInt(bytes.size());
    check(deflate(&z,Z_FINISH) == Z_STREAM_END);
    bytes.resize(z.total_out);
    check(deflateEnd(&z) == Z_OK);
    return bytes;
}

static bool emit(void *context, const Checkpoint &point) noexcept {
    auto &points = *static_cast<Points*>(context);
    if (points.size() == points.capacity()) return false;
    points.push_back(point);
    return true;
}

// Pad a gzip filename across a refill and split the trailer at a chosen byte.
// The header checksum is independent of the payload checksum.
static Bytes split_trailer(const Bytes &original, size_t split) {
    Bytes payload(original);
    const size_t padded = payload.size() + 2 - 8 + split;
    const size_t name = 2*io_bytes - padded % io_bytes;
    payload[3] = 0x0a; // FNAME and FHCRC
    payload.insert(payload.begin()+10,name+2,'a');
    payload[10+name-1] = 0;
    const uLong crc = crc32(0,payload.data(),uInt(10+name));
    payload[10+name] = static_cast<unsigned char>(crc);
    payload[11+name] = static_cast<unsigned char>(crc >> 8);
    check((payload.size()-8+split) % io_bytes == 0);
    return payload;
}

// Reuse a single decoder across failures, small buffered reads, skips and
// direct writes, including a request extending past the last payload byte.
static void check_continuous(const Bytes &src) {
    auto encoded = encode(src);
    Scan scan;
    Points points;
    points.reserve(1);
    Bytes copy(src.size()+1);
    bool first = true;
    auto verify = [&](const Bytes &bytes, bool valid, bool mixed = false) {
        auto *file = std::tmpfile();
        check(file && std::fwrite(bytes.data(),1,bytes.size(),file) == bytes.size());
        check(std::fflush(file) == 0);
        const int fd = fileno(file);
        points.clear();
        check(first ? scan.initialize(fd,UINT64_MAX,emit,&points) : scan.rewind(fd));
        first = false;
        size_t n, start = 0;
        if (mixed) {
            check(scan.read(copy.data(),7,n) && n == 7);
            check(!std::memcmp(src.data(),copy.data(),7));
            check(scan.read(nullptr,47,n) && n == 47);
            start = 54;
        }
        const bool ok = scan.read(copy.data()+start,copy.size()-start,n);
        check(ok == valid);
        if (valid) {
            check(n == src.size()-start && scan.finish());
            check(points.size() == 1 && !points[0].decoded && !points[0].bits);
            check(scan.stats().decoded_bytes == src.size() && scan.stats().compressed_bytes == bytes.size());
            if (n) check(!std::memcmp(copy.data()+start,src.data()+start,n));
        } else check(!scan.finish());
        check(std::fclose(file) == 0);
    };
    verify(encoded,true);
    if (!src.empty()) verify(encoded,true,true);
    for (size_t split : {0, 3, 5, 8}) verify(split_trailer(encoded,split),true);
    auto damaged = split_trailer(encoded,3);
    for (size_t at : {size_t(10), damaged.size()-8, damaged.size()-1}) {
        damaged[at] ^= 1;
        verify(damaged,false);
        damaged[at] ^= 1;
    }
    damaged.pop_back();
    verify(damaged,false);
    damaged = encoded;
    damaged.insert(damaged.end(),encoded.begin(),encoded.end());
    verify(damaged,false);
    verify(encoded,true);
}

static void check_seek(const Bytes &src) {
    auto encoded = encode(src);
    auto *file = std::tmpfile();
    check(file && std::fwrite(encoded.data(),1,encoded.size(),file) == encoded.size());
    check(std::fflush(file) == 0);
    const int fd = fileno(file);
    Points points;
    points.reserve(32);
    Scan scan;
    check(scan.initialize(fd,65536,emit,&points));
    Bytes copy(src.size());
    size_t n;
    check(scan.read(copy.data(),io_bytes,n) && n == io_bytes);
    check(!points.empty() && !points.front().decoded);
    Cursor cursor;
    unsigned char discard[io_bytes];
    check(!cursor.initialize(fd,discard,sizeof(discard)-1));
    check(cursor.initialize(fd,discard,sizeof(discard)));
    // Published checkpoints are usable before the scan reaches the trailer.
    check(cursor.read_at(points.front(),17,copy.data()+17,4096));
    check(scan.read(copy.data()+io_bytes,copy.size()-io_bytes,n));
    check(n == src.size()-io_bytes && scan.finish() && copy == src && points.size() > 5);
    check(scan.stats().decoded_bytes == src.size() && scan.stats().compressed_bytes == encoded.size());
    for (size_t i = points.size(); i--;) {
        const auto &p = points[i];
        check(preceding(points.data(),points.size(),p.decoded) == &p);
        if (p.decoded) check(preceding(points.data(),points.size(),p.decoded-1) == &points[i-1]);
        if (p.decoded+8192 > src.size()) continue;
        check(cursor.read_at(p,p.decoded+31,copy.data(),4096));
        check(cursor.read_at(p,p.decoded+4127,copy.data()+4096,4065));
        check(!std::memcmp(copy.data(),src.data()+p.decoded+31,8161));
    }
    check(!preceding(nullptr,0,1));
    check(!cursor.read_at(points[1],0,copy.data(),1));
    check(!cursor.read_at(points[0],src.size()-1,copy.data(),2));
    check(cursor.read_at(points[0],0,copy.data(),19));
    check(!std::memcmp(copy.data(),src.data(),19));
    points.clear();
    check(scan.rewind(fd) && scan.read(nullptr,src.size(),n) && n == src.size() && scan.finish());
    check(scan.rewind(fd) && !scan.finish() && !scan.finish());
    // A valid first member followed by garbage must fail full verification.
    check(std::fputc(1,file) == 1 && std::fflush(file) == 0);
    points.clear();
    check(scan.rewind(fd));
    check(!scan.read(nullptr,src.size()+1,n));
    check(std::fclose(file) == 0);
}

int main() {
    static_assert(sizeof(Checkpoint) == 32792);
    std::mt19937 gen(0);
    Bytes bytes(1024*1024);
    for (auto &b : bytes) b = gen()%5 ? 0 : static_cast<unsigned char>(gen());
    check_continuous({});
    check_continuous(bytes);
    check_seek(bytes);
}
