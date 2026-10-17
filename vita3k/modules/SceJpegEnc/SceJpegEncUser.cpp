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

#include <util/tracy.h>
TRACY_MODULE_NAME(SceJpegEncUser);

struct SceJpegEncoderContext {
    int32_t inWidth;
    int32_t inHeight;
    int32_t pixelFormat;
    Ptr<uint8_t> outBuffer;
    uint32_t outSize;
    SceJpegEncoderInitParamOption option;

    int32_t compressRatio;
    int32_t headerMode;
};

static MemState *jpeg_caller_mem(EmuEnvState &emuenv, SceUID thread_id) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    return caller ? &caller->cpu->mem : nullptr;
}

static bool jpeg_guest_range_valid(const MemState &mem, Address address, uint64_t size) {
    const uint64_t end = static_cast<uint64_t>(address) + size;
    return address && size && end <= 0xfffff000ULL && is_valid_addr_range(mem, address, static_cast<Address>(end));
}

template <typename T>
static T *jpeg_guest_object(MemState &mem, Ptr<T> pointer) {
    return jpeg_guest_range_valid(mem, pointer.address(), sizeof(T)) ? pointer.get(mem) : nullptr;
}

static uint8_t *jpeg_guest_buffer(MemState &mem, Ptr<uint8_t> pointer, uint64_t size) {
    return jpeg_guest_range_valid(mem, pointer.address(), size) ? pointer.get(mem) : nullptr;
}

static uint64_t jpeg_yuv_buffer_size(const SceJpegEncoderContext &context) {
    if (context.inWidth <= 0 || context.inHeight <= 0 || context.inWidth > 1920 || context.inHeight > 1088)
        return 0;
    const uint64_t pixels = static_cast<uint64_t>(context.inWidth) * context.inHeight;
    switch (context.pixelFormat & 0xf) {
    case SCE_JPEGENC_PIXEL_YCBCR420:
        return ((context.inWidth | context.inHeight) & 1) ? 0 : pixels * 3 / 2;
    case SCE_JPEGENC_PIXEL_YCBCR422:
        return (context.inWidth & 1) ? 0 : pixels * 2;
    default:
        return 0;
    }
}

static int sceJpegEncoderInitImpl(MemState &mem, Ptr<SceJpegEncoderContext> context_ptr, int32_t inWidth, int32_t inHeight, int32_t pixelFormat, Ptr<uint8_t> outBuffer, uint32_t outSize, SceJpegEncoderInitParamOption option = SCE_JPEGENC_INIT_PARAM_OPTION_NONE) {
    auto *context = jpeg_guest_object(mem, context_ptr);
    if (!context || !jpeg_guest_buffer(mem, outBuffer, outSize))
        return SCE_JPEGENC_ERROR_INVALID_POINTER;
    context->inWidth = inWidth;
    context->inHeight = inHeight;
    context->pixelFormat = pixelFormat;
    context->outBuffer = outBuffer;
    context->outSize = outSize;
    context->option = option;

    context->compressRatio = 64;
    context->headerMode = SCE_JPEGENC_HEADER_MODE_JPEG;

    return 0;
}

