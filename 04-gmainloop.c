/*
 * ================================================================
 * player4.c
 *
 * Lesson 4:
 *   - GMainLoop event-driven architecture
 *   - User desired state vs effective pipeline state
 *   - Network BUFFERING
 *   - Live stream detection
 *   - CLOCK_LOST recovery
 *   - WARNING handling
 *   - Seek + ASYNC_DONE
 * ================================================================
//  */
//                  USER
//                   │
//                   ▼
//            desired_state
//           PLAYING / PAUSED
//                   │
//                   ▼
//          ┌─────────────────┐
//          │ Playback Policy │
//          └─────────────────┘
//             │           │
//       buffering?       live?
//             │           │
//             └─────┬─────┘
//                   ▼
//           effective_state
//                   │
//                   ▼
//             GStreamer
//                   │
//                   ▼
//            current_state

/*
 * <gst/gst.h>
 *
 * GStreamer types:
 *   GstElement
 *   GstBus
 *   GstMessage
 *   GstState
 *   GstStateChangeReturn
 *
 * Core APIs:
 *   gst_init()
 *   gst_element_factory_make()
 *   gst_element_set_state()
 *   gst_element_query_position()
 *   gst_element_query_duration()
 *   gst_element_seek_simple()
 *
 * Bus APIs:
 *   gst_element_get_bus()
 *   gst_bus_add_watch()
 *
 * Message APIs:
 *   gst_message_parse_error()
 *   gst_message_parse_warning()
 *   gst_message_parse_buffering()
 *   gst_message_parse_state_changed()
 *
 * Object APIs:
 *   gst_object_unref()
 *
 * State macros / enums:
 *   GST_STATE_NULL
 *   GST_STATE_PAUSED
 *   GST_STATE_PLAYING
 *
 *   GST_STATE_CHANGE_FAILURE
 *   GST_STATE_CHANGE_NO_PREROLL
 *
 * Message macros:
 *   GST_MESSAGE_TYPE()
 *   GST_MESSAGE_SRC()
 *
 *   GST_MESSAGE_ERROR
 *   GST_MESSAGE_WARNING
 *   GST_MESSAGE_EOS
 *   GST_MESSAGE_STATE_CHANGED
 *   GST_MESSAGE_DURATION_CHANGED
 *   GST_MESSAGE_ASYNC_DONE
 *   GST_MESSAGE_BUFFERING
 *   GST_MESSAGE_CLOCK_LOST
 *
 * Object macros:
 *   GST_OBJECT()
 *   GST_OBJECT_NAME()
 *
 * Time / seek:
 *   GST_FORMAT_TIME
 *   GST_SECOND
 *   GST_CLOCK_TIME_NONE
 *   GST_TIME_FORMAT
 *   GST_TIME_ARGS()
 *
 *   GST_SEEK_FLAG_FLUSH
 *   GST_SEEK_FLAG_KEY_UNIT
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
 *   gint64
 *   gdouble
 *   gchar
 *   guint
 *   GError
 *
 * Main-loop APIs:
 *   g_main_loop_new()
 *   g_main_loop_run()
 *   g_main_loop_quit()
 *   g_main_loop_unref()
 *
 * Source APIs:
 *   g_timeout_add()
 *   g_source_remove()
 *
 * String APIs:
 *   g_strcmp0()
 *   g_strstrip()
 *   g_ascii_isspace()
 *   g_ascii_strtod()
 *
 * Logging / memory:
 *   g_print()
 *   g_printerr()
 *   g_clear_error()
 *   g_free()
 *
 * Macros:
 *   G_SOURCE_CONTINUE
 *   G_IO_IN
 *   G_IO_HUP
 *   G_IO_ERR
 *   G_IO_NVAL
 */
#include <glib.h>

/*
 * <glib-object.h>
 *
 * GObject API:
 *   g_object_set()
 */
#include <glib-object.h>

/*
 * <glib-unix.h>
 *
 * Unix/WSL2 API:
 *   g_unix_fd_add()
 */
#include <glib-unix.h>

/*
 * <stdio.h>
 *
 * C standard I/O:
 *   fgets()
 *   stdin
 */
#include <stdio.h>

/*
 * <unistd.h>
 *
 * POSIX macro:
 *   STDIN_FILENO
 */
#include <unistd.h>

