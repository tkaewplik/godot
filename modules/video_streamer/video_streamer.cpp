#include "video_streamer.h"

#include "core/error/error_macros.h"

void VideoStreamer::configure(int p_width, int p_height, int p_fps, int p_bitrate_kbps, Codec p_codec) {
	ERR_FAIL_COND(running);
	ERR_FAIL_COND(p_width <= 0 || p_height <= 0);
	ERR_FAIL_COND(p_fps <= 0);
	ERR_FAIL_COND(p_bitrate_kbps <= 0);

	width = p_width;
	height = p_height;
	fps = p_fps;
	bitrate_kbps = p_bitrate_kbps;
	codec = p_codec;
}

void VideoStreamer::set_destination(const String &p_host, int p_port) {
	ERR_FAIL_COND(running);
	ERR_FAIL_COND(p_host.is_empty());
	ERR_FAIL_COND(p_port <= 0 || p_port > 65535);

	dest_host = p_host;
	dest_port = p_port;
}

void VideoStreamer::set_source_texture(const RID &p_texture) {
	ERR_FAIL_COND(running);
	source_texture = p_texture;
}

Error VideoStreamer::start() {
	ERR_FAIL_COND_V(running, ERR_ALREADY_IN_USE);
	ERR_FAIL_COND_V_MSG(width <= 0 || height <= 0, ERR_UNCONFIGURED, "VideoStreamer: configure() must be called before start().");
	ERR_FAIL_COND_V_MSG(dest_host.is_empty(), ERR_UNCONFIGURED, "VideoStreamer: set_destination() must be called before start().");
	ERR_FAIL_COND_V_MSG(!source_texture.is_valid(), ERR_UNCONFIGURED, "VideoStreamer: set_source_texture() must be called before start().");

	// TODO: ffmpeg encoder + RTP muxer + worker thread + frame source wired in next step.
	running = true;
	return OK;
}

void VideoStreamer::stop() {
	if (!running) {
		return;
	}
	// TODO: tear down encoder and worker thread.
	running = false;
}

void VideoStreamer::_bind_methods() {
	ClassDB::bind_method(D_METHOD("configure", "width", "height", "fps", "bitrate_kbps", "codec"), &VideoStreamer::configure, DEFVAL(CODEC_HEVC));
	ClassDB::bind_method(D_METHOD("set_destination", "host", "port"), &VideoStreamer::set_destination);
	ClassDB::bind_method(D_METHOD("set_source_texture", "texture"), &VideoStreamer::set_source_texture);
	ClassDB::bind_method(D_METHOD("start"), &VideoStreamer::start);
	ClassDB::bind_method(D_METHOD("stop"), &VideoStreamer::stop);
	ClassDB::bind_method(D_METHOD("is_running"), &VideoStreamer::is_running);

	BIND_ENUM_CONSTANT(CODEC_HEVC);
	BIND_ENUM_CONSTANT(CODEC_H264);
}

VideoStreamer::VideoStreamer() {}

VideoStreamer::~VideoStreamer() {
	stop();
}
