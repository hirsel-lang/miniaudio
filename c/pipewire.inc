#include <errno.h>
#include <fcntl.h>
#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <spa/param/audio/format-utils.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

static bool pw_has_client_conf(void)
{
    return syscall(SYS_faccessat, AT_FDCWD, "/usr/share/pipewire/client.conf", R_OK, 0) == 0 ||
           syscall(SYS_faccessat, AT_FDCWD, "/etc/pipewire/client.conf", R_OK, 0) == 0;
}

typedef struct {
    struct pw_thread_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct spa_hook core_listener, reg_listener;
    struct pw_registry *registry;
    Device *device;
    char stream_name[96];
    uint32_t node, own, links[64], link_count;
    bool bound;
    struct pw_metadata *metadata;
    struct spa_hook meta_listener;
    bool meta_listener_added;
    HostDeviceQuery *query;
    int sync_seq;
    bool done;
    bool failed;
    bool has_default_sink;
    bool has_default_source;
    uint16_t default_sink_len;
    uint16_t default_source_len;
    uint8_t default_sink[NameCap];
    uint8_t default_source[NameCap];
} Registry;

static bool pw_media_class_matches(const char *mc, const char *prefix, size_t plen)
{
    return strncmp(mc, prefix, plen) == 0 && (mc[plen] == '\0' || mc[plen] == '/');
}

static uint32_t pw_parse_u32(const char *s, uint32_t lo, uint32_t hi)
{
    if (!s || s[0] < '0' || s[0] > '9') return 0;
    uint64_t v = 0;
    const char *p = s;
    while (*p >= '0' && *p <= '9') {
        v = v * 10u + (uint64_t)(*p - '0');
        if (v > hi) return 0;
        p++;
    }
    if (v < lo) return 0;
    return (uint32_t)v;
}

static uint32_t pw_parse_rate_prop(const struct spa_dict *props)
{
    const char *rate = spa_dict_lookup(props, "audio.rate");
    uint32_t parsed = pw_parse_u32(rate, 8000u, 384000u);
    if (parsed != 0) return parsed;
    const char *node_rate = spa_dict_lookup(props, PW_KEY_NODE_RATE);
    if (!node_rate) return 0;
    const char *slash = strchr(node_rate, '/');
    return slash ? pw_parse_u32(slash + 1, 8000u, 384000u) : 0;
}

static const char *pw_find_key_name(const char *json)
{
    static const char needle[] = "\"name\"";
    const size_t nlen = sizeof(needle) - 1;
    for (const char *p = json; *p != '\0'; ++p) {
        if (*p == '"' && strncmp(p, needle, nlen) == 0) return p;
    }
    return NULL;
}

/* Extract the string value of `"name":"..."` from a PipeWire default-metadata JSON object. */
static uint16_t pw_parse_default_name(const char *json, uint8_t dst[NameCap])
{
    memset(dst, 0, NameCap);
    if (!json) return 0;
    const char *p = pw_find_key_name(json);
    if (!p) return 0;
    p += 6;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return 0;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return 0;
    p++;
    char raw[NameCap * 4 + 1];
    size_t out = 0;
    while (*p != '\0' && *p != '"' && out + 1 < sizeof(raw)) {
        if (*p == '\\' && p[1] != '\0') {
            p++;
        }
        raw[out++] = *p++;
    }
    raw[out] = '\0';
    return copy_utf8_bounded(dst, raw);
}

static int pw_watch_metadata_property(void *data, uint32_t subject, const char *key,
                                     const char *type, const char *value)
{
    (void)subject;
    (void)type;
    Registry *ctx = data;
    if (!key || !value) return 0;
    if (strcmp(key, "default.audio.sink") == 0) {
        ctx->default_sink_len = pw_parse_default_name(value, ctx->default_sink);
        ctx->has_default_sink = ctx->default_sink_len > 0;
    } else if (strcmp(key, "default.configured.audio.sink") == 0 && !ctx->has_default_sink) {
        ctx->default_sink_len = pw_parse_default_name(value, ctx->default_sink);
    } else if (strcmp(key, "default.audio.source") == 0) {
        ctx->default_source_len = pw_parse_default_name(value, ctx->default_source);
        ctx->has_default_source = ctx->default_source_len > 0;
    } else if (strcmp(key, "default.configured.audio.source") == 0 && !ctx->has_default_source) {
        ctx->default_source_len = pw_parse_default_name(value, ctx->default_source);
    }
    return 0;
}

