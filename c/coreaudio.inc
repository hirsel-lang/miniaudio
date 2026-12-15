#include <AudioToolbox/AudioConverter.h>
#include <AudioToolbox/AudioQueue.h>
#include <CoreAudio/AudioHardware.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <stddef.h>
#include <stdio.h>

enum {
    QueueBuffers = 4,
    QueueMinFrames = 1024,
    QueueBtMinFrames = 2048,
    QueueMaxFrames = 4096,
    RouteRetryCount = 5,
};

typedef struct Host Host;

typedef struct {
    Device *device;
    Host *host;
    AudioQueueRef queue;
    AudioConverterRef converter;
    uint8_t *scratch;
    uint32_t scratch_frames;
    double hw_rate;
    bool input;
    bool running_listener, device_listener;
    _Atomic bool stopping;
} Stream;

struct Host {
    Device *device;
    Stream output, input;
    dispatch_queue_t callback_queue;
    dispatch_queue_t route_queue;
    pthread_mutex_t lock;
    bool lock_ready;
    CFStringRef uid;
    AudioDeviceID selected;
    bool alive_listener;
    bool output_route_listener;
    bool input_route_listener;
    _Atomic bool stopping;
    _Atomic bool restart_output;
    _Atomic bool restart_input;
};

static void schedule_restart(Device *d, Host *host, bool input);

static AudioStreamBasicDescription make_pcm_asbd(double sample_rate, uint32_t channels,
                                                 uint32_t stride)
{
    AudioStreamBasicDescription fmt = {
        .mSampleRate = sample_rate,
        .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
        .mBytesPerPacket = stride,
        .mFramesPerPacket = 1,
        .mBytesPerFrame = stride,
        .mChannelsPerFrame = channels,
        .mBitsPerChannel = 32,
    };
    return fmt;
}

static AudioDeviceID query_default_device_id(bool input);
static uint32_t query_device_channels(AudioDeviceID id, bool input);

static const AudioObjectPropertyAddress alive_property = {
    kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain,
};

static bool device_alive(AudioDeviceID id)
{
    UInt32 alive = 0, size = sizeof(alive);
    return AudioObjectGetPropertyData(id, &alive_property, 0, NULL, &size, &alive) == 0 && alive;
}

static OSStatus alive_changed(AudioObjectID id, UInt32 count,
                              const AudioObjectPropertyAddress *addresses, void *data)
{
    (void)count;
    (void)addresses;
    Host *host = data;
    if (!host->stopping && !device_alive(id))
        schedule_restart(host->device, host, host->device->mode == Capture);
    return 0;
}

static int32_t select_device(Host *host)
{
    Device *d = host->device;
    host->uid = CFStringCreateWithCString(NULL, d->target, kCFStringEncodingUTF8);
    if (!host->uid) return BadArg;
    AudioObjectPropertyAddress translate = {
        kAudioHardwarePropertyTranslateUIDToDevice,
        kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain,
    };
    UInt32 size = sizeof(host->selected);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &translate, sizeof(host->uid),
                                   &host->uid, &size, &host->selected) != 0 ||
        host->selected == kAudioObjectUnknown ||
        !query_device_channels(host->selected, d->mode == Capture)) return NotFound;
    if (AudioObjectAddPropertyListener(host->selected, &alive_property, alive_changed, host) != 0)
        return Backend;
    host->alive_listener = true;
    return device_alive(host->selected) ? 0 : NotFound;
}

static bool queue_matches(Host *host, AudioQueueRef queue)
{
    CFStringRef uid = NULL;
    UInt32 size = sizeof(uid);
    if (AudioQueueGetProperty(queue, kAudioQueueProperty_CurrentDevice, &uid, &size) != 0 ||
        !uid) return false;
    bool matches = CFEqual(host->uid, uid);
    CFRelease(uid);
    return matches;
}

