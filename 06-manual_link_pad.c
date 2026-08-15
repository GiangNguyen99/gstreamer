/*
 * ================================================================
 * player6.c
 *
 * Lesson 6:
 *
 *   STATIC PAD + CAPS
 *
 *   videotestsrc
 *        |
 *      src pad
 *        |
 *        v
 *      sink pad
 *   videoconvert
 *      src pad
 *        |
 *        v
 *      sink pad
 *   autovideosink
 *
 * New concepts:
 *
 *   GstPad
 *   GstCaps
 *
 *   gst_element_get_static_pad()
 *   gst_pad_link()
 *   gst_pad_is_linked()
 *
 *   gst_pad_get_current_caps()
 *   gst_pad_query_caps()
 *
 *   gst_caps_to_string()
 *
 * ================================================================
 */


/*
 * <gst/gst.h>
 *
 * Types:
 *   GstElement
 *   GstBus
 *   GstMessage
 *   GstState
 *   GstStateChangeReturn
 *   GstPad
 *   GstPadLinkReturn
 *   GstCaps
 *
 * Initialization:
 *   gst_init()
 *
 * Pipeline / elements:
 *   gst_pipeline_new()
 *   gst_element_factory_make()
 *   gst_bin_add_many()
 *
 * Pad:
 *   gst_element_get_static_pad()
 *   gst_pad_link()
 *   gst_pad_is_linked()
 *   gst_pad_link_get_name()
 *
 * Caps:
 *   gst_pad_get_current_caps()
 *   gst_pad_query_caps()
 *   gst_caps_to_string()
 *   gst_caps_unref()
 *
 * State:
 *   gst_element_set_state()
 *   gst_element_state_get_name()
 *
 * Bus:
 *   gst_element_get_bus()
 *   gst_bus_add_watch()
 *
 * Message:
 *   gst_message_parse_error()
 *   gst_message_parse_state_changed()
 *
 * Object:
 *   gst_object_unref()
 *
 * Macros:
 *   GST_BIN()
 *
 *   GST_OBJECT()
 *   GST_OBJECT_NAME()
 *
 *   GST_MESSAGE_TYPE()
 *   GST_MESSAGE_SRC()
 *
 *   GST_PAD_LINK_FAILED()
 *
 * Messages:
 *   GST_MESSAGE_ERROR
 *   GST_MESSAGE_EOS
 *   GST_MESSAGE_STATE_CHANGED
 *
 * States:
 *   GST_STATE_NULL
 *   GST_STATE_PAUSED
 *   GST_STATE_PLAYING
 *   GST_STATE_VOID_PENDING
 *   GST_STATE_CHANGE_FAILURE
 */
#include <gst/gst.h>


/*
 * <glib.h>
 *
 * Types:
 *   GMainLoop
 *   gboolean
 *   gpointer
 *   gint
 *   gchar
 *   guint
 *   GError
 *   GIOCondition
 *
 * Main loop:
 *   g_main_loop_new()
 *   g_main_loop_run()
 *   g_main_loop_quit()
 *   g_main_loop_unref()
 *
 * Source:
 *   g_source_remove()
 *
 * String:
 *   g_strcmp0()
 *   g_strstrip()
 *
 * Memory / log:
 *   g_print()
 *   g_printerr()
 *   g_clear_error()
 *   g_free()
 *
 * Macros:
 *   G_SOURCE_CONTINUE
 *
 *   G_IO_IN
 *   G_IO_HUP
 *   G_IO_ERR
 *   G_IO_NVAL
 */
#include <glib.h>


/*
 * <glib-object.h>
 *
 * GObject:
 *   g_object_set()
 */
#include <glib-object.h>


/*
 * <glib-unix.h>
 *
 * Unix / WSL2:
 *   g_unix_fd_add()
 */
#include <glib-unix.h>


/*
 * <stdio.h>
 *
 * C:
 *   fgets()
 *   stdin
 */
#include <stdio.h>


/*
 * <unistd.h>
 *
 * POSIX:
 *   STDIN_FILENO
 */
#include <unistd.h>


#define TEST_NUM_BUFFERS 5


/*
 * ================================================================
 * APPLICATION DATA
 * ================================================================
 */

