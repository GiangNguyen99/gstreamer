/*
while loop
   │
   ├─ wait <= 200ms for bus message
   │
   ├─ handle message
   │
   ├─ query position        ← MỖI vòng
   │      │
   │      └─ "\r" overwrite cùng một dòng
   │
   ├─ check reached 5s
   │
   └─ loop again
*/
#include <gst/gst.h>
#include <stdio.h>
#define DEFAULT_VIDEO_URI "https://gstreamer.freedesktop.org/data/media/sintel_trailer-480p.webm"

int main(int argc, char *argv[])
{
    GstElement *pipeline = NULL;
    GstBus *bus = NULL;
    GstMessage *msg = NULL;
    GstStateChangeReturn state_ret;

    const gchar *uri = NULL;

    gboolean terminate = FALSE;
    gboolean seek_done = FALSE;

    gint64 duration = GST_CLOCK_TIME_NONE;
    gint64 position = GST_CLOCK_TIME_NONE;
    /*  1 INIT GSTREAMER  */
    g_print("1. INIT GSTREAMER");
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

    /*  2 CREATE ELEMENTS   */

    g_print("\n2. CREATE ELEMENTS");
    pipeline = gst_element_factory_make("playbin", "playbin");

    if (pipeline == NULL)
    {
        /* code */
        g_printerr("FAILED TO CREATE ELEMENT\n");
        return -1;
    }

    /*  3 SET PROPERTIES FOR ELEMENTS */
    g_print("\n3. SET PROPERTIES FOR ELEMENTS");
    g_print("\n[APP] URI: %s", uri);
    g_object_set(pipeline, "uri", uri, NULL);

    /*  4 START PLAYBACK    */
    g_print("\n4. START PLAYBACK");
    state_ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
    if (state_ret == GST_STATE_CHANGE_FAILURE)
    {
        /* code */
        g_printerr("[APP] Failed to set pipeline to PLAYING state\n");
        gst_object_unref(pipeline);
        return -1;
    }

    /*  5 GET PIPELINE BUS    */
    g_print("\n5. GET PIPELINE BUS");
    bus = gst_element_get_bus(pipeline);

    /*  6 APP LOOP */
    g_print("\n6. APP LOOP");

    while (!terminate)
    {
        /* code */
        /*
         * Wait tối đa 200 ms.
         *
         * Khác bài 1:
         *
         * GST_CLOCK_TIME_NONE
         *      -> block vô hạn
         *
         * 200 * GST_MSECOND
         *      -> tối đa 200 ms rồi return
         */
        msg = gst_bus_timed_pop_filtered(bus, 200 * GST_MSECOND, GST_MESSAGE_ERROR | GST_MESSAGE_EOS | GST_MESSAGE_STATE_CHANGED | GST_MESSAGE_DURATION_CHANGED);
        /*  7 HANDLE MESSAGE    */
        // g_print("7. HANDLE MESSAGE\n");
        if (msg != NULL)
        {
            /* code */
            switch (GST_MESSAGE_TYPE(msg))
            {
            case GST_MESSAGE_ERROR:
            { /* code */
                GError *error = NULL;
                gchar *debug_info = NULL;
                gst_message_parse_error(msg, &error, &debug_info);
                g_printerr("[APP] Error from %s: %s\n", GST_OBJECT_NAME(msg->src), error->message);
                g_printerr("[APP] Debug infor: %s\n", debug_info ? debug_info : "none");
                g_clear_error(&error);
                g_free(debug_info);
                terminate = TRUE;
                break;
            }
            case GST_MESSAGE_EOS:
                /* code */
                g_print("\n[APP] End of stream");
                terminate = TRUE;

                break;
            case GST_MESSAGE_STATE_CHANGED:
                /* code */
                if (GST_MESSAGE_SRC(msg) == GST_OBJECT(pipeline))
                {
                    /* code */
                    GstState old_state;
                    GstState new_state;
                    GstState pending_state;
                    gst_message_parse_state_changed(msg, &old_state, &new_state, &pending_state);
                    g_print("\n[APP] Pipeline state: %s -> %s", gst_element_state_get_name(old_state), gst_element_state_get_name(new_state));
                }

                break;
            case GST_MESSAGE_DURATION_CHANGED:
                /* code */
                g_print("\n[APP] Duration changed");
                duration = GST_CLOCK_TIME_NONE;

                break;
            default:
                g_printerr("\n[APP] Unsupported behavior");
                break;
            }
            gst_message_unref(msg);
            msg = NULL;
        }
        if (terminate)
        {
            /* code */
            continue;
        }

        /*  8 QUERY CURRENT POSITION    */
        // g_print("8. QUERY CURRENT POSITION\n");
        if (gst_element_query_position(pipeline, GST_FORMAT_TIME, &position))
        {
            /* code */
            /*
            DURATION CHỈ QUERY KHI
            1. DONT KNOW
            2. DURATION CHANGED
            */
            if (duration == GST_CLOCK_TIME_NONE)
            {
                /* code */

                if (!gst_element_query_duration(pipeline, GST_FORMAT_TIME, &duration))
                {
                    /* code */
                    duration = GST_CLOCK_TIME_NONE;
                }
            }
            if (duration != GST_CLOCK_TIME_NONE)
            {

                g_print(
                    "\r[APP] Position "
                    "%" GST_TIME_FORMAT
                    " / "
                    "%" GST_TIME_FORMAT,
                    GST_TIME_ARGS(position),
                    GST_TIME_ARGS(duration));

                fflush(stdout);
            }
            else
            {

                g_print(
                    "\r[APP] Position "
                    "%" GST_TIME_FORMAT,
                    GST_TIME_ARGS(position));

                fflush(stdout);
            }
        }

        /*  9 PAUSE AND SEEK    */
        /*
        SAU KHI CHẠY QUÁ 5s PLAYING -> PAUSE -> seek 30s -> PLAYING
        thực hiện seek 1 lần, set seek_done flag
        */

        if (!seek_done && position != GST_CLOCK_TIME_NONE && position >= 5 * GST_SECOND)
        {
            /* code */
            g_print("\n9. PAUSE AND SEEK");

            seek_done = TRUE;
            g_print("\n[APP] Reach over 5s");
            g_print("\n[APP] Set PAUSE state");
            state_ret = gst_element_set_state(pipeline, GST_STATE_PAUSED);

            if (state_ret == GST_STATE_CHANGE_FAILURE)
            {
                /* code */
                g_printerr("\n[APP] Failed to pause state");
                terminate = TRUE;
                continue;
            }

            g_print("\n[APP] Wait for changing state, max 5s");

            state_ret = gst_element_get_state(pipeline, NULL, NULL, 5 * GST_SECOND);
            if (state_ret == GST_STATE_CHANGE_FAILURE)
            {
                /* code */
                g_printerr("[APP] Failed to set PAUSE state\n");
                terminate = TRUE;
                continue;
            }

            g_print("\n[APP] Wait 2s using g_sleep ...");
            g_usleep(2 * G_USEC_PER_SEC);

            g_print("\n[APP] Seek 30s");

            gboolean seek_ok = FALSE;
            seek_ok = gst_element_seek_simple(pipeline, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT, 30 * GST_SECOND);
            if (!seek_ok)
            {
                /* code */
                g_print("\n[APP] Seek 30s failed");
            }
            else
            {
                /* code */
                g_print("\n[APP] Seek requested successfully");
            }
            // g_print("\n[APP] Resume stream\n");
            state_ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
            if (state_ret == GST_STATE_CHANGE_FAILURE)
            {
                /* code */
                g_printerr("[APP] Failed to set resume\n");
                terminate = TRUE;
            }
        }
    }

    /*  10 STOP PIPELINE */
    g_print("\n10. STOP PIPELINE");
    gst_element_set_state(pipeline, GST_STATE_NULL);

    /*  11 RELEASE RESOURCE  */
    g_print("\n11. RELEASE RESOURCE\n");
    if (msg != NULL)
    {
        /* code */
        gst_message_unref(msg);
    }

    gst_object_unref(bus);
    gst_object_unref(pipeline);

    return 0;
}