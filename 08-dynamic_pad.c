/*
                         uridecodebin
                              │
                   dynamic pads runtime
                              │
              ┌───────────────┴───────────────┐
              │                               │
        video/x-raw                     audio/x-raw
              │                               │
              ▼                               ▼
        videoconvert                    audioconvert
              │                               │
              ▼                               ▼
      autovideosink                    audioresample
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


/*
 * ================================================================
 * APPLICATION DATA
 * ================================================================
 */

typedef struct
{
    GstElement *pipeline;

    /*
     * Dynamic source
     */
    GstElement *source;

    /*
     * Video branch
     */
    GstElement *video_convert;
    GstElement *video_sink;

    /*
     * Audio branch
     */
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

} AppData;


/*
 * ================================================================
 * FUNCTION DECLARATIONS
 * ================================================================
 */

static void
print_help(void);

static void
print_status(
    AppData *app);

static gboolean
request_state(
    AppData *app,
    GstState state);

static gboolean
link_dynamic_pad(
    GstPad *new_pad,
    GstElement *target_element,
    const gchar *target_pad_name,
    const gchar *branch_name);

static void
pad_added_cb(
    GstElement *src,
    GstPad *new_pad,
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


/*
 * ================================================================
 * HELP
 * ================================================================
 */

static void
print_help(void)
{
    g_print(
        "\nCommands:\n"
        "  p    Toggle PLAY / PAUSE\n"
        "  i    Show player status\n"
        "  h    Show help\n"
        "  q    Quit\n\n");
}


/*
 * ================================================================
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
        app->video_linked ?
            "yes" :
            "no");


    g_print(
        "Audio linked  : %s\n",
        app->audio_linked ?
            "yes" :
            "no");


    if (have_position)
    {
        g_print(
            "Position      : %"
            GST_TIME_FORMAT
            "\n",
            GST_TIME_ARGS(position));
    }
    else
    {
        g_print(
            "Position      : unknown\n");
    }


    if (app->duration !=
        GST_CLOCK_TIME_NONE)
    {
        g_print(
            "Duration      : %"
            GST_TIME_FORMAT
            "\n",
            GST_TIME_ARGS(
                app->duration));
    }
    else
    {
        g_print(
            "Duration      : unknown\n");
    }


    g_print(
        "===================================\n\n");
}


/*
 * ================================================================
 * STATE REQUEST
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


/*
 * ================================================================
 * LINK A DYNAMIC SOURCE PAD
 *
 * new_pad
 *      |
 *      | dynamic source pad
 *      v
 * target_element:target_pad_name
 *
 * Ví dụ:
 *
 * uridecodebin:src_0
 *          |
 *          v
 * videoconvert:sink
 *
 * hoặc:
 *
 * uridecodebin:src_1
 *          |
 *          v
 * audioconvert:sink
 * ================================================================
 */

static gboolean
link_dynamic_pad(
    GstPad *new_pad,
    GstElement *target_element,
    const gchar *target_pad_name,
    const gchar *branch_name)
{
    GstPad *sink_pad = NULL;

    GstPadLinkReturn link_ret;

    gboolean result = FALSE;


    /*
     * ------------------------------------------------------------
     * 1. GET STATIC SINK PAD
     * ------------------------------------------------------------
     */

    sink_pad =
        gst_element_get_static_pad(
            target_element,
            target_pad_name);


    if (sink_pad == NULL)
    {
        g_printerr(
            "[%s] Cannot get %s:%s\n",
            branch_name,
            GST_OBJECT_NAME(
                target_element),
            target_pad_name);

        return FALSE;
    }


    /*
     * ------------------------------------------------------------
     * 2. CHECK ALREADY LINKED
     * ------------------------------------------------------------
     */

    if (gst_pad_is_linked(
            sink_pad))
    {
        g_print(
            "[%s] %s:%s already linked\n",
            branch_name,
            GST_OBJECT_NAME(
                target_element),
            target_pad_name);

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 3. LINK
     *
     * ALWAYS:
     *
     * source pad -> sink pad
     * ------------------------------------------------------------
     */

    link_ret =
        gst_pad_link(
            new_pad,
            sink_pad);


    if (GST_PAD_LINK_FAILED(
            link_ret))
    {
        g_printerr(
            "[%s] Pad link failed: %s\n",
            branch_name,
            gst_pad_link_get_name(
                link_ret));

        goto cleanup;
    }


    g_print(
        "[%s] LINK SUCCESS: %s -> %s:%s\n",
        branch_name,
        GST_OBJECT_NAME(
            new_pad),
        GST_OBJECT_NAME(
            target_element),
        target_pad_name);


    result =
        TRUE;


cleanup:

    gst_object_unref(
        sink_pad);


    return result;
}


/*
 * ================================================================
 * DYNAMIC PAD ROUTER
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
        "\n========================================\n");

    g_print(
        "[PAD-ADDED] Element : %s\n",
        GST_OBJECT_NAME(src));

    g_print(
        "[PAD-ADDED] Pad     : %s\n",
        GST_OBJECT_NAME(new_pad));


    /*
     * ------------------------------------------------------------
     * 1. GET CAPS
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
            "[PAD-ADDED] Caps unavailable\n");

        return;
    }


    /*
     * ------------------------------------------------------------
     * 2. DEBUG CAPS
     * ------------------------------------------------------------
     */

    caps_string =
        gst_caps_to_string(
            caps);


    g_print(
        "[PAD-ADDED] Caps    : %s\n",
        caps_string ?
            caps_string :
            "(null)");


    g_free(
        caps_string);


    /*
     * ------------------------------------------------------------
     * 3. VALIDATE CAPS
     * ------------------------------------------------------------
     */

    if (gst_caps_is_empty(
            caps))
    {
        g_print(
            "[PAD-ADDED] EMPTY caps -> ignore\n");

        goto cleanup;
    }


    if (gst_caps_is_any(
            caps))
    {
        g_print(
            "[PAD-ADDED] ANY caps -> ignore\n");

        goto cleanup;
    }


    if (gst_caps_get_size(
            caps) == 0)
    {
        g_print(
            "[PAD-ADDED] Caps contains no structures\n");

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 4. GET MEDIA TYPE
     * ------------------------------------------------------------
     */

    structure =
        gst_caps_get_structure(
            caps,
            0);


    if (structure == NULL)
    {
        g_printerr(
            "[PAD-ADDED] Cannot get GstStructure\n");

        goto cleanup;
    }


    media_type =
        gst_structure_get_name(
            structure);


    g_print(
        "[PAD-ADDED] Type    : %s\n",
        media_type);


    /*
     * ============================================================
     * 5. ROUTE VIDEO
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
            "[ROUTER] Raw VIDEO stream detected\n");


        /*
         * Optional metadata.
         */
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
                "[VIDEO] Resolution : %dx%d\n",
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
                "[VIDEO] Framerate  : %d/%d\n",
                fps_n,
                fps_d);
        }


        /*
         * Bài này chỉ sử dụng video stream đầu tiên.
         */
        if (app->video_linked)
        {
            g_print(
                "[VIDEO] Video branch already linked."
                " Ignore this stream.\n");

            goto cleanup;
        }


        if (link_dynamic_pad(
                new_pad,
                app->video_convert,
                "sink",
                "VIDEO"))
        {
            app->video_linked =
                TRUE;
        }


        goto cleanup;
    }


    /*
     * ============================================================
     * 6. ROUTE AUDIO
     * ============================================================
     */

    if (g_str_has_prefix(
            media_type,
            "audio/x-raw"))
    {
        gint sample_rate;
        gint channels;


        g_print(
            "[ROUTER] Raw AUDIO stream detected\n");


        /*
         * Optional metadata.
         */
        if (gst_structure_get_int(
                structure,
                "rate",
                &sample_rate))
        {
            g_print(
                "[AUDIO] Sample rate : %d Hz\n",
                sample_rate);
        }


        if (gst_structure_get_int(
                structure,
                "channels",
                &channels))
        {
            g_print(
                "[AUDIO] Channels    : %d\n",
                channels);
        }


        /*
         * Bài này chỉ dùng audio stream đầu tiên.
         */
        if (app->audio_linked)
        {
            g_print(
                "[AUDIO] Audio branch already linked."
                " Ignore this stream.\n");

            goto cleanup;
        }


        if (link_dynamic_pad(
                new_pad,
                app->audio_convert,
                "sink",
                "AUDIO"))
        {
            app->audio_linked =
                TRUE;
        }


        goto cleanup;
    }


    /*
     * ============================================================
     * 7. OTHER STREAM
     *
     * subtitle / text / unknown...
     * ============================================================
     */

    g_print(
        "[ROUTER] Unsupported stream type: %s"
        " -> ignore\n",
        media_type);


