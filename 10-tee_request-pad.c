/*
                               uridecodebin
                                    │
                    ┌───────────────┴───────────────┐
                    │                               │
               video/x-raw                    audio/x-raw
                    │                               │
                    ▼                               ▼
             video_input_queue                  audio_queue
                    │                               │
                    ▼                               ▼
                   tee                         audioconvert
                    │                               │
          ┌─────────┴─────────┐                     ▼
          │                   │                audioresample
          │                   │                     │
   REQUEST PAD #1      REQUEST PAD #2                ▼
      src_0               src_1                autoaudiosink
          │                   │
          ▼                   ▼
   display_queue       analysis_queue
          │                   │
          ▼                   ▼
    videoconvert          fakesink
          │
          ▼
   autovideosink

*/
#include <gst/gst.h>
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

    /*
     * Dynamic decoder source.
     */
    GstElement *source;


    /*
     * ============================================================
     * VIDEO INPUT
     *
     * uridecodebin
     *      |
     *      v
     * video_input_queue
     *      |
     *      v
     * tee
     * ============================================================
     */

    GstElement *video_input_queue;

    GstElement *video_tee;


    /*
     * ============================================================
     * VIDEO DISPLAY BRANCH
     *
     * tee request pad
     *      |
     *      v
     * display_queue
     *      |
     *      v
     * videoconvert
     *      |
     *      v
     * autovideosink
     * ============================================================
     */

    GstElement *display_queue;

    GstElement *video_convert;

    GstElement *video_sink;


    /*
     * ============================================================
     * SECOND VIDEO BRANCH
     *
     * tee request pad
     *      |
     *      v
     * analysis_queue
     *      |
     *      v
     * fakesink
     * ============================================================
     */

    GstElement *analysis_queue;

    GstElement *analysis_sink;


    /*
     * ============================================================
     * AUDIO
     * ============================================================
     */

    GstElement *audio_queue;

    GstElement *audio_convert;

    GstElement *audio_resample;

    GstElement *audio_sink;


    /*
     * ============================================================
     * REQUEST PADS
     *
     * Application owns references to these pads
     * until cleanup.
     * ============================================================
     */

    GstPad *tee_display_pad;

    GstPad *tee_analysis_pad;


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
 * DECLARATIONS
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
    const gchar *branch_name);


static gboolean
request_and_link_tee_pad(
    GstElement *tee,
    GstElement *queue,
    GstPad **out_tee_pad,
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
        "Current state      : %s\n",
        gst_element_state_get_name(
            app->current_state));


    g_print(
        "Desired state      : %s\n",
        gst_element_state_get_name(
            app->desired_state));


    g_print(
        "Video linked       : %s\n",
        app->video_linked ?
            "yes" :
            "no");


    g_print(
        "Audio linked       : %s\n",
        app->audio_linked ?
            "yes" :
            "no");


    /*
     * Request Pad names.
     */
    g_print(
        "Tee display pad    : %s\n",
        app->tee_display_pad ?
            GST_OBJECT_NAME(
                app->tee_display_pad) :
            "none");


    g_print(
        "Tee analysis pad   : %s\n",
        app->tee_analysis_pad ?
            GST_OBJECT_NAME(
                app->tee_analysis_pad) :
            "none");


    if (have_position)
    {
        g_print(
            "Position           : %"
            GST_TIME_FORMAT
            "\n",
            GST_TIME_ARGS(
                position));
    }
    else
    {
        g_print(
            "Position           : unknown\n");
    }


    if (app->duration !=
        GST_CLOCK_TIME_NONE)
    {
        g_print(
            "Duration           : %"
            GST_TIME_FORMAT
            "\n",
            GST_TIME_ARGS(
                app->duration));
    }
    else
    {
        g_print(
            "Duration           : unknown\n");
    }


    g_print(
        "===================================\n\n");
}


/*
 * ================================================================
 * REQUEST STATE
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
            "[APP] State request failed\n");

        return FALSE;
    }


    app->desired_state =
        state;


    return TRUE;
}


/*
 * ================================================================
 * DYNAMIC PAD LINK
 *
 * Used for:
 *
 * uridecodebin dynamic VIDEO pad
 *              |
 *              v
 * video_input_queue:sink
 *
 * uridecodebin dynamic AUDIO pad
 *              |
 *              v
 * audio_queue:sink
 * ================================================================
 */

