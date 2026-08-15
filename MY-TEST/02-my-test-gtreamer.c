#include <gst/gst.h>

int main(int argc, char *argv[])
{

  GstElement *pipeline, *source, *sink;

  GstBus *bus;
  GstMessage *msg;
  gst_init(&argc, &argv);

  GstStateChangeReturn ret;

  // pipeline = gst_parse_launch("playbin uri=https://gstreamer.freedesktop.org/data/media/sintel_trailer-480p.webm", NULL);

  // create the elements
  source = gst_element_factory_make("videotestsrc", "source");
  sink = gst_element_factory_make("autovideosink", "sink");

  // create the pipeline
  pipeline = gst_pipeline_new("pipeline");
  if (!source || !sink || !pipeline)
  {
    /* code */
    g_printerr("Not all elements could be create\n");
    return 1;
  }

  // Add elements into pipeline and link these
  gst_bin_add_many(GST_BIN(pipeline), source, sink, NULL);
  if (gst_element_link(source, sink) != TRUE)
  {
    /* code */
    g_printerr("Elements could not be linked\n");
    gst_object_unref(pipeline);

    return 1;
  }

  // Modify source's properties, Read source's properties using g_object _get()
  g_object_set(source, "pattern", 0,"num-buffers", 200, NULL);

  // Start playing
  ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);

  if (ret == GST_STATE_CHANGE_FAILURE)
  {
    g_printerr("Unable to set the pipeline to the playing state.\n");
    gst_object_unref(pipeline);
    return -1;
  }

  // Get bus
  bus = gst_element_get_bus(pipeline);

  // wait until ERROR or EOS
  /*
  GstMessage *
gst_bus_timed_pop_filtered (GstBus * bus,
                            GstClockTime timeout,
                            GstMessageType types)
  */
  msg = gst_bus_timed_pop_filtered(bus, GST_CLOCK_TIME_NONE, GST_MESSAGE_ERROR | GST_MESSAGE_EOS);

  if (msg != 0)
  {
    /* code */
    GError *err;
    gchar *debug_info;

    switch (GST_MESSAGE_TYPE (msg))
    {
    case GST_MESSAGE_ERROR:
      /* code */
      gst_message_parse_error(msg, &err, &debug_info);
      /*
        msg->src
        tức:
        object nào đã post message này?

        typedef struct _GError GError;

        struct _GError
        {
          GQuark       domain;
          gint         code;
          gchar       *message;
        };
      */
      g_printerr("Error received from element %s: message %s, code %d\n",
                 GST_OBJECT_NAME(msg->src), err->message, err->code);
      g_printerr("Debugging information: %s\n",
                 debug_info ? debug_info : "none");
      g_clear_error(&err);
      g_free(debug_info);
      break;
    case GST_MESSAGE_EOS:
      /* code */
      g_print("End-Of-Stream reached.\n");
      break;

    default:
      /* We should not reach here because we only asked for ERRORs and EOS */
      g_printerr("Unexpected message received.\n");
      break;
    }
    gst_message_unref(msg);
  }

  gst_object_unref(bus);
  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
  return 0;
}