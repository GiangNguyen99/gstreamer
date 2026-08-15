
/*
uridecodebin
      │
      ├── video/x-raw ──► videoconvert ──► autovideosink
      │
      └── audio/x-raw ──► IGNORE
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

    GstElement *source;
    GstElement *convert;
    GstElement *sink;

    GMainLoop *loop;

    GstState current_state;
    GstState desired_state;

    gboolean video_linked;

    guint bus_watch_id;
    guint stdin_watch_id;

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

static gboolean
request_state(
    AppData *app,
    GstState state);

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
        "  i    Show status\n"
        "  h    Help\n"
        "  q    Quit\n\n");
}


/* ================================================================
 * STATUS
 * ================================================================
 */

static void
print_status(
    AppData *app)
{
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
        "===================================\n\n");
}


/* ================================================================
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


/* ================================================================
 * DYNAMIC PAD CALLBACK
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

    GstPad *convert_sink_pad = NULL;

    GstCaps *caps = NULL;

    const GstStructure *structure = NULL;

    const gchar *media_type = NULL;

    gchar *caps_string = NULL;

    GstPadLinkReturn link_ret;


    /*
     * Một callback có thể được gọi nhiều lần:
     *
     *   video/x-raw
     *   audio/x-raw
     *   ...
     */
    g_print(
        "\n[PAD-ADDED] element=%s pad=%s\n",
        GST_OBJECT_NAME(src),
        GST_OBJECT_NAME(new_pad));


    /*
     * ------------------------------------------------------------
     * 1. GET CAPS OF NEW PAD
     * ------------------------------------------------------------
     */

    caps =
        gst_pad_get_current_caps(
            new_pad);


    /*
     * Thường decodebin pad mới đã có current caps.
     *
     * Nhưng fallback sang query nếu cần.
     */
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
            "[PAD-ADDED] Cannot get caps\n");

        return;
    }


    /*
     * Debug caps.
     */
    caps_string =
        gst_caps_to_string(
            caps);

    g_print(
        "[PAD-ADDED] Caps: %s\n",
        caps_string ?
            caps_string :
            "(null)");

    g_free(
        caps_string);


    /*
     * ANY / EMPTY không cho ta một media type
     * cụ thể để kiểm tra.
     */
    if (gst_caps_is_any(caps))
    {
        g_print(
            "[PAD-ADDED] Caps = ANY, ignoring\n");

        gst_caps_unref(
            caps);

        return;
    }


    if (gst_caps_is_empty(caps))
    {
        g_print(
            "[PAD-ADDED] Caps = EMPTY, ignoring\n");

        gst_caps_unref(
            caps);

        return;
    }


    /*
     * ------------------------------------------------------------
     * 2. GET GstStructure FROM GstCaps
     * ------------------------------------------------------------
     *
     * GstCaps
     *   |
     *   +-- GstStructure[0]
     *          |
     *          +-- name = "video/x-raw"
     *          +-- width
     *          +-- height
     *          +-- format
     *          +-- framerate
     */

    structure =
        gst_caps_get_structure(
            caps,
            0);


    if (structure == NULL)
    {
        g_printerr(
            "[PAD-ADDED] Cannot get GstStructure\n");

        gst_caps_unref(
            caps);

        return;
    }


    /*
     * Ví dụ:
     *
     *     video/x-raw
     *
     * hoặc
     *
     *     audio/x-raw
     */
    media_type =
        gst_structure_get_name(
            structure);


    g_print(
        "[PAD-ADDED] Media type: %s\n",
        media_type);


    /*
     * ------------------------------------------------------------
     * 3. ONLY ACCEPT RAW VIDEO
     * ------------------------------------------------------------
     */

    if (!g_str_has_prefix(
            media_type,
            "video/x-raw"))
    {
        g_print(
            "[PAD-ADDED] Not a raw video pad."
            " Ignore.\n");

        gst_caps_unref(
            caps);

        return;
    }


    /*
     * ------------------------------------------------------------
     * 4. GET STATIC SINK PAD OF videoconvert
     *
     * dynamic:
     *
     *     uridecodebin:new_pad
     *
     * static:
     *
     *     videoconvert:sink
     * ------------------------------------------------------------
     */

    convert_sink_pad =
        gst_element_get_static_pad(
            app->convert,
            "sink");


    if (convert_sink_pad == NULL)
    {
        g_printerr(
            "[PAD-ADDED] Cannot get "
            "videoconvert:sink\n");

        gst_caps_unref(
            caps);

        return;
    }


    /*
     * ------------------------------------------------------------
     * 5. CHECK IF ALREADY LINKED
     *
     * uridecodebin có thể expose nhiều streams.
     * videoconvert:sink chỉ cần video stream đầu tiên
     * trong bài này.
     * ------------------------------------------------------------
     */

    if (gst_pad_is_linked(
            convert_sink_pad))
    {
        g_print(
            "[PAD-ADDED] videoconvert:sink "
            "already linked. Ignore.\n");

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 6. DYNAMIC LINK
     *
     * uridecodebin:new_pad
     *           |
     *           v
     * videoconvert:sink
     * ------------------------------------------------------------
     */

    link_ret =
        gst_pad_link(
            new_pad,
            convert_sink_pad);


    if (GST_PAD_LINK_FAILED(
            link_ret))
    {
        g_printerr(
            "[PAD-ADDED] Link failed: %s\n",
            gst_pad_link_get_name(
                link_ret));

        goto cleanup;
    }


    app->video_linked =
        TRUE;


    g_print(
        "[PAD-ADDED] LINK SUCCESS: "
        "%s:%s -> %s:sink\n",
        GST_OBJECT_NAME(src),
        GST_OBJECT_NAME(new_pad),
        GST_OBJECT_NAME(app->convert));


cleanup:

    gst_object_unref(
        convert_sink_pad);

    gst_caps_unref(
        caps);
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


    case GST_MESSAGE_EOS:
    {
        g_print(
            "\n[APP] EOS\n");

        g_main_loop_quit(
            app->loop);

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


    /*
     * q = quit
     */
    if (g_strcmp0(
            line,
            "q") == 0)
    {
        g_main_loop_quit(
            app->loop);
    }


    /*
     * p = play / pause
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
     * i = information
     */
    else if (g_strcmp0(
                 line,
                 "i") == 0)
    {
        print_status(
            app);
    }


    /*
     * h = help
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


/* ================================================================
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
            "video-player");


    if (app.pipeline == NULL)
    {
        g_printerr(
            "[APP] Cannot create pipeline\n");

        ret = -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 4. CREATE ELEMENTS
     *
     * source = uridecodebin
     *
     * NOTE:
     *
     * source -> convert
     *
     * KHÔNG link ở đây.
     * ------------------------------------------------------------
     */

    app.source =
        gst_element_factory_make(
            "uridecodebin",
            "source");


    app.convert =
        gst_element_factory_make(
            "videoconvert",
            "convert");


    app.sink =
        gst_element_factory_make(
            "autovideosink",
            "video-sink");


    if (app.source == NULL ||
        app.convert == NULL ||
        app.sink == NULL)
    {
        g_printerr(
            "[APP] Cannot create elements\n");

        if (app.source != NULL)
        {
            gst_object_unref(
                app.source);

            app.source = NULL;
        }

        if (app.convert != NULL)
        {
            gst_object_unref(
                app.convert);

            app.convert = NULL;
        }

        if (app.sink != NULL)
        {
            gst_object_unref(
                app.sink);

            app.sink = NULL;
        }


        ret = -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 5. SET URI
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
     * 6. ADD ELEMENTS
     *
     * Tất cả elements đã có mặt trong pipeline
     * TRƯỚC khi chuyển state.
     * ------------------------------------------------------------
     */

    gst_bin_add_many(
        GST_BIN(app.pipeline),

        app.source,
        app.convert,
        app.sink,

        NULL);


    /*
     * ------------------------------------------------------------
     * 7. STATIC LINK
     *
     * videoconvert
     *       |
     *       v
     * autovideosink
     *
     * Đây vẫn là static pads.
     * ------------------------------------------------------------
     */

    if (!gst_element_link(
            app.convert,
            app.sink))
    {
        g_printerr(
            "[APP] Cannot link "
            "videoconvert -> autovideosink\n");

        ret = -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 8. REGISTER DYNAMIC PAD CALLBACK
     *
     * KHÔNG:
     *
     *   gst_element_link(source, convert);
     *
     * MÀ:
     *
     *   chờ "pad-added"
     * ------------------------------------------------------------
     */

    g_signal_connect(
        app.source,
        "pad-added",
        G_CALLBACK(pad_added_cb),
        &app);


    /*
     * ------------------------------------------------------------
     * 9. BUS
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
     * 10. STDIN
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
     * 11. PLAY
     *
     * Đây là lúc uridecodebin bắt đầu:
     *
     * URI
     *  ↓
     * source discovery
     *  ↓
     * typefind
     *  ↓
     * demux
     *  ↓
     * decoder
     *  ↓
     * dynamic pads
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


    print_help();


    /*
     * ------------------------------------------------------------
     * 12. EVENT LOOP
     * ------------------------------------------------------------
     */

    g_main_loop_run(
        app.loop);


cleanup:

    /*
     * ------------------------------------------------------------
     * 13. REMOVE SOURCES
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
     * 14. PIPELINE CLEANUP
     * ------------------------------------------------------------
     */

    if (app.pipeline != NULL)
    {
        gst_element_set_state(
            app.pipeline,
            GST_STATE_NULL);


        gst_object_unref(
            app.pipeline);


        app.pipeline = NULL;
    }


    /*
     * ------------------------------------------------------------
     * 15. MAIN LOOP CLEANUP
     * ------------------------------------------------------------
     */

    if (app.loop != NULL)
    {
        g_main_loop_unref(
            app.loop);

        app.loop = NULL;
    }


    g_print(
        "[APP] Cleanup complete\n");


    return ret;
}