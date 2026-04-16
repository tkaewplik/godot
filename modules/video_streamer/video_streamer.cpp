#include "video_streamer.h"

#include "core/error/error_macros.h"
#include "core/io/file_access.h"
#include "core/object/callable_method_pointer.h"
#include "core/os/condition_variable.h"
#include "core/os/mutex.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#include "core/string/print_string.h"
#include "core/templates/local_vector.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server.h"

#include <atomic>
#include <deque>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

// Internal encoder/worker state — kept out of the header to avoid leaking ffmpeg
// includes into the rest of the build.
class VideoStreamerImpl {
public:
	int width = 0;
	int height = 0;
	int fps = 60;
	int bitrate_kbps = 8000;

	AVPixelFormat input_pix_fmt = AV_PIX_FMT_NONE;
	int input_stride = 0;

	const AVCodec *codec = nullptr;
	AVCodecContext *codec_ctx = nullptr;
	AVFormatContext *fmt_ctx = nullptr;
	AVStream *stream = nullptr;
	AVFrame *frame = nullptr;
	AVPacket *packet = nullptr;
	SwsContext *sws_ctx = nullptr;

	int64_t pts_counter = 0;

	// Side-channel queues for passing TracableFrame between pipeline stages
	// without going through Variant/bind.
	// capture_frame → _dispatch_capture (main thread → render thread)
	BinaryMutex pending_dispatch_mutex;
	std::deque<TracableFrame> pending_dispatch;
	// _dispatch_capture → _on_frame_ready (render thread → async callback)
	BinaryMutex pending_readback_mutex;
	std::deque<TracableFrame> pending_readback;

	// Render thread → worker thread handoff.
	// BinaryMutex (std::mutex) required: ConditionVariable::wait does not support recursive mutexes.
	BinaryMutex queue_mutex;
	ConditionVariable queue_cv;

	std::deque<TracableFrame> queue;
	static constexpr size_t QUEUE_CAPACITY = 3;

	std::atomic<bool> stop_requested = false;
	std::atomic<int> dropped_frames = 0;

	// Rolling UDP send-rate state (worker thread only).
	uint64_t last_send_usec = 0;
	uint64_t window_start_usec = 0;
	int window_frame_count = 0;

	Thread worker;

	void push_frame(const TracableFrame &p_item) {
		MutexLock<BinaryMutex> lock(queue_mutex);
		if (queue.size() >= QUEUE_CAPACITY) {
			queue.pop_front();
			dropped_frames.fetch_add(1, std::memory_order_relaxed);
		}
		queue.push_back(p_item);
		queue_cv.notify_one();
	}

	bool pop_frame(TracableFrame &r_out, size_t &r_depth_before_pop) {
		MutexLock<BinaryMutex> lock(queue_mutex);
		while (queue.empty() && !stop_requested.load(std::memory_order_acquire)) {
			queue_cv.wait(lock);
		}
		if (queue.empty()) {
			r_depth_before_pop = 0;
			return false;
		}
		r_depth_before_pop = queue.size();
		r_out = queue.front();
		queue.pop_front();
		return true;
	}

	void signal_stop() {
		{
			MutexLock<BinaryMutex> lock(queue_mutex);
			stop_requested.store(true, std::memory_order_release);
		}
		queue_cv.notify_all();
	}
};

namespace {

int64_t _ts_ms(std::chrono::system_clock::time_point tp) {
	return std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()).count();
}

int64_t _ts_gap(std::chrono::system_clock::time_point cur, std::chrono::system_clock::time_point prev) {
	return _ts_ms(cur) - _ts_ms(prev);
}

AVPixelFormat _rd_format_to_av(RenderingDevice::DataFormat p_fmt) {
	switch (p_fmt) {
		case RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM:
		case RenderingDevice::DATA_FORMAT_R8G8B8A8_SRGB:
			return AV_PIX_FMT_RGBA;
		case RenderingDevice::DATA_FORMAT_B8G8R8A8_UNORM:
		case RenderingDevice::DATA_FORMAT_B8G8R8A8_SRGB:
			return AV_PIX_FMT_BGRA;
		case RenderingDevice::DATA_FORMAT_R8G8B8_UNORM:
		case RenderingDevice::DATA_FORMAT_R8G8B8_SRGB:
			return AV_PIX_FMT_RGB24;
		default:
			return AV_PIX_FMT_NONE;
	}
}

