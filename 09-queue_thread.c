/*
                         uridecodebin
                              │
               ┌──────────────┴──────────────┐
               │                             │
          video/x-raw                   audio/x-raw
               │                             │
               ▼                             ▼
         video_queue                    audio_queue
               │                             │
          THREAD VIDEO                  THREAD AUDIO
               │                             │
               ▼                             ▼
         videoconvert                  audioconvert
               │                             │
               ▼                             ▼
       autovideosink                  audioresample
                                             │
                                             ▼
                                        autoaudiosink

*/
#include <gst/gst.h>
#include <glib.h>
#include <glib-object.h>
#include <glib-unix.h>

#include <stdio.h>
#include <unistd.h>

#define DEFAULT_VIDEO_URI \
    "https://gstreamer.freedesktop.org/data/media/sintel_trailer-480p.webm"

#define QUEUE_MAX_TIME (5 * GST_SECOND)

typedef struct
{
    GstElement *pipeline;

    GstElement *source;

    /* Video branch */
    GstElement *video_queue;
    GstElement *video_convert;
    GstElement *video_sink;

    /* Audio branch */
    GstElement *audio_queue;
    GstElement *audio_convert;
    GstElement *audio_resample;
    GstElement *audio_sink;

    GMainLoop *loop;

    GstState current_state;
    GstState desired_state;

    gboolean video_linked;
    gboolean audio_linked;

    gint64 duration;

    guint bus_watch_id;
    guint stdin_watch_id;

    guint video_overrun_count;
    guint video_underrun_count;

    guint audio_overrun_count;
    guint audio_underrun_count;
} AppData;

/* ================================================================
 * FUNCTION DECLARATIONS
 * ================================================================
 */

static void
print_help(void);

static void
print_status(
    AppData *app);

static void
print_queue_status(
    GstElement *queue,
    const gchar *name);

static gboolean
request_state(
    AppData *app,
    GstState state);

static gboolean
link_dynamic_pad(
    GstPad *new_pad,
    GstElement *target_element,
    const gchar *branch_name);

static void
pad_added_cb(
    GstElement *src,
    GstPad *new_pad,
    gpointer user_data);

static void
queue_overrun_cb(
    GstElement *queue,
    gpointer user_data);

static void
queue_underrun_cb(
    GstElement *queue,
    gpointer user_data);

static gboolean
bus_cb(
    GstBus *bus,
    GstMessage *msg,
    gpointer user_data);

static gboolean
stdin_cb(
    gint fd,
    GIOCondition condition,
    gpointer user_data);

/* ================================================================
 * HELP
 * ================================================================
 */

static void
print_help(void)
{
    g_print(
        "\nCommands:\n"
        "  p    Toggle PLAY / PAUSE\n"
        "  i    Show player + queue status\n"
        "  h    Show help\n"
        "  q    Quit\n\n");
}

/* ================================================================
 * QUEUE STATUS
 * ================================================================
 */

static void
print_queue_status(
    GstElement *queue,
    const gchar *name)
{
    guint current_buffers = 0;
    guint current_bytes = 0;

    guint64 current_time = 0;

    guint max_buffers = 0;
    guint max_bytes = 0;

    guint64 max_time = 0;

    gint leaky = 0;

    g_object_get(
        queue,

        "current-level-buffers",
        &current_buffers,

        "current-level-bytes",
        &current_bytes,

        "current-level-time",
        &current_time,

        "max-size-buffers",
        &max_buffers,

        "max-size-bytes",
        &max_bytes,

        "max-size-time",
        &max_time,

        "leaky",
        &leaky,

        NULL);

    g_print(
        "\n[%s QUEUE]\n",
        name);

    g_print(
        "  current buffers : %u\n",
        current_buffers);

    g_print(
        "  current bytes   : %u\n",
        current_bytes);

    g_print(
        "  current time    : %" GST_TIME_FORMAT
        "\n",
        GST_TIME_ARGS(current_time));

    g_print(
        "  max buffers     : %u\n",
        max_buffers);

    g_print(
        "  max bytes       : %u\n",
        max_bytes);

    g_print(
        "  max time        : %" GST_TIME_FORMAT
        "\n",
        GST_TIME_ARGS(max_time));

    g_print(
        "  leaky           : %d\n",
        leaky);
}

