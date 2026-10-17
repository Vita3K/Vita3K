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

#include <module/module.h>

#include <codec/state.h>
#include <codec/types.h>
#include <cpu/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>

#include <limits>
#include <unordered_map>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceJpegUser);

struct MJpegProcessDecoder {
    std::mutex mutex;
    MjpegDecoderState decoder;
};

struct MJpegState {
    std::mutex mutex;
    std::unordered_map<const MemState *, std::shared_ptr<MJpegProcessDecoder>> decoders;
};

LIBRARY_INIT(SceJpeg) {
    emuenv.kernel.obj_store.create<MJpegState>();
}

namespace jpeg {
void release_process_state(ObjectStore &obj_store, MemState &mem) {
    auto *state = obj_store.get<MJpegState>();
    const std::lock_guard lock(state->mutex);
    state->decoders.erase(&mem);
}
} // namespace jpeg

struct SceJpegMJpegInitInfo {
    SceSize size;
    int maxSplitDecoder;
    int option;
};

typedef MJpegPitch SceJpegPitch;

enum SceJpegColorSpace : int {
    SCE_JPEG_COLORSPACE_UNKNOWN = 0x00000,
    SCE_JPEG_COLORSPACE_GRAYSCALE = 0x10101,
    SCE_JPEG_COLORSPACE_YUV = 0x20000,
    SCE_JPEG_COLORSPACE_YUV444 = 0x20101,
    SCE_JPEG_COLORSPACE_YUV440 = 0x20102,
    SCE_JPEG_COLORSPACE_YUV441 = 0x20104,
    SCE_JPEG_COLORSPACE_YUV422 = 0x20201,
    SCE_JPEG_COLORSPACE_YUV420 = 0x20202,
    SCE_JPEG_COLORSPACE_YUV411 = 0x20401,
};
BOOST_DESCRIBE_ENUM(SceJpegColorSpace, SCE_JPEG_COLORSPACE_UNKNOWN, SCE_JPEG_COLORSPACE_GRAYSCALE, SCE_JPEG_COLORSPACE_YUV, SCE_JPEG_COLORSPACE_YUV444, SCE_JPEG_COLORSPACE_YUV440, SCE_JPEG_COLORSPACE_YUV441, SCE_JPEG_COLORSPACE_YUV422, SCE_JPEG_COLORSPACE_YUV420, SCE_JPEG_COLORSPACE_YUV411)

enum SceJpegDHTMode : int {
    SCE_JPEG_MJPEG_WITH_DHT,
    SCE_JPEG_MJPEG_WITHOUT_DHT,
    SCE_JPEG_MJPEG_ANY_SAMPLING_WITHOUT_DHT,
    SCE_JPEG_MJPEG_ANY_SAMPLING
};
BOOST_DESCRIBE_ENUM(SceJpegDHTMode, SCE_JPEG_MJPEG_WITH_DHT, SCE_JPEG_MJPEG_WITHOUT_DHT, SCE_JPEG_MJPEG_ANY_SAMPLING_WITHOUT_DHT, SCE_JPEG_MJPEG_ANY_SAMPLING)

enum SceJpegDownscaleMode : int {
    SCE_JPEG_MJPEG_DOWNSCALE_1_2 = 1 << 4,
    SCE_JPEG_MJPEG_DOWNSCALE_1_4 = 1 << 5,
    SCE_JPEG_MJPEG_DOWNSCALE_1_8 = 1 << 6,
    SCE_JPEG_MJPEG_DOWNSCALE_ANY = 0b111 << 4
};
BOOST_DESCRIBE_ENUM(SceJpegDownscaleMode, SCE_JPEG_MJPEG_DOWNSCALE_1_2, SCE_JPEG_MJPEG_DOWNSCALE_1_4, SCE_JPEG_MJPEG_DOWNSCALE_1_8, SCE_JPEG_MJPEG_DOWNSCALE_ANY)