EXPORT(int, sceJpegEncoderCsc, Ptr<SceJpegEncoderContext> context_ptr, Ptr<uint8_t> outBuffer, Ptr<uint8_t> inBuffer, int32_t inPitch, int32_t inPixelFormat) {
    MemState *mem = jpeg_caller_mem(emuenv, thread_id);
    if (!mem)
        return SCE_JPEGENC_ERROR_INVALID_POINTER;
    auto *context = jpeg_guest_object(*mem, context_ptr);
    if (!context)
        return SCE_JPEGENC_ERROR_INVALID_POINTER;
    TRACY_FUNC(sceJpegEncoderCsc, context_ptr, outBuffer, inBuffer, inPitch, inPixelFormat);

    DecoderColorSpace color_space = COLORSPACE_UNKNOWN;
    bool is_bgra;

    switch (context->pixelFormat & 0xF) {
    case SCE_JPEGENC_PIXEL_YCBCR422:
        color_space = COLORSPACE_YUV422P;
        break;
    case SCE_JPEGENC_PIXEL_YCBCR420:
        color_space = COLORSPACE_YUV420P;
        break;
    default:
        return SCE_JPEGENC_ERROR_INVALID_PIXELFORMAT;
    }

    if (context->inWidth <= 0 || context->inHeight <= 0 || context->inWidth > 1920 || context->inHeight > 1088 || inPitch < context->inWidth || inPitch > 2048)
        return SCE_JPEGENC_ERROR_IMAGE_SIZE;
    const uint64_t input_size = static_cast<uint64_t>(inPitch) * context->inHeight * 4;
    const uint64_t output_size = jpeg_yuv_buffer_size(*context);
    if (!output_size)
        return SCE_JPEGENC_ERROR_IMAGE_SIZE;
    const auto inBufferData = jpeg_guest_buffer(*mem, inBuffer, input_size);
    const auto outBufferData = jpeg_guest_buffer(*mem, outBuffer, output_size);
    if (!inBufferData || !outBufferData)
        return SCE_JPEGENC_ERROR_INVALID_POINTER;

    switch (inPixelFormat) {
    case SCE_JPEGENC_PIXEL_RGBA8888:
        is_bgra = false;
        break;
    case SCE_JPEGENC_PIXEL_BGRA8888:
        is_bgra = true;
        break;
    default:
        return SCE_JPEGENC_ERROR_INVALID_PIXELFORMAT;
    }

    convert_rgb_to_yuv(inBufferData, outBufferData, context->inWidth, context->inHeight, color_space, is_bgra, inPitch);

    return 0;
}

EXPORT(int, sceJpegEncoderEncode, Ptr<SceJpegEncoderContext> context_ptr, Ptr<uint8_t> inBuffer) {
    MemState *mem = jpeg_caller_mem(emuenv, thread_id);
    if (!mem)
        return SCE_JPEGENC_ERROR_INVALID_POINTER;
    auto *context = jpeg_guest_object(*mem, context_ptr);
    if (!context)
        return SCE_JPEGENC_ERROR_INVALID_POINTER;
    TRACY_FUNC(sceJpegEncoderEncode, context_ptr, inBuffer);

    const uint64_t input_size = jpeg_yuv_buffer_size(*context);
    if (!input_size || !context->outSize)
        return SCE_JPEGENC_ERROR_IMAGE_SIZE;
    const auto inBufferData = jpeg_guest_buffer(*mem, inBuffer, input_size);
    const auto outBufferData = jpeg_guest_buffer(*mem, context->outBuffer, context->outSize);
    if (!inBufferData || !outBufferData)
        return SCE_JPEGENC_ERROR_INVALID_POINTER;

    int width = context->inWidth;
    int height = context->inHeight;

    DecoderColorSpace color_space = COLORSPACE_UNKNOWN;

    switch (context->pixelFormat & 0xF) {
    case SCE_JPEGENC_PIXEL_YCBCR422:
        color_space = COLORSPACE_YUV422P;
        break;
    case SCE_JPEGENC_PIXEL_YCBCR420:
        color_space = COLORSPACE_YUV420P;
        break;
    default:
        return SCE_JPEGENC_ERROR_INVALID_PIXELFORMAT;
    }

    uint32_t size = convert_yuv_to_jpeg(inBufferData, outBufferData, width, height, context->outSize, color_space, context->compressRatio);

    if (size == -1) {
        return SCE_JPEGENC_ERROR_INSUFFICIENT_BUFFER;
    }

    return size;
}

EXPORT(int, sceJpegEncoderEnd, Ptr<SceJpegEncoderContext> context) {
    TRACY_FUNC(sceJpegEncoderEnd, context);
    return 0;
}

EXPORT(int, sceJpegEncoderGetContextSize) {
    TRACY_FUNC(sceJpegEncoderGetContextSize);
    return sizeof(SceJpegEncoderContext);
}

