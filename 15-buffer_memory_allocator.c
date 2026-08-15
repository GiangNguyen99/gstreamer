/*
 * Lesson 15 - GstBuffer + GstMemory + GstAllocator + Allocation Query
 *
 * Build-up from Lesson 14:
 *   - Keep the manual audio/video pipeline.
 *   - Keep RGB video so memory contents are easy to understand.
 *   - Focus the buffer probe on GstBuffer/GstMemory inspection.
 *   - Demonstrate GstAllocator -> GstMemory -> GstBuffer ownership.
 *   - Demonstrate map/unmap and buffer writability (copy-on-write).
 *   - Add an ALLOCATION query inspector for GstBufferPool/GstAllocator.
 *   - Keep a small SEGMENT event probe so seek still has context.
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
 *   GstAllocator --alloc--> GstMemory --owned by--> GstBuffer
 *                                             |
 *                                      PTS / duration / meta
 *
 *   GstBuffer may contain one or more GstMemory blocks.
 *   map/unmap gives CPU access to the bytes inside GstMemory.
 */
/*
Buffer
gst_buffer_new();
gst_buffer_get_size();
gst_buffer_n_memory();
gst_buffer_peek_memory();
gst_buffer_map();
gst_buffer_unmap();
gst_buffer_make_writable();

Memory
gst_memory_get_sizes();
gst_memory_map();
gst_memory_unmap();

Allocator
gst_allocator_find();
gst_allocator_alloc();

Allocation negotiation
gst_query_new_allocation();
gst_query_get_n_allocation_pools();
gst_query_get_n_allocation_params();
*/


#include <gst/gst.h>
#include <gst/video/video.h>

#include <glib.h>
#include <glib-unix.h>

#include <stdio.h>
#include <unistd.h>

#define DEFAULT_VIDEO_URI \
    "https://gstreamer.freedesktop.org/data/media/sintel_trailer-480p.webm"

#define HEX_PREVIEW_BYTES 16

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
    gulong event_probe_id;

    GMainLoop *loop;

    GstState current_state;
    GstState desired_state;

    gboolean video_linked;
    gboolean audio_linked;

    gint effect_enabled;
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

static GstPadProbeReturn video_event_probe_cb(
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
static void print_time_field(const gchar *name, guint64 value);

static void run_allocator_demo(void);
static void print_hex_preview(const guint8 *data, gsize size);
static void print_buffer_layout(GstBuffer *buffer);
static gboolean inspect_allocation_query(AppData *app);
static gboolean draw_red_rectangle(
    GstPad *pad,
    GstPadProbeInfo *info,
    GstBuffer *buffer,
    gboolean verbose);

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
        "  b       Inspect the next GstBuffer + GstMemory blocks\n"
        "  a       Inspect downstream ALLOCATION query\n"
        "  e       Toggle red rectangle effect\n"
        "  p       Play / Pause\n"
        "  s <sec> Seek to absolute time, e.g. s 30\n"
        "  i       Status\n"
        "  h       Help\n"
        "  q       Quit\n\n");
}

static void print_status(AppData *app)
{
    gint frame_count = g_atomic_int_get(&app->frame_count);
    gint effect_enabled = g_atomic_int_get(&app->effect_enabled);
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
    g_print("Effect        : %s\n", effect_enabled ? "RED RECTANGLE" : "OFF");
    g_print("Probe frames  : %d\n", frame_count);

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

    if (app->probe_pad != NULL)
        g_print("Probe pad     : %s\n", GST_OBJECT_NAME(app->probe_pad));

    g_print("============================\n\n");
}

static void print_time_field(const gchar *name, guint64 value)
{
    if (value == GST_CLOCK_TIME_NONE)
    {
        g_print("    %-12s : NONE\n", name);
        return;
    }

    g_print("    %-12s : %" GST_TIME_FORMAT "\n",
            name,
            GST_TIME_ARGS((GstClockTime)value));
}

/* ================================================================
 * LESSON 15: ALLOCATOR -> MEMORY -> BUFFER DEMO
 * ================================================================ */