enum SceJpegFormat : int {
    // YUV format
    SCE_JPEG_NO_CSC_OUTPUT = -1,
    SCE_JPEG_PIXEL_RGBA8888 = 0,
    SCE_JPEG_PIXEL_BGRA8888 = 4
};
BOOST_DESCRIBE_ENUM(SceJpegFormat, SCE_JPEG_NO_CSC_OUTPUT, SCE_JPEG_PIXEL_RGBA8888, SCE_JPEG_PIXEL_BGRA8888)

enum SceJpegColorConversion : int {
    SCE_JPEG_COLORSPACE_JFIF = 0,
    SCE_JPEG_COLORSPACE_BT601 = 0x10
};
BOOST_DESCRIBE_ENUM(SceJpegColorConversion, SCE_JPEG_COLORSPACE_JFIF, SCE_JPEG_COLORSPACE_BT601)

struct SceJpegOutputInfo {
    SceJpegColorSpace color_space;
    uint16_t width;
    uint16_t height;
    uint32_t output_size;
    uint32_t temp_buffer_size;
    uint32_t coef_buffer_size;
    SceJpegPitch pitch[4];
};

static SceJpegColorSpace convert_color_space_decoder_to_jpeg(DecoderColorSpace color_space) {
    switch (color_space) {
    case COLORSPACE_GRAYSCALE:
        return SCE_JPEG_COLORSPACE_GRAYSCALE;
    case COLORSPACE_YUV444P:
        return SCE_JPEG_COLORSPACE_YUV444;
    case COLORSPACE_YUV440P:
        return SCE_JPEG_COLORSPACE_YUV440;
    case COLORSPACE_YUV441P:
        return SCE_JPEG_COLORSPACE_YUV441;
    case COLORSPACE_YUV422P:
        return SCE_JPEG_COLORSPACE_YUV422;
    case COLORSPACE_YUV420P:
        return SCE_JPEG_COLORSPACE_YUV420;
    case COLORSPACE_YUV411P:
        return SCE_JPEG_COLORSPACE_YUV411;
    default:
        return SCE_JPEG_COLORSPACE_UNKNOWN;
    }
}

static DecoderColorSpace convert_color_space_jpeg_to_decoder(SceJpegColorSpace color_space) {
    switch (color_space) {
    case SCE_JPEG_COLORSPACE_GRAYSCALE:
        return COLORSPACE_GRAYSCALE;
    case SCE_JPEG_COLORSPACE_YUV444:
        return COLORSPACE_YUV444P;
    case SCE_JPEG_COLORSPACE_YUV440:
        return COLORSPACE_YUV440P;
    case SCE_JPEG_COLORSPACE_YUV441:
        return COLORSPACE_YUV441P;
    case SCE_JPEG_COLORSPACE_YUV422:
        return COLORSPACE_YUV422P;
    case SCE_JPEG_COLORSPACE_YUV420:
        return COLORSPACE_YUV420P;
    case SCE_JPEG_COLORSPACE_YUV411:
        return COLORSPACE_YUV411P;
    default:
        return COLORSPACE_UNKNOWN;
    }
}

// Helper functions
static SceJpegDHTMode get_DHT_mode(int decodeMode) {
    return static_cast<SceJpegDHTMode>(decodeMode & 0b111);
}

static SceJpegDownscaleMode get_downscale_mode(int decodeMode) {
    return static_cast<SceJpegDownscaleMode>(decodeMode & (0b111 << 4));
}

static int get_downscale_ratio(SceJpegDownscaleMode downscaleMode) {
    return downscaleMode != 0 ? downscaleMode / 8 : 1;
}

static bool is_standard_decoding(SceJpegDHTMode dhtMode) {
    return dhtMode == SCE_JPEG_MJPEG_WITH_DHT || dhtMode == SCE_JPEG_MJPEG_WITHOUT_DHT;
}

static bool is_unsupported_image_size(uint32_t width, uint32_t height) {
    /* Note: SCE_JPEG_ERROR_UNSUPPORT_IMAGE_SIZE is determined by the size of the decoded result,
     * not the actual image dimensions. It checks the pitch width and height, not the image's width and height.
     * If downscaling brings the image size within the supported range, this error won't occur.
     * Conversely, if downscaling results in dimensions outside the supported range, this error will be triggered.
     */
    return width < 64 || height < 64 || width > 2032 || height > 1088;
}