#define DEFAULT_VIDEO_URI \
    "https://gstreamer.freedesktop.org/data/media/sintel_trailer-480p.webm"

#define POSITION_UPDATE_MS 1000

/*
 * ================================================================
 * APPLICATION STATE
 * ================================================================
 */

typedef struct
{
    GstElement *pipeline;
    GMainLoop *loop;

    /*
     * current_state
     *
     * State mà pipeline đã thực sự đạt tới,
     * cập nhật từ GST_MESSAGE_STATE_CHANGED.
     */
    GstState current_state;

    /*
     * desired_state
     *
     * User muốn gì?
     *
     * Ví dụ:
     *      PLAYING
     *
     * Dù đang buffering thì giá trị này vẫn PLAYING.
     */
    GstState desired_state;

    /*
     * effective_state
     *
     * State application thực sự request tới GStreamer
     * sau khi áp dụng playback policy.
     *
     * Ví dụ:
     *
     * desired_state   = PLAYING
     * buffering       = TRUE
     *
     * effective_state = PAUSED
     */
    GstState effective_state;

    /*
     * TRUE nếu pipeline được xác định là live.
     */
    gboolean is_live;

    /*
     * Network buffering state.
     */
    gboolean buffering;
    gint buffering_percent;

    /*
     * Duration cache.
     */
    gint64 duration;

    /*
     * TRUE sau khi gửi seek request
     * và đang chờ ASYNC_DONE.
     */
    gboolean seek_pending;

    /*
     * GSource IDs để cleanup.
     */
    guint bus_watch_id;
    guint timer_id;
    guint stdin_watch_id;

    gint64 buffering_start_us;
    gint64 total_buffering_us;
} AppData;

/*
 * ================================================================
 * FUNCTION DECLARATIONS
 * ================================================================
 */

static void print_help(void);

static void print_status(AppData *app);

static GstStateChangeReturn
set_pipeline_state(
    AppData *app,
    GstState state,
    const gchar *reason);

static gboolean
apply_playback_policy(
    AppData *app,
    const gchar *reason);

static void
seek_to_seconds(
    AppData *app,
    gdouble seconds);