static void print_hex_preview(const guint8 *data, gsize size)
{
    gsize count = MIN(size, (gsize)HEX_PREVIEW_BYTES);

    g_print("    data preview :");

    for (gsize i = 0; i < count; i++)
        g_print(" %02X", data[i]);

    if (size > count)
        g_print(" ...");

    g_print("\n");
}

static void run_allocator_demo(void)
{
    GstAllocator *allocator = NULL;
    GstMemory *memory = NULL;
    GstBuffer *buffer = NULL;
    GstMapInfo map = GST_MAP_INFO_INIT;

    g_print("\n========== ALLOCATOR DEMO ==========\n");

    /* NULL means: find/use the current default allocator. */
    allocator = gst_allocator_find(NULL);

    if (allocator == NULL)
    {
        g_printerr("[DEMO] Cannot find default allocator\n");
        return;
    }

    g_print("Allocator      : %s\n",
            GST_OBJECT_NAME(allocator) ? GST_OBJECT_NAME(allocator) : "unnamed");
    g_print("Memory type    : %s\n",
            allocator->mem_type ? allocator->mem_type : "unknown");

    /* GstAllocator creates GstMemory. */
    memory = gst_allocator_alloc(allocator, 32, NULL);

    if (memory == NULL)
    {
        g_printerr("[DEMO] gst_allocator_alloc() failed\n");
        gst_object_unref(allocator);
        return;
    }

    /* map/unmap is the controlled way to access memory bytes. */
    if (gst_memory_map(memory, &map, GST_MAP_WRITE))
    {
        for (gsize i = 0; i < map.size; i++)
            map.data[i] = (guint8)i;

        gst_memory_unmap(memory, &map);
    }

    if (gst_memory_map(memory, &map, GST_MAP_READ))
    {
        g_print("Memory size    : %zu bytes\n", map.size);
        print_hex_preview(map.data, map.size);
        gst_memory_unmap(memory, &map);
    }

    /*
     * append_memory() transfers ownership of 'memory' to the buffer.
     * Do NOT gst_memory_unref(memory) after this successful call.
     */
    buffer = gst_buffer_new();
    gst_buffer_append_memory(buffer, memory);
    memory = NULL;

    g_print("Buffer size    : %zu bytes\n", gst_buffer_get_size(buffer));
    g_print("Memory blocks  : %u\n", gst_buffer_n_memory(buffer));
    g_print("Ownership      : GstBuffer now owns the GstMemory\n");

    /* Buffer-level map exposes the bytes represented by the whole buffer. */
    if (gst_buffer_map(buffer, &map, GST_MAP_READ))
    {
        g_print("Buffer map     : %zu bytes\n", map.size);
        print_hex_preview(map.data, map.size);
        gst_buffer_unmap(buffer, &map);
    }

    g_print("====================================\n\n");

    gst_buffer_unref(buffer);
    gst_object_unref(allocator);
}

/* ================================================================
 * LESSON 15: INSPECT A REAL PIPELINE BUFFER
 * ================================================================ */

