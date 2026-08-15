/*
                           uridecodebin
                                │
                 ┌──────────────┴──────────────┐
                 │                             │
               VIDEO                         AUDIO
                 │                             │
                 ▼                             ▼
         video_input_queue                 audio_queue
                 │                             │
                 ▼                             ▼
                tee                       audioconvert
                 │                             │
          ┌──────┴──────┐                      ▼
          │             │                 audioresample
          ▼             ▼                      │
    display_queue  analysis_queue               ▼
          │             │                 autoaudiosink
          ▼             ▼
   videoconvert    videoconvert
          │             │
          ▼             ▼
 autovideosink       appsink
                          │
                          ▼
                     GstSample
                          │
                          ▼
                    GstVideoFrame

*/
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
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

    GstElement *video_input_queue;
    GstElement *video_tee;

    GstElement *display_queue;
    GstElement *display_convert;
    GstElement *video_sink;

    GstElement *analysis_queue;
    GstElement *analysis_convert;
    GstElement *analysis_sink;

    GstElement *audio_queue;
    GstElement *audio_convert;
    GstElement *audio_resample;
    GstElement *audio_sink;

    GstPad *tee_display_pad;
    GstPad *tee_analysis_pad;

    GMainLoop *loop;

    GstState current_state;
    GstState desired_state;

    gboolean video_linked;
    gboolean audio_linked;

    gint64 duration;

    gint analysis_frame_count;

    guint bus_watch_id;
    guint stdin_watch_id;

} AppData;

/* ================================================================
 * DECLARATIONS
 * ================================================================
 */

static void print_help(void);

static void print_status(AppData *app);

static gboolean request_state(AppData *app, GstState state);

static gboolean link_dynamic_pad(GstPad *new_pad, GstElement *target_element, const gchar *branch_name);

static gboolean request_and_link_tee_pad(GstElement *tee, GstElement *queue, GstPad **out_pad, const gchar *branch_name);

static void pad_added_cb(GstElement *src, GstPad *new_pad, gpointer user_data);

static GstFlowReturn new_sample_cb(GstAppSink *appsink, gpointer user_data);

static gboolean bus_cb(GstBus *bus, GstMessage *msg, gpointer user_data);

static gboolean stdin_cb(gint fd, GIOCondition condition, gpointer user_data);

/* ================================================================
 * HELP
 * ================================================================
 */

static void print_help(void)
{
    g_print("\nCommands:\n"
            "  p    Play / Pause\n"
            "  i    Status\n"
            "  h    Help\n"
            "  q    Quit\n\n");
}

/* ================================================================
 * STATUS
 * ================================================================
 */

static void print_status(AppData *app)
{
    gint64 position = GST_CLOCK_TIME_NONE;
    gint frame_count;

    gst_element_query_position(app->pipeline, GST_FORMAT_TIME, &position);
    if (app->duration == GST_CLOCK_TIME_NONE)
    {
        if (!gst_element_query_duration(app->pipeline, GST_FORMAT_TIME, &app->duration))
        {
            app->duration = GST_CLOCK_TIME_NONE;
        }
    }
    frame_count = g_atomic_int_get(&app->analysis_frame_count);
    g_print("\n========== STATUS ==========\n");
    g_print("Current state  : %s\n", gst_element_state_get_name(app->current_state));
    g_print("Desired state  : %s\n", gst_element_state_get_name(app->desired_state));
    g_print("Video linked   : %s\n", app->video_linked ? "yes" : "no");
    g_print("Audio linked   : %s\n", app->audio_linked ? "yes" : "no");
    g_print("Appsink frames : %d\n", frame_count);
    if (GST_CLOCK_TIME_IS_VALID(position))
    {
        g_print("Position       : %" GST_TIME_FORMAT "\n", GST_TIME_ARGS(position));
    }
    if (GST_CLOCK_TIME_IS_VALID(app->duration))
    {
        g_print("Duration       : %" GST_TIME_FORMAT "\n", GST_TIME_ARGS(app->duration));
    }
    g_print("============================\n\n");
}

/* ================================================================
 * STATE
 * ================================================================
 */

