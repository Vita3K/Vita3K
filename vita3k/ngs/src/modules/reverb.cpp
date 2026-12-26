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

#include <ngs/modules/reverb.h>
#include <util/log.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace ngs {

namespace {
constexpr int kCombCount = 4;

// Comb delay lengths (samples at 48 kHz), mutually prime to avoid a metallic ring.
constexpr int kCombTuning[kCombCount] = { 1116, 1188, 1277, 1356 };
constexpr int kAllpassTuning[2] = { 556, 441 };
constexpr float kAllpassFeedback = 0.5f;

float clamp01(float v) {
    return std::clamp(v, 0.0f, 1.0f);
}
} // namespace

void ReverbModuleState::Comb::init(int length, float fb, float dampening) {
    buffer.assign(static_cast<size_t>(length), 0.0f);
    index = 0;
    feedback = fb;
    // Clamped below 1 here, not only at the call site, because damp is a one-pole coefficient rather
    // than a plain amount: process() computes `filter_store = output*(1-damp) + filter_store*damp`,
    // and damp == 1 makes that `filter_store = filter_store`, i.e. the loop filter stops accepting new
    // input entirely. filter_store starts at 0, so it then stays 0 for the lifetime of the line and
    // `buffer[index] = input + 0` writes the dry signal straight back with no recirculation -- the
    // comb degenerates into a fixed delay and the tail never decays or builds.
    //
    // The ceiling is 0.95 and that is a deliberate change, not a way of dodging only the exact 1.0.
    // "Just below 1" was measured and does not work: this is a one-pole low-pass, so a coefficient
    // of nextafter(1.0f, 0.0f) puts its corner at 0 Hz (a coefficient of 0.9999 is still 0.8 Hz).
    // The filter then passes only DC -- it is no longer pinned at exactly zero, but it emits no
    // usable tail, which is not a fix. 0.95 puts the corner at ~392 Hz, which keeps the comb
    // inaudibly dark at the low-diffusion end while still recirculating.
    //
    // Consequence, which the call site documents: the mapping is 1.0 - diffusion*0.6, so this
    // ceiling applies to every diffusion below 1/12, not only to diffusion 0. That range is
    // deliberately re-tuned. probe_tail_energy.c and probe_pole_corner.c in tests/ carry the
    // measurements behind both numbers.
    damp = std::clamp(dampening, 0.0f, 0.95f);
    filter_store = 0.0f;
}

float ReverbModuleState::Comb::process(float input) {
    if (buffer.empty()) {
        return input;
    }

    const float output = buffer[index];
    filter_store = output * (1.0f - damp) + filter_store * damp;
    buffer[index] = input + filter_store * feedback;

    if (++index >= static_cast<int>(buffer.size())) {
        index = 0;
    }

    return output;
}

void ReverbModuleState::Allpass::init(int length) {
    buffer.assign(static_cast<size_t>(length), 0.0f);
    index = 0;
}

float ReverbModuleState::Allpass::process(float input) {
    if (buffer.empty()) {
        return input;
    }

    const float buffered = buffer[index];
    const float output = -input + buffered;
    buffer[index] = input + buffered * kAllpassFeedback;

    if (++index >= static_cast<int>(buffer.size())) {
        index = 0;
    }

    return output;
}

std::unique_ptr<ModuleRuntimeState> ReverbModule::create_runtime_state() const {
    return std::make_unique<ReverbModuleState>();
}

void ReverbModule::cleanup_voice_state(ModuleData &data) {
    data.runtime_state.reset();
}