EXPORT(int, sceJpegEncoderInit, Ptr<SceJpegEncoderContext> context, int32_t inWidth, int32_t inHeight, int32_t pixelFormat, Ptr<uint8_t> outBuffer, uint32_t outSize) {
    TRACY_FUNC(sceJpegEncoderInit, context, inWidth, inHeight, pixelFormat, outBuffer, outSize);
    MemState *mem = jpeg_caller_mem(emuenv, thread_id);
    return mem ? sceJpegEncoderInitImpl(*mem, context, inWidth, inHeight, pixelFormat, outBuffer, outSize, SCE_JPEGENC_INIT_PARAM_OPTION_NONE) : SCE_JPEGENC_ERROR_INVALID_POINTER;
}

EXPORT(int, sceJpegEncoderInitWithParam, Ptr<SceJpegEncoderContext> context, Ptr<const SceJpegEncoderInitParam> initParam) {
    TRACY_FUNC(sceJpegEncoderInitWithParam, context, initParam);
    MemState *mem = jpeg_caller_mem(emuenv, thread_id);
    if (!mem)
        return SCE_JPEGENC_ERROR_INVALID_POINTER;
    const auto *params = jpeg_guest_object(*mem, initParam);
    if (!params)
        return SCE_JPEGENC_ERROR_INVALID_POINTER;
    return sceJpegEncoderInitImpl(*mem, context, params->inWidth, params->inHeight, params->pixelFormat, params->outBuffer, params->outSize, params->option);
}

EXPORT(int, sceJpegEncoderSetCompressionRatio, Ptr<SceJpegEncoderContext> context_ptr, int32_t ratio) {
    MemState *mem = jpeg_caller_mem(emuenv, thread_id);
    if (!mem)
        return SCE_JPEGENC_ERROR_INVALID_POINTER;
    auto *context = jpeg_guest_object(*mem, context_ptr);
    if (!context)
        return SCE_JPEGENC_ERROR_INVALID_POINTER;
    TRACY_FUNC(sceJpegEncoderSetCompressionRatio, context, ratio);
    if (ratio < 0 || ratio > 255) {
        return SCE_JPEGENC_ERROR_INVALID_COMPRATIO;
    }
    context->compressRatio = ratio;
    return 0;
}

EXPORT(int, sceJpegEncoderSetHeaderMode, Ptr<SceJpegEncoderContext> context_ptr, int32_t mode) {
    MemState *mem = jpeg_caller_mem(emuenv, thread_id);
    if (!mem)
        return SCE_JPEGENC_ERROR_INVALID_POINTER;
    auto *context = jpeg_guest_object(*mem, context_ptr);
    if (!context)
        return SCE_JPEGENC_ERROR_INVALID_POINTER;
    TRACY_FUNC(sceJpegEncoderSetHeaderMode, context, mode);
    if (mode != SCE_JPEGENC_HEADER_MODE_JPEG && mode != SCE_JPEGENC_HEADER_MODE_MJPEG) {
        return SCE_JPEGENC_ERROR_INVALID_HEADER_MODE;
    } else if (mode == SCE_JPEGENC_HEADER_MODE_MJPEG) {
        return STUBBED("SCE_JPEGENC_HEADER_MODE_MJPEG is not supported");
    }
    context->headerMode = mode;
    return 0;
}

EXPORT(int, sceJpegEncoderSetOutputAddr, Ptr<SceJpegEncoderContext> context_ptr, Ptr<uint8_t> outBuffer, uint32_t outSize) {
    MemState *mem = jpeg_caller_mem(emuenv, thread_id);
    if (!mem)
        return SCE_JPEGENC_ERROR_INVALID_POINTER;
    auto *context = jpeg_guest_object(*mem, context_ptr);
    if (!context || !jpeg_guest_buffer(*mem, outBuffer, outSize))
        return SCE_JPEGENC_ERROR_INVALID_POINTER;
    TRACY_FUNC(sceJpegEncoderSetOutputAddr, context, outBuffer, outSize);
    context->outBuffer = outBuffer;
    context->outSize = outSize;
    return 0;
}

EXPORT(int, sceJpegEncoderSetValidRegion, Ptr<SceJpegEncoderContext> context, int32_t inWidth, int32_t inHeight) {
    TRACY_FUNC(sceJpegEncoderSetValidRegion, context, inWidth, inHeight);
    return UNIMPLEMENTED();
}