static bool query_device(AudioDeviceID id, bool input, double *out_rate,
                         uint32_t *out_buf_frames, uint32_t *out_transport)
{
    if (id == kAudioObjectUnknown) return false;
    UInt32 size;
    AudioObjectPropertyScope scope =
        input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;

    Float64 rate = (Float64)Rate;
    AudioObjectPropertyAddress rate_addr = {
        kAudioDevicePropertyNominalSampleRate, scope, kAudioObjectPropertyElementMain,
    };
    size = sizeof(rate);
    if (AudioObjectGetPropertyData(id, &rate_addr, 0, NULL, &size, &rate) != 0) {
        rate_addr.mScope = kAudioObjectPropertyScopeGlobal;
        size = sizeof(rate);
        if (AudioObjectGetPropertyData(id, &rate_addr, 0, NULL, &size, &rate) != 0)
            rate = (Float64)Rate;
    }
    if (rate < 8000.0 || rate > 384000.0) rate = (Float64)Rate;

    UInt32 buf_frames = 512;
    AudioObjectPropertyAddress buf_addr = {
        kAudioDevicePropertyBufferFrameSize, scope, kAudioObjectPropertyElementMain,
    };
    size = sizeof(buf_frames);
    if (AudioObjectGetPropertyData(id, &buf_addr, 0, NULL, &size, &buf_frames) != 0 ||
        buf_frames == 0) {
        buf_addr.mScope = kAudioObjectPropertyScopeGlobal;
        size = sizeof(buf_frames);
        if (AudioObjectGetPropertyData(id, &buf_addr, 0, NULL, &size, &buf_frames) != 0 ||
            buf_frames == 0) {
            buf_frames = 512;
        }
    }

    UInt32 transport = 0;
    AudioObjectPropertyAddress trans_addr = {
        kAudioDevicePropertyTransportType,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    size = sizeof(transport);
    if (AudioObjectGetPropertyData(id, &trans_addr, 0, NULL, &size, &transport) != 0)
        transport = 0;

    if (out_rate) *out_rate = (double)rate;
    if (out_buf_frames) *out_buf_frames = (uint32_t)buf_frames;
    if (out_transport) *out_transport = (uint32_t)transport;
    return true;
}

static uint32_t compute_buffer_frames(double hw_rate, uint32_t dev_buf, uint32_t transport)
{
    bool is_bt = transport == kAudioDeviceTransportTypeBluetooth ||
                 transport == kAudioDeviceTransportTypeBluetoothLE;
    uint32_t base_48k = is_bt ? QueueBtMinFrames : QueueMinFrames;
    uint32_t scaled = (uint32_t)((double)base_48k * hw_rate / (double)Rate + 0.5);
    /* Round up to a 64-frame multiple. */
    scaled = (scaled + 63u) & ~63u;
    uint32_t hal_min = dev_buf <= QueueMaxFrames / 2 ? dev_buf * 2u : QueueMaxFrames;
    uint32_t frames = scaled > hal_min ? scaled : hal_min;
    if (frames < 512u) frames = 512u;
    if (frames > QueueMaxFrames) frames = QueueMaxFrames;
    return frames;
}

static OSStatus output_conv_proc(AudioConverterRef converter, UInt32 *io_packets,
                                 AudioBufferList *io_data,
                                 AudioStreamPacketDescription **out_desc, void *user)
{
    (void)converter;
    (void)out_desc;
    Stream *s = user;
    Device *d = s->device;
    uint32_t n = *io_packets;
    if (n > s->scratch_frames) n = s->scratch_frames;
    playback(d, s->scratch, n);
    io_data->mNumberBuffers = 1;
    io_data->mBuffers[0].mNumberChannels = d->channels;
    io_data->mBuffers[0].mData = s->scratch;
    io_data->mBuffers[0].mDataByteSize = n * d->stride;
    *io_packets = n;
    return 0;
}

typedef struct {
    const uint8_t *data;
    uint32_t remaining;
    uint32_t channels;
    uint32_t stride;
} InputConvCtx;

static OSStatus input_conv_proc(AudioConverterRef converter, UInt32 *io_packets,
                                AudioBufferList *io_data,
                                AudioStreamPacketDescription **out_desc, void *user)
{
    (void)converter;
    (void)out_desc;
    InputConvCtx *ctx = user;
    if (ctx->remaining == 0) {
        *io_packets = 0;
        io_data->mNumberBuffers = 1;
        io_data->mBuffers[0].mNumberChannels = ctx->channels;
        io_data->mBuffers[0].mData = NULL;
        io_data->mBuffers[0].mDataByteSize = 0;
        return 0;
    }
    uint32_t n = *io_packets;
    if (n > ctx->remaining) n = ctx->remaining;
    io_data->mNumberBuffers = 1;
    io_data->mBuffers[0].mNumberChannels = ctx->channels;
    io_data->mBuffers[0].mData = (void *)ctx->data;
    io_data->mBuffers[0].mDataByteSize = n * ctx->stride;
    ctx->data += (size_t)n * ctx->stride;
    ctx->remaining -= n;
    *io_packets = n;
    return 0;
}

static void handle_output_buffer(Stream *s, AudioQueueRef queue, AudioQueueBufferRef buffer)
{
    Host *host = s->host;
    if (s->device->lost || atomic_load_explicit(&s->stopping, memory_order_acquire) ||
        atomic_load_explicit(&host->stopping, memory_order_acquire)) {
        return;
    }
    Device *d = s->device;
    uint32_t frames = buffer->mAudioDataBytesCapacity / d->stride;
    if (s->converter) {
        UInt32 out_packets = frames;
        AudioBufferList abl = {
            .mNumberBuffers = 1,
            .mBuffers = { {
                .mNumberChannels = d->channels,
                .mDataByteSize = frames * d->stride,
                .mData = buffer->mAudioData,
            } },
        };
        OSStatus cst = AudioConverterFillComplexBuffer(
            s->converter, output_conv_proc, s, &out_packets, &abl, NULL);
        uint32_t done = (cst == 0 && out_packets <= frames) ? out_packets : 0u;
        if (done < frames) {
            memset((uint8_t *)buffer->mAudioData + (size_t)done * d->stride, 0,
                   (size_t)(frames - done) * d->stride);
        }
    } else {
        playback(d, buffer->mAudioData, frames);
    }
    buffer->mAudioDataByteSize = frames * d->stride;
    OSStatus st = AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);
    if (st != 0 &&
        !atomic_load_explicit(&s->stopping, memory_order_acquire) &&
        !atomic_load_explicit(&host->stopping, memory_order_acquire)) {
        schedule_restart(d, host, false);
    }
}