static gboolean
position_timer_cb(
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

static void print_help(void)
{
    g_print(
        "\nCommands:\n"
        "  p            Toggle PLAY / PAUSE\n"
        "  s <seconds>  Seek absolute position\n"
        "  r            Seek to beginning\n"
        "  i            Show player status\n"
        "  h            Show help\n"
        "  q            Quit\n\n");
}

/*
 * ================================================================
 * LOW LEVEL STATE REQUEST
 *
 * Đây là function DUY NHẤT thực sự gọi
 * gst_element_set_state() cho normal playback policy.
 * ================================================================
 */

static GstStateChangeReturn
set_pipeline_state(
    AppData *app,
    GstState state,
    const gchar *reason)
{
    GstStateChangeReturn ret;

    g_print(
        "[STATE REQUEST] -> %-7s  reason=%s\n",
        gst_element_state_get_name(state),
        reason ? reason : "none");

    ret = gst_element_set_state(
        app->pipeline,
        state);

    if (ret == GST_STATE_CHANGE_FAILURE)
    {
        g_printerr(
            "[APP] Failed to request state %s\n",
            gst_element_state_get_name(state));

        return ret;
    }

    /*
     * Đây là state mà app vừa yêu cầu GStreamer.
     *
     * Không có nghĩa pipeline đã thực sự đạt tới state đó.
     */
    app->effective_state = state;

    /*
     * Live source detection.
     *
     * Live source không preroll như normal non-live source.
     */
    if (ret == GST_STATE_CHANGE_NO_PREROLL)
    {
        if (!app->is_live)
        {
            app->is_live = TRUE;

            g_print(
                "[APP] Live pipeline detected "
                "(NO_PREROLL)\n");
        }
    }

    return ret;
}

/*
 * ================================================================
 * PLAYBACK POLICY
 *
 * Đây là phần quan trọng nhất của Bài 4.
 * ================================================================
 */

static gboolean
apply_playback_policy(
    AppData *app,
    const gchar *reason)
{
    GstState state;

    /*
     * User muốn PAUSED:
     *
     * không cần suy nghĩ thêm.
     */
    if (app->desired_state == GST_STATE_PAUSED)
    {
        state = GST_STATE_PAUSED;
    }

    /*
     * User muốn PLAYING nhưng non-live stream
     * đang BUFFERING:
     *
     * giữ pipeline PAUSED.
     */
    else if (
        app->desired_state == GST_STATE_PLAYING &&
        app->buffering &&
        !app->is_live)
    {
        state = GST_STATE_PAUSED;
    }

    /*
     * Không có condition cản playback.
     */
    else
    {
        state = app->desired_state;
    }

    if (set_pipeline_state(
            app,
            state,
            reason) == GST_STATE_CHANGE_FAILURE)
    {
        return FALSE;
    }

    return TRUE;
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

    have_position =
        gst_element_query_position(
            app->pipeline,
            GST_FORMAT_TIME,
            &position);

    /*
     * Query duration nếu cache invalid.
     */
    if (app->duration == GST_CLOCK_TIME_NONE)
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

    g_print("\n========== PLAYER STATUS ==========\n");

    g_print(
        "Current state   : %s\n",
        gst_element_state_get_name(
            app->current_state));

    g_print(
        "Desired state   : %s\n",
        gst_element_state_get_name(
            app->desired_state));

    g_print(
        "Effective state : %s\n",
        gst_element_state_get_name(
            app->effective_state));

    g_print(
        "Live stream     : %s\n",
        app->is_live ? "yes" : "no");

    g_print(
        "Buffering       : %s\n",
        app->buffering ? "yes" : "no");

    g_print(
        "Buffer percent  : %d%%\n",
        app->buffering_percent);

    g_print(
        "Seek pending    : %s\n",
        app->seek_pending ? "yes" : "no");

    if (have_position)
    {
        g_print(
            "Position        : %" GST_TIME_FORMAT
            "\n",
            GST_TIME_ARGS(position));
    }
    else
    {
        g_print(
            "Position        : unknown\n");
    }

    if (app->duration != GST_CLOCK_TIME_NONE)
    {
        g_print(
            "Duration        : %" GST_TIME_FORMAT
            "\n",
            GST_TIME_ARGS(app->duration));
    }
    else
    {
        g_print(
            "Duration        : unknown\n");
    }

    g_print("===================================\n\n");
}

/*
 * ================================================================
 * SEEK
 * ================================================================
 */

static void
seek_to_seconds(
    AppData *app,
    gdouble seconds)
{
    gint64 target;
    gboolean ret;

    if (seconds < 0.0)
    {
        g_printerr(
            "[APP] Seek position must be >= 0\n");

        return;
    }

    target =
        (gint64)(seconds * GST_SECOND);

    /*
     * Clamp target nếu duration đã biết.
     */
    if (app->duration != GST_CLOCK_TIME_NONE &&
        target > app->duration)
    {
        target = app->duration;
    }

    ret = gst_element_seek_simple(
        app->pipeline,
        GST_FORMAT_TIME,
        GST_SEEK_FLAG_FLUSH |
            GST_SEEK_FLAG_KEY_UNIT,
        target);

    if (!ret)
    {
        g_printerr(
            "[APP] Seek request failed\n");

        return;
    }

    app->seek_pending = TRUE;

    g_print(
        "[APP] Seek requested -> %.3f sec\n",
        seconds);
}

/*
 * ================================================================
 * POSITION TIMER
 * ================================================================
 */

static gboolean
position_timer_cb(
    gpointer user_data)
{
    AppData *app =
        (AppData *)user_data;

    gint64 position =
        GST_CLOCK_TIME_NONE;

    /*
     * Không cần spam position khi pipeline không PLAYING.
     */
    if (app->current_state != GST_STATE_PLAYING)
    {
        return G_SOURCE_CONTINUE;
    }

    if (!gst_element_query_position(
            app->pipeline,
            GST_FORMAT_TIME,
            &position))
    {
        return G_SOURCE_CONTINUE;
    }

    if (app->duration == GST_CLOCK_TIME_NONE)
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

    if (app->duration != GST_CLOCK_TIME_NONE)
    {
        g_print(
            "[TIMER] %" GST_TIME_FORMAT
            " / %" GST_TIME_FORMAT
            "\n",
            GST_TIME_ARGS(position),
            GST_TIME_ARGS(app->duration));
    }
    else
    {
        g_print(
            "[TIMER] %" GST_TIME_FORMAT
            "\n",
            GST_TIME_ARGS(position));
    }

    return G_SOURCE_CONTINUE;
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
            GST_OBJECT_NAME(msg->src),
            error->message);

        g_printerr(
            "[ERROR] Debug: %s\n",
            debug_info ? debug_info : "none");

        g_clear_error(&error);
        g_free(debug_info);

        g_main_loop_quit(
            app->loop);

        break;
    }

        /*
         * ------------------------------------------------------------
         * WARNING
         *
         * Khác ERROR:
         *
         * WARNING không mặc định terminate playback.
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
            GST_OBJECT_NAME(msg->src),
            warning ? warning->message : "unknown warning");

        g_printerr(
            "[WARNING] Debug: %s\n",
            debug_info ? debug_info : "none");

        g_clear_error(&warning);
        g_free(debug_info);

        /*
         * Không quit.
         */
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
            "\n[APP] End of stream\n");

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
         * Chỉ quan tâm top-level playbin.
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
                "[STATE] %s -> %s",
                gst_element_state_get_name(
                    old_state),
                gst_element_state_get_name(
                    new_state));

            if (pending_state !=
                GST_STATE_VOID_PENDING)
            {
                g_print(
                    "  pending=%s",
                    gst_element_state_get_name(
                        pending_state));
            }

            g_print("\n");
        }

        break;
    }

        /*
         * ------------------------------------------------------------
         * DURATION CHANGED
         * ------------------------------------------------------------
         */

    case GST_MESSAGE_DURATION_CHANGED:
    {
        app->duration =
            GST_CLOCK_TIME_NONE;

        g_print(
            "[APP] Duration changed\n");

        break;
    }

        /*
         * ------------------------------------------------------------
         * BUFFERING
         *
         * Đây là phần chính của Bài 4.
         * ------------------------------------------------------------
         */

    case GST_MESSAGE_BUFFERING:
    {
        gint percent = 0;
        gboolean old_buffering;

        gst_message_parse_buffering(
            msg,
            &percent);

        app->buffering_percent =
            percent;

        g_print(
            "[BUFFERING] source=%s percent=%d%%\n",
            GST_OBJECT_NAME(GST_MESSAGE_SRC(msg)),
            percent);

        /*
         * Live pipeline:
         *
         * vẫn có thể nhận BUFFERING message,
         * nhưng không dùng nó để PAUSE/PLAY.
         */
        if (app->is_live)
        {
            break;
        }

        old_buffering =
            app->buffering;

        /*
         * < 100 : đang buffering
         * 100   : buffering complete
         */
        app->buffering =
            (percent < 100);

        /*
         * FALSE -> TRUE:
         * một buffering cycle mới bắt đầu.
         */
        if (!old_buffering &&
            app->buffering)
        {
            app->buffering_start_us =
                g_get_monotonic_time();

            g_print(
                "[BUFFERING] started\n");
        }
        /*
         * TRUE -> FALSE:
         * buffering cycle vừa hoàn tất.
         */
        else if (old_buffering &&
                 !app->buffering)
        {
            gint64 now_us;
            gint64 elapsed_us;

            now_us =
                g_get_monotonic_time();

            elapsed_us =
                now_us -
                app->buffering_start_us;

            app->total_buffering_us +=
                elapsed_us;

            g_print(
                "[BUFFERING] completed in %.3f sec\n",
                elapsed_us / 1000000.0);

            g_print(
                "[BUFFERING] total = %.3f sec\n",
                app->total_buffering_us /
                    1000000.0);

            app->buffering_start_us = 0;
        }

        /*
         * Chỉ apply state policy khi
         * buffering status thực sự chuyển đổi.
         *
         * Ví dụ:
         *
         * 10 -> 20 -> 30
         *
         * đều đang buffering,
         * không cần set PAUSED lại liên tục.
         */
        if (old_buffering !=
            app->buffering)
        {
            if (app->buffering)
            {
                if (!apply_playback_policy(
                        app,
                        "buffering started"))
                {
                    g_main_loop_quit(
                        app->loop);
                }
            }
            else
            {
                if (!apply_playback_policy(
                        app,
                        "buffering completed"))
                {
                    g_main_loop_quit(
                        app->loop);
                }
            }
        }

        break;
    }

        /*
         * ------------------------------------------------------------
         * CLOCK LOST
         * ------------------------------------------------------------
         */

    case GST_MESSAGE_CLOCK_LOST:
    {
        g_print(
            "[CLOCK] Clock lost\n");

        /*
         * Nếu user hiện không muốn PLAYING,
         * không cần force playback.
         *
         * Khi user PLAY lại, pipeline sẽ
         * thực hiện state transition và
         * chọn clock mới.
         */
        if (app->desired_state !=
            GST_STATE_PLAYING)
        {
            g_print(
                "[CLOCK] Desired state is not PLAYING; "
                "recovery deferred\n");

            break;
        }

        /*
         * Non-live đang buffering:
         *
         * Playback policy đang giữ PAUSED.
         *
         * Không được force PLAYING chỉ để
         * recover clock, vì như vậy phá
         * buffering policy.
         *
         * Khi buffering complete,
         * PAUSED -> PLAYING sẽ chọn clock mới.
         */
        if (app->buffering &&
            !app->is_live)
        {
            g_print(
                "[CLOCK] Recovery deferred "
                "until buffering completes\n");

            break;
        }

        /*
         * Recovery chuẩn:
         *
         * PLAYING -> PAUSED -> PLAYING
         *
         * để pipeline chọn clock mới.
         */
        g_print(
            "[CLOCK] Re-selecting pipeline clock\n");

        if (gst_element_set_state(
                app->pipeline,
                GST_STATE_PAUSED) == GST_STATE_CHANGE_FAILURE)
        {
            g_printerr(
                "[CLOCK] Failed to enter PAUSED\n");

            g_main_loop_quit(
                app->loop);

            break;
        }

        if (gst_element_set_state(
                app->pipeline,
                GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
        {
            g_printerr(
                "[CLOCK] Failed to return PLAYING\n");

            g_main_loop_quit(
                app->loop);

            break;
        }

        app->effective_state =
            GST_STATE_PLAYING;

        break;
    }

        /*
         * ------------------------------------------------------------
         * ASYNC DONE
         * ------------------------------------------------------------
         */

    case GST_MESSAGE_ASYNC_DONE:
    {
        /*
         * ASYNC_DONE không chỉ dành cho seek.
         */
        if (app->seek_pending)
        {
            gint64 position =
                GST_CLOCK_TIME_NONE;

            app->seek_pending =
                FALSE;

            if (gst_element_query_position(
                    app->pipeline,
                    GST_FORMAT_TIME,
                    &position))
            {
                g_print(
                    "[SEEK] Completed at %" GST_TIME_FORMAT
                    "\n",
                    GST_TIME_ARGS(position));
            }
            else
            {
                g_print(
                    "[SEEK] Completed; "
                    "position unavailable\n");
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

    /*
     * Terminal closed/error.
     */
    if (condition &
        (G_IO_HUP |
         G_IO_ERR |
         G_IO_NVAL))
    {
        g_print(
            "[APP] stdin closed\n");

        g_main_loop_quit(
            app->loop);

        return G_SOURCE_CONTINUE;
    }

    if (!(condition & G_IO_IN))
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

    g_strstrip(line);

    if (line[0] == '\0')
    {
        return G_SOURCE_CONTINUE;
    }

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
            "[APP] Quit requested\n");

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
        /*
         * Chú ý:
         *
         * Toggle DESIRED state,
         * không toggle current_state.
         */
        if (app->desired_state ==
            GST_STATE_PLAYING)
        {
            app->desired_state =
                GST_STATE_PAUSED;
        }
        else
        {
            app->desired_state =
                GST_STATE_PLAYING;
        }

        g_print(
            "[USER] Desired state -> %s\n",
            gst_element_state_get_name(
                app->desired_state));

        if (!apply_playback_policy(
                app,
                "user command"))
        {
            g_main_loop_quit(
                app->loop);
        }
    }

    /*
     * ------------------------------------------------------------
     * i = STATUS
     * ------------------------------------------------------------
     */

    else if (g_strcmp0(
                 line,
                 "i") == 0)
    {
        print_status(app);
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

    /*
     * ------------------------------------------------------------
     * r = RESTART
     * ------------------------------------------------------------
     */

    else if (g_strcmp0(
                 line,
                 "r") == 0)
    {
        seek_to_seconds(
            app,
            0.0);
    }

    /*
     * ------------------------------------------------------------
     * s <seconds>
     * ------------------------------------------------------------
     */

    else if (
        line[0] == 's' &&
        g_ascii_isspace(line[1]))
    {
        const gchar *arg;
        gchar *endptr = NULL;

        gdouble seconds;

        arg = line + 1;

        while (*arg &&
               g_ascii_isspace(*arg))
        {
            arg++;
        }

        seconds =
            g_ascii_strtod(
                arg,
                &endptr);

        if (endptr == arg)
        {
            g_printerr(
                "[APP] Invalid seek command\n");

            return G_SOURCE_CONTINUE;
        }

        while (*endptr &&
               g_ascii_isspace(*endptr))
        {
            endptr++;
        }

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

    const gchar *uri;

    int ret = 0;

    /*
     * ------------------------------------------------------------
     * 1. INIT GSTREAMER
     * ------------------------------------------------------------
     */

    gst_init(&argc, &argv);

    if (argc >= 2)
    {
        uri = argv[1];
    }
    else
    {
        uri = DEFAULT_VIDEO_URI;
    }

    /*
     * ------------------------------------------------------------
     * 2. INIT APP DATA
     * ------------------------------------------------------------
     */

    app.duration = GST_CLOCK_TIME_NONE;

    app.current_state = GST_STATE_NULL;

    app.desired_state =
        GST_STATE_PLAYING;

    app.effective_state =
        GST_STATE_NULL;

    app.is_live = FALSE;

    app.buffering = FALSE;

    app.buffering_percent = 100;

    app.seek_pending = FALSE;

    /*
     * ------------------------------------------------------------
     * 3. CREATE MAIN LOOP
     * ------------------------------------------------------------
     */

    app.loop = g_main_loop_new(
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
     * 4. CREATE PLAYBIN
     * ------------------------------------------------------------
     */

    app.pipeline =
        gst_element_factory_make(
            "playbin",
            "player");

    if (app.pipeline == NULL)
    {
        g_printerr(
            "[APP] Failed to create playbin\n");

        g_main_loop_unref(
            app.loop);

        return -1;
    }

    /*
     * ------------------------------------------------------------
     * 5. SET URI
     * ------------------------------------------------------------
     */

    g_object_set(
        app.pipeline,
        "uri",
        uri,
        NULL);

    g_print(
        "[APP] URI: %s\n",
        uri);

    /*
     * ------------------------------------------------------------
     * 6. BUS WATCH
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

    gst_object_unref(bus);

    bus = NULL;

    if (app.bus_watch_id == 0)
    {
        g_printerr(
            "[APP] Failed to create bus watch\n");

        ret = -1;

        goto cleanup;
    }

    /*
     * ------------------------------------------------------------
     * 7. POSITION TIMER
     * ------------------------------------------------------------
     */

    app.timer_id =
        g_timeout_add(
            POSITION_UPDATE_MS,
            position_timer_cb,
            &app);

    /*
     * ------------------------------------------------------------
     * 8. STDIN WATCH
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
     * 9. INITIAL PLAYBACK POLICY
     * ------------------------------------------------------------
     */

    state_ret =
        set_pipeline_state(
            &app,
            app.desired_state,
            "startup");

    if (state_ret ==
        GST_STATE_CHANGE_FAILURE)
    {
        ret = -1;

        goto cleanup;
    }

    /*
     * ------------------------------------------------------------
     * 10. MAIN LOOP
     * ------------------------------------------------------------
     */

    print_help();

    g_main_loop_run(
        app.loop);

cleanup:

    /*
     * ------------------------------------------------------------
     * 11. REMOVE EVENT SOURCES
     * ------------------------------------------------------------
     */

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

    /*
     * ------------------------------------------------------------
     * 12. STOP PIPELINE
     * ------------------------------------------------------------
     */

    if (app.pipeline != NULL)
    {
        gst_element_set_state(
            app.pipeline,
            GST_STATE_NULL);

        gst_object_unref(
            app.pipeline);
    }

    /*
     * ------------------------------------------------------------
     * 13. RELEASE MAIN LOOP
     * ------------------------------------------------------------
     */

    if (app.loop != NULL)
    {
        g_main_loop_unref(
            app.loop);
    }

    g_print(
        "[APP] Cleanup complete\n");

    return ret;
}