/*
 * Lesson 17 - GstMeta + GstVideoMeta
 *
 * Build-up from Lesson 16:
 *   - Keep the manual audio/video pipeline.
 *   - Keep RGB video so frame layout is easy to inspect.
 *   - Keep GST_QUERY_ALLOCATION, but focus on negotiated metadata support.
 *   - Inspect every GstMeta attached to a real pipeline GstBuffer.
 *   - Inspect GstVideoMeta fields: format, dimensions, planes, offsets, strides.
 *   - Create a teaching GstBuffer and attach GstVideoMeta manually.
 *   - Create a GstVideoBufferPool with GST_BUFFER_POOL_OPTION_VIDEO_META and
 *     observe that acquired buffers receive GstVideoMeta automatically.
 *
 * Pipeline:
 *
 *                         uridecodebin
 *                              |
 *                   +----------+----------+
 *                   |                     |
 *              video/x-raw             audio/x-raw
 *                   |                     |
 *              video_queue             audio_queue
 *                   |                     |
 *             videoconvert            audioconvert
 *                   |                     |
 *              capsfilter             audioresample
 *              format=RGB                  |
 *                   |                  autoaudiosink
 *                   |
 *            [BUFFER PROBE]
 *             buffer + meta
 *                   |
 *             autovideosink
 *
 * Core mental model:
 *
 *   GstBuffer
 *      |
 *      +-- GstMemory[]      -> actual media bytes
 *      |
 *      +-- GstMeta[]        -> extra information about those bytes
 *             |
 *             +-- GstVideoMeta
 *                   format / width / height / planes / offsets / strides
 *
 *   GST_QUERY_ALLOCATION
 *      |
 *      +-- pool suggestions
 *      +-- allocator suggestions
 *      +-- meta APIs supported by downstream
 */

#include <gst/gst.h>
#include <gst/video/video.h>
#include <gst/video/gstvideometa.h>
#include <gst/video/gstvideopool.h>

#include <glib.h>
#include <glib-unix.h>

#include <stdio.h>
#include <unistd.h>

#define DEFAULT_VIDEO_URI \
    "https://gstreamer.freedesktop.org/data/media/sintel_trailer-480p.webm"

#define DEMO_MIN_BUFFERS 2
#define DEMO_MAX_BUFFERS 4

typedef struct
{
    GstElement *pipeline;
    GstElement *source;

    GstElement *video_queue;
    GstElement *video_convert;
    GstElement *video_filter;
    GstElement *video_sink;

    GstElement *audio_queue;
    GstElement *audio_convert;
    GstElement *audio_resample;
    GstElement *audio_sink;

    GstPad *probe_pad;
    gulong buffer_probe_id;

    GMainLoop *loop;

    GstState current_state;
    GstState desired_state;

    gboolean video_linked;
    gboolean audio_linked;

    gint frame_count;
    gint inspect_next_buffer;

    guint bus_watch_id;
    guint stdin_watch_id;

} AppData;

typedef struct
{
    guint count;
} MetaPrintContext;

/* ================================================================
 * DECLARATIONS
 * ================================================================ */

static GstElement *create_and_add(
    GstElement *pipeline,
    const gchar *factory,
    const gchar *name);

static gboolean request_state(AppData *app, GstState state);
static gboolean seek_to_seconds(AppData *app, gdouble seconds);

static gboolean link_dynamic_pad(
    GstPad *new_pad,
    GstElement *target,
    const gchar *branch);

static void pad_added_cb(
    GstElement *src,
    GstPad *new_pad,
    gpointer user_data);

static GstPadProbeReturn video_buffer_probe_cb(
    GstPad *pad,
    GstPadProbeInfo *info,
    gpointer user_data);

static gboolean bus_cb(
    GstBus *bus,
    GstMessage *msg,
    gpointer user_data);

static gboolean stdin_cb(
    gint fd,
    GIOCondition condition,
    gpointer user_data);

static void print_help(void);
static void print_status(AppData *app);
static void print_time_field(const gchar *name, GstClockTime value);

static void print_video_meta(const GstVideoMeta *meta);
static gboolean print_meta_cb(
    GstBuffer *buffer,
    GstMeta **meta,
    gpointer user_data);
static void print_all_metas(GstBuffer *buffer);
static void print_buffer_summary(GstBuffer *buffer);

static gboolean run_manual_video_meta_demo(AppData *app);
static gboolean run_video_meta_pool_demo(AppData *app);
static gboolean inspect_allocation_query(AppData *app);

