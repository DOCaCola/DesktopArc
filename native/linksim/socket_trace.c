// SPDX-License-Identifier: MPL-2.0
// Linux simulator only. Record the first and marker sendto completions on
// the same monotonic clock as admission. Never log packet contents.
#include "socket_trace.h"
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <time.h>

struct frame {
    uint32_t phase, timestamp;
    int64_t queued, first, last;
};
static struct frame frames[42 * 60];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_int enabled;
static unsigned count, current, finished;
static int invalid;
static _Thread_local int64_t rejected_at;
void arc_sim_begin_rtp(void) {
    rejected_at = 0;
}
int64_t arc_sim_rejected_at(void) {
    return rejected_at;
}

static int64_t ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
void arc_sim_enqueue(uint32_t id, uint32_t phase, uint32_t timestamp) {
    pthread_mutex_lock(&lock);
    if (id != count || count >= sizeof(frames) / sizeof(*frames))
        invalid = 1;
    else
        frames[count++] = (struct frame){phase, timestamp, ns(), 0, 0};
    atomic_store(&enabled, 1);
    pthread_mutex_unlock(&lock);
}

ssize_t __real_sendto(int, const void *, size_t, int, const struct sockaddr *, socklen_t);
ssize_t __wrap_sendto(int fd, const void *data, size_t len, int flags, const struct sockaddr *addr,
                      socklen_t addrlen) {
    ssize_t result = __real_sendto(fd, data, len, flags, addr, addrlen);
    if (result < 0) {
        // Record the kernel rejection on this thread before logging changes errno.
        int error = errno, capacity = -1, queued = -1;
        int64_t at = ns();
        const unsigned char *header = data;
        if (len >= 12 && (header[0] >> 6) == 2 &&
            ((header[1] & 127) == 127 || (header[1] & 127) == 121))
            rejected_at = at;
        socklen_t size = sizeof capacity;
        if (getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &capacity, &size) != 0)
            capacity = -1;
        if (ioctl(fd, TIOCOUTQ, &queued) != 0)
            queued = -1;
        fprintf(stderr, "sendto_error,%" PRId64 ",%d,%zu,%d,%d\n", at, error, len, queued, capacity);
        errno = error;
    }
    const unsigned char *p = data;
    // The negotiated payload types are 127 for primary H.264 and 121 for RTX.
    if (!atomic_load(&enabled) || len < 12 || (p[0] >> 6) != 2 || (p[1] & 127) != 127)
        return result;
    int saved = errno;
    if (result < 0 && (saved == EAGAIN || saved == EWOULDBLOCK))
        return result; // Only the accepted attempt can advance the frame.
    int64_t now = ns();
    uint32_t stamp = (uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 | (uint32_t)p[6] << 8 | p[7];
    pthread_mutex_lock(&lock);
    // A keyframe replaces older frames. They have no last write, and perhaps no first one.
    while (current < count && frames[current].timestamp != stamp)
        ++current;
    if (result != (ssize_t)len || current == count) {
        invalid = 1;
    } else {
        struct frame *f = &frames[current];
        if (!f->first)
            f->first = now;
        if (p[1] & 128) {
            f->last = now;
            ++current;
            ++finished;
        }
    }
    pthread_mutex_unlock(&lock);
    errno = saved;
    return result;
}

int arc_sim_write_trace(void) {
    pthread_mutex_lock(&lock);
    atomic_store(&enabled, 0);
    int complete = !invalid && finished && current == count;
    for (unsigned id = 0; id < count; ++id) {
        const struct frame *f = &frames[id];
        fprintf(stderr, "socket_frame,%u,%u,%" PRIu32 ",%" PRId64 ",%" PRId64 ",%" PRId64 "\n", id, f->phase,
                f->timestamp, f->queued, f->first, f->last);
    }
    fprintf(stderr, "socket_end,%u,%u,%d\n", count, finished, invalid);
    pthread_mutex_unlock(&lock);
    return complete;
}
