/*
 * Lesson 14 - GstEvent + GstSegment + Event Pad Probe
 *
 * Build-up from Lesson 13:
 *   - Keep the manual audio/video pipeline.
 *   - Keep the RGB buffer probe and pixel modification.
 *   - Add an EVENT probe on the same video pad.
 *   - Inspect STREAM_START, CAPS, SEGMENT, EOS, FLUSH and SEEK events.
 *   - Re-introduce seek so we can observe the control flow caused by a seek.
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
 *          +--------+---------+
 *          |                  |
 *   [BUFFER PROBE]      [EVENT PROBE]
 *          |              buffer flow + control flow
 *          +--------+---------+
 *                   |
 *             autovideosink
 *
 * Event mental model on capsfilter:src:
 *
 *   downstream --> STREAM_START / CAPS / SEGMENT / buffers / EOS
 *   upstream   <-- SEEK
 *   flush           FLUSH_START / FLUSH_STOP (explicit probe flag required)
 */

#include <gst/gst.h>
#include <gst/video/video.h>

#include <glib.h>
#include <glib-object.h>
#include <glib-unix.h>

#include <stdio.h>
#include <unistd.h>

#define DEFAULT_VIDEO_URI \
    "https://gstreamer.freedesktop.org/data/media/sintel_trailer-480p.webm"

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
    gint log_next_buffer;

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
static void print_segment(const GstSegment *segment);
static void print_buffer_timestamps(const GstBuffer *buffer);
static const gchar *event_direction(GstPadProbeInfo *info);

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

    g_print(
        "Current state : %s\n",
        gst_element_state_get_name(app->current_state));

    g_print(
        "Desired state : %s\n",
        gst_element_state_get_name(app->desired_state));

    g_print("Video linked  : %s\n", app->video_linked ? "yes" : "no");
    g_print("Audio linked  : %s\n", app->audio_linked ? "yes" : "no");

    g_print(
        "Effect        : %s\n",
        effect_enabled ? "RED RECTANGLE" : "OFF");

    g_print("Probe frames  : %d\n", frame_count);

    if (have_position && position >= 0)
    {
        g_print(
            "Position      : %" GST_TIME_FORMAT "\n",
            GST_TIME_ARGS((GstClockTime)position));
    }
    else
    {
        g_print("Position      : unavailable\n");
    }

    if (have_duration && duration >= 0)
    {
        g_print(
            "Duration      : %" GST_TIME_FORMAT "\n",
            GST_TIME_ARGS((GstClockTime)duration));
    }
    else
    {
        g_print("Duration      : unavailable\n");
    }

    if (app->probe_pad != NULL)
        g_print("Probe pad     : %s\n", GST_OBJECT_NAME(app->probe_pad));

    g_print("Buffer probe  : %lu\n", app->buffer_probe_id);
    g_print("Event probe   : %lu\n", app->event_probe_id);
    g_print("============================\n\n");
}

/* ================================================================
 * STATE / SEEK
 * ================================================================ */