/* ================================================================
 * STATUS
 * ================================================================
 */

static void
print_status(
    AppData *app)
{
    gint64 position =
        GST_CLOCK_TIME_NONE;

    gboolean have_position;

    have_position =
        gst_element_query_position(
            app->pipeline,
            GST_FORMAT_TIME,
            &position);

    if (app->duration ==
        GST_CLOCK_TIME_NONE)
    {
        if (!gst_element_query_duration(
                app->pipeline,
                GST_FORMAT_TIME,
                &app->duration))
        {
            app->duration =
                GST_CLOCK_TIME_NONE;
        }
    }

    g_print(
        "\n========== PLAYER STATUS ==========\n");

    g_print(
        "Current state : %s\n",
        gst_element_state_get_name(
            app->current_state));

    g_print(
        "Desired state : %s\n",
        gst_element_state_get_name(
            app->desired_state));

    g_print(
        "Video linked  : %s\n",
        app->video_linked ? "yes" : "no");

    g_print(
        "Audio linked  : %s\n",
        app->audio_linked ? "yes" : "no");

    if (have_position)
    {
        g_print(
            "Position      : %" GST_TIME_FORMAT
            "\n",
            GST_TIME_ARGS(position));
    }

    if (app->duration !=
        GST_CLOCK_TIME_NONE)
    {
        g_print(
            "Duration      : %" GST_TIME_FORMAT
            "\n",
            GST_TIME_ARGS(
                app->duration));
    }

    g_print(
        "===================================\n");

    print_queue_status(
        app->video_queue,
        "VIDEO");

    print_queue_status(
        app->audio_queue,
        "AUDIO");

    g_print("\n");
    g_print(
        "===================================\n");

    g_print("Video overruns: %d\n", app->video_overrun_count);
    g_print("Audio overruns: %d\n", app->audio_overrun_count);

    g_print("Video underrun: %d\n", app->video_underrun_count);
    g_print("Audio underrun: %d\n", app->audio_underrun_count);

    g_print("\n");
}

/* ================================================================
 * STATE
 * ================================================================
 */

static gboolean
request_state(
    AppData *app,
    GstState state)
{
    GstStateChangeReturn ret;

    g_print(
        "[APP] Request state -> %s\n",
        gst_element_state_get_name(
            state));

    ret =
        gst_element_set_state(
            app->pipeline,
            state);

    if (ret ==
        GST_STATE_CHANGE_FAILURE)
    {
        g_printerr(
            "[APP] State change failed\n");

        return FALSE;
    }

    app->desired_state =
        state;

    return TRUE;
}

/* ================================================================
 * LINK DYNAMIC PAD -> QUEUE
 *
 * Bài 8:
 *
 *   uridecodebin:new_pad
 *        |
 *        v
 *   videoconvert:sink
 *
 * Bài 9:
 *
 *   uridecodebin:new_pad
 *        |
 *        v
 *   queue:sink
 *
 * queue:src -> convert ... đã được static link.
 * ================================================================
 */

static gboolean
link_dynamic_pad(
    GstPad *new_pad,
    GstElement *target_element,
    const gchar *branch_name)
{
    GstPad *sink_pad = NULL;

    GstPadLinkReturn link_ret;

    gboolean result =
        FALSE;

    sink_pad =
        gst_element_get_static_pad(
            target_element,
            "sink");

    if (sink_pad == NULL)
    {
        g_printerr(
            "[%s] Cannot get %s:sink\n",
            branch_name,
            GST_OBJECT_NAME(
                target_element));

        return FALSE;
    }

    if (gst_pad_is_linked(
            sink_pad))
    {
        g_print(
            "[%s] Queue sink already linked\n",
            branch_name);

        goto cleanup;
    }

    link_ret =
        gst_pad_link(
            new_pad,
            sink_pad);

    if (GST_PAD_LINK_FAILED(
            link_ret))
    {
        g_printerr(
            "[%s] Link failed: %s\n",
            branch_name,
            gst_pad_link_get_name(
                link_ret));

        goto cleanup;
    }

    g_print(
        "[%s] LINK SUCCESS: %s -> %s:sink\n",
        branch_name,
        GST_OBJECT_NAME(
            new_pad),
        GST_OBJECT_NAME(
            target_element));

    result =
        TRUE;

cleanup:

    gst_object_unref(
        sink_pad);

    return result;
}

