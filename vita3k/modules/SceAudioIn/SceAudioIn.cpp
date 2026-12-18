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

#include <SDL3/SDL_audio.h>
#include <audio/state.h>
#include <cstring>
#include <util/tracy.h>
#include <util/types.h>

// The delay lives in SceThreadmgr. Pacing a grain of silence calls it from here.
DECL_EXPORT(int, sceKernelDelayThread, SceUInt delay);

// A process has one input port. Its id is never 0, and it sits in 0x80..0xFF.
#define PORT_ID 0x80

// The low five bits choose the class. Bits above that are ignored, so 0x400 is a voice port.
// 0 and 0x10 are voice, 2 and 0x12 are raw, and 0x1F takes only 48000 with 768 samples.
static int port_class(int type) {
    switch (type & 0x1F) {
    case 0x00:
    case 0x10:
        return 0;
    case 0x02:
    case 0x12:
        return 2;
    case 0x1F:
        return 0x1F;
    default:
        return -1;
    }
}

TRACY_MODULE_NAME(SceAudioIn);

enum SceAudioInPortType {
    SCE_AUDIO_IN_PORT_TYPE_VOICE = 0,
    SCE_AUDIO_IN_PORT_TYPE_RAW = 2
};

enum SceAudioInParam {
    SCE_AUDIO_IN_PARAM_FORMAT_S16_MONO = 0,
    SCE_AUDIO_IN_GETSTATUS_MUTE = 1
};

template <>
std::string to_debug_str<SceAudioInPortType>(const MemState &mem, SceAudioInPortType type) {
    switch (type) {
    case SceAudioInPortType::SCE_AUDIO_IN_PORT_TYPE_VOICE: return "SCE_AUDIO_IN_PORT_TYPE_VOICE"; break;
    case SceAudioInPortType::SCE_AUDIO_IN_PORT_TYPE_RAW: return "SCE_AUDIO_IN_PORT_TYPE_RAW"; break;
    default: return to_debug_str(mem, static_cast<std::underlying_type_t<SceAudioInPortType>>(type));
    }
}

template <>
std::string to_debug_str<SceAudioInParam>(const MemState &mem, SceAudioInParam type) {
    switch (type) {
    case SceAudioInParam::SCE_AUDIO_IN_PARAM_FORMAT_S16_MONO: return "SCE_AUDIO_IN_PARAM_FORMAT_S16_MONO"; break;
    case SceAudioInParam::SCE_AUDIO_IN_GETSTATUS_MUTE: return "SCE_AUDIO_IN_GETSTATUS_MUTE"; break;
    default: return to_debug_str(mem, static_cast<std::underlying_type_t<SceAudioInParam>>(type));
    }
}

enum SceAudioInErrorCode : uint32_t {
    //! Undefined error
    SCE_AUDIO_IN_ERROR_FATAL = 0x80260100,
    //! Bad value of port number
    SCE_AUDIO_IN_ERROR_INVALID_PORT = 0x80260101,
    //! Invalid sample length
    SCE_AUDIO_IN_ERROR_INVALID_SIZE = 0x80260102,
    //! Invalid sample frequency
    SCE_AUDIO_IN_ERROR_INVALID_SAMPLE_FREQ = 0x80260103,
    //! Invalid port type
    SCE_AUDIO_IN_ERROR_INVALID_PORT_TYPE = 0x80260104,
    //! Invalid pointer value
    SCE_AUDIO_IN_ERROR_INVALID_POINTER = 0x80260105,
    //! Invalid port param
    SCE_AUDIO_IN_ERROR_INVALID_PORT_PARAM = 0x80260106,
    //! Cannot open no ports
    SCE_AUDIO_IN_ERROR_PORT_FULL = 0x80260107,
    //! Not enough memory
    SCE_AUDIO_IN_ERROR_OUT_OF_MEMORY = 0x80260108,
    //! Port is not opened
    SCE_AUDIO_IN_ERROR_NOT_OPENED = 0x80260109,
    //! Tried to input while busy
    SCE_AUDIO_IN_ERROR_BUSY = 0x8026010A,
    //! Invalid parameter
    SCE_AUDIO_IN_ERROR_INVALID_PARAMETER = 0x8026010B
};

EXPORT(int, sceAudioInGetAdopt, SceAudioInPortType portType) {
    TRACY_FUNC(sceAudioInGetAdopt, portType);
    std::lock_guard lock(emuenv.audio.mutex);
    if (portType != SCE_AUDIO_IN_PORT_TYPE_VOICE && portType != SCE_AUDIO_IN_PORT_TYPE_RAW)
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_PORT_TYPE);
    // 1 once this foreground app has a port open, 0 when it does not.
    return emuenv.audio.in_port.running ? 1 : 0;
}

EXPORT(int, sceAudioInGetInput) {
    TRACY_FUNC(sceAudioInGetInput);
    std::lock_guard lock(emuenv.audio.mutex);
    return emuenv.audio.in_port.selected_input;
}

EXPORT(int, sceAudioInGetMicGain, int port) {
    TRACY_FUNC(sceAudioInGetMicGain, port);
    std::lock_guard lock(emuenv.audio.mutex);
    // A port that is not open is 0x80260104, the same code as a bad type.
    if (!emuenv.audio.in_port.running || port != PORT_ID)
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_PORT_TYPE);
    return emuenv.audio.in_port.mic_gain;
}

EXPORT(int, sceAudioInGetStatus, int select) {
    TRACY_FUNC(sceAudioInGetStatus, select);
    std::lock_guard lock(emuenv.audio.mutex);
    if (select != SCE_AUDIO_IN_GETSTATUS_MUTE) {
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_PARAMETER);
    }
    return emuenv.audio.in_port.running ? 0 : 1;
}

