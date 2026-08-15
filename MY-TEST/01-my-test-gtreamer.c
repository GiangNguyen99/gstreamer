#include <gst/gst.h>

int main(int argc, char *argv[])
{
    GstElement *pipeline = NULL;
    GstBus *bus = NULL;
    GstMessage *msg = NULL;
    GstStateChangeReturn ret;
    GError *error = NULL;

    gst_init(&argc, &argv);

    /* 1. Create playbin */
    pipeline = gst_parse_launch(
        "playbin uri=https://gstreamer.freedesktop.org/data/media/"
        "sintel_trailer-480p.webm",
        &error
    );

    if (pipeline == NULL) {
        g_printerr("Failed to create pipeline: %s\n",
                   error ? error->message : "unknown error");

        g_clear_error(&error);
        return -1;
    }

    /* 2. Get bus */
    bus = gst_element_get_bus(pipeline);

    if (bus == NULL) {
        g_printerr("Failed to get GstBus\n");
        gst_object_unref(pipeline);
        return -1;
    }

    /* 3. Start pipeline */
    ret = gst_element_set_state(
        pipeline,
        GST_STATE_PLAYING
    );

    if (ret == GST_STATE_CHANGE_FAILURE) {
        g_printerr("Unable to set pipeline to PLAYING\n");
        goto cleanup;
    }

    /* 4. Wait until state transition completes */
    ret = gst_element_get_state(
        pipeline,
        NULL,
        NULL,
        GST_CLOCK_TIME_NONE
    );

    g_print("get_state return = %d\n", ret);

    if (ret == GST_STATE_CHANGE_FAILURE) {
        g_printerr("Pipeline failed to reach PLAYING\n");
        goto cleanup;
    }

    /* 5. Now dump the fully constructed pipeline */
    GST_DEBUG_BIN_TO_DOT_FILE(
        GST_BIN(pipeline),
        GST_DEBUG_GRAPH_SHOW_ALL,
        "01-my-test-playing"
    );

    /* 6. Wait until ERROR or EOS */
    msg = gst_bus_timed_pop_filtered(
        bus,
        GST_CLOCK_TIME_NONE,
        GST_MESSAGE_ERROR | GST_MESSAGE_EOS
    );

    if (msg == NULL) {
        g_printerr("No message received\n");
        goto cleanup;
    }

    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
        GError *err = NULL;
        gchar *debug_info = NULL;

        gst_message_parse_error(
            msg,
            &err,
            &debug_info
        );

        g_printerr(
            "Error from %s: %s\n",
            GST_OBJECT_NAME(msg->src),
            err->message
        );

        g_printerr(
            "Debug info: %s\n",
            debug_info ? debug_info : "none"
        );

        g_clear_error(&err);
        g_free(debug_info);
    }
    else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS) {
        g_print("EOS\n");
    }

cleanup:

    if (msg != NULL)
        gst_message_unref(msg);

    gst_element_set_state(
        pipeline,
        GST_STATE_NULL
    );

    if (bus != NULL)
        gst_object_unref(bus);

    if (pipeline != NULL)
        gst_object_unref(pipeline);

    return 0;
}