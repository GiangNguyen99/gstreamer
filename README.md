# gstreamer

| Bài | Nội dung chính |
|---:|---|
| 01 | `playbin`: khởi tạo GStreamer, đặt URI, chuyển sang `PLAYING`, nhận `ERROR`/`EOS` từ bus. |
| 02 | Điều khiển playback bằng vòng lặp: đọc bus theo timeout, truy vấn position/duration, pause/play, seek. |
| 03 | `GMainLoop`: kiến trúc event-driven, bus watch, timer cập nhật thời gian, nhận lệnh stdin. |
| 04 | Player thực tế hơn: `BUFFERING`, live stream, `CLOCK_LOST`, warning, seek và `ASYNC_DONE`; phân biệt trạng thái người dùng mong muốn với trạng thái thực tế. |
| 05 | Tạo pipeline thủ công: `videotestsrc → videoconvert → autovideosink`; `GstPipeline`, `GstBin`, add/link element và ownership. |
| 06 | Static pad và caps: lấy pad cố định, `gst_pad_link()`, kiểm tra link, xem/đọc negotiated caps. |
| 07 | Dynamic pad cơ bản: `uridecodebin` phát sinh pad lúc chạy; bắt signal `pad-added`, chỉ nối nhánh video. |
| 08 | Dynamic pad cho cả audio/video: phân loại theo media type trong `GstCaps`, nối vào từng nhánh phù hợp. |
| 09 | `queue`: tách luồng xử lý audio và video thành các streaming thread riêng; cấu hình giới hạn queue. |
| 10 | `tee` và request pad: chia video thành nhánh hiển thị + phân tích; xin `src_%u`, link thủ công, rồi release khi dọn dẹp. |
| 11 | `appsink`: đưa frame/buffer từ pipeline sang ứng dụng qua callback `new-sample`; đọc `GstSample`, `GstBuffer`, caps. |
| 12 | Đọc pixel: ép video về `RGB`, dùng `GstVideoInfo`/`GstVideoFrame` để map frame và truy cập pixel an toàn. |
| 13 | Pad probe buffer: chặn/quan sát buffer tại một pad; đọc timestamp, map frame và sửa pixel (hình chữ nhật đỏ). |
| 14 | Event và segment: probe event để xem `STREAM_START`, `CAPS`, `SEGMENT`, `SEEK`, flush, EOS; hiểu hướng downstream/upstream. |
| 15 | `GstBuffer`, `GstMemory`, `GstAllocator`: cấp phát memory, map/unmap, ownership, copy-on-write và `GST_QUERY_ALLOCATION`. |
| 16 | `GstBufferPool`: cấu hình/kích hoạt pool, acquire/reuse buffer, giới hạn pool và kiểm tra allocation query của pipeline. |
| 17 | `GstMeta`/`GstVideoMeta`: xem metadata trên buffer thật, tự gắn video meta, và dùng video buffer pool có `VIDEO_META`. |