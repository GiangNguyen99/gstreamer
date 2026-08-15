/*
    Media flow:
                             uridecodebin
                                  │
                 ┌────────────────┴────────────────┐
                 │                                 │
               VIDEO                              AUDIO
                 │                                 │
                 ▼                                 ▼
              queue                              queue
                 │                                 │
                 ▼                                 ▼
                tee                           audioconvert
                 │                                 │
          ┌──────┴──────┐                          ▼
          │             │                    audioresample
          ▼             ▼                          │
        queue          queue                       ▼
          │             │                    autoaudiosink
          ▼             ▼
    videoconvert   videoconvert
          │             │
          ▼             ▼
   autovideosink      appsink
                        │
                        ▼
                   APPLICATION
************************************************************************
    Control/event flow:
                             GstPipeline
                             │
                             ▼
                           GstBus
                             │
                             ▼
                          bus_cb()
                             │
              ┌──────────────┼───────────────┐
              ▼              ▼               ▼
            ERROR           EOS        STATE_CHANGED
              │              │               │
              ▼              ▼               ▼
         quit loop       quit loop     update state


STDIN
  │
  ▼
stdin_cb()
  │
  ├── p ──► PLAYING ↔ PAUSED
  ├── i ──► print_status()
  ├── h ──► print_help()
  └── q ──► g_main_loop_quit()
*/

#include <gst/gst.h>
#include <gst/app/gstappsink.h>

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

    /*
     * VIDEO INPUT
     *
     * uridecodebin
     *      |
     *      v
     * video_input_queue
     *      |
     *      v
     * tee
     */

    GstElement *video_input_queue;
    GstElement *video_tee;

    /*
     * DISPLAY BRANCH
     */

    GstElement *display_queue;
    GstElement *display_convert;
    GstElement *video_sink;

    /*
     * APPSINK / ANALYSIS BRANCH
     *
     * tee
     *  |
     *  v
     * analysis_queue
     *  |
     *  v
     * analysis_convert
     *  |
     *  v
     * appsink
     */

    GstElement *analysis_queue;
    GstElement *analysis_convert;
    GstElement *analysis_sink;

    /*
     * AUDIO BRANCH
     */

    GstElement *audio_queue;
    GstElement *audio_convert;
    GstElement *audio_resample;
    GstElement *audio_sink;

    /*
     * TEE REQUEST PADS
     */

    GstPad *tee_display_pad;
    GstPad *tee_analysis_pad;

    GMainLoop *loop;

    GstState current_state;
    GstState desired_state;

    gboolean video_linked;
    gboolean audio_linked;

    gint64 duration;

    /*
     * Modified by appsink streaming thread.
     *
     * Use GLib atomic operation when reading/writing.
     */
    gint analysis_frame_count;

    guint bus_watch_id;
    guint stdin_watch_id;

} AppData;

/*
 * ================================================================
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

/*
 * ================================================================
 * HELP
 * ================================================================
 */

static void print_help(void)
{
    g_print("\nCommands:\n"
            "  p    Play / Pause\n"
            "  i    Player status\n"
            "  h    Help\n"
            "  q    Quit\n\n");
}

/*
 * ================================================================
 * STATUS
 * ================================================================
 */

static void print_status(AppData *app)
{
    gint64 position = GST_CLOCK_TIME_NONE;

    gboolean have_position;

    gint frame_count;

    have_position = gst_element_query_position(app->pipeline, GST_FORMAT_TIME, &position);

    if (app->duration == GST_CLOCK_TIME_NONE)
    {
        if (!gst_element_query_duration(app->pipeline, GST_FORMAT_TIME, &app->duration))
        {
            app->duration = GST_CLOCK_TIME_NONE;
        }
    }

    frame_count = g_atomic_int_get(&app->analysis_frame_count);

    g_print("\n========== STATUS ==========\n");

    g_print("Current state   : %s\n", gst_element_state_get_name(app->current_state));

    g_print("Desired state   : %s\n", gst_element_state_get_name(app->desired_state));

    g_print("Video linked    : %s\n", app->video_linked ? "yes" : "no");

    g_print("Audio linked    : %s\n", app->audio_linked ? "yes" : "no");

    g_print("Appsink frames  : %d\n", frame_count);

    if (have_position)
    {
        g_print("Position        : %" GST_TIME_FORMAT "\n", GST_TIME_ARGS(position));
    }

    if (app->duration != GST_CLOCK_TIME_NONE)
    {
        g_print("Duration        : %" GST_TIME_FORMAT "\n", GST_TIME_ARGS(app->duration));
    }

    g_print("============================\n\n");
}