static gboolean request_state(AppData *app, GstState state)
{
    GstStateChangeReturn ret;

    ret = gst_element_set_state(app->pipeline, state);
    if (ret == GST_STATE_CHANGE_FAILURE)
    {
        return FALSE;
    }
    app->desired_state = state;
    return TRUE;
}

/* ================================================================
 * DYNAMIC PAD LINK
 * ================================================================
 */

static gboolean link_dynamic_pad(GstPad *new_pad, GstElement *target_element, const gchar *branch_name)
{
    GstPad *sink_pad = NULL;
    GstPadLinkReturn link_ret;
    gboolean result = FALSE;

    sink_pad = gst_element_get_static_pad(target_element, "sink");
    if (sink_pad == NULL)
    {
        return FALSE;
    }
    if (gst_pad_is_linked(sink_pad))
    {
        goto cleanup;
    }
    link_ret = gst_pad_link(new_pad, sink_pad);
    if (GST_PAD_LINK_FAILED(link_ret))
    {
        g_printerr("[%s] Link failed: %s\n", branch_name, gst_pad_link_get_name(link_ret));
        goto cleanup;
    }
    g_print("[%s] %s -> %s:sink\n", branch_name, GST_OBJECT_NAME(new_pad), GST_OBJECT_NAME(target_element));
    result = TRUE;

cleanup:
    gst_object_unref(sink_pad);
    return result;
}

/* ================================================================
 * TEE REQUEST PAD
 * ================================================================
 */

static gboolean request_and_link_tee_pad(GstElement *tee, GstElement *queue, GstPad **out_pad, const gchar *branch_name)
{
    GstPad *tee_pad = NULL;
    GstPad *queue_sink_pad = NULL;
    GstPadLinkReturn link_ret;

    tee_pad = gst_element_request_pad_simple(tee, "src_%u");
    if (tee_pad == NULL)
    {
        return FALSE;
    }
    queue_sink_pad = gst_element_get_static_pad(queue, "sink");
    if (queue_sink_pad == NULL)
    {
        gst_element_release_request_pad(tee, tee_pad);
        gst_object_unref(tee_pad);
        return FALSE;
    }
    link_ret = gst_pad_link(tee_pad, queue_sink_pad);
    gst_object_unref(queue_sink_pad);
    if (GST_PAD_LINK_FAILED(link_ret))
    {
        g_printerr("[TEE][%s] %s\n", branch_name, gst_pad_link_get_name(link_ret));
        gst_element_release_request_pad(tee, tee_pad);
        gst_object_unref(tee_pad);
        return FALSE;
    }
    g_print("[TEE][%s] requested %s\n", branch_name, GST_OBJECT_NAME(tee_pad));

    *out_pad = tee_pad;

    return TRUE;
}

/* ================================================================
 * URIDECODEBIN ROUTER
 * ================================================================
 */

static void pad_added_cb(GstElement *src, GstPad *new_pad, gpointer user_data)
{
    AppData *app = (AppData *)user_data;
    GstCaps *caps = NULL;
    const GstStructure *structure = NULL;
    const gchar *media_type = NULL;

    g_print("[PAD-ADDED] %s:%s\n", GST_OBJECT_NAME(src), GST_OBJECT_NAME(new_pad));
    caps = gst_pad_get_current_caps(new_pad);
    if (caps == NULL)
    {
        caps = gst_pad_query_caps(new_pad, NULL);
    }
    if (caps == NULL || gst_caps_is_any(caps) || gst_caps_is_empty(caps) || gst_caps_get_size(caps) == 0)
    {
        if (caps != NULL)
        {
            gst_caps_unref(caps);
        }
        return;
    }
    structure = gst_caps_get_structure(caps, 0);
    media_type = gst_structure_get_name(structure);
    if (g_str_has_prefix(media_type, "video/x-raw"))
    {
        if (!app->video_linked && link_dynamic_pad(new_pad, app->video_input_queue, "VIDEO"))
        {
            app->video_linked = TRUE;
        }
    }
    else if (g_str_has_prefix(media_type, "audio/x-raw"))
    {
        if (!app->audio_linked && link_dynamic_pad(new_pad, app->audio_queue, "AUDIO"))
        {
            app->audio_linked = TRUE;
        }
    }
    gst_caps_unref(caps);
}

