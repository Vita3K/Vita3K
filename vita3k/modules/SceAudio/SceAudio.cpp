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

#include <audio/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <util/lock_and_find.h>
#include <util/tracy.h>

TRACY_MODULE_NAME(SceAudio);

enum SceAudioOutMode {
    SCE_AUDIO_OUT_MODE_MONO = 0,
    SCE_AUDIO_OUT_MODE_STEREO = 1
};

enum SceAudioOutAlcMode {
    SCE_AUDIO_ALC_OFF,
    SCE_AUDIO_ALC_MODE1,
    SCE_AUDIO_ALC_MODE_MAX
};

enum SceAudioOutPortType {
    //! Used for main audio output, freq must be set to 48000 Hz
    SCE_AUDIO_OUT_PORT_TYPE_MAIN = 0,
    //! Used for Background Music port
    SCE_AUDIO_OUT_PORT_TYPE_BGM = 1,
    //! Used for voice chat port
    SCE_AUDIO_OUT_PORT_TYPE_VOICE = 2
};

enum SceAudioOutErrorCode : uint32_t {
    SCE_AUDIO_OUT_ERROR_NOT_OPENED = 0x80260001,
    SCE_AUDIO_OUT_ERROR_BUSY = 0x80260002,
    SCE_AUDIO_OUT_ERROR_INVALID_PORT = 0x80260003,
    SCE_AUDIO_OUT_ERROR_INVALID_POINTER = 0x80260004,
    SCE_AUDIO_OUT_ERROR_PORT_FULL = 0x80260005,
    SCE_AUDIO_OUT_ERROR_INVALID_SIZE = 0x80260006,
    SCE_AUDIO_OUT_ERROR_INVALID_FORMAT = 0x80260007,
    SCE_AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ = 0x80260008,
    SCE_AUDIO_OUT_ERROR_INVALID_VOLUME = 0x80260009,
    SCE_AUDIO_OUT_ERROR_INVALID_PORT_TYPE = 0x8026000A,
    SCE_AUDIO_OUT_ERROR_INVALID_FX_TYPE = 0x8026000B,
    SCE_AUDIO_OUT_ERROR_INVALID_CONF_TYPE = 0x8026000C,
    SCE_AUDIO_OUT_ERROR_OUT_OF_MEMORY = 0x8026000D
};

enum SceAudioOutChannelFlag {
    SCE_AUDIO_VOLUME_FLAG_L_CH = 1, //!< Left Channel
    SCE_AUDIO_VOLUME_FLAG_R_CH = 2 //!< Right Channel
};

enum SceAudioOutConfigType {
    SCE_AUDIO_OUT_CONFIG_TYPE_LEN,
    SCE_AUDIO_OUT_CONFIG_TYPE_FREQ,
    SCE_AUDIO_OUT_CONFIG_TYPE_MODE
};

template <>
std::string to_debug_str<SceAudioOutPortType>(const MemState &mem, SceAudioOutPortType type) {
    switch (type) {
    case SCE_AUDIO_OUT_PORT_TYPE_MAIN:
        return "SCE_AUDIO_OUT_PORT_TYPE_MAIN";
    case SCE_AUDIO_OUT_PORT_TYPE_BGM:
        return "SCE_AUDIO_OUT_PORT_TYPE_BGM";
    case SCE_AUDIO_OUT_PORT_TYPE_VOICE:
        return "SCE_AUDIO_OUT_PORT_TYPE_VOICE";
    }
    return std::to_string(type);
}

template <>
std::string to_debug_str<SceAudioOutConfigType>(const MemState &mem, SceAudioOutConfigType type) {
    switch (type) {
    case SCE_AUDIO_OUT_CONFIG_TYPE_LEN:
        return "SCE_AUDIO_OUT_CONFIG_TYPE_LEN";
    case SCE_AUDIO_OUT_CONFIG_TYPE_FREQ:
        return "SCE_AUDIO_OUT_CONFIG_TYPE_FREQ";
    case SCE_AUDIO_OUT_CONFIG_TYPE_MODE:
        return "SCE_AUDIO_OUT_CONFIG_TYPE_MODE";
    }
    return std::to_string(type);
}

template <>
std::string to_debug_str<SceAudioOutMode>(const MemState &mem, SceAudioOutMode type) {
    switch (type) {
    case SCE_AUDIO_OUT_MODE_MONO:
        return "SCE_AUDIO_OUT_MODE_MONO";
    case SCE_AUDIO_OUT_MODE_STEREO:
        return "SCE_AUDIO_OUT_MODE_STEREO";
    }
    return std::to_string(type);
}