static void handle_input_buffer(Stream *s, AudioQueueRef queue, AudioQueueBufferRef buffer)
{
    Host *host = s->host;
    if (s->device->lost || atomic_load_explicit(&s->stopping, memory_order_acquire) ||
        atomic_load_explicit(&host->stopping, memory_order_acquire)) {
        return;
    }
    Device *d = s->device;
    uint32_t bytes = buffer->mAudioDataByteSize;
    if (bytes <= buffer->mAudioDataBytesCapacity) {
        uint32_t in_frames = bytes / d->stride;
        if (s->converter && in_frames > 0) {
            InputConvCtx ctx = {
                .data = buffer->mAudioData,
                .remaining = in_frames,
                .channels = d->channels,
                .stride = d->stride,
            };
            while (ctx.remaining > 0) {
                UInt32 out_packets = s->scratch_frames;
                AudioBufferList abl = {
                    .mNumberBuffers = 1,
                    .mBuffers = { {
                        .mNumberChannels = d->channels,
                        .mDataByteSize = s->scratch_frames * d->stride,
                        .mData = s->scratch,
                    } },
                };
                OSStatus cst = AudioConverterFillComplexBuffer(
                    s->converter, input_conv_proc, &ctx, &out_packets, &abl, NULL);
                if (out_packets > 0 && out_packets <= s->scratch_frames)
                    capture(d, s->scratch, out_packets);
                if (cst != 0 || out_packets == 0) break;
            }
        } else if (in_frames > 0) {
            capture(d, buffer->mAudioData, in_frames);
        }
    }
    OSStatus st = AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);
    if (st != 0 &&
        !atomic_load_explicit(&s->stopping, memory_order_acquire) &&
        !atomic_load_explicit(&host->stopping, memory_order_acquire)) {
        schedule_restart(d, host, true);
    }
}

static void queue_running_listener(void *data, AudioQueueRef queue, AudioQueuePropertyID prop)
{
    Stream *s = data;
    Host *host = s->host;
    if (s->device->lost || atomic_load_explicit(&s->stopping, memory_order_acquire) ||
        atomic_load_explicit(&host->stopping, memory_order_acquire)) {
        return;
    }
    if (prop == kAudioQueueProperty_CurrentDevice) {
        if (!queue_matches(host, queue)) schedule_restart(s->device, host, s->input);
        return;
    }
    UInt32 running = 1;
    UInt32 size = sizeof(running);
    OSStatus rc = AudioQueueGetProperty(queue, kAudioQueueProperty_IsRunning, &running, &size);
    if ((rc == 0 && running == 0) || (rc != 0 && host->uid)) {
        schedule_restart(s->device, host, s->input);
    }
}

