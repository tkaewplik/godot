#pragma once

#include "core/object/ref_counted.h"
#include "core/string/ustring.h"
#include "core/templates/rid.h"

// Low-latency viewport streamer. Captures a RenderingDevice texture each frame,
// hardware-encodes it via NVENC (HEVC) through ffmpeg, and pushes the bitstream
// over RTP/UDP to a single receiver. Phase 1 uses a CPU readback path; the
// frame-source layer is abstracted so a zero-copy Vulkan<->CUDA path can slot
// in later without an API break.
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

	RID source_texture;

	bool running = false;

protected:
	static void _bind_methods();

public:
	void configure(int p_width, int p_height, int p_fps, int p_bitrate_kbps, Codec p_codec);
	void set_destination(const String &p_host, int p_port);
	void set_source_texture(const RID &p_texture);

	Error start();
	void stop();

	bool is_running() const { return running; }

	VideoStreamer();
	~VideoStreamer();
};

VARIANT_ENUM_CAST(VideoStreamer::Codec)
