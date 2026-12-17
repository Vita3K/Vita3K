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
    if (err < 0) {
        LOG_WARN("AAC decoder failed to open: {}.", log_hex(static_cast<uint32_t>(err)));
        // Nothing below works without an open codec: receive() would call avcodec_send_packet on a
        // context that was never opened. Leaving it to the assert() is not enough, because Release
        // compiles asserts out -- and the resampler can still be configured at this layout and rate,
        // so building it would make is_usable() report a working decoder for a dead context.
        // swr stays null and resampler_broken stays set, so the creation export refuses the handle
        // instead of registering it.
        resampler_broken = true;
        return;
    }

    swr = nullptr;

    // Configure the resampler for the layout and rate the stream starts with. receive() reconfigures
    // it if the decoder later reports different ones (HE-AAC/SBR doubles both).
    // Nothing has been decoded yet, so the declared rate is the only rate known; send() rebuilds
    // this as soon as a frame arrives at a different one.
    if (!configure_resampler(channels))
        LOG_WARN("AAC resampler initial configuration failed.");
    // Marked broken, not merely left with swr == nullptr: the flag is what receive() checks before
    // it hands a frame to a resampler that was never configured, so leaving it clear would let the
    // first packet through and fail further from the cause. configure_resampler() clears it on success,
    // which is also what makes a later rebuild able to recover the decoder.
    if (!swr)
        resampler_broken = true;
}

bool AacDecoderState::is_usable() const {
    // Both halves matter. swr is null when the constructor could not build one at all; resampler_broken
    // is set when a rebuild for a new layout failed, which leaves the old context in place but reading
    // the wrong number of planes. Either way nothing here can convert a frame correctly.
    return !resampler_broken && swr != nullptr;
}

bool AacDecoderState::configure_resampler(uint32_t in_channels) {
    if (in_channels == 0 || out_channels == 0 || out_sample_rate <= 0)
        return false;

    AVChannelLayout in_layout{};
    AVChannelLayout out_layout{};
    av_channel_layout_default(&in_layout, static_cast<int>(in_channels));
    av_channel_layout_default(&out_layout, static_cast<int>(out_channels));

    SwrContext *fresh = nullptr;
    // Pass-through: both sides use the declared rate, so the decoded sample count is handed out
    // unchanged and swr only performs the format and layout conversion.
    //
    // Converting to the declared rate was tried and reverted, because it silenced the voice in game.
    // The mechanism recorded at the time -- a decoder rate below the declared one, converted up past
    // the PCM budget -- does not hold for these streams: the observed SBR case reports *twice* the
    // declared rate, where the conversion halves the sample count instead of growing it, and the
    // budget works out to exactly one frame either way.
    //
    // The actual cause is downstream of this function. On a converting context swr_get_delay() keeps
    // reporting a residual after the resampler has already handed out every sample it will produce,
    // so has_drainable_output() stays true with nothing left to drain. The caller's pre-send drain
    // breaks out of the whole Decode call when a drain writes no PCM, so no further packets were ever
    // sent and the stream went silent after the first frame. Keeping the rate pinned on both sides
    // avoids that because a non-converting context reports a delay of zero throughout -- that is why
    // this arrangement works, not the budget argument.
    //
    // Restoring the conversion therefore needs has_drainable_output() reworked to answer "would
    // receive() deliver anything", which a nonzero delay cannot answer. Until that is done and
    // verified, the declared rate stays on both sides.
    const int input_rate = out_sample_rate;
    const int alloc_ret = swr_alloc_set_opts2(&fresh,
        &out_layout, AV_SAMPLE_FMT_S16, out_sample_rate,
        &in_layout, AV_SAMPLE_FMT_FLTP, input_rate,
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
    // A context that just initialised is by definition usable again, so stop reporting the failure.
    // Without this, a decoder whose first layout failed would stay refused for ever even after a later
    // frame rebuilt the resampler successfully.
    resampler_broken = false;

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
    // The resampler failed to rebuild for a layout change, so its input side no longer matches what
    // the stream produces. Taking another packet would either convert the wrong layout or leave the
    // frame unconvertible; reporting failure lets the caller stop instead of emitting wrong audio.
    if (resampler_broken) {
        LOG_WARN_ONCE("AAC send refused: the resampler is broken for this stream's layout.");
        return false;
    }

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
    // One line per stream, so a playthrough says what the decoder actually produced: the declared
    // rate the guest asked for, the rate and layout libavcodec reports, and how many samples a frame
    // carries. That is the evidence this question needs -- whether the reported rate and the sample
    // count describe the same duration -- and it cannot be settled from the repository alone.
    if (!stream_info_logged) {
        stream_info_logged = true;
        LOG_WARN("AAC stream: declared {} Hz / {} ch, decoder reports {} Hz / {} ch, {} samples/frame.",
            out_sample_rate, out_channels, frame->sample_rate, frame->ch_layout.nb_channels,
            frame->nb_samples);
    }

    if (in_channels > 0 && in_channels != swr_in_channels) {
        if (!configure_resampler(in_channels)) {
            // The frame's layout differs from what swr reads, and the rebuild that would have made
            // them agree failed. Keeping the old context and converting anyway is not a safe
            // fallback: it would read the wrong number of planes, so the audio would be wrong in a
            // way nobody notices, or swr would read planes the frame does not have.
            //
            // Declare the decoder broken instead. The frame is kept so receive() can drain whatever
            // the old context still holds (that audio is valid -- it belongs to the previous layout),
            // but no further packet is taken, so the mismatch cannot be converted.
            LOG_WARN("AAC input changed to {} channel(s) and the resampler could not be rebuilt; "
                     "decoder disabled.",
                in_channels);
            frame_feedable = false;
            resampler_broken = true;
            return false;
        }
    }

    return true;
}

bool AacDecoderState::flush() {
    DecoderState::flush();

    // A clear starts a new stream, so the next one logs its own numbers.
    stream_info_logged = false;

    // libavcodec is now reset, but the resampler still holds samples decoded from the previous
    // stream. Rebuilding it drops that backlog and returns it to the guest's declared layout, so
    // the next stream starts from a known state instead of inheriting the previous one's channel
    // count.
    //
    // A failed rebuild leaves the old context, and therefore the stale audio, in place. That is not
    // acceptable for a clear: the whole point is that the next stream must not inherit this one.
    //
    // The decoder is therefore marked broken on failure rather than merely warned about. Broken means
    // send() refuses packets and receive() emits nothing, so whatever the old context still holds is
    // never handed out as if it belonged to the new stream. Only a successful rebuild clears it --
    // and a successful rebuild is exactly the state a new stream should start from, because
    // configure_resampler() derives both layout and rate from the guest's declaration.
    //
    // Rebuilding returns the output side to the declared layout and rate; the input side is reset to
    // the declared rate too, and send() rebuilds it again as soon as a frame arrives at another.
    if (configure_resampler(out_channels)) {
        resampler_broken = false;
    } else {
        LOG_WARN("AAC resampler reset failed; decoder disabled until it can be rebuilt.");
        resampler_broken = true;
    }

    frame_feedable = false;
    av_frame_unref(frame);

    // Propagate the rebuild result. Both branches above have already dropped the backlog (the
    // resampler was rebuilt, or the decoder was marked broken so it can never emit again), so a
    // false return never means "stale audio may still come out". It means the decoder needs to be
    // recreated before it can decode again, which the guest can only find out if the clear says so.
    return !resampler_broken;
}

bool AacDecoderState::has_drainable_output() const {
    if (frame_feedable)
        return true;
    if (!swr)
        return false;
    // A broken resampler cannot emit anything: receive() returns zero samples and leaves
    // progress_count alone. Letting this query stay true would hand the caller "success with
    // nothing produced", which its drain loop reads as "come back later" -- and it never reaches
    // send(), so the failure that caused the break is never reported. Reporting no drainable
    // output instead makes the next call fall through to send(), which is where the broken state
    // is surfaced. A successful clear rebuilds the resampler and clears the flag, so normal
    // draining comes back with it.
    if (resampler_broken)
        return false;
    // swr_get_delay() expresses the delay in units of the given base, and the delay is held on the
    // output side, so the base is the output rate. configure_resampler() pins that side to
    // out_sample_rate; context->sample_rate would be the decoder's own rate, which an HE-AAC/SBR
    // stream reports as twice the declared one.
    const int base = out_sample_rate > 0 ? out_sample_rate : 48000;
    return swr_get_delay(swr, base) > 0;
}

bool AacDecoderState::receive(uint8_t *data, DecoderSize *size) {
    // Two ways the resampler can be unusable. Neither can produce audio, and both report zero
    // samples with success: the counter is not bumped, so the caller's drain loop stops after this
    // call, and the failure is not confused with the conversion error below, which the caller has to
    // treat as an API failure.
    //
    //  - broken: a layout change could not be rebuilt into a matching context.
    //  - no swr at all: the initial configuration failed and nothing has replaced it since.
    if (resampler_broken || !swr) {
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
                // Count progress only for something that actually changed: an input frame taken
                // over by the resampler, or samples handed to the caller.
                //
                // Not merely "swr_convert succeeded". With no frame pending and no backlog, the
                // call still succeeds and returns 0 having done nothing at all; counting that made
                // the caller's drain loop see progress that did not exist, and since no output
                // advanced the caller's cursor either, it would loop on that empty call forever.
                const bool consumed_input = has_frame;
                if (has_frame)
                    frame_feedable = false;
                produced = static_cast<uint32_t>(converted);

                if (consumed_input || produced > 0)
                    progress_count++;
            }
        }
    } else if (size) {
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