static const struct pw_metadata_events pw_watch_meta_events = {
    .version = PW_VERSION_METADATA_EVENTS,
    .property = pw_watch_metadata_property,
};

static bool pw_direction_matches(const char *mc, bool input)
{
    return mc && (strcmp(mc, "Audio/Duplex") == 0 ||
        (input ? pw_media_class_matches(mc, "Audio/Source", 12)
               : pw_media_class_matches(mc, "Audio/Sink", 10)));
}

static void lose_target(Registry *ctx)
{
    if (ctx->device->lost) return;
    ctx->device->lost = true;
    pw_thread_loop_signal(ctx->loop, false);
}

static void pw_watch_remove(void *data, uint32_t id)
{
    Registry *ctx = data;
    if (!ctx->device) return;
    if (id == ctx->node || id == ctx->own) lose_target(ctx);
    for (uint32_t i = 0; i < ctx->link_count; i++)
        if (ctx->links[i] == id) lose_target(ctx);
}

static void target_global(Registry *ctx, uint32_t id, const char *type,
                          const struct spa_dict *props)
{
    Device *d = ctx->device;
    bool input = d->mode == Capture;
    if (strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
        const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        if (name && ctx->stream_name[0] && strcmp(name, ctx->stream_name) == 0) {
            if (ctx->own != PW_ID_ANY) lose_target(ctx);
            else ctx->own = id;
            return;
        }
        if (!name || strcmp(name, d->target) != 0 ||
            !pw_direction_matches(spa_dict_lookup(props, PW_KEY_MEDIA_CLASS), input)) return;
        if (ctx->node != PW_ID_ANY) lose_target(ctx);
        else ctx->node = id;
    } else if (ctx->own != PW_ID_ANY && strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
        const char *in = spa_dict_lookup(props, PW_KEY_LINK_INPUT_NODE);
        const char *out = spa_dict_lookup(props, PW_KEY_LINK_OUTPUT_NODE);
        if (!in || !out || pw_parse_u32(input ? in : out, 1, UINT32_MAX) != ctx->own) return;
        if (pw_parse_u32(input ? out : in, 1, UINT32_MAX) != ctx->node ||
            ctx->link_count == SPA_N_ELEMENTS(ctx->links)) {
            lose_target(ctx);
            return;
        }
        ctx->links[ctx->link_count++] = id;
        pw_thread_loop_signal(ctx->loop, false);
    }
}

static void pw_watch_registry_global(void *data, uint32_t id, uint32_t permissions,
                                    const char *type, uint32_t version,
                                    const struct spa_dict *props)
{
    (void)permissions;
    Registry *ctx = data;
    if (!type || !props) return;
    if (ctx->device) {
        target_global(ctx, id, type, props);
        return;
    }
    HostDeviceQuery *q = ctx->query;

    if (strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
        const char *mc = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        bool is_output = pw_direction_matches(mc, false);
        bool is_input = pw_direction_matches(mc, true);
        if (is_output) q->total_playback++;
        if (is_input) q->total_capture++;

        bool want_this = (q->want_direction == DirOutput && is_output) ||
                         (q->want_direction == DirInput && is_input);
        if (!want_this || q->record_count >= q->max_records || q->record_count >= MaxDevices)
            return;

        const char *node_name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        if (!node_name || !node_name[0] || strlen(node_name) > NameCap) return;
        const char *desc = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
        if (!desc || !desc[0]) desc = spa_dict_lookup(props, PW_KEY_NODE_NICK);
        if (!desc || !desc[0]) desc = node_name;

        DeviceRecord *rec = &q->records[q->record_count++];
        memset(rec, 0, sizeof(*rec));
        rec->id_len = copy_utf8_bounded(rec->id, node_name);
        if (rec->id_len != strlen(node_name) || memcmp(rec->id, node_name, rec->id_len)) {
            q->record_count--;
            return;
        }
        rec->name_len = copy_utf8_bounded(rec->name, desc);
        rec->channels = pw_parse_u32(spa_dict_lookup(props, "audio.channels"), 1u, 64u);
        rec->sample_rate = pw_parse_rate_prop(props);
        return;
    }

    if (q->want_direction != DirCountOnly && q->max_records > 0 &&
        strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0 && !ctx->metadata) {
        const char *meta_name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
        if (meta_name && strcmp(meta_name, "default") == 0) {
            uint32_t bind_ver = version < PW_VERSION_METADATA ? version : PW_VERSION_METADATA;
            ctx->metadata = pw_registry_bind(ctx->registry, id, type, bind_ver, 0);
            if (ctx->metadata) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-compare"
                pw_metadata_add_listener(ctx->metadata, &ctx->meta_listener,
                                         &pw_watch_meta_events, ctx);
#pragma clang diagnostic pop
                ctx->meta_listener_added = true;
            }
        }
    }
}