static void close_stream(Host *host, Stream *s)
{
    atomic_store_explicit(&s->stopping, true, memory_order_release);
    AudioQueueRef q = s->queue;
    s->queue = NULL;
    if (q) {
        if (s->device_listener) {
            AudioQueueRemovePropertyListener(q, kAudioQueueProperty_CurrentDevice,
                                             queue_running_listener, s);
            s->device_listener = false;
        }
        if (s->running_listener) {
            AudioQueueRemovePropertyListener(q, kAudioQueueProperty_IsRunning,
                                             queue_running_listener, s);
            s->running_listener = false;
        }
        AudioQueueStop(q, true);
        AudioQueueDispose(q, true);
    }
    if (host->callback_queue) {
        dispatch_sync(host->callback_queue, ^{});
    }
    if (s->converter) {
        AudioConverterDispose(s->converter);
        s->converter = NULL;
    }
    free(s->scratch);
    s->scratch = NULL;
    s->scratch_frames = 0;
}

static bool open_and_start_stream(Device *d, Host *host, Stream *s, bool input)
{
    double hw_rate = (double)Rate;
    uint32_t dev_buf = 512u;
    uint32_t transport = 0u;
    AudioDeviceID id = host->uid ? host->selected : query_default_device_id(input);
    if (!query_device(id, input, &hw_rate, &dev_buf, &transport))
        return false;

    s->device = d;
    s->host = host;
    s->input = input;
    s->hw_rate = hw_rate;
    s->queue = NULL;
    s->converter = NULL;
    s->scratch = NULL;
    s->scratch_frames = 0;
    s->running_listener = false;
    atomic_store_explicit(&s->stopping, false, memory_order_release);

    uint32_t buf_frames = compute_buffer_frames(hw_rate, dev_buf, transport);
    AudioStreamBasicDescription hw_fmt = make_pcm_asbd(hw_rate, d->channels, d->stride);
    AudioStreamBasicDescription ring_fmt = make_pcm_asbd((double)Rate, d->channels, d->stride);

    double diff = hw_rate - (double)Rate;
    if (diff <= -1.0 || diff >= 1.0) {
        OSStatus cst = input
            ? AudioConverterNew(&hw_fmt, &ring_fmt, &s->converter)
            : AudioConverterNew(&ring_fmt, &hw_fmt, &s->converter);
        if (cst != 0 || !s->converter) {
            close_stream(host, s);
            return false;
        }
        uint32_t est = (uint32_t)((double)buf_frames * (double)Rate / hw_rate + 64.0);
        if (est < 1024u) est = 1024u;
        if (est > 8192u) est = 8192u;
        s->scratch_frames = est;
        s->scratch = calloc(s->scratch_frames, d->stride);
        if (!s->scratch) {
            close_stream(host, s);
            return false;
        }
    }

    OSStatus status = input
        ? AudioQueueNewInputWithDispatchQueue(
              &s->queue, &hw_fmt, 0, host->callback_queue,
              ^(AudioQueueRef q, AudioQueueBufferRef buf, const AudioTimeStamp *ts,
                UInt32 packets, const AudioStreamPacketDescription *desc) {
                  (void)ts;
                  (void)packets;
                  (void)desc;
                  handle_input_buffer(s, q, buf);
              })
        : AudioQueueNewOutputWithDispatchQueue(
              &s->queue, &hw_fmt, 0, host->callback_queue,
              ^(AudioQueueRef q, AudioQueueBufferRef buf) {
                  handle_output_buffer(s, q, buf);
              });
    if (status != 0 || !s->queue) {
        s->queue = NULL;
        close_stream(host, s);
        return false;
    }

    if (host->uid) {
        if (AudioQueueSetProperty(s->queue, kAudioQueueProperty_CurrentDevice,
                                  &host->uid, sizeof(host->uid)) != 0 ||
            AudioQueueAddPropertyListener(s->queue, kAudioQueueProperty_CurrentDevice,
                                          queue_running_listener, s) != 0) {
            close_stream(host, s);
            return false;
        }
        s->device_listener = true;
    }
    if (AudioQueueAddPropertyListener(s->queue, kAudioQueueProperty_IsRunning,
                                      queue_running_listener, s) == 0) {
        s->running_listener = true;
    } else if (host->uid) {
        close_stream(host, s);
        return false;
    }

    for (unsigned i = 0; i < QueueBuffers; ++i) {
        AudioQueueBufferRef buffer = NULL;
        if (AudioQueueAllocateBuffer(s->queue, buf_frames * d->stride, &buffer) != 0) {
            close_stream(host, s);
            return false;
        }
        if (!input) {
            memset(buffer->mAudioData, 0, buffer->mAudioDataBytesCapacity);
            buffer->mAudioDataByteSize = buffer->mAudioDataBytesCapacity;
        }
        if (AudioQueueEnqueueBuffer(s->queue, buffer, 0, NULL) != 0) {
            close_stream(host, s);
            return false;
        }
    }

    if (!input) {
        (void)AudioQueuePrime(s->queue, 0, NULL);
    }
    if ((host->uid && (d->lost || !device_alive(id) || !queue_matches(host, s->queue))) ||
        AudioQueueStart(s->queue, NULL) != 0) {
        close_stream(host, s);
        return false;
    }
    return true;
}