/*
 * ================================================================
 * STATE
 * ================================================================
 */

static gboolean request_state(AppData *app, GstState state)
{
    GstStateChangeReturn ret;

    ret = gst_element_set_state(app->pipeline, state);

    if (ret == GST_STATE_CHANGE_FAILURE)
    {
        g_printerr("[APP] Cannot set state %s\n", gst_element_state_get_name(state));

        return FALSE;
    }

    app->desired_state = state;

    return TRUE;
}

/*
 * ================================================================
 * LINK DYNAMIC PAD
 *
 * uridecodebin:new_pad
 *       |
 *       v
 * queue:sink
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
        g_printerr("[%s] Cannot get sink pad\n", branch_name);

        return FALSE;
    }

    if (gst_pad_is_linked(sink_pad))
    {
        g_print("[%s] Already linked\n", branch_name);

        goto cleanup;
    }

    link_ret = gst_pad_link(new_pad, sink_pad);

    if (GST_PAD_LINK_FAILED(link_ret))
    {
        g_printerr("[%s] Pad link failed: %s\n", branch_name, gst_pad_link_get_name(link_ret));

        goto cleanup;
    }

    g_print("[%s] Dynamic LINK: %s -> %s:sink\n", branch_name, GST_OBJECT_NAME(new_pad), GST_OBJECT_NAME(target_element));

    result = TRUE;

cleanup:

    gst_object_unref(sink_pad);

    return result;
}

/*
 * ================================================================
 * REQUEST TEE PAD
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
        g_printerr("[TEE][%s] Cannot request pad\n", branch_name);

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
        g_printerr("[TEE][%s] Link failed: %s\n", branch_name, gst_pad_link_get_name(link_ret));

        gst_element_release_request_pad(tee, tee_pad);

        gst_object_unref(tee_pad);

        return FALSE;
    }

    g_print("[TEE][%s] %s linked\n", branch_name, GST_OBJECT_NAME(tee_pad));

    *out_pad = tee_pad;

    return TRUE;
}

/*
 * ================================================================
 * URIDECODEBIN PAD ROUTER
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

    if (caps == NULL)
    {
        return;
    }

    if (gst_caps_is_any(caps) || gst_caps_is_empty(caps) || gst_caps_get_size(caps) == 0)
    {
        goto cleanup;
    }

    structure = gst_caps_get_structure(caps, 0);

    if (structure == NULL)
    {
        goto cleanup;
    }

    media_type = gst_structure_get_name(structure);

    /*
     * VIDEO
     */

    if (g_str_has_prefix(media_type, "video/x-raw"))
    {
        g_print("[ROUTER] VIDEO\n");

        if (!app->video_linked)
        {
            if (link_dynamic_pad(new_pad, app->video_input_queue, "VIDEO"))
            {
                app->video_linked = TRUE;
            }
        }

        goto cleanup;
    }

    /*
     * AUDIO
     */

    if (g_str_has_prefix(media_type, "audio/x-raw"))
    {
        g_print("[ROUTER] AUDIO\n");

        if (!app->audio_linked)
        {
            if (link_dynamic_pad(new_pad, app->audio_queue, "AUDIO"))
            {
                app->audio_linked = TRUE;
            }
        }

        goto cleanup;
    }

    g_print("[ROUTER] Ignore: %s\n", media_type);

cleanup:

    gst_caps_unref(caps);
}

/*
 * ================================================================
 * APPSINK NEW SAMPLE
 *
 * IMPORTANT:
 *
 * This callback runs from a STREAMING THREAD.
 *
 * Keep it short.
 * ================================================================
 */

