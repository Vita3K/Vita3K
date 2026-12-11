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

#define SCE_NGS_ENVELOPE_PARAMS_STRUCT_ID 0x01015CE3

#define SCE_NGS_ENVELOPE_MAX_POINTS 4

enum SceNgsEnvelopeCurveType : uint32_t {
    SCE_NGS_ENVELOPE_LINEAR,
    SCE_NGS_ENVELOPE_CURVED
};

struct SceNgsEnvelopePoint {
    SceUInt32 uMsecsToNextPoint;
    SceFloat32 fAmplitude;
    SceNgsEnvelopeCurveType eCurveType;
};

struct SceNgsEnvelopeParams {
    SceNgsParamsDescriptor desc;
    SceNgsEnvelopePoint envelopePoints[SCE_NGS_ENVELOPE_MAX_POINTS];
    SceUInt32 uReleaseMsecs;
    SceUInt32 uNumPoints;
    SceUInt32 uLoopStart;
    SceInt32 nLoopEnd;
};

struct SceNgsEnvelopeStates {
    SceFloat32 fCurrentHeight;
    SceFloat32 fPosition;
    SceFloat32 fReleaseScale;
    SceInt32 nCurrentPoint;
    SceInt32 nReleasing;
};

namespace ngs {

/**
 * @brief Host-side envelope state that has no place in the guest-visible block.
 *
 * SceNgsEnvelopeStates is read back by the title through sceNgsVoiceGetStateData, so adding a member
 * to it would change the layout the game sees. This carries what only the emulator needs.
 */
struct EnvelopeLogicalState : public ModuleLogicalState {
    /// Gain actually being applied when the release began.
    ///
    /// Captured from the segment interpolation rather than from SceNgsEnvelopeStates::fCurrentHeight,
    /// which holds the segment's start value until the segment completes -- using that made release
    /// jump to the segment start whenever KeyOff landed mid-Attack or mid-Decay.
    float release_start = 0.0f;

    /// Set once the release ramp has reached silence.
    ///
    /// Kept for the rest of the audio block so the samples after the ramp finished stay silent: they
    /// belong to a voice that is already ending, and without this they fell back into the ordinary
    /// interpolation branch and made the tail of the block audible again.
    bool release_silent = false;

    /// Samples the release ramp has already been advanced by.
    ///
    /// The fraction has to be derived from a counter rather than accumulated in fReleaseScale: that
    /// field is a float32 in the guest-visible block, and for a long enough release the per-sample
    /// step falls below its ulp at 1.0 (about 5.96e-8, against a step of 2.08e-8 for uReleaseMsecs
    /// of 1000000 at 48 kHz). Subtracting then rounds straight back to 1.0f, so the ramp never
    /// starts and the voice stays in FINALIZING for ever instead of ever finishing. Counting here
    /// and computing the remaining fraction from it keeps the guest layout untouched and makes
    /// every accepted duration progress.
    /// Measured against release_last_total_ms below, not against the duration in force right now, so
    /// a guest that changes uReleaseMsecs mid-release does not move the ramp underneath itself.
    double release_samples_done = 0.0;

    /// Samples advanced into the current envelope segment.
    ///
    /// SceNgsEnvelopeStates::fPosition is the guest-visible position and it is a float32, so adding
    /// the per-sample step to it stops having any effect once the position is large enough that the
    /// step falls below one ulp. At 48 kHz the step is 0.0208 ms, and above 524288 ms one ulp is
    /// 0.0625 ms: the addition rounds straight back to the same value, the position never reaches
    /// the segment's end, and a linear point with uMsecsToNextPoint = 1000000 holds the gain at
    /// about 0.524 for ever instead of arriving at its target.
    ///
    /// Counting samples here and deriving the position from the count has no such floor -- the same
    /// reasoning as release_samples_done above. fPosition still receives the value it always did, so
    /// the guest-visible layout and what a title reads back are unchanged.
    double segment_samples_done = 0.0;

    /// The uReleaseMsecs value release_samples_done is currently measured against, in milliseconds.
    ///
    /// sceNgsVoiceLockParams and sceNgsVoiceUnlockParams accept a parameter update while the voice is
    /// in FINALIZING, and uReleaseMsecs is one of the fields that update carries, so the duration can
    /// change after the ramp has started. Deriving the fraction as
    /// `release_samples_done / current_total` makes the gain a function of a denominator the guest can
    /// move: at 48 kHz, 2400 samples into a 100 ms release the gain is 0.5, and rewriting the duration
    /// to 200 ms makes the very next sample 0.7499 -- the voice gets louder while it is being released.
    ///
    /// Holding the denominator fixed for the stretch the ramp is already crossing keeps the gain
    /// monotonic. A negative sentinel means "no duration recorded yet"; the first released sample
    /// always stores whatever the guest last wrote, so a ramp begins against the right total.
    int64_t release_last_total_ms = -1;
};

struct EnvelopeModule : public Module {
public:
    bool process(KernelState &kern, const MemState &mem, const SceUID thread_id, ModuleData &data, std::unique_lock<std::recursive_mutex> &scheduler_lock, std::unique_lock<std::mutex> &voice_lock) override;
    uint32_t module_id() const override { return 0x5CE3; }

    std::unique_ptr<ModuleLogicalState> create_logical_state() const override {
        return std::make_unique<EnvelopeLogicalState>();
    }

    /// The envelope is the module that ramps a keyed-off voice down.
    bool owns_release() const override { return true; }

    /**
     * @brief Drop per-playback release state when a voice starts playing again.
     *
     * release_silent is set when a release finishes, and nothing in the normal path clears it: Stop
     * only returns the voice to AVAILABLE, and Play then moves it back to ACTIVE without touching the
     * envelope. A voice that was keyed off and then replayed therefore kept forcing its gain to zero,
     * which is silent forever from the title's point of view.
     *
     * Resetting on the transition into ACTIVE is the one point every replay path goes through. Pause
     * and Resume do not change VoiceState, so an in-progress release survives them, which is what the
     * pause path needs.
     */
    void on_state_change(const MemState &mem, ModuleData &data, const VoiceState previous) override;

    /// False on every early-out that leaves the ramp where it was.
    ///
    /// These are exactly the paths where process() returns before reaching the release code, so
    /// claiming release ownership on them is what stranded a voice in FINALIZING. Kept in sync with
    /// process() by construction: the check lives here and process() consults the same conditions.
    bool can_handle_release(const MemState &mem, ModuleData &data) const override;

    static constexpr uint32_t get_max_parameter_size() {
        return sizeof(SceNgsEnvelopeParams);
    }
    uint32_t get_buffer_parameter_size() const override {
        return get_max_parameter_size();
    }
};

} // namespace ngs