/* ================================================================
 * CREATE + ADD ELEMENT
 * ================================================================ */

static GstElement *create_and_add(
    GstElement *pipeline,
    const gchar *factory,
    const gchar *name)
{
    GstElement *element = gst_element_factory_make(factory, name);

    if (element == NULL)
    {
        g_printerr("[APP] Cannot create element '%s'\n", factory);
        return NULL;
    }

    if (!gst_bin_add(GST_BIN(pipeline), element))
    {
        g_printerr("[APP] Cannot add '%s' to pipeline\n", name);
        gst_object_unref(element);
        return NULL;
    }

    return element;
}

/* ================================================================
 * HELP / STATUS
 * ================================================================ */

static void print_help(void)
{
    g_print(
        "\nCommands:\n"
        "  b       Inspect next real GstBuffer + all GstMeta\n"
        "  m       Create a teaching buffer and attach GstVideoMeta manually\n"
        "  d       Demo GstVideoBufferPool + automatic GstVideoMeta\n"
        "  a       Inspect metadata support in GST_QUERY_ALLOCATION\n"
        "  p       Play / Pause\n"
        "  s <sec> Seek to absolute time, e.g. s 30\n"
        "  i       Status\n"
        "  h       Help\n"
        "  q       Quit\n\n");
}

static void print_time_field(const gchar *name, GstClockTime value)
{
    if (!GST_CLOCK_TIME_IS_VALID(value))
    {
        g_print("    %-12s : NONE\n", name);
        return;
    }

    g_print("    %-12s : %" GST_TIME_FORMAT "\n",
            name,
            GST_TIME_ARGS(value));
}

static void print_status(AppData *app)
{
    gint64 position = GST_CLOCK_TIME_NONE;
    gint64 duration = GST_CLOCK_TIME_NONE;

    gboolean have_position = gst_element_query_position(
        app->pipeline,
        GST_FORMAT_TIME,
        &position);

    gboolean have_duration = gst_element_query_duration(
        app->pipeline,
        GST_FORMAT_TIME,
        &duration);

    g_print("\n========== STATUS ==========\n");
    g_print("Current state : %s\n",
            gst_element_state_get_name(app->current_state));
    g_print("Desired state : %s\n",
            gst_element_state_get_name(app->desired_state));
    g_print("Video linked  : %s\n", app->video_linked ? "yes" : "no");
    g_print("Audio linked  : %s\n", app->audio_linked ? "yes" : "no");
    g_print("Probe frames  : %d\n",
            g_atomic_int_get(&app->frame_count));

    if (have_position && position >= 0)
    {
        g_print("Position      : %" GST_TIME_FORMAT "\n",
                GST_TIME_ARGS((GstClockTime)position));
    }
    else
    {
        g_print("Position      : unavailable\n");
    }

    if (have_duration && duration >= 0)
    {
        g_print("Duration      : %" GST_TIME_FORMAT "\n",
                GST_TIME_ARGS((GstClockTime)duration));
    }
    else
    {
        g_print("Duration      : unavailable\n");
    }

    g_print("============================\n\n");
}

/* ================================================================
 * LESSON 17: GSTMETA / GSTVIDEOMETA INSPECTION
 * ================================================================ */

static void print_video_meta(const GstVideoMeta *meta)
{
    if (meta == NULL)
        return;

    const gchar *format_name = gst_video_format_to_string(meta->format);

    g_print("      GstVideoMeta:\n");
    g_print("        id       : %d\n", meta->id);
    g_print("        format   : %s\n",
            format_name != NULL ? format_name : "unknown");
    g_print("        size     : %ux%u\n", meta->width, meta->height);
    g_print("        planes   : %u\n", meta->n_planes);

    for (guint plane = 0; plane < meta->n_planes; plane++)
    {
        g_print("        plane[%u] : offset=%zu stride=%d\n",
                plane,
                meta->offset[plane],
                meta->stride[plane]);
    }
}