/* ================================================================
 * APPSINK CALLBACK
 *
 * Lesson 12 core:
 *
new-sample signal
      │
      ▼
pull GstSample
      │
      ├── GstBuffer ───────┐
      │                    │
      └── GstCaps          │
             │             │
             ▼             │
        GstVideoInfo       │
             │             │
             └──────┬──────┘
                    ▼
             GstVideoFrame
                    │
                    ▼
              RGB pixels
                    │
                    ▼
                  unmap
                    │
                    ▼
             unref sample
 * ================================================================
 */

static GstFlowReturn new_sample_cb(GstAppSink *appsink, gpointer user_data)
{
    AppData *app = (AppData *)user_data;
    GstSample *sample = NULL;
    GstBuffer *buffer = NULL;
    GstCaps *caps = NULL;
    GstVideoInfo info;
    GstVideoFrame frame = {0};
    guint8 *plane_data;
    gint width;
    gint height;
    gint row_stride;
    gint pixel_stride;
    gint x;
    gint y;
    guint8 *pixel;
    guint8 r;
    guint8 g;
    guint8 b;
    gint frame_number;
    GstVideoFormat format;

    /*
     * ------------------------------------------------------------
     * 1. PULL SAMPLE
     * ------------------------------------------------------------
     */

    sample = gst_app_sink_pull_sample(appsink);
    if (sample == NULL)
    {
        return gst_app_sink_is_eos(appsink) ? GST_FLOW_EOS : GST_FLOW_ERROR;
    }

    /*
     * ------------------------------------------------------------
     * 2. GET BUFFER + CAPS
     *
     * Both are BORROWED from sample.
     * ------------------------------------------------------------
     */

    buffer = gst_sample_get_buffer(sample);
    caps = gst_sample_get_caps(sample);
    if (buffer == NULL || caps == NULL)
    {
        gst_sample_unref(sample);
        return GST_FLOW_ERROR;
    }

    /*
     * ============================================================
     * 3. CAPS -> GstVideoInfo
     * ============================================================
     */
    /*
    GstCaps

    video/x-raw,
    format=RGB,
    width=854,
    height=480,
    framerate=24/1

            │
            ▼
    gst_video_info_from_caps()
            │
            ▼

    GstVideoInfo
    ├── format
    ├── width
    ├── height
    ├── fps
    ├── size
    ├── number of planes
    ├── plane offsets
    └── plane strides
    */
    gst_video_info_init(&info);
    if (!gst_video_info_from_caps(&info, caps))
    {
        g_printerr("[APPSINK] Cannot parse video caps\n");
        gst_sample_unref(sample);
        return GST_FLOW_ERROR;
    }

    /*
     * ------------------------------------------------------------
     * VideoInfo now describes:
     *
     * format
     * width
     * height
     * planes
     * stride
     * offsets
     * fps
     * ...
     * ------------------------------------------------------------
     */

    width = GST_VIDEO_INFO_WIDTH(&info);
    height = GST_VIDEO_INFO_HEIGHT(&info);
    format = GST_VIDEO_INFO_FORMAT(&info);

    /*
     * We explicitly requested RGB caps.
     *
     * Do not interpret bytes as RGB unless
     * negotiated format is actually RGB.
     */
    if (format != GST_VIDEO_FORMAT_RGB)
    {
        g_printerr("[APPSINK] Unexpected format: %s\n", gst_video_format_to_string(format));
        gst_sample_unref(sample);
        return GST_FLOW_NOT_NEGOTIATED;
    }

    /*
     * ============================================================
     * 4. GstBuffer + GstVideoInfo -> GstVideoFrame
     * ============================================================
     *
     * gst_video_frame_map() handles:
     *
     * - memory mapping
     * - planes
     * - offsets
     * - strides
     * - GstVideoMeta
     */

    if (!gst_video_frame_map(&frame, &info, buffer, GST_MAP_READ))
    {
        g_printerr("[APPSINK] Cannot map video frame\n");
        gst_sample_unref(sample);
        return GST_FLOW_ERROR;
    }

    /*
     * ============================================================
     * 5. FRAME LAYOUT
     * ============================================================
     */

    /*
     * RGB is packed into plane 0.
     */
    plane_data = GST_VIDEO_FRAME_PLANE_DATA(&frame, 0);

    /*
     * Number of bytes from:
     *
     * row y
     *
     * to:
     *
     * row y + 1
     */
    row_stride = GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0);

    /*
     * Number of bytes from:
     *
     * pixel x
     *
     * to:
     *
     * pixel x + 1
     *
     * For RGB this should normally be 3.
     */
    pixel_stride = GST_VIDEO_FRAME_COMP_PSTRIDE(&frame, 0);

    /*
     * ------------------------------------------------------------
     * Pick center pixel.
     * ------------------------------------------------------------
     */

    x = width / 2;
    y = height / 2;

    /*
     * ============================================================
     * 6. LOCATE PIXEL CORRECTLY
     * ============================================================
     *
     * NOT:
     *
     *   (y * width + x) * 3
     *
     * BUT:
     *
     *   y * row_stride
     *       +
     *   x * pixel_stride
     */

    pixel = plane_data + y * row_stride + x * pixel_stride;

    /*
     * Because negotiated format == RGB:
     *
     * byte 0 = R
     * byte 1 = G
     * byte 2 = B
     */

    r = pixel[0];
    g = pixel[1];
    b = pixel[2];

    /*
     * ------------------------------------------------------------
     * Frame counter
     * ------------------------------------------------------------
     */

    g_atomic_int_inc(&app->analysis_frame_count);
    frame_number = g_atomic_int_get(&app->analysis_frame_count);

    /*
     * Print first frame and every 30 frames.
     */
    if (frame_number == 1 || frame_number % 30 == 0)
    {
        g_print("\n[VIDEO FRAME #%d]\n", frame_number);
        g_print("  format       : %s\n", gst_video_format_to_string(format));
        g_print("  resolution   : %dx%d\n", width, height);
        g_print("  planes       : %u\n", GST_VIDEO_FRAME_N_PLANES(&frame));
        g_print("  row stride   : %d bytes\n", row_stride);
        g_print("  pixel stride : %d bytes\n", pixel_stride);
        g_print("  frame size   : %" G_GSIZE_FORMAT " bytes\n", GST_VIDEO_FRAME_SIZE(&frame));
        g_print("  center pixel : (%d, %d)\n", x, y);
        g_print("  RGB          : (%u, %u, %u)\n", r, g, b);
        if (GST_CLOCK_TIME_IS_VALID(GST_BUFFER_PTS(buffer)))
        {
            g_print("  PTS          : %" GST_TIME_FORMAT "\n", GST_TIME_ARGS(GST_BUFFER_PTS(buffer)));
        }
        g_print("\n");
    }

    /*
     * ============================================================
     * 7. UNMAP FRAME
     * ============================================================
     */

    gst_video_frame_unmap(&frame);

    /*
     * ------------------------------------------------------------
     * 8. RELEASE SAMPLE
     *
     * Buffer + caps were borrowed.
     * ------------------------------------------------------------
     */

    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