/* ================================================================
 * PAD-ADDED ROUTER
 * ================================================================
 */

static void
pad_added_cb(
    GstElement *src,
    GstPad *new_pad,
    gpointer user_data)
{
    AppData *app =
        (AppData *)user_data;

    GstCaps *caps = NULL;

    const GstStructure *structure = NULL;

    const gchar *media_type = NULL;

    gchar *caps_string = NULL;

    g_print(
        "\n[PAD-ADDED] %s:%s\n",
        GST_OBJECT_NAME(src),
        GST_OBJECT_NAME(new_pad));

    /*
     * ------------------------------------------------------------
     * CAPS
     * ------------------------------------------------------------
     */

    caps =
        gst_pad_get_current_caps(
            new_pad);

    if (caps == NULL)
    {
        caps =
            gst_pad_query_caps(
                new_pad,
                NULL);
    }

    if (caps == NULL)
    {
        g_printerr(
            "[PAD] Caps unavailable\n");

        return;
    }

    caps_string =
        gst_caps_to_string(
            caps);

    g_print(
        "[PAD] Caps: %s\n",
        caps_string ? caps_string : "(null)");

    g_free(
        caps_string);

    if (gst_caps_is_any(caps) ||
        gst_caps_is_empty(caps) ||
        gst_caps_get_size(caps) == 0)
    {
        g_print(
            "[PAD] Invalid/unusable caps\n");

        goto cleanup;
    }

    structure =
        gst_caps_get_structure(
            caps,
            0);

    if (structure == NULL)
    {
        goto cleanup;
    }

    media_type =
        gst_structure_get_name(
            structure);

    /*
     * ============================================================
     * VIDEO
     * ============================================================
     */

    if (g_str_has_prefix(
            media_type,
            "video/x-raw"))
    {
        gint width;
        gint height;

        gint fps_n;
        gint fps_d;

        g_print(
            "[ROUTER] VIDEO\n");

        if (gst_structure_get_int(
                structure,
                "width",
                &width) &&
            gst_structure_get_int(
                structure,
                "height",
                &height))
        {
            g_print(
                "[VIDEO] %dx%d\n",
                width,
                height);
        }

        if (gst_structure_get_fraction(
                structure,
                "framerate",
                &fps_n,
                &fps_d))
        {
            g_print(
                "[VIDEO] FPS %d/%d\n",
                fps_n,
                fps_d);
        }

        if (app->video_linked)
        {
            g_print(
                "[VIDEO] Already selected."
                " Ignore.\n");

            goto cleanup;
        }

        /*
         * Dynamic pad now connects to:
         *
         *     video_queue:sink
         */
        if (link_dynamic_pad(
                new_pad,
                app->video_queue,
                "VIDEO"))
        {
            app->video_linked =
                TRUE;
        }

        goto cleanup;
    }

    /*
     * ============================================================
     * AUDIO
     * ============================================================
     */

    if (g_str_has_prefix(
            media_type,
            "audio/x-raw"))
    {
        gint rate;
        gint channels;

        g_print(
            "[ROUTER] AUDIO\n");

        if (gst_structure_get_int(
                structure,
                "rate",
                &rate))
        {
            g_print(
                "[AUDIO] Rate: %d Hz\n",
                rate);
        }

        if (gst_structure_get_int(
                structure,
                "channels",
                &channels))
        {
            g_print(
                "[AUDIO] Channels: %d\n",
                channels);
        }

        if (app->audio_linked)
        {
            g_print(
                "[AUDIO] Already selected."
                " Ignore.\n");

            goto cleanup;
        }

        /*
         * Dynamic pad now connects to:
         *
         *     audio_queue:sink
         */
        if (link_dynamic_pad(
                new_pad,
                app->audio_queue,
                "AUDIO"))
        {
            app->audio_linked =
                TRUE;
        }

        goto cleanup;
    }

    g_print(
        "[ROUTER] Ignore stream: %s\n",
        media_type);

cleanup:

    gst_caps_unref(
        caps);
}

