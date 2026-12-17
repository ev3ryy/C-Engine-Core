#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base/assert.h"
#include "base/mem.h"
#include "platform/platform.h"

/* POSIX filesystem. Paths are UTF-8 already; no conversion needed on the
   boundary, which is the one thing this backend does more simply than Win32. */

typedef struct PathBuf {
    char buf[PATH_MAX];
} PathBuf;

static b32 fs_path(Str path, PathBuf* out) {
    if (path.len == 0 || path.len >= sizeof out->buf) return 0;
    mem_copy(out->buf, path.ptr, path.len);
    out->buf[path.len] = '\0';
    return 1;
}

b32 platform_fs_read_all(Str path, Allocator* a, Span* out) {
    ASSERT(a != NULL && out != NULL);
    out->ptr = NULL;
    out->len = 0;

    PathBuf pb;
    if (!fs_path(path, &pb)) return 0;

    const int fd = open(pb.buf, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) {
        close(fd);
        return 0;
    }
    const usize cap = (usize)st.st_size;
    void* buf = mem_alloc(a, cap + 1, 16);
    if (buf == NULL) {
        close(fd);
        return 0;
    }

    usize got = 0;
    while (got <= cap) {
        const ssize_t n = read(fd, (u8*)buf + got, cap + 1 - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            mem_free(a, buf, cap + 1, 16);
            close(fd);
            return 0;
        }
        if (n == 0) break;
        got += (usize)n;
    }
    close(fd);
    if (got > cap) got = cap;
    out->ptr = buf;
    out->len = got;
    return 1;
}

b32 platform_fs_write_all(Str path, Span data) {
    PathBuf pb;
    if (!fs_path(path, &pb)) return 0;
    const int fd = open(pb.buf, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return 0;
    const u8* p = (const u8*)data.ptr;
    usize left = data.len;
    while (left > 0) {
        const ssize_t n = write(fd, p, left);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return 0;
        }
        p += n;
        left -= (usize)n;
    }
    return close(fd) == 0;
}

b32 platform_fs_mkdir(Str path) {
    PathBuf pb;
    if (!fs_path(path, &pb)) return 0;
    if (mkdir(pb.buf, 0755) == 0) return 1;
    return errno == EEXIST;
}

i64 platform_fs_mtime_ns(Str path) {
    PathBuf pb;
    if (!fs_path(path, &pb)) return -1;
    struct stat st;
    if (stat(pb.buf, &st) != 0) return -1;
    if (!S_ISREG(st.st_mode)) return -1;
    return (i64)st.st_mtim.tv_sec * 1000000000ll + (i64)st.st_mtim.tv_nsec;
}