/* ================================================================
 * BUS
 * ================================================================
 */

static gboolean bus_cb(GstBus *bus, GstMessage *msg, gpointer user_data)
{
    AppData *app = (AppData *)user_data;

    (void)bus;
    switch (GST_MESSAGE_TYPE(msg))
    {
    case GST_MESSAGE_ERROR:
    {
        GError *error = NULL;
        gchar *debug = NULL;

        gst_message_parse_error(msg, &error, &debug);
        g_printerr("[ERROR] %s: %s\n", GST_OBJECT_NAME(GST_MESSAGE_SRC(msg)), error ? error->message : "unknown");
        g_printerr("[DEBUG] %s\n", debug ? debug : "none");
        g_clear_error(&error);
        g_free(debug);
        g_main_loop_quit(app->loop);
        break;
    }
    case GST_MESSAGE_EOS:
    {
        g_print("[APP] EOS\n");
        g_main_loop_quit(app->loop);
        break;
    }
    case GST_MESSAGE_DURATION_CHANGED:
    {
        app->duration = GST_CLOCK_TIME_NONE;
        break;
    }
    case GST_MESSAGE_STATE_CHANGED:
    {
        if (GST_MESSAGE_SRC(msg) == GST_OBJECT(app->pipeline))
        {
            GstState old_state;
            GstState new_state;
            GstState pending;

            gst_message_parse_state_changed(msg, &old_state, &new_state, &pending);
            app->current_state = new_state;
            g_print("[STATE] %s -> %s\n", gst_element_state_get_name(old_state), gst_element_state_get_name(new_state));
        }
        break;
    }
    default:
        break;
    }

    return G_SOURCE_CONTINUE;
}

