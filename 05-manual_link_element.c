/*
 * ================================================================
 * player5.c
 *
 * Lesson 5:
 *
 *   MANUAL STATIC PIPELINE
 *
 *   videotestsrc
 *        |
 *        v
 *   videoconvert
 *        |
 *        v
 *   autovideosink
 *
 * New concepts:
 *   - GstPipeline
 *   - GstBin
 *   - create elements manually
 *   - add elements to pipeline
 *   - link elements
 *   - parent/child ownership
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
 *
 * Core:
 *   gst_init()
 *
 * Pipeline:
 *   gst_pipeline_new()
 *
 * Element creation:
 *   gst_element_factory_make()
 *
 * Bin:
 *   gst_bin_add_many()
 *
 * Element linking:
 *   gst_element_link_many()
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
 *   GST_OBJECT()
 *   GST_OBJECT_NAME()
 *
 *   GST_MESSAGE_TYPE()
 *   GST_MESSAGE_SRC()
 *
 * Message types:
 *   GST_MESSAGE_ERROR
 *   GST_MESSAGE_EOS
 *   GST_MESSAGE_STATE_CHANGED
 *
 * States:
 *   GST_STATE_NULL
 *   GST_STATE_PAUSED
 *   GST_STATE_PLAYING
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
 * Sources:
 *   g_source_remove()
 *
 * String:
 *   g_strcmp0()
 *   g_strstrip()
 *
 * Logging / memory:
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
 * C standard:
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


/*
 * Số buffer videotestsrc sẽ tạo.
 *
 * Khi num-buffers > 0,
 * videotestsrc sẽ tạo hữu hạn buffer rồi EOS.
 */
#define TEST_NUM_BUFFERS 1800


/*
 * ================================================================
 * APPLICATION DATA
 * ================================================================
 */

typedef struct
{
    /*
     * Top-level container.
     */
    GstElement *pipeline;

    /*
     * Child elements.
     *
     * Sau khi add vào pipeline,
     * pipeline là parent/owner của chúng.
     */
    GstElement *source;
    GstElement *convert;
    GstElement *sink;

    GMainLoop *loop;

    GstState current_state;
    GstState desired_state;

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
print_status(AppData *app);

static gboolean
request_state(
    AppData *app,
    GstState state);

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
        "  i    Show pipeline status\n"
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
    g_print(
        "\n========== PIPELINE STATUS ==========\n");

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
        "=====================================\n\n");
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
        gst_element_state_get_name(state));

    ret =
        gst_element_set_state(
            app->pipeline,
            state);

    if (ret ==
        GST_STATE_CHANGE_FAILURE)
    {
        g_printerr(
            "[APP] Failed to change state\n");

        return FALSE;
    }

    app->desired_state =
        state;

    return TRUE;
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
            "\n[ERROR] Source: %s\n",
            GST_OBJECT_NAME(
                GST_MESSAGE_SRC(msg)));

        g_printerr(
            "[ERROR] Message: %s\n",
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
            "\n[APP] EOS received\n");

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
        /*
         * Child elements cũng gửi
         * STATE_CHANGED.
         *
         * Bài này chỉ log top-level pipeline.
         */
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
                "[STATE] Pipeline: %s -> %s",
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


    /*
     * stdin error / closed.
     */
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
     * q = QUIT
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
     * p = PLAY / PAUSE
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
     * i = INFORMATION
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
     * h = HELP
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
     * 2. INIT APPLICATION STATE
     * ------------------------------------------------------------
     */

    app.current_state =
        GST_STATE_NULL;

    app.desired_state =
        GST_STATE_PLAYING;


    /*
     * ------------------------------------------------------------
     * 3. CREATE GMAINLOOP
     * ------------------------------------------------------------
     */

    app.loop =
        g_main_loop_new(
            NULL,
            FALSE);

    if (app.loop == NULL)
    {
        g_printerr(
            "[APP] Failed to create GMainLoop\n");

        return -1;
    }


    /*
     * ------------------------------------------------------------
     * 4. CREATE EMPTY PIPELINE
     * ------------------------------------------------------------
     */

    app.pipeline =
        gst_pipeline_new(
            "video-pipeline");

    if (app.pipeline == NULL)
    {
        g_printerr(
            "[APP] Failed to create pipeline\n");

        ret = -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 5. CREATE ELEMENTS
     *
     * videotestsrc
     *      |
     *      v
     * videoconvert
     *      |
     *      v
     * autovideosink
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
            "video-sink");


    /*
     * Kiểm tra TẤT CẢ element.
     */
    if (app.source == NULL ||
        app.convert == NULL ||
        app.sink == NULL)
    {
        g_printerr(
            "[APP] Failed to create one or more elements\n");

        /*
         * Chưa add vào pipeline,
         * nên những element đã tạo thành công
         * vẫn cần unref riêng.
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
     * 6. SET ELEMENT PROPERTIES
     * ------------------------------------------------------------
     *
     * videotestsrc mặc định tạo buffer vô hạn.
     *
     * num-buffers != 0:
     * tạo hữu hạn buffer rồi gửi EOS.
     */

    g_object_set(
        app.source,
        "num-buffers",
        TEST_NUM_BUFFERS,
        NULL);


    /*
     * ------------------------------------------------------------
     * 7. ADD ELEMENTS TO PIPELINE
     *
     * Trước:
     *
     *   source       convert        sink
     *     O             O             O
     *
     * Sau:
     *
     *   video-pipeline
     *   ┌───────────────────────────┐
     *   │ source  convert  sink     │
     *   └───────────────────────────┘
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
     * 8. LINK ELEMENTS
     *
     * source
     *    |
     *    v
     * convert
     *    |
     *    v
     * sink
     * ------------------------------------------------------------
     */

    if (!gst_element_link_many(
            app.source,
            app.convert,
            app.sink,
            NULL))
    {
        g_printerr(
            "[APP] Failed to link elements\n");

        ret = -1;

        goto cleanup;
    }


    g_print(
        "[APP] Pipeline built successfully:\n"
        "      videotestsrc"
        " -> videoconvert"
        " -> autovideosink\n");


    /*
     * ------------------------------------------------------------
     * 9. BUS WATCH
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
            "[APP] Failed to add bus watch\n");

        ret = -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 10. STDIN WATCH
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
     * 11. START PIPELINE
     *
     * Chỉ set state cho TOP-LEVEL pipeline.
     * Pipeline sẽ propagate state xuống children.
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
            "[APP] Failed to start pipeline\n");

        ret = -1;

        goto cleanup;
    }


    /*
     * ------------------------------------------------------------
     * 12. RUN APPLICATION
     * ------------------------------------------------------------
     */

    print_help();

    g_main_loop_run(
        app.loop);


cleanup:

    /*
     * ------------------------------------------------------------
     * 13. REMOVE EVENT SOURCES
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
     * 14. STOP + RELEASE PIPELINE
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
     * source / convert / sink KHÔNG unref riêng
     * nếu chúng đã được add thành công vào pipeline.
     *
     * Pipeline đã own chúng.
     */


    /*
     * ------------------------------------------------------------
     * 15. RELEASE MAIN LOOP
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