// [vita3k-ngs] Combined room reverb.
//
// The guest hands us an EAX/OpenAL-style descriptor (fRoom, fDecayTime, fReflections, fReverb,
// fDiffusion, ...). Reproducing the hardware exactly is out of scope, so this is a compact
// Schroeder network: four parallel comb filters feeding two series allpasses.
//
// The dry signal is always preserved and the wet gain is bounded, so a title that expects reverb
// but receives a slightly different tail still sounds correct instead of silent or distorted.
//
// The delay lines own std::vector storage, so the state is a host object (ModuleData::
// runtime_state) with real construction and destruction. It used to be raw bytes inside
// scratch_data reached through reinterpret_cast and memset, which never constructed the vectors
// and wiped their internal pointers whenever the network was re-tuned.
bool ReverbModule::process(KernelState &kern, const MemState &mem, const SceUID thread_id, ModuleData &data, std::unique_lock<std::recursive_mutex> &scheduler_lock, std::unique_lock<std::mutex> &voice_lock) {
    if (!data.parent || !data.parent->products[0].data) {
        return false;
    }

    float *samples = reinterpret_cast<float *>(data.parent->products[0].data);
    if (!samples) {
        return false;
    }

    if (data.is_bypassed) {
        return false;
    }

    const int32_t granularity = data.parent->rack->system->granularity;
    if (granularity <= 0) {
        return false;
    }

    const float sample_rate = static_cast<float>(data.parent->rack->system->sample_rate > 0
            ? data.parent->rack->system->sample_rate
            : 48000);

    const SceNgsParamsDescriptor *desc = data.get_parameters<SceNgsParamsDescriptor>(mem);
    if (!desc || (desc->id != SCE_NGS_REVERB_PARAMS_STRUCT_ID && desc->id != SCE_NGS_REVERB_PARAMS_STRUCT_ID_V2)) {
        return false;
    }

    const SceNgsReverbParams *params = data.get_parameters<SceNgsReverbParams>(mem);
    if (!params) {
        return false;
    }

    // Wet/dry balance.
    //
    // fReverb is the wet level and fDryMB trims the dry path. Their units are NOT established
    // here: the struct mirrors the EAX reverb parameter set field for field, where the analogue of
    // fDryMB is a millibel value in [-10000, 0] rather than a normalised 0..1 gain, but no Sony
    // documentation or reference implementation was available to confirm that this title uses it
    // that way. Rather than guess a conversion and quietly change how the parameter behaves, both
    // are handled conservatively:
    //
    //   - fReverb is treated as a level in dB and clamped to the attenuation range, which is a
    //     safe interpretation for either reading (0 dB = unity, very negative = silent).
    //   - fDryMB only scales the dry path down, never up, and is clamped so that an unexpected
    //     magnitude cannot silence or boost the dry signal. A negative millibel value leaves the
    //     dry path at unity, which is the conservative outcome.
    //
    // This is an approximation, not a reproduction of the hardware. If the units are ever settled,
    // this is the place to replace the clamps with the real conversion.
    // std::clamp cannot screen a NaN: it is implemented as max(min(v, hi), lo), both comparisons
    // against NaN are false, so the value is returned unchanged. A NaN then propagates through the
    // dry mix below and every sample written for the block becomes NaN -- and the scheduler hands
    // the block on without a finiteness check. Falling back to the floor for the wet level and to
    // the unity-dry end for fDryMB keeps a malformed parameter from producing non-finite audio
    // while leaving every finite value's behaviour exactly as it was.
    const float wet_db = std::isfinite(params->fReverb) ? std::clamp(params->fReverb, -10000.0f, 0.0f) : -10000.0f;
    const float wet = (wet_db <= -10000.0f) ? 0.0f : std::pow(10.0f, wet_db / 20.0f) * 0.35f;
    const float dry_trim = std::isfinite(params->fDryMB) ? std::clamp(params->fDryMB, 0.0f, 1.0f) : 0.0f;
    const float dry = clamp01(1.0f - dry_trim * 0.5f);

    // A zero wet level silences the reverb, not the module.
    //
    // Returning here used to skip everything below, and that took the dry path down with it: with
    // fReverb at or below the floor the voice went completely silent instead of passing through
    // dry-only, which is what a mixer slider pulled to the bottom has to sound like. It also froze
    // the delay lines, so raising fReverb again resumed a tail that had been recorded minutes of
    // audio ago, at whatever state it was abandoned in.
    const bool wet_silent = wet <= 0.0001f;

    if (!data.runtime_state) {
        data.runtime_state = std::make_unique<ReverbModuleState>();
        if (!data.runtime_state) {
            return false;
        }
    }

    auto *state = static_cast<ReverbModuleState *>(data.runtime_state.get());

    // The delay lines are rebuilt when the settings that shape them change, not only on first use.
    // Previously this only fired when nothing had been initialised or the sample rate moved, so a
    // title that called sceNgsVoiceSetParamsBlock mid-playback to change the decay time heard
    // nothing different: the combs kept the feedback they were built with. Comparing the values the
    // lines are tuned from closes that.
    // Both are guarded for finiteness before the clamp, for the same reason fReverb and fDryMB are:
    // std::clamp is `max(min(v, hi), lo)`, and every comparison against NaN is false, so a NaN passes
    // straight through a clamp unchanged. That matters more here than it does for the two dB levels:
    //
    //  * desired_decay feeds pow(10, -3 / (decay * 10)) below, so a NaN decay makes `feedback` NaN,
    //    and a NaN feedback is stored into the combs and multiplies through the whole tail. The
    //    reverb stops being silent and starts being NaN, which is audible as a click followed by
    //    the tail vanishing.
    //  * the re-tuning test a few lines below compares state->decay != desired_decay. NaN != NaN is
    //    true, so a NaN decay re-tunes -- reallocating every delay line -- on every single block,
    //    which is a per-frame allocation cost no title asked for.
    //
    // 0.1f and 0.0f are the floor of each range: the shortest usable decay and a fully diffused
    // (no early-reflection) tail. Both are what the clamp would produce for the smallest legal input.
    const float desired_decay = std::isfinite(params->fDecayTime) ? std::clamp(params->fDecayTime, 0.1f, 20.0f) : 0.1f;
    const float desired_diffusion = std::isfinite(params->fDiffusion) ? std::clamp(params->fDiffusion, 0.0f, 1.0f) : 0.0f;

    if (!state->initialised || state->sample_rate != sample_rate
        || state->decay != desired_decay || state->diffusion != desired_diffusion) {
        // Re-tuning reallocates every delay line. The vectors are constructed members here, so
        // assign() is well defined -- unlike memset-ing the whole object as before.
        //
        // This also clears the reverb tail in flight: the buffers are reallocated and zero-filled, so
        // whatever was still ringing from the old tuning is dropped rather than carried into the new
        // one. That is a deliberate approximation, not how the hardware would behave -- it accepts a
        // small discontinuity when a title retunes mid-note in exchange for never mixing two tunings
        // in one tail.
        state->sample_rate = sample_rate;
        state->decay = desired_decay;
        state->diffusion = desired_diffusion;

        // Decay time drives comb feedback; keep it inside a stable range.
        const float decay = desired_decay;
        const float scale = sample_rate / 48000.0f;
        const float feedback = std::clamp(std::pow(10.0f, -3.0f * 1.0f / (decay * 10.0f)), 0.0f, 0.98f);
        // The mapping reaches 1.0 exactly at diffusion 0, and Comb::init() is what keeps that from
        // becoming a dead loop filter. The mapping itself is left alone because its shape produces
        // the reverb character that has been listened to and signed off.
        //
        // Be precise about the scope of the fix: a 0.95 ceiling in init() clamps every damping above
        // 0.95, and this expression only reaches 0.95 at diffusion 1/12. So the low-diffusion range
        // [0, 1/12) is re-tuned, not just the single endpoint -- about an 8% slice of the parameter
        // range. That is intended and measured: the alternative of clamping just below 1 leaves the
        // one-pole corner at 0 Hz, i.e. a comb that passes only DC. See Comb::init().
        const float damping = clamp01(1.0f - desired_diffusion * 0.6f);

        for (int c = 0; c < kCombCount; ++c) {
            for (int ch = 0; ch < 2; ++ch) {
                const int len = std::max(8, static_cast<int>(static_cast<float>(kCombTuning[c]) * scale));
                state->combs[c][ch].init(len, feedback, damping);
            }
        }
        for (int a = 0; a < 2; ++a) {
            for (int ch = 0; ch < 2; ++ch) {
                const int len = std::max(8, static_cast<int>(static_cast<float>(kAllpassTuning[a]) * scale));
                state->allpasses[a][ch].init(len);
            }
        }
        state->initialised = true;
    }

    for (int ch = 0; ch < 2; ++ch) {
        for (int32_t i = 0; i < granularity; ++i) {
            const float input = samples[i * 2 + ch];

            float summed = 0.0f;
            for (int c = 0; c < kCombCount; ++c) {
                summed += state->combs[c][ch].process(input);
            }
            summed /= static_cast<float>(kCombCount);

            summed = state->allpasses[0][ch].process(summed);
            summed = state->allpasses[1][ch].process(summed);

            // The wet term is scaled to nothing rather than skipped, so the delay lines above keep
            // advancing and stay in step with the dry signal.
            samples[i * 2 + ch] = std::clamp(input * dry + summed * (wet_silent ? 0.0f : wet),
                -1.0f, 1.0f);
        }
    }

    return false;
}

} // namespace ngs