/* ================================================================
 * QUEUE SIGNAL CALLBACKS
 *
 * IMPORTANT:
 *
 * These signals may run from streaming threads.
 *
 * Keep callback short.
 * ================================================================
 */

static void
queue_overrun_cb(
    GstElement *queue,
    gpointer user_data)
{
    AppData *app = (AppData *)user_data;

    g_print(
        "[QUEUE] OVERRUN: %s\n",
        GST_OBJECT_NAME(queue));

    if (queue == app->video_queue)
    {
        app->video_overrun_count++;
    }
    else if (queue == app->audio_queue)
    {
        app->audio_overrun_count++;
    }
}

static void
queue_underrun_cb(
    GstElement *queue,
    gpointer user_data)
{
    AppData *app = (AppData *)user_data;

    g_print(
        "[QUEUE] UNDERRUN: %s\n",
        GST_OBJECT_NAME(queue));
    if (queue == app->video_queue)
    {
        app->video_underrun_count++;
    }
    else if (queue == app->audio_queue)
    {
        app->audio_underrun_count++;
    }
}

/* ================================================================
 * BUS CALLBACK
 * ================================================================
 */

static gboolean
bus_cb(
    GstBus *bus,
    GstMessage *msg,
    gpointer user_data)
{
    AppData *app =
        (AppData *)user_data;

    (void)bus;

    switch (GST_MESSAGE_TYPE(msg))
    {
    case GST_MESSAGE_ERROR:
    {
        GError *error = NULL;
        gchar *debug_info = NULL;

        gst_message_parse_error(
            msg,
            &error,
            &debug_info);

        g_printerr(
            "\n[ERROR] From %s: %s\n",
            GST_OBJECT_NAME(
                GST_MESSAGE_SRC(msg)),
            error ? error->message : "unknown");

        g_printerr(
            "[ERROR] Debug: %s\n",
            debug_info ? debug_info : "none");

        g_clear_error(
            &error);

        g_free(
            debug_info);

        g_main_loop_quit(
            app->loop);

        break;
    }

    case GST_MESSAGE_WARNING:
    {
        GError *warning = NULL;
        gchar *debug_info = NULL;

        gst_message_parse_warning(
            msg,
            &warning,
            &debug_info);

        g_printerr(
            "\n[WARNING] From %s: %s\n",
            GST_OBJECT_NAME(
                GST_MESSAGE_SRC(msg)),
            warning ? warning->message : "unknown");

        g_printerr(
            "[WARNING] Debug: %s\n",
            debug_info ? debug_info : "none");

        g_clear_error(
            &warning);

        g_free(
            debug_info);

        break;
    }

    case GST_MESSAGE_EOS:
    {
        g_print(
            "\n[APP] EOS\n");

        g_main_loop_quit(
            app->loop);

        break;
    }

    case GST_MESSAGE_DURATION_CHANGED:
    {
        app->duration =
            GST_CLOCK_TIME_NONE;

        break;
    }

    case GST_MESSAGE_STATE_CHANGED:
    {
        if (GST_MESSAGE_SRC(msg) ==
            GST_OBJECT(app->pipeline))
        {
            GstState old_state;
            GstState new_state;
            GstState pending_state;

            gst_message_parse_state_changed(
                msg,
                &old_state,
                &new_state,
                &pending_state);

            app->current_state =
                new_state;

            g_print(
                "[STATE] %s -> %s",
                gst_element_state_get_name(
                    old_state),
                gst_element_state_get_name(
                    new_state));

            if (pending_state !=
                GST_STATE_VOID_PENDING)
            {
                g_print(
                    " pending=%s",
                    gst_element_state_get_name(
                        pending_state));
            }

            g_print("\n");
        }

        break;
    }

    default:
        break;
    }

    return G_SOURCE_CONTINUE;
}