static gboolean request_state(AppData *app, GstState state)
{
    GstStateChangeReturn ret = gst_element_set_state(app->pipeline, state);

    if (ret == GST_STATE_CHANGE_FAILURE)
    {
        g_printerr(
            "[APP] Failed to request state %s\n",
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

    /*
     * Ask the buffer probe to print the next buffer it sees.
     * With a FLUSH seek this is useful for comparing the new SEGMENT
     * with the first buffer timestamp after the seek.
     */
    g_atomic_int_set(&app->log_next_buffer, TRUE);

    gboolean ok = gst_element_seek_simple(
        app->pipeline,
        GST_FORMAT_TIME,
        GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT,
        target);

    if (!ok)
    {
        g_atomic_int_set(&app->log_next_buffer, FALSE);
        g_printerr("[SEEK] Failed to seek to %.3f sec\n", seconds);
        return FALSE;
    }

    g_print("\n[SEEK] Requested %.3f sec\n", seconds);
    return TRUE;
}

/* ================================================================
 * LINK URIDECODEBIN DYNAMIC PAD
 * ================================================================ */

static gboolean link_dynamic_pad(
    GstPad *new_pad,
    GstElement *target,
    const gchar *branch)
{
    GstPad *sink_pad = gst_element_get_static_pad(target, "sink");

    if (sink_pad == NULL)
    {
        g_printerr("[%s] Cannot get %s:sink\n", branch, GST_OBJECT_NAME(target));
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
        g_printerr(
            "[%s] Link failed: %s\n",
            branch,
            gst_pad_link_get_name(link_ret));
        return FALSE;
    }

    g_print(
        "[%s] LINK: %s -> %s:sink\n",
        branch,
        GST_OBJECT_NAME(new_pad),
        GST_OBJECT_NAME(target));

    return TRUE;
}

/* ================================================================
 * URIDECODEBIN PAD ROUTER
 * ================================================================ */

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

    g_print(
        "[PAD-ADDED] %s:%s  type=%s\n",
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
 * LESSON 14 HELPERS
 * ================================================================ */

static const gchar *event_direction(GstPadProbeInfo *info)
{
    GstPadProbeType type = GST_PAD_PROBE_INFO_TYPE(info);

    if (type & GST_PAD_PROBE_TYPE_EVENT_UPSTREAM)
        return "UPSTREAM";

    if (type & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM)
        return "DOWNSTREAM";

    if (type & GST_PAD_PROBE_TYPE_EVENT_FLUSH)
        return "FLUSH";

    return "EVENT";
}

static void print_time_field(const gchar *name, guint64 value)
{
    if (value == GST_CLOCK_TIME_NONE)
    {
        g_print("    %-12s : NONE\n", name);
        return;
    }

    g_print(
        "    %-12s : %" GST_TIME_FORMAT "\n",
        name,
        GST_TIME_ARGS((GstClockTime)value));
}

static void print_segment(const GstSegment *segment)
{
    if (segment == NULL)
        return;

    g_print("    format       : %s\n", gst_format_get_name(segment->format));
    g_print("    rate         : %.3f\n", segment->rate);
    g_print("    applied_rate : %.3f\n", segment->applied_rate);

    if (segment->format == GST_FORMAT_TIME)
    {
        print_time_field("start", segment->start);
        print_time_field("stop", segment->stop);
        print_time_field("time", segment->time);
        print_time_field("base", segment->base);
        print_time_field("position", segment->position);
    }
    else
    {
        g_print("    start        : %" G_GUINT64_FORMAT "\n", segment->start);
        g_print("    stop         : %" G_GUINT64_FORMAT "\n", segment->stop);
        g_print("    time         : %" G_GUINT64_FORMAT "\n", segment->time);
        g_print("    base         : %" G_GUINT64_FORMAT "\n", segment->base);
        g_print("    position     : %" G_GUINT64_FORMAT "\n", segment->position);
    }
}

static void print_buffer_timestamps(const GstBuffer *buffer)
{
    GstClockTime pts = GST_BUFFER_PTS(buffer);
    GstClockTime dts = GST_BUFFER_DTS(buffer);
    GstClockTime duration = GST_BUFFER_DURATION(buffer);

    g_print("[BUFFER] first observed buffer after start/seek\n");
    print_time_field("PTS", pts);
    print_time_field("DTS", dts);
    print_time_field("duration", duration);
}

/* ================================================================
 * VIDEO BUFFER PROBE - inherited from Lesson 13
 * ================================================================ */

static GstPadProbeReturn video_buffer_probe_cb(
    GstPad *pad,
    GstPadProbeInfo *info,
    gpointer user_data)
{
    AppData *app = user_data;
    GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER(info);

    if (buffer == NULL)
        return GST_PAD_PROBE_OK;

    g_atomic_int_inc(&app->frame_count);

    /* Print only the first interesting buffer, not every video frame. */
    if (g_atomic_int_compare_and_exchange(
            &app->log_next_buffer,
            TRUE,
            FALSE))
    {
        print_buffer_timestamps(buffer);
    }

    if (!g_atomic_int_get(&app->effect_enabled))
        return GST_PAD_PROBE_OK;

    GstCaps *caps = gst_pad_get_current_caps(pad);

    if (caps == NULL)
        return GST_PAD_PROBE_OK;

    GstVideoInfo video_info;
    gst_video_info_init(&video_info);

    if (!gst_video_info_from_caps(&video_info, caps))
    {
        gst_caps_unref(caps);
        return GST_PAD_PROBE_OK;
    }

    gst_caps_unref(caps);

    if (GST_VIDEO_INFO_FORMAT(&video_info) != GST_VIDEO_FORMAT_RGB)
        return GST_PAD_PROBE_OK;

    buffer = gst_buffer_make_writable(buffer);

    if (buffer == NULL)
    {
        g_printerr("[BUFFER PROBE] Cannot make buffer writable\n");
        return GST_PAD_PROBE_OK;
    }

    /* make_writable() may return another GstBuffer. */
    GST_PAD_PROBE_INFO_DATA(info) = buffer;

    GstVideoFrame frame = {0};

    if (!gst_video_frame_map(
            &frame,
            &video_info,
            buffer,
            GST_MAP_READWRITE))
    {
        g_printerr("[BUFFER PROBE] Cannot map GstVideoFrame\n");
        return GST_PAD_PROBE_OK;
    }

    gint width = GST_VIDEO_FRAME_WIDTH(&frame);
    gint height = GST_VIDEO_FRAME_HEIGHT(&frame);

    guint8 *data = GST_VIDEO_FRAME_PLANE_DATA(&frame, 0);
    gint row_stride = GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0);
    gint pixel_stride = GST_VIDEO_FRAME_COMP_PSTRIDE(&frame, 0);

    if (pixel_stride < 3)
    {
        gst_video_frame_unmap(&frame);
        return GST_PAD_PROBE_OK;
    }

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

                /* RGB: red rectangle */
                pixel[0] = 255;
                pixel[1] = 0;
                pixel[2] = 0;
            }
        }
    }

    gst_video_frame_unmap(&frame);
    return GST_PAD_PROBE_OK;
}