template <>
std::string to_debug_str<SceAudioOutAlcMode>(const MemState &mem, SceAudioOutAlcMode type) {
    switch (type) {
    case SCE_AUDIO_ALC_OFF:
        return "SCE_AUDIO_ALC_OFF";
    case SCE_AUDIO_ALC_MODE1:
        return "SCE_AUDIO_ALC_MODE1";
    case SCE_AUDIO_ALC_MODE_MAX:
        return "SCE_AUDIO_ALC_MODE_MAX";
    }
    return std::to_string(type);
}

template <>
std::string to_debug_str<SceAudioOutChannelFlag>(const MemState &mem, SceAudioOutChannelFlag type) {
    switch (static_cast<uint32_t>(type)) {
    case SCE_AUDIO_VOLUME_FLAG_L_CH:
        return "SCE_AUDIO_VOLUME_FLAG_L_CH";
    case SCE_AUDIO_VOLUME_FLAG_R_CH:
        return "SCE_AUDIO_VOLUME_FLAG_R_CH";
        // Third case for special flag SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH
        // passed by games to set the volume of both channels at the same time
    case (SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH):
        return "SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH";
    }
    return std::to_string(type);
}

EXPORT(int, sceAudioOutGetAdopt, SceAudioOutPortType type) {
    TRACY_FUNC(sceAudioOutGetAdopt, type);
    // this is used in case the vita is using voice chat, not useful for us
    // all types of audio ports are always enabled
    return 1;
}

// A length is a multiple of 64, from 64 through 65472. 0, 63, 65 and 65536 are refused.
static bool length_ok(int len) {
    return len > 0 && len <= 65472 && (len % 64) == 0;
}

// Rates the hardware names. 96000 and anything else are not among them.
static bool recognized_freq(int freq) {
    switch (freq) {
    case 8000:
    case 11025:
    case 12000:
    case 16000:
    case 22050:
    case 24000:
    case 32000:
    case 44100:
    case 48000:
        return true;
    default:
        return false;
    }
}

// Main takes only 48000. BGM and voice take every named rate, and refuse 96000.
static bool freq_ok(int type, int freq) {
    if (!recognized_freq(freq))
        return false;
    if (type == SCE_AUDIO_OUT_PORT_TYPE_MAIN)
        return freq == 48000;
    return true;
}

// A port id's high byte is its type and its low byte is its slot. A type this process doesn't have is
// refused before the slot is looked up. Main has eight slots, and BGM and voice have one each.
static int missing_port_error(int port) {
    const unsigned id = static_cast<unsigned>(port);
    const unsigned type = id >> 8;
    const unsigned index = id & 0xFF;
    if (type > SCE_AUDIO_OUT_PORT_TYPE_VOICE)
        return SCE_AUDIO_OUT_ERROR_INVALID_PORT_TYPE;
    const unsigned slots = type == SCE_AUDIO_OUT_PORT_TYPE_MAIN ? 8u : 1u;
    if (index >= slots)
        return SCE_AUDIO_OUT_ERROR_INVALID_PORT;
    return SCE_AUDIO_OUT_ERROR_NOT_OPENED;
}

EXPORT(int, sceAudioOutGetConfig, int port, SceAudioOutConfigType type) {
    TRACY_FUNC(sceAudioOutGetConfig, port, type);
    const AudioOutPortPtr prt = lock_and_find(port, emuenv.audio.out_ports, emuenv.audio.mutex);
    if (!prt)
        return RET_ERROR(missing_port_error(port));
    switch (type) {
    case SCE_AUDIO_OUT_CONFIG_TYPE_LEN:
        return prt->len;
    case SCE_AUDIO_OUT_CONFIG_TYPE_FREQ:
        return prt->freq;
    case SCE_AUDIO_OUT_CONFIG_TYPE_MODE:
        return prt->mode;
    default:
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_CONF_TYPE);
    }
}

