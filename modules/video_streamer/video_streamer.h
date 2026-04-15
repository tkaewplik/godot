#pragma once

#include "core/object/ref_counted.h"
#include "core/string/ustring.h"
#include "core/templates/rid.h"
#include "core/variant/variant.h"

// Low-latency viewport streamer. Captures a RenderingDevice texture each frame,
// hardware-encodes it via NVENC (HEVC) through ffmpeg, and pushes the bitstream
// over RTP/UDP to a single receiver.
//
// Usage from GDScript:
//   var rd_tex = RenderingServer.texture_get_rd_texture(get_viewport().get_texture().get_rid())
//   var vs = VideoStreamer.new()
//   vs.configure(1280, 720, 60, 8000)
//   vs.set_destination("127.0.0.1", 5004)
//   vs.set_source_texture(rd_tex)
//   vs.start()                # logs SDP path; receiver: ffplay -protocol_whitelist file,udp,rtp -i out.sdp
//   # each frame:
//   vs.capture_frame()
//   ...
//   vs.stop()
class VideoStreamerImpl;

class VideoStreamer : public RefCounted {
	GDCLASS(VideoStreamer, RefCounted);

public:
	enum Codec {
		CODEC_HEVC = 0,
		CODEC_H264 = 1,
	};

private:
	int width = 0;
	int height = 0;
	int fps = 60;
	int bitrate_kbps = 8000;
	Codec codec = CODEC_HEVC;

	String dest_host;
	int dest_port = 0;
	String sdp_path = "user://video_streamer.sdp";

	RID source_texture;

	bool running = false;
	VideoStreamerImpl *impl = nullptr;

	void _dispatch_capture(uint64_t p_capture_start_usec);
	void _on_frame_ready(const PackedByteArray &p_data, uint64_t p_capture_start_usec, uint64_t p_dispatch_usec, uint64_t p_async_issued_usec);

protected:
	static void _bind_methods();

public:
	void configure(int p_width, int p_height, int p_fps, int p_bitrate_kbps, Codec p_codec);
	void set_destination(const String &p_host, int p_port);
	void set_source_texture(const RID &p_texture);
	void set_sdp_path(const String &p_path);

	Error start();
	void stop();
	void capture_frame();

	bool is_running() const { return running; }
	int get_dropped_frame_count() const;

	VideoStreamer();
	~VideoStreamer();
};

VARIANT_ENUM_CAST(VideoStreamer::Codec)