static void restart_stream(Device *d, Host *host, bool input)
{
    pthread_mutex_lock(&host->lock);
    _Atomic bool *flag = input ? &host->restart_input : &host->restart_output;
    atomic_store_explicit(flag, false, memory_order_release);
    if (!atomic_load_explicit(&host->stopping, memory_order_acquire)) {
        Stream *s = input ? &host->input : &host->output;
        close_stream(host, s);
        if (d->target[0]) {
            pthread_mutex_unlock(&host->lock);
            return;
        }
        const struct timespec retry_delay = { .tv_nsec = 50000000LL };
        for (unsigned attempt = 0; attempt < RouteRetryCount; ++attempt) {
            if (atomic_load_explicit(&host->stopping, memory_order_acquire)) break;
            if (open_and_start_stream(d, host, s, input)) break;
            nanosleep(&retry_delay, NULL);
        }
    }
    pthread_mutex_unlock(&host->lock);
}

static void schedule_restart(Device *d, Host *host, bool input)
{
    if (atomic_load_explicit(&host->stopping, memory_order_acquire)) return;
    if (d->target[0] && atomic_exchange(&d->lost, true)) return;
    _Atomic bool *flag = input ? &host->restart_input : &host->restart_output;
    if (atomic_exchange_explicit(flag, true, memory_order_acq_rel)) return;
    dispatch_async(host->route_queue, ^{
        restart_stream(d, host, input);
    });
}

static OSStatus route_changed_listener(AudioObjectID obj, UInt32 n_addrs,
                                       const AudioObjectPropertyAddress *addrs, void *data)
{
    (void)obj;
    Host *host = data;
    if (atomic_load_explicit(&host->stopping, memory_order_acquire)) return 0;
    for (UInt32 i = 0; i < n_addrs; ++i) {
        if (addrs[i].mSelector == kAudioHardwarePropertyDefaultOutputDevice &&
            host->device->mode != Capture) {
            schedule_restart(host->device, host, false);
        } else if (addrs[i].mSelector == kAudioHardwarePropertyDefaultInputDevice &&
                   host->device->mode != Playback) {
            schedule_restart(host->device, host, true);
        }
    }
    return 0;
}

static void host_stop(Device *d)
{
    Host *host = d->host;
    if (!host) return;
    atomic_store_explicit(&host->stopping, true, memory_order_release);

    if (host->alive_listener) {
        AudioObjectRemovePropertyListener(host->selected, &alive_property, alive_changed, host);
        host->alive_listener = false;
    }
    if (host->output_route_listener) {
        AudioObjectPropertyAddress addr = {
            kAudioHardwarePropertyDefaultOutputDevice,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain,
        };
        AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &addr,
                                          route_changed_listener, host);
        host->output_route_listener = false;
    }
    if (host->input_route_listener) {
        AudioObjectPropertyAddress addr = {
            kAudioHardwarePropertyDefaultInputDevice,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain,
        };
        AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &addr,
                                          route_changed_listener, host);
        host->input_route_listener = false;
    }

    if (host->route_queue) {
        dispatch_sync(host->route_queue, ^{});
    }

    if (host->lock_ready) pthread_mutex_lock(&host->lock);
    close_stream(host, &host->output);
    close_stream(host, &host->input);
    if (host->lock_ready) pthread_mutex_unlock(&host->lock);

    if (host->route_queue) {
        /* Drain work submitted by callbacks that were in flight at stop. */
        dispatch_sync(host->route_queue, ^{});
        dispatch_release(host->route_queue);
        host->route_queue = NULL;
    }
    if (host->callback_queue) {
        dispatch_release(host->callback_queue);
        host->callback_queue = NULL;
    }
    if (host->lock_ready) {
        pthread_mutex_destroy(&host->lock);
        host->lock_ready = false;
    }
    if (host->uid) CFRelease(host->uid);
    free(host);
    d->host = NULL;
}