cleanup:

    gst_caps_unref(
        caps);


    g_print(
        "========================================\n\n");
}


/*
 * ================================================================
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
    /*
     * ------------------------------------------------------------
     * ERROR
     * ------------------------------------------------------------
     */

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
            error ?
                error->message :
                "unknown");


        g_printerr(
            "[ERROR] Debug: %s\n",
            debug_info ?
                debug_info :
                "none");


        g_clear_error(
            &error);

        g_free(
            debug_info);


        g_main_loop_quit(
            app->loop);


        break;
    }


    /*
     * ------------------------------------------------------------
     * WARNING
     * ------------------------------------------------------------
     */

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
            warning ?
                warning->message :
                "unknown");


        g_printerr(
            "[WARNING] Debug: %s\n",
            debug_info ?
                debug_info :
                "none");


        g_clear_error(
            &warning);

        g_free(
            debug_info);


        break;
    }


    /*
     * ------------------------------------------------------------
     * EOS
     * ------------------------------------------------------------
     */

    case GST_MESSAGE_EOS:
    {
        g_print(
            "\n[APP] EOS\n");


        g_main_loop_quit(
            app->loop);


        break;
    }


    /*
     * ------------------------------------------------------------
     * DURATION
     * ------------------------------------------------------------
     */

    case GST_MESSAGE_DURATION_CHANGED:
    {
        app->duration =
            GST_CLOCK_TIME_NONE;


        break;
    }


    /*
     * ------------------------------------------------------------
     * STATE CHANGED
     * ------------------------------------------------------------
     */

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