static gboolean print_meta_cb(
    GstBuffer *buffer,
    GstMeta **meta,
    gpointer user_data)
{
    MetaPrintContext *ctx = user_data;

    (void)buffer;

    if (meta == NULL || *meta == NULL)
        return TRUE;

    const GstMetaInfo *info = (*meta)->info;

    g_print("\n  [Meta #%u]\n", ctx->count);
    g_print("    meta ptr     : %p\n", (void *)*meta);
    g_print("    API type     : %s\n",
            info != NULL && g_type_name(info->api) != NULL
                ? g_type_name(info->api)
                : "unknown");
    g_print("    impl type    : %s\n",
            info != NULL && g_type_name(info->type) != NULL
                ? g_type_name(info->type)
                : "unknown");
    g_print("    meta size    : %zu bytes\n",
            info != NULL ? info->size : 0);

    if (info != NULL && info->api == GST_VIDEO_META_API_TYPE)
        print_video_meta((const GstVideoMeta *)*meta);

    ctx->count++;
    return TRUE;
}

static void print_all_metas(GstBuffer *buffer)
{
    MetaPrintContext ctx = {0};

    gst_buffer_foreach_meta(buffer, print_meta_cb, &ctx);

    if (ctx.count == 0)
    {
        g_print("\n  GstMeta        : none\n");
        g_print("  Note           : raw video can still be interpreted from caps\n");
        g_print("                   when no GstVideoMeta is attached.\n");
    }
    else
    {
        g_print("\n  Total metas    : %u\n", ctx.count);
    }
}

static void print_buffer_summary(GstBuffer *buffer)
{
    GstBufferPool *pool = buffer->pool;
    GstVideoMeta *video_meta = gst_buffer_get_video_meta(buffer);

    g_print("\n========== GSTBUFFER + GSTMETA ==========\n");
    g_print("Buffer ptr     : %p\n", (void *)buffer);
    g_print("Size           : %zu bytes\n", gst_buffer_get_size(buffer));
    g_print("Memory blocks  : %u\n", gst_buffer_n_memory(buffer));
    g_print("Writable       : %s\n",
            gst_buffer_is_writable(buffer) ? "yes" : "no");
    g_print("Pool owner     : %s\n",
            pool != NULL && GST_OBJECT_NAME(pool)
                ? GST_OBJECT_NAME(pool)
                : "none/not exposed here");
    g_print("GstVideoMeta   : %s\n",
            video_meta != NULL ? "present" : "not present");

    print_time_field("PTS", GST_BUFFER_PTS(buffer));
    print_time_field("DTS", GST_BUFFER_DTS(buffer));
    print_time_field("duration", GST_BUFFER_DURATION(buffer));

    print_all_metas(buffer);

    g_print("=========================================\n\n");
}

/* ================================================================
 * LESSON 17: MANUALLY ATTACH GSTVIDEOMETA
 * ================================================================ */

static gboolean run_manual_video_meta_demo(AppData *app)
{
    GstCaps *caps = NULL;
    GstBuffer *buffer = NULL;
    GstVideoMeta *meta = NULL;
    GstVideoInfo info;
    gsize offsets[GST_VIDEO_MAX_PLANES] = {0};
    gint strides[GST_VIDEO_MAX_PLANES] = {0};
    guint n_planes;
    gboolean ok = FALSE;

    if (app->probe_pad == NULL)
        return FALSE;

    caps = gst_pad_get_current_caps(app->probe_pad);
    if (caps == NULL)
    {
        g_printerr("[META-DEMO] No negotiated video caps yet\n");
        return FALSE;
    }

    gst_video_info_init(&info);
    if (!gst_video_info_from_caps(&info, caps))
    {
        g_printerr("[META-DEMO] Cannot parse GstVideoInfo from caps\n");
        goto done;
    }

    buffer = gst_buffer_new_allocate(
        NULL,
        GST_VIDEO_INFO_SIZE(&info),
        NULL);

    if (buffer == NULL)
    {
        g_printerr("[META-DEMO] Cannot allocate GstBuffer\n");
        goto done;
    }

    n_planes = GST_VIDEO_INFO_N_PLANES(&info);

    for (guint plane = 0; plane < n_planes; plane++)
    {
        offsets[plane] = GST_VIDEO_INFO_PLANE_OFFSET(&info, plane);
        strides[plane] = GST_VIDEO_INFO_PLANE_STRIDE(&info, plane);
    }

    /*
     * GstMemory already contains the bytes.
     * GstVideoMeta adds layout information describing those bytes.
     */
    meta = gst_buffer_add_video_meta_full(
        buffer,
        GST_VIDEO_FRAME_FLAG_NONE,
        GST_VIDEO_INFO_FORMAT(&info),
        GST_VIDEO_INFO_WIDTH(&info),
        GST_VIDEO_INFO_HEIGHT(&info),
        n_planes,
        offsets,
        strides);

    if (meta == NULL)
    {
        g_printerr("[META-DEMO] Cannot attach GstVideoMeta\n");
        goto done;
    }

    g_print("\n========== MANUAL GSTVIDEOMETA DEMO ==========\n");
    g_print("Before conceptually: GstBuffer -> GstMemory\n");
    g_print("After add meta     : GstBuffer -> GstMemory + GstVideoMeta\n");
    g_print("The pixel bytes were not copied just to attach this metadata.\n");

    print_buffer_summary(buffer);
    ok = TRUE;

    g_print("================================================\n\n");

done:
    if (buffer != NULL)
        gst_buffer_unref(buffer);
    if (caps != NULL)
        gst_caps_unref(caps);

    return ok;
}