static void pw_watch_core_done(void *data, uint32_t id, int seq)
{
    Registry *ctx = data;
    if (id == PW_ID_CORE && seq == ctx->sync_seq) {
        ctx->done = true;
        pw_thread_loop_signal(ctx->loop, false);
    }
}

static void pw_watch_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    (void)seq;
    (void)res;
    (void)message;
    Registry *ctx = data;
    if (id == PW_ID_CORE) {
        ctx->failed = true;
        if (ctx->device) lose_target(ctx);
        pw_thread_loop_signal(ctx->loop, false);
    }
}

static bool pw_watch_wait_sync(Registry *ctx, struct pw_core *core)
{
    ctx->done = false;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-compare"
    int seq = pw_core_sync(core, PW_ID_CORE, ctx->sync_seq);
#pragma clang diagnostic pop
    if (seq < 0) return false;
    ctx->sync_seq = seq;
    struct timespec begin;
    if (clock_gettime(CLOCK_MONOTONIC, &begin) != 0) return false;
    while (!ctx->done && !ctx->failed) {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0 || now.tv_sec - begin.tv_sec >= 2)
            return false;
        int rc = pw_thread_loop_timed_wait(ctx->loop, 1);
        if (rc < 0 && rc != -ETIMEDOUT) return false;
    }
    return ctx->done && !ctx->failed;
}

static bool watch_registry(Registry *ctx, struct pw_thread_loop *loop)
{
    ctx->loop = loop;
    ctx->node = ctx->own = PW_ID_ANY;
    ctx->context = pw_context_new(pw_thread_loop_get_loop(loop), NULL, 0);
    if (!ctx->context) return false;
    ctx->core = pw_context_connect(ctx->context, NULL, 0);
    if (!ctx->core) return false;
    static const struct pw_core_events core_events = {
        .version = PW_VERSION_CORE_EVENTS,
        .done = pw_watch_core_done,
        .error = pw_watch_core_error,
    };
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-compare"
    pw_core_add_listener(ctx->core, &ctx->core_listener, &core_events, ctx);
#pragma clang diagnostic pop

    ctx->registry = pw_core_get_registry(ctx->core, PW_VERSION_REGISTRY, 0);
    if (!ctx->registry) return false;

    static const struct pw_registry_events reg_events = {
        .version = PW_VERSION_REGISTRY_EVENTS,
        .global = pw_watch_registry_global,
        .global_remove = pw_watch_remove,
    };
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-compare"
    pw_registry_add_listener(ctx->registry, &ctx->reg_listener, &reg_events, ctx);
#pragma clang diagnostic pop

    return pw_watch_wait_sync(ctx, ctx->core);
}

static void close_registry(Registry *ctx)
{
    if (ctx->meta_listener_added) spa_hook_remove(&ctx->meta_listener);
    if (ctx->metadata) pw_proxy_destroy((struct pw_proxy *)ctx->metadata);
    if (ctx->registry) {
        spa_hook_remove(&ctx->reg_listener);
        pw_proxy_destroy((struct pw_proxy *)ctx->registry);
    }
    if (ctx->core) {
        spa_hook_remove(&ctx->core_listener);
        pw_core_disconnect(ctx->core);
    }
    if (ctx->context) pw_context_destroy(ctx->context);
}

