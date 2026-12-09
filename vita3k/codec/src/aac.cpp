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

#define DEBUG

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>

#include <libavcodec/codec_internal.h>
}

#include <util/log.h>

#include <atomic>

AacDecoderState::AacDecoderState(uint32_t sample_rate, uint32_t channels)
    : out_channels(channels)
    , out_sample_rate(static_cast<int>(sample_rate)) {
    codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
    assert(codec);

    context = avcodec_alloc_context3(codec);
    assert(context);

    frame = av_frame_alloc();

    context->codec_type = AVMEDIA_TYPE_AUDIO;
    av_channel_layout_default(&context->ch_layout, channels);
    context->sample_rate = sample_rate;

    int err = avcodec_open2(context, codec, nullptr);
    assert(err == 0);

    swr = nullptr;

    // Configure the resampler for the layout and rate the stream starts with. receive() reconfigures
    // it if the decoder later reports different ones (HE-AAC/SBR doubles both).
    if (!configure_resampler(channels))
        LOG_WARN("AAC resampler initial configuration failed.");
}

bool AacDecoderState::configure_resampler(uint32_t in_channels) {
    if (in_channels == 0 || out_channels == 0 || out_sample_rate <= 0)
        return false;

    AVChannelLayout in_layout{};
    AVChannelLayout out_layout{};
    av_channel_layout_default(&in_layout, static_cast<int>(in_channels));
    av_channel_layout_default(&out_layout, static_cast<int>(out_channels));

    SwrContext *fresh = nullptr;
    // Both sides use out_sample_rate. The decoder hands over whole frames already at the rate
    // the guest declared, so no rate conversion is wanted here: telling swr that SBR frames
    // arrive at a higher rate would make it halve the sample count and play twice as fast.
    // What SBR does change is the channel count, which the input layout above follows.
    const int alloc_ret = swr_alloc_set_opts2(&fresh,
        &out_layout, AV_SAMPLE_FMT_S16, out_sample_rate,
        &in_layout, AV_SAMPLE_FMT_FLTP, out_sample_rate,
        0, nullptr);

    av_channel_layout_uninit(&in_layout);
    av_channel_layout_uninit(&out_layout);

    if (alloc_ret < 0 || !fresh) {
        LOG_WARN("AAC resampler allocation failed: {}.", log_hex(static_cast<uint32_t>(alloc_ret)));
        return false;
    }

    const int init_ret = swr_init(fresh);
    if (init_ret < 0) {
        LOG_WARN("AAC resampler init failed: {}.", log_hex(static_cast<uint32_t>(init_ret)));
        swr_free(&fresh);
        return false;
    }

    // Swap in the new context only once it is usable, so a failure leaves the old one working.
    swr_free(&swr);
    swr = fresh;
    swr_in_channels = in_channels;

    return true;
}

AacDecoderState::~AacDecoderState() {
    av_frame_free(&frame);
    swr_free(&swr);
}

uint32_t AacDecoderState::get(DecoderQuery query) {
    switch (query) {
    // These answer "what does this decoder hand the caller", which is the resampler's output
    // configuration, not the decoder context's input configuration.
    //
    // SBR makes those two differ: the context can switch to twice the channels and twice the rate
    // the guest declared, while the resampler keeps emitting the declared layout. Reporting the
    // context's values made the caller size the PCM as twice the bytes that were really written, so
    // its read pointer ran ahead of the data -- the half-speed voice.
    //
    // Both queries report the output side so they stay consistent with each other; answering one
    // side's channels and the other side's rate would describe a configuration that does not exist.
    case DecoderQuery::CHANNELS: return out_channels;
    case DecoderQuery::BIT_RATE: return context->bit_rate;
    case DecoderQuery::SAMPLE_RATE: return static_cast<uint32_t>(out_sample_rate > 0 ? out_sample_rate : 0);
    default:
        return 0;
    }
}

bool AacDecoderState::send(const uint8_t *data, uint32_t size) {
    AVPacket *packet = av_packet_alloc();
    packet->data = const_cast<uint8_t *>(data);
    packet->size = size;

    av_frame_unref(frame);
    frame_feedable = false;

    const FFCodec *ff_codec = ffcodec(codec);
    int got_frame = 0;
    const int len = ff_codec->cb.decode(context, frame, &got_frame, packet);

    av_packet_free(&packet);

    if (len < 0) {
        LOG_WARN("Error sending Aac packet: {}.", codec_error_name(len));
        return false;
    }

    es_size_used = static_cast<uint32_t>(len);

    // The decoder consumed the packet but produced no frame. That is not a valid frame to hand
    // to receive(): doing so would push whatever the AVFrame still holds. Report success so the
    // caller advances the ES pointer, but leave frame_feedable false so receive() has nothing
    // to convert.
    if (!got_frame || frame->nb_samples <= 0) {
        LOG_WARN_ONCE("AAC packet produced no frame (len={}, got_frame={}).", len, got_frame);
        return true;
    }

    // A complete frame is available for the next receive().
    frame_feedable = true;

    // HE-AAC/SBR makes the decoder report twice the channels and twice the sample rate it started
    // with. swr must be told both, otherwise it reads only the first plane and quietly discards the
    // rest, and it emits one output sample per input sample so the audio comes out twice as long.
    // The output side stays pinned to the guest's declared layout and rate either way.
    const uint32_t in_channels = static_cast<uint32_t>(frame->ch_layout.nb_channels);
    if (in_channels > 0 && in_channels != swr_in_channels) {
        if (!configure_resampler(in_channels)) {
            // Keep the frame. Whatever swr already holds is still valid for the old layout, and
            // dropping the packet would be a bigger loss than converting it with the old setup.
            LOG_WARN_ONCE("AAC layout changed to {} channel(s); resampler stays at {}.",
                in_channels, swr_in_channels);
        }
    }

    return true;
}

void AacDecoderState::flush() {
    DecoderState::flush();

    // libavcodec is now reset, but the resampler still holds samples decoded from the previous
    // stream. Rebuilding it drops that backlog and returns it to the guest's declared layout, so
    // the next stream starts from a known state instead of inheriting the previous one's channel
    // count.
    //
    // A failed rebuild leaves the old context, and therefore the stale audio, in place. That is
    // reported rather than silently assumed to have worked: the decoder stays usable, but its
    // next output may carry audio from the stream that was just cleared. Neither the rate nor the
    // output layout is changed here -- configure_resampler() derives both from the guest's
    // declaration, and SBR only widens the input side.
    if (!configure_resampler(out_channels))
        LOG_WARN("AAC resampler reset failed; stale audio may carry over.");

    frame_feedable = false;
    av_frame_unref(frame);
}

bool AacDecoderState::has_drainable_output() const {
    if (frame_feedable)
        return true;
    if (!swr)
        return false;
    // swr_get_delay() expresses the delay in units of the given base, so the base has to be a rate
    // the resampler actually converts between. configure_resampler() builds every context with
    // out_sample_rate on both sides, so that is the right base; using context->sample_rate would
    // be wrong, because an HE-AAC/SBR stream can make libavcodec report a different rate than the
    // one the guest declared.
    const int base = out_sample_rate > 0 ? out_sample_rate : 48000;
    return swr_get_delay(swr, base) > 0;
}

bool AacDecoderState::receive(uint8_t *data, DecoderSize *size) {
    // No resampler: the initial configuration failed and no replacement has been built since.
    // Every path below would dereference swr, so refuse the call instead. Reporting zero samples
    // and success keeps the caller's drain loop from spinning -- the counter is not bumped, so it
    // stops after this call -- while still distinguishing "no audio can be produced" from the
    // conversion failure below, which the caller must treat as an API error.
    if (!swr) {
        LOG_WARN_ONCE("AAC receive called without a usable resampler; no audio produced.");
        if (size)
            size->samples = 0;
        return true;
    }

    // swr_convert's out_count counts sample *frames* (one sample per channel), not interleaved
    // bytes, so the bytes a frame occupies are frames * channels * sizeof(int16_t).
    const uint32_t channels = out_channels ? out_channels : 1;
    const uint32_t bytes_per_frame = sizeof(int16_t) * channels;

    // A feedable frame is the only case where the AVFrame describes real audio. send() calls
    // av_frame_unref() before decoding, which resets format to -1, so the assertion below belongs
    // inside this branch -- check it unconditionally and a perfectly normal drain call (no new
    // frame, waiting for the resampler's backlog) would trip it in a debug build.
    const bool has_frame = frame_feedable && frame->nb_samples > 0;
    if (has_frame) {
        assert(frame->format == AV_SAMPLE_FMT_FLTP);
    }

    const uint32_t frame_frames = has_frame ? static_cast<uint32_t>(frame->nb_samples) : 0;

    // How many sample frames the caller's buffer can take. This limits only the output side, and
    // it must NOT be clamped to this frame's own length: when the resampler still holds audio from
    // earlier frames it can legitimately produce more than one frame in a single call. Clamping to
    // frame_frames there left the backlog un-drainable, so a voice played only its opening.
    uint32_t fits;
    if (output_capacity == UINT32_MAX) {
        // Unknown capacity: allow the frame plus whatever is already queued. The base rate must
        // match what swr was configured with; see has_drainable_output().
        const int base = out_sample_rate > 0 ? out_sample_rate : 48000;
        const int64_t pending = swr_get_delay(swr, base);
        const uint32_t pending_frames = pending > 0
            ? static_cast<uint32_t>(std::min<int64_t>(pending, INT32_MAX))
            : 0;
        fits = frame_frames + pending_frames + 0x100;
        // Saturate rather than wrap: swr_convert() takes an int out_count.
        fits = std::min<uint32_t>(fits, INT32_MAX);
    } else {
        fits = bytes_per_frame ? (output_capacity / bytes_per_frame) : 0;
        fits = std::min<uint32_t>(fits, INT32_MAX);
    }

    uint32_t produced = 0;
    bool ok = true;

    if (data) {
        // swr_convert's in_count and out_count are independent: supplying more input than the
        // output can take makes the resampler buffer the remainder and return it later. So the
        // *whole* frame is handed over every time -- reducing in_count to match out_count would
        // silently drop the tail, because the next send() replaces the frame.
        //
        // A null input with in_count 0 asks the resampler to emit what it still holds. That is how
        // the tail of a stream is drained once no more packets arrive.
        const uint8_t **input = nullptr;
        int input_frames = 0;
        if (has_frame) {
            input = const_cast<const uint8_t **>(frame->extended_data);
            input_frames = static_cast<int>(frame_frames);
        }

        if (fits > 0) {
            const int converted = swr_convert(swr, &data, static_cast<int>(fits), input, input_frames);
            if (converted < 0) {
                // A real conversion failure. Report it rather than returning "no more audio",
                // which the caller cannot tell apart from a normal end of data.
                LOG_WARN("AAC resample failed: {}.", log_hex(static_cast<uint32_t>(converted)));
                ok = false;
            } else {
                // The frame has been handed to the resampler, so it must not be fed again. The
                // decision is whether the call ran, not how many samples came out: a successful
                // conversion of zero frames still took the input, and swr keeps it.
                //
                // Clearing this before the convert dropped the frame entirely whenever no output
                // space was available, because the convert never ran and the next send() then
                // unrefs the frame.
                if (has_frame)
                    frame_feedable = false;
                produced = static_cast<uint32_t>(converted);

                // The call ran, so it did something even when it produced no samples: it either
                // took the input frame or asked swr to emit from its backlog. Report that through
                // the counter, because has_drainable_output() cannot distinguish it -- both before
                // and after this call the resampler may hold a backlog, so its value is unchanged
                // even though a frame was consumed here.
                progress_count++;
            }
        }
    }
    else if (size) {
        // Query path: report the frame's own sample count without consuming it.
        produced = frame_frames;
    }

    if (size) {
        size->samples = produced;
    }


    return ok;
}

uint32_t AacDecoderState::get_es_size() {
    return es_size_used;
}
