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

#include "SceAudiodecUser.h"

#include <audio/state.h>
#include <codec/state.h>
#include <kernel/state.h>
#include <util/lock_and_find.h>
#include <util/tracy.h>

TRACY_MODULE_NAME(SceAudiodecUser);

enum {
    SCE_AUDIODEC_ERROR_API_FAIL = 0x807F0000,
    SCE_AUDIODEC_ERROR_INVALID_TYPE = 0x807F0001,
    SCE_AUDIODEC_ERROR_NOT_INITIALIZED = 0x807F0005,
    SCE_AUDIODEC_ERROR_INVALID_PTR = 0x807F0008,
    SCE_AUDIODEC_ERROR_INVALID_HANDLE = 0x807F0009,
    SCE_AUDIODEC_ERROR_NOT_HANDLE_IN_USE = 0x807F000A,
    SCE_AUDIODEC_ERROR_INVALID_SIZE = 0x807F000D,
    SCE_AUDIODEC_AT9_ERROR_INVALID_CONFIG = 0x807F2000,
    SCE_AUDIODEC_MP3_ERROR_INVALID_MPEG_VERSION = 0x807F2801,
};

enum {
    SCE_AUDIODEC_MP3_MPEG_VERSION_2_5,
    SCE_AUDIODEC_MP3_MPEG_VERSION_RESERVED,
    SCE_AUDIODEC_MP3_MPEG_VERSION_2,
    SCE_AUDIODEC_MP3_MPEG_VERSION_1,
};

typedef std::shared_ptr<DecoderState> DecoderPtr;
typedef std::map<SceUID, DecoderPtr> DecoderStates;
typedef std::set<SceUID> CodecDecoders;
typedef std::map<SceAudiodecCodec, CodecDecoders> CodecDecodersMap;

struct AudiodecState {
    std::mutex mutex;
    DecoderStates decoders;
    CodecDecodersMap codecs;
};

struct SceAudiodecInfoAt9 {
    uint32_t config_data;
    uint32_t channels;
    uint32_t bit_rate;
    uint32_t sample_rate;
    uint32_t super_frame_size;
    uint32_t frames_in_super_frame;
};

struct SceAudiodecInfoMp3 {
    uint32_t channels;
    uint32_t version;
};

struct SceAudiodecInfoAac {
    uint32_t is_adts;
    uint32_t channels;
    uint32_t sample_rate;
    uint32_t is_sbr;
};

struct SceAudiodecInfoCelp {
    uint32_t excitation_mode;
    uint32_t sample_rate;
    uint32_t bit_rate;
    uint32_t lost_count;
};

struct SceAudiodecInfo {
    uint32_t size;
    union {
        SceAudiodecInfoAt9 at9;
        SceAudiodecInfoMp3 mp3;
        SceAudiodecInfoAac aac;
        SceAudiodecInfoCelp celp;
    };
};

struct SceAudiodecCtrl {
    uint32_t size;
    SceUID handle;
    Ptr<uint8_t> es_data;
    uint32_t es_size_used;
    uint32_t es_size_max;
    Ptr<uint8_t> pcm_data;
    uint32_t pcm_size_given;
    uint32_t pcm_size_max;
    uint32_t word_length;
    Ptr<SceAudiodecInfo> info;
};

static_assert(sizeof(SceAudiodecCtrl) == 0x28);

constexpr uint32_t SCE_AUDIODEC_AT9_MAX_ES_SIZE = 1024;
constexpr uint32_t SCE_AUDIODEC_MP3_MAX_ES_SIZE = 1441;
// max size is 1792 for AAC ES if adts is enabled
constexpr uint32_t SCE_AUDIODEC_AAC_MAX_ES_SIZE = 1536;
constexpr uint32_t SCE_AUDIODEC_CELP_MAX_ES_SIZE = 24;

// this value is multiplied by 2 if sbr is enabled
constexpr uint32_t SCE_AUDIODEC_AAC_MAX_PCM_SIZE = KiB(2);
constexpr uint32_t SCE_AUDIODEC_MP3_V1_MAX_PCM_SIZE = 2304;
constexpr uint32_t SCE_AUDIODEC_MP3_V2_MAX_PCM_SIZE = 1152;

LIBRARY_INIT(SceAudiodec) {
    emuenv.kernel.obj_store.create<AudiodecState>();
}

EXPORT(int, sceAudiodecClearContext, SceAudiodecCtrl *ctrl) {
    TRACY_FUNC(sceAudiodecClearContext, ctrl)

    if (!ctrl)
        return SCE_AUDIODEC_ERROR_INVALID_PTR;

    if (ctrl->size != sizeof(SceAudiodecCtrl))
        return SCE_AUDIODEC_ERROR_INVALID_SIZE;

    const auto state = emuenv.kernel.obj_store.get<AudiodecState>();
    if (state->codecs.empty()) {
        return SCE_AUDIODEC_ERROR_NOT_INITIALIZED;
    }
    if (!ctrl->handle) {
        return SCE_AUDIODEC_ERROR_INVALID_HANDLE;
    }

    const DecoderPtr &decoder = lock_and_find(ctrl->handle, state->decoders, state->mutex);

    if (decoder) {
        // The same lock decode holds, so a clear cannot rebuild the resampler underneath a decode
        // that is mid-loop: flush() drops the backlog and replaces the resampler, and a receive()
        // running at that moment would write into a context that no longer exists.
        std::lock_guard<std::recursive_mutex> decoder_lock(decoder->codec_mutex);

        // A clear that could not rebuild the decoder has to say so. The stale PCM is dropped either
        // way, but the decoder is then unusable: reporting success here would leave the guest
        // believing it can keep decoding on a handle that will fail every subsequent call, with no
        // way to tell that the clear is what broke it. The guest's recovery is to recreate the
        // decoder, which it can only choose to do if it hears about the failure.
        if (!decoder->flush())
            return RET_ERROR(SCE_AUDIODEC_ERROR_API_FAIL);
    } else {
        return SCE_AUDIODEC_ERROR_NOT_HANDLE_IN_USE;
    }

    return 0;
}

static int create_decoder(EmuEnvState &emuenv, SceAudiodecCtrl *ctrl, SceAudiodecCodec codec) {
    if (!ctrl)
        return SCE_AUDIODEC_ERROR_INVALID_PTR;

    if (ctrl->size != sizeof(SceAudiodecCtrl))
        return SCE_AUDIODEC_ERROR_INVALID_SIZE;

    const auto state = emuenv.kernel.obj_store.get<AudiodecState>();
    std::lock_guard<std::mutex> lock(state->mutex);

    SceUID handle = emuenv.kernel.get_next_uid();
    ctrl->handle = handle;
    state->codecs[codec].insert(handle);

    switch (codec) {
    case SCE_AUDIODEC_TYPE_AT9: {
        SceAudiodecInfoAt9 &info = ctrl->info.get(emuenv.mem)->at9;
        DecoderPtr decoder = std::make_shared<Atrac9DecoderState>(info.config_data);
        // libatrac9 leaves the codec info empty for a config it can't parse, which would divide by zero below
        if (decoder->get(DecoderQuery::AT9_SAMPLE_PER_SUPERFRAME) == 0) {
            state->codecs[codec].erase(handle);
            return SCE_AUDIODEC_AT9_ERROR_INVALID_CONFIG;
        }
        // Fixed at creation, so the single-codec entry points can ask the decoder instead of
        // searching a handle set that sceAudiodecInitLibrary can clear underneath them.
        decoder->codec_type = codec;
        state->decoders[handle] = decoder;

        info.channels = decoder->get(DecoderQuery::CHANNELS);
        info.bit_rate = decoder->get(DecoderQuery::BIT_RATE);
        info.sample_rate = decoder->get(DecoderQuery::SAMPLE_RATE);
        info.super_frame_size = decoder->get(DecoderQuery::AT9_SUPERFRAME_SIZE);
        info.frames_in_super_frame = decoder->get(DecoderQuery::AT9_FRAMES_IN_SUPERFRAME);
        ctrl->es_size_max = std::min(info.super_frame_size, SCE_AUDIODEC_AT9_MAX_ES_SIZE);
        ctrl->pcm_size_max = decoder->get(DecoderQuery::AT9_SAMPLE_PER_FRAME)
            * decoder->get(DecoderQuery::CHANNELS) * sizeof(int16_t);
        return 0;
    }
    case SCE_AUDIODEC_TYPE_AAC: {
        SceAudiodecInfoAac &info = ctrl->info.get(emuenv.mem)->aac;
        DecoderPtr decoder = std::make_shared<AacDecoderState>(info.sample_rate, info.channels);

        // Refuse here rather than at the first decode. The constructor sets up the resampler for the
        // declared layout and rate, and when that fails nothing this decoder does can convert audio
        // with it until a later frame or a flush rebuilds the context. Registering the handle anyway
        // meant the guest was told the decoder exists, and then got API_FAIL from its first packet on
        // -- after it had already committed the stream to this decoder. Reporting it now leaves the
        // guest the option the API provides.
        if (!decoder->is_usable()) {
            state->codecs[codec].erase(handle);
            LOG_ERROR("AAC decoder could not set up its resampler; refused before registration.");
            return SCE_AUDIODEC_ERROR_API_FAIL;
        }
        // Fixed at creation, so the single-codec entry points can ask the decoder instead of
        // searching a handle set that sceAudiodecInitLibrary can clear underneath them.
        decoder->codec_type = codec;
        state->decoders[handle] = decoder;

        ctrl->es_size_max = SCE_AUDIODEC_AAC_MAX_ES_SIZE;
        if (info.is_adts)
            ctrl->es_size_max += 0x100;
        ctrl->pcm_size_max = info.channels * SCE_AUDIODEC_AAC_MAX_PCM_SIZE;
        if (info.is_sbr)
            ctrl->pcm_size_max *= 2;

        LOG_WARN_IF(info.is_adts || info.is_sbr, "report it to dev, is_adts: {}, is_sbr: {}", info.is_adts, info.is_sbr);

        return 0;
    }
    case SCE_AUDIODEC_TYPE_MP3: {
        SceAudiodecInfoMp3 &info = ctrl->info.get(emuenv.mem)->mp3;
        ctrl->es_size_max = SCE_AUDIODEC_MP3_MAX_ES_SIZE;

        // The frame size the decoder has to fit into is fixed by the stream's MPEG version, and the
        // caller's buffer is sized from the same number below. MPEG-1 Layer III frames hold 1152
        // samples per channel; MPEG-2 and MPEG-2.5 hold 576, which is why their PCM budget is half.
        // Passing it in keeps the decoder's capacity check and pcm_size_max describing one frame
        // size instead of two different ones.
        switch (info.version) {
        case SCE_AUDIODEC_MP3_MPEG_VERSION_1: {
            DecoderPtr decoder = std::make_shared<Mp3DecoderState>(info.channels, 1152);
            // Fixed at creation, so the single-codec entry points can ask the decoder instead of
            // searching a handle set that sceAudiodecInitLibrary can clear underneath them.
            decoder->codec_type = codec;
            state->decoders[handle] = decoder;
            ctrl->pcm_size_max = info.channels * SCE_AUDIODEC_MP3_V1_MAX_PCM_SIZE;
            return 0;
        }
        case SCE_AUDIODEC_MP3_MPEG_VERSION_2:
        case SCE_AUDIODEC_MP3_MPEG_VERSION_2_5: {
            DecoderPtr decoder = std::make_shared<Mp3DecoderState>(info.channels, 576);
            // Fixed at creation, so the single-codec entry points can ask the decoder instead of
            // searching a handle set that sceAudiodecInitLibrary can clear underneath them.
            decoder->codec_type = codec;
            state->decoders[handle] = decoder;
            ctrl->pcm_size_max = info.channels * SCE_AUDIODEC_MP3_V2_MAX_PCM_SIZE;
            return 0;
        }
        default:
            LOG_ERROR("Invalid MPEG version {}.", info.version);
            return SCE_AUDIODEC_MP3_ERROR_INVALID_MPEG_VERSION;
        }
    }
    default: {
        LOG_ERROR("Unimplemented audio decoder {}.", codec);
        return -1;
    }
    }
}

EXPORT(int, sceAudiodecCreateDecoder, SceAudiodecCtrl *ctrl, SceAudiodecCodec codec) {
    TRACY_FUNC(sceAudiodecCreateDecoder, ctrl, codec);
    return create_decoder(emuenv, ctrl, codec);
}

EXPORT(int, sceAudiodecCreateDecoderExternal, SceAudiodecCtrl *ctrl, SceAudiodecCodec codec, void *context, uint32_t size) {
    TRACY_FUNC(sceAudiodecCreateDecoderExternal, ctrl, codec, context, size);
    // I think context is supposed to be just extra memory where I can allocate my context.
    // I'm just going to allocate like regular sceAudiodecCreateDecoder and see how it goes.
    // Almost sure zang has already tried this so :/ - desgroup
    return create_decoder(emuenv, ctrl, codec);
}

EXPORT(int, sceAudiodecCreateDecoderResident) {
    TRACY_FUNC(sceAudiodecCreateDecoderResident);
    return UNIMPLEMENTED();
}

static int decode_audio_frames(EmuEnvState &emuenv, const char *export_name, SceAudiodecCtrl *ctrl, SceUInt32 nb_frames) {
    if (!ctrl)
        return SCE_AUDIODEC_ERROR_INVALID_PTR;

    if (ctrl->size != sizeof(SceAudiodecCtrl))
        return SCE_AUDIODEC_ERROR_INVALID_SIZE;

    const auto state = emuenv.kernel.obj_store.get<AudiodecState>();
    const DecoderPtr &decoder = lock_and_find(ctrl->handle, state->decoders, state->mutex);

    // Checked before anything dereferences it. lock_and_find returns an empty shared_ptr for a handle
    // that was released or never created, and CapacityGuard below binds a reference to *decoder on
    // construction -- so an unchecked handle was a null dereference even for the zero-frame call
    // that is supposed to be a no-op.
    if (!decoder)
        return RET_ERROR(SCE_AUDIODEC_ERROR_NOT_HANDLE_IN_USE);

    // Held for the whole call, not just while touching fields.
    //
    // Everything below shares this decoder: the CapacityGuard saves and restores output_capacity,
    // the loop drives send()/receive(), and the decoders themselves mutate AVCodecContext, a
    // backlog frame, frame_feedable and progress_count. A second guest thread using the same handle
    // would otherwise interleave with all of that -- the capacity saved by one call could be the
    // value another call was mid-way through using, and the restore would hand the decoder a limit
    // that belongs to nobody. A resampling decoder would then write past the buffer it was given.
    //
    // The lock is recursive because flush() takes it again on the clear path; taking it here first
    // and never reordering against state->mutex (already released by lock_and_find above) keeps the
    // order fixed.
    std::lock_guard<std::recursive_mutex> decoder_lock(decoder->codec_mutex);

    // The capacity limit belongs to this call. Restoring it on the way out of the function rather
    // than at the end of the loop body matters: the receive() failure below returns directly, and a
    // manual restore further down would be skipped, leaving a reduced capacity behind for whatever
    // drives this decoder next.
    class CapacityGuard {
    public:
        explicit CapacityGuard(DecoderState &decoder)
            : decoder(decoder)
            , saved(decoder.output_capacity) {}
        ~CapacityGuard() { decoder.output_capacity = saved; }
        CapacityGuard(const CapacityGuard &) = delete;
        CapacityGuard &operator=(const CapacityGuard &) = delete;

    private:
        DecoderState &decoder;
        uint32_t saved;
    } capacity_guard(*decoder);

    // Output count at the start of the current frame. pcm_size_max is a per-frame limit, so every
    // capacity check below is made relative to this rather than to ctrl->pcm_size_given.
    uint32_t frame_start = 0;

    uint8_t *es_data = ctrl->es_data.get(emuenv.mem);
    uint8_t *pcm_data = ctrl->pcm_data.get(emuenv.mem);

    ctrl->es_size_used = 0;
    ctrl->pcm_size_given = 0;

    for (uint32_t frame = 0; frame < nb_frames; frame++) {
        // pcm_size_max bounds ONE frame's output; the guest buffer holds nb_frames of them.
        //
        // Measuring against the running total instead -- which an earlier version of this loop did --
        // makes the second frame of sceAudiodecDecodeNFrames(ctrl, 4) look like an overflow and breaks
        // out, so the call reports success after decoding a quarter of what was asked for. This is the
        // same per-frame reading upstream used, where each frame was asserted against pcm_size_max
        // before being added to the total.
        //
        // `frame_used` starts at zero for every frame and grows as this frame's output is written;
        // `frame_bytes` below is what one whole frame of this decoder needs, so the check is "does the
        // rest of this frame still fit". There is deliberately no up-front "frame already full" test:
        // it would be dead, since frame_used just became zero.
        frame_start = ctrl->pcm_size_given;
        uint32_t frame_used = 0;

        // Collect whatever the decoder still holds into this frame's remaining budget.
        //
        // Shared by the two places that read output out of a decoder: after a packet is sent, and --
        // for a decoder that buffers -- before the next one is. Returns 0 on success, or the API
        // error receive() reported.
        //
        // `frame_used` is recomputed on every round rather than tracked, because the only thing that
        // moves it is ctrl->pcm_size_given, which the size accounting below also updates.
        auto drain_pending = [&]() -> int {
            // The first call always happens: it is the one that turns the packet just sent into PCM,
            // or hands out the backlog already described by has_drainable_output(). Only decoders
            // that say they can hand out more than one chunk continue past it. The others return
            // their whole result from a single receive() and keep returning the same buffer until
            // the next send(), so calling them again would duplicate output; MP3 additionally
            // signals "no frame available" by returning false, which a loop would turn into an API
            // failure for a perfectly normal end of data.
            for (bool first = true;; first = false) {
                // Also per frame: the backlog the resampler hands out here belongs to the frame just
                // sent, and measuring against the call's total would truncate it after the first frame.
                frame_used = ctrl->pcm_size_given - frame_start;
                const uint32_t remaining = (frame_used < ctrl->pcm_size_max)
                    ? ctrl->pcm_size_max - frame_used
                    : 0;
                if (remaining == 0)
                    break;

                // Asked at the top of each round rather than sampled once before the loop: the first call
                // consumes the packet's frame and only afterwards does the resampler start reporting a
                // backlog, so a value read before any work happened describes the state too early.
                if (!first && !decoder->has_drainable_output())
                    break;

                // Progress is measured with a counter, not with has_drainable_output(). That query is an
                // OR over "a frame is waiting to be fed" and "the resampler holds a backlog", so it reads
                // the same before and after a call that consumed a frame while a backlog was already
                // present -- a real step that the boolean cannot show. The decoder bumps the counter only
                // when it consumed input or delivered output, so a call that did neither cannot keep this
                // loop alive.
                const uint32_t progress_before = decoder->progress_count;

                decoder->output_capacity = remaining;

                DecoderSize size;
                if (!decoder->receive(pcm_data, &size))
                    return RET_ERROR(SCE_AUDIODEC_ERROR_API_FAIL);

                // Nothing consumed and nothing delivered: another call cannot change anything. This is
                // the exit for a decoder that holds a frame which does not fit the remaining space, and
                // the guard against spinning.
                if (decoder->progress_count == progress_before)
                    break;

                if (size.samples > 0) {
                    const uint32_t channels = decoder->get(DecoderQuery::CHANNELS);
                    uint32_t pcm_size_given = size.samples * channels * sizeof(int16_t);

                    if (pcm_size_given > remaining)
                        pcm_size_given = remaining;

                    ctrl->pcm_size_given += pcm_size_given;
                    pcm_data += pcm_size_given;
                }

                // A decoder that cannot drain settles after its one call.
                if (!decoder->has_drainable_output())
                    break;
            }
            return 0;
        };

        // Empty the backlog before consuming another packet.
        //
        // The inner drain below stops as soon as this frame's budget is full, so a budget that is
        // smaller than one packet's worth of PCM used to leave audio sitting in the resampler while
        // the outer loop went straight on to send the next packet. Nothing bounds that backlog: the
        // resampler keeps accepting input, so with a persistently small budget the pending audio grew
        // call after call and drifted further behind what had already been handed to the guest.
        //
        // Draining first means a packet is only consumed when the output side is clear. Whatever ends
        // the frame here, the ES buffer is left untouched, so no packet is lost by deferring it; the
        // guest is told what was delivered and can come back with more room.
        if (decoder->has_drainable_output()) {
            const uint32_t given_before_drain = ctrl->pcm_size_given;
            if (const int drain_error = drain_pending())
                return drain_error;

            // Still holding audio after a drain that ran to completion. If the drain wrote PCM into
            // this slot, the slot is simply full and the audio that remains belongs in the next one:
            // DecodeNFrames gives us more slots, so move on without consuming ES. Breaking here ended
            // the call after one slot -- 512 bytes written of three slots' worth, with the rest of the
            // backlog sitting in the resampler. A drain that wrote nothing cannot make progress
            // anywhere, and that one still ends the call.
            if (decoder->has_drainable_output()) {
                if (ctrl->pcm_size_given != given_before_drain)
                    continue;
                break;
            }

            // The backlog emptied, so there is nothing further to hand out and continuing costs nothing
            // -- but sending has to wait for room that can hold a whole frame. That room is what the
            // guard after this block checks. Breaking here instead was wrong twice over:
            //
            // For a decoder that reports frame_samples == 0 (AAC) the whole-frame guard cannot help,
            // because it opts out of it. With a slot too small to hold one more interleaved sample, the
            // send gate below would then pass on a slot that has no room at all, consume the packet, and
            // leave its output with nowhere to go -- the very backlog this pre-drain exists to prevent.
            //
            // For every decoder it abandoned the rest of the call. sceAudiodecDecodeNFrames(nb_frames)
            // has nb_frames separate slots, and a backlog that exactly filled one of them left the others
            // untouched: the call returned success having written one slot and consumed no ES, so the
            // guest saw a short decode it had no way to tell from a complete one.
            //
            // Skipping the send is what makes continuing safe, and that is decided once, below. A drain
            // that made no progress at all still ends the call: there the decoder has nothing further to
            // place in any slot, so continuing would only spin.
            //
            // But "no backlog" does not mean "no room". Continuing unconditionally ended the call for
            // sceAudiodecDecode, which has exactly one slot: with mono AAC and a 1536-byte budget, a
            // 1024-sample frame leaves 256 samples queued, the next call drains them into 512 bytes, and
            // the remaining 1024 bytes plus the packet the guest supplied went unused. So recompute the
            // room the drain actually left -- frame_used is not updated by the writes inside
            // drain_pending() -- and only skip the send when the slot truly cannot take one more sample.
            frame_used = ctrl->pcm_size_given - frame_start;
            const uint32_t remaining_now = (frame_used < ctrl->pcm_size_max)
                ? ctrl->pcm_size_max - frame_used
                : 0;
            const uint32_t channels_now = decoder->get(DecoderQuery::CHANNELS);
            if (channels_now == 0 || remaining_now < channels_now * sizeof(int16_t))
                continue;

            // Room remains: fall through to the send gate below with the updated frame_used.
        }

        // Stop unless the room left can hold one whole frame of this decoder.
        //
        // This used to check for a single interleaved PCM sample frame -- channels * 2 bytes -- which
        // is far less than a decoded frame. A decoder that cannot hold a result back (ATRAC9, MP3)
        // would then be sent a packet, consume it, and have nowhere to put the output: the frame is
        // gone and the guest is a whole frame short. Checking the real frame size before sending
        // means no ES is consumed for a round that could not deliver it, and the guest simply comes
        // back with room.
        //
        // The frame size comes from the decoder itself rather than a constant here, because it
        // depends on the stream: an ATRAC9 superframe and an MPEG-1 versus MPEG-2 MP3 frame are all
        // different sizes.
        //
        // A decoder that reports 0 opts out of this check. That is what the AAC decoder does, and it
        // must stay that way: after SBR its frame size is not fixed, and it holds output in the
        // resampler rather than losing it, so the whole-frame rule does not apply to it. Treating 0
        // as "cannot deliver" instead stopped every AAC packet before send() -- the voice decoder --
        // while leaving ATRAC9 (music) working, so a title's speech disappeared and its BGM kept
        // playing.
        {
            const uint32_t channels = decoder->get(DecoderQuery::CHANNELS);
            const uint32_t bytes_per_sample = channels * sizeof(int16_t);
            const uint32_t frame_samples = decoder->get_max_frame_samples();

            if (bytes_per_sample == 0)
                break;

            // A budget that cannot hold one interleaved sample cannot receive anything either, and
            // send() would consume the packet regardless, losing its audio while still reporting
            // success.
            //
            // This is a guard, not a fix for a live path: pcm_size_max is sized per frame in
            // create_decoder() (channels * 2 KiB for AAC, channels * 1152/2304 for MP3, one ATRAC9
            // frame), so it is thousands of times bytes_per_sample for any stream that decoder was
            // built from, and the only way to make it smaller -- channels == 0 -- is already caught
            // above. Stated anyway because it is the one condition under which a packet is thrown away
            // rather than deferred, and it costs a comparison to rule out.
            if ((ctrl->pcm_size_max - (ctrl->pcm_size_given - frame_start)) < bytes_per_sample)
                break;

            if (frame_samples != 0) {
                const uint64_t frame_bytes = static_cast<uint64_t>(bytes_per_sample) * frame_samples;

                // A frame larger than the whole budget can never be delivered; stop rather than spin
                // over every remaining iteration of this loop.
                if (frame_bytes > ctrl->pcm_size_max)
                    break;

                if ((ctrl->pcm_size_max - frame_used) < frame_bytes)
                    break;
            }
        }

        if (!decoder->send(es_data, ctrl->es_size_max))
            return RET_ERROR(SCE_AUDIODEC_ERROR_API_FAIL);

        uint32_t es_size_used = std::min(decoder->get_es_size(), ctrl->es_size_max);
        assert(es_size_used <= ctrl->es_size_max);
        ctrl->es_size_used += es_size_used;
        es_data += es_size_used;

        // Take everything this packet produced. See drain_pending() above for why the loop stops where
        // it does; the collection itself is shared with the pre-send drain.
        if (const int drain_error = drain_pending())
            return drain_error;
    }

    // output_capacity is restored by capacity_guard, including on the early return above.
    return 0;
}

EXPORT(int, sceAudiodecDecode, SceAudiodecCtrl *ctrl) {
    TRACY_FUNC(sceAudiodecDecode, ctrl);
    return decode_audio_frames(emuenv, export_name, ctrl, 1);
}

EXPORT(int, sceAudiodecDecodeNFrames, SceAudiodecCtrl *ctrl, SceUInt32 nFrames) {
    TRACY_FUNC(sceAudiodecDecodeNFrames, ctrl, nFrames);
    return decode_audio_frames(emuenv, export_name, ctrl, nFrames);
}

EXPORT(int, sceAudiodecDecodeNStreams, SceAudiodecCtrl *ctrl, SceUInt32 nStreams) {
    TRACY_FUNC(sceAudiodecDecodeNStreams, ctrl, nStreams);

    if (!ctrl)
        return SCE_AUDIODEC_ERROR_INVALID_PTR;

    if (ctrl->size != sizeof(SceAudiodecCtrl))
        return SCE_AUDIODEC_ERROR_INVALID_SIZE;

    return UNIMPLEMENTED();
}

EXPORT(int, sceAudiodecDeleteDecoder, SceAudiodecCtrl *ctrl) {
    TRACY_FUNC(sceAudiodecDeleteDecoder, ctrl);

    if (!ctrl)
        return SCE_AUDIODEC_ERROR_INVALID_PTR;

    if (ctrl->size != sizeof(SceAudiodecCtrl))
        return SCE_AUDIODEC_ERROR_INVALID_SIZE;

    const auto state = emuenv.kernel.obj_store.get<AudiodecState>();
    std::lock_guard<std::mutex> lock(state->mutex);
    state->decoders.erase(ctrl->handle);

    // there are at most 4 different codecs, we can afford to look
    // at all of them (the handle is in one of them)
    for (auto &codec : state->codecs) {
        codec.second.erase(ctrl->handle);
    }

    return 0;
}

EXPORT(int, sceAudiodecDeleteDecoderExternal, SceAudiodecCtrl *ctrl, void *context) {
    TRACY_FUNC(sceAudiodecDeleteDecoderExternal, ctrl, context);
    return CALL_EXPORT(sceAudiodecDeleteDecoder, ctrl);
}

EXPORT(int, sceAudiodecDeleteDecoderResident) {
    TRACY_FUNC(sceAudiodecDeleteDecoderResident);
    return UNIMPLEMENTED();
}

static std::uint32_t getAt9Factor(const std::uint8_t *config_data) {
    std::uint32_t value = (config_data[1] & 0xf) >> 1;
    if (value == 0)
        return 1;
    if ((value == 1) || (value == 2))
        return 2;
    return SCE_AUDIODEC_AT9_ERROR_INVALID_CONFIG;
}

EXPORT(int, sceAudiodecGetContextSize, SceAudiodecCtrl *pCtrl, SceAudiodecCodec codecType) {
    TRACY_FUNC(sceAudiodecGetContextSize, pCtrl, codecType);

    if (!pCtrl)
        return SCE_AUDIODEC_ERROR_INVALID_PTR;

    if (pCtrl->size != sizeof(SceAudiodecCtrl))
        return SCE_AUDIODEC_ERROR_INVALID_SIZE;

    switch (codecType) {
    case SCE_AUDIODEC_TYPE_AT9: {
        const std::uint32_t at9Factor = getAt9Factor(reinterpret_cast<std::uint8_t *>(&pCtrl->info.get(emuenv.mem)->at9.config_data));
        if (at9Factor == 1 || at9Factor == 2) {
            return 0x400 * at9Factor + 0x400;
        }
        return SCE_AUDIODEC_AT9_ERROR_INVALID_CONFIG;
    }
    case SCE_AUDIODEC_TYPE_AAC:
        return 0x18000;
    case SCE_AUDIODEC_TYPE_MP3:
    case SCE_AUDIODEC_TYPE_CELP:
        return 0;
    default:
        // Found these during reverse engineering, log them in case we need an implementation
        LOG_WARN_IF(codecType == 0x1007 || codecType == 0x1008, "Unsupported codec type {}", codecType);
        return SCE_AUDIODEC_ERROR_INVALID_TYPE;
    }
}

EXPORT(int, sceAudiodecGetInternalError) {
    TRACY_FUNC(sceAudiodecGetInternalError);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceAudiodecInitLibrary, SceAudiodecCodec codecType, SceAudiodecInitParam *pInitParam) {
    TRACY_FUNC(sceAudiodecInitLibrary, codecType, pInitParam);

    if (!pInitParam)
        return SCE_AUDIODEC_ERROR_INVALID_PTR;

    const auto state = emuenv.kernel.obj_store.get<AudiodecState>();
    std::lock_guard<std::mutex> lock(state->mutex);

    state->codecs[codecType] = CodecDecoders();
    return 0;
}

EXPORT(int, sceAudiodecPartlyDecode, SceAudiodecCtrl *ctrl, SceUInt32 samples_offset, SceUInt32 samples_to_decode) {
    TRACY_FUNC(sceAudiodecPartlyDecode, ctrl, samples_offset, samples_to_decode);

    if (!ctrl)
        return SCE_AUDIODEC_ERROR_INVALID_PTR;

    if (ctrl->size != sizeof(SceAudiodecCtrl))
        return SCE_AUDIODEC_ERROR_INVALID_SIZE;

    // this function is only called by libatrac
    const auto state = emuenv.kernel.obj_store.get<AudiodecState>();
    //
    // This used to be a STUBBED, which is an immediately-invoked lambda whose return only leaves
    // the lambda -- the function carried on with a handle that is not ATRAC9. That is not merely a
    // logging inaccuracy here. Everything below assumes an ATRAC9 decoder: the scratch buffer is
    // sized from a size query that reports just the upcoming frame, and the receive that follows is
    // given unlimited capacity. ATRAC9 cannot hold part of a frame back, so those two agree. The AAC
    // decoder can, so its write may also include PCM queued by an earlier bounded decode and run
    // past a vector sized only for the new frame. Rejecting the handle outright keeps the entry
    // point's contract instead of relying on every decoder matching ATRAC9's no-backlog behaviour.
    // Resolve the handle first, under the map mutex, and take the type from the decoder it found.
    //
    // The type used to be read from the ATRAC9 handle set, without the mutex, and that was wrong in
    // both directions. Without the lock it raced sceAudiodecDeleteDecoder, which erases from the same
    // set; and the set is what sceAudiodecInitLibrary resets to empty for the codec it re-initialises,
    // without touching the decoders in state->decoders. So a live ATRAC9 decoder whose library had
    // just been reinitialised looked absent here and this entry point refused it, while every ordinary
    // decode still found the handle and worked.
    //
    // Asking the decoder puts the type where it cannot go stale: it is written once at creation and
    // never changes, so it needs no lock of its own, and the handle resolution that does need one has
    // already happened.
    const std::shared_ptr<DecoderState> &decoder = lock_and_find(ctrl->handle, state->decoders, state->mutex);
    if (!decoder)
        return RET_ERROR(SCE_AUDIODEC_ERROR_NOT_HANDLE_IN_USE);

    if (decoder->codec_type != SCE_AUDIODEC_TYPE_AT9) {
        LOG_ERROR("sceAudiodecPartlyDecode called with a codec other than Atrac9, report it to the devs");
        return SCE_AUDIODEC_ERROR_INVALID_TYPE;
    }

    // This entry point reaches the same decoder instance as decode_audio_frames() and
    // ClearContext, so it has to take the same lock. It was the one path that did not, and it
    // does more than read: it overwrites output_capacity outright, drives send()/receive(), and
    // replaces the scratch buffer the resampler writes into. Racing it against either of the
    // other two corrupts the decoder rather than merely reading a stale field.
    //
    // Taken before the first access to the decoder and held to the end of the function, which is
    // also what bounds output_capacity: the write below sets a per-instance limit that must not
    // outlive this call, and holding the lock across the restore is the only way to guarantee no
    // other path observes it. Recursive for the same reason as in decode_audio_frames().
    std::lock_guard<std::recursive_mutex> decoder_lock(decoder->codec_mutex);

    uint8_t *es_data = ctrl->es_data.get(emuenv.mem);
    uint8_t *pcm_data = ctrl->pcm_data.get(emuenv.mem);

    // TODO: if the offset is too big, do not decode the first superframes (doesn't seem to happen with libatrac)
    const uint32_t bytes_per_sample = decoder->get(DecoderQuery::CHANNELS) * sizeof(int16_t);
    ctrl->es_size_used = 0;
    ctrl->pcm_size_given = 0;
    // This shape decodes into a scratch vector sized from its own query, not into the guest PCM
    // block, so the guest budget does not apply. Clear any limit left behind by
    // decode_audio_frames, otherwise the loop below could be handed less than it asked for.
    //
    // Cleared to a concrete span rather than to UINT32_MAX. "Unlimited" was wrong for a decoder that
    // can hold part of a frame back: the size query reports only the upcoming frame, the vector is
    // resized to exactly that, and an unlimited receive is then free to add PCM still queued from an
    // earlier call on top of it. Each round now sets the limit to the span it just allocated, which
    // is what the decoder must not write past. For ATRAC9 the two agree -- its size query is its whole
    // frame -- so this costs nothing on the path this entry point actually serves.
    //
    // Restored on the way out, not left behind: decode_audio_frames() sets this per call and expects
    // to own it for the duration of its own borrow. A sibling guard keeps that honest even if this
    // function returns early.
    class CapacityRestore {
    public:
        explicit CapacityRestore(DecoderState &decoder)
            : decoder(decoder)
            , saved(decoder.output_capacity) {
            decoder.output_capacity = 0;
        }
        ~CapacityRestore() { decoder.output_capacity = saved; }
        CapacityRestore(const CapacityRestore &) = delete;
        CapacityRestore &operator=(const CapacityRestore &) = delete;

    private:
        DecoderState &decoder;
        uint32_t saved;
    } capacity_restore(*decoder);

    std::vector<uint8_t> temp_storage;
    temp_storage.reserve((samples_offset + samples_to_decode) * bytes_per_sample);

    while (ctrl->pcm_size_given < (samples_offset + samples_to_decode) * bytes_per_sample) {
        DecoderSize size;
        if (!decoder->send(es_data, ctrl->es_size_max)) {
            return RET_ERROR(SCE_AUDIODEC_ERROR_API_FAIL);
        }
        const uint32_t es_size_used = decoder->get_es_size();
        assert(es_size_used <= ctrl->es_size_max);
        ctrl->es_size_used += es_size_used;
        es_data += es_size_used;

        decoder->receive(nullptr, &size);
        const uint32_t pcm_size_given = size.samples * bytes_per_sample;
        ctrl->pcm_size_given += pcm_size_given;
        const uint32_t old_size = temp_storage.size();
        temp_storage.resize(old_size + pcm_size_given);
        // Bound the write to the span just allocated above. The size query is what temp_storage was
        // grown by, so anything the decoder writes beyond it would leave the vector.
        decoder->output_capacity = pcm_size_given;
        decoder->receive(temp_storage.data() + old_size, &size);
    }

    // the offset only applies to the decoded data, pcm_data already points to the requested window
    memcpy(pcm_data, temp_storage.data() + samples_offset * bytes_per_sample, samples_to_decode * bytes_per_sample);

    return 0;
}

EXPORT(SceInt32, sceAudiodecTermLibrary, SceAudiodecCodec codecType) {
    TRACY_FUNC(sceAudiodecTermLibrary, codecType);
    const auto state = emuenv.kernel.obj_store.get<AudiodecState>();
    std::lock_guard<std::mutex> lock(state->mutex);

    // remove decoders associated with codecType
    for (auto &handle : state->codecs[codecType]) {
        state->decoders.erase(handle);
    }
    state->codecs.erase(codecType);
    return 0;
}