/* ================================================================
 * LESSON 17: GSTVIDEOBUFFERPOOL + VIDEO_META OPTION
 * ================================================================ */

static gboolean run_video_meta_pool_demo(AppData *app)
{
    GstCaps *caps = NULL;
    GstBufferPool *pool = NULL;
    GstStructure *config = NULL;
    GstBuffer *buffer = NULL;
    GstVideoInfo info;
    GstFlowReturn flow;
    gboolean active = FALSE;
    gboolean ok = FALSE;

    if (app->probe_pad == NULL)
        return FALSE;

    caps = gst_pad_get_current_caps(app->probe_pad);
    if (caps == NULL)
    {
        g_printerr("[VIDEO-POOL] No negotiated video caps yet\n");
        return FALSE;
    }

    gst_video_info_init(&info);
    if (!gst_video_info_from_caps(&info, caps))
    {
        g_printerr("[VIDEO-POOL] Cannot parse GstVideoInfo from caps\n");
        goto done;
    }

    /*
     * Difference from Lesson 16:
     * use GstVideoBufferPool, which understands video-specific pool options.
     */
    pool = gst_video_buffer_pool_new();
    if (pool == NULL)
    {
        g_printerr("[VIDEO-POOL] Cannot create GstVideoBufferPool\n");
        goto done;
    }

    config = gst_buffer_pool_get_config(pool);
    if (config == NULL)
        goto done;

    gst_buffer_pool_config_set_params(
        config,
        caps,
        (guint)GST_VIDEO_INFO_SIZE(&info),
        DEMO_MIN_BUFFERS,
        DEMO_MAX_BUFFERS);

    /*
     * Key line of Lesson 17:
     * every acquired video buffer should carry GstVideoMeta.
     */
    gst_buffer_pool_config_add_option(
        config,
        GST_BUFFER_POOL_OPTION_VIDEO_META);

    /* gst_buffer_pool_set_config() takes ownership of config. */
    if (!gst_buffer_pool_set_config(pool, config))
    {
        config = NULL;
        g_printerr("[VIDEO-POOL] Cannot apply pool configuration\n");
        goto done;
    }
    config = NULL;

    if (!gst_buffer_pool_set_active(pool, TRUE))
    {
        g_printerr("[VIDEO-POOL] Cannot activate pool\n");
        goto done;
    }
    active = TRUE;

    flow = gst_buffer_pool_acquire_buffer(pool, &buffer, NULL);
    if (flow != GST_FLOW_OK)
    {
        g_printerr("[VIDEO-POOL] acquire failed: %s\n",
                   gst_flow_get_name(flow));
        goto done;
    }

    g_print("\n========== GSTVIDEOBUFFERPOOL + VIDEO_META ==========\n");
    g_print("Pool class      : %s\n", G_OBJECT_TYPE_NAME(pool));
    g_print("VIDEO_META opt  : enabled\n");
    g_print("Acquired buffer : %p\n", (void *)buffer);

    print_buffer_summary(buffer);

    if (gst_buffer_get_video_meta(buffer) == NULL)
    {
        g_printerr("[VIDEO-POOL] Expected GstVideoMeta but none was found\n");
        goto done;
    }

    g_print("Important: the pool attached GstVideoMeta automatically.\n");
    g_print("=====================================================\n\n");

    ok = TRUE;

done:
    if (buffer != NULL)
    {
        gst_buffer_unref(buffer);
        buffer = NULL;
    }

    if (active)
        gst_buffer_pool_set_active(pool, FALSE);

    if (config != NULL)
        gst_structure_free(config);

    if (pool != NULL)
        gst_object_unref(pool);

    if (caps != NULL)
        gst_caps_unref(caps);

    return ok;
}