static std::shared_ptr<MJpegProcessDecoder> find_jpeg_decoder(KernelState &kernel, const MemState &mem) {
    auto *state = kernel.obj_store.get<MJpegState>();
    const std::lock_guard lock(state->mutex);
    const auto it = state->decoders.find(&mem);
    return it != state->decoders.end() ? it->second : nullptr;
}

template <typename T>
static T *jpeg_guest_buffer(const MemState &mem, Ptr<T> ptr, uint64_t size) {
    if (!size || size > std::numeric_limits<uint32_t>::max() || !is_valid_addr_len(mem, ptr.address(), static_cast<uint32_t>(size)))
        return nullptr;
    if (mem.use_page_table) {
        const auto first = ptr.address() / STANDARD_PAGE_SIZE;
        const auto last = (ptr.address() + size - 1) / STANDARD_PAGE_SIZE;
        for (auto page = first + 1; page <= last; ++page) {
            if (mem.page_table[page] != mem.page_table[first])
                return nullptr;
        }
    }
    return ptr.get(mem);
}

static int jpeg_convert_guest_yuv(MemState &mem, Ptr<const uint8_t> pYCbCr, Ptr<uint8_t> pRGBA,
    int frame_width, DecoderColorSpace color_space, bool is_bgra, SceJpegPitch (&pitch)[4], const char *export_name) {
    if (!pitch[0].x || !pitch[0].y || frame_width <= 0 || frame_width > std::numeric_limits<int>::max() / 4 || static_cast<uint32_t>(frame_width) < pitch[0].x)
        return RET_ERROR(SCE_JPEG_ERROR_UNSUPPORT_IMAGE_SIZE);
    uint64_t yuv_size = 0;
    for (const auto &plane : pitch)
        yuv_size += uint64_t(plane.x) * plane.y;
    const uint64_t rgba_size = (uint64_t(frame_width) * (pitch[0].y - 1) + pitch[0].x) * 4;
    const auto *yuv = jpeg_guest_buffer(mem, pYCbCr, yuv_size);
    auto *rgba = jpeg_guest_buffer(mem, pRGBA, rgba_size);
    if (!yuv || !rgba)
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_POINTER);
    convert_yuv_to_rgb(yuv, rgba, frame_width, color_space, is_bgra, pitch);
    return 0;
}

static void configure_decoder(MjpegDecoderState &decoder, int decodeMode) {
    SceJpegDHTMode dhtMode = get_DHT_mode(decodeMode);
    SceJpegDownscaleMode downscaleMode = get_downscale_mode(decodeMode);

    MJpegDecoderOptions options = {};
    options.use_standard_decoder = is_standard_decoding(dhtMode);
    options.downscale_ratio = get_downscale_ratio(downscaleMode);

    decoder.configure(&options);
}

EXPORT(int, sceJpegCreateSplitDecoder) {
    TRACY_FUNC(sceJpegCreateSplitDecoder);
    return UNIMPLEMENTED();
}

EXPORT(int, sceJpegCsc, Ptr<uint8_t> pRGBA, Ptr<const uint8_t> pYCbCr,
    uint32_t xysize, int iFrameWidth, int colorOption, int sampling) {
    TRACY_FUNC(sceJpegCsc);

    if (colorOption & SCE_JPEG_COLORSPACE_BT601) {
        STUBBED("Unhandled BT601 color conversion");
        colorOption &= ~SCE_JPEG_COLORSPACE_BT601;
    }

    if (colorOption != SCE_JPEG_PIXEL_RGBA8888)
        // sceJpegCsc only supports RGBA8888
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_COLOR_FORMAT);

    uint32_t width = xysize >> 16;
    uint32_t height = xysize & 0xFFFF;

    SceJpegColorSpace sceColorSpace = static_cast<SceJpegColorSpace>(SCE_JPEG_COLORSPACE_YUV | sampling);
    if (sceColorSpace != SCE_JPEG_COLORSPACE_GRAYSCALE && sceColorSpace != SCE_JPEG_COLORSPACE_YUV444) {
        // sceJpegCsc only supports YUV400 and YUV444
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_COLOR_FORMAT);
    }

    SceJpegPitch yuv_pitch[4];
    auto colorSpace = convert_color_space_jpeg_to_decoder(static_cast<SceJpegColorSpace>(SCE_JPEG_COLORSPACE_YUV | sampling));

    calculate_pitch_info(width, height, 0, colorSpace, false, yuv_pitch);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_STATE);
    return jpeg_convert_guest_yuv(caller->cpu->mem, pYCbCr, pRGBA, iFrameWidth, colorSpace, false, yuv_pitch, export_name);
}

EXPORT(int, sceJpegDecodeMJpeg, Ptr<const uint8_t> pJpeg, SceSize isize, Ptr<uint8_t> pRGBA, SceSize osize,
    int decodeMode, Ptr<void> pTempBuffer, SceSize tempBufferSize, Ptr<void> pCoefBuffer, SceSize coefBufferSize) {
    TRACY_FUNC(sceJpegDecodeMJpeg, pJpeg, isize, pRGBA, osize, decodeMode, pTempBuffer, tempBufferSize, pCoefBuffer, coefBufferSize);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_STATE);
    const auto &mem = caller->cpu->mem;
    const auto *jpeg = jpeg_guest_buffer(mem, pJpeg, isize);
    auto *rgba = jpeg_guest_buffer(mem, pRGBA, osize);
    if (!jpeg || !rgba)
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_POINTER);
    const auto process = find_jpeg_decoder(emuenv.kernel, mem);
    if (!process)
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_STATE);
    const std::lock_guard lock(process->mutex);
    auto &decoder = process->decoder;
    configure_decoder(decoder, decodeMode);

    // the yuv data will always be smaller than the rgba data, so osize is an upper bound
    std::vector<uint8_t> temporary(osize);
    DecoderSize size = {};

    if (!decoder.send(jpeg, isize) || !decoder.receive(temporary.data(), &size, temporary.size()))
        return RET_ERROR(SCE_JPEG_ERROR_DECODE_ERROR);

    SceJpegPitch yuv_pitch[4];
    decoder.get_pitch_info(yuv_pitch);

    if (is_unsupported_image_size(yuv_pitch[0].x, yuv_pitch[0].y)) {
        return RET_ERROR(SCE_JPEG_ERROR_UNSUPPORT_IMAGE_SIZE);
    }

    if (uint64_t(yuv_pitch[0].x) * yuv_pitch[0].y * 4 > osize)
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_DATA_SIZE);
    convert_yuv_to_rgb(temporary.data(), rgba, yuv_pitch[0].x, decoder.get_color_space(), false, yuv_pitch);

    // Top 16 bits = pitch_width, bottom 16 bits = pitch_height.
    return (yuv_pitch[0].x << 16u) | yuv_pitch[0].y;
}

EXPORT(int, sceJpegDecodeMJpegYCbCr, Ptr<const uint8_t> pJpeg, SceSize isize,
    Ptr<uint8_t> pYCbCr, SceSize osize, int decodeMode, Ptr<void> pCoefBuffer, SceSize coefBufferSize) {
    TRACY_FUNC(sceJpegDecodeMJpegYCbCr, pJpeg, isize, pYCbCr, osize, decodeMode, pCoefBuffer, coefBufferSize);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_STATE);
    const auto &mem = caller->cpu->mem;
    const auto *jpeg = jpeg_guest_buffer(mem, pJpeg, isize);
    auto *yuv = jpeg_guest_buffer(mem, pYCbCr, osize);
    if (!jpeg || !yuv)
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_POINTER);
    const auto process = find_jpeg_decoder(emuenv.kernel, mem);
    if (!process)
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_STATE);
    const std::lock_guard lock(process->mutex);
    auto &decoder = process->decoder;
    configure_decoder(decoder, decodeMode);

    DecoderSize size = {};

    if (!decoder.send(jpeg, isize) || !decoder.receive(yuv, &size, osize))
        return RET_ERROR(SCE_JPEG_ERROR_DECODE_ERROR);

    SceJpegPitch yuv_pitch[4];
    decoder.get_pitch_info(yuv_pitch);

    // Top 16 bits = pitch_width, bottom 16 bits = pitch_height.
    return (yuv_pitch[0].x << 16u) | yuv_pitch[0].y;
}

EXPORT(int, sceJpegDeleteSplitDecoder) {
    TRACY_FUNC(sceJpegDeleteSplitDecoder);
    return UNIMPLEMENTED();
}

EXPORT(int, sceJpegFinishMJpeg) {
    TRACY_FUNC(sceJpegFinishMJpeg);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_JPEG_ERROR_CANNOT_FINISH);
    jpeg::release_process_state(emuenv.kernel.obj_store, caller->cpu->mem);

    return 0;
}

EXPORT(int, sceJpegGetOutputInfo, Ptr<const uint8_t> pJpeg, SceSize isize,
    SceJpegFormat format, int decodeMode, Ptr<SceJpegOutputInfo> output) {
    /* Note: This implementation matches the basic functionality of PS Vita's sceJpegGetOutputInfo,
     * but with the following limitations:
     * 1. YUV441 is currently not supported due to FFmpeg limitations. While no games are known to use
     *    YUV441, improvements may be necessary if such games are found.
     * 2. JPEG files with non-standard MCUs will be processed without errors in Vita3K, whereas they
     *    would cause decoding errors on the PS Vita.
     * 3. The calculation of coefBufferSize is not supported.
     */
    TRACY_FUNC(sceJpegGetOutputInfo, pJpeg, isize, format, decodeMode, output);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_STATE);
    const auto &mem = caller->cpu->mem;
    const auto *jpeg = jpeg_guest_buffer(mem, pJpeg, isize);
    auto *output_info = jpeg_guest_buffer(mem, output, sizeof(SceJpegOutputInfo));
    if (!jpeg || !output_info)
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_POINTER);

    if (format != SCE_JPEG_NO_CSC_OUTPUT && format != SCE_JPEG_PIXEL_RGBA8888 && format != SCE_JPEG_PIXEL_BGRA8888)
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_COLOR_FORMAT);

    const auto process = find_jpeg_decoder(emuenv.kernel, mem);
    if (!process)
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_STATE);
    const std::lock_guard lock(process->mutex);
    auto &decoder = process->decoder;
    configure_decoder(decoder, decodeMode);

    DecoderSize size = {};

    if (!decoder.send(jpeg, isize) || !decoder.receive(nullptr, &size))
        return RET_ERROR(SCE_JPEG_ERROR_DECODE_ERROR);

    *output_info = {};
    output_info->color_space = convert_color_space_decoder_to_jpeg(decoder.get_color_space());

    SceJpegDHTMode dhtMode = get_DHT_mode(decodeMode);
    bool isStandardDecodingMode = is_standard_decoding(dhtMode);

    // Check for unsupported color spaces in standard decoding
    if (isStandardDecodingMode && output_info->color_space == SCE_JPEG_COLORSPACE_GRAYSCALE) {
        return RET_ERROR(SCE_JPEG_ERROR_UNSUPPORT_COLORSPACE);
    }

    if (isStandardDecodingMode && (output_info->color_space != SCE_JPEG_COLORSPACE_YUV420 && output_info->color_space != SCE_JPEG_COLORSPACE_YUV422)) {
        return RET_ERROR(SCE_JPEG_ERROR_UNSUPPORT_SAMPLING);
    }

    // Check for unsupported color conversion in extended decoding
    if (!isStandardDecodingMode && format != SCE_JPEG_NO_CSC_OUTPUT) {
        return RET_ERROR(SCE_JPEG_ERROR_UNSUPPORT_DOWNSCALE);
    }

    // Fill basic output information
    output_info->width = size.width;
    output_info->height = size.height;
    // Should be 0 most of the time but I believe it causes more problems
    // for it to be 0 when it shouldn't than the opposite
    output_info->coef_buffer_size = 0x100;

    decoder.get_pitch_info(output_info->pitch);

    int totalYuvSize = 0;

    // Calculate total YUV buffer size
    for (int i = 0; i < 4; i++) {
        totalYuvSize += output_info->pitch[i].x * output_info->pitch[i].y;
    }

    // Adjust output information based on format
    if (format != SCE_JPEG_NO_CSC_OUTPUT) {
        // Adjust for RGBA or BGRA format
        output_info->pitch[0].x *= 4;
        output_info->pitch[1] = output_info->pitch[2] = output_info->pitch[3] = { 0, 0 };

        output_info->temp_buffer_size = align(totalYuvSize, 256);
        output_info->output_size = align(output_info->pitch[0].x * output_info->pitch[0].y, 256);
    } else {
        // No color space conversion
        output_info->output_size = align(totalYuvSize, 256);
    }

    return 0;
}