static void print_buffer_layout(GstBuffer *buffer)
{
    guint n_memory = gst_buffer_n_memory(buffer);

    g_print("\n========== GSTBUFFER =========="
            "\n");
    g_print("Buffer ptr      : %p\n", (void *)buffer);
    g_print("Total size      : %zu bytes\n", gst_buffer_get_size(buffer));
    g_print("Memory blocks   : %u\n", n_memory);
    g_print("Buffer writable : %s\n",
            gst_buffer_is_writable(buffer) ? "yes" : "no");
    g_print("All mem writable: %s\n",
            gst_buffer_is_all_memory_writable(buffer) ? "yes" : "no");

    print_time_field("PTS", GST_BUFFER_PTS(buffer));
    print_time_field("DTS", GST_BUFFER_DTS(buffer));
    print_time_field("duration", GST_BUFFER_DURATION(buffer));

    for (guint i = 0; i < n_memory; i++)
    {
        GstMemory *memory = gst_buffer_peek_memory(buffer, i);
        GstMapInfo map = GST_MAP_INFO_INIT;
        gsize offset = 0;
        gsize maxsize = 0;
        gsize size = 0;

        if (memory == NULL)
            continue;

        size = gst_memory_get_sizes(memory, &offset, &maxsize);

        g_print("\n  [GstMemory #%u]\n", i);
        g_print("    ptr          : %p\n", (void *)memory);
        g_print("    size         : %zu\n", size);
        g_print("    offset       : %zu\n", offset);
        g_print("    maxsize      : %zu\n", maxsize);
        g_print("    writable     : %s\n",
                gst_memory_is_writable(memory) ? "yes" : "no");

        if (memory->allocator != NULL)
        {
            g_print("    allocator    : %s\n",
                    GST_OBJECT_NAME(memory->allocator)
                        ? GST_OBJECT_NAME(memory->allocator)
                        : "unnamed");
            g_print("    memory type  : %s\n",
                    memory->allocator->mem_type
                        ? memory->allocator->mem_type
                        : "unknown");
        }
        else
        {
            g_print("    allocator    : none\n");
        }

        /* Map each GstMemory independently: no assumption of one block. */
        if (gst_memory_map(memory, &map, GST_MAP_READ))
        {
            g_print("    mapped size  : %zu\n", map.size);
            print_hex_preview(map.data, map.size);
            gst_memory_unmap(memory, &map);
        }
        else
        {
            g_print("    map          : failed/not CPU mappable\n");
        }
    }

    g_print("=================================\n\n");
}

/* ================================================================
 * LESSON 15: ALLOCATION QUERY / BUFFER POOL
 * ================================================================ */

static gboolean inspect_allocation_query(AppData *app)
{
    GstCaps *caps = NULL;
    GstQuery *query = NULL;
    gboolean ok = FALSE;

    if (app->probe_pad == NULL)
        return FALSE;

    caps = gst_pad_get_current_caps(app->probe_pad);

    if (caps == NULL)
    {
        g_printerr("[ALLOCATION] No negotiated caps yet\n");
        return FALSE;
    }
    /*
    GstQuery *gst_query_new_allocation (GstCaps *caps,
                          gboolean need_pool);

    Nó tạo một:
    GST_QUERY_ALLOCATION
    để upstream hỏi downstream:
    Với caps này, anh muốn tôi allocate buffer theo cách nào?

    Quan trọng: downstream modify chính query object để thêm các suggestion.
            Element A                              Element B

            src pad                                sink pad
            │                                     │
            │ GST_QUERY_ALLOCATION                │
            ├────────────────────────────────────►│
            │                                     │
            │                          inspect caps
            │                                     │
            │                     add pool/allocator
            │                                     │
            ◄─────────────────────────────────────┤
            │    
    
    */
    query = gst_query_new_allocation(caps, TRUE);
    ok = gst_pad_peer_query(app->probe_pad, query);

    g_print("\n========== ALLOCATION QUERY ==========\n");

    if (!ok)
    {
        g_print("Downstream did not answer the allocation query.\n");
        g_print("This is allowed; upstream may use its defaults.\n");
        goto done;
    }

    guint n_pools = gst_query_get_n_allocation_pools(query);
    guint n_params = gst_query_get_n_allocation_params(query);

    g_print("Buffer pools    : %u\n", n_pools);
    g_print("Allocators      : %u\n", n_params);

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

        g_print("\n  [Pool #%u]\n", i);
        g_print("    object       : %s\n",
                pool && GST_OBJECT_NAME(pool) ? GST_OBJECT_NAME(pool) : "none");
        g_print("    buffer size  : %u\n", size);
        g_print("    min buffers  : %u\n", min_buffers);
        g_print("    max buffers  : %u\n", max_buffers);

        if (pool != NULL)
            gst_object_unref(pool);
    }

    for (guint i = 0; i < n_params; i++)
    {
        GstAllocator *allocator = NULL;
        GstAllocationParams params;

        gst_allocation_params_init(&params);
        gst_query_parse_nth_allocation_param(
            query,
            i,
            &allocator,
            &params);

        g_print("\n  [Allocator #%u]\n", i);
        g_print("    object       : %s\n",
                allocator && GST_OBJECT_NAME(allocator)
                    ? GST_OBJECT_NAME(allocator)
                    : "default");
        g_print("    memory type  : %s\n",
                allocator && allocator->mem_type
                    ? allocator->mem_type
                    : "default/system-compatible");
        g_print("    align mask   : %zu\n", params.align);
        g_print("    prefix       : %zu\n", params.prefix);
        g_print("    padding      : %zu\n", params.padding);

        if (allocator != NULL)
            gst_object_unref(allocator);
    }

    if (n_params == 0)
    {
        g_print("\nNo explicit allocator requested.\n");
        g_print("Downstream can work with the default allocator.\n");
    }

    g_print("======================================\n\n");