/* ================================================================
 * LESSON 17: GST_QUERY_ALLOCATION - META SUPPORT
 * ================================================================ */

static gboolean inspect_allocation_query(AppData *app)
{
    GstCaps *caps = NULL;
    GstQuery *query = NULL;
    gboolean ok = FALSE;
    gboolean need_pool = FALSE;
    guint video_meta_index = 0;

    if (app->probe_pad == NULL)
        return FALSE;

    caps = gst_pad_get_current_caps(app->probe_pad);
    if (caps == NULL)
    {
        g_printerr("[ALLOCATION] No negotiated caps yet\n");
        return FALSE;
    }

    query = gst_query_new_allocation(caps, TRUE);
    ok = gst_pad_peer_query(app->probe_pad, query);

    g_print("\n========== GST_QUERY_ALLOCATION: META ==========\n");

    if (!ok)
    {
        g_print("Downstream did not answer the allocation query.\n");
        goto done;
    }

    gst_query_parse_allocation(query, NULL, &need_pool);

    guint n_pools = gst_query_get_n_allocation_pools(query);
    guint n_allocators = gst_query_get_n_allocation_params(query);
    guint n_metas = gst_query_get_n_allocation_metas(query);

    g_print("need-pool        : %s\n", need_pool ? "yes" : "no");
    g_print("pool entries     : %u\n", n_pools);
    g_print("allocator entries: %u\n", n_allocators);
    g_print("meta entries     : %u\n", n_metas);

    for (guint i = 0; i < n_metas; i++)
    {
        const GstStructure *params = NULL;
        GType api = gst_query_parse_nth_allocation_meta(
            query,
            i,
            &params);

        g_print("\n  [Meta support #%u]\n", i);
        g_print("    API type : %s%s\n",
                g_type_name(api),
                api == GST_VIDEO_META_API_TYPE ? "  <-- GstVideoMeta" : "");

        if (params != NULL)
        {
            gchar *text = gst_structure_to_string(params);
            g_print("    params   : %s\n", text);
            g_free(text);
        }
    }

    if (gst_query_find_allocation_meta(
            query,
            GST_VIDEO_META_API_TYPE,
            &video_meta_index))
    {
        g_print("\nGstVideoMeta support: YES, entry #%u\n", video_meta_index);
    }
    else
    {
        g_print("\nGstVideoMeta support: not explicitly advertised\n");
    }

    g_print(
        "\nMeaning: downstream tells upstream which GstMeta APIs it can\n"
        "understand before upstream chooses its allocation strategy.\n");

    g_print("================================================\n\n");

done:
    if (query != NULL)
        gst_query_unref(query);
    if (caps != NULL)
        gst_caps_unref(caps);

    return ok;
}

/* ================================================================
 * VIDEO BUFFER PROBE
 * ================================================================ */

static GstPadProbeReturn video_buffer_probe_cb(
    GstPad *pad,
    GstPadProbeInfo *info,
    gpointer user_data)
{
    AppData *app = user_data;
    GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER(info);

    (void)pad;

    if (buffer == NULL)
        return GST_PAD_PROBE_OK;

    g_atomic_int_inc(&app->frame_count);

    if (g_atomic_int_compare_and_exchange(
            &app->inspect_next_buffer,
            TRUE,
            FALSE))
    {
        print_buffer_summary(buffer);
    }

    return GST_PAD_PROBE_OK;
}

/* ================================================================
 * STATE / SEEK
 * ================================================================ */

static gboolean request_state(AppData *app, GstState state)
{
    GstStateChangeReturn ret = gst_element_set_state(app->pipeline, state);

    if (ret == GST_STATE_CHANGE_FAILURE)
    {
        g_printerr("[APP] Failed to request state %s\n",
                   gst_element_state_get_name(state));
        return FALSE;
    }

    app->desired_state = state;
    return TRUE;
}

static gboolean seek_to_seconds(AppData *app, gdouble seconds)
{
    if (seconds < 0.0)
        seconds = 0.0;

    gint64 target = (gint64)(seconds * (gdouble)GST_SECOND);

    g_atomic_int_set(&app->inspect_next_buffer, TRUE);

    gboolean ok = gst_element_seek_simple(
        app->pipeline,
        GST_FORMAT_TIME,
        GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT,
        target);

    if (!ok)
    {
        g_atomic_int_set(&app->inspect_next_buffer, FALSE);
        g_printerr("[SEEK] Failed to seek to %.3f sec\n", seconds);
        return FALSE;
    }

    g_print("[SEEK] Requested %.3f sec\n", seconds);
    return TRUE;
}