EXPORT(int, sceAudioOutGetPortVolume_forUser) {
    TRACY_FUNC(sceAudioOutGetPortVolume_forUser);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioOutOpenPort, SceAudioOutPortType type, int len, int freq, SceAudioOutMode mode) {
    TRACY_FUNC(sceAudioOutOpenPort, type, len, freq, mode);
    if (type < SCE_AUDIO_OUT_PORT_TYPE_MAIN || type > SCE_AUDIO_OUT_PORT_TYPE_VOICE) {
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_PORT_TYPE);
    }
    if (!freq_ok(type, freq)) {
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ);
    }
    if ((mode != SCE_AUDIO_OUT_MODE_MONO) && (mode != SCE_AUDIO_OUT_MODE_STEREO)) {
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_FORMAT);
    }
    if (!length_ok(len)) {
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_SIZE);
    }

    const int channels = (mode == SCE_AUDIO_OUT_MODE_MONO) ? 1 : 2;

    // The id is the type in the high byte and a free slot in the low byte. Main has eight, BGM and voice one.
    // Refuse a full type before the host stream exists, so the extra open does not leak a device.
    const unsigned slots = type == SCE_AUDIO_OUT_PORT_TYPE_MAIN ? 8u : 1u;
    const int base = type << 8;
    const auto free_slot = [&]() {
        for (unsigned slot = 0; slot < slots; slot++) {
            const int candidate = base | static_cast<int>(slot);
            if (!emuenv.audio.out_ports.count(candidate))
                return candidate;
        }
        return -1;
    };
    {
        const std::lock_guard<std::mutex> lock(emuenv.audio.mutex);
        if (free_slot() < 0)
            return RET_ERROR(SCE_AUDIO_OUT_ERROR_PORT_FULL);
    }

    AudioOutPortPtr port = emuenv.audio.open_port(channels, freq, len);
    if (!port)
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_NOT_OPENED);

    // Save the port configuration
    port->type = type;
    port->len = len;
    port->freq = freq;
    port->mode = mode;

    const std::lock_guard<std::mutex> lock(emuenv.audio.mutex);
    const int port_id = free_slot();
    if (port_id < 0)
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_PORT_FULL);
    emuenv.audio.out_ports.emplace(port_id, port);

    return port_id;
}

EXPORT(int, sceAudioOutOutput, int port, const void *buf) {
    TRACY_FUNC(sceAudioOutOutput, port, buf);
    const AudioOutPortPtr prt = lock_and_find(port, emuenv.audio.out_ports, emuenv.audio.mutex);
    if (!prt) {
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_PORT);
    }

    // Empty "buf" variable is valid. It mean wait until sound output is completed.
    // Because this function always returns when all sound is out, then on empty buf it returns immediately.
    // Return value is the number of samples (value of 0 or greater) registered to the audio driver for normal termination.
    if (!buf)
        return 0;

    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_PORT);
    const ThreadState::HostWait waiting(*thread);
    emuenv.audio.audio_output(*prt, buf);
    return prt->len;
}

EXPORT(int, sceAudioOutGetRestSample, int port) {
    TRACY_FUNC(sceAudioOutGetRestSample, port);
    const AudioOutPortPtr prt = lock_and_find(port, emuenv.audio.out_ports, emuenv.audio.mutex);
    if (!prt) {
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_PORT);
    }
    int samples_available = emuenv.audio.get_rest_sample(*prt);
    if (prt->type == SCE_AUDIO_OUT_PORT_TYPE_MAIN) {
        samples_available = std::clamp(samples_available, 0, prt->len);
    } else {
        // for other port types only the granularity value set for the len argument or 0 can be returned.
        if (samples_available < prt->len / 2)
            samples_available = 0;
        else
            samples_available = prt->len;
    }
    return samples_available;
}

