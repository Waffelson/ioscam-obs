#pragma once
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
}
#include <cstring>

// Декодер H.264/HEVC с настройками минимальной задержки (без frame-threading, без B-кадров).
struct Decoder {
	AVCodecContext *ctx = nullptr;
	AVPacket *pkt = nullptr;
	AVFrame *frame = nullptr;

	bool open(bool hevc)
	{
		close();
		const AVCodec *codec = avcodec_find_decoder(hevc ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264);
		if (!codec)
			return false;
		ctx = avcodec_alloc_context3(codec);
		if (!ctx)
			return false;
		ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
		ctx->flags2 |= AV_CODEC_FLAG2_FAST;
		ctx->thread_type = FF_THREAD_SLICE;
		ctx->thread_count = 4;
		if (avcodec_open2(ctx, codec, nullptr) < 0) {
			close();
			return false;
		}
		pkt = av_packet_alloc();
		frame = av_frame_alloc();
		return pkt && frame;
	}

	void close()
	{
		if (frame)
			av_frame_free(&frame);
		if (pkt)
			av_packet_free(&pkt);
		if (ctx)
			avcodec_free_context(&ctx);
	}

	template<class F> void decode(const uint8_t *data, size_t n, F &&on_frame)
	{
		if (!ctx || n == 0)
			return;
		if (av_new_packet(pkt, (int)n) < 0)
			return;
		memcpy(pkt->data, data, n);
		int r = avcodec_send_packet(ctx, pkt);
		av_packet_unref(pkt);
		if (r < 0)
			return;
		while (avcodec_receive_frame(ctx, frame) >= 0) {
			on_frame(frame);
			av_frame_unref(frame);
		}
	}
};