EXPORT(int, sceAudioInInput, int port, void *destPtr) {
    TRACY_FUNC(sceAudioInInput, port, destPtr);
    std::unique_lock lock(emuenv.audio.mutex);
    // An id that is not the open port, a released one included, is 0x80260109. A NULL buffer is read only after that.
    if (!emuenv.audio.in_port.running || port != PORT_ID) {
        return RET_ERROR(SCE_AUDIO_IN_ERROR_NOT_OPENED);
    }
    if (!destPtr) {
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_POINTER);
    }

    auto to_read = emuenv.audio.in_port.len_bytes;
    if (!emuenv.audio.in_port.id) {
        // No recording device. Silence still lasts one grain, or a game spins on the call.
        memset(destPtr, 0, static_cast<size_t>(to_read));
        const int rate = emuenv.audio.in_port.freq;
        lock.unlock();
        if (rate > 0 && to_read >= 2) {
            const auto usec = static_cast<uint64_t>(to_read / 2) * 1000000ull / static_cast<unsigned>(rate);
            if (usec > 0)
                CALL_EXPORT(sceKernelDelayThread, static_cast<SceUInt>(usec));
        }
        return 0;
    }
    do {
        auto readed = SDL_GetAudioStreamData(static_cast<SDL_AudioStream *>(emuenv.audio.in_port.id), destPtr, to_read);
        if (readed < 0) {
            LOG_ERROR("AudioIn: Error while reading audio stream: {}", SDL_GetError());
            return RET_ERROR(SCE_AUDIO_IN_ERROR_FATAL);
        }
        to_read -= readed;
        destPtr = reinterpret_cast<char *>(destPtr) + readed;
    } while (to_read > 0);
    return 0;
}

EXPORT(int, sceAudioInInputWithInputDeviceState) {
    TRACY_FUNC(sceAudioInInputWithInputDeviceState);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioInOpenPort, SceAudioInPortType portType, int grain, int freq, SceAudioInParam param) {
    TRACY_FUNC(sceAudioInOpenPort, portType, grain, freq, param);
    std::lock_guard lock(emuenv.audio.mutex);
    const int kind = port_class(static_cast<int>(portType));
    // The type is refused before the port count, so a bad type while one port is open is still 0x80260104.
    if (kind < 0)
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_PORT_TYPE);
    if (emuenv.audio.in_port.running)
        return RET_ERROR(SCE_AUDIO_IN_ERROR_PORT_FULL);
    // Frequency, then grain, then param. A param of anything but 0 is 0x80260106.
    if (kind == 0) {
        if (freq != 16000)
            return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_SAMPLE_FREQ);
        if (grain != 256 && grain != 512)
            return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_SIZE);
    } else if (kind == 2) {
        if (freq != 16000 && freq != 48000)
            return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_SAMPLE_FREQ);
        if (!((freq == 16000 && grain == 256) || (freq == 48000 && grain == 768)))
            return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_SIZE);
    } else {
        if (freq != 48000)
            return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_SAMPLE_FREQ);
        if (grain != 768)
            return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_SIZE);
    }
    if (static_cast<int>(param) != SCE_AUDIO_IN_PARAM_FORMAT_S16_MONO)
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_PORT_PARAM);

    SDL_AudioSpec desired = {
        .format = SDL_AUDIO_S16LE,
        .channels = 1,
        .freq = freq
    };
    emuenv.audio.in_port.id = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &desired, nullptr, nullptr);
    if (emuenv.audio.in_port.id)
        SDL_ResumeAudioStreamDevice(static_cast<SDL_AudioStream *>(emuenv.audio.in_port.id));

    emuenv.audio.in_port.len_bytes = grain * 2;
    emuenv.audio.in_port.freq = freq;
    ++emuenv.audio.input_generation;
    emuenv.audio.in_port.running = true;
    emuenv.audio.in_port.mic_gain = 0x1060;
    return PORT_ID;
}

EXPORT(int, sceAudioInOpenPortForDiag) {
    TRACY_FUNC(sceAudioInOpenPortForDiag);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioInReleasePort, int port) {
    TRACY_FUNC(sceAudioInReleasePort, port);
    std::lock_guard lock(emuenv.audio.mutex);
    if (!emuenv.audio.in_port.running || port != PORT_ID)
        return RET_ERROR(SCE_AUDIO_IN_ERROR_NOT_OPENED);
    emuenv.audio.in_port.running = false;
    emuenv.audio.in_port.freq = 0;
    if (emuenv.audio.in_port.id) {
        SDL_DestroyAudioStream(static_cast<SDL_AudioStream *>(emuenv.audio.in_port.id));
        emuenv.audio.in_port.id = nullptr;
    }
    return 0;
}

EXPORT(int, sceAudioInSelectInput, int select) {
    TRACY_FUNC(sceAudioInSelectInput, select);
    std::lock_guard lock(emuenv.audio.mutex);
    // Selecting the input that is already selected returns 0.
    if (select != emuenv.audio.in_port.selected_input)
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_PARAMETER);
    return 0;
}

EXPORT(int, sceAudioInSetMicGain, int port, int gain) {
    TRACY_FUNC(sceAudioInSetMicGain, port, gain);
    std::lock_guard lock(emuenv.audio.mutex);
    if (!emuenv.audio.in_port.running || port != PORT_ID)
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_PORT_TYPE);
    const int low = gain & 0xFFFF;
    emuenv.audio.in_port.mic_gain = (low & 0x8000) ? (low | 0xBFFF0000) : low;
    return 0;
}

EXPORT(int, sceAudioInSetMute) {
    TRACY_FUNC(sceAudioInSetMute);
    return UNIMPLEMENTED();
}
