// SPDX-License-Identifier: MPL-2.0
#include "media_trace.h"
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#ifdef __linux__
#include <sys/socket.h>
#endif

enum { max_seconds = 42, limit = 100 * max_seconds, tracks = 5 };
struct observation {
    int64_t queued, first, last, received;
};
struct payload {
    uint32_t size;
    uint8_t *data;
};
static uint8_t picture_data[3][8192], opus_data[2][limit][1275];
static struct payload pictures[3], audio[2][limit];
static struct observation samples[tracks][limit];
static unsigned seconds, host, sent[tracks], written[tracks], next_audio;
static int64_t start;
static int invalid;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

int64_t arc_media_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int read_unit(FILE *file, struct payload *unit, uint8_t *data, size_t capacity) {
    uint8_t n[2];
    if (fread(n, 1, 2, file) != 2)
        return 0;
    unit->size = n[0] * 256u + n[1];
    unit->data = data;
    return unit->size && unit->size <= capacity && fread(unit->data, 1, unit->size, file) == unit->size;
}

int arc_media_open(const char *file, int sender) {
    FILE *f = fopen(file, "rb");
    if (!f)
        return 0;
    host = sender;
    seconds = (unsigned)fgetc(f);
    int ok = seconds > 0 && seconds <= max_seconds;
    for (unsigned i = 0; ok && i < 3; ++i)
        ok = read_unit(f, &pictures[i], picture_data[i], sizeof picture_data[i]);
    for (unsigned t = 0; ok && t < 2; ++t)
        for (unsigned i = 0; ok && i < seconds * 100; ++i)
            ok = read_unit(f, &audio[t][i], opus_data[t][i], sizeof opus_data[t][i]);
    ok = ok && fgetc(f) == EOF && !ferror(f);
    fclose(f);
    return ok;
}

static int outgoing(unsigned t) {
    return host ? t < 4 : t == 4;
}
static unsigned rate(unsigned t) {
    return t < 3 ? 60 : 100;
}
static int64_t due(unsigned t, unsigned id) {
    return start + (int64_t)id * 1000000000 / rate(t);
}
static const struct payload *unit(unsigned track, unsigned id) {
    return track < 3 ? &pictures[track] : &audio[track - 3][id];
}

int64_t arc_media_start(int64_t origin) {
    start = origin;
    return start + (int64_t)seconds * 1000000000;
}

int arc_media_next(struct arc_media_event *event) {
    unsigned track = tracks;
    int64_t when = INT64_MAX;
    for (unsigned t = 0; t < tracks; ++t) {
        if (outgoing(t) && sent[t] < seconds * rate(t) && due(t, sent[t]) < when) {
            when = due(t, sent[t]);
            track = t;
        }
    }
    if (track == tracks)
        return 0;
    unsigned id = sent[track];
    const struct payload *data = unit(track, id);
    // Round up to retain the exact 90 kHz tick on integer conversion.
    uint64_t us = track < 3 ? 1000000 + ((uint64_t)id * 1000000 + 59) / 60 : id * 10000;
    *event = (struct arc_media_event){when, us, data->data, data->size, track, id};
    return 1;
}

void arc_media_submit(uint32_t track, uint32_t id) {
    pthread_mutex_lock(&lock);
    if (track >= tracks || !outgoing(track) || id != sent[track] || id >= seconds * rate(track))
        invalid = 1;
    else
        samples[track][sent[track]++].queued = arc_media_now();
    pthread_mutex_unlock(&lock);
}

#ifdef __linux__
ssize_t __real_sendto(int, const void *, size_t, int, const struct sockaddr *, socklen_t);
ssize_t __wrap_sendto(int fd, const void *data, size_t len, int flags, const struct sockaddr *addr,
                      socklen_t addrlen) {
    ssize_t result = __real_sendto(fd, data, len, flags, addr, addrlen);
    const uint8_t *p = data;
    if (len < 12 || (p[0] >> 6) != 2)
        return result;
    unsigned t;
    switch (p[1] & 127) {
    case 114:
    case 127:
        t = 0;
        break;
    case 102:
        t = 1;
        break;
    case 45:
        t = 2;
        break;
    case 111:
        t = host ? 3 : 4;
        break;
    default:
        return result;
    }
    int saved = errno;
    if (result < 0 && (saved == EAGAIN || saved == EWOULDBLOCK))
        return result; // No acceptance yet. The sender must retry or fail the session.
    int64_t now = arc_media_now();
    uint32_t stamp = (uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 | (uint32_t)p[6] << 8 | p[7];
    pthread_mutex_lock(&lock);
    unsigned id = written[t];
    uint32_t expected = t < 3 ? 90000 + 1500 * id : 480 * id;
    if (result != (ssize_t)len || !outgoing(t) || id >= sent[t] || stamp != expected) {
        invalid = 1;
    } else {
        struct observation *s = &samples[t][id];
        if (!s->first)
            s->first = now;
        if (t >= 3 || (p[1] & 128)) {
            s->last = now;
            ++written[t];
        }
    }
    pthread_mutex_unlock(&lock);
    errno = saved;
    return result;
}
#endif

int arc_media_receive(uint32_t track, uint64_t capture_us, const uint8_t *data, uint32_t size) {
    int64_t now = arc_media_now();
    if (track >= tracks || outgoing(track))
        return 0;
    unsigned id;
    if (track < 3) {
        if (capture_us < 1000000 || capture_us >= (seconds + 1) * 1000000)
            return 0;
        id = (unsigned)(((capture_us - 1000000) * 60 + 500000) / 1000000);
        if (id >= seconds * 60 || capture_us != 1000000 + id * 1000000 / 60)
            return 0;
    } else {
        // Opus is ordered and has no application ID. The generator verifies
        // packet uniqueness before the run, so a gap remains visible.
        id = next_audio;
        for (; id < seconds * 100; ++id) {
            const struct payload *a = unit(track, id);
            if (size == a->size && !memcmp(data, a->data, size))
                break;
        }
        if (id == seconds * 100)
            return 0;
        next_audio = id + 1;
    }
    const struct payload *expected = unit(track, id);
    struct observation *s = &samples[track][id];
    if (s->received || size != expected->size || memcmp(data, expected->data, size))
        return 0;
    s->received = now;
    return 1;
}

int arc_media_finish(const char *file) {
    FILE *out = fopen(file, "w");
    if (!out)
        return 0;
    pthread_mutex_lock(&lock);
    fprintf(out, "track,id,bytes,due,queued,first,last,received\n");
    for (unsigned t = 0; t < tracks; ++t) {
        unsigned count = seconds * rate(t);
        if (outgoing(t) && sent[t] != count)
            invalid = 1;
#ifdef __linux__
        if (outgoing(t) && written[t] != count)
            invalid = 1;
#endif
        for (unsigned i = 0; i < count; ++i) {
            const struct observation *s = &samples[t][i];
            fprintf(out, "%u,%u,%u,%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 "\n", t, i,
                    unit(t, i)->size, due(t, i), s->queued, s->first, s->last, s->received);
        }
    }
    int ok = !invalid && !ferror(out);
    pthread_mutex_unlock(&lock);
    return fclose(out) == 0 && ok;
}