static GstFlowReturn new_sample_cb(GstAppSink *appsink, gpointer user_data)
{
    AppData *app = (AppData *)user_data;

    GstSample *sample = NULL;

    GstBuffer *buffer = NULL;

    GstCaps *caps = NULL;

    GstMapInfo map = GST_MAP_INFO_INIT;

    GstClockTime pts;
    GstClockTime dts;
    GstClockTime duration;

    gint frame_number;

    /*
     * ------------------------------------------------------------
     * 1. PULL SAMPLE
     *
     * new-sample tells us one is available.
     * ------------------------------------------------------------
     */

    /*
    GstSample là một object kiểu "container" giúp gom những thông tin liên quan đến một sample.

    sample
    │
    ▼
    +---------------------+
    |      GstSample      |
    |---------------------|
    | GstBuffer           |
    | GstCaps             |
    | segment info        |
    | metadata            |
    +---------------------+

    */
    sample = gst_app_sink_pull_sample(appsink);

    if (sample == NULL)
    {
        if (gst_app_sink_is_eos(appsink))
        {
            return GST_FLOW_EOS;
        }

        return GST_FLOW_ERROR;
    }

    /*
     * ------------------------------------------------------------
     * 2. SAMPLE -> BUFFER
     *
     * Borrowed pointer.
     *
     * DO NOT gst_buffer_unref(buffer).
     * ------------------------------------------------------------
     */

    buffer = gst_sample_get_buffer(sample);

    if (buffer == NULL)
    {
        gst_sample_unref(sample);

        return GST_FLOW_ERROR;
    }

    /*
     * ------------------------------------------------------------
     * 3. SAMPLE -> CAPS
     *
     * Also borrowed.
     *
     * DO NOT gst_caps_unref(caps).
     * ------------------------------------------------------------
     */

    caps = gst_sample_get_caps(sample);

    /*
     * ------------------------------------------------------------
     * 4. FRAME COUNTER
     * ------------------------------------------------------------
     */

    g_atomic_int_inc(&app->analysis_frame_count);

    frame_number = g_atomic_int_get(&app->analysis_frame_count);

    /*
     * Print caps once.
     */
    if (frame_number == 1 && caps != NULL)
    {
        gchar *caps_text;

        caps_text = gst_caps_to_string(caps);

        g_print("\n[APPSINK] First sample caps:\n"
                "          %s\n\n",
                caps_text);

        g_free(caps_text);
    }

    /*
     * ------------------------------------------------------------
     * 5. BUFFER TIMESTAMPS
     * ------------------------------------------------------------
     */

    /*
    PTS = Presentation Timestamp (nanosecond) — thời điểm mà nội dung trong buffer nên được trình bày/render cho người dùng.

    Ví dụ video 30 FPS:

    frame 0    PTS = 0 ms
    frame 1    PTS = 33.33 ms
    frame 2    PTS = 66.67 ms
    frame 3    PTS = 100 ms

    */
    pts = GST_BUFFER_PTS(buffer);

    /*
    DTS = Decoding Timestamp — thời điểm buffer cần được decode/process.

    Có thể hiểu:
    DTS → khi nào decode
    PTS → khi nào display
    */
    dts = GST_BUFFER_DTS(buffer);

    // Tại sao cần hai timestamp? Với một số codec như H.264/H.265, thứ tự decode và thứ tự display có thể khác nhau do B-frame.

    /*
    Nó trả về thời lượng mà buffer này đại diện, cũng tính bằng nanosecond.

    Ví dụ video: 30 FPS thì mỗi frame xấp xỉ:
    1 / 30 s
    = 0.033333 s
    = 33.333 ms
    ≈ 33,333,333 ns
    
    */
    duration = GST_BUFFER_DURATION(buffer);

    /*
     * ------------------------------------------------------------
     * 6. MAP RAW MEMORY
     *
     * Read-only.
     * ------------------------------------------------------------
     */

    if (!gst_buffer_map(buffer, &map, GST_MAP_READ))
    {
        gst_sample_unref(sample);

        return GST_FLOW_ERROR;
    }

    /*
     * Do not print every frame:
     *
     * frame #1
     * frame #30
     * frame #60
     * ...
     */

    if (frame_number == 1 || frame_number % 30 == 0)
    {
        gsize preview_bytes;

        gsize i;

        g_print("[APPSINK] Frame #%d\n", frame_number);

        g_print("          Buffer size : %" G_GSIZE_FORMAT " bytes\n", map.size);

        if (GST_CLOCK_TIME_IS_VALID(pts))
        {
            g_print("          PTS         : %" GST_TIME_FORMAT "\n", GST_TIME_ARGS(pts));
        }

        if (GST_CLOCK_TIME_IS_VALID(dts))
        {
            g_print("          DTS         : %" GST_TIME_FORMAT "\n", GST_TIME_ARGS(dts));
        }

        if (GST_CLOCK_TIME_IS_VALID(duration))
        {
            g_print("          Duration    : %" GST_TIME_FORMAT "\n", GST_TIME_ARGS(duration));
        }

        /*
         * Print only first 12 bytes.
         *
         * We are NOT interpreting them as a pixel yet.
         */
        preview_bytes = map.size < 12 ? map.size : 12;

        g_print("          12 First bytes :");

        for (i = 0; i < preview_bytes; i++)
        {
            g_print(" %02X", map.data[i]);
        }

        g_print("\n\n");
    }

    /*
     * ------------------------------------------------------------
     * 7. UNMAP
     * ------------------------------------------------------------
     */

    gst_buffer_unmap(buffer, &map);

    /*
     * ------------------------------------------------------------
     * 8. RELEASE SAMPLE
     *
     * The buffer and caps borrowed from sample
     * become invalid after sample is released
     * unless we took our own refs.
     * ------------------------------------------------------------
     */

    gst_sample_unref(sample);

    return GST_FLOW_OK;
}

