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

#include <ngs/modules/envelope.h>
#include <util/log.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ngs {

// [vita3k-ngs] ADSR-style envelope.
//
// The envelope walks the SceNgsEnvelopePoint list supplied by the guest. Each point states how
// long it takes (uMsecsToNextPoint) to reach fAmplitude from the previous point, and whether the
// interpolation is linear or curved. uReleaseMsecs applies once the voice is keyed off and the
// last point is reached; uLoopStart/nLoopEnd allow looping a segment.
//
// State lives in the guest-visible SceNgsEnvelopeStates block so it survives between calls and
// stays consistent with what the title reads back through sceNgsVoiceGetStateData.
//
// Modules inside a single voice chain pass audio through products[0].data (see PlayerModule and
// InputMixerModule); inputs.inputs is the cross-voice path and is not used here.
namespace {
constexpr float kTwoPi = 6.28318530717958647692f;

float interpolate(float from, float to, float t, SceNgsEnvelopeCurveType curve) {
    t = std::clamp(t, 0.0f, 1.0f);
    if (curve == SCE_NGS_ENVELOPE_CURVED) {
        // Smooth cosine ease approximating the hardware's curved segments.
        const float eased = 0.5f - 0.5f * std::cos(t * 3.14159265358979323846f);
        return from + (to - from) * eased;
    }
    return from + (to - from) * t;
}
} // namespace

bool EnvelopeModule::process(KernelState &kern, const MemState &mem, const SceUID thread_id, ModuleData &data, std::unique_lock<std::recursive_mutex> &scheduler_lock, std::unique_lock<std::mutex> &voice_lock) {
    if (data.is_bypassed) {
        return false;
    }

    if (!data.parent->products[0].data) {
        return false;
    }

    float *samples = reinterpret_cast<float *>(data.parent->products[0].data);
    if (!samples) {
        return false;
    }

    const int32_t sample_rate = data.parent->rack->system->sample_rate > 0
        ? data.parent->rack->system->sample_rate
        : 48000;
    const int32_t granularity = data.parent->rack->system->granularity;
    if (granularity <= 0) {
        return false;
    }

    const SceNgsEnvelopeParams *params = data.get_parameters<SceNgsEnvelopeParams>(mem);
    SceNgsEnvelopeStates *state = data.get_state<SceNgsEnvelopeStates>();

    // Without valid parameters forward the audio rather than silencing it.
    if (!params || !state || params->desc.id != SCE_NGS_ENVELOPE_PARAMS_STRUCT_ID
        || params->uNumPoints == 0 || params->uNumPoints > SCE_NGS_ENVELOPE_MAX_POINTS) {
        return false;
    }

    const int32_t num_points = static_cast<int32_t>(params->uNumPoints);
    if (state->nCurrentPoint < 0) {
        state->nCurrentPoint = 0;
    }
    if (state->nCurrentPoint >= num_points) {
        state->nCurrentPoint = num_points - 1;
    }

    const float ms_per_sample = 1000.0f / static_cast<float>(sample_rate);

    for (int32_t i = 0; i < granularity; ++i) {
        // Consume any zero-length points before producing this sample's amplitude.
        //
        // A point with uMsecsToNextPoint == 0 is an instant jump: it contributes no time, so it
        // completes before the sample it precedes, and a run of them all complete in the same sample.
        // Doing this in a loop (rather than once per sample) is what makes a run of instant points
        // collapse instead of taking one sample each.
        //
        // Handled before the shared time accumulator below, and it does not touch fPosition. The
        // earlier version set fPosition = 0 and then let the accumulator add one sample to it, so the
        // next positive-length segment started partway into itself and interpolated from the wrong
        // time.
        bool at_rest = false;
        while (!state->nReleasing) {
            const SceNgsEnvelopePoint &instant = params->envelopePoints[state->nCurrentPoint];
            if (instant.uMsecsToNextPoint > 0)
                break;

            state->fCurrentHeight = instant.fAmplitude;

            const int32_t next = state->nCurrentPoint + 1;
            if (next < num_points) {
                state->nCurrentPoint = next;
                continue; // maybe another instant point follows
            }

            if (params->nLoopEnd > 0 && params->uLoopStart < params->uNumPoints
                && static_cast<int32_t>(params->uLoopStart) != state->nCurrentPoint) {
                state->nCurrentPoint = static_cast<int32_t>(params->uLoopStart);
                continue;
            }

            // Last point with no loop: hold this amplitude. fPosition stays at 0 so the resting state
            // is the same one a positive-length final segment ends in.
            state->fPosition = 0.0f;
            at_rest = true;
            break;
        }

        const SceNgsEnvelopePoint &point = params->envelopePoints[state->nCurrentPoint];
        const float segment_len = static_cast<float>(point.uMsecsToNextPoint);
        const float target = point.fAmplitude;

        float height;
        if (state->nReleasing && params->uReleaseMsecs > 0) {
            const float step = ms_per_sample / static_cast<float>(params->uReleaseMsecs);
            state->fReleaseScale = std::max(0.0f, state->fReleaseScale - step);
            height = state->fCurrentHeight * state->fReleaseScale;
        } else if (at_rest) {
            height = state->fCurrentHeight;
        } else {
            const float t = state->fPosition / segment_len;
            height = interpolate(state->fCurrentHeight, target, t, point.eCurveType);
        }

        samples[i * 2] *= height;
        samples[i * 2 + 1] *= height;

        if (!state->nReleasing && !at_rest) {
            state->fPosition += ms_per_sample;
            if (state->fPosition >= segment_len) {
                state->fCurrentHeight = target;
                state->fPosition -= segment_len;

                const int32_t next = state->nCurrentPoint + 1;
                if (next < num_points) {
                    state->nCurrentPoint = next;
                } else if (params->nLoopEnd > 0 && params->uLoopStart < params->uNumPoints) {
                    // Loop back to uLoopStart once the last point is done.
                    //
                    // nLoopEnd is only tested for being positive here, which is the one thing that
                    // can be said about it without documentation: no Sony reference describes it, so
                    // whether it is an end index, a loop mode or a flag is unknown. Treating it as a
                    // plain enable bit keeps the loop region conservative -- the loop start is
                    // respected and the point list is never walked past its end -- whereas guessing
                    // it to be an index would change which segments play for any title that sets it
                    // to a value that is not an index. This is an approximation.
                    state->nCurrentPoint = static_cast<int32_t>(params->uLoopStart);
                } else {
                    state->fPosition = 0.0f;
                }
            }
        }
    }

    state->fCurrentHeight = std::clamp(state->fCurrentHeight, 0.0f, 1.0f);

    return false;
}
} // namespace ngs