typedef struct
{
    GstElement *pipeline;

    GstElement *source;
    GstElement *convert;
    GstElement *sink;

    GMainLoop *loop;

    GstState current_state;
    GstState desired_state;

    guint bus_watch_id;
    guint stdin_watch_id;

    /*
     * Chỉ dùng để tránh print negotiated caps
     * nhiều lần khi pipeline quay lại PAUSED.
     */
    gboolean negotiated_caps_printed;

} AppData;


/*
 * ================================================================
 * FUNCTION DECLARATIONS
 * ================================================================
 */

static void print_help(void);

static void print_status(
    AppData *app);

static gboolean request_state(
    AppData *app,
    GstState state);

static gboolean link_static_pads(
    GstElement *src_element,
    const gchar *src_pad_name,
    GstElement *sink_element,
    const gchar *sink_pad_name);

static void print_pad_caps(
    GstElement *element,
    const gchar *pad_name,
    const gchar *label);

static void print_pipeline_caps(
    AppData *app);

static gboolean bus_cb(
    GstBus *bus,
    GstMessage *msg,
    gpointer user_data);

static gboolean stdin_cb(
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
        "  c    Print pad caps\n"
        "  i    Show pipeline state\n"
        "  h    Help\n"
        "  q    Quit\n\n");
}


/*
 * ================================================================
 * PRINT STATUS
 * ================================================================
 */

static void
print_status(
    AppData *app)
{
    g_print(
        "\n========== STATUS ==========\n");

    g_print(
        "Current state : %s\n",
        gst_element_state_get_name(
            app->current_state));

    g_print(
        "Desired state : %s\n",
        gst_element_state_get_name(
            app->desired_state));

    g_print(
        "Pipeline      : %s\n",
        GST_OBJECT_NAME(
            app->pipeline));

    g_print(
        "Source        : %s\n",
        GST_OBJECT_NAME(
            app->source));

    g_print(
        "Convert       : %s\n",
        GST_OBJECT_NAME(
            app->convert));

    g_print(
        "Sink          : %s\n",
        GST_OBJECT_NAME(
            app->sink));

    g_print(
        "============================\n\n");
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
            "[APP] State change failed\n");

        return FALSE;
    }

    app->desired_state =
        state;

    return TRUE;
}


/*
 * ================================================================
 * LINK TWO STATIC PADS
 *
 * Equivalent high level:
 *
 *      gst_element_link(src_element, sink_element);
 *
 * Nhưng bài này ta tự:
 *
 *      1. get src pad
 *      2. get sink pad
 *      3. check
 *      4. gst_pad_link()
 *      5. unref pads
 * ================================================================
 */