/* ================================================================
 * STDIN CALLBACK
 * ================================================================
 */

static gboolean
stdin_cb(
    gint fd,
    GIOCondition condition,
    gpointer user_data)
{
    AppData *app =
        (AppData *)user_data;

    char line[128];

    (void)fd;

    if (condition &
        (G_IO_HUP |
         G_IO_ERR |
         G_IO_NVAL))
    {
        g_main_loop_quit(
            app->loop);

        return G_SOURCE_CONTINUE;
    }

    if (!(condition &
          G_IO_IN))
    {
        return G_SOURCE_CONTINUE;
    }

    if (fgets(
            line,
            sizeof(line),
            stdin) == NULL)
    {
        g_main_loop_quit(
            app->loop);

        return G_SOURCE_CONTINUE;
    }

    g_strstrip(
        line);

    if (g_strcmp0(
            line,
            "q") == 0)
    {
        g_main_loop_quit(
            app->loop);
    }

    else if (g_strcmp0(
                 line,
                 "p") == 0)
    {
        GstState target;

        if (app->desired_state ==
            GST_STATE_PLAYING)
        {
            target =
                GST_STATE_PAUSED;
        }
        else
        {
            target =
                GST_STATE_PLAYING;
        }

        if (!request_state(
                app,
                target))
        {
            g_main_loop_quit(
                app->loop);
        }
    }

    else if (g_strcmp0(
                 line,
                 "i") == 0)
    {
        print_status(
            app);
    }

    else if (g_strcmp0(
                 line,
                 "h") == 0)
    {
        print_help();
    }

    else if (line[0] != '\0')
    {
        g_printerr(
            "[APP] Unknown command: %s\n",
            line);
    }

    return G_SOURCE_CONTINUE;
}

/* ================================================================
 * MAIN
 * ================================================================
 */