static gboolean
link_dynamic_pad(
    GstPad *new_pad,
    GstElement *target_element,
    const gchar *branch_name)
{
    GstPad *sink_pad =
        NULL;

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
            "[%s] Target sink already linked\n",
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
            "[%s] Dynamic pad link failed: %s\n",
            branch_name,
            gst_pad_link_get_name(
                link_ret));

        goto cleanup;
    }


    g_print(
        "[%s] Dynamic LINK SUCCESS: %s -> %s:sink\n",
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


/*
 * ================================================================
 * REQUEST + LINK ONE TEE PAD
 *
 * This is the CORE of Lesson 10.
 *
 *
 * tee
 *  |
 *  | gst_element_request_pad_simple()
 *  |
 *  v
 * tee:src_%u
 *  |
 *  | gst_pad_link()
 *  |
 *  v
 * queue:sink
 *
 *
 * out_tee_pad stores the requested pad
 * so we can RELEASE it at cleanup.
 * ================================================================
 */

static gboolean
request_and_link_tee_pad(
    GstElement *tee,
    GstElement *queue,
    GstPad **out_tee_pad,
    const gchar *branch_name)
{
    GstPad *tee_src_pad =
        NULL;

    GstPad *queue_sink_pad =
        NULL;

    GstPadLinkReturn link_ret;

    gboolean result =
        FALSE;


    /*
     * ------------------------------------------------------------
     * 1. REQUEST A NEW SRC PAD FROM TEE
     *
     * Template:
     *
     *     src_%u
     *
     * GStreamer might create:
     *
     *     src_0
     *
     * then next request:
     *
     *     src_1
     * ------------------------------------------------------------
     */

    tee_src_pad =
        gst_element_request_pad_simple(
            tee,
            "src_%u");


    if (tee_src_pad == NULL)
    {
        g_printerr(
            "[TEE][%s] Cannot request tee src pad\n",
            branch_name);

        return FALSE;
    }


    g_print(
        "[TEE][%s] Requested pad: %s\n",
        branch_name,
        GST_OBJECT_NAME(
            tee_src_pad));


    /*
     * ------------------------------------------------------------
     * 2. GET QUEUE STATIC SINK
     * ------------------------------------------------------------
     */

    queue_sink_pad =
        gst_element_get_static_pad(
            queue,
            "sink");


    if (queue_sink_pad == NULL)
    {
        g_printerr(
            "[TEE][%s] Cannot get %s:sink\n",
            branch_name,
            GST_OBJECT_NAME(queue));

        goto cleanup_failure;
    }


    /*
     * ------------------------------------------------------------
     * 3. LINK
     *
     * tee requested SRC
     *          |
     *          v
     * queue static SINK
     * ------------------------------------------------------------
     */

    link_ret =
        gst_pad_link(
            tee_src_pad,
            queue_sink_pad);


    if (link_ret !=
        GST_PAD_LINK_OK)
    {
        g_printerr(
            "[TEE][%s] Cannot link %s -> %s:sink: %s\n",
            branch_name,
            GST_OBJECT_NAME(
                tee_src_pad),
            GST_OBJECT_NAME(
                queue),
            gst_pad_link_get_name(
                link_ret));

        goto cleanup_failure;
    }


    g_print(
        "[TEE][%s] LINK SUCCESS: %s -> %s:sink\n",
        branch_name,
        GST_OBJECT_NAME(
            tee_src_pad),
        GST_OBJECT_NAME(
            queue));


    /*
     * Application keeps the requested pad reference
     * until cleanup.
     */
    *out_tee_pad =
        tee_src_pad;


    result =
        TRUE;


    goto cleanup;


cleanup_failure:

    /*
     * We requested this pad from tee,
     * but failed to use it.
     *
     * Tell tee that we no longer need it.
     */
    gst_element_release_request_pad(
        tee,
        tee_src_pad);


    /*
     * release_request_pad() does NOT replace
     * our gst_object_unref().
     */
    gst_object_unref(
        tee_src_pad);


cleanup:

    if (queue_sink_pad != NULL)
    {
        gst_object_unref(
            queue_sink_pad);
    }


    return result;
}


/*
 * ================================================================
 * URIDECODEBIN PAD ROUTER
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

    GstCaps *caps =
        NULL;

    const GstStructure *structure =
        NULL;

    const gchar *media_type =
        NULL;

    gchar *caps_string =
        NULL;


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
        caps_string ?
            caps_string :
            "(null)");


    g_free(
        caps_string);


    if (gst_caps_is_any(caps) ||
        gst_caps_is_empty(caps) ||
        gst_caps_get_size(caps) == 0)
    {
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
                "[VIDEO] Resolution: %dx%d\n",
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
                "[VIDEO] FPS: %d/%d\n",
                fps_n,
                fps_d);
        }


        if (app->video_linked)
        {
            g_print(
                "[VIDEO] Already linked. Ignore.\n");

            goto cleanup;
        }


        /*
         * IMPORTANT:
         *
         * uridecodebin VIDEO pad
         *      |
         *      v
         * video_input_queue
         *      |
         *      v
         * tee
         */
        if (link_dynamic_pad(
                new_pad,
                app->video_input_queue,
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
                "[AUDIO] Already linked. Ignore.\n");

            goto cleanup;
        }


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


    /*
     * Subtitle / other stream.
     */
    g_print(
        "[ROUTER] Ignore stream: %s\n",
        media_type);


cleanup:

    gst_caps_unref(
        caps);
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
    case GST_MESSAGE_ERROR:
    {
        GError *error =
            NULL;

        gchar *debug_info =
            NULL;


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


    case GST_MESSAGE_WARNING:
    {
        GError *warning =
            NULL;

        gchar *debug_info =
            NULL;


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


/*
 * ================================================================
 * STDIN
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


/*
 * ================================================================
 * MAIN
 * ================================================================
 */

int
main(int argc, char *argv[])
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
            "tee-player");


    if (app.pipeline == NULL)
    {
        ret =
            -1;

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
     * 5. VIDEO INPUT + TEE
     *
     * uridecodebin
     *      |
     *      v
     * video-input-queue
     *      |
     *      v
     * video-tee
     * ------------------------------------------------------------
     */

    app.video_input_queue =
        gst_element_factory_make(
            "queue",
            "video-input-queue");


    app.video_tee =
        gst_element_factory_make(
            "tee",
            "video-tee");


    /*
     * ------------------------------------------------------------
     * 6. DISPLAY BRANCH
     * ------------------------------------------------------------
     */

    app.display_queue =
        gst_element_factory_make(
            "queue",
            "display-queue");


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
     * 7. ANALYSIS BRANCH
     * ------------------------------------------------------------
     */

    app.analysis_queue =
        gst_element_factory_make(
            "queue",
            "analysis-queue");


    app.analysis_sink =
        gst_element_factory_make(
            "fakesink",
            "analysis-sink");


    /*
     * ------------------------------------------------------------
     * 8. AUDIO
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
     * 9. CHECK ELEMENTS
     * ------------------------------------------------------------
     */

    if (app.source == NULL ||
        app.video_input_queue == NULL ||
        app.video_tee == NULL ||
        app.display_queue == NULL ||
        app.video_convert == NULL ||
        app.video_sink == NULL ||
        app.analysis_queue == NULL ||
        app.analysis_sink == NULL ||
        app.audio_queue == NULL ||
        app.audio_convert == NULL ||
        app.audio_resample == NULL ||
        app.audio_sink == NULL)
    {
        g_printerr(
            "[APP] Cannot create all elements\n");


        /*
         * Nothing has been added to pipeline yet,
         * so application owns every created element.
         */

        if (app.source)
            gst_object_unref(app.source);

        if (app.video_input_queue)
            gst_object_unref(app.video_input_queue);

        if (app.video_tee)
            gst_object_unref(app.video_tee);

        if (app.display_queue)
            gst_object_unref(app.display_queue);

        if (app.video_convert)
            gst_object_unref(app.video_convert);

        if (app.video_sink)
            gst_object_unref(app.video_sink);

        if (app.analysis_queue)
            gst_object_unref(app.analysis_queue);

        if (app.analysis_sink)
            gst_object_unref(app.analysis_sink);

        if (app.audio_queue)
            gst_object_unref(app.audio_queue);

        if (app.audio_convert)
            gst_object_unref(app.audio_convert);

        if (app.audio_resample)
            gst_object_unref(app.audio_resample);

        if (app.audio_sink)
            gst_object_unref(app.audio_sink);


        ret =
            -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 10. SOURCE URI
     * ------------------------------------------------------------
     */

    g_object_set(
        app.source,
        "uri",
        uri,
        NULL);


    /*
     * fakesink does not need to synchronize
     * against the playback clock for this lesson.
     */
    g_object_set(
        app.analysis_sink,
        "sync",
        FALSE,
        NULL);


    /*
     * ------------------------------------------------------------
     * 11. ADD ALL ELEMENTS
     * ------------------------------------------------------------
     */

    gst_bin_add_many(
        GST_BIN(app.pipeline),

        app.source,

        app.video_input_queue,
        app.video_tee,

        app.display_queue,
        app.video_convert,
        app.video_sink,

        app.analysis_queue,
        app.analysis_sink,

        app.audio_queue,
        app.audio_convert,
        app.audio_resample,
        app.audio_sink,

        NULL);


    /*
     * ------------------------------------------------------------
     * 12. STATIC VIDEO INPUT
     *
     * video_input_queue -> tee
     *
     * tee:sink is an ALWAYS pad,
     * so normal element linking works.
     * ------------------------------------------------------------
     */

    if (!gst_element_link(
            app.video_input_queue,
            app.video_tee))
    {
        g_printerr(
            "[APP] Cannot link video input queue -> tee\n");

        ret =
            -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 13. STATIC DISPLAY BRANCH
     *
     * display_queue
     *      |
     *      v
     * videoconvert
     *      |
     *      v
     * autovideosink
     *
     * tee is NOT linked here yet.
     * ------------------------------------------------------------
     */

    if (!gst_element_link_many(
            app.display_queue,
            app.video_convert,
            app.video_sink,
            NULL))
    {
        g_printerr(
            "[APP] Cannot build display branch\n");

        ret =
            -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 14. STATIC ANALYSIS BRANCH
     * ------------------------------------------------------------
     */

    if (!gst_element_link(
            app.analysis_queue,
            app.analysis_sink))
    {
        g_printerr(
            "[APP] Cannot build analysis branch\n");

        ret =
            -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 15. STATIC AUDIO BRANCH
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
            "[APP] Cannot build audio branch\n");

        ret =
            -1;

        goto cleanup;
    }


    /*
     * ============================================================
     * 16. REQUEST TEE PAD #1
     *
     * tee:src_0
     *      |
     *      v
     * display_queue:sink
     * ============================================================
     */

    if (!request_and_link_tee_pad(
            app.video_tee,
            app.display_queue,
            &app.tee_display_pad,
            "DISPLAY"))
    {
        ret =
            -1;

        goto cleanup;
    }


    /*
     * ============================================================
     * 17. REQUEST TEE PAD #2
     *
     * tee:src_1
     *      |
     *      v
     * analysis_queue:sink
     * ============================================================
     */

    if (!request_and_link_tee_pad(
            app.video_tee,
            app.analysis_queue,
            &app.tee_analysis_pad,
            "ANALYSIS"))
    {
        ret =
            -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 18. DYNAMIC URIDECODEBIN CALLBACK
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
     * 19. BUS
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
        ret =
            -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 20. STDIN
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
     * 21. PLAY
     *
     * Request pads have already been created
     * while pipeline is still in NULL state.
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

        ret =
            -1;

        goto cleanup;
    }


    g_print(
        "[APP] URI: %s\n",
        uri);


    print_help();


    /*
     * ------------------------------------------------------------
     * 22. MAIN LOOP
     * ------------------------------------------------------------
     */

    g_main_loop_run(
        app.loop);


cleanup:

    /*
     * ------------------------------------------------------------
     * 23. REMOVE GLIB SOURCES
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
     * 24. GO TO NULL
     *
     * Request/release operations are safest while
     * pipeline is NULL/READY for this lesson.
     * ------------------------------------------------------------
     */

    if (app.pipeline != NULL)
    {
        gst_element_set_state(
            app.pipeline,
            GST_STATE_NULL);
    }


    /*
     * ============================================================
     * 25. RELEASE REQUEST PADS
     *
     * Important:
     *
     * release_request_pad()
     *      !=
     * gst_object_unref()
     *
     * We need BOTH.
     * ============================================================
     */

    if (app.video_tee != NULL &&
        app.tee_display_pad != NULL)
    {
        g_print(
            "[TEE] Release pad: %s\n",
            GST_OBJECT_NAME(
                app.tee_display_pad));


        gst_element_release_request_pad(
            app.video_tee,
            app.tee_display_pad);


        gst_object_unref(
            app.tee_display_pad);


        app.tee_display_pad =
            NULL;
    }


    if (app.video_tee != NULL &&
        app.tee_analysis_pad != NULL)
    {
        g_print(
            "[TEE] Release pad: %s\n",
            GST_OBJECT_NAME(
                app.tee_analysis_pad));


        gst_element_release_request_pad(
            app.video_tee,
            app.tee_analysis_pad);


        gst_object_unref(
            app.tee_analysis_pad);


        app.tee_analysis_pad =
            NULL;
    }


    /*
     * ------------------------------------------------------------
     * 26. RELEASE PIPELINE
     * ------------------------------------------------------------
     */

    if (app.pipeline != NULL)
    {
        gst_object_unref(
            app.pipeline);


        app.pipeline =
            NULL;
    }


    /*
     * ------------------------------------------------------------
     * 27. MAIN LOOP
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