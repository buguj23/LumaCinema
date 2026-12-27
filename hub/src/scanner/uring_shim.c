// Minimal liburing C shim for batched statx lookups used by luma-hub's
// directory browser / change detection. Compiled only when liburing is present.
#include <liburing.h>
#include <linux/stat.h>
#include <fcntl.h>
#include <stdlib.h>

#ifndef AT_STATX_SYNC_AS_STAT
#define AT_STATX_SYNC_AS_STAT 0x0000
#endif

struct luma_statx_result {
    long long size;
    unsigned int mode;
    long long mtime_sec;
    long long mtime_nsec;
    int ok;
};

int luma_uring_statx_batch(const char *const *paths, int count, struct luma_statx_result *out) {
    if (count <= 0) return 0;
    const int batch_max = 128;
    struct io_uring ring;
    if (io_uring_queue_init(batch_max, &ring, 0) < 0) return -1;

    struct statx bufs[128];
    int idx = 0;
    while (idx < count) {
        int n = count - idx;
        if (n > batch_max) n = batch_max;
        for (int i = 0; i < n; ++i) {
            out[idx + i].ok = 0;
            struct io_uring_sqe *sqe = io_uring_get_sqe(&ring);
            if (!sqe) {
                io_uring_queue_exit(&ring);
                return -1;
            }
            io_uring_prep_statx(sqe, AT_FDCWD, paths[idx + i], AT_STATX_SYNC_AS_STAT,
                                STATX_BASIC_STATS, &bufs[i]);
            sqe->user_data = (unsigned long long)i;
        }
        int ret = io_uring_submit(&ring);
        if (ret < 0) {
            io_uring_queue_exit(&ring);
            return -1;
        }
        int reaped = 0;
        while (reaped < n) {
            struct io_uring_cqe *cqe = NULL;
            int wr = io_uring_wait_cqe(&ring, &cqe);
            if (wr < 0 || !cqe) break;
            if (cqe->res == 0) {
                unsigned long long i = cqe->user_data;
                if (i < (unsigned long long)n) {
                    out[idx + (int)i].size = (long long)bufs[i].stx_size;
                    out[idx + (int)i].mode = bufs[i].stx_mode;
                    out[idx + (int)i].mtime_sec = (long long)bufs[i].stx_mtime.tv_sec;
                    out[idx + (int)i].mtime_nsec = (long long)bufs[i].stx_mtime.tv_nsec;
                    out[idx + (int)i].ok = 1;
                }
            }
            io_uring_cqe_seen(&ring, cqe);
            ++reaped;
        }
        idx += n;
    }
    io_uring_queue_exit(&ring);
    return 0;
}