int main(
    int argc,
    char *argv[])
{
    AppData app = {0};

    GstBus *bus = NULL;

    GstStateChangeReturn state_ret;

    const gchar *uri;

    int ret = 0;

    /*
     * ------------------------------------------------------------
     * 1. INIT
     * ------------------------------------------------------------
     */

    gst_init(
        &argc,
        &argv);

    if (argc >= 2)
    {
        uri =
            argv[1];
    }
    else
    {
        uri =
            DEFAULT_VIDEO_URI;
    }

    app.current_state =
        GST_STATE_NULL;

    app.desired_state =
        GST_STATE_PLAYING;

    app.duration =
        GST_CLOCK_TIME_NONE;

    /*
     * ------------------------------------------------------------
     * 2. MAIN LOOP
     * ------------------------------------------------------------
     */

    app.loop =
        g_main_loop_new(
            NULL,
            FALSE);

    if (app.loop == NULL)
    {
        g_printerr(
            "[APP] Cannot create GMainLoop\n");

        return -1;
    }

    /*
     * ------------------------------------------------------------
     * 3. PIPELINE
     * ------------------------------------------------------------
     */

    app.pipeline =
        gst_pipeline_new(
            "av-player");

    if (app.pipeline == NULL)
    {
        ret = -1;

        goto cleanup;
    }

    /*
     * ------------------------------------------------------------
     * 4. SOURCE
     * ------------------------------------------------------------
     */

    app.source =
        gst_element_factory_make(
            "uridecodebin",
            "source");

    /*
     * ------------------------------------------------------------
     * 5. VIDEO BRANCH
     *
     * queue
     *   |
     *   v
     * videoconvert
     *   |
     *   v
     * autovideosink
     * ------------------------------------------------------------
     */

    app.video_queue =
        gst_element_factory_make(
            "queue",
            "video-queue");

    app.video_convert =
        gst_element_factory_make(
            "videoconvert",
            "video-convert");

    app.video_sink =
        gst_element_factory_make(
            "autovideosink",
            "video-sink");

    /*
     * ------------------------------------------------------------
     * 6. AUDIO BRANCH
     *
     * queue
     *   |
     *   v
     * audioconvert
     *   |
     *   v
     * audioresample
     *   |
     *   v
     * autoaudiosink
     * ------------------------------------------------------------
     */

    app.audio_queue =
        gst_element_factory_make(
            "queue",
            "audio-queue");

    app.audio_convert =
        gst_element_factory_make(
            "audioconvert",
            "audio-convert");

    app.audio_resample =
        gst_element_factory_make(
            "audioresample",
            "audio-resample");

    app.audio_sink =
        gst_element_factory_make(
            "autoaudiosink",
            "audio-sink");

    /*
     * ------------------------------------------------------------
     * 7. CHECK ELEMENTS
     * ------------------------------------------------------------
     */

    if (app.source == NULL ||
        app.video_queue == NULL ||
        app.video_convert == NULL ||
        app.video_sink == NULL ||
        app.audio_queue == NULL ||
        app.audio_convert == NULL ||
        app.audio_resample == NULL ||
        app.audio_sink == NULL)
    {
        g_printerr(
            "[APP] Cannot create all elements\n");

        /*
         * Elements chưa được add vào pipeline.
         */
        if (app.source)
            gst_object_unref(app.source);

        if (app.video_queue)
            gst_object_unref(app.video_queue);

        if (app.video_convert)
            gst_object_unref(app.video_convert);

        if (app.video_sink)
            gst_object_unref(app.video_sink);

        if (app.audio_queue)
            gst_object_unref(app.audio_queue);

        if (app.audio_convert)
            gst_object_unref(app.audio_convert);

        if (app.audio_resample)
            gst_object_unref(app.audio_resample);

        if (app.audio_sink)
            gst_object_unref(app.audio_sink);

        ret = -1;

        goto cleanup;
    }

    /*
     * ------------------------------------------------------------
     * 8. URI
     * ------------------------------------------------------------
     */

    g_object_set(
        app.source,
        "uri",
        uri,
        NULL);

    /*
     * ------------------------------------------------------------
     * 9. CONFIGURE QUEUES
     *
     * Chỉ dùng time limit trong bài này:
     *
     *     max-size-buffers = disabled
     *     max-size-bytes   = disabled
     *     max-size-time    = 2 seconds
     *
     * leaky = 0:
     *     queue blocks when full.
     * ------------------------------------------------------------
     */

    g_object_set(
        app.video_queue,

        "max-size-buffers",
        0u,

        "max-size-bytes",
        0u,

        "max-size-time",
        (guint64)QUEUE_MAX_TIME,

        "leaky",
        0,

        NULL);
    // g_object_set(
    //     app.video_queue,

    //     "leaky",
    //     0,

    //     NULL);

    g_object_set(
        app.audio_queue,

        "max-size-buffers",
        0u,

        "max-size-bytes",
        0u,

        "max-size-time",
        (guint64)QUEUE_MAX_TIME,

        "leaky",
        0,

        NULL);

    /*
     * ------------------------------------------------------------
     * 10. QUEUE SIGNALS
     * ------------------------------------------------------------
     */

    g_signal_connect(
        app.video_queue,
        "overrun",
        G_CALLBACK(
            queue_overrun_cb),
        &app);

    g_signal_connect(
        app.video_queue,
        "underrun",
        G_CALLBACK(
            queue_underrun_cb),
        &app);

    g_signal_connect(
        app.audio_queue,
        "overrun",
        G_CALLBACK(
            queue_overrun_cb),
        &app);

    g_signal_connect(
        app.audio_queue,
        "underrun",
        G_CALLBACK(
            queue_underrun_cb),
        &app);

    /*
     * ------------------------------------------------------------
     * 11. ADD TO PIPELINE
     * ------------------------------------------------------------
     */

    gst_bin_add_many(
        GST_BIN(app.pipeline),

        app.source,

        app.video_queue,
        app.video_convert,
        app.video_sink,

        app.audio_queue,
        app.audio_convert,
        app.audio_resample,
        app.audio_sink,

        NULL);

    /*
     * ------------------------------------------------------------
     * 12. STATIC VIDEO BRANCH
     * ------------------------------------------------------------
     */

    if (!gst_element_link_many(
            app.video_queue,
            app.video_convert,
            app.video_sink,
            NULL))
    {
        g_printerr(
            "[APP] Cannot link video branch\n");

        ret = -1;

        goto cleanup;
    }

    /*
     * ------------------------------------------------------------
     * 13. STATIC AUDIO BRANCH
     * ------------------------------------------------------------
     */

    if (!gst_element_link_many(
            app.audio_queue,
            app.audio_convert,
            app.audio_resample,
            app.audio_sink,
            NULL))
    {
        g_printerr(
            "[APP] Cannot link audio branch\n");

        ret = -1;

        goto cleanup;
    }

    /*
     * ------------------------------------------------------------
     * 14. DYNAMIC PAD ROUTER
     *
     * uridecodebin:new-video-pad
     *          |
     *          v
     * video_queue:sink
     *
     * uridecodebin:new-audio-pad
     *          |
     *          v
     * audio_queue:sink
     * ------------------------------------------------------------
     */

    g_signal_connect(
        app.source,
        "pad-added",
        G_CALLBACK(
            pad_added_cb),
        &app);

    /*
     * ------------------------------------------------------------
     * 15. BUS
     * ------------------------------------------------------------
     */

    bus =
        gst_element_get_bus(
            app.pipeline);

    app.bus_watch_id =
        gst_bus_add_watch(
            bus,
            bus_cb,
            &app);

    gst_object_unref(
        bus);

    bus =
        NULL;

    if (app.bus_watch_id == 0)
    {
        ret = -1;

        goto cleanup;
    }

    /*
     * ------------------------------------------------------------
     * 16. STDIN
     * ------------------------------------------------------------
     */

    app.stdin_watch_id =
        g_unix_fd_add(
            STDIN_FILENO,

            G_IO_IN |
                G_IO_HUP |
                G_IO_ERR |
                G_IO_NVAL,

            stdin_cb,
            &app);

    /*
     * ------------------------------------------------------------
     * 17. PLAY
     * ------------------------------------------------------------
     */

    state_ret =
        gst_element_set_state(
            app.pipeline,
            GST_STATE_PLAYING);

    if (state_ret ==
        GST_STATE_CHANGE_FAILURE)
    {
        g_printerr(
            "[APP] Cannot start pipeline\n");

        ret = -1;

        goto cleanup;
    }

    g_print(
        "[APP] URI: %s\n",
        uri);

    print_help();

    /*
     * ------------------------------------------------------------
     * 18. LOOP
     * ------------------------------------------------------------
     */

    g_main_loop_run(
        app.loop);

cleanup:

    /*
     * ------------------------------------------------------------
     * 19. REMOVE SOURCES
     * ------------------------------------------------------------
     */

    if (app.stdin_watch_id != 0)
    {
        g_source_remove(
            app.stdin_watch_id);
    }

    if (app.bus_watch_id != 0)
    {
        g_source_remove(
            app.bus_watch_id);
    }

    /*
     * ------------------------------------------------------------
     * 20. PIPELINE
     * ------------------------------------------------------------
     */

    if (app.pipeline != NULL)
    {
        gst_element_set_state(
            app.pipeline,
            GST_STATE_NULL);

        gst_object_unref(
            app.pipeline);

        app.pipeline =
            NULL;
    }

    /*
     * ------------------------------------------------------------
     * 21. LOOP
     * ------------------------------------------------------------
     */

    if (app.loop != NULL)
    {
        g_main_loop_unref(
            app.loop);

        app.loop =
            NULL;
    }

    g_print(
        "[APP] Cleanup complete\n");

    return ret;
}