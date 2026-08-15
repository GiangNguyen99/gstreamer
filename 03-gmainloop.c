/*

$ ./03-gmainloop.c

Commands:
  p            Play / Pause
  s <seconds>  Seek
  i            Show playback information
  h            Help
  q            Quit

[STATE] NULL -> READY
[STATE] READY -> PAUSED
[STATE] PAUSED -> PLAYING

[TIMER] 0:00:03 / 0:00:52

p
[APP] Request state -> PAUSED
[STATE] PLAYING -> PAUSED

s 30
[APP] Seek request -> 30.000 seconds
[APP] Seek completed at 0:00:30

p
[APP] Request state -> PLAYING


// #include <gst/gst.h>

// typedef struct
// {
//     /* data */
//     GstElement *pipeline;
//     GMainLoop *loop;

//     /* APP STATE */

// } AppData;

// static gboolean bus_cb(){
//     /* HANDLE GstMessage */

//     return G_SOURCE_CONTINUE;
// }

// static gboolean timer_cb(){

//     /* periodic work */

//     return G_SOURCE_CONTINUE;
// }

// static gboolean input_cb(){
//     /* USER CMD */

//     return G_SOURCE_CONTINUE;

// }

// int main(int argc, char *argv[]){
//     /* 1. gst_init() */
//     gst_init(&argc, &argv);

//     /* 2. CREATE PIPELINE */

//     /* 3. CONFIGURE PIPELINE */

//     /* 4. CREATE GMAINLOOP */

//     /* 5. REGISTER BUS CALLBACK */

//     /* 6. REGISTER OTHER SOURCES */

//     /* 7. SET PLAYING */

//     /* 8. g_main_loop_run() */

//     /* 9. SET NULL PIPELINE */

//     /* 10. CLAENUP */

//     return 0;
// }

// */

#include <gst/gst.h>
#include <glib-unix.h> //g_timeout_add()

#include <stdio.h>
#include <unistd.h>

#define DEFAULT_VIDEO_URI "https://gstreamer.freedesktop.org/data/media/sintel_trailer-480p.webm"
#define POSITION_UPDATE_MS 1000

typedef struct
{
    /* data */
    GstElement *pipeline;
    GMainLoop *loop;

    /* APP STATE */
    GstState current_state;
    GstState target_state;
    gint64 duration;
    gboolean seek_pending;

    guint bus_watch_id;
    guint timer_id;
    guint stdin_watch_id;

} AppData;

static void print_help(void)
{
    g_print("\nCommand:\n"
            " p                 Play / Pause\n"
            " s <seconds>       Seek to absolute position\n"
            " i                 Show position / duration\n"
            " h                 Show help\n"
            " q                 Quit\n\n");
}

/* ================================================================
 * SET PIPELINE STATE
 * ================================================================ */

static gboolean request_state(
    AppData *app,
    GstState state)
{
    GstStateChangeReturn ret;

    g_print(
        "[APP] Request state -> %s\n",
        gst_element_state_get_name(state));

    ret = gst_element_set_state(
        app->pipeline,
        state);

    if (ret == GST_STATE_CHANGE_FAILURE)
    {
        g_printerr(
            "[APP] Failed to set state -> %s\n",
            gst_element_state_get_name(state));

        return FALSE;
    }

    /*
     * Đây là desired state của application.
     *
     * current_state chỉ update khi nhận
     * GST_MESSAGE_STATE_CHANGED.
     */
    app->target_state = state;

    return TRUE;
}

/* ================================================================
 * PRINT CURRENT POSITION
 * ================================================================ */

static void print_position(AppData *app)
{
    gint64 position = GST_CLOCK_TIME_NONE;

    if (!gst_element_query_position(
            app->pipeline,
            GST_FORMAT_TIME,
            &position))
    {
        g_print("[APP] Position unavailable\n");
        return;
    }

    /*
     * Duration được cache.
     *
     * Chỉ query khi:
     *      duration chưa biết
     * hoặc
     *      GST_MESSAGE_DURATION_CHANGED
     *      đã invalidate nó.
     */
    if (app->duration == GST_CLOCK_TIME_NONE)
    {
        if (!gst_element_query_duration(
                app->pipeline,
                GST_FORMAT_TIME,
                &app->duration))
        {
            app->duration = GST_CLOCK_TIME_NONE;
        }
    }

    if (app->duration != GST_CLOCK_TIME_NONE)
    {
        g_print(
            "\n[APP] Position: %" GST_TIME_FORMAT
            " / %" GST_TIME_FORMAT,
            GST_TIME_ARGS(position),
            GST_TIME_ARGS(app->duration));
    }
    else
    {
        g_print(
            "\n[APP] Position: %" GST_TIME_FORMAT,
            GST_TIME_ARGS(position));
    }
    g_print("\n[APP] State      : %s\n", gst_element_state_get_name(app->current_state));
    g_print("[APP] Target     : %s\n", gst_element_state_get_name(app->target_state));
    g_print("[APP] Seeking    : %s\n", app->seek_pending ? "yes\n" : "no\n");
}

