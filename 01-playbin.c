#include <gst/gst.h>

#define VIDEO_URI "https://gstreamer.freedesktop.org/data/media/sintel_trailer-480p.webm"

int main(int argc, char *argv[])
{
    GstElement *pipeline = NULL;
    GstBus *bus = NULL;
    GstMessage *msg = NULL;

    /*  1 INIT GSTREAMER  */
    g_print("1. INIT GSTREAMER\n");
    gst_init(&argc, &argv);

    /*  2 CREATE ELEMENTS   */

    g_print("2. CREATE ELEMENTS\n");
    pipeline = gst_element_factory_make("playbin", "playbin");

    if (pipeline == NULL)
    {
        /* code */
        g_printerr("FAILED TO CREATE ELEMENT\n");
        return -1;
    }

    /*  3 SET PROPERTIES FOR ELEMENTS */
    g_print("3. SET PROPERTIES FOR ELEMENTS\n");
    g_print("[APP] URI: %s\n", VIDEO_URI);
    g_object_set(pipeline, "uri", VIDEO_URI, NULL);

    /*  4 START PLAYBACK    */
    g_print("4. START PLAYBACK\n");
    GstStateChangeReturn state_ret;
    state_ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
    if (state_ret == GST_STATE_CHANGE_FAILURE)
    {
        /* code */
        g_printerr("Failed to set pipeline to PLAYING state\n");
        gst_object_unref(pipeline);
        return -1;
    }

    /*  5 GET PIPELINE BUS    */
    g_print("5. GET PIPELINE BUS\n");
    bus = gst_element_get_bus(pipeline);

    /*  6 WAIT FOR ERROR OR EOS */
    g_print("6. WAIT FOR ERROR OR EOS\n");
    msg = gst_bus_timed_pop_filtered(bus, GST_CLOCK_TIME_NONE, GST_MESSAGE_ERROR | GST_MESSAGE_EOS);

    /*  7 HANDLE MESSAGE    */
    g_print("7. HANDLE MESSAGE\n");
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
            break;
        }
        case GST_MESSAGE_EOS:
            /* code */
            g_print("[APP] End of stream\n");
            break;

        default:
            g_printerr("[APP] Unsupported behavior\n");
            break;
        }
    }

    /*  8 STOP PIPELINE */
    g_print("8. STOP PIPELINE\n");
    gst_element_set_state(pipeline, GST_STATE_NULL);

    /*  9 RELEASE RESOURCE  */
    g_print("9. RELEASE RESOURCE\n");
    if (msg != NULL)
    {
        /* code */
        gst_message_unref(msg);
    }

    gst_object_unref(bus);
    gst_object_unref(pipeline);

    return 0;
}