void _ff_log(const char *p_where, int p_err) {
	char buf[256];
	av_strerror(p_err, buf, sizeof(buf));
	ERR_PRINT(vformat("VideoStreamer: %s failed: %s", p_where, String::utf8(buf)));
}

void _worker_thread_func(void *p_userdata) {
	VideoStreamerImpl *impl = static_cast<VideoStreamerImpl *>(p_userdata);

	const uint8_t *src_slices[4] = { nullptr, nullptr, nullptr, nullptr };
	int src_strides[4] = { impl->input_stride, 0, 0, 0 };

	while (true) {
		TracableFrame frame;
		size_t depth_before_pop = 0;
		if (!impl->pop_frame(frame, depth_before_pop)) {
			break; // stop requested and queue drained
		}
		frame.pop_frame = std::chrono::system_clock::now();
		const int dropped_total = impl->dropped_frames.load(std::memory_order_relaxed);
		print_line(vformat("VideoStreamer queue: depth_before_pop=%d (cap=%d), dropped_total=%d",
				int(depth_before_pop), int(VideoStreamerImpl::QUEUE_CAPACITY), dropped_total));

		const PackedByteArray &frame_bytes = frame.data;
		const int expected = impl->input_stride * impl->height;
		if (frame_bytes.size() < expected) {
			ERR_PRINT(vformat("VideoStreamer: short frame (%d < %d), dropping.", frame_bytes.size(), expected));
			continue;
		}

		src_slices[0] = frame_bytes.ptr();
		sws_scale(impl->sws_ctx, src_slices, src_strides, 0, impl->height,
				impl->frame->data, impl->frame->linesize);

		impl->frame->pts = impl->pts_counter++;

		int ret = avcodec_send_frame(impl->codec_ctx, impl->frame);
		if (ret < 0) {
			_ff_log("avcodec_send_frame", ret);
			continue;
		}

		frame.avcodec_send_frame = std::chrono::system_clock::now();

		uint64_t write_usec = 0;
		int pkt_count = 0;
		while (ret >= 0) {
			ret = avcodec_receive_packet(impl->codec_ctx, impl->packet);
			if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
				break;
			}
			if (ret < 0) {
				_ff_log("avcodec_receive_packet", ret);
				break;
			}
			av_packet_rescale_ts(impl->packet, impl->codec_ctx->time_base, impl->stream->time_base);
			impl->packet->stream_index = impl->stream->index;
			const uint64_t t_w0 = OS::get_singleton()->get_ticks_usec();
			int wret = av_interleaved_write_frame(impl->fmt_ctx, impl->packet);
			write_usec += OS::get_singleton()->get_ticks_usec() - t_w0;
			pkt_count++;
			if (wret < 0) {
				_ff_log("av_interleaved_write_frame", wret);
			}
			av_packet_unref(impl->packet);
		}
		frame.avcodec_receive_packet = std::chrono::system_clock::now();
		const uint64_t t_end = OS::get_singleton()->get_ticks_usec();

		// UDP send rate: instantaneous (gap since previous send) + windowed avg over ~1s.
		double inst_hz = 0.0;
		if (impl->last_send_usec != 0) {
			const uint64_t dt = t_end - impl->last_send_usec;
			if (dt > 0) {
				inst_hz = 1e6 / double(dt);
			}
		}
		impl->last_send_usec = t_end;
		if (impl->window_start_usec == 0) {
			impl->window_start_usec = t_end;
		}
		impl->window_frame_count++;
		const uint64_t window_elapsed = t_end - impl->window_start_usec;
		double window_hz = 0.0;
		if (window_elapsed >= 1'000'000) {
			window_hz = double(impl->window_frame_count) * 1e6 / double(window_elapsed);
			print_line(vformat("VideoStreamer send rate: inst=%.1f Hz, window_avg=%.1f Hz (%d frames / %d ms)",
					inst_hz, window_hz, impl->window_frame_count, int(window_elapsed / 1000)));
			impl->window_start_usec = t_end;
			impl->window_frame_count = 0;
		}

		print_line(vformat("ts=%d | capture_start=%d (+%d ms) | dispatch=%d (+%d ms) | async_issued=%d (+%d ms) | readback_done=%d (+%d ms) | pop_frame=%d (+%d ms) | avcodec_send_frame=%d (+%d ms) | avcodec_receive_packet=%d (+%d ms) | total=%d ms",
					_ts_ms(frame.barcode_ts),
					_ts_ms(frame.capture_start), _ts_gap(frame.capture_start, frame.barcode_ts),
					_ts_ms(frame.dispatch), _ts_gap(frame.dispatch, frame.capture_start),
					_ts_ms(frame.async_issued), _ts_gap(frame.async_issued, frame.dispatch),
					_ts_ms(frame.readback_done), _ts_gap(frame.readback_done, frame.async_issued),
					_ts_ms(frame.pop_frame), _ts_gap(frame.pop_frame, frame.readback_done),
					_ts_ms(frame.avcodec_send_frame), _ts_gap(frame.avcodec_send_frame, frame.pop_frame),
					_ts_ms(frame.avcodec_receive_packet), _ts_gap(frame.avcodec_receive_packet, frame.avcodec_send_frame),
					_ts_gap(frame.avcodec_receive_packet, frame.barcode_ts)));
	}

	// Flush encoder.
	avcodec_send_frame(impl->codec_ctx, nullptr);
	while (true) {
		int ret = avcodec_receive_packet(impl->codec_ctx, impl->packet);
		if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
			break;
		}
		if (ret < 0) {
			break;
		}
		av_packet_rescale_ts(impl->packet, impl->codec_ctx->time_base, impl->stream->time_base);
		impl->packet->stream_index = impl->stream->index;
		av_interleaved_write_frame(impl->fmt_ctx, impl->packet);
		av_packet_unref(impl->packet);
	}

	av_write_trailer(impl->fmt_ctx);
}

} // namespace

void VideoStreamer::configure(int p_width, int p_height, int p_fps, int p_bitrate_kbps, Codec p_codec) {
	ERR_FAIL_COND(running);
	ERR_FAIL_COND(p_fps <= 0);
	ERR_FAIL_COND(p_bitrate_kbps <= 0);

	// width/height are advisory only — start() always uses the source texture's
	// real dimensions. Pass 0 to skip them entirely.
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

void VideoStreamer::set_sdp_path(const String &p_path) {
	ERR_FAIL_COND(running);
	sdp_path = p_path;
}

void VideoStreamer::set_use_async_readback(bool p_enabled) {
	ERR_FAIL_COND(running);
	use_async_readback = p_enabled;
}

Error VideoStreamer::start() {
	ERR_FAIL_COND_V(running, ERR_ALREADY_IN_USE);
	ERR_FAIL_COND_V_MSG(dest_host.is_empty(), ERR_UNCONFIGURED, "VideoStreamer: set_destination() must be called before start().");
	ERR_FAIL_COND_V_MSG(!source_texture.is_valid(), ERR_UNCONFIGURED, "VideoStreamer: set_source_texture() must be called before start().");

	RenderingDevice *rd = RenderingServer::get_singleton()->get_rendering_device();
	ERR_FAIL_NULL_V_MSG(rd, ERR_UNAVAILABLE, "VideoStreamer: no RenderingDevice available.");

	// Query the source texture for the authoritative dimensions and format.
	// Whatever was passed to configure() for width/height is ignored — using
	// the texture's real size is the only way to avoid stride mismatches.
	RenderingDevice::TextureFormat tex_fmt = rd->texture_get_format(source_texture);
	AVPixelFormat input_pix_fmt = _rd_format_to_av(tex_fmt.format);
	ERR_FAIL_COND_V_MSG(input_pix_fmt == AV_PIX_FMT_NONE, ERR_UNAVAILABLE,
			vformat("VideoStreamer: unsupported source texture format (%d). Only RGBA8/BGRA8/RGB8 are handled in Phase 1.", int(tex_fmt.format)));

	const int src_w = int(tex_fmt.width);
	const int src_h = int(tex_fmt.height);
	ERR_FAIL_COND_V_MSG(src_w <= 0 || src_h <= 0, ERR_INVALID_PARAMETER, "VideoStreamer: source texture has zero size.");
	ERR_FAIL_COND_V_MSG((src_w & 1) || (src_h & 1), ERR_INVALID_PARAMETER,
			vformat("VideoStreamer: source texture dimensions must be even for NV12 (got %dx%d).", src_w, src_h));

	if ((width > 0 && width != src_w) || (height > 0 && height != src_h)) {
		WARN_PRINT(vformat("VideoStreamer: configure() w/h (%dx%d) ignored; using source texture size %dx%d.",
				width, height, src_w, src_h));
	}
	width = src_w;
	height = src_h;
	print_line(vformat("VideoStreamer: starting %dx%d @ %d fps, %d kbps, format=%d", width, height, fps, bitrate_kbps, int(tex_fmt.format)));

	impl = memnew(VideoStreamerImpl);
	impl->width = width;
	impl->height = height;
	impl->fps = fps;
	impl->bitrate_kbps = bitrate_kbps;
	impl->input_pix_fmt = input_pix_fmt;
	impl->input_stride = width * av_get_bits_per_pixel(av_pix_fmt_desc_get(input_pix_fmt)) / 8;

	const char *encoder_name = (codec == CODEC_HEVC) ? "hevc_nvenc" : "h264_nvenc";
	impl->codec = avcodec_find_encoder_by_name(encoder_name);
	if (!impl->codec) {
		ERR_PRINT(vformat("VideoStreamer: NVENC encoder '%s' not available. Is ffmpeg built with --enable-nvenc and is libnvidia-encode installed?", encoder_name));
		stop();
		return ERR_UNAVAILABLE;
	}

	impl->codec_ctx = avcodec_alloc_context3(impl->codec);
	ERR_FAIL_NULL_V(impl->codec_ctx, ERR_CANT_CREATE);
	impl->codec_ctx->width = width;
	impl->codec_ctx->height = height;
	impl->codec_ctx->time_base = AVRational{ 1, fps };
	impl->codec_ctx->framerate = AVRational{ fps, 1 };
	impl->codec_ctx->pix_fmt = AV_PIX_FMT_NV12;
	impl->codec_ctx->bit_rate = int64_t(bitrate_kbps) * 1000;
	impl->codec_ctx->rc_max_rate = impl->codec_ctx->bit_rate;
	impl->codec_ctx->rc_buffer_size = impl->codec_ctx->bit_rate / 2;
	impl->codec_ctx->gop_size = fps * 2;
	impl->codec_ctx->max_b_frames = 0;
	impl->codec_ctx->thread_count = 1;

	// RTP muxer wants parameter sets out-of-band in extradata so it can
	// advertise them in the SDP as sprop-vps/sps/pps. NVENC, unlike x264,
	// does NOT populate extradata during avcodec_open2 — it only fills it
	// after encoding the first frame. We work around that below by encoding
	// one dummy frame before initializing the muxer.
	impl->codec_ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

	av_opt_set(impl->codec_ctx->priv_data, "preset", "p1", 0);
	av_opt_set(impl->codec_ctx->priv_data, "tune", "ull", 0);
	av_opt_set(impl->codec_ctx->priv_data, "zerolatency", "1", 0);
	av_opt_set(impl->codec_ctx->priv_data, "rc", "cbr", 0);
	av_opt_set(impl->codec_ctx->priv_data, "delay", "0", 0);

	int ret = avcodec_open2(impl->codec_ctx, impl->codec, nullptr);
	if (ret < 0) {
		_ff_log("avcodec_open2", ret);
		stop();
		return ERR_CANT_CREATE;
	}

	impl->frame = av_frame_alloc();
	ERR_FAIL_NULL_V(impl->frame, ERR_CANT_CREATE);
	impl->frame->format = AV_PIX_FMT_NV12;
	impl->frame->width = width;
	impl->frame->height = height;
	ret = av_frame_get_buffer(impl->frame, 0);
	if (ret < 0) {
		_ff_log("av_frame_get_buffer", ret);
		stop();
		return ERR_CANT_CREATE;
	}

	impl->packet = av_packet_alloc();
	ERR_FAIL_NULL_V(impl->packet, ERR_CANT_CREATE);

	impl->sws_ctx = sws_getContext(width, height, input_pix_fmt,
			width, height, AV_PIX_FMT_NV12,
			SWS_BILINEAR, nullptr, nullptr, nullptr);
	ERR_FAIL_NULL_V(impl->sws_ctx, ERR_CANT_CREATE);

	// --- Prime extradata: encode one black frame and discard the packets so
	// NVENC populates codec_ctx->extradata with VPS/SPS/PPS. ---
	{
		ret = av_frame_make_writable(impl->frame);
		if (ret < 0) {
			_ff_log("av_frame_make_writable", ret);
			stop();
			return ERR_CANT_CREATE;
		}
		// NV12 black: Y = 0, UV = 128.
		memset(impl->frame->data[0], 0, impl->frame->linesize[0] * height);
		memset(impl->frame->data[1], 128, impl->frame->linesize[1] * (height / 2));
		impl->frame->pts = 0;
		ret = avcodec_send_frame(impl->codec_ctx, impl->frame);
		if (ret < 0) {
			_ff_log("avcodec_send_frame (priming)", ret);
			stop();
			return ERR_CANT_CREATE;
		}
		while (true) {
			int rret = avcodec_receive_packet(impl->codec_ctx, impl->packet);
			if (rret == AVERROR(EAGAIN) || rret == AVERROR_EOF) {
				break;
			}
			if (rret < 0) {
				_ff_log("avcodec_receive_packet (priming)", rret);
				break;
			}
			av_packet_unref(impl->packet);
		}
		if (impl->codec_ctx->extradata_size <= 0) {
			WARN_PRINT("VideoStreamer: encoder did not produce extradata after priming; SDP will lack sprop-vps/sps/pps.");
		} else {
			print_line(vformat("VideoStreamer: extradata primed (%d bytes).", impl->codec_ctx->extradata_size));
		}
	}

	String url = vformat("rtp://%s:%d?pkt_size=1316", dest_host, dest_port);
	ret = avformat_alloc_output_context2(&impl->fmt_ctx, nullptr, "rtp", url.utf8().get_data());
	if (ret < 0 || !impl->fmt_ctx) {
		_ff_log("avformat_alloc_output_context2", ret);
		stop();
		return ERR_CANT_CREATE;
	}

	impl->stream = avformat_new_stream(impl->fmt_ctx, nullptr);
	ERR_FAIL_NULL_V(impl->stream, ERR_CANT_CREATE);
	impl->stream->time_base = impl->codec_ctx->time_base;
	ret = avcodec_parameters_from_context(impl->stream->codecpar, impl->codec_ctx);
	if (ret < 0) {
		_ff_log("avcodec_parameters_from_context", ret);
		stop();
		return ERR_CANT_CREATE;
	}

	ret = avio_open(&impl->fmt_ctx->pb, url.utf8().get_data(), AVIO_FLAG_WRITE);
	if (ret < 0) {
		_ff_log("avio_open", ret);
		stop();
		return ERR_CANT_CREATE;
	}

	ret = avformat_write_header(impl->fmt_ctx, nullptr);
	if (ret < 0) {
		_ff_log("avformat_write_header", ret);
		stop();
		return ERR_CANT_CREATE;
	}

	// Generate and persist the SDP so a receiver (ffplay/VLC) can decode the stream.
	{
		char sdp_buf[4096];
		AVFormatContext *ctxs[1] = { impl->fmt_ctx };
		if (av_sdp_create(ctxs, 1, sdp_buf, sizeof(sdp_buf)) == 0) {
			String sdp_str = String::utf8(sdp_buf);
			print_line("VideoStreamer SDP:\n" + sdp_str);
			Ref<FileAccess> f = FileAccess::open(sdp_path, FileAccess::WRITE);
			if (f.is_valid()) {
				f->store_string(sdp_str);
				print_line(vformat("VideoStreamer: SDP written to %s", sdp_path));
			} else {
				WARN_PRINT(vformat("VideoStreamer: could not write SDP to %s", sdp_path));
			}
		}
	}

	// Reset PTS so the first user-supplied frame starts at 0 (the priming frame is discarded).
	impl->pts_counter = 0;

	impl->worker.start(_worker_thread_func, impl);

	running = true;
	return OK;
}

void VideoStreamer::stop() {
	if (!impl) {
		running = false;
		return;
	}

	if (impl->worker.is_started()) {
		impl->signal_stop();
		impl->worker.wait_to_finish();
	}

	if (impl->sws_ctx) {
		sws_freeContext(impl->sws_ctx);
		impl->sws_ctx = nullptr;
	}
	if (impl->packet) {
		av_packet_free(&impl->packet);
	}
	if (impl->frame) {
		av_frame_free(&impl->frame);
	}
	if (impl->fmt_ctx) {
		if (impl->fmt_ctx->pb) {
			avio_closep(&impl->fmt_ctx->pb);
		}
		avformat_free_context(impl->fmt_ctx);
		impl->fmt_ctx = nullptr;
	}
	if (impl->codec_ctx) {
		avcodec_free_context(&impl->codec_ctx);
	}

	memdelete(impl);
	impl = nullptr;
	running = false;
}

void VideoStreamer::capture_frame(uint64_t current_barcode_ts) {
	ERR_FAIL_COND(!running);

	TracableFrame frame;
	frame.barcode_ts = std::chrono::time_point<std::chrono::system_clock,
			std::chrono::milliseconds>(std::chrono::milliseconds(current_barcode_ts));
	frame.capture_start = std::chrono::system_clock::now();
	{
		MutexLock<BinaryMutex> lock(impl->pending_dispatch_mutex);
		impl->pending_dispatch.push_back(frame);
	}
	RenderingServer::get_singleton()->call_on_render_thread(
			callable_mp(this, &VideoStreamer::_dispatch_capture));
}

void VideoStreamer::_dispatch_capture() {
	if (!running || !impl) {
		return;
	}
	RenderingDevice *rd = RenderingServer::get_singleton()->get_rendering_device();
	if (!rd) {
		return;
	}

	TracableFrame frame;
	{
		MutexLock<BinaryMutex> lock(impl->pending_dispatch_mutex);
		if (impl->pending_dispatch.empty()) {
			return;
		}
		frame = impl->pending_dispatch.front();
		impl->pending_dispatch.pop_front();
	}
	frame.dispatch = std::chrono::system_clock::now();

	if (use_async_readback) {
		frame.async_issued = std::chrono::system_clock::now();
		{
			MutexLock<BinaryMutex> lock(impl->pending_readback_mutex);
			impl->pending_readback.push_back(frame);
		}
		rd->texture_get_data_async(source_texture, 0,
				callable_mp(this, &VideoStreamer::_on_frame_ready));
	} else {
		// Sync path: blocks the render thread until the GPU finishes the copy.
		frame.async_issued = std::chrono::system_clock::now();
		PackedByteArray data = rd->texture_get_data(source_texture, 0);
		frame.readback_done = std::chrono::system_clock::now();
		frame.data = data;
		impl->push_frame(frame);
	}
}

void VideoStreamer::_on_frame_ready(const PackedByteArray &p_data) {
	if (!running || !impl) {
		return;
	}

	TracableFrame frame;
	{
		MutexLock<BinaryMutex> lock(impl->pending_readback_mutex);
		if (impl->pending_readback.empty()) {
			return;
		}
		frame = impl->pending_readback.front();
		impl->pending_readback.pop_front();
	}
	frame.readback_done = std::chrono::system_clock::now();
	frame.data = p_data;
	impl->push_frame(frame);
}

int VideoStreamer::get_dropped_frame_count() const {
	if (!impl) {
		return 0;
	}
	return impl->dropped_frames.load(std::memory_order_relaxed);
}

void VideoStreamer::_bind_methods() {
	ClassDB::bind_method(D_METHOD("configure", "width", "height", "fps", "bitrate_kbps", "codec"), &VideoStreamer::configure, DEFVAL(CODEC_HEVC));
	ClassDB::bind_method(D_METHOD("set_destination", "host", "port"), &VideoStreamer::set_destination);
	ClassDB::bind_method(D_METHOD("set_source_texture", "texture"), &VideoStreamer::set_source_texture);
	ClassDB::bind_method(D_METHOD("set_sdp_path", "path"), &VideoStreamer::set_sdp_path);
	ClassDB::bind_method(D_METHOD("set_use_async_readback", "enabled"), &VideoStreamer::set_use_async_readback);
	ClassDB::bind_method(D_METHOD("get_use_async_readback"), &VideoStreamer::get_use_async_readback);
	ClassDB::bind_method(D_METHOD("start"), &VideoStreamer::start);
	ClassDB::bind_method(D_METHOD("stop"), &VideoStreamer::stop);
	ClassDB::bind_method(D_METHOD("capture_frame", "current_barcode_ts"), &VideoStreamer::capture_frame);
	ClassDB::bind_method(D_METHOD("is_running"), &VideoStreamer::is_running);
	ClassDB::bind_method(D_METHOD("get_dropped_frame_count"), &VideoStreamer::get_dropped_frame_count);

	BIND_ENUM_CONSTANT(CODEC_HEVC);
	BIND_ENUM_CONSTANT(CODEC_H264);
}

VideoStreamer::VideoStreamer() {}

VideoStreamer::~VideoStreamer() {
	stop();
}