/* ================================================================
 * DYNAMIC PAD LINKING
 * ================================================================ */

static gboolean link_dynamic_pad(
    GstPad *new_pad,
    GstElement *target,
    const gchar *branch)
{
    GstPad *sink_pad = gst_element_get_static_pad(target, "sink");

    if (sink_pad == NULL)
    {
        g_printerr("[%s] Cannot get %s:sink\n",
                   branch,
                   GST_OBJECT_NAME(target));
        return FALSE;
    }

    if (gst_pad_is_linked(sink_pad))
    {
        gst_object_unref(sink_pad);
        return FALSE;
    }

    GstPadLinkReturn link_ret = gst_pad_link(new_pad, sink_pad);
    gst_object_unref(sink_pad);

    if (GST_PAD_LINK_FAILED(link_ret))
    {
        g_printerr("[%s] Link failed: %s\n",
                   branch,
                   gst_pad_link_get_name(link_ret));
        return FALSE;
    }

    g_print("[%s] LINK: %s -> %s:sink\n",
            branch,
            GST_OBJECT_NAME(new_pad),
            GST_OBJECT_NAME(target));

    return TRUE;
}

static void pad_added_cb(
    GstElement *src,
    GstPad *new_pad,
    gpointer user_data)
{
    AppData *app = user_data;
    GstCaps *caps = gst_pad_get_current_caps(new_pad);

    if (caps == NULL)
        caps = gst_pad_query_caps(new_pad, NULL);

    if (caps == NULL)
        return;

    if (gst_caps_is_any(caps) ||
        gst_caps_is_empty(caps) ||
        gst_caps_get_size(caps) == 0)
    {
        gst_caps_unref(caps);
        return;
    }

    const GstStructure *structure = gst_caps_get_structure(caps, 0);
    const gchar *media_type = gst_structure_get_name(structure);

    g_print("[PAD-ADDED] %s:%s type=%s\n",
            GST_OBJECT_NAME(src),
            GST_OBJECT_NAME(new_pad),
            media_type);

    if (g_str_has_prefix(media_type, "video/x-raw"))
    {
        if (!app->video_linked &&
            link_dynamic_pad(new_pad, app->video_queue, "VIDEO"))
        {
            app->video_linked = TRUE;
        }
    }
    else if (g_str_has_prefix(media_type, "audio/x-raw"))
    {
        if (!app->audio_linked &&
            link_dynamic_pad(new_pad, app->audio_queue, "AUDIO"))
        {
            app->audio_linked = TRUE;
        }
    }

    gst_caps_unref(caps);
}

/* ================================================================
 * BUS
 * ================================================================ */

static gboolean bus_cb(
    GstBus *bus,
    GstMessage *msg,
    gpointer user_data)
{
    AppData *app = user_data;
    (void)bus;

    switch (GST_MESSAGE_TYPE(msg))
    {
    case GST_MESSAGE_ERROR:
    {
        GError *error = NULL;
        gchar *debug = NULL;

        gst_message_parse_error(msg, &error, &debug);

        g_printerr("\n[ERROR] %s: %s\n",
                   GST_OBJECT_NAME(GST_MESSAGE_SRC(msg)),
                   error ? error->message : "unknown");
        g_printerr("[DEBUG] %s\n", debug ? debug : "none");

        g_clear_error(&error);
        g_free(debug);
        g_main_loop_quit(app->loop);
        break;
    }

    case GST_MESSAGE_WARNING:
    {
        GError *warning = NULL;
        gchar *debug = NULL;

        gst_message_parse_warning(msg, &warning, &debug);

        g_printerr("\n[WARNING] %s: %s\n",
                   GST_OBJECT_NAME(GST_MESSAGE_SRC(msg)),
                   warning ? warning->message : "unknown");

        g_clear_error(&warning);
        g_free(debug);
        break;
    }

    case GST_MESSAGE_EOS:
        g_print("\n[BUS] EOS message\n");
        g_main_loop_quit(app->loop);
        break;

    case GST_MESSAGE_STATE_CHANGED:
    {
        if (GST_MESSAGE_SRC(msg) != GST_OBJECT(app->pipeline))
            break;

        GstState old_state;
        GstState new_state;
        GstState pending_state;

        gst_message_parse_state_changed(
            msg,
            &old_state,
            &new_state,
            &pending_state);

        app->current_state = new_state;

        g_print("[STATE] %s -> %s\n",
                gst_element_state_get_name(old_state),
                gst_element_state_get_name(new_state));
        break;
    }

    default:
        break;
    }

    return G_SOURCE_CONTINUE;
}

/* ================================================================
 * STDIN
 * ================================================================ */

static gboolean stdin_cb(
    gint fd,
    GIOCondition condition,
    gpointer user_data)
{
    AppData *app = user_data;
    char line[128];

    (void)fd;

    if (condition & (G_IO_HUP | G_IO_ERR | G_IO_NVAL))
    {
        g_main_loop_quit(app->loop);
        return G_SOURCE_CONTINUE;
    }

    if (!(condition & G_IO_IN))
        return G_SOURCE_CONTINUE;

    if (fgets(line, sizeof(line), stdin) == NULL)
    {
        g_main_loop_quit(app->loop);
        return G_SOURCE_CONTINUE;
    }

    g_strstrip(line);

    if (g_strcmp0(line, "q") == 0)
    {
        g_main_loop_quit(app->loop);
    }
    else if (g_strcmp0(line, "b") == 0)
    {
        g_atomic_int_set(&app->inspect_next_buffer, TRUE);
        g_print("[BUFFER] Will inspect the next video buffer + metadata\n");
    }
    else if (g_strcmp0(line, "m") == 0)
    {
        run_manual_video_meta_demo(app);
    }
    else if (g_strcmp0(line, "d") == 0)
    {
        run_video_meta_pool_demo(app);
    }
    else if (g_strcmp0(line, "a") == 0)
    {
        inspect_allocation_query(app);
    }
    else if (g_strcmp0(line, "p") == 0)
    {
        GstState target =
            app->desired_state == GST_STATE_PLAYING
                ? GST_STATE_PAUSED
                : GST_STATE_PLAYING;

        if (!request_state(app, target))
            g_main_loop_quit(app->loop);
    }
    else if (line[0] == 's' && g_ascii_isspace(line[1]))
    {
        gchar *end = NULL;
        const gchar *number = line + 1;

        while (g_ascii_isspace(*number))
            number++;

        gdouble seconds = g_ascii_strtod(number, &end);

        while (end != NULL && g_ascii_isspace(*end))
            end++;

        if (end == number || (end != NULL && *end != '\0'))
        {
            g_printerr("[APP] Usage: s <seconds>\n");
        }
        else
        {
            seek_to_seconds(app, seconds);
        }
    }
    else if (g_strcmp0(line, "i") == 0)
    {
        print_status(app);
    }
    else if (g_strcmp0(line, "h") == 0)
    {
        print_help();
    }
    else if (line[0] != '\0')
    {
        g_printerr("[APP] Unknown command: %s\n", line);
    }

    return G_SOURCE_CONTINUE;
}

/* ================================================================
 * MAIN
 * ================================================================ */

int main(int argc, char *argv[])
{
    AppData app = {0};
    GstBus *bus = NULL;
    GstCaps *rgb_caps = NULL;
    const gchar *uri;
    int ret = 0;

    gst_init(&argc, &argv);

    uri = argc >= 2 ? argv[1] : DEFAULT_VIDEO_URI;

    app.current_state = GST_STATE_NULL;
    app.desired_state = GST_STATE_PLAYING;

    g_atomic_int_set(&app.frame_count, 0);
    g_atomic_int_set(&app.inspect_next_buffer, TRUE);

    app.loop = g_main_loop_new(NULL, FALSE);
    app.pipeline = gst_pipeline_new("gstmeta-player");

    if (app.loop == NULL || app.pipeline == NULL)
    {
        g_printerr("[APP] Cannot create application objects\n");
        ret = -1;
        goto cleanup;
    }

    app.source = create_and_add(app.pipeline, "uridecodebin", "source");

    app.video_queue =
        create_and_add(app.pipeline, "queue", "video-queue");
    app.video_convert =
        create_and_add(app.pipeline, "videoconvert", "video-convert");
    app.video_filter =
        create_and_add(app.pipeline, "capsfilter", "video-filter");
    app.video_sink =
        create_and_add(app.pipeline, "autovideosink", "video-sink");

    app.audio_queue =
        create_and_add(app.pipeline, "queue", "audio-queue");
    app.audio_convert =
        create_and_add(app.pipeline, "audioconvert", "audio-convert");
    app.audio_resample =
        create_and_add(app.pipeline, "audioresample", "audio-resample");
    app.audio_sink =
        create_and_add(app.pipeline, "autoaudiosink", "audio-sink");

    if (app.source == NULL ||
        app.video_queue == NULL ||
        app.video_convert == NULL ||
        app.video_filter == NULL ||
        app.video_sink == NULL ||
        app.audio_queue == NULL ||
        app.audio_convert == NULL ||
        app.audio_resample == NULL ||
        app.audio_sink == NULL)
    {
        ret = -1;
        goto cleanup;
    }

    g_object_set(app.source, "uri", uri, NULL);

    rgb_caps = gst_caps_new_simple(
        "video/x-raw",
        "format", G_TYPE_STRING, "RGB",
        NULL);

    g_object_set(app.video_filter, "caps", rgb_caps, NULL);
    gst_caps_unref(rgb_caps);
    rgb_caps = NULL;

    if (!gst_element_link_many(
            app.video_queue,
            app.video_convert,
            app.video_filter,
            app.video_sink,
            NULL))
    {
        g_printerr("[APP] Cannot link video branch\n");
        ret = -1;
        goto cleanup;
    }

    if (!gst_element_link_many(
            app.audio_queue,
            app.audio_convert,
            app.audio_resample,
            app.audio_sink,
            NULL))
    {
        g_printerr("[APP] Cannot link audio branch\n");
        ret = -1;
        goto cleanup;
    }

    g_signal_connect(
        app.source,
        "pad-added",
        G_CALLBACK(pad_added_cb),
        &app);

    /* ============================================================
     * LESSON 17 BUFFER + META PROBE
     * ============================================================ */

    app.probe_pad = gst_element_get_static_pad(app.video_filter, "src");

    if (app.probe_pad == NULL)
    {
        g_printerr("[APP] Cannot get video-filter:src\n");
        ret = -1;
        goto cleanup;
    }

    app.buffer_probe_id = gst_pad_add_probe(
        app.probe_pad,
        GST_PAD_PROBE_TYPE_BUFFER,
        video_buffer_probe_cb,
        &app,
        NULL);

    if (app.buffer_probe_id == 0)
    {
        g_printerr("[APP] Cannot install buffer probe\n");
        ret = -1;
        goto cleanup;
    }

    bus = gst_element_get_bus(app.pipeline);
    app.bus_watch_id = gst_bus_add_watch(bus, bus_cb, &app);
    gst_object_unref(bus);
    bus = NULL;

    if (app.bus_watch_id == 0)
    {
        g_printerr("[APP] Cannot install bus watch\n");
        ret = -1;
        goto cleanup;
    }

    app.stdin_watch_id = g_unix_fd_add(
        STDIN_FILENO,
        G_IO_IN | G_IO_HUP | G_IO_ERR | G_IO_NVAL,
        stdin_cb,
        &app);

    if (app.stdin_watch_id == 0)
    {
        g_printerr("[APP] Cannot install stdin watch\n");
        ret = -1;
        goto cleanup;
    }

    if (!request_state(&app, GST_STATE_PLAYING))
    {
        ret = -1;
        goto cleanup;
    }

    g_print("[APP] URI: %s\n", uri);
    print_help();
    g_main_loop_run(app.loop);

cleanup:

    if (app.stdin_watch_id != 0)
        g_source_remove(app.stdin_watch_id);

    if (app.bus_watch_id != 0)
        g_source_remove(app.bus_watch_id);

    if (app.pipeline != NULL)
        gst_element_set_state(app.pipeline, GST_STATE_NULL);

    if (app.probe_pad != NULL)
    {
        if (app.buffer_probe_id != 0)
            gst_pad_remove_probe(app.probe_pad, app.buffer_probe_id);

        gst_object_unref(app.probe_pad);
        app.probe_pad = NULL;
    }

    if (rgb_caps != NULL)
        gst_caps_unref(rgb_caps);

    if (bus != NULL)
        gst_object_unref(bus);

    if (app.pipeline != NULL)
        gst_object_unref(app.pipeline);

    if (app.loop != NULL)
        g_main_loop_unref(app.loop);

    g_print("[APP] Cleanup complete\n");
    return ret;
}
