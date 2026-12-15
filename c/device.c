#include "native.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

HIRSEL_ABI_TEXT

enum { Playback, Capture, Duplex };
enum { BadArg = -1, Allocation = -2, Backend = -3, State = -4, NotFound = -6 };
enum { Rate = 48000, Period = 256 };
enum {
    BackendNull = 0,
    BackendPipeWire = 1,
    BackendCoreAudio = 2,
};
enum {
    DirOutput = 0,
    DirInput = 1,
    DirCountOnly = 2,
};
enum {
    MaxDevices = 64,
    NameCap = 128,
    DeviceFlagDefault = 1u,
    AvailBytes = 24,
    EnumHeaderBytes = 16,
    EnumRecordBytes = 16 + NameCap * 2,
};

typedef struct {
    uint32_t flags;
    uint32_t channels;
    uint32_t sample_rate;
    uint16_t id_len;
    uint16_t name_len;
    uint8_t id[NameCap];
    uint8_t name[NameCap];
} DeviceRecord;

typedef struct {
    uint32_t host_backend;
    bool host_reachable;
    uint32_t total_playback;
    uint32_t total_capture;
    uint32_t want_direction;
    uint32_t max_records;
    uint32_t record_count;
    DeviceRecord records[MaxDevices];
} HostDeviceQuery;