static int32_t host_start(Device *d)
{
    Host *host = calloc(1, sizeof(*host));
    if (!host) return Backend;
    host->device = d;
    atomic_init(&host->stopping, false);
    atomic_init(&host->restart_output, false);
    atomic_init(&host->restart_input, false);
    atomic_init(&host->output.stopping, false);
    atomic_init(&host->input.stopping, false);
    d->host = host;

    if (pthread_mutex_init(&host->lock, NULL) != 0) {
        host_stop(d);
        return Backend;
    }
    host->lock_ready = true;

    host->callback_queue =
        dispatch_queue_create("ai.hirsel.miniaudio.coreaudio", DISPATCH_QUEUE_SERIAL);
    host->route_queue =
        dispatch_queue_create("ai.hirsel.miniaudio.route", DISPATCH_QUEUE_SERIAL);
    if (!host->callback_queue || !host->route_queue) {
        host_stop(d);
        return Backend;
    }
    dispatch_set_target_queue(
        host->callback_queue,
        dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));

    pthread_mutex_lock(&host->lock);
    int32_t rc = d->target[0] ? select_device(host) : 0;
    if (!rc && d->mode != Capture && !open_and_start_stream(d, host, &host->output, false))
        rc = Backend;
    if (!rc && d->mode != Playback && !open_and_start_stream(d, host, &host->input, true))
        rc = Backend;
    pthread_mutex_unlock(&host->lock);
    if (rc) {
        host_stop(d);
        return rc;
    }
    if (d->target[0]) return 0;

    if (d->mode != Capture) {
        AudioObjectPropertyAddress addr = {
            kAudioHardwarePropertyDefaultOutputDevice,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain,
        };
        if (AudioObjectAddPropertyListener(kAudioObjectSystemObject, &addr,
                                           route_changed_listener, host) == 0) {
            host->output_route_listener = true;
        }
    }
    if (d->mode != Playback) {
        AudioObjectPropertyAddress addr = {
            kAudioHardwarePropertyDefaultInputDevice,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain,
        };
        if (AudioObjectAddPropertyListener(kAudioObjectSystemObject, &addr,
                                           route_changed_listener, host) == 0) {
            host->input_route_listener = true;
        }
    }
    return 0;
}

static uint32_t query_device_channels(AudioDeviceID id, bool input)
{
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyStreamConfiguration,
        input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput,
        kAudioObjectPropertyElementMain,
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(id, &addr, 0, NULL, &size) != 0) return 0;
    if (size < sizeof(AudioBufferList) || size > 65536u) return 0;

    uint64_t stack_buf[512];
    void *heap_buf = NULL;
    AudioBufferList *list = NULL;
    if (size <= sizeof(stack_buf)) {
        list = (AudioBufferList *)stack_buf;
    } else {
        heap_buf = malloc(size);
        if (!heap_buf) return 0;
        list = (AudioBufferList *)heap_buf;
    }

    uint32_t channels = 0;
    if (AudioObjectGetPropertyData(id, &addr, 0, NULL, &size, list) == 0 &&
        size >= offsetof(AudioBufferList, mBuffers)) {
        size_t max_bufs = (size - offsetof(AudioBufferList, mBuffers)) / sizeof(AudioBuffer);
        UInt32 n = list->mNumberBuffers;
        if ((size_t)n > max_bufs) n = (UInt32)max_bufs;
        for (UInt32 i = 0; i < n; ++i) {
            channels += (uint32_t)list->mBuffers[i].mNumberChannels;
        }
    }
    free(heap_buf);
    return channels;
}