EXPORT(int, sceAudioOutOpenExtPort) {
    TRACY_FUNC(sceAudioOutOpenExtPort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioOutReleasePort, int port) {
    TRACY_FUNC(sceAudioOutReleasePort, port);
    const std::lock_guard<std::mutex> guard(emuenv.audio.mutex);
    if (!emuenv.audio.out_ports.erase(port)) {
        return RET_ERROR(missing_port_error(port));
    }

    return 0;
}

EXPORT(int, sceAudioOutSetAdoptMode) {
    TRACY_FUNC(sceAudioOutSetAdoptMode);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioOutSetAdopt_forUser) {
    TRACY_FUNC(sceAudioOutSetAdopt_forUser);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioOutSetAlcMode, SceAudioOutAlcMode mode) {
    TRACY_FUNC(sceAudioOutSetAlcMode, mode);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioOutSetCompress) {
    TRACY_FUNC(sceAudioOutSetCompress);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioOutSetConfig, int port, int len, int freq, int mode) {
    TRACY_FUNC(sceAudioOutSetConfig, port, len, freq, mode);
    // An illegal length, then an unnamed frequency, are reported before a bad mode. A negative value keeps that field.
    if (len == 0 || (len > 0 && !length_ok(len)))
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_SIZE);
    if (freq >= 0 && !recognized_freq(freq))
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ);
    if ((mode >= 0) && (mode != SCE_AUDIO_OUT_MODE_MONO) && (mode != SCE_AUDIO_OUT_MODE_STEREO))
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_FORMAT);

    AudioOutPortPtr prt = lock_and_find(port, emuenv.audio.out_ports, emuenv.audio.mutex);
    if (!prt)
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_PORT);

    // 44100 is a named rate, so a bad mode was already returned. Main still refuses it once the mode is legal.
    if (freq >= 0 && !freq_ok(prt->type, freq))
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ);

    const auto set_len = len > 0 ? len : prt->len;
    const auto set_freq = freq >= 0 ? freq : prt->freq;
    const auto set_mode = mode >= 0 ? mode : prt->mode;

    if ((set_len == prt->len) && (set_freq == prt->freq) && (set_mode == prt->mode))
        return 0;

    // Releasing first would free this slot, and the next open could take the same id.
    const auto kept_type = prt->type;
    const auto kept_left = prt->left_channel_volume;
    const auto kept_right = prt->right_channel_volume;
    const auto kept_volume = prt->volume;
    const auto channels = (set_mode == SCE_AUDIO_OUT_MODE_MONO) ? 1 : 2;
    const AudioOutPortPtr fresh = emuenv.audio.open_port(channels, set_freq, set_len);
    if (!fresh)
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_NOT_OPENED);

    fresh->type = kept_type;
    fresh->freq = set_freq;
    fresh->len = set_len;
    fresh->mode = set_mode;
    fresh->left_channel_volume = kept_left;
    fresh->right_channel_volume = kept_right;
    emuenv.audio.set_volume(*fresh, kept_volume);

    const std::lock_guard<std::mutex> lock(emuenv.audio.mutex);
    const auto it = emuenv.audio.out_ports.find(port);
    if (it == emuenv.audio.out_ports.end() || it->second != prt)
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_NOT_OPENED);
    it->second = fresh;

    return 0;
}

EXPORT(int, sceAudioOutSetEffectType) {
    TRACY_FUNC(sceAudioOutSetEffectType);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioOutSetPortVolume_forUser) {
    TRACY_FUNC(sceAudioOutSetPortVolume_forUser);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioOutSetVolume, int port, SceAudioOutChannelFlag ch, int *vol) {
    TRACY_FUNC(sceAudioOutSetVolume, port, ch);
    // No channel selected means the pointer is not read and nothing changes.
    if (ch == 0)
        return 0;
    // A NULL volume is refused before it is read. The Vita returns 0x80260004.
    if (!vol)
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_POINTER);

    const AudioOutPortPtr prt = lock_and_find(port, emuenv.audio.out_ports, emuenv.audio.mutex);

    if (!prt)
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_PORT);

    // Read each selected channel once. A second read can observe a value the range check never saw.
    const bool write_left = (ch & SCE_AUDIO_VOLUME_FLAG_L_CH) != 0;
    const bool write_right = (ch & SCE_AUDIO_VOLUME_FLAG_R_CH) != 0;
    const int requested_left = write_left ? vol[0] : 0;
    const int requested_right = write_right ? vol[1] : 0;
    // Each channel being written has to sit in 0..32768. Anything outside is 0x80260009 and is not stored.
    if ((write_left && (requested_left < 0 || requested_left > SCE_AUDIO_VOLUME_0DB))
        || (write_right && (requested_right < 0 || requested_right > SCE_AUDIO_VOLUME_0DB)))
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_VOLUME);

    const int left = write_left ? requested_left : prt->left_channel_volume;
    const int right = write_right ? requested_right : prt->right_channel_volume;
    const float volume_level = (static_cast<float>(left + right) / static_cast<float>(SCE_AUDIO_VOLUME_0DB * 2));

    // then update channel volumes in case there was a change
    prt->left_channel_volume = left;
    prt->right_channel_volume = right;
    emuenv.audio.set_volume(*prt, volume_level);

    return 0;
}