static uint16_t copy_utf8_bounded(uint8_t dst[NameCap], const char *src)
{
    memset(dst, 0, NameCap);
    if (!src) return 0;
    const uint8_t *p = (const uint8_t *)src;
    uint16_t out = 0;
    while (*p != 0 && out < NameCap) {
        uint8_t b0 = p[0];
        if (b0 < 0x80u) {
            dst[out++] = b0;
            p += 1;
        } else if ((b0 & 0xE0u) == 0xC0u) {
            uint8_t b1 = p[1];
            if (b0 >= 0xC2u && (b1 & 0xC0u) == 0x80u) {
                if (out + 2u > NameCap) break;
                dst[out++] = b0;
                dst[out++] = b1;
                p += 2;
            } else {
                dst[out++] = '?';
                p += 1;
            }
        } else if ((b0 & 0xF0u) == 0xE0u) {
            uint8_t b1 = p[1];
            uint8_t b2 = (b1 != 0) ? p[2] : 0;
            bool valid = (b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u &&
                         !(b0 == 0xE0u && b1 < 0xA0u) &&
                         !(b0 == 0xEDu && b1 >= 0xA0u);
            if (valid) {
                if (out + 3u > NameCap) break;
                dst[out++] = b0;
                dst[out++] = b1;
                dst[out++] = b2;
                p += 3;
            } else {
                dst[out++] = '?';
                p += 1;
            }
        } else if ((b0 & 0xF8u) == 0xF0u) {
            uint8_t b1 = p[1];
            uint8_t b2 = (b1 != 0) ? p[2] : 0;
            uint8_t b3 = (b2 != 0) ? p[3] : 0;
            bool valid = b0 <= 0xF4u &&
                         (b1 & 0xC0u) == 0x80u &&
                         (b2 & 0xC0u) == 0x80u &&
                         (b3 & 0xC0u) == 0x80u &&
                         !(b0 == 0xF0u && b1 < 0x90u) &&
                         !(b0 == 0xF4u && b1 >= 0x90u);
            if (valid) {
                if (out + 4u > NameCap) break;
                dst[out++] = b0;
                dst[out++] = b1;
                dst[out++] = b2;
                dst[out++] = b3;
                p += 4;
            } else {
                dst[out++] = '?';
                p += 1;
            }
        } else {
            dst[out++] = '?';
            p += 1;
        }
    }
    return out;
}

static void put_u16_le(uint8_t *dst, uint16_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_u32_le(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

typedef struct {
    uint8_t *data;
    uint32_t capacity;
    uint32_t read_slot;
    uint32_t write_slot;
    _Atomic uint32_t available;
} Ring;

typedef struct {
    Ring playback, capture, consumed;
    uint32_t channels, stride, mode;
    _Atomic uint64_t overruns_out, underruns_out, overruns_in, underruns_in, frames, stats_seq;
    bool use_null, running;
    char target[NameCap + 1];
    _Atomic bool lost;
    _Atomic bool null_running;
    pthread_t null_thread;
    void *host;
} Device;

/* Each ring has one cursor per thread. The published count orders frame bytes
   between those threads. The cursor stays in range through wraparound. */
static uint32_t transfer(Ring *r, void *io, uint32_t stride, uint32_t n, bool write)
{
    uint32_t available = atomic_load_explicit(&r->available, memory_order_acquire);
    uint32_t limit = write ? r->capacity - available : available;
    if (n > limit) n = limit;
    if (!n) return 0;
    uint32_t *slot = write ? &r->write_slot : &r->read_slot;
    uint32_t first = r->capacity - *slot;
    if (first > n) first = n;
    uint8_t *storage = r->data + (size_t)*slot * stride;
    uint8_t *bytes = io;
    size_t leading = (size_t)first * stride;
    size_t trailing = (size_t)(n - first) * stride;
    if (write) {
        memcpy(storage, bytes, leading);
        if (trailing) memcpy(r->data, bytes + leading, trailing);
        atomic_fetch_add_explicit(&r->available, n, memory_order_acq_rel);
    } else {
        memcpy(bytes, storage, leading);
        if (trailing) memcpy(bytes + leading, r->data, trailing);
        atomic_fetch_sub_explicit(&r->available, n, memory_order_acq_rel);
    }
    *slot = first == r->capacity - *slot ? n - first : *slot + first;
    return n;
}

static uint32_t playback(Device *d, void *data, uint32_t n)
{
    uint32_t got = transfer(&d->playback, data, d->stride, n, false);
    memset((uint8_t *)data + (size_t)got * d->stride, 0, (size_t)(n - got) * d->stride);
    uint64_t seq = atomic_load_explicit(&d->stats_seq, memory_order_relaxed);
    atomic_store_explicit(&d->stats_seq, seq + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_fetch_add_explicit(&d->underruns_out, n - got, memory_order_relaxed);
    atomic_fetch_add_explicit(&d->frames, n, memory_order_relaxed);
    atomic_store_explicit(&d->stats_seq, seq + 2, memory_order_release);
    return got;
}

static void capture(Device *d, const void *data, uint32_t n)
{
    uint32_t got = transfer(&d->capture, (void *)data, d->stride, n, true);
    atomic_fetch_add_explicit(&d->overruns_in, n - got, memory_order_relaxed);
    if (d->mode == Capture) {
        uint64_t seq = atomic_load_explicit(&d->stats_seq, memory_order_relaxed);
        atomic_store_explicit(&d->stats_seq, seq + 1, memory_order_relaxed);
        atomic_thread_fence(memory_order_release);
        atomic_fetch_add_explicit(&d->frames, n, memory_order_relaxed);
        atomic_store_explicit(&d->stats_seq, seq + 2, memory_order_release);
    }
}

#if defined(__APPLE__)
#include "coreaudio.inc"
#else
#include "pipewire.inc"
#endif

static void *null_worker(void *arg)
{
    Device *d = arg;
    float samples[Period * 2];
    const struct timespec interval = { .tv_nsec = Period * 1000000000LL / Rate };
    while (atomic_load_explicit(&d->null_running, memory_order_acquire)) {
        if (d->mode != Capture) {
            uint32_t got = playback(d, samples, Period);
            transfer(&d->consumed, samples, d->stride, got, true);
        }
        if (d->mode != Playback) {
            memset(samples, 0, sizeof(samples));
            capture(d, samples, Period);
        }
        nanosleep(&interval, NULL);
    }
    return NULL;
}

static void release(Device *d)
{
    free(d->playback.data);
    free(d->capture.data);
    free(d->consumed.data);
    free(d);
}

static bool allocate_ring(Ring *ring, uint32_t frames, uint32_t stride)
{
    ring->capacity = frames;
    atomic_init(&ring->available, 0);
    ring->data = calloc(frames, stride);
    return ring->data != NULL;
}

void *hma_device_create(uint32_t mode, uint32_t channels, uint32_t ring_frames,
                        uint32_t use_null, uint8_t *err, uint64_t len)
{
    int32_t code = BadArg;
    Device *d = NULL;
    if (mode <= Duplex && (channels == 1 || channels == 2) &&
        ring_frames >= 64 && ring_frames <= INT32_MAX && use_null <= 1) {
        code = Allocation;
        d = calloc(1, sizeof(*d));
        if (d) {
            atomic_init(&d->lost, false);
            atomic_init(&d->frames, 0);
            atomic_init(&d->stats_seq, 0);
            atomic_init(&d->underruns_out, 0);
            atomic_init(&d->overruns_out, 0);
            atomic_init(&d->underruns_in, 0);
            atomic_init(&d->overruns_in, 0);
            atomic_init(&d->null_running, false);
            d->channels = channels;
            d->stride = channels * sizeof(float);
            d->mode = mode;
            d->use_null = use_null != 0;
            if ((mode != Capture && !allocate_ring(&d->playback, ring_frames, d->stride)) ||
                (mode != Playback && !allocate_ring(&d->capture, ring_frames, d->stride)) ||
                (d->use_null && mode != Capture && !allocate_ring(&d->consumed, ring_frames * 2, d->stride))) {
                release(d);
                d = NULL;
            } else {
                code = 0;
            }
        }
    }
    if (len >= sizeof(code)) memcpy(err, &code, sizeof(code));
    return d;
}

void *hma_device_create_on(uint32_t mode, uint32_t channels, uint32_t ring_frames,
                           const uint8_t *id, uint64_t size, uint8_t *err, uint64_t len)
{
    if (mode >= Duplex || !id || !size || size > NameCap || memchr(id, 0, size)) {
        int32_t code = BadArg;
        if (len >= sizeof(code)) memcpy(err, &code, sizeof(code));
        return NULL;
    }
    Device *d = hma_device_create(mode, channels, ring_frames, 0, err, len);
    if (d) memcpy(d->target, id, size);
    return d;
}

int32_t hma_device_state(void *ptr)
{
    Device *d = ptr;
    return !d->running ? 0 : d->lost ? 2 : 1;
}

int32_t hma_device_stop(void *ptr)
{
    Device *d = ptr;
    if (d->running) {
        if (d->use_null) {
            atomic_store_explicit(&d->null_running, false, memory_order_release);
            pthread_join(d->null_thread, NULL);
        } else {
            host_stop(d);
        }
        d->running = false;
        if (d->lost) {
            d->playback.read_slot = d->playback.write_slot;
            d->capture.read_slot = d->capture.write_slot;
            if (d->playback.data) d->playback.available = 0;
            if (d->capture.data) d->capture.available = 0;
            d->lost = false;
        }
    }
    return 0;
}

void hma_device_destroy(void *ptr)
{
    hma_device_stop(ptr);
    release(ptr);
}

int32_t hma_device_start(void *ptr)
{
    Device *d = ptr;
    if (d->running) return d->lost ? State : 0;
    if (d->use_null) {
        atomic_store_explicit(&d->null_running, true, memory_order_release);
        if (pthread_create(&d->null_thread, NULL, null_worker, d) != 0) {
            atomic_store_explicit(&d->null_running, false, memory_order_release);
            return Backend;
        }
    } else {
        int32_t rc = host_start(d);
        if (rc != 0) {
            d->lost = false;
            return rc;
        }
    }
    d->running = true;
    return 0;
}

int32_t hma_device_push_playback(void *ptr, const uint8_t *pcm, uint64_t len)
{
    Device *d = ptr;
    if (d->mode == Capture || d->lost) return State;
    if (len % d->stride || len / d->stride > INT32_MAX) return BadArg;
    uint32_t n = len / d->stride;
    uint32_t got = transfer(&d->playback, (void *)pcm, d->stride, n, true);
    atomic_fetch_add_explicit(&d->overruns_out, n - got, memory_order_relaxed);
    return (int32_t)got;
}

int32_t hma_device_pull_capture(void *ptr, uint8_t *pcm, uint64_t len)
{
    Device *d = ptr;
    if (d->mode == Playback || d->lost) return State;
    if (len % d->stride || len / d->stride > INT32_MAX) return BadArg;
    uint32_t n = len / d->stride;
    uint32_t got = transfer(&d->capture, pcm, d->stride, n, false);
    atomic_fetch_add_explicit(&d->underruns_in, n - got, memory_order_relaxed);
    return (int32_t)got;
}

int32_t hma_device_pull_null_consumed(void *ptr, uint8_t *pcm, uint64_t len)
{
    Device *d = ptr;
    if (!d->use_null || d->mode == Capture) return State;
    if (len % d->stride || len / d->stride > INT32_MAX) return BadArg;
    return (int32_t)transfer(&d->consumed, pcm, d->stride, len / d->stride, false);
}

int32_t hma_device_stats(void *ptr, uint8_t *out, uint64_t len)
{
    Device *d = ptr;
    uint64_t underruns_out, frames;
    for (;;) {
        uint64_t s1 = atomic_load_explicit(&d->stats_seq, memory_order_acquire);
        if (s1 & 1u) continue;
        underruns_out = atomic_load_explicit(&d->underruns_out, memory_order_relaxed);
        frames = atomic_load_explicit(&d->frames, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        uint64_t s2 = atomic_load_explicit(&d->stats_seq, memory_order_relaxed);
        if (s1 == s2) break;
    }
    uint64_t stats[] = {
        atomic_load_explicit(&d->overruns_out, memory_order_relaxed),
        underruns_out,
        atomic_load_explicit(&d->overruns_in, memory_order_relaxed),
        atomic_load_explicit(&d->underruns_in, memory_order_relaxed),
        frames,
    };
    if (len < sizeof(stats)) return BadArg;
    memcpy(out, stats, sizeof(stats));
    return 0;
}

int32_t hma_backend_availability(uint8_t *out, uint64_t len)
{
    if (!out || len < AvailBytes) return BadArg;
    HostDeviceQuery *q = calloc(1, sizeof(*q));
    if (!q) return Allocation;
    q->want_direction = DirCountOnly;
    q->max_records = 0;
    host_query_devices(q);
    bool host_avail = q->host_reachable && (q->total_playback > 0 || q->total_capture > 0);
    uint32_t active = host_avail ? q->host_backend : BackendNull;
    uint32_t playback_n = host_avail ? q->total_playback : 0u;
    uint32_t capture_n = host_avail ? q->total_capture : 0u;
    put_u32_le(out + 0, q->host_backend);
    put_u32_le(out + 4, host_avail ? 1u : 0u);
    put_u32_le(out + 8, 1u);
    put_u32_le(out + 12, active);
    put_u32_le(out + 16, playback_n);
    put_u32_le(out + 20, capture_n);
    free(q);
    return 0;
}

int32_t hma_enumerate_devices(uint32_t direction, uint32_t max_devices,
                              uint8_t *out, uint64_t len)
{
    if ((direction != DirOutput && direction != DirInput) || max_devices > MaxDevices)
        return BadArg;
    uint64_t needed = (uint64_t)EnumHeaderBytes + (uint64_t)max_devices * (uint64_t)EnumRecordBytes;
    if (!out || len < needed) return BadArg;
    HostDeviceQuery *q = calloc(1, sizeof(*q));
    if (!q) return Allocation;
    q->want_direction = direction;
    q->max_records = max_devices;
    host_query_devices(q);
    bool host_avail = q->host_reachable && (q->total_playback > 0 || q->total_capture > 0);
    uint32_t backend = host_avail ? q->host_backend : BackendNull;
    uint32_t total = 0u;
    uint32_t count = 0u;
    if (host_avail) {
        total = (direction == DirOutput) ? q->total_playback : q->total_capture;
        count = q->record_count;
        if (count > max_devices) count = max_devices;
        if (count > total) total = count;
    }
    memset(out, 0, (size_t)needed);
    put_u32_le(out + 0, backend);
    put_u32_le(out + 4, host_avail ? 1u : 0u);
    put_u32_le(out + 8, count);
    put_u32_le(out + 12, total);
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t *dst = out + EnumHeaderBytes + (size_t)i * EnumRecordBytes;
        const DeviceRecord *rec = &q->records[i];
        put_u32_le(dst + 0, rec->flags);
        put_u32_le(dst + 4, rec->channels);
        put_u32_le(dst + 8, rec->sample_rate);
        put_u16_le(dst + 12, rec->id_len);
        put_u16_le(dst + 14, rec->name_len);
        memcpy(dst + 16, rec->id, NameCap);
        memcpy(dst + 16 + NameCap, rec->name, NameCap);
    }
    free(q);
    return 0;
}