static void host_query_devices(HostDeviceQuery *q)
{
    q->host_backend = BackendPipeWire;
    q->host_reachable = false;
    if (!pw_has_client_conf()) return;

    Registry *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return;
    ctx->query = q;

    pw_init(NULL, NULL);

    struct pw_thread_loop *loop = pw_thread_loop_new("hirsel-enum", NULL);
    if (!loop) goto cleanup;
    if (pw_thread_loop_start(loop) < 0) goto cleanup;
    pw_thread_loop_lock(loop);
    if (!watch_registry(ctx, loop)) goto done;
    if (ctx->metadata && !pw_watch_wait_sync(ctx, ctx->core)) goto done;

    q->host_reachable = true;

    const uint8_t *def_name = (q->want_direction == DirOutput) ? ctx->default_sink : ctx->default_source;
    uint16_t def_len = (q->want_direction == DirOutput) ? ctx->default_sink_len : ctx->default_source_len;
    if (def_len > 0) {
        for (uint32_t i = 0; i < q->record_count; ++i) {
            if (q->records[i].id_len == def_len &&
                memcmp(q->records[i].id, def_name, def_len) == 0) {
                q->records[i].flags |= DeviceFlagDefault;
                break;
            }
        }
    }

done:
    pw_thread_loop_unlock(loop);
    pw_thread_loop_stop(loop);
    close_registry(ctx);
cleanup:
    if (loop) pw_thread_loop_destroy(loop);
    pw_deinit();
    free(ctx);
}

typedef struct {
    Device *device;
    struct pw_stream *stream;
    bool input;
} Port;

typedef struct {
    struct pw_thread_loop *loop;
    Registry watch;
    Port output, input;
    bool started;
} Host;

static void process(void *data)
{
    Port *port = data;
    Device *d = port->device;
    Host *host = d->host;
    if (d->target[0] && (!host->watch.bound || d->lost)) return;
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
    (void)error;
    Port *port = data;
    Host *host = port->device->host;
    if (port->device->target[0] && after <= PW_STREAM_STATE_UNCONNECTED)
        lose_target(&host->watch);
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
    const char *name = input ? "Hirsel capture" : "Hirsel playback";
    const char *category = input ? "Capture" : "Playback";
    enum pw_stream_flags flags = PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS;
    struct pw_properties *properties;
    if (d->target[0]) {
        /* Correlate this stream with its registry node, even for concurrent opens. */
        static _Atomic uint64_t serial;
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return false;
        snprintf(host->watch.stream_name, sizeof(host->watch.stream_name),
                 "hirsel-audio-%ld-%ld-%llu", now.tv_sec, now.tv_nsec,
                 (unsigned long long)atomic_fetch_add(&serial, 1));
        properties = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, category,
            PW_KEY_NODE_NAME, host->watch.stream_name,
            PW_KEY_TARGET_OBJECT, d->target,
            "node.dont-fallback", "true",
            PW_KEY_NODE_DONT_RECONNECT, "true", NULL);
        flags |= PW_STREAM_FLAG_DONT_RECONNECT;
    } else {
        properties = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio",
            PW_KEY_MEDIA_CATEGORY, category, NULL);
    }
    if (!properties) return false;
    port->stream = pw_stream_new_simple(pw_thread_loop_get_loop(host->loop),
        name, properties, &events, port);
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
        flags, &format, 1) < 0) return false;

    struct timespec begin;
    if (clock_gettime(CLOCK_MONOTONIC, &begin) != 0) return false;
    for (;;) {
        enum pw_stream_state state = pw_stream_get_state(port->stream, NULL);
        if (d->lost || state <= PW_STREAM_STATE_UNCONNECTED) return false;
        if (!d->target[0] && state >= PW_STREAM_STATE_PAUSED) return true;
        if (state == PW_STREAM_STATE_STREAMING && host->watch.link_count) {
            host->watch.bound = true;
            return true;
        }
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
    close_registry(&host->watch);
    if (host->loop) pw_thread_loop_destroy(host->loop);
    pw_deinit();
    free(host);
    d->host = NULL;
}

static int32_t host_start(Device *d)
{
    if (!pw_has_client_conf()) return Backend;
    Host *host = calloc(1, sizeof(*host));
    if (!host) return Backend;
    d->host = host;
    pw_init(NULL, NULL);
    host->loop = pw_thread_loop_new("hirsel-audio", NULL);
    if (!host->loop || pw_thread_loop_start(host->loop) < 0) {
        host_stop(d);
        return Backend;
    }
    host->started = true;
    pw_thread_loop_lock(host->loop);
    int32_t rc = 0;
    if (d->target[0]) {
        host->watch.device = d;
        if (!watch_registry(&host->watch, host->loop)) rc = Backend;
        else if (host->watch.node == PW_ID_ANY || d->lost) rc = NotFound;
    }
    if (!rc && d->mode != Capture && !open_port(d, host, &host->output, false)) rc = Backend;
    if (!rc && d->mode != Playback && !open_port(d, host, &host->input, true)) rc = Backend;
    pw_thread_loop_unlock(host->loop);
    if (rc) host_stop(d);
    return rc;
}