/* ================================================================
 * SEEK
 * ================================================================ */

static void seek_to_seconds(AppData *app, gdouble seconds)
{
    gint64 target;

    if (seconds < 0.0)
    {
        g_printerr("[APP] Seek position must be >= 0\n");
        return;
    }

    target = (gint64)(seconds * GST_SECOND);

    /*
     * Nếu biết duration thì không seek vượt duration.
     */
    if (app->duration != GST_CLOCK_TIME_NONE &&
        target > app->duration)
    {
        target = app->duration;
    }

    gboolean ret = gst_element_seek_simple(
        app->pipeline,
        GST_FORMAT_TIME,
        GST_SEEK_FLAG_FLUSH |
            GST_SEEK_FLAG_KEY_UNIT,
        target);

    if (!ret)
    {
        g_printerr("[APP] Seek failed\n");
        return;
    }

    /*
     * Chú ý:
     *
     * TRUE chỉ có nghĩa seek request được xử lý.
     * Không có nghĩa pipeline đã seek xong.
     *
     * Ta chờ GST_MESSAGE_ASYNC_DONE trên bus.
     */
    app->seek_pending = TRUE;

    g_print(
        "[APP] Seek request -> %.3f seconds\n",
        seconds);
}

/* ================================================================
 * BUS CALLBACK
 * ================================================================ */
static gboolean bus_cb(
    GstBus *bus,
    GstMessage *msg,
    gpointer user_data)
{
    AppData *app = (AppData *)user_data;

    /*
     * Chưa sử dụng bus trực tiếp trong callback.
     */
    (void)bus;

    switch (GST_MESSAGE_TYPE(msg))
    {
        /* ------------------------------------------------------------
         * ERROR
         * ------------------------------------------------------------ */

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
            GST_OBJECT_NAME(msg->src),
            error->message);

        g_printerr(
            "[ERROR] Debug: %s\n",
            debug_info ? debug_info : "none");

        g_clear_error(&error);
        g_free(debug_info);

        /*
         * Không terminate flag nữa.
         *
         * Yêu cầu GMainLoop dừng.
         */
        g_main_loop_quit(app->loop);

        break;
    }

        /* ------------------------------------------------------------
         * EOS
         * ------------------------------------------------------------ */

    case GST_MESSAGE_EOS:
    {
        g_print("\n[APP] EOS\n");

        g_main_loop_quit(app->loop);

        break;
    }

        /* ------------------------------------------------------------
         * STATE CHANGED
         * ------------------------------------------------------------ */

    case GST_MESSAGE_STATE_CHANGED:
    {
        /*
         * Chỉ quan tâm state của top-level playbin.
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

            app->current_state = new_state;

            g_print(
                "[STATE] %s -> %s\n",
                gst_element_state_get_name(old_state),
                gst_element_state_get_name(new_state));
        }

        break;
    }

        /* ------------------------------------------------------------
         * DURATION CHANGED
         * ------------------------------------------------------------ */

    case GST_MESSAGE_DURATION_CHANGED:
    {
        /*
         * Cached duration không còn đáng tin.
         *
         * Timer hoặc command "i"
         * sẽ query  lại.
         */
        app->duration = GST_CLOCK_TIME_NONE;

        g_print("[APP] Duration changed\n");

        break;
    }

        /* ------------------------------------------------------------
         * ASYNC DONE
         * ------------------------------------------------------------ */

    case GST_MESSAGE_ASYNC_DONE:
    {
        g_print("[BUS] ASYNC_DONE\n");
        /*
         * ASYNC_DONE cũng xảy ra trong initial preroll.
         *
         * Ta chỉ quan tâm nếu đang chờ seek hoàn tất.
         */
        if (app->seek_pending)
        {
            gint64 position = GST_CLOCK_TIME_NONE;

            app->seek_pending = FALSE;

            if (gst_element_query_position(
                    app->pipeline,
                    GST_FORMAT_TIME,
                    &position))
            {
                g_print(
                    "[APP] Seek completed at %" GST_TIME_FORMAT
                    "\n",
                    GST_TIME_ARGS(position));
            }
            else
            {
                g_print(
                    "[APP] Seek completed, "
                    "position unavailable\n");
            }
        }

        break;
    }

    default:
        break;
    }

    /*
     * TRUE:
     * giữ bus watch hoạt động.
     *
     * FALSE:
     * remove bus watch khỏi GMainLoop.
     */
    return G_SOURCE_CONTINUE;
}

