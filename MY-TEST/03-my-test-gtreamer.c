#include <gst/gst.h>

typedef struct _CustomData
{

  GstElement *pipeline;
  GstElement *source;
  GstElement *convert;
  GstElement *resample;
  GstElement *sink;
} CustomData;

// handler for the pad-added signal
/*

pad-added:

pad_added_callback (GstElement * self,
                    GstPad * new_pad,
                    gpointer user_data)
a new GstPad has been added to the element. Note that this signal will usually be emitted from the context of the streaming thread. Also keep in mind that if you add new elements to the pipeline in the signal handler you will need to set them to the desired target state with gst_element_set_state or gst_element_sync_state_with_parent.

Parameters:
self – No description available
new_pad – the pad that has been added
user_data – No description available

*/
static void pad_added_handler(GstElement *src, GstPad *pad, CustomData *data);

/* This function will be called by the pad-added signal */
static void
pad_added_handler(GstElement *src, GstPad *new_pad, CustomData *data)
{
  /*
  uridecodebin
      |
      | tạo pad mới
      v
  "pad-added"
      |
      v
  pad_added_handler()
      |
      +--> lấy sink pad của audioconvert
      |
      +--> kiểm tra đã link chưa
      |
      +--> kiểm tra loại của new_pad
      |
      +--> nếu là audio/x-raw
      |
      +--> gst_pad_link(new_pad, sink_pad)
  */
  GstPad *sink_pad = gst_element_get_static_pad(data->convert, "sink");
  GstPadLinkReturn ret;
  GstCaps *new_pad_caps = NULL;
  GstStructure *new_pad_struct = NULL;
  const gchar *new_pad_type = NULL;

  g_print("Received new pad '%s' from '%s':\n", GST_PAD_NAME(new_pad),
          GST_ELEMENT_NAME(src));

  /* If our converter is already linked, we have nothing to do here */
  if (gst_pad_is_linked(sink_pad))
  {
    g_print("We are already linked. Ignoring.\n");
    goto exit;
  }

  /* Check the new pad's type */
  /*
      Ví dụ:

      audio/x-raw,
      format=F32LE,
      rate=48000,
      channels=2

      hoặc:

      video/x-raw,
      format=I420,
      width=854,
      height=480
  */
  new_pad_caps = gst_pad_get_current_caps(new_pad);
  /*
  Giả sử Caps là:

  audio/x-raw,
  format=F32LE,
  rate=48000,
  channels=2

  thì structure này chứa:

  name: audio/x-raw

  fields:
      format   = F32LE
      rate     = 48000
      channels = 2
  */
  new_pad_struct = gst_caps_get_structure(new_pad_caps, 0);

  /*
  Kết quả có thể là:

  "audio/x-raw"

  hoặc:

  "video/x-raw"
  */
  new_pad_type = gst_structure_get_name(new_pad_struct);
  if (!g_str_has_prefix(new_pad_type, "audio/x-raw"))
  {
    g_print("It has type '%s' which is not raw audio. Ignoring.\n",
            new_pad_type);
    goto exit;
  }

  /* Attempt the link */
  ret = gst_pad_link(new_pad, sink_pad);
  if (GST_PAD_LINK_FAILED(ret))
  {
    g_print("Type is '%s' but link failed.\n", new_pad_type);
  }
  else
  {
    g_print("Link succeeded (type '%s').\n", new_pad_type);
  }

exit:
  /* Unreference the new pad's caps, if we got them */
  if (new_pad_caps != NULL)
    gst_caps_unref(new_pad_caps);

  /* Unreference the sink pad */
  gst_object_unref(sink_pad);
}

