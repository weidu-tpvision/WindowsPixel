#include "hvsparse.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHUNK (8u << 20)

static int write_all(int fd, const void *p, size_t n) {
    const uint8_t *b = p;
    while (n) {
        ssize_t w = write(fd, b, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        b += w, n -= (size_t)w;
    }
    return 0;
}

static int read_all(int fd, void *p, size_t n) {
    uint8_t *b = p;
    while (n) {
        ssize_t r = read(fd, b, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        b += r, n -= (size_t)r;
    }
    return 0;
}

static int pread_all(int fd, void *p, size_t n, off_t off) {
    uint8_t *b = p;
    while (n) {
        ssize_t r = pread(fd, b, n, off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        b += r, off += r, n -= (size_t)r;
    }
    return 0;
}

static int pwrite_all(int fd, const void *p, size_t n, off_t off) {
    const uint8_t *b = p;
    while (n) {
        ssize_t w = pwrite(fd, b, n, off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        b += w, off += w, n -= (size_t)w;
    }
    return 0;
}

static int all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (p[i]) return 0;
    return 1;
}

int hv_sparse_pack_progress(const char *src, const char *dst, void (*progress)(uint64_t, uint64_t, void *), void *opaque) {
    int in = open(src, O_RDONLY), out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    struct stat st;
    uint8_t *buf = malloc(CHUNK);
    int rc = -1;
    if (in < 0 || out < 0 || fstat(in, &st) != 0 || st.st_size < 0 || !buf) goto done;
    uint64_t size = (uint64_t)st.st_size;
    if (write_all(out, "HVSPARSE", 8) || write_all(out, &size, 8)) goto done;
    /* Walk the data runs (SEEK_DATA/SEEK_HOLE), and skip zero chunks inside them too.
     * Only ENXIO means "no more data"; unsupported filesystems fall back to a sequential scan,
     * and real I/O errors fail the pack rather than silently truncating to zeros. */
    off_t pos = 0;
    int use_seek_data = 1;
    while ((uint64_t)pos < size) {
        off_t data, hole;
        if (use_seek_data) {
            data = lseek(in, pos, SEEK_DATA);
            if (data < 0) {
                if (errno == ENXIO) break; /* no more data */
                if (errno == EINVAL || errno == EOPNOTSUPP || errno == ENOTSUP || errno == ENOSYS) {
                    use_seek_data = 0;
                    data = pos;
                    hole = (off_t)size;
                } else {
                    goto done; /* real I/O error */
                }
            } else {
                if ((uint64_t)data >= size) break;
                hole = lseek(in, data, SEEK_HOLE);
                if (hole < 0) {
                    if (errno == ENXIO) {
                        hole = (off_t)size;
                    } else if (errno == EINVAL || errno == EOPNOTSUPP || errno == ENOTSUP || errno == ENOSYS) {
                        use_seek_data = 0;
                        hole = (off_t)size;
                    } else {
                        goto done; /* real I/O error */
                    }
                }
                if ((uint64_t)hole > size) hole = (off_t)size;
                if (hole <= data) goto done;
            }
        } else {
            data = pos;
            hole = (off_t)size;
        }
        for (off_t at = data; at < hole;) {
            size_t n = (size_t)(hole - at < CHUNK ? hole - at : CHUNK);
            if (pread_all(in, buf, n, at) != 0) goto done;
            if (!all_zero(buf, n)) {
                uint64_t rec[2] = {(uint64_t)at, n};
                if (write_all(out, rec, 16) || write_all(out, buf, n)) goto done;
            }
            at += (off_t)n;
            if (progress) progress((uint64_t)at, size, opaque);
        }
        pos = hole;
    }
    uint64_t end[2] = {0, 0};
    if (write_all(out, end, 16)) goto done;
    {
        int sr;
        do { sr = fsync(out); } while (sr == -1 && errno == EINTR);
        if (sr != 0) goto done;
    }
    rc = 0;
done:
    free(buf);
    if (in >= 0) close(in);
    if (out >= 0 && close(out) != 0) rc = -1;
    return rc;
}

int hv_sparse_pack(const char *src, const char *dst) { return hv_sparse_pack_progress(src, dst, NULL, NULL); }

int hv_sparse_unpack(const char *src, const char *dst, void (*progress)(uint64_t, uint64_t, void *), void *opaque) {
    int in = open(src, O_RDONLY), out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    uint8_t *buf = malloc(CHUNK);
    int rc = -1;
    char magic[8];
    uint64_t size;
    if (in < 0 || out < 0 || !buf || read_all(in, magic, 8) || memcmp(magic, "HVSPARSE", 8) || read_all(in, &size, 8)) goto done;
    if (ftruncate(out, (off_t)size) != 0) goto done; /* the holes stay holes */
    for (;;) {
        uint64_t rec[2];
        if (read_all(in, rec, 16)) goto done;
        if (!rec[1]) break;
        if (rec[1] > CHUNK || rec[0] + rec[1] > size) goto done;
        if (read_all(in, buf, rec[1]) || pwrite_all(out, buf, rec[1], (off_t)rec[0]) != 0) goto done;
        if (progress) progress(rec[0] + rec[1], size, opaque);
    }
    do { rc = fsync(out); } while (rc == -1 && errno == EINTR);
done:
    free(buf);
    if (in >= 0) close(in);
    if (out >= 0 && close(out) != 0) rc = -1;
    return rc;
}
