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

#include <ngs/system.h>
#include <ngs/types.h>

#define SCE_NGS_REVERB_PARAMS_STRUCT_ID 0x01015CE7
#define SCE_NGS_REVERB_PARAMS_STRUCT_ID_V2 0x01025CE7

enum SceNgsReverbRoom : int32_t {
    SCE_NGS_REVERB_ROOM1_LEFT,
    SCE_NGS_REVERB_ROOM1_RIGHT,
    SCE_NGS_REVERB_ROOM2_LEFT,
    SCE_NGS_REVERB_ROOM2_RIGHT,
    SCE_NGS_REVERB_ROOM3_LEFT,
    SCE_NGS_REVERB_ROOM3_RIGHT
};

struct SceNgsReverbParams {
    SceNgsParamsDescriptor desc;
    SceFloat32 fRoom;
    SceFloat32 fRoomHF;
    SceFloat32 fDecayTime;
    SceFloat32 fDecayHFRatio;
    SceFloat32 fReflections;
    SceFloat32 fReflectionsDelay;
    SceFloat32 fReverb;
    SceFloat32 fReverbDelay;
    SceFloat32 fDiffusion;
    SceFloat32 fDensity;
    SceFloat32 fHFReference;
    SceNgsReverbRoom eEarlyReflectionPattern[SCE_NGS_MAX_SYSTEM_CHANNELS];
    SceFloat32 fEarlyReflectionScalar;
    SceFloat32 fLFReference;
    SceFloat32 fRoomLF;
    SceFloat32 fDryMB;
};

namespace ngs {

// Per-voice reverb network.
//
// Holds the delay-line vectors, so it must be a properly constructed host object. It lives in
// ModuleData::runtime_state, whose lifetime is tied to the voice. It used to be stored as raw
// bytes in scratch_data and reached through reinterpret_cast plus memset, which never ran the
// vectors' constructors and wiped their pointers whenever the network was re-tuned.
struct ReverbModuleState : public ModuleRuntimeState {
    struct Comb {
        std::vector<float> buffer;
        int index = 0;
        float feedback = 0.0f;
        float damp = 0.0f;
        float filter_store = 0.0f;

        void init(int length, float fb, float dampening);
        float process(float input);
    };

    struct Allpass {
        std::vector<float> buffer;
        int index = 0;

        void init(int length);
        float process(float input);
    };

    Comb combs[4][2];
    Allpass allpasses[2][2];

    bool initialised = false;
    float sample_rate = 48000.0f;

    /// The tuning the delay lines were last built from, so a parameter change can be detected.
    /// Without these, changing decay time or diffusion mid-playback had no audible effect: the
    /// combs kept the feedback they were constructed with.
    float decay = -1.0f;
    float diffusion = -1.0f;

    ReverbModuleState() = default;
    ~ReverbModuleState() override = default;
};

class ReverbModule : public Module {
public:
    bool process(KernelState &kern, const MemState &mem, const SceUID thread_id, ModuleData &data, std::unique_lock<std::recursive_mutex> &scheduler_lock, std::unique_lock<std::mutex> &voice_lock) override;
    uint32_t module_id() const override { return 0x5CE7; }

    std::unique_ptr<ModuleRuntimeState> create_runtime_state() const override;
    void cleanup_voice_state(ModuleData &data) override;

    static constexpr uint32_t get_max_parameter_size() {
        return sizeof(SceNgsReverbParams);
    }
    uint32_t get_buffer_parameter_size() const override {
        return get_max_parameter_size();
    }
};

} // namespace ngs