static gboolean
link_static_pads(
    GstElement *src_element,
    const gchar *src_pad_name,

    GstElement *sink_element,
    const gchar *sink_pad_name)
{
    GstPad *src_pad = NULL;
    GstPad *sink_pad = NULL;

    GstPadLinkReturn link_ret;

    gboolean result = FALSE;


    /*
     * ------------------------------------------------------------
     * 1. GET SOURCE PAD
     * ------------------------------------------------------------
     */

    src_pad =
        gst_element_get_static_pad(
            src_element,
            src_pad_name);

    if (src_pad == NULL)
    {
        g_printerr(
            "[PAD] Cannot get '%s' pad from '%s'\n",
            src_pad_name,
            GST_OBJECT_NAME(src_element));

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 2. GET SINK PAD
     * ------------------------------------------------------------
     */

    sink_pad =
        gst_element_get_static_pad(
            sink_element,
            sink_pad_name);

    if (sink_pad == NULL)
    {
        g_printerr(
            "[PAD] Cannot get '%s' pad from '%s'\n",
            sink_pad_name,
            GST_OBJECT_NAME(sink_element));

        goto cleanup;
    }


    g_print(
        "[PAD] Link %s:%s -> %s:%s\n",
        GST_OBJECT_NAME(src_element),
        src_pad_name,
        GST_OBJECT_NAME(sink_element),
        sink_pad_name);


    /*
     * ------------------------------------------------------------
     * 3. CHECK IF ALREADY LINKED
     * ------------------------------------------------------------
     */

    if (gst_pad_is_linked(
            src_pad))
    {
        g_printerr(
            "[PAD] Source pad already linked\n");

        goto cleanup;
    }

    if (gst_pad_is_linked(
            sink_pad))
    {
        g_printerr(
            "[PAD] Sink pad already linked\n");

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 4. LINK
     *
     * IMPORTANT:
     *
     *      SRC PAD -> SINK PAD
     * ------------------------------------------------------------
     */

    link_ret =
        gst_pad_link(
            src_pad,
            sink_pad);


    if (GST_PAD_LINK_FAILED(
            link_ret))
    {
        g_printerr(
            "[PAD] Link failed: %s\n",
            gst_pad_link_get_name(
                link_ret));

        goto cleanup;
    }


    g_print(
        "[PAD] Link success: %s\n",
        gst_pad_link_get_name(
            link_ret));


    result = TRUE;


cleanup:

    /*
     * gst_element_get_static_pad()
     * gives us references.
     *
     * Release when done.
     */

    if (src_pad != NULL)
    {
        gst_object_unref(
            src_pad);
    }

    if (sink_pad != NULL)
    {
        gst_object_unref(
            sink_pad);
    }

    return result;
}


/*
 * ================================================================
 * PRINT PAD CAPS
 *
 * Strategy:
 *
 *   1. gst_pad_get_current_caps()
 *
 *       Nếu negotiation đã xảy ra:
 *       -> negotiated CURRENT caps
 *
 *   2. Nếu NULL:
 *
 *       gst_pad_query_caps()
 *
 *       -> currently acceptable / possible caps
 *
 * ================================================================
 */

static void
print_pad_caps(
    GstElement *element,
    const gchar *pad_name,
    const gchar *label)
{
    GstPad *pad = NULL;
    GstCaps *caps = NULL;

    gchar *caps_string = NULL;

    gboolean current_caps = FALSE;


    /*
     * ------------------------------------------------------------
     * GET PAD
     * ------------------------------------------------------------
     */

    pad =
        gst_element_get_static_pad(
            element,
            pad_name);

    if (pad == NULL)
    {
        g_printerr(
            "[CAPS] Cannot get pad %s:%s\n",
            GST_OBJECT_NAME(element),
            pad_name);

        return;
    }


    /*
     * ------------------------------------------------------------
     * TRY NEGOTIATED CAPS
     * ------------------------------------------------------------
     */

    caps =
        gst_pad_get_current_caps(
            pad);

    if (caps != NULL)
    {
        current_caps = TRUE;
    }


    /*
     * ------------------------------------------------------------
     * NOT NEGOTIATED YET
     *
     * Ask which caps this pad can currently accept.
     * ------------------------------------------------------------
     */

    if (caps == NULL)
    {
        caps =
            gst_pad_query_caps(
                pad,
                NULL);
    }


    if (caps == NULL)
    {
        g_print(
            "[CAPS] %-22s : unavailable\n",
            label);

        gst_object_unref(
            pad);

        return;
    }


    /*
     * Convert GstCaps into readable text.
     */
    caps_string =
        gst_caps_to_string(
            caps);


    g_print(
        "[CAPS] %-22s [%s]\n",
        label,
        current_caps ?
            "CURRENT / NEGOTIATED" :
            "QUERY / ACCEPTABLE");

    g_print(
        "       %s\n",
        caps_string ?
            caps_string :
            "(null)");


    /*
     * caps_string belongs to application.
     */
    g_free(
        caps_string);


    /*
     * Caps reference belongs to application.
     */
    gst_caps_unref(
        caps);


    /*
     * Pad reference belongs to application.
     */
    gst_object_unref(
        pad);
}


/*
 * ================================================================
 * PRINT ALL IMPORTANT CAPS
 * ================================================================
 */

static void
print_pipeline_caps(
    AppData *app)
{
    g_print(
        "\n============== PAD CAPS ==============\n");

    print_pad_caps(
        app->source,
        "src",
        "videotestsrc:src");


    print_pad_caps(
        app->convert,
        "sink",
        "videoconvert:sink");


    print_pad_caps(
        app->convert,
        "src",
        "videoconvert:src");


    print_pad_caps(
        app->sink,
        "sink",
        "autovideosink:sink");


    g_print(
        "======================================\n\n");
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


            /*
             * PAUSED là thời điểm rất hữu ích
             * để quan sát negotiated caps.
             *
             * Pipeline non-live đã preroll.
             */
            if (new_state ==
                    GST_STATE_PAUSED &&
                !app->negotiated_caps_printed)
            {
                g_print(
                    "\n[APP] Pipeline reached PAUSED."
                    " Check negotiated caps:\n");

                print_pipeline_caps(
                    app);

                app->negotiated_caps_printed =
                    TRUE;
            }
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
     * p = play/pause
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
     * c = print caps
     */
    else if (g_strcmp0(
                 line,
                 "c") == 0)
    {
        print_pipeline_caps(
            app);
    }


    /*
     * i = status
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

    int ret = 0;


    /*
     * ------------------------------------------------------------
     * 1. INIT GSTREAMER
     * ------------------------------------------------------------
     */

    gst_init(
        &argc,
        &argv);


    /*
     * ------------------------------------------------------------
     * 2. INIT APPLICATION
     * ------------------------------------------------------------
     */

    app.current_state =
        GST_STATE_NULL;

    app.desired_state =
        GST_STATE_PLAYING;

    app.negotiated_caps_printed =
        FALSE;


    /*
     * ------------------------------------------------------------
     * 3. CREATE MAIN LOOP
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
     * 4. CREATE PIPELINE
     * ------------------------------------------------------------
     */

    app.pipeline =
        gst_pipeline_new(
            "video-pipeline");

    if (app.pipeline == NULL)
    {
        g_printerr(
            "[APP] Cannot create pipeline\n");

        ret = -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 5. CREATE ELEMENTS
     * ------------------------------------------------------------
     */

    app.source =
        gst_element_factory_make(
            "videotestsrc",
            "source");

    app.convert =
        gst_element_factory_make(
            "videoconvert",
            "convert");

    app.sink =
        gst_element_factory_make(
            "autovideosink",
            "sink");


    if (app.source == NULL ||
        app.convert == NULL ||
        app.sink == NULL)
    {
        g_printerr(
            "[APP] Cannot create elements\n");

        /*
         * Chưa add vào pipeline:
         * application còn own các element.
         */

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
     * 6. CONFIGURE SOURCE
     * ------------------------------------------------------------
     */

    g_object_set(
        app.source,
        "num-buffers",
        TEST_NUM_BUFFERS,
        NULL);


    /*
     * ------------------------------------------------------------
     * 7. ADD ELEMENTS TO PIPELINE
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
     * 8. PRINT CAPS BEFORE NEGOTIATION
     *
     * Pipeline vẫn ở NULL.
     *
     * gst_pad_get_current_caps()
     * thường chưa có negotiated caps.
     *
     * Function sẽ fallback sang:
     *
     * gst_pad_query_caps()
     * ------------------------------------------------------------
     */

    g_print(
        "\n[APP] CAPS BEFORE PLAYING / NEGOTIATION\n");

    print_pipeline_caps(
        &app);


    /*
     * ------------------------------------------------------------
     * 9. MANUAL PAD LINK
     *
     * videotestsrc:src
     *        |
     *        v
     * videoconvert:sink
     * ------------------------------------------------------------
     */

    if (!link_static_pads(
            app.source,
            "src",

            app.convert,
            "sink"))
    {
        ret = -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 10. MANUAL PAD LINK
     *
     * videoconvert:src
     *        |
     *        v
     * autovideosink:sink
     * ------------------------------------------------------------
     */

    if (!link_static_pads(
            app.convert,
            "src",

            app.sink,
            "sink"))
    {
        ret = -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 11. BUS WATCH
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
     * 12. STDIN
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
     * 13. PLAY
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
     * 14. MAIN LOOP
     * ------------------------------------------------------------
     */

    print_help();

    g_main_loop_run(
        app.loop);


cleanup:

    /*
     * ------------------------------------------------------------
     * 15. REMOVE SOURCES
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
     * 16. STOP + RELEASE PIPELINE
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
     * Child elements đã được add vào pipeline,
     * không unref riêng.
     */


    /*
     * ------------------------------------------------------------
     * 17. RELEASE MAIN LOOP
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