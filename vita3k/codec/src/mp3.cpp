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

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

#include <util/log.h>

#include <cassert>
#include <cstring>

// Code from https://hydrogenaud.io/index.php?topic=85125.0, author: SirNickity

// MPEG versions - use [version]
const uint8_t mpeg_versions[4] = { 25, 0, 2, 1 };

// Layers - use [layer]
const uint8_t mpeg_layers[4] = { 0, 3, 2, 1 };

// Bitrates - use [version][layer][bitrate]
const uint16_t mpeg_bitrates[4][4][16] = {
    {
        // Version 2.5
        { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, // Reserved
        { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 }, // Layer 3
        { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 }, // Layer 2
        { 0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0 } // Layer 1
    },
    {
        // Reserved
        { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, // Invalid
        { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, // Invalid
        { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, // Invalid
        { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 } // Invalid
    },
    {
        // Version 2
        { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, // Reserved
        { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 }, // Layer 3
        { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 }, // Layer 2
        { 0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0 } // Layer 1
    },
    {
        // Version 1
        { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, // Reserved
        { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 }, // Layer 3
        { 0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0 }, // Layer 2
        { 0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0 }, // Layer 1
    }
};

// Sample rates - use [version][srate]
const uint16_t mpeg_srates[4][4] = {
    { 11025, 12000, 8000, 0 }, // MPEG 2.5
    { 0, 0, 0, 0 }, // Reserved
    { 22050, 24000, 16000, 0 }, // MPEG 2
    { 44100, 48000, 32000, 0 } // MPEG 1
};

// Samples per frame - use [version][layer]
const uint16_t mpeg_frame_samples[4][4] = {
    //    Rsvd     3     2     1  < Layer  v Version
    { 0, 576, 1152, 384 }, //       2.5
    { 0, 0, 0, 0 }, //       Reserved
    { 0, 576, 1152, 384 }, //       2
    { 0, 1152, 1152, 384 } //       1
};

// Slot size (MPEG unit of measurement) - use [layer]
const uint8_t mpeg_slot_size[4] = { 0, 1, 1, 4 }; // Rsvd, 3, 2, 1

/// Skip leading zero padding, the way FFmpeg does before it reads the header.
///
/// FFmpeg's MP3 decoder tolerates one or more zero bytes ahead of the sync word, and the checks
/// here have to look at the same bytes it will look at. Without this, a single 0x00 in front of a
/// valid stereo frame made both validators below report "unusable", so the packet reached FFmpeg
/// unexamined and the decoder changed the handle's layout -- the stall the channel gate exists to
/// prevent.
///
/// Only the validators skip. get_mp3_data_size() is left alone because it decides how much ES is
/// consumed, and changing that would move the caller's cursor by a different amount for the same
/// packet.
static const uint8_t *skip_mp3_zero_padding(const uint8_t *data, uint32_t size, uint32_t *remaining) {
    uint32_t skipped = 0;
    while (skipped < size && data[skipped] == 0x00)
        skipped++;
    if (remaining)
        *remaining = size - skipped;
    return data + skipped;
}

/// Channel count declared by this packet's own MP3 header, or 0 if the header is unusable.
///
/// The mode field is the top two bits of the fourth byte: 11 is single channel, everything else
/// (stereo, joint stereo, dual channel) carries two. Reading it up front is what keeps a packet from
/// changing the decoder's layout during send(), which would leave the handle needing more room per
/// frame than the budget the guest declared.
static uint32_t get_mp3_packet_channels(const uint8_t *data, uint32_t size) {
    if (!data)
        return 0;
    data = skip_mp3_zero_padding(data, size, &size);
    if (size < 4)
        return 0;
    if (((data[0] & 0xFF) != 0xFF)
        || ((data[1] & 0xE0) != 0xE0) // 3 sync bits
        || ((data[1] & 0x18) == 0x08) // Version rsvd
        || ((data[1] & 0x06) == 0x00)) // Layer rsvd
        return 0;

    return ((data[3] & 0xC0) == 0xC0) ? 1u : 2u;
}

/// Samples per frame declared by this packet's own MP3 header, or 0 if the header is unusable.
///
/// The tables above are keyed by the version and layer in the header. get_mp3_data_size() returns the
/// frame's byte size; this returns the count of samples it will decode to, which is the number the PCM
/// bound has to be judged against.
static uint32_t get_mp3_frame_samples(const uint8_t *data, uint32_t size) {
    if (!data)
        return 0;
    data = skip_mp3_zero_padding(data, size, &size);
    if (size < 4)
        return 0;
    if (((data[0] & 0xFF) != 0xFF)
        || ((data[1] & 0xE0) != 0xE0) // 3 sync bits
        || ((data[1] & 0x18) == 0x08) // Version rsvd
        || ((data[1] & 0x06) == 0x00)) // Layer rsvd
        return 0;

    const uint8_t ver = (data[1] & 0x18) >> 3;
    const uint8_t lyr = (data[1] & 0x06) >> 1;
    return mpeg_frame_samples[ver][lyr];
}

static uint32_t get_mp3_data_size(const uint8_t *data) {
    // Quick validity check
    if (((data[0] & 0xFF) != 0xFF)
        || ((data[1] & 0xE0) != 0xE0) // 3 sync bits
        || ((data[1] & 0x18) == 0x08) // Version rsvd
        || ((data[1] & 0x06) == 0x00) // Layer rsvd
        || ((data[2] & 0xF0) == 0xF0) // Bitrate rsvd
    ) {
        return 0;
    }

    // Data to be extracted from the header
    uint8_t ver = (data[1] & 0x18) >> 3; // Version index
    uint8_t lyr = (data[1] & 0x06) >> 1; // Layer index
    uint8_t pad = (data[2] & 0x02) >> 1; // Padding? 0/1
    uint8_t brx = (data[2] & 0xf0) >> 4; // Bitrate index
    uint8_t srx = (data[2] & 0x0c) >> 2; // SampRate index

    // Lookup real values of these fields
    uint32_t bitrate = mpeg_bitrates[ver][lyr][brx] * 1000;
    uint32_t samprate = mpeg_srates[ver][srx];
    uint16_t samples = mpeg_frame_samples[ver][lyr];
    uint8_t slot_size = mpeg_slot_size[lyr];

    // In-between calculations
    float bps = static_cast<float>(samples) / 8.0f;
    float fsize = ((bps * static_cast<float>(bitrate)) / static_cast<float>(samprate)) + ((pad) ? slot_size : 0);

    // Frame sizes are truncated integers
    return static_cast<uint16_t>(fsize);
}

uint32_t Mp3DecoderState::get_es_size() {
    return es_size_used;
}

uint32_t Mp3DecoderState::get(DecoderQuery query) {
    switch (query) {
    case DecoderQuery::CHANNELS: return context->ch_layout.nb_channels;
    default: return 0;
    }
}

bool Mp3DecoderState::send(const uint8_t *data, uint32_t size) {
    // Refuse a packet that cannot fit this handle's frame size, before the ES is consumed.
    //
    // The guest declares the MPEG version when it creates the decoder and the PCM budget follows from
    // that declaration (channels * 1152 bytes for MPEG-2/2.5, channels * 2304 for MPEG-1). FFmpeg
    // decodes by the bitstream's own header instead, so a stream that does not match the declaration
    // produces more PCM than the budget holds. Judging that after avcodec_receive_frame() is too late:
    // the frame is already out of the decoder, and dropping it there leaves the guest with a reported
    // success, a consumed packet and no audio. Comparing the header up front keeps the ES untouched
    // and turns a silent data loss into a reported error.
    // Refuse a packet that carries more channels than this handle was built for, before it is
    // consumed. The PCM budget follows the declared channel count, so a packet that widens the layout
    // during send() leaves the next frame needing more room than the budget holds: the capacity check
    // then stops handing out audio while the packet has already been consumed, and the handle stays
    // stuck because the layout it switched to is never restored. Fewer channels than declared are not
    // refused: that direction cannot overflow the budget.
    const uint32_t packet_channels = get_mp3_packet_channels(data, size);
    if (packet_channels > declared_channels) {
        LOG_WARN("Mp3 packet carries {} channel(s) but this decoder was built for {}; rejecting it.",
            packet_channels, declared_channels);
        es_size_used = 0;
        return false;
    }

    const uint32_t header_samples = get_mp3_frame_samples(data, size);
    if (header_samples > max_frame_samples) {
        LOG_WARN("Mp3 packet declares {} samples per frame but this decoder was built for {}; rejecting it.",
            header_samples, max_frame_samples);
        es_size_used = 0;
        return false;
    }

    AVPacket *packet = av_packet_alloc();

    es_size_used = get_mp3_data_size(data);
    if (es_size_used != 0)
        size = std::min(size, es_size_used);
    else
        es_size_used = size;

    std::vector<uint8_t> temporary(size + AV_INPUT_BUFFER_PADDING_SIZE);
    memcpy(temporary.data(), data, size);

    packet->size = size;
    packet->data = temporary.data();

    int err = avcodec_send_packet(context, packet);
    av_packet_free(&packet);
    if (err < 0) {
        LOG_WARN("Error sending Mp3 packet: {}.", log_hex(static_cast<uint32_t>(err)));
        return false;
    }

    return true;
}

bool Mp3DecoderState::receive(uint8_t *data, DecoderSize *size) {
    const int channels = context->ch_layout.nb_channels;
    const int data_size = av_get_bytes_per_sample(context->sample_fmt);

    // No usable sample format: either the build could not give s16p (see the constructor) or the
    // context is not open. Producing audio here would mean guessing the sample size, so refuse and
    // report nothing. progress_count stays untouched, so the caller's drain loop stops after this.
    if (data_size <= 0) {
        LOG_WARN_ONCE("MP3 receive called without a 16-bit sample format; no audio produced.");
        if (size)
            size->samples = 0;
        return true;
    }

    // MP3 delivers one frame per call and cannot hold it back, and avcodec_receive_frame() hands the
    // frame over irrevocably -- once returned it is no longer the decoder's to give again. So the
    // capacity has to be judged before the frame is taken, not after.
    //
    // The bound is this stream's own frame size, not a global worst case: the caller sizes its PCM
    // buffer from the MPEG version the guest declared (2304 bytes per channel for MPEG-1, 1152 for
    // MPEG-2/2.5), so an MPEG-2 stream rejected against an MPEG-1 bound would be refused frames that
    // actually fit.
    if (data && data_size > 0) {
        const size_t worst_case = static_cast<size_t>(max_frame_samples) * channels * data_size;
        if (!fits_output_capacity(worst_case)) {
            // Not enough room for a frame of this stream. Report nothing rather than take a frame
            // that could not be delivered: no samples, no progress, so the caller's drain loop stops
            // with the frame still inside the decoder for the next call.
            if (size)
                size->samples = 0;
            return true;
        }
    }

    AVFrame *frame = av_frame_alloc();

    int err = avcodec_receive_frame(context, frame);
    if (err < 0) {
        LOG_WARN("Error receiving Mp3 frame: {}.", log_hex(static_cast<uint32_t>(err)));
        av_frame_free(&frame);
        return false;
    }

    if (data) {
        const int channels = context->ch_layout.nb_channels;
        const size_t produced = static_cast<size_t>(frame->nb_samples) * channels * data_size;

        // The bound above guarantees this fits for a stream that matches the declared frame size, and
        // send() now rejects the ones that do not. Reaching this branch anyway would mean the guard is
        // the only thing standing between a mismatch and an overrun, so it must not silently drop the
        // frame: reporting its sample count would claim audio that was never written.
        if (!fits_output_capacity(produced)) {
            LOG_WARN("Mp3 frame of {} samples does not fit the remaining budget; reporting an error.",
                frame->nb_samples);
            if (size)
                size->samples = 0;
            av_frame_free(&frame);
            return false;
        }

        progress_count++;
        for (int i = 0; i < frame->nb_samples; i++) {
            for (int ch = 0; ch < channels; ch++) {
                // Interleaved output layout: sample i of channel ch sits at
                // (i * channels + ch) * data_size. The previous stride mixed i and ch into the
                // byte offset, which walked past the frame for every row after the first.
                std::memcpy(data + (static_cast<size_t>(i) * channels + ch) * data_size,
                    frame->data[ch] + static_cast<size_t>(data_size) * i, data_size);
            }
        }
    }

    if (size) {
        size->samples = frame->nb_samples;
    }

    av_frame_free(&frame);
    return true;
}

Mp3DecoderState::Mp3DecoderState(uint32_t channels, uint32_t max_samples_per_frame)
    : max_frame_samples(max_samples_per_frame ? max_samples_per_frame : 1152)
    , declared_channels(channels ? channels : 1) {
    codec = avcodec_find_decoder(AV_CODEC_ID_MP3);
    assert(codec);

    context = avcodec_alloc_context3(codec);
    assert(context);

    if (channels == 2)
        context->ch_layout = AV_CHANNEL_LAYOUT_STEREO;
    else
        context->ch_layout = AV_CHANNEL_LAYOUT_MONO;

    // Pin the output format instead of inheriting FFmpeg's default.
    //
    // The caller accounts for every delivered frame as samples * channels * sizeof(int16_t) -- two
    // bytes per sample -- because that is what SceAudiodec hands the guest. The mp3 decoder offers
    // s16p first, so the default happens to be two bytes today (verified against the bundled
    // avcodec-61: supported formats are s16p and s16, and opening with no preference yields s16p).
    // Relying on that default would turn into silent data corruption the day an FFmpeg build lists a
    // float format first: the decoder would write four bytes per sample while the caller counted two.
    //
    // Asking for s16p makes the contract explicit and, more importantly, makes the check below
    // meaningful -- if the build cannot honour it, refusing at construction is better than
    // mis-accounting every frame.
    context->request_sample_fmt = AV_SAMPLE_FMT_S16P;

    const int err = avcodec_open2(context, codec, nullptr);
    assert(err == 0);

    if (context->sample_fmt != AV_SAMPLE_FMT_S16P) {
        // Not fatal to the process, but fatal to the two-byte contract this decoder is built on.
        // Leave sample_fmt as it is; receive() computes data_size from it, and the capacity check
        // there will then refuse frames rather than write more bytes than the caller counted.
        LOG_WARN("MP3 decoded to {} instead of s16p; the 16-bit output contract cannot be met.",
            av_get_sample_fmt_name(context->sample_fmt));
        context->sample_fmt = AV_SAMPLE_FMT_NONE;
    }
}
