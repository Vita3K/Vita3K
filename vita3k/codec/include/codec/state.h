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

#pragma once

#include <cstdint>
#include <mutex>
#include <queue>
#include <string>

struct AVFrame;
struct AVPacket;
struct AVCodecContext;
struct AVFormatContext;
struct AVCodecParserContext;
struct AVCodec;
struct SwrContext;
struct SwsContext;

union DecoderSize {
    struct {
        uint32_t width;
        uint32_t height;
    };
    struct {
        uint32_t samples;
    };
};

enum DecoderColorSpace {
    COLORSPACE_UNKNOWN,
    COLORSPACE_GRAYSCALE,
    COLORSPACE_YUV444P,
    COLORSPACE_YUV440P,
    COLORSPACE_YUV441P,
    COLORSPACE_YUV422P,
    COLORSPACE_YUV420P,
    COLORSPACE_YUV411P,
};

// glGet sort of API to use virtual stuff
enum class DecoderQuery {
    // Video
    WIDTH,
    HEIGHT,

    // Audio
    CHANNELS,
    BIT_RATE,
    SAMPLE_RATE,

    AT9_SAMPLE_PER_FRAME,
    AT9_SAMPLE_PER_SUPERFRAME,
    AT9_FRAMES_IN_SUPERFRAME,
    AT9_SUPERFRAME_SIZE,
};

struct DecoderState {
    AVCodecContext *context{};

    /**
     * @brief Serialises every operation that touches this decoder's mutable state.
     *
     * A guest can drive one handle from several threads, and almost nothing a decoder owns is safe
     * to share: AVCodecContext, the reorder/backlog frame, the resampler and every one of the state
     * fields below. output_capacity is the sharpest example -- it belongs to one call, so a second
     * call entering the same decoder would overwrite the first one's limit and then restore a value
     * that was never its own, letting a decoder write past the buffer it was pointed at.
     *
     * Recursive because the public entry points nest: AacDecoderState::flush() calls the base
     * DecoderState::flush(), which takes this same lock. Callers hold it for a whole operation --
     * an entire decode loop or a whole clear -- not just around individual field accesses, because
     * the invariant being protected spans the operation.
     *
     * Lock order is always state->mutex (the handle map) first, released, then this one. Never take
     * the map mutex while holding a decoder mutex.
     */
    std::recursive_mutex codec_mutex;

    /**
     * @brief Which libaudiodec codec type created this decoder, for entry points that serve one only.
     *
     * sceAudiodecPartlyDecode is documented as ATRAC9-only and its buffer sizing depends on that, so
     * it has to know the type of the handle it was given. Holding it here rather than looking the
     * handle up in the per-type sets keeps the answer with the decoder it describes: those sets are
     * cleared by sceAudiodecInitLibrary without touching the decoders themselves, so a lookup could
     * deny a decoder that is still perfectly alive. The value is fixed at creation and never changes,
     * so reading it needs no lock of its own.
     */
    uint32_t codec_type = 0;

    /**
     * @brief Whether this decoder has everything it needs to convert audio.
     *
     * A decoder whose setup failed has to be refused at creation rather than registered and failed
     * later: the guest can act on the error at creation time, but not once it has committed the
     * stream to a handle that will reject every packet. Each decoder answers for what it depends on;
     * the base has nothing to check.
     */
    virtual bool is_usable() const { return true; }

    /**
     * @brief Bytes the caller's output buffer can still take, UINT32_MAX meaning "no limit".
     *
     * This is a hard bound on one receive() call, in bytes, and every audio decoder that
     * decode_audio_frames() can create must honour it: a decoder that writes first and reports
     * afterwards cannot be made safe by the caller truncating its own counter, because the
     * overrun has already happened by then.
     *
     * What a decoder does when the whole result does not fit is its own choice, and the two
     * behaviours have to be distinguished by has_drainable_output():
     *
     *  - A drainable decoder (AAC) writes only what fits and keeps the rest buffered, so the
     *    caller can collect it with another receive().
     *  - A non-drainable decoder delivers its result in one call and cannot hold anything back,
     *    so its caller must size the buffer for one whole result before calling it. Passing a
     *    smaller capacity to such a decoder is a caller error; the decoder writes nothing and
     *    reports zero samples rather than overrunning.
     *
     * The caller owns the field and restores UINT32_MAX after its loop, so a limit cannot leak
     * into whatever drives the decoder next.
     */
    uint32_t output_capacity = UINT32_MAX;

    virtual uint32_t get(DecoderQuery query);

    /**
     * @brief Whether receive() can be called again to collect more of the current packet.
     *
     * Most decoders produce their whole result from one receive() and keep returning the same
     * buffer until the next send(); calling them a second time would duplicate that output. A
     * decoder whose resampler buffers a backlog can hand it out across several calls and reports
     * true here.
     *
     * This answers whether another call is meaningful, not whether it will produce anything: the
     * caller must still stop when receive() reports zero samples, since a decoder can hold a
     * pending frame that does not fit the remaining space.
     */
    virtual bool has_drainable_output() const { return false; }

    /**
     * @brief Largest number of samples per channel one decoded frame can hold, or 0 for "not bounded".
     *
     * A decoder that cannot hold a result back must not be sent a packet unless the caller's buffer
     * can take the whole frame -- once the packet is consumed the frame is either delivered or lost.
     * The caller uses this to check that before sending.
     *
     * It is per stream, not a global constant: an ATRAC9 superframe, an MPEG-1 MP3 frame and an
     * MPEG-2 MP3 frame hold 1024, 1152 and 576 samples per channel respectively.
     *
     * Returning 0 means the decoder opts out: the whole-frame rule does not apply to it. That is the
     * default, and it is what the AAC decoder leaves in place, because after SBR its frame size is
     * not fixed and because it keeps unconsumed output in its resampler instead of losing it.
     *
     * Callers MUST read 0 as "skip the check", not as "cannot deliver anything". The two readings
     * look similar and are not: taking 0 as "cannot deliver" stops every packet of every opt-out
     * decoder before it is ever sent.
     */
    virtual uint32_t get_max_frame_samples() const { return 0; }

    /**
     * @brief Monotonic count of receive() calls that changed anything.
     *
     * Answers "did the last receive() make progress" without having to infer it from
     * has_drainable_output(), which is an OR of several conditions and can therefore read the same
     * before and after a call that did real work. The case that forces this: an input frame is
     * consumed (frame_feedable true -> false) while the resampler already holds a backlog, so the
     * query is true both times even though the call took the frame.
     *
     * A decoder increments it when a receive() either consumed input or delivered output. A call
     * that could not run because the caller had no room, or that produced nothing and consumed
     * nothing, leaves it unchanged -- which is exactly the condition for stopping a drain loop.
     *
     * Not written to by the caller. Decoders that do not drain never need to touch it.
     */
    uint32_t progress_count = 0;

    /**
     * @brief Whether a result of @p bytes may be written under the current capacity.
     *
     * Non-drainable decoders cannot hold part of a result back, so the only safe answer when the
     * result does not fit is to write nothing. This keeps that check in one place instead of
     * letting each decoder repeat a comparison that is easy to forget.
     */
    bool fits_output_capacity(size_t bytes) const {
        return output_capacity == UINT32_MAX || bytes <= output_capacity;
    }

    /**
     * @brief Drop decoded-but-undelivered audio and reset the codec for a new stream.
     *
     * Returns whether the reset succeeded. A decoder that cannot rebuild itself has to report that
     * instead of swallowing it: sceAudiodecClearContext answers success to the guest on a plain
     * void return, and the guest then has no way to learn that the clear did not take effect and
     * that its next decode will fail. The stale audio is still discarded on the failure path, so a
     * reported failure never means "the old stream is still playable".
     */
    virtual bool flush();
    virtual bool send(const uint8_t *data, uint32_t size) = 0;
    virtual bool receive(uint8_t *data, DecoderSize *size = nullptr) = 0;
    virtual uint32_t get_es_size();

    virtual ~DecoderState();
};

struct H264Output {
    uint8_t *data;
    int width;
    int height;
    int pitch;
    bool planar;
};

struct H264Picture {
    uint32_t width, height;
    uint32_t crop_left, crop_right, crop_top, crop_bottom;
    uint64_t pts;
};

enum class H264Result { NoPicture,
    Picture,
    RetryWithPicture,
    InvalidStream,
    OutOfMemory };

class H264DecoderState {
public:
    H264DecoderState(uint32_t width, uint32_t height);
    ~H264DecoderState();
    bool initialized() const;
    static uint32_t buffer_size(DecoderSize size);
    uint32_t available_size();
    H264Result decode(const uint8_t *data, int size, uint64_t pts, uint64_t dts, const H264Output &output, H264Picture &picture);
    H264Result stop(const H264Output &output, H264Picture &picture);
    void flush();

private:
    std::mutex mutex;
    AVCodecContext *context{};
    AVCodecParserContext *parser{};
    AVPacket *packet{};
    AVFrame *frame{};
    AVFrame *scaled{};
    SwsContext *scaler{};
    bool started = false;
    bool draining = false;
    bool has_sei_clock = false;
    uint64_t origin = UINT64_MAX;

    void reset();
    int send(const uint8_t *data, int size, uint64_t pts, uint64_t dts);
    int receive(const H264Output &output, H264Picture &picture);
    int copy_picture(const H264Output &output, H264Picture &picture);
};

struct MJpegPitch {
    uint32_t x;
    uint32_t y;
};

struct MJpegDecoderOptions {
    bool use_standard_decoder;
    int downscale_ratio;
};

struct MjpegDecoderState : public DecoderState {
    bool use_standard_decoder = false;
    int downscale_ratio = 1;

    MJpegPitch pitch[4];

    DecoderColorSpace color_space_out;

    bool send(const uint8_t *data, uint32_t size) override;
    bool receive(uint8_t *data, DecoderSize *size) override;
    void configure(void *options);
    void get_pitch_info(MJpegPitch pitch[4]);
    DecoderColorSpace get_color_space();

    MjpegDecoderState();
};

struct Atrac9DecoderSavedState {
    double prev_values[2][256]{};
};

struct Atrac9DecoderState : public DecoderState {
    uint32_t config_data;
    void *decoder_handle;
    void *atrac9_info;
    uint32_t es_size_used;
    std::vector<uint8_t> result;

    /// Whether `result` holds a frame that has not been handed out yet.
    ///
    /// flush() resets the decoder, so the samples in `result` describe audio that the caller asked
    /// to discard. Clearing this on flush is what stops a receive() with no send() in between from
    /// returning the pre-flush PCM.
    bool result_ready = false;
    int superframe_frame_idx;
    int superframe_data_left;

    uint32_t get(DecoderQuery query) override;
    uint32_t get_es_size() override;

    bool send(const uint8_t *data, uint32_t size = 0) override;
    bool receive(uint8_t *data, DecoderSize *size) override;

    /// ATRAC9 hands out one frame per receive(), not a whole superframe.
    ///
    /// frameSamples and framesInSuperframe differ (a superframe is several frames), and
    /// AT9_SAMPLE_PER_SUPERFRAME exists because of that. A caller that sizes its PCM buffer from
    /// get_max_frame_samples() is sizing it for one receive().
    uint32_t get_max_frame_samples() const override;
    bool flush() override;

    void export_state(Atrac9DecoderSavedState *dest);
    void load_state(const Atrac9DecoderSavedState *src);

    explicit Atrac9DecoderState(uint32_t config_data);
    ~Atrac9DecoderState() override;
};

struct Mp3DecoderState : public DecoderState {
    const AVCodec *codec;
    uint32_t es_size_used;

    /**
     * @brief Largest number of samples per channel one frame of this stream can hold.
     *
     * MPEG-1 Layer III frames hold 1152 samples per channel; MPEG-2 and MPEG-2.5 hold 576. The
     * caller sizes its PCM buffer from the version the guest declared (2304 vs 1152 bytes per
     * channel), so the capacity check in receive() has to use the same number. Assuming 1152 for
     * every stream would demand twice the buffer an MPEG-2 stream is given and reject valid frames.
     */
    uint32_t max_frame_samples = 1152;

    /// Channel count this handle was created for. The PCM budget follows it, so a packet that would
    /// change the decoder's layout is refused before send().
    uint32_t declared_channels = 0;

    uint32_t get(DecoderQuery query) override;
    uint32_t get_es_size() override;

    bool send(const uint8_t *data, uint32_t size) override;
    bool receive(uint8_t *data, DecoderSize *size) override;

    /// Fixed by the MPEG version, see max_frame_samples.
    uint32_t get_max_frame_samples() const override { return max_frame_samples; }

    /**
     * @param channels Declared output channel count.
     * @param max_samples_per_frame Samples per channel in one frame for this stream's MPEG version.
     */
    explicit Mp3DecoderState(uint32_t channels, uint32_t max_samples_per_frame);
};

struct ADPCMHistory {
    int32_t hist1;
    int32_t hist2;
    int32_t hist3;
    int32_t hist4;
};

struct PCMDecoderState : public DecoderState {
private:
    std::vector<std::uint8_t> final_result;
    float dest_frequency;
    SwrContext *swr_mono_to_stereo = nullptr;
    SwrContext *swr_stereo = nullptr;

public:
    // there are at most 2 channels
    ADPCMHistory adpcm_history[2] = {};

    std::uint32_t source_channels;

    /**
     * @brief Playback rate of the input audio stream without modifications
     */
    float source_frequency;

    /**
     * @brief State of utilization of Sony's HEVAG (High Efficiency VAG) ADPCM.
     */
    bool he_adpcm;

    bool send(const uint8_t *data, uint32_t size) override;
    bool receive(uint8_t *data, DecoderSize *size) override;

    explicit PCMDecoderState(const float dest_frequency);
    ~PCMDecoderState() override;
};

struct AacDecoderState : public DecoderState {
    const AVCodec *codec;
    SwrContext *swr = nullptr;
    AVFrame *frame;
    uint32_t es_size_used;
    /// Channel count swr was configured to emit (the guest's declared layout).
    uint32_t out_channels = 1;

    /// Sample rate swr was configured to emit.
    int out_sample_rate = 48000;

    /**
     * @brief Channel count swr is currently configured to *read*.
     *
     * The decoded frame's layout is not fixed: an HE-AAC/SBR stream switches the decoder to twice
     * the declared channels. swr has to be told the layout the frame really has, otherwise it
     * reads only some of the planes and silently drops the rest. Kept separately from
     * @ref out_channels because the two serve different sides of the conversion.
     */
    uint32_t swr_in_channels = 0;

    /**
     * @brief Whether the current decoded frame still has to be handed to the resampler.
     *
     * Each packet's frame is fed exactly once. Feeding it again would duplicate audio; skipping it
     * would lose the packet. swr buffers whatever its output side cannot take, so the frame is
     * always supplied in full.
     */
    bool frame_feedable = false;

    /**
     * @brief Whether the one-shot diagnostic line for this stream has been written.
     *
     * Per decoder instance, not a function-local static: a static is shared by the whole process,
     * so the first decoder to reach the line silenced it for every decoder, every later game and
     * every new stream in the same one. Reset by flush(), which is where a new stream starts, so a
     * clear followed by a new stream logs its own numbers.
     *
     * A plain bool is enough because the caller holds codec_mutex for a whole decode operation --
     * the same lock that already protects output_capacity and the rest of the per-call state.
     */
    bool stream_info_logged = false;

    /**
     * @brief Set when the resampler could not be rebuilt for the layout of a new frame.
     *
     * The old context is kept, but it reads a different number of planes than the frame carries, so
     * using it would convert the wrong layout and emit wrong audio -- or read past the planes that
     * exist. Once this is set, send() refuses further packets and receive() produces nothing, so the
     * failure is an observable dead decoder rather than quietly wrong audio. flush() clears it,
     * because flushing rebuilds the resampler from the guest's declared layout.
     */
    bool resampler_broken = false;

    uint32_t get(DecoderQuery query) override;

    bool send(const uint8_t *data, uint32_t size) override;
    bool receive(uint8_t *data, DecoderSize *size) override;
    uint32_t get_es_size() override;

    /// The resampler can hold audio back, so one receive() need not empty it.
    bool has_drainable_output() const override;

    /**
     * @brief Point swr at the layout the decoded frame really has, and at the guest's output.
     *
     * Called whenever the frame's layout differs from what swr currently reads. The output side is
     * pinned to @ref out_channels so the byte count the caller computes from get(CHANNELS) always
     * matches what is actually written; the input side follows the frame so no plane is ignored.
     *
     * @param in_channels Channel count of the frame about to be fed.
     */
    bool configure_resampler(uint32_t in_channels);

    /**
     * @brief Drop all decoded but not yet delivered audio, and reset the codec.
     *
     * Overriding this matters because the resampler keeps a backlog of its own: the base class
     * only flushes libavcodec, which would leave those samples behind. After ClearContext the
     * decoder is reused for a different stream, and stale audio from the previous one must not
     * leak into it.
     *
     * Returns false when the resampler could not be rebuilt. The backlog is gone either way, but
     * the caller has to be told: the decoder is left marked broken, so every later send() refuses
     * and every receive() emits nothing. Reporting success would hide a decoder that is now
     * unusable behind a call the guest believes worked.
     */
    bool flush() override;

    /**
     * @brief Whether the resampler the constructor set up is usable.
     *
     * The constructor configures it for the layout and rate the stream starts with, and that can
     * fail. When it does there is nothing this decoder can convert with until receive() or flush()
     * rebuilds the context, and both of those may never be reached: a title that creates the
     * decoder and then only ever sends packets would keep getting API_FAIL from the first frame
     * onwards, long after the point where it could still have handled the error differently.
     *
     * The creation path asks this and unregisters the handle instead of reporting success, so a
     * decoder that cannot work is refused where the guest can still see why.
     */
    bool is_usable() const override;

    explicit AacDecoderState(uint32_t sample_rate, uint32_t channels);
    ~AacDecoderState() override;
};

struct PlayerState {
    std::string video_playing;
    std::queue<std::string> videos_queue;

    AVFormatContext *format{};
    AVCodecContext *video_context{};
    AVCodecContext *audio_context{};
    int32_t video_stream_id = -1;
    int32_t audio_stream_id = -1;

    std::queue<AVPacket *> audio_packets;
    std::queue<AVPacket *> video_packets;

    uint64_t time_of_last_frame = 0;
    uint64_t framerate_microseconds = 0;

    uint64_t last_timestamp = 0;
    uint32_t last_channels = 0;
    uint32_t last_sample_rate = 0;
    uint32_t last_sample_count = 0;

    DecoderSize get_size();
    uint64_t get_framerate_microseconds();
    uint64_t get_duration_ms(int32_t stream_id);
    uint64_t get_start_time_ms(int32_t stream_id);

    void pop_video();
    void free_video();
    void switch_video(const std::string &path);

    bool next_packet(int32_t stream_id);

    std::vector<int16_t> receive_audio();
    std::vector<uint8_t> receive_video();

    void queue(const std::string &path);

    ~PlayerState();
};

void convert_rgb_to_yuv(const uint8_t *rgba, uint8_t *yuv, uint32_t width, uint32_t height, const DecoderColorSpace color_space, bool is_bgra, int32_t in_pitch);
void convert_yuv_to_rgb(const uint8_t *yuv, uint8_t *rgba, uint32_t frame_width, const DecoderColorSpace color_space, bool is_bgra, MJpegPitch pitch[4]);
int convert_yuv_to_jpeg(const uint8_t *yuv, uint8_t *jpeg, uint32_t width, uint32_t height, uint32_t max_size, const DecoderColorSpace color_space, int32_t compress_ratio);
void copy_yuv_data_from_frame(AVFrame *frame, uint8_t *dest, const uint32_t width, const uint32_t height, bool is_p3);
void calculate_pitch_info(uint32_t width, uint32_t height, int downscale_ratio, DecoderColorSpace color_space, bool use_standard_decoder, MJpegPitch output_pitch[4]);
std::string codec_error_name(int error);