/* ================================================================
 * TIMER CALLBACK
 * ================================================================ */

static gboolean position_timer_cb(gpointer user_data)
{
    AppData *app = (AppData *)user_data;

    /*
     * Timer chạy liên tục.
     * Chỉ print khi pipeline đang PLAYING.
     */
    if (app->current_state == GST_STATE_PLAYING)
    {
        gint64 position = GST_CLOCK_TIME_NONE;

        if (gst_element_query_position(
                app->pipeline,
                GST_FORMAT_TIME,
                &position))
        {
            if (app->duration == GST_CLOCK_TIME_NONE)
            {
                gst_element_query_duration(
                    app->pipeline,
                    GST_FORMAT_TIME,
                    &app->duration);
            }

            if (app->duration != GST_CLOCK_TIME_NONE)
            {
                g_print(
                    "\r[TIMER] %" GST_TIME_FORMAT
                    " / %" GST_TIME_FORMAT,
                    GST_TIME_ARGS(position),
                    GST_TIME_ARGS(app->duration));
            }
        }
    }

    /*
     * TRUE:
     * hãy gọi callback này lần nữa ở timer tiếp theo.
     */
    return G_SOURCE_CONTINUE;
}

/* ================================================================
 * STDIN CALLBACK
 * ================================================================ */

static gboolean stdin_cb(
    gint fd,
    GIOCondition condition,
    gpointer user_data)
{
    AppData *app = (AppData *)user_data;

    char line[128];

    (void)fd;

    /*
     * stdin bị đóng hoặc lỗi.
     */
    if (condition &
        (G_IO_HUP | G_IO_ERR | G_IO_NVAL))
    {
        g_print("[APP] stdin closed\n");

        g_main_loop_quit(app->loop);

        return G_SOURCE_CONTINUE;
    }

    if (!(condition & G_IO_IN))
    {
        return G_SOURCE_CONTINUE;
    }

    /*
     * Vì terminal mặc định canonical mode,
     * callback thường được gọi sau khi user nhấn Enter.
     */
    if (fgets(line, sizeof(line), stdin) == NULL)
    {
        g_main_loop_quit(app->loop);

        return G_SOURCE_CONTINUE;
    }

    /*
     * Remove newline / surrounding spaces.
     */
    g_strstrip(line);

    if (line[0] == '\0')
    {
        return G_SOURCE_CONTINUE;
    }

    /* ------------------------------------------------------------
     * q = QUIT
     * ------------------------------------------------------------ */

    if (g_strcmp0(line, "q") == 0)
    {
        g_print("[APP] Quit requested\n");

        g_main_loop_quit(app->loop);
    }

    /* ------------------------------------------------------------
     * p = PLAY / PAUSE
     * ------------------------------------------------------------ */

    else if (g_strcmp0(line, "p") == 0)
    {
        GstState new_state;

        /*
         * Toggle dựa trên target_state,
         * không dựa trên current_state.
         *
         * Vì state transition có thể asynchronous.
         */
        if (app->target_state ==
            GST_STATE_PLAYING)
        {
            new_state = GST_STATE_PAUSED;
        }
        else
        {
            new_state = GST_STATE_PLAYING;
        }

        if (!request_state(app, new_state))
        {
            g_main_loop_quit(app->loop);
        }
    }

    /* ------------------------------------------------------------
     * i = INFORMATION
     * ------------------------------------------------------------ */

    else if (g_strcmp0(line, "i") == 0)
    {
        print_position(app);
    }

    /* ------------------------------------------------------------
     * r = REVERSE
     * ------------------------------------------------------------ */

    else if (g_strcmp0(line, "r") == 0)
    {
        seek_to_seconds(app, 0);
    }

    /* ------------------------------------------------------------
     * h = HELP
     * ------------------------------------------------------------ */

    else if (g_strcmp0(line, "h") == 0)
    {
        print_help();
    }

    /* ------------------------------------------------------------
     * s <seconds> = SEEK
     * ------------------------------------------------------------ */

    else if (
        line[0] == 's' &&
        g_ascii_isspace(line[1]))
    {
        const gchar *arg;
        gchar *endptr = NULL;

        gdouble seconds;

        arg = line + 1;

        /*
         * Skip spaces:
         *
         * "s     30"
         *  ^
         */
        while (*arg &&
               g_ascii_isspace(*arg))
        {
            arg++;
        }

        seconds = g_ascii_strtod(
            arg,
            &endptr);

        /*
         * Không parse được number.
         */
        if (endptr == arg)
        {
            g_printerr(
                "[APP] Invalid seek command\n");

            return G_SOURCE_CONTINUE;
        }

        /*
         * Skip trailing spaces.
         */
        while (*endptr &&
               g_ascii_isspace(*endptr))
        {
            endptr++;
        }

        /*
         * Ví dụ:
         *
         * s 30abc
         *
         * không hợp lệ.
         */
        if (*endptr != '\0')
        {
            g_printerr(
                "[APP] Invalid seek value\n");

            return G_SOURCE_CONTINUE;
        }

        seek_to_seconds(
            app,
            seconds);
    }

    else
    {
        g_printerr(
            "[APP] Unknown command: %s\n",
            line);

        print_help();
    }

    return G_SOURCE_CONTINUE;
}