EXPORT(int, sceJpegInitMJpeg, int maxSplitDecoder) {
    TRACY_FUNC(sceJpegInitMJpeg, maxSplitDecoder);
    if (maxSplitDecoder > 0)
        STUBBED("Ignoring non-zero maxSplitDecoder parameter");

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_JPEG_ERROR_CANNOT_INIT);
    auto *state = emuenv.kernel.obj_store.get<MJpegState>();
    const std::lock_guard lock(state->mutex);
    state->decoders.insert_or_assign(&caller->cpu->mem, std::make_shared<MJpegProcessDecoder>());
    return 0;
}

EXPORT(int, sceJpegInitMJpegWithParam, Ptr<const SceJpegMJpegInitInfo> param) {
    TRACY_FUNC(sceJpegInitMJpegWithParam, param);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_JPEG_ERROR_CANNOT_INIT);
    SceJpegMJpegInitInfo info{};
    if (!read_guest_memory(caller->cpu->mem, param.address(), &info, sizeof(info)))
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_POINTER);
    return CALL_EXPORT(sceJpegInitMJpeg, info.maxSplitDecoder);
}

EXPORT(int, sceJpegMJpegCsc, Ptr<uint8_t> pRGBA, Ptr<const uint8_t> pYCbCr,
    uint32_t xysize, int iFrameWidth, int colorOption, int sampling) {
    TRACY_FUNC(sceJpegMJpegCsc, pRGBA, pYCbCr, xysize, iFrameWidth, colorOption, sampling);

    if (colorOption & SCE_JPEG_COLORSPACE_BT601) {
        STUBBED("Unhandled BT601 color conversion");
        colorOption &= ~SCE_JPEG_COLORSPACE_BT601;
    }

    if (colorOption != SCE_JPEG_PIXEL_RGBA8888 && colorOption != SCE_JPEG_PIXEL_BGRA8888)
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_COLOR_FORMAT);

    uint32_t width = xysize >> 16;
    uint32_t height = xysize & 0xFFFF;

    if (is_unsupported_image_size(width, height)) {
        return RET_ERROR(SCE_JPEG_ERROR_UNSUPPORT_IMAGE_SIZE);
    }

    SceJpegPitch yuv_pitch[4];
    auto colorSpace = convert_color_space_jpeg_to_decoder(static_cast<SceJpegColorSpace>(SCE_JPEG_COLORSPACE_YUV | sampling));

    calculate_pitch_info(width, height, 0, colorSpace, true, yuv_pitch);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_JPEG_ERROR_INVALID_STATE);
    return jpeg_convert_guest_yuv(caller->cpu->mem, pYCbCr, pRGBA, iFrameWidth, colorSpace, colorOption == SCE_JPEG_PIXEL_BGRA8888, yuv_pitch, export_name);
}

EXPORT(int, sceJpegSplitDecodeMJpeg) {
    TRACY_FUNC(sceJpegSplitDecodeMJpeg);
    return UNIMPLEMENTED();
}