/*
 * ================================================================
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


    /*
     * ------------------------------------------------------------
     * q
     * ------------------------------------------------------------
     */

    if (g_strcmp0(
            line,
            "q") == 0)
    {
        g_print(
            "[USER] Quit\n");


        g_main_loop_quit(
            app->loop);
    }


    /*
     * ------------------------------------------------------------
     * p
     * ------------------------------------------------------------
     */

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


    /*
     * ------------------------------------------------------------
     * i
     * ------------------------------------------------------------
     */

    else if (g_strcmp0(
                 line,
                 "i") == 0)
    {
        print_status(
            app);
    }


    /*
     * ------------------------------------------------------------
     * h
     * ------------------------------------------------------------
     */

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


/*
 * ================================================================
 * MAIN
 * ================================================================
 */

int
main(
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

    app.video_linked =
        FALSE;

    app.audio_linked =
        FALSE;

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
        g_printerr(
            "[APP] Cannot create pipeline\n");

        ret = -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 4. CREATE SOURCE
     * ------------------------------------------------------------
     */

    app.source =
        gst_element_factory_make(
            "uridecodebin",
            "source");


    /*
     * ------------------------------------------------------------
     * 5. CREATE VIDEO BRANCH
     * ------------------------------------------------------------
     */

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
     * 6. CREATE AUDIO BRANCH
     * ------------------------------------------------------------
     */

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
     * 7. VALIDATE ELEMENTS
     * ------------------------------------------------------------
     */

    if (app.source == NULL ||
        app.video_convert == NULL ||
        app.video_sink == NULL ||
        app.audio_convert == NULL ||
        app.audio_resample == NULL ||
        app.audio_sink == NULL)
    {
        g_printerr(
            "[APP] Failed to create one or more elements\n");


        /*
         * Chưa add vào pipeline.
         * Application vẫn own các objects.
         */

        if (app.source != NULL)
        {
            gst_object_unref(
                app.source);
        }


        if (app.video_convert != NULL)
        {
            gst_object_unref(
                app.video_convert);
        }


        if (app.video_sink != NULL)
        {
            gst_object_unref(
                app.video_sink);
        }


        if (app.audio_convert != NULL)
        {
            gst_object_unref(
                app.audio_convert);
        }


        if (app.audio_resample != NULL)
        {
            gst_object_unref(
                app.audio_resample);
        }


        if (app.audio_sink != NULL)
        {
            gst_object_unref(
                app.audio_sink);
        }


        ret = -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 8. CONFIGURE URI
     * ------------------------------------------------------------
     */

    g_object_set(
        app.source,
        "uri",
        uri,
        NULL);


    g_print(
        "[APP] URI: %s\n",
        uri);


    /*
     * ------------------------------------------------------------
     * 9. ADD ALL ELEMENTS TO PIPELINE
     * ------------------------------------------------------------
     */

    gst_bin_add_many(
        GST_BIN(app.pipeline),

        app.source,

        app.video_convert,
        app.video_sink,

        app.audio_convert,
        app.audio_resample,
        app.audio_sink,

        NULL);


    /*
     * ------------------------------------------------------------
     * 10. STATIC VIDEO BRANCH
     *
     * videoconvert
     *      |
     *      v
     * autovideosink
     * ------------------------------------------------------------
     */

    if (!gst_element_link(
            app.video_convert,
            app.video_sink))
    {
        g_printerr(
            "[APP] Cannot link video branch\n");


        ret = -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 11. STATIC AUDIO BRANCH
     *
     * audioconvert
     *      |
     *      v
     * audioresample
     *      |
     *      v
     * autoaudiosink
     * ------------------------------------------------------------
     */

    if (!gst_element_link_many(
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
     * 12. REGISTER DYNAMIC PAD CALLBACK
     *
     * uridecodebin -> ???
     *
     * connections sẽ xảy ra runtime.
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
     * 13. BUS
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


    bus = NULL;


    if (app.bus_watch_id == 0)
    {
        g_printerr(
            "[APP] Cannot add bus watch\n");


        ret = -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 14. STDIN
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
     * 15. START PIPELINE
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


    /*
     * ------------------------------------------------------------
     * 16. MAIN LOOP
     * ------------------------------------------------------------
     */

    print_help();


    g_main_loop_run(
        app.loop);


cleanup:

    /*
     * ------------------------------------------------------------
     * 17. REMOVE EVENT SOURCES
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
     * 18. STOP + RELEASE PIPELINE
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
     * Child elements đã thuộc pipeline.
     * Không unref riêng.
     */


    /*
     * ------------------------------------------------------------
     * 19. MAIN LOOP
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