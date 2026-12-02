// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <codec/state.h>

#include <util/log.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cstring>

static void copy_yuv(const AVFrame *frame, uint8_t *dest, int width, int height, int pitch, bool planar) {
    av_image_copy_plane(dest, pitch, frame->data[0], frame->linesize[0], width, height);
    dest += pitch * height;

    const int chroma_pitch = pitch / 2;
    if (planar) {
        for (int plane = 1; plane <= 2; ++plane) {
            av_image_copy_plane(dest, chroma_pitch, frame->data[plane], frame->linesize[plane], width / 2, height / 2);
            dest += chroma_pitch * (height / 2);
        }
    } else {
        for (int row = 0; row < height / 2; ++row) {
            const auto *u = frame->data[1] + row * frame->linesize[1];
            const auto *v = frame->data[2] + row * frame->linesize[2];
            for (int x = 0; x < width / 2; ++x) {
                dest[2 * x] = u[x];
                dest[2 * x + 1] = v[x];
            }
            dest += 2 * chroma_pitch;
        }
    }
}

void copy_yuv_data_from_frame(AVFrame *frame, uint8_t *dest, const uint32_t width, const uint32_t height, bool is_p3) {
    copy_yuv(frame, dest, width, height, width, is_p3);
}

uint32_t H264DecoderState::buffer_size(DecoderSize size) {
    return size.width * size.height * 3 / 2;
}

uint32_t H264DecoderState::available_size() {
    std::lock_guard<std::mutex> lock(mutex);
    return buffer_size({ { static_cast<uint32_t>(context->width), static_cast<uint32_t>(context->height) } });
}

H264DecoderState::H264DecoderState(uint32_t width, uint32_t height) {
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec)
        return;
    parser = av_parser_init(codec->id);
    packet = av_packet_alloc();
    frame = av_frame_alloc();
    context = avcodec_alloc_context3(codec);
    if (!parser || !packet || !frame || !context)
        return;

    parser->flags |= PARSER_FLAG_COMPLETE_FRAMES;
    context->width = width;
    context->height = height;
    context->pkt_timebase = { 1, 90000 };
    context->apply_cropping = 0;
    const int result = avcodec_open2(context, codec, nullptr);
    if (result < 0)
        LOG_ERROR("Error opening H264 decoder: {}", codec_error_name(result));
}

bool H264DecoderState::initialized() const {
    return context && avcodec_is_open(context);
}

H264DecoderState::~H264DecoderState() {
    sws_freeContext(scaler);
    av_frame_free(&scaled);
    av_frame_free(&frame);
    av_packet_free(&packet);
    av_parser_close(parser);
    avcodec_free_context(&context);
}

int H264DecoderState::send(const uint8_t *data, int size, uint64_t pts, uint64_t dts) {
    // av_new_packet provides the zero padding required by the parser and a buffer
    // the decoder can retain when it queues the AU.
    int result = av_new_packet(packet, size);
    if (result < 0)
        return result;
    std::memcpy(packet->data, data, size);

    uint8_t *parsed_data;
    int parsed_size;
    result = av_parser_parse2(parser, context, &parsed_data, &parsed_size, packet->data, size,
        AV_NOPTS_VALUE, has_sei_clock ? AV_NOPTS_VALUE : 0, parser->cur_offset);
    if (result != size || parsed_size != size) {
        av_packet_unref(packet);
        return result < 0 ? result : AVERROR_INVALIDDATA;
    }

    if (!started)
        origin = dts;
    // Keep a relative HRD clock. A later explicit timestamp tags just that
    // picture, and must not move the SEI timeline for subsequent pictures.
    if (parser->dts_sync_point >= 0 && parser->dts != AV_NOPTS_VALUE && context->framerate.num > 0 && context->framerate.den > 0) {
        has_sei_clock = true;
        if (origin == UINT64_MAX)
            origin = av_rescale_q(1, av_inv_q(context->framerate), context->pkt_timebase);
        if (pts == UINT64_MAX && parser->pts != AV_NOPTS_VALUE)
            pts = origin + parser->pts;
        if (dts == UINT64_MAX)
            dts = origin + parser->dts;
    }
    packet->pts = pts == UINT64_MAX ? AV_NOPTS_VALUE : static_cast<int64_t>(pts);
    packet->dts = dts == UINT64_MAX ? AV_NOPTS_VALUE : static_cast<int64_t>(dts);
    result = avcodec_send_packet(context, packet);
    av_packet_unref(packet);
    return result;
}

int H264DecoderState::receive(const H264Output &output, H264Picture &picture) {
    if (!frame->buf[0]) {
        const int result = avcodec_receive_frame(context, frame);
        if (result < 0)
            return result;
    }

    // A fresh receive would drop this picture if an output allocation needs to be retried.
    const int result = copy_picture(output, picture);
    if (result != AVERROR(ENOMEM))
        av_frame_unref(frame);
    return result;
}

int H264DecoderState::copy_picture(const H264Output &output, H264Picture &picture) {
    const int width = std::min(frame->width, output.width);
    const int height = std::min(frame->height, output.height);
    const auto format = static_cast<AVPixelFormat>(frame->format);
    const AVFrame *source = frame;
    if (width != frame->width || height != frame->height || (format != AV_PIX_FMT_YUV420P && format != AV_PIX_FMT_YUVJ420P)) {
        const auto dest_format = format == AV_PIX_FMT_YUVJ420P ? format : AV_PIX_FMT_YUV420P;
        scaler = sws_getCachedContext(scaler, frame->width, frame->height, format, width, height, dest_format, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!scaler)
            return AVERROR(ENOMEM);

        // Scale into aligned host memory so SIMD stores cannot touch guest row padding.
        if (!scaled)
            scaled = av_frame_alloc();
        if (!scaled)
            return AVERROR(ENOMEM);
        if (!scaled->data[0] || scaled->width != width || scaled->height != height || scaled->format != dest_format) {
            av_frame_unref(scaled);
            scaled->width = width;
            scaled->height = height;
            scaled->format = dest_format;
            const int alloc_result = av_frame_get_buffer(scaled, 0);
            if (alloc_result < 0)
                return alloc_result;
        }
        const int rows = sws_scale(scaler, frame->data, frame->linesize, 0, frame->height, scaled->data, scaled->linesize);
        if (rows != height)
            return rows == AVERROR(ENOMEM) ? rows : AVERROR_INVALIDDATA;
        source = scaled;
    }

    copy_yuv(source, output.data, width, height, output.pitch, output.planar);
    picture.width = frame->width;
    picture.height = frame->height;
    picture.crop_left = static_cast<uint32_t>(frame->crop_left);
    picture.crop_right = static_cast<uint32_t>(frame->crop_right);
    picture.crop_top = static_cast<uint32_t>(frame->crop_top);
    picture.crop_bottom = static_cast<uint32_t>(frame->crop_bottom);
    picture.pts = frame->pts == AV_NOPTS_VALUE ? UINT64_MAX : static_cast<uint64_t>(frame->pts);
    return 0;
}

static H264Result decode_error(int result) {
    LOG_WARN("Error decoding H264 picture: {}", codec_error_name(result));
    return result == AVERROR(ENOMEM) ? H264Result::OutOfMemory : H264Result::InvalidStream;
}

static H264Result picture_result(int result) {
    if (result >= 0)
        return H264Result::Picture;
    if (result == AVERROR(EAGAIN) || result == AVERROR_EOF)
        return H264Result::NoPicture;
    return decode_error(result);
}

H264Result H264DecoderState::decode(const uint8_t *data, int size, uint64_t pts, uint64_t dts, const H264Output &output, H264Picture &picture) {
    std::lock_guard<std::mutex> lock(mutex);
    if (draining && !frame->buf[0])
        reset();

    // If output is already available, the caller can collect it and retry
    // the same AU. Only parse that AU once the decoder needs input.
    const int pending = receive(output, picture);
    if (pending == 0)
        return H264Result::RetryWithPicture;
    if (pending != AVERROR(EAGAIN))
        return picture_result(pending);

    const int result = send(data, size, pts, dts);
    if (result < 0)
        return decode_error(result);
    started = true;
    return picture_result(receive(output, picture));
}

H264Result H264DecoderState::stop(const H264Output &output, H264Picture &picture) {
    std::lock_guard<std::mutex> lock(mutex);
    if (!started)
        return H264Result::NoPicture;
    if (!draining) {
        const int result = avcodec_send_packet(context, nullptr);
        if (result == AVERROR_EOF) {
            reset();
            return H264Result::NoPicture;
        }
        if (result < 0 && result != AVERROR(EAGAIN))
            return decode_error(result);
        draining = result == 0;
    }
    const int result = receive(output, picture);
    if (result == AVERROR_EOF)
        reset();
    return picture_result(result);
}

void H264DecoderState::reset() {
    avcodec_flush_buffers(context);
    av_frame_unref(frame);
    started = false;
    draining = false;
    // Re-seeding the complete-AU parser on the next timed picture preserves
    // SPS/PPS for a new GOP which does not repeat its parameter sets.
    has_sei_clock = false;
    origin = UINT64_MAX;
}

void H264DecoderState::flush() {
    std::lock_guard<std::mutex> lock(mutex);
    reset();
}
