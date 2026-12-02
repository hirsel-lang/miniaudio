#include <errno.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

typedef struct {
    Device *device;
    struct pw_stream *stream;
    bool input;
} Port;

typedef struct {
    struct pw_thread_loop *loop;
    Port output, input;
    bool started;
} Host;

static void process(void *data)
{
    Port *port = data;
    Device *d = port->device;
    struct pw_buffer *buffer = pw_stream_dequeue_buffer(port->stream);
    if (!buffer) return;
    if (buffer->buffer->n_datas != 1) {
        pw_stream_queue_buffer(port->stream, buffer);
        return;
    }

    struct spa_data *pcm = &buffer->buffer->datas[0];
    if (pcm->data && pcm->chunk) {
        if (port->input) {
            uint32_t offset = SPA_MIN(pcm->chunk->offset, pcm->maxsize);
            uint32_t bytes = SPA_MIN(pcm->chunk->size, pcm->maxsize - offset);
            capture(d, (uint8_t *)pcm->data + offset, bytes / d->stride);
        } else {
            uint32_t n = pcm->maxsize / d->stride;
            if (buffer->requested && buffer->requested < n) n = buffer->requested;
            playback(d, pcm->data, n);
            pcm->chunk->offset = 0;
            pcm->chunk->size = n * d->stride;
            pcm->chunk->stride = d->stride;
            buffer->size = n;
        }
    }
    pw_stream_queue_buffer(port->stream, buffer);
}

static void state_changed(void *data, enum pw_stream_state before,
                          enum pw_stream_state after, const char *error)
{
    (void)before;
    (void)after;
    (void)error;
    Port *port = data;
    Host *host = port->device->host;
    pw_thread_loop_signal(host->loop, false);
}

static bool open_port(Device *d, Host *host, Port *port, bool input)
{
    static const struct pw_stream_events events = {
        .version = PW_VERSION_STREAM_EVENTS,
        .state_changed = state_changed,
        .process = process,
    };
    port->device = d;
    port->input = input;
    struct pw_properties *properties = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, input ? "Capture" : "Playback",
        NULL);
    if (!properties) return false;
    port->stream = pw_stream_new_simple(pw_thread_loop_get_loop(host->loop),
        input ? "Hirsel capture" : "Hirsel playback", properties, &events, port);
    if (!port->stream) return false;

    uint64_t bytes[128];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(bytes, sizeof(bytes));
    const struct spa_pod *format = spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat,
        &SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_F32, .rate = Rate,
            .channels = d->channels,
            .position = {d->channels == 1 ? SPA_AUDIO_CHANNEL_MONO : SPA_AUDIO_CHANNEL_FL,
                         SPA_AUDIO_CHANNEL_FR}));
    if (!format || pw_stream_connect(port->stream,
        input ? PW_DIRECTION_INPUT : PW_DIRECTION_OUTPUT, PW_ID_ANY,
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, &format, 1) < 0) return false;

    struct timespec begin;
    if (clock_gettime(CLOCK_MONOTONIC, &begin) != 0) return false;
    for (;;) {
        enum pw_stream_state state = pw_stream_get_state(port->stream, NULL);
        if (state >= PW_STREAM_STATE_PAUSED) return true;
        if (state != PW_STREAM_STATE_CONNECTING) return false;
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0 || now.tv_sec - begin.tv_sec >= 3)
            return false;
        int rc = pw_thread_loop_timed_wait(host->loop, 1);
        if (rc < 0 && rc != -ETIMEDOUT) return false;
    }
}

static void host_stop(Device *d)
{
    Host *host = d->host;
    if (host->started) pw_thread_loop_stop(host->loop);
    if (host->output.stream) pw_stream_destroy(host->output.stream);
    if (host->input.stream) pw_stream_destroy(host->input.stream);
    if (host->loop) pw_thread_loop_destroy(host->loop);
    pw_deinit();
    free(host);
    d->host = NULL;
}

static bool host_start(Device *d)
{
    Host *host = calloc(1, sizeof(*host));
    if (!host) return false;
    d->host = host;
    pw_init(NULL, NULL);
    host->loop = pw_thread_loop_new("hirsel-audio", NULL);
    if (!host->loop || pw_thread_loop_start(host->loop) < 0) {
        host_stop(d);
        return false;
    }
    host->started = true;
    pw_thread_loop_lock(host->loop);
    bool ok = (d->mode == Capture || open_port(d, host, &host->output, false)) &&
              (d->mode == Playback || open_port(d, host, &host->input, true));
    pw_thread_loop_unlock(host->loop);
    if (!ok) host_stop(d);
    return ok;
}