/* ================================================================
 * STDIN
 * ================================================================
 */

static gboolean stdin_cb(gint fd, GIOCondition condition, gpointer user_data)
{
    AppData *app = (AppData *)user_data;
    char line[128];

    (void)fd;
    if (condition & (G_IO_HUP | G_IO_ERR | G_IO_NVAL))
    {
        g_main_loop_quit(app->loop);
        return G_SOURCE_CONTINUE;
    }
    if (!(condition & G_IO_IN))
    {
        return G_SOURCE_CONTINUE;
    }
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
        GstState target;

        target = app->desired_state == GST_STATE_PLAYING ? GST_STATE_PAUSED : GST_STATE_PLAYING;
        if (!request_state(app, target))
        {
            g_main_loop_quit(app->loop);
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

    return G_SOURCE_CONTINUE;
}

/* ================================================================
 * MAIN
 * ================================================================
 */

int main(int argc, char *argv[])
{
    AppData app = {0};
    GstBus *bus = NULL;
    GstCaps *appsink_caps = NULL;
    GstStateChangeReturn state_ret;
    const gchar *uri;
    int ret = 0;

    gst_init(&argc, &argv);
    uri = argc >= 2 ? argv[1] : DEFAULT_VIDEO_URI;
    app.current_state = GST_STATE_NULL;
    app.desired_state = GST_STATE_PLAYING;
    app.duration = GST_CLOCK_TIME_NONE;
    app.loop = g_main_loop_new(NULL, FALSE);
    app.pipeline = gst_pipeline_new("video-frame-player");
    app.source = gst_element_factory_make("uridecodebin", "source");
    app.video_input_queue = gst_element_factory_make("queue", "video-input-queue");
    app.video_tee = gst_element_factory_make("tee", "video-tee");

    /*
     * DISPLAY
     */

    app.display_queue = gst_element_factory_make("queue", "display-queue");
    app.display_convert = gst_element_factory_make("videoconvert", "display-convert");
    app.video_sink = gst_element_factory_make("autovideosink", "video-sink");

    /*
     * ANALYSIS
     */

    app.analysis_queue = gst_element_factory_make("queue", "analysis-queue");
    app.analysis_convert = gst_element_factory_make("videoconvert", "analysis-convert");
    app.analysis_sink = gst_element_factory_make("appsink", "analysis-appsink");

    /*
     * AUDIO
     */

    app.audio_queue = gst_element_factory_make("queue", "audio-queue");
    app.audio_convert = gst_element_factory_make("audioconvert", "audio-convert");
    app.audio_resample = gst_element_factory_make("audioresample", "audio-resample");
    app.audio_sink = gst_element_factory_make("autoaudiosink", "audio-sink");
    if (app.loop == NULL || app.pipeline == NULL || app.source == NULL || app.video_input_queue == NULL ||
        app.video_tee == NULL || app.display_queue == NULL || app.display_convert == NULL || app.video_sink == NULL ||
        app.analysis_queue == NULL || app.analysis_convert == NULL || app.analysis_sink == NULL || app.audio_queue == NULL ||
        app.audio_convert == NULL || app.audio_resample == NULL || app.audio_sink == NULL)
    {
        g_printerr("[APP] Cannot create pipeline elements\n");
        ret = -1;
        goto cleanup;
    }

    /*
     * URI
     */

    g_object_set(app.source, "uri", uri, NULL);

    /*
     * APPSINK:
     *
     * Force RGB output.
     */

    appsink_caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "RGB", NULL);
    gst_app_sink_set_caps(GST_APP_SINK(app.analysis_sink), appsink_caps);
    gst_caps_unref(appsink_caps);
    appsink_caps = NULL;
    gst_app_sink_set_emit_signals(GST_APP_SINK(app.analysis_sink), TRUE);
    g_object_set(app.analysis_sink, "max-buffers", 2u, "sync", FALSE, NULL);
    g_signal_connect(app.analysis_sink, "new-sample", G_CALLBACK(new_sample_cb), &app);

    /*
     * ADD
     */

    gst_bin_add_many(GST_BIN(app.pipeline),
                     app.source,
                     app.video_input_queue,
                     app.video_tee,
                     app.display_queue,
                     app.display_convert,
                     app.video_sink,
                     app.analysis_queue,
                     app.analysis_convert,
                     app.analysis_sink,
                     app.audio_queue,
                     app.audio_convert,
                     app.audio_resample,
                     app.audio_sink,
                     NULL);

    /*
     * STATIC LINKS
     */

    if (!gst_element_link(app.video_input_queue, app.video_tee))
    {
        ret = -1;
        goto cleanup;
    }
    if (!gst_element_link_many(app.display_queue, app.display_convert, app.video_sink, NULL))
    {
        ret = -1;
        goto cleanup;
    }
    if (!gst_element_link_many(app.analysis_queue, app.analysis_convert, app.analysis_sink, NULL))
    {
        ret = -1;
        goto cleanup;
    }
    if (!gst_element_link_many(app.audio_queue, app.audio_convert, app.audio_resample, app.audio_sink, NULL))
    {
        ret = -1;
        goto cleanup;
    }

    /*
     * REQUEST TEE PADS
     */

    if (!request_and_link_tee_pad(app.video_tee, app.display_queue, &app.tee_display_pad, "DISPLAY"))
    {
        ret = -1;
        goto cleanup;
    }
    if (!request_and_link_tee_pad(app.video_tee, app.analysis_queue, &app.tee_analysis_pad, "ANALYSIS"))
    {
        ret = -1;
        goto cleanup;
    }

    /*
     * DYNAMIC PADS
     */

    g_signal_connect(app.source, "pad-added", G_CALLBACK(pad_added_cb), &app);

    /*
     * BUS
     */

    bus = gst_element_get_bus(app.pipeline);
    app.bus_watch_id = gst_bus_add_watch(bus, bus_cb, &app);
    gst_object_unref(bus);
    bus = NULL;

    /*
     * STDIN
     */

    app.stdin_watch_id = g_unix_fd_add(STDIN_FILENO, G_IO_IN | G_IO_HUP | G_IO_ERR | G_IO_NVAL, stdin_cb, &app);

    /*
     * PLAY
     */

    state_ret = gst_element_set_state(app.pipeline, GST_STATE_PLAYING);
    if (state_ret == GST_STATE_CHANGE_FAILURE)
    {
        ret = -1;
        goto cleanup;
    }
    g_print("[APP] URI: %s\n", uri);
    print_help();
    g_main_loop_run(app.loop);

cleanup:
    if (app.stdin_watch_id != 0)
    {
        g_source_remove(app.stdin_watch_id);
    }
    if (app.bus_watch_id != 0)
    {
        g_source_remove(app.bus_watch_id);
    }
    if (app.pipeline != NULL)
    {
        gst_element_set_state(app.pipeline, GST_STATE_NULL);
    }

    /*
     * RELEASE TEE REQUEST PADS
     */

    if (app.video_tee != NULL && app.tee_display_pad != NULL)
    {
        gst_element_release_request_pad(app.video_tee, app.tee_display_pad);
        gst_object_unref(app.tee_display_pad);
        app.tee_display_pad = NULL;
    }
    if (app.video_tee != NULL && app.tee_analysis_pad != NULL)
    {
        gst_element_release_request_pad(app.video_tee, app.tee_analysis_pad);
        gst_object_unref(app.tee_analysis_pad);
        app.tee_analysis_pad = NULL;
    }
    if (app.pipeline != NULL)
    {
        gst_object_unref(app.pipeline);
    }
    if (app.loop != NULL)
    {
        g_main_loop_unref(app.loop);
    }

    return ret;
}
