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
    if (!pw_has_client_conf()) return false;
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

typedef struct {
    struct pw_thread_loop *loop;
    struct pw_registry *registry;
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
} PwEnumCtx;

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

static int pw_enum_metadata_property(void *data, uint32_t subject, const char *key,
                                     const char *type, const char *value)
{
    (void)subject;
    (void)type;
    PwEnumCtx *ctx = data;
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

static const struct pw_metadata_events pw_enum_meta_events = {
    .version = PW_VERSION_METADATA_EVENTS,
    .property = pw_enum_metadata_property,
};

static void pw_enum_registry_global(void *data, uint32_t id, uint32_t permissions,
                                    const char *type, uint32_t version,
                                    const struct spa_dict *props)
{
    (void)permissions;
    PwEnumCtx *ctx = data;
    if (!type || !props) return;
    HostDeviceQuery *q = ctx->query;

    if (strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
        const char *mc = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        if (!mc) return;
        bool is_duplex = strcmp(mc, "Audio/Duplex") == 0;
        bool is_output = is_duplex || pw_media_class_matches(mc, "Audio/Sink", 10);
        bool is_input = is_duplex || pw_media_class_matches(mc, "Audio/Source", 12);
        if (is_output) q->total_playback++;
        if (is_input) q->total_capture++;

        bool want_this = (q->want_direction == DirOutput && is_output) ||
                         (q->want_direction == DirInput && is_input);
        if (!want_this || q->record_count >= q->max_records || q->record_count >= MaxDevices)
            return;

        char fallback[32];
        snprintf(fallback, sizeof(fallback), "node-%u", id);
        const char *node_name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        if (!node_name || !node_name[0]) node_name = fallback;
        const char *desc = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
        if (!desc || !desc[0]) desc = spa_dict_lookup(props, PW_KEY_NODE_NICK);
        if (!desc || !desc[0]) desc = node_name;

        DeviceRecord *rec = &q->records[q->record_count++];
        memset(rec, 0, sizeof(*rec));
        rec->id_len = copy_utf8_bounded(rec->id, node_name);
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
                                         &pw_enum_meta_events, ctx);
#pragma clang diagnostic pop
                ctx->meta_listener_added = true;
            }
        }
    }
}

static void pw_enum_core_done(void *data, uint32_t id, int seq)
{
    PwEnumCtx *ctx = data;
    if (id == PW_ID_CORE && seq == ctx->sync_seq) {
        ctx->done = true;
        pw_thread_loop_signal(ctx->loop, false);
    }
}

static void pw_enum_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    (void)seq;
    (void)res;
    (void)message;
    PwEnumCtx *ctx = data;
    if (id == PW_ID_CORE) {
        ctx->failed = true;
        pw_thread_loop_signal(ctx->loop, false);
    }
}

static bool pw_enum_wait_sync(PwEnumCtx *ctx, struct pw_core *core)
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

static void host_query_devices(HostDeviceQuery *q)
{
    q->host_backend = BackendPipeWire;
    q->host_reachable = false;
    if (!pw_has_client_conf()) return;

    PwEnumCtx *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return;
    ctx->query = q;

    pw_init(NULL, NULL);

    struct pw_thread_loop *loop = pw_thread_loop_new("hirsel-enum", NULL);
    struct pw_context *context = NULL;
    struct pw_core *core = NULL;
    struct spa_hook core_listener = {0};
    struct spa_hook reg_listener = {0};
    bool core_listener_added = false;
    bool reg_listener_added = false;
    bool started = false;
    bool locked = false;

    if (!loop) goto cleanup;
    ctx->loop = loop;

    context = pw_context_new(pw_thread_loop_get_loop(loop), NULL, 0);
    if (!context) goto cleanup;

    if (pw_thread_loop_start(loop) < 0) goto cleanup;
    started = true;

    pw_thread_loop_lock(loop);
    locked = true;

    core = pw_context_connect(context, NULL, 0);
    if (!core) goto cleanup;

    static const struct pw_core_events core_events = {
        .version = PW_VERSION_CORE_EVENTS,
        .done = pw_enum_core_done,
        .error = pw_enum_core_error,
    };
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-compare"
    pw_core_add_listener(core, &core_listener, &core_events, ctx);
#pragma clang diagnostic pop
    core_listener_added = true;

    ctx->registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
    if (!ctx->registry) goto cleanup;

    static const struct pw_registry_events reg_events = {
        .version = PW_VERSION_REGISTRY_EVENTS,
        .global = pw_enum_registry_global,
    };
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-compare"
    pw_registry_add_listener(ctx->registry, &reg_listener, &reg_events, ctx);
#pragma clang diagnostic pop
    reg_listener_added = true;

    if (!pw_enum_wait_sync(ctx, core)) goto cleanup;
    if (ctx->metadata && !pw_enum_wait_sync(ctx, core)) goto cleanup;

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

cleanup:
    if (ctx->meta_listener_added) spa_hook_remove(&ctx->meta_listener);
    if (ctx->metadata) pw_proxy_destroy((struct pw_proxy *)ctx->metadata);
    if (reg_listener_added) spa_hook_remove(&reg_listener);
    if (ctx->registry) pw_proxy_destroy((struct pw_proxy *)ctx->registry);
    if (core_listener_added) spa_hook_remove(&core_listener);
    if (core) pw_core_disconnect(core);
    if (locked) pw_thread_loop_unlock(loop);
    if (started) pw_thread_loop_stop(loop);
    if (context) pw_context_destroy(context);
    if (loop) pw_thread_loop_destroy(loop);
    pw_deinit();
    free(ctx);
}