/* ================================================================
 * VIDEO EVENT PROBE - NEW IN LESSON 14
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

    const gchar *direction = event_direction(info);

    switch (GST_EVENT_TYPE(event))
    {
    case GST_EVENT_STREAM_START:
    {
        const gchar *stream_id = NULL;
        gst_event_parse_stream_start(event, &stream_id);

        g_print(
            "\n[EVENT][%s] STREAM_START\n"
            "    stream-id    : %s\n",
            direction,
            stream_id ? stream_id : "unknown");
        break;
    }

    case GST_EVENT_CAPS:
    {
        GstCaps *caps = NULL;
        gst_event_parse_caps(event, &caps);

        gchar *caps_text = caps ? gst_caps_to_string(caps) : NULL;

        g_print(
            "\n[EVENT][%s] CAPS\n"
            "    %s\n",
            direction,
            caps_text ? caps_text : "unknown");

        g_free(caps_text);
        break;
    }

    case GST_EVENT_SEGMENT:
    {
        const GstSegment *segment = NULL;
        gst_event_parse_segment(event, &segment);

        g_print("\n[EVENT][%s] SEGMENT\n", direction);
        print_segment(segment);
        break;
    }

    case GST_EVENT_SEEK:
    {
        gdouble rate = 0.0;
        GstFormat format = GST_FORMAT_UNDEFINED;
        GstSeekFlags flags = GST_SEEK_FLAG_NONE;
        GstSeekType start_type = GST_SEEK_TYPE_NONE;
        GstSeekType stop_type = GST_SEEK_TYPE_NONE;
        gint64 start = 0;
        gint64 stop = 0;

        gst_event_parse_seek(
            event,
            &rate,
            &format,
            &flags,
            &start_type,
            &start,
            &stop_type,
            &stop);

        g_print(
            "\n[EVENT][%s] SEEK\n"
            "    rate         : %.3f\n"
            "    format       : %s\n"
            "    flags        : 0x%x\n"
            "    start-type   : %d\n"
            "    stop-type    : %d\n",
            direction,
            rate,
            gst_format_get_name(format),
            (guint)flags,
            start_type,
            stop_type);

        if (format == GST_FORMAT_TIME && start >= 0)
        {
            g_print(
                "    start        : %" GST_TIME_FORMAT "\n",
                GST_TIME_ARGS((GstClockTime)start));
        }
        else
        {
            g_print("    start        : %" G_GINT64_FORMAT "\n", start);
        }

        if (stop_type != GST_SEEK_TYPE_NONE)
        {
            if (format == GST_FORMAT_TIME && stop >= 0)
            {
                g_print(
                    "    stop         : %" GST_TIME_FORMAT "\n",
                    GST_TIME_ARGS((GstClockTime)stop));
            }
            else
            {
                g_print("    stop         : %" G_GINT64_FORMAT "\n", stop);
            }
        }

        break;
    }

    case GST_EVENT_FLUSH_START:
        g_print("\n[EVENT][%s] FLUSH_START\n", direction);
        break;

    case GST_EVENT_FLUSH_STOP:
        g_print("\n[EVENT][%s] FLUSH_STOP\n", direction);
        break;

    case GST_EVENT_EOS:
        g_print("\n[EVENT][%s] EOS\n", direction);
        break;

    default:
        /* Keep the lesson readable: ignore other event types. */
        break;
    }

    /* Observe only. Do not consume or modify the event. */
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

        g_printerr(
            "\n[ERROR] %s: %s\n",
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

        g_printerr(
            "\n[WARNING] %s: %s\n",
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

        g_print(
            "[STATE] %s -> %s\n",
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
        gint enabled = g_atomic_int_get(&app->effect_enabled);
        enabled = !enabled;
        g_atomic_int_set(&app->effect_enabled, enabled);

        g_print(
            "[EFFECT] Red rectangle -> %s\n",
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
    g_atomic_int_set(&app.log_next_buffer, TRUE);

    /* ------------------------------------------------------------
     * MAIN LOOP + PIPELINE
     * ------------------------------------------------------------ */

    app.loop = g_main_loop_new(NULL, FALSE);
    app.pipeline = gst_pipeline_new("event-segment-player");

    if (app.loop == NULL || app.pipeline == NULL)
    {
        g_printerr("[APP] Cannot create application objects\n");
        ret = -1;
        goto cleanup;
    }

    /* ------------------------------------------------------------
     * CREATE + ADD ELEMENTS
     * ------------------------------------------------------------ */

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

    /* ------------------------------------------------------------
     * SOURCE + RGB CAPS
     * ------------------------------------------------------------ */

    g_object_set(app.source, "uri", uri, NULL);

    rgb_caps = gst_caps_new_simple(
        "video/x-raw",
        "format", G_TYPE_STRING, "RGB",
        NULL);

    g_object_set(app.video_filter, "caps", rgb_caps, NULL);
    gst_caps_unref(rgb_caps);
    rgb_caps = NULL;

    /* ------------------------------------------------------------
     * STATIC BRANCHES
     * ------------------------------------------------------------ */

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

    /* ------------------------------------------------------------
     * DYNAMIC SOURCE ROUTING
     * ------------------------------------------------------------ */

    g_signal_connect(
        app.source,
        "pad-added",
        G_CALLBACK(pad_added_cb),
        &app);

    /* ============================================================
     * LESSON 14: TWO PROBES ON THE SAME PAD
     * ============================================================ */

    app.probe_pad = gst_element_get_static_pad(app.video_filter, "src");

    if (app.probe_pad == NULL)
    {
        g_printerr("[APP] Cannot get video-filter:src\n");
        ret = -1;
        goto cleanup;
    }

    /* Lesson 13 data-plane probe: GstBuffer. */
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

    /*
     * Lesson 14 control-plane probe: GstEvent.
     *
     * EVENT_BOTH       -> observe upstream and downstream events.
     * EVENT_FLUSH      -> required explicitly for FLUSH_START/STOP.
     */
    app.event_probe_id = gst_pad_add_probe(
        app.probe_pad,
        GST_PAD_PROBE_TYPE_EVENT_BOTH |
            GST_PAD_PROBE_TYPE_EVENT_FLUSH,
        video_event_probe_cb,
        &app,
        NULL);

    if (app.event_probe_id == 0)
    {
        g_printerr("[APP] Cannot install event probe\n");
        ret = -1;
        goto cleanup;
    }

    g_print(
        "[PROBE] pad=%s buffer-id=%lu event-id=%lu\n",
        GST_OBJECT_NAME(app.probe_pad),
        app.buffer_probe_id,
        app.event_probe_id);

    /* ------------------------------------------------------------
     * BUS
     * ------------------------------------------------------------ */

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

    /* ------------------------------------------------------------
     * STDIN
     * ------------------------------------------------------------ */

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

    /* ------------------------------------------------------------
     * PLAY
     * ------------------------------------------------------------ */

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
        app.buffer_probe_id = 0;
        app.event_probe_id = 0;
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