done:
    gst_query_unref(query);
    gst_caps_unref(caps);
    return ok;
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

    /* Inspect the first buffer after the seek. */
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

    g_print("\n[SEEK] Requested %.3f sec\n", seconds);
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

    g_print("[PAD-ADDED] %s:%s  type=%s\n",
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
 * RGB EFFECT - WRITABILITY / COPY-ON-WRITE
 * ================================================================ */

static gboolean draw_red_rectangle(
    GstPad *pad,
    GstPadProbeInfo *info,
    GstBuffer *buffer,
    gboolean verbose)
{
    GstCaps *caps = NULL;
    GstVideoInfo video_info;
    GstVideoFrame frame = {0};
    gpointer old_buffer_ptr = buffer;

    gst_video_info_init(&video_info);

    caps = gst_pad_get_current_caps(pad);

    if (caps == NULL)
        return FALSE;

    if (!gst_video_info_from_caps(&video_info, caps))
    {
        gst_caps_unref(caps);
        return FALSE;
    }

    gst_caps_unref(caps);

    if (GST_VIDEO_INFO_FORMAT(&video_info) != GST_VIDEO_FORMAT_RGB)
        return FALSE;

    /*
     * The probe receives a buffer owned by the data flow.
     * Before modifying metadata/memory, make it writable.
     * GStreamer may return the same buffer or a writable copy.
     */
    buffer = gst_buffer_make_writable(buffer);

    if (buffer == NULL)
    {
        g_printerr("[BUFFER] Cannot make buffer writable\n");
        return FALSE;
    }

    GST_PAD_PROBE_INFO_DATA(info) = buffer;

    if (verbose)
    {
        g_print("[WRITE] before ptr : %p\n", old_buffer_ptr);
        g_print("[WRITE] after ptr  : %p\n", (void *)buffer);
        g_print("[WRITE] copied?    : %s\n",
                old_buffer_ptr == (gpointer)buffer ? "no" : "yes");
        g_print("[WRITE] writable   : %s\n",
                gst_buffer_is_writable(buffer) ? "yes" : "no");
    }

    if (!gst_video_frame_map(
            &frame,
            &video_info,
            buffer,
            GST_MAP_READWRITE))
    {
        g_printerr("[BUFFER] Cannot map GstVideoFrame\n");
        return FALSE;
    }

    gint width = GST_VIDEO_FRAME_WIDTH(&frame);
    gint height = GST_VIDEO_FRAME_HEIGHT(&frame);
    guint8 *data = GST_VIDEO_FRAME_PLANE_DATA(&frame, 0);
    gint row_stride = GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0);
    gint pixel_stride = GST_VIDEO_FRAME_COMP_PSTRIDE(&frame, 0);

    if (pixel_stride >= 3)
    {
        gint rect_width = width / 2;
        gint rect_height = height / 2;

        for (gint y = 0; y < rect_height; y++)
        {
            guint8 *row = data + y * row_stride;

            for (gint x = 0; x < rect_width; x++)
            {
                if (y == 0 || y == rect_height - 1 ||
                    x == 0 || x == rect_width - 1)
                {
                    guint8 *pixel = row + x * pixel_stride;
                    pixel[0] = 255;
                    pixel[1] = 0;
                    pixel[2] = 0;
                }
            }
        }
    }

    gst_video_frame_unmap(&frame);
    return TRUE;
}

