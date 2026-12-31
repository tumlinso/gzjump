#include <gzrange/scan.hh>
#include <gzrange/cursor.hh>
#include <cstdio>
#include <fcntl.h>

// Keep only the last checkpoint preceding the requested decoded offset.
struct Request {
    uint64_t offset;
    gzrange::Checkpoint point{};
};

bool remember(void *context, const gzrange::Checkpoint &point) noexcept {
    auto &request = *static_cast<Request *>(context);
    if (point.decoded <= request.offset) request.point = point;
    return true;
}

bool extract(int fd, uint64_t offset, void *out, size_t size) {
    Request request{offset};
    {
        gzrange::Scan scan;
        if (!scan.initialize(fd, 1u << 20, remember, &request)) return false;
        size_t got;
        do {
            if (!scan.read(nullptr, gzrange::io_bytes, got)) return false;
        } while (got);
        if (!scan.finish()) return false;
    }
    gzrange::Cursor cursor;
    unsigned char scratch[gzrange::io_bytes];
    return cursor.initialize(fd,scratch,sizeof(scratch)) &&
           cursor.read_at(request.point,offset,out,size);
}

// Print 16 bytes starting at decoded offset 32.
int main(int argc, char **argv) {
    if (argc != 2) return 1;
    const int fd = open(argv[1],O_RDONLY);
    if (fd < 0) return 1;
    unsigned char out[16];
    const bool ok = extract(fd,32,out,sizeof(out));
    close(fd);
    return ok && std::fwrite(out,1,sizeof(out),stdout) == sizeof(out) ? 0 : 1;
}