static uint32_t query_device_sample_rate(AudioDeviceID id, bool input)
{
    Float64 rate = 0.0;
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyNominalSampleRate,
        input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput,
        kAudioObjectPropertyElementMain,
    };
    UInt32 size = sizeof(rate);
    if (AudioObjectGetPropertyData(id, &addr, 0, NULL, &size, &rate) != 0) {
        addr.mScope = kAudioObjectPropertyScopeGlobal;
        size = sizeof(rate);
        if (AudioObjectGetPropertyData(id, &addr, 0, NULL, &size, &rate) != 0) return 0;
    }
    if (rate < 8000.0 || rate > 384000.0) return 0;
    return (uint32_t)(rate + 0.5);
}

static uint16_t query_cfstring_prop(AudioDeviceID id, AudioObjectPropertySelector sel,
                                    uint8_t dst[NameCap])
{
    memset(dst, 0, NameCap);
    AudioObjectPropertyAddress addr = {
        sel,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    CFStringRef str = NULL;
    UInt32 size = sizeof(str);
    if (AudioObjectGetPropertyData(id, &addr, 0, NULL, &size, &str) != 0 || !str) return 0;
    char tmp[NameCap * 4 + 1];
    Boolean ok = CFStringGetCString(str, tmp, (CFIndex)sizeof(tmp), kCFStringEncodingUTF8);
    CFRelease(str);
    if (!ok || (sel == kAudioDevicePropertyDeviceUID && strlen(tmp) > NameCap)) return 0;
    return copy_utf8_bounded(dst, tmp);
}

static AudioDeviceID query_default_device_id(bool input)
{
    AudioObjectPropertyAddress addr = {
        input ? kAudioHardwarePropertyDefaultInputDevice
              : kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    AudioDeviceID id = kAudioObjectUnknown;
    UInt32 size = sizeof(id);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, &id) != 0)
        return kAudioObjectUnknown;
    return id;
}

static void host_query_devices(HostDeviceQuery *q)
{
    enum { MaxHalDevices = 256 };
    q->host_backend = BackendCoreAudio;
    q->host_reachable = false;

    AudioObjectPropertyAddress devs_addr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &devs_addr, 0, NULL, &size) != 0)
        return;

    q->host_reachable = true;
    uint32_t raw_count = (uint32_t)(size / sizeof(AudioDeviceID));
    if (raw_count == 0) return;

    uint32_t cap = raw_count > MaxHalDevices ? MaxHalDevices : raw_count;
    AudioDeviceID ids[MaxHalDevices];
    UInt32 fetch_size = (UInt32)(cap * sizeof(AudioDeviceID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &devs_addr, 0, NULL,
                                   &fetch_size, ids) != 0) {
        return;
    }
    uint32_t count = (uint32_t)(fetch_size / sizeof(AudioDeviceID));
    if (count > cap) count = cap;

    AudioDeviceID default_out =
        (q->want_direction == DirOutput) ? query_default_device_id(false) : kAudioObjectUnknown;
    AudioDeviceID default_in =
        (q->want_direction == DirInput) ? query_default_device_id(true) : kAudioObjectUnknown;
    bool marked_default = false;

    for (uint32_t i = 0; i < count; ++i) {
        AudioDeviceID dev_id = ids[i];
        uint32_t out_ch = query_device_channels(dev_id, false);
        uint32_t in_ch = query_device_channels(dev_id, true);
        if (out_ch > 0) q->total_playback++;
        if (in_ch > 0) q->total_capture++;

        bool want_this = (q->want_direction == DirOutput && out_ch > 0) ||
                         (q->want_direction == DirInput && in_ch > 0);
        if (!want_this || q->record_count >= q->max_records || q->record_count >= MaxDevices)
            continue;

        bool is_input = (q->want_direction == DirInput);
        DeviceRecord *rec = &q->records[q->record_count++];
        memset(rec, 0, sizeof(*rec));
        rec->id_len = query_cfstring_prop(dev_id, kAudioDevicePropertyDeviceUID, rec->id);
        if (rec->id_len == 0) {
            q->record_count--;
            continue;
        }
        rec->name_len = query_cfstring_prop(dev_id, kAudioObjectPropertyName, rec->name);
        if (rec->name_len == 0) {
            memcpy(rec->name, rec->id, rec->id_len);
            rec->name_len = rec->id_len;
        }
        rec->channels = is_input ? in_ch : out_ch;
        rec->sample_rate = query_device_sample_rate(dev_id, is_input);
        AudioDeviceID def_target = is_input ? default_in : default_out;
        if (!marked_default && def_target != kAudioObjectUnknown && dev_id == def_target) {
            rec->flags |= DeviceFlagDefault;
            marked_default = true;
        }
    }
}