/* ================================================================
 * VIDEO BUFFER PROBE - CORE OF LESSON 15
 * ================================================================ */

static GstPadProbeReturn video_buffer_probe_cb(
    GstPad *pad,
    GstPadProbeInfo *info,
    gpointer user_data)
{
    AppData *app = user_data;
    GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER(info);
    gboolean inspect_this_buffer = FALSE;

    if (buffer == NULL)
        return GST_PAD_PROBE_OK;

    g_atomic_int_inc(&app->frame_count);

    inspect_this_buffer = g_atomic_int_compare_and_exchange(
        &app->inspect_next_buffer,
        TRUE,
        FALSE);

    if (inspect_this_buffer)
        print_buffer_layout(buffer);

    if (!g_atomic_int_get(&app->effect_enabled))
        return GST_PAD_PROBE_OK;

    draw_red_rectangle(
        pad,
        info,
        buffer,
        inspect_this_buffer);

    return GST_PAD_PROBE_OK;
}

/* ================================================================
 * SMALL EVENT PROBE - KEEP SEGMENT CONTEXT FROM LESSON 14
 * ================================================================ */

static GstPadProbeReturn video_event_probe_cb(
    GstPad *pad,
    GstPadProbeInfo *info,
    gpointer user_data)
{
    (void)pad;
    (void)user_data;

    GstEvent *event = GST_PAD_PROBE_INFO_EVENT(info);

    if (event == NULL)
        return GST_PAD_PROBE_OK;

    switch (GST_EVENT_TYPE(event))
    {
    case GST_EVENT_SEGMENT:
    {
        const GstSegment *segment = NULL;
        gst_event_parse_segment(event, &segment);

        if (segment != NULL && segment->format == GST_FORMAT_TIME)
        {
            g_print("\n[EVENT] SEGMENT\n");
            print_time_field("start", segment->start);
            print_time_field("stop", segment->stop);
            print_time_field("time", segment->time);
            print_time_field("base", segment->base);
        }
        break;
    }

    case GST_EVENT_EOS:
        g_print("\n[EVENT] EOS\n");
        break;

    default:
        break;
    }

    return GST_PAD_PROBE_OK;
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
    else if (g_strcmp0(line, "p") == 0)
    {
        GstState target =
            app->desired_state == GST_STATE_PLAYING
                ? GST_STATE_PAUSED
                : GST_STATE_PLAYING;

        if (!request_state(app, target))
            g_main_loop_quit(app->loop);
    }
    else if (g_strcmp0(line, "e") == 0)
    {
        gint enabled = !g_atomic_int_get(&app->effect_enabled);
        g_atomic_int_set(&app->effect_enabled, enabled);

        g_print("[EFFECT] Red rectangle -> %s\n",
                enabled ? "ON" : "OFF");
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

    g_atomic_int_set(&app.effect_enabled, TRUE);
    g_atomic_int_set(&app.frame_count, 0);
    g_atomic_int_set(&app.inspect_next_buffer, TRUE);

    /* Deterministic mini demo before the real pipeline starts. */
    run_allocator_demo();

    app.loop = g_main_loop_new(NULL, FALSE);
    app.pipeline = gst_pipeline_new("buffer-memory-player");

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
     * LESSON 15 PROBES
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

    /* Only keep downstream events needed to relate buffers to segments. */
    app.event_probe_id = gst_pad_add_probe(
        app.probe_pad,
        GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
        video_event_probe_cb,
        &app,
        NULL);

    if (app.event_probe_id == 0)
    {
        g_printerr("[APP] Cannot install event probe\n");
        ret = -1;
        goto cleanup;
    }

    g_print("[PROBE] pad=%s buffer-id=%lu event-id=%lu\n",
            GST_OBJECT_NAME(app.probe_pad),
            app.buffer_probe_id,
            app.event_probe_id);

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

        if (app.event_probe_id != 0)
            gst_pad_remove_probe(app.probe_pad, app.event_probe_id);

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