/*
 * ================================================================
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

        gchar *debug_info = NULL;

        gst_message_parse_error(msg, &error, &debug_info);

        g_printerr("\n[ERROR] %s: %s\n", GST_OBJECT_NAME(GST_MESSAGE_SRC(msg)), error ? error->message : "unknown");

        g_printerr("[DEBUG] %s\n", debug_info ? debug_info : "none");

        g_clear_error(&error);

        g_free(debug_info);

        g_main_loop_quit(app->loop);

        break;
    }

    case GST_MESSAGE_EOS:
    {
        g_print("\n[APP] EOS\n");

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
            GstState pending_state;

            gst_message_parse_state_changed(msg, &old_state, &new_state, &pending_state);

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

/*
 * ================================================================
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

/*
 * ================================================================
 * MAIN
 * ================================================================
 */

int main(int argc, char *argv[])
{
    AppData app = {0};

    GstBus *bus = NULL;

    GstStateChangeReturn state_ret;

    GstCaps *appsink_caps = NULL;

    const gchar *uri;

    int ret = 0;

    /*
     * ------------------------------------------------------------
     * 1. INIT
     * ------------------------------------------------------------
     */

    gst_init(&argc, &argv);

    uri = argc >= 2 ? argv[1] : DEFAULT_VIDEO_URI;

    app.current_state = GST_STATE_NULL;

    app.desired_state = GST_STATE_PLAYING;

    app.duration = GST_CLOCK_TIME_NONE;

    /*
     * ------------------------------------------------------------
     * 2. MAIN LOOP
     * ------------------------------------------------------------
     */

    app.loop = g_main_loop_new(NULL, FALSE);

    if (app.loop == NULL)
    {
        return -1;
    }

    /*
     * ------------------------------------------------------------
     * 3. PIPELINE
     * ------------------------------------------------------------
     */

    app.pipeline = gst_pipeline_new("appsink-player");

    /*
     * ------------------------------------------------------------
     * 4. SOURCE
     * ------------------------------------------------------------
     */

    app.source = gst_element_factory_make("uridecodebin", "source");

    /*
     * ------------------------------------------------------------
     * 5. VIDEO INPUT
     * ------------------------------------------------------------
     */

    app.video_input_queue = gst_element_factory_make("queue", "video-input-queue");

    app.video_tee = gst_element_factory_make("tee", "video-tee");

    /*
     * ------------------------------------------------------------
     * 6. DISPLAY
     * ------------------------------------------------------------
     */

    app.display_queue = gst_element_factory_make("queue", "display-queue");

    app.display_convert = gst_element_factory_make("videoconvert", "display-convert");

    app.video_sink = gst_element_factory_make("autovideosink", "video-sink");

    /*
     * ------------------------------------------------------------
     * 7. APPSINK BRANCH
     * ------------------------------------------------------------
     */

    app.analysis_queue = gst_element_factory_make("queue", "analysis-queue");

    app.analysis_convert = gst_element_factory_make("videoconvert", "analysis-convert");

    app.analysis_sink = gst_element_factory_make("appsink", "analysis-appsink");

    /*
     * ------------------------------------------------------------
     * 8. AUDIO
     * ------------------------------------------------------------
     */

    app.audio_queue = gst_element_factory_make("queue", "audio-queue");

    app.audio_convert = gst_element_factory_make("audioconvert", "audio-convert");

    app.audio_resample = gst_element_factory_make("audioresample", "audio-resample");

    app.audio_sink = gst_element_factory_make("autoaudiosink", "audio-sink");

    /*
     * ------------------------------------------------------------
     * 9. VALIDATE
     * ------------------------------------------------------------
     */

    if (app.pipeline == NULL || app.source == NULL || app.video_input_queue == NULL || app.video_tee == NULL || app.display_queue == NULL ||
        app.display_convert == NULL || app.video_sink == NULL || app.analysis_queue == NULL || app.analysis_convert == NULL ||
        app.analysis_sink == NULL || app.audio_queue == NULL || app.audio_convert == NULL || app.audio_resample == NULL ||
        app.audio_sink == NULL)
    {
        g_printerr("[APP] Cannot create elements\n");

        ret = -1;

        /*
         * Kept short for lesson readability.
         *
         * In production use a helper to clean elements
         * created before gst_bin_add_many().
         */
        goto cleanup;
    }

    /*
     * ------------------------------------------------------------
     * 10. URI
     * ------------------------------------------------------------
     */

    g_object_set(app.source, "uri", uri, NULL);

    /*
     * ============================================================
     * 11. CONFIGURE APPSINK
     * ============================================================
     */

    /*
     * Ask videoconvert to negotiate RGB into appsink.
     */
    // 1. Tạo GstCaps
    appsink_caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "RGB", NULL);

    // 2. Gán caps cho appsink
    /*
    Macro:
    GST_APP_SINK(app.analysis_sink)
    cast nó thành: GstAppSink *
    */
    gst_app_sink_set_caps(GST_APP_SINK(app.analysis_sink), appsink_caps);

    gst_caps_unref(appsink_caps);

    appsink_caps = NULL;

    /*
     * new-sample signals are OFF by default.
    Sau khi bật, bạn có thể connect callback:
    g_signal_connect(app.analysis_sink, "new-sample", G_CALLBACK(new_sample_cb),&app);
     */
    gst_app_sink_set_emit_signals(GST_APP_SINK(app.analysis_sink), TRUE);

    /*
     * appsink has its own internal queue.
     *
     * Limit it so a slow application cannot
     * build an arbitrarily large raw-frame queue.
     */
    g_object_set(app.analysis_sink, "max-buffers", 2u,
                 /*
                  * Analysis branch does not need to
                  * synchronize rendering against clock.
                  */
                 "sync", FALSE, NULL);

    /*
     * ------------------------------------------------------------
     * 12. REGISTER NEW-SAMPLE
     * ------------------------------------------------------------
     */

    g_signal_connect(app.analysis_sink, "new-sample", G_CALLBACK(new_sample_cb), &app);

    /*
     * ------------------------------------------------------------
     * 13. ADD ELEMENTS
     * ------------------------------------------------------------
     */

    gst_bin_add_many(GST_BIN(app.pipeline), app.source, app.video_input_queue, app.video_tee, app.display_queue, app.display_convert,
                     app.video_sink, app.analysis_queue, app.analysis_convert, app.analysis_sink, app.audio_queue, app.audio_convert,
                     app.audio_resample, app.audio_sink, NULL);

    /*
     * ------------------------------------------------------------
     * 14. STATIC VIDEO INPUT
     * ------------------------------------------------------------
     */

    if (!gst_element_link(app.video_input_queue, app.video_tee))
    {
        ret = -1;

        goto cleanup;
    }

    /*
     * ------------------------------------------------------------
     * 15. DISPLAY BRANCH
     * ------------------------------------------------------------
     */

    if (!gst_element_link_many(app.display_queue, app.display_convert, app.video_sink, NULL))
    {
        ret = -1;

        goto cleanup;
    }

    /*
     * ------------------------------------------------------------
     * 16. APPSINK BRANCH
     *
     * queue
     *   |
     *   v
     * videoconvert
     *   |
     *   v
     * appsink
     *
     * appsink caps forces RGB negotiation.
     * ------------------------------------------------------------
     */

    if (!gst_element_link_many(app.analysis_queue, app.analysis_convert, app.analysis_sink, NULL))
    {
        ret = -1;

        goto cleanup;
    }

    /*
     * ------------------------------------------------------------
     * 17. AUDIO
     * ------------------------------------------------------------
     */

    if (!gst_element_link_many(app.audio_queue, app.audio_convert, app.audio_resample, app.audio_sink, NULL))
    {
        ret = -1;

        goto cleanup;
    }

    /*
     * ------------------------------------------------------------
     * 18. REQUEST TEE DISPLAY PAD
     * ------------------------------------------------------------
     */

    if (!request_and_link_tee_pad(app.video_tee, app.display_queue, &app.tee_display_pad, "DISPLAY"))
    {
        ret = -1;

        goto cleanup;
    }

    /*
     * ------------------------------------------------------------
     * 19. REQUEST TEE APPSINK PAD
     * ------------------------------------------------------------
     */

    if (!request_and_link_tee_pad(app.video_tee, app.analysis_queue, &app.tee_analysis_pad, "APPSINK"))
    {
        ret = -1;

        goto cleanup;
    }

    /*
     * ------------------------------------------------------------
     * 20. DYNAMIC DECODER PADS
     * ------------------------------------------------------------
     */

    g_signal_connect(app.source, "pad-added", G_CALLBACK(pad_added_cb), &app);

    /*
     * ------------------------------------------------------------
     * 21. BUS
     * ------------------------------------------------------------
     */

    bus = gst_element_get_bus(app.pipeline);

    app.bus_watch_id = gst_bus_add_watch(bus, bus_cb, &app);

    gst_object_unref(bus);

    bus = NULL;

    /*
     * ------------------------------------------------------------
     * 22. STDIN
     * ------------------------------------------------------------
     */

    app.stdin_watch_id = g_unix_fd_add(STDIN_FILENO, G_IO_IN | G_IO_HUP | G_IO_ERR | G_IO_NVAL, stdin_cb, &app);

    /*
     * ------------------------------------------------------------
     * 23. PLAY
     * ------------------------------------------------------------
     */

    state_ret = gst_element_set_state(app.pipeline, GST_STATE_PLAYING);

    if (state_ret == GST_STATE_CHANGE_FAILURE)
    {
        ret = -1;

        goto cleanup;
    }

    g_print("[APP] URI: %s\n", uri);

    print_help();

    /*
     * ------------------------------------------------------------
     * 24. LOOP
     * ------------------------------------------------------------
     */

    g_main_loop_run(app.loop);

cleanup:

    /*
     * ------------------------------------------------------------
     * 25. GLIB SOURCES
     * ------------------------------------------------------------
     */

    if (app.stdin_watch_id != 0)
    {
        g_source_remove(app.stdin_watch_id);
    }

    if (app.bus_watch_id != 0)
    {
        g_source_remove(app.bus_watch_id);
    }

    /*
     * ------------------------------------------------------------
     * 26. NULL
     * ------------------------------------------------------------
     */

    if (app.pipeline != NULL)
    {
        gst_element_set_state(app.pipeline, GST_STATE_NULL);
    }

    /*
     * ------------------------------------------------------------
     * 27. RELEASE REQUEST PADS
     * ------------------------------------------------------------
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

    /*
     * ------------------------------------------------------------
     * 28. PIPELINE
     * ------------------------------------------------------------
     */

    if (app.pipeline != NULL)
    {
        gst_object_unref(app.pipeline);

        app.pipeline = NULL;
    }

    /*
     * ------------------------------------------------------------
     * 29. MAIN LOOP
     * ------------------------------------------------------------
     */

    if (app.loop != NULL)
    {
        g_main_loop_unref(app.loop);

        app.loop = NULL;
    }

    g_print("[APP] Cleanup complete\n");

    return ret;
}