int main(int argc, char *argv[])
{
    AppData app = {0};
    GstBus *bus = NULL;
    GstStateChangeReturn state_ret;

    const gchar *uri;
    int ret = 0;

    /* 1. INIT APP () */
    g_print("1. INIT GSTREAMER\n");
    gst_init(&argc, &argv);

    if (argc >= 2)
    {
        /* code */
        uri = argv[1];
    }
    else
    {
        /* code */
        uri = DEFAULT_VIDEO_URI;
    }

    app.current_state = GST_STATE_NULL;
    app.duration = GST_CLOCK_TIME_NONE;
    app.target_state = GST_STATE_PLAYING;
    app.seek_pending = FALSE;

    /* 2. CREATE GMAINLOOP (GMainLoop object) */
    g_print("2. CREATE GMAINLOOP\n");
    app.loop = g_main_loop_new(NULL, FALSE);
    if (app.loop == NULL)
    {
        g_printerr(
            "[APP] Failed to create GMainLoop\n");

        return -1;
    }

    /* 3. CREATE PLAYBIN */

    g_print("3. CREATE PLAYBIN\n");

    app.pipeline = gst_element_factory_make("playbin", "playbin");

    if (app.pipeline == NULL)
    {
        g_printerr(
            "[APP] Failed to create playbin\n");

        g_main_loop_unref(app.loop);

        return -1;
    }

    /* 4. CONFIGURE PIPELINE */
    g_print("4. SET URI\n");

    g_print(
        "[APP] URI: %s\n",
        uri);

    g_object_set(
        app.pipeline,
        "uri", uri,
        NULL);

    /* 5. REGISTER BUS CALLBACK */
    g_print("5. REGISTER BUS WATCH\n");
    bus = gst_element_get_bus(
        app.pipeline);

    app.bus_watch_id = gst_bus_add_watch(bus, bus_cb, &app);

    /*
     * gst_bus_add_watch() giữ reference riêng
     * tới bus nên application không cần giữ
     * reference của gst_element_get_bus().
     */
    gst_object_unref(bus);
    bus = NULL;
    if (app.bus_watch_id == 0)
    {
        g_printerr(
            "[APP] Failed to add bus watch\n");

        ret = -1;
        goto cleanup;
    }
    /* 6. REGISTER OTHER SOURCES */
    g_print("6. REGISTER POSITION TIMER\n");

    app.timer_id = g_timeout_add(POSITION_UPDATE_MS,
                                 position_timer_cb,
                                 &app);

    g_print("7. REGISTER STDIN WATCH\n");
    app.stdin_watch_id =
        g_unix_fd_add(
            STDIN_FILENO,
            G_IO_IN |
                G_IO_HUP |
                G_IO_ERR,
            stdin_cb,
            &app);
    /* 8. SET PLAYING */
    g_print("8. START PLAYBACK\n");

    state_ret = gst_element_set_state(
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

    /* 9. g_main_loop_run() */
    print_help();

    g_print("9. RUN GMAINLOOP\n");
    g_main_loop_run(app.loop);

    /*
     * Execution quay trở lại đây sau:
     *
     *     g_main_loop_quit()
     */
    g_print("\n10. GMAINLOOP STOPPED\n");

    /* 10. CLAENUP */
cleanup:

    /* ------------------------------------------------------------
     * REMOVE SOURCES
     * ------------------------------------------------------------ */

    if (app.stdin_watch_id != 0)
    {
        g_source_remove(
            app.stdin_watch_id);
    }

    if (app.timer_id != 0)
    {
        g_source_remove(
            app.timer_id);
    }

    if (app.bus_watch_id != 0)
    {
        g_source_remove(
            app.bus_watch_id);
    }
    /* ------------------------------------------------------------
     * STOP PIPELINE
     * ------------------------------------------------------------ */
    if (app.pipeline != NULL)
    {
        gst_element_set_state(
            app.pipeline,
            GST_STATE_NULL);

        gst_object_unref(
            app.pipeline);
    }

    /* ------------------------------------------------------------
     * RELEASE MAIN LOOP
     * ------------------------------------------------------------ */

    if (app.loop != NULL)
    {
        g_main_loop_unref(
            app.loop);
    }

    g_print("11. CLEANUP DONE\n");

    return 0;
}