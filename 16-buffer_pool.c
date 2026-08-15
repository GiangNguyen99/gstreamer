/*
 * Lesson 16 - GstBufferPool + GST_QUERY_ALLOCATION
 *
 * Build-up from Lesson 15:
 *   - Keep the manual audio/video pipeline.
 *   - Keep RGB video so buffer sizes are easy to reason about.
 *   - Inspect real pipeline buffers and their pool owner.
 *   - Inspect downstream GST_QUERY_ALLOCATION results.
 *   - Create/configure/activate a GstBufferPool explicitly.
 *   - Acquire buffers, demonstrate max-buffer exhaustion with DONTWAIT,
 *     return buffers by unref, and acquire again to observe reuse.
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
 *                   |
 *             autovideosink
 *
 * Core mental model:
 *
 *   GST_QUERY_ALLOCATION
 *          |
 *          v
 *   pool / allocator / meta preferences
 *          |
 *          v
 *   GstBufferPool --acquire--> GstBuffer --contains--> GstMemory
 *          ^                         |
 *          |                         |
 *          +------ unref/return -----+
 */

#include <gst/gst.h>
#include <gst/video/video.h>

#include <glib.h>
#include <glib-unix.h>

#include <stdio.h>
#include <unistd.h>

#define DEFAULT_VIDEO_URI \
    "https://gstreamer.freedesktop.org/data/media/sintel_trailer-480p.webm"

#define DEMO_BUFFER_SIZE 1024
#define DEMO_MIN_BUFFERS 2
#define DEMO_MAX_BUFFERS 2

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
static void print_buffer_summary(GstBuffer *buffer);

static gboolean configure_buffer_pool(
    GstBufferPool *pool,
    GstCaps *caps,
    guint size,
    guint min_buffers,
    guint max_buffers);

static void print_buffer_pool_config(GstBufferPool *pool);
static gboolean exercise_buffer_pool(GstBufferPool *pool);
static void run_standalone_pool_demo(void);
static gboolean run_negotiated_video_pool_demo(AppData *app);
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
        "  b       Inspect the next real pipeline GstBuffer\n"
        "  a       Inspect downstream GST_QUERY_ALLOCATION\n"
        "  d       Create a demo GstBufferPool using negotiated video caps\n"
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
 * LESSON 16: BUFFER POOL CONFIGURATION
 * ================================================================ */

static gboolean configure_buffer_pool(
    GstBufferPool *pool,
    GstCaps *caps,
    guint size,
    guint min_buffers,
    guint max_buffers)
{
    GstStructure *config = NULL;
    GstAllocationParams params;

    g_return_val_if_fail(pool != NULL, FALSE);

    config = gst_buffer_pool_get_config(pool);
    if (config == NULL)
        return FALSE;

    /*
     * Mandatory pool parameters:
     *   caps         - format/property of buffers, may be NULL
     *   size         - bytes per buffer
     *   min_buffers  - minimum/preallocated buffers
     *   max_buffers  - maximum outstanding buffers; 0 = unlimited
     */
    gst_buffer_pool_config_set_params(
        config,
        caps,
        size,
        min_buffers,
        max_buffers);

    /*
     * Use the pool's default allocator with default allocation params.
     * allocator == NULL is valid because params is provided.
     */
    gst_allocation_params_init(&params);
    gst_buffer_pool_config_set_allocator(config, NULL, &params);

    /* gst_buffer_pool_set_config() takes ownership of config. */
    if (!gst_buffer_pool_set_config(pool, config))
    {
        g_printerr("[POOL] Cannot apply pool configuration\n");
        return FALSE;
    }

    return TRUE;
}

static void print_buffer_pool_config(GstBufferPool *pool)
{
    GstStructure *config = NULL;
    GstCaps *caps = NULL;
    GstAllocator *allocator = NULL;
    GstAllocationParams params;
    guint size = 0;
    guint min_buffers = 0;
    guint max_buffers = 0;
    gchar *caps_text = NULL;

    g_return_if_fail(pool != NULL);

    config = gst_buffer_pool_get_config(pool);
    if (config == NULL)
        return;

    gst_buffer_pool_config_get_params(
        config,
        &caps,
        &size,
        &min_buffers,
        &max_buffers);

    gst_allocation_params_init(&params);
    gst_buffer_pool_config_get_allocator(
        config,
        &allocator,
        &params);

    if (caps != NULL)
        caps_text = gst_caps_to_string(caps);

    g_print("    object       : %s\n",
            GST_OBJECT_NAME(pool) ? GST_OBJECT_NAME(pool) : "unnamed");
    g_print("    active       : %s\n",
            gst_buffer_pool_is_active(pool) ? "yes" : "no");
    g_print("    caps         : %s\n",
            caps_text ? caps_text : "none");
    g_print("    buffer size  : %u bytes\n", size);
    g_print("    min buffers  : %u\n", min_buffers);
    g_print("    max buffers  : %u%s\n",
            max_buffers,
            max_buffers == 0 ? " (unlimited)" : "");
    g_print("    allocator    : %s\n",
            allocator != NULL && GST_OBJECT_NAME(allocator)
                ? GST_OBJECT_NAME(allocator)
                : "default");
    g_print("    align mask   : %zu\n", params.align);
    g_print("    prefix       : %zu\n", params.prefix);
    g_print("    padding      : %zu\n", params.padding);

    g_free(caps_text);
    gst_structure_free(config);
}

/* ================================================================
 * LESSON 16: ACQUIRE -> USE -> UNREF -> RETURN -> REUSE
 * ================================================================ */

static gboolean exercise_buffer_pool(GstBufferPool *pool)
{
    GstBuffer *buffer_a = NULL;
    GstBuffer *buffer_b = NULL;
    GstBuffer *buffer_c = NULL;
    GstBuffer *buffer_extra = NULL;
    GstBufferPoolAcquireParams dontwait_params = {0};
    GstFlowReturn flow;
    gpointer old_buffer_address = NULL;
    gpointer old_memory_address = NULL;
    gpointer new_memory_address = NULL;

    if (!gst_buffer_pool_set_active(pool, TRUE))
    {
        g_printerr("[POOL] Cannot activate pool\n");
        return FALSE;
    }

    g_print("\n[POOL] Activated\n");

    flow = gst_buffer_pool_acquire_buffer(pool, &buffer_a, NULL);
    if (flow != GST_FLOW_OK)
        goto acquire_failed;

    flow = gst_buffer_pool_acquire_buffer(pool, &buffer_b, NULL);
    if (flow != GST_FLOW_OK)
        goto acquire_failed;

    g_print("[POOL] acquire A : buffer=%p memory=%p size=%zu\n",
            (void *)buffer_a,
            gst_buffer_n_memory(buffer_a) > 0
                ? (void *)gst_buffer_peek_memory(buffer_a, 0)
                : NULL,
            gst_buffer_get_size(buffer_a));

    g_print("[POOL] acquire B : buffer=%p memory=%p size=%zu\n",
            (void *)buffer_b,
            gst_buffer_n_memory(buffer_b) > 0
                ? (void *)gst_buffer_peek_memory(buffer_b, 0)
                : NULL,
            gst_buffer_get_size(buffer_b));

    /*
     * This lesson configures max_buffers=2.
     * Both buffers are now outstanding. DONTWAIT lets us demonstrate
     * exhaustion without blocking the application.
     */
    dontwait_params.flags = GST_BUFFER_POOL_ACQUIRE_FLAG_DONTWAIT;

    flow = gst_buffer_pool_acquire_buffer(
        pool,
        &buffer_extra,
        &dontwait_params);

    g_print("[POOL] acquire extra with DONTWAIT -> %s\n",
            gst_flow_get_name(flow));

    if (buffer_extra != NULL)
    {
        /* Defensive cleanup if a custom pool behaves differently. */
        gst_buffer_unref(buffer_extra);
        buffer_extra = NULL;
    }

    old_buffer_address = buffer_a;
    if (gst_buffer_n_memory(buffer_a) > 0)
        old_memory_address = gst_buffer_peek_memory(buffer_a, 0);

    /*
     * Important: we do not call gst_buffer_pool_release_buffer().
     * Dropping the last ref is the normal API. The buffer is returned
     * automatically to the pool.
     */
    gst_buffer_unref(buffer_a);
    buffer_a = NULL;

    g_print("[POOL] unref A -> returned to pool\n");

    flow = gst_buffer_pool_acquire_buffer(pool, &buffer_c, NULL);
    if (flow != GST_FLOW_OK)
        goto acquire_failed;

    if (gst_buffer_n_memory(buffer_c) > 0)
        new_memory_address = gst_buffer_peek_memory(buffer_c, 0);

    g_print("[POOL] acquire C : buffer=%p memory=%p size=%zu\n",
            (void *)buffer_c,
            new_memory_address,
            gst_buffer_get_size(buffer_c));

    g_print("[POOL] buffer object reused : %s\n",
            old_buffer_address == (gpointer)buffer_c ? "yes" : "not this time");
    g_print("[POOL] memory block reused  : %s\n",
            old_memory_address == new_memory_address ? "yes" : "not this time");

    g_print(
        "[POOL] Note: pointer reuse is observable but should not be relied on\n"
        "       as an application-level guarantee.\n");

    gst_buffer_unref(buffer_b);
    gst_buffer_unref(buffer_c);
    buffer_b = NULL;
    buffer_c = NULL;

    if (!gst_buffer_pool_set_active(pool, FALSE))
    {
        g_printerr("[POOL] Cannot deactivate pool cleanly\n");
        return FALSE;
    }

    g_print("[POOL] Deactivated\n");
    return TRUE;

acquire_failed:
    g_printerr("[POOL] acquire failed: %s\n", gst_flow_get_name(flow));

    if (buffer_a != NULL)
        gst_buffer_unref(buffer_a);
    if (buffer_b != NULL)
        gst_buffer_unref(buffer_b);
    if (buffer_c != NULL)
        gst_buffer_unref(buffer_c);
    if (buffer_extra != NULL)
        gst_buffer_unref(buffer_extra);

    gst_buffer_pool_set_active(pool, FALSE);
    return FALSE;
}

/* ================================================================
 * LESSON 16: SMALL STANDALONE POOL DEMO
 * ================================================================ */

static void run_standalone_pool_demo(void)
{
    GstBufferPool *pool = NULL;

    g_print("\n========== STANDALONE BUFFER POOL DEMO ==========\n");

    pool = gst_buffer_pool_new();
    if (pool == NULL)
    {
        g_printerr("[DEMO] Cannot create GstBufferPool\n");
        return;
    }

    if (!configure_buffer_pool(
            pool,
            NULL,
            DEMO_BUFFER_SIZE,
            DEMO_MIN_BUFFERS,
            DEMO_MAX_BUFFERS))
    {
        gst_object_unref(pool);
        return;
    }

    print_buffer_pool_config(pool);
    exercise_buffer_pool(pool);

    gst_object_unref(pool);

    g_print("=================================================\n\n");
}

/* ================================================================
 * LESSON 16: POOL USING THE NEGOTIATED VIDEO FORMAT
 * ================================================================ */

static gboolean run_negotiated_video_pool_demo(AppData *app)
{
    GstCaps *caps = NULL;
    GstBufferPool *pool = NULL;
    GstVideoInfo info;
    gchar *caps_text = NULL;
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
        gst_caps_unref(caps);
        return FALSE;
    }

    caps_text = gst_caps_to_string(caps);

    g_print("\n========== NEGOTIATED VIDEO POOL DEMO ==========\n");
    g_print("Caps           : %s\n", caps_text ? caps_text : "unknown");
    g_print("Frame size     : %zu bytes\n", (gsize)GST_VIDEO_INFO_SIZE(&info));
    g_print("Dimensions     : %ux%u\n",
            GST_VIDEO_INFO_WIDTH(&info),
            GST_VIDEO_INFO_HEIGHT(&info));

    pool = gst_buffer_pool_new();
    if (pool == NULL)
        goto done;

    ok = configure_buffer_pool(
        pool,
        caps,
        (guint)GST_VIDEO_INFO_SIZE(&info),
        DEMO_MIN_BUFFERS,
        DEMO_MAX_BUFFERS);

    if (!ok)
        goto done;

    print_buffer_pool_config(pool);
    ok = exercise_buffer_pool(pool);

    g_print(
        "[VIDEO-POOL] This custom pool is only a teaching demo.\n"
        "             The running pipeline keeps its own negotiated allocation.\n");

    g_print("================================================\n\n");

done:
    if (pool != NULL)
        gst_object_unref(pool);
    g_free(caps_text);
    gst_caps_unref(caps);
    return ok;
}

/* ================================================================
 * LESSON 16: GST_QUERY_ALLOCATION
 * ================================================================ */

static gboolean inspect_allocation_query(AppData *app)
{
    GstCaps *caps = NULL;
    GstQuery *query = NULL;
    gboolean ok = FALSE;
    gboolean need_pool = FALSE;

    if (app->probe_pad == NULL)
        return FALSE;

    caps = gst_pad_get_current_caps(app->probe_pad);
    if (caps == NULL)
    {
        g_printerr("[ALLOCATION] No negotiated caps yet\n");
        return FALSE;
    }

    /* TRUE means: upstream is able to use a downstream-provided pool. */
    query = gst_query_new_allocation(caps, TRUE);
    ok = gst_pad_peer_query(app->probe_pad, query);

    g_print("\n========== GST_QUERY_ALLOCATION ==========\n");

    if (!ok)
    {
        g_print("Downstream did not answer the allocation query.\n");
        g_print("Upstream may still use a default allocation strategy.\n");
        goto done;
    }

    gst_query_parse_allocation(query, NULL, &need_pool);

    guint n_pools = gst_query_get_n_allocation_pools(query);
    guint n_allocators = gst_query_get_n_allocation_params(query);
    guint n_metas = gst_query_get_n_allocation_metas(query);

    g_print("need-pool      : %s\n", need_pool ? "yes" : "no");
    g_print("Pool entries   : %u\n", n_pools);
    g_print("Allocator entries: %u\n", n_allocators);
    g_print("Meta entries   : %u\n", n_metas);

    for (guint i = 0; i < n_pools; i++)
    {
        GstBufferPool *pool = NULL;
        guint size = 0;
        guint min_buffers = 0;
        guint max_buffers = 0;

        gst_query_parse_nth_allocation_pool(
            query,
            i,
            &pool,
            &size,
            &min_buffers,
            &max_buffers);

        g_print("\n  [Pool downstream suggestion #%u]\n", i);
        g_print("    pool object  : %s\n",
                pool != NULL && GST_OBJECT_NAME(pool)
                    ? GST_OBJECT_NAME(pool)
                    : "none (parameters only)");
        g_print("    buffer size  : %u bytes\n", size);
        g_print("    min buffers  : %u\n", min_buffers);
        g_print("    max buffers  : %u%s\n\n",
                max_buffers,
                max_buffers == 0 ? " (unlimited/unspecified)" : "");

        if (pool != NULL)
        {
            print_buffer_pool_config(pool);
            gst_object_unref(pool);
        }
    }

    for (guint i = 0; i < n_allocators; i++)
    {
        GstAllocator *allocator = NULL;
        GstAllocationParams params;

        gst_allocation_params_init(&params);
        gst_query_parse_nth_allocation_param(
            query,
            i,
            &allocator,
            &params);

        g_print("\n  [Allocator suggestion #%u]\n", i);
        g_print("    allocator    : %s\n",
                allocator != NULL && GST_OBJECT_NAME(allocator)
                    ? GST_OBJECT_NAME(allocator)
                    : "default");
        g_print("    memory type  : %s\n",
                allocator != NULL && allocator->mem_type
                    ? allocator->mem_type
                    : "default/system-compatible");
        /*
                underlying allocation
        ┌──────────┬────────────────────────┬─────────┐
        │ prefix   │ usable memory          │ padding │
        └──────────┴────────────────────────┴─────────┘
                    ↑
                    data
        */
        g_print("    align mask   : %zu\n", params.align);
        g_print("    prefix       : %zu\n", params.prefix);
        g_print("    padding      : %zu\n", params.padding);

        if (allocator != NULL)
            gst_object_unref(allocator);
    }

    for (guint i = 0; i < n_metas; i++)
    {
        const GstStructure *params = NULL;
        GType api = gst_query_parse_nth_allocation_meta(
            query,
            i,
            &params);

        g_print("\n  [Meta suggestion #%u]\n", i);
        g_print("    API type     : %s\n", g_type_name(api));

        if (params != NULL)
        {
            gchar *text = gst_structure_to_string(params);
            g_print("    params       : %s\n", text);
            g_free(text);
        }
    }

    if (n_pools == 0)
        g_print("\nNo explicit pool was proposed by downstream.\n");

    if (n_allocators == 0)
        g_print("No explicit allocator was proposed;\n");

    g_print("==========================================\n\n");

done:
    gst_query_unref(query);
    gst_caps_unref(caps);
    return ok;
}

/* ================================================================
 * LESSON 16: REAL PIPELINE BUFFER
 * ================================================================ */

static void print_buffer_summary(GstBuffer *buffer)
{
    GstBufferPool *pool = buffer->pool;

    g_print("\n========== REAL PIPELINE BUFFER ==========\n");
    g_print("Buffer ptr     : %p\n", (void *)buffer);
    g_print("Size           : %zu bytes\n", gst_buffer_get_size(buffer));
    g_print("Memory blocks  : %u\n", gst_buffer_n_memory(buffer));
    g_print("Writable       : %s\n",
            gst_buffer_is_writable(buffer) ? "yes" : "no");
    g_print("Pool owner     : %s\n",
            pool != NULL && GST_OBJECT_NAME(pool)
                ? GST_OBJECT_NAME(pool)
                : "none/not exposed here");

    print_time_field("PTS", GST_BUFFER_PTS(buffer));
    print_time_field("DTS", GST_BUFFER_DTS(buffer));
    print_time_field("duration", GST_BUFFER_DURATION(buffer));

    if (gst_buffer_n_memory(buffer) > 0)
    {
        GstMemory *memory = gst_buffer_peek_memory(buffer, 0);

        g_print("    first memory : %p\n", (void *)memory);
        g_print("    memory type  : %s\n",
                memory != NULL &&
                        memory->allocator != NULL &&
                        memory->allocator->mem_type != NULL
                    ? memory->allocator->mem_type
                    : "unknown");
    }

    g_print("==========================================\n\n");
}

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
        g_print("[BUFFER] Will inspect the next video buffer\n");
    }
    else if (g_strcmp0(line, "a") == 0)
    {
        inspect_allocation_query(app);
    }
    else if (g_strcmp0(line, "d") == 0)
    {
        run_negotiated_video_pool_demo(app);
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

    /* A deterministic pool lifecycle demo before the pipeline starts. */
    run_standalone_pool_demo();

    app.loop = g_main_loop_new(NULL, FALSE);
    app.pipeline = gst_pipeline_new("buffer-pool-player");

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
     * LESSON 16 BUFFER PROBE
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