int main(int argc, char *argv[])
{

  CustomData data;

  GstBus *bus;
  GstMessage *msg;
  gst_init(&argc, &argv);

  GstStateChangeReturn ret;
  gboolean terminate = FALSE;

  // create the elements
  data.source = gst_element_factory_make("uridecodebin", "source");
  data.convert = gst_element_factory_make("audioconvert", "convert");
  data.resample = gst_element_factory_make("audioresample", "resample");
  data.sink = gst_element_factory_make("autoaudiosink", "sink");

  // create the pipeline
  data.pipeline = gst_pipeline_new("pipeline");

  if (!data.source || !data.convert || !data.resample || !data.sink || !data.pipeline)
  {
    /* code */
    g_printerr("Not all elements could be create\n");
    return 1;
  }

  // Add elements into pipeline and link these
  gst_bin_add_many(GST_BIN(data.pipeline), data.source, data.convert,
                   data.resample, data.sink, NULL);

  /*
  TẠI SAO KO LINK SOURCE? VÌ uridecodebin LÀ ELEMENT CÓ OUTPUT PAD SOURCE DYNAMICALLY
  PAD ĐƯỢC TẠO SAU DỰA TRÊN DATA MÀ ELEMENT XỬ LÝ
  */
  if (!gst_element_link_many(data.convert, data.resample, data.sink, NULL))
  {
    g_printerr("Elements could not be linked.\n");
    gst_object_unref(data.pipeline);
    return -1;
  }

  // Modify source's properties, Read source's properties using g_object _get()
  g_object_set(data.source, "uri", "https://gstreamer.freedesktop.org/data/media/sintel_trailer-480p.webm", NULL);

  // register callback, callback chưa được call ngay
  /*

  1. gst_element_factory_make()
            |
  2. g_signal_connect()
            |
            | đăng ký callback
            v
  3. gst_element_set_state(PLAYING)
            |
  4. uridecodebin đọc stream
            |
  5. phát hiện audio/video
            |
  6. tạo pad
            |
  7. emit "pad-added"
            |
  8. pad_added_handler() được gọi

  */

  g_signal_connect(
      data.source,                   // instance
      "pad-added",                   // signal
      G_CALLBACK(pad_added_handler), // callback
      &data                          // user_data
  );

  // Start playing
  ret = gst_element_set_state(data.pipeline, GST_STATE_PLAYING);

  if (ret == GST_STATE_CHANGE_FAILURE)
  {
    g_printerr("Unable to set the pipeline to the playing state.\n");
    gst_object_unref(data.pipeline);
    return -1;
  }

  // Get bus
  bus = gst_element_get_bus(data.pipeline);

  // wait until ERROR or EOS
  /*
  GstMessage *
gst_bus_timed_pop_filtered (GstBus * bus,
                            GstClockTime timeout,
                            GstMessageType types)
  */

   do {
    msg = gst_bus_timed_pop_filtered (bus, GST_CLOCK_TIME_NONE,
        GST_MESSAGE_STATE_CHANGED | GST_MESSAGE_ERROR | GST_MESSAGE_EOS);

    /* Parse message */
    if (msg != NULL) {
      GError *err;
      gchar *debug_info;

      switch (GST_MESSAGE_TYPE (msg)) {
        case GST_MESSAGE_ERROR:
          gst_message_parse_error (msg, &err, &debug_info);
          g_printerr ("Error received from element %s: %s\n",
              GST_OBJECT_NAME (msg->src), err->message);
          g_printerr ("Debugging information: %s\n",
              debug_info ? debug_info : "none");
          g_clear_error (&err);
          g_free (debug_info);
          terminate = TRUE;
          break;
        case GST_MESSAGE_EOS:
          g_print ("End-Of-Stream reached.\n");
          terminate = TRUE;
          break;
        case GST_MESSAGE_STATE_CHANGED:
          /* We are only interested in state-changed messages from the pipeline */
          if (GST_MESSAGE_SRC (msg) == GST_OBJECT (data.pipeline)) {
            GstState old_state, new_state, pending_state;
            gst_message_parse_state_changed (msg, &old_state, &new_state,
                &pending_state);
            g_print ("Pipeline state changed from %s to %s:\n",
                gst_element_state_get_name (old_state), gst_element_state_get_name (new_state));
          }
          break;
        default:
          /* We should not reach here */
          g_printerr ("Unexpected message received.\n");
          break;
      }
      gst_message_unref (msg);
    }
  } while (!terminate);

  gst_object_unref(bus);
  gst_element_set_state(data.pipeline, GST_STATE_NULL);
  gst_object_unref(data.pipeline);
  return 0;
}

/*

main()
 │
 │
 ├─ gst_element_factory_make("uridecodebin")
 │       uridecodebin được tạo
 │
 ├─ g_object_set("uri", ...)
 │       chỉ lưu URI
 │
 ├─ g_signal_connect("pad-added", callback)
 │       đăng ký callback
 │
 ├─ gst_element_set_state(PLAYING)
 │
 ▼
NULL → READY → PAUSED → PLAYING
                │
                │ streaming/discovery có thể bắt đầu
                ▼
        uridecodebin chọn URI source
                │
                ▼
        source lấy bytes từ URI
                │
                ▼
        detect container/type
                │
                ▼
             demux
            /     \
           /       \
     encoded       encoded
      video         audio
        │             │
        ▼             ▼
     decoder       decoder
        │             │
        ▼             ▼
   video/x-raw    audio/x-raw
        │             │
        ▼             ▼
     expose pad    expose pad
        │             │
        ▼             ▼
    pad-added      pad-added
        │             │
        ▼             ▼
    callback       callback
    ignores         links
     video          audio


*/