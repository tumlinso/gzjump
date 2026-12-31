# gzrange

Read byte ranges in an ordinary gzip file without recompressing it.
Build a small index while you read the file once. Later reads resume
at a DEFLATE block boundary and decode forward to the requested byte.

Header-only C++20. Requires zlib and POSIX `pread` with 64-bit file offsets.
Supports one gzip member per file.

## Index while reading

[Scan](include/gzrange/scan.hh) borrows a seekable descriptor. Its callback
receives a temporary [Checkpoint](include/gzrange/checkpoint.hh). Copy each
point you want to keep. This example uses a fixed capacity and stops if full.

```cpp
#include <gzrange/scan.hh>

struct Index {
    gzrange::Checkpoint *points;
    size_t capacity, count = 0;
};

bool save(void *context, const gzrange::Checkpoint &point) noexcept {
    auto &index = *static_cast<Index *>(context);
    if (index.count == index.capacity) return false;
    index.points[index.count++] = point;
    return true;
}

bool build(int fd, Index &index) {
    index.count = 0;
    gzrange::Scan scan;
    if (!scan.initialize(fd, 16u << 20, save, &index)) return false;
    unsigned char buffer[65536];
    size_t n;
    do {
        if (!scan.read(buffer, sizeof(buffer), n)) return false;
        // Process the n decoded bytes here.
    } while (n);
    return scan.finish();
}
```

Spacing is a minimum in decoded bytes. Each point stores up to 32 KiB of
history. At 16 MiB spacing, the history costs about 0.2% of decoded size.
Use `UINT64_MAX` for just the initial checkpoint. Pass a null destination
to skip bytes. `finish()` checks that all decoded bytes were consumed and
the trailer was verified. Truncation, a bad checksum, trailing bytes or a
second member fail validation. Discard an index if its scan fails.

## Read a range

```cpp
#include <gzrange/cursor.hh>

bool fetch(int fd, const Index &index, uint64_t offset, void *out, size_t count) {
    const auto *point = gzrange::preceding(index.points,index.count,offset);
    gzrange::Cursor cursor;
    unsigned char scratch[gzrange::io_bytes];
    return point && cursor.initialize(fd,scratch,sizeof(scratch)) &&
           cursor.read_at(*point,offset,out,count);
}
```

Keep a cursor and its scratch buffer per worker for repeated reads. Cursors
reuse decoder state for nearby forward requests. They can share a descriptor
without changing its file position. Both scanner and cursor expose `stats()`
for compressed and decoded byte counts.

Use trusted checkpoints from the same unchanged file. The application owns
the index, its storage and its association with the source. A range read
does not verify the whole file. Discard the destination on failure.

A scanner contains two 256 KiB buffers. A cursor contains one and borrows
another for skipped bytes. Use long-lived storage on small thread stacks.
zlib manages its own decoder allocations.

## Use

The [complete example](examples/read_range.cc) keeps one checkpoint and
prints 16 bytes at decoded offset 32.

```sh
c++ -std=c++20 -Iinclude examples/read_range.cc -lz -o read_range
printf '0123456789abcdef0123456789abcdef0123456789abcdef' | gzip -c > example.gz
./read_range example.gz
```

With CMake 3.21 or newer, use `add_subdirectory(gzrange)` or install and
use `find_package(gzrange CONFIG REQUIRED)`. Link `gzrange::gzrange`.

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
cmake --install build --prefix "$PWD/build/site"
```

For optional libdeflate payload checksums, configure with
`-DGZRANGE_LIBDEFLATE_CRC=ON`. Direct compiler users can define
`GZRANGE_LIBDEFLATE_CRC` and link `-ldeflate` alongside `-lz`. Use the
same setting in all translation units of a program.

Adapted from CellShard revision `9f0a57f`. [Apache License 2.0](LICENSE).
