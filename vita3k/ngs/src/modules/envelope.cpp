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
#include <cassert>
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

bool EnvelopeModule::can_handle_release(const MemState &mem, ModuleData &data) const {
    // Mirrors the preconditions at the top of process(). A module that passes this check may still
    // return false from process() -- it does that on every non-final block too -- but one that fails
    // it is guaranteed not to reach the release code at all, and that is what the scheduler needs to
    // know to stop waiting for it.
    if (data.is_bypassed)
        return false;
    if (!data.parent->products[0].data)
        return false;

    const int32_t granularity = data.parent->rack->system->granularity;
    if (granularity <= 0)
        return false;

    // The parameters decide whether the ramp can be evaluated at all. Fetched exactly the way
    // process() fetches them, so both see the same buffer -- including the locked-parameter copy that
    // get_parameters() substitutes while a params block is being written.
    const SceNgsEnvelopeParams *params = data.get_parameters<SceNgsEnvelopeParams>(mem);
    if (!params || params->desc.id != SCE_NGS_ENVELOPE_PARAMS_STRUCT_ID
        || params->uNumPoints == 0 || params->uNumPoints > SCE_NGS_ENVELOPE_MAX_POINTS) {
        return false;
    }

    return true;
}

void EnvelopeModule::on_state_change(const MemState &mem, ModuleData &data, const VoiceState previous) {
    // Only on the transition into a fresh playback. Comparing against `previous` rather than just
    // testing the current state matters: transition() is called for every state change, and clearing
    // on, say, FINALIZING->ACTIVE is the case that must be handled, while a Resume does not go through
    // here at all because it does not change the state.
    if (data.parent->state != VOICE_STATE_ACTIVE || previous == VOICE_STATE_ACTIVE)
        return;

    // Reset the whole release state, not just the host-side part.
    //
    // All of it has to go, because the three pieces are set and cleared at different times and a
    // leftover in any one of them silences the next playback:
    //
    //   * nReleasing lives in the guest-visible block and is set by process(), but cleared only by the
    //     ramp reaching zero. A voice stopped or killed mid-release leaves it at 1 for ever, and the
    //     next process() would then take the release branch immediately and emit silence for the whole
    //     voice -- which is exactly the "some sound effects stop working" report this fixes.
    //   * fReleaseScale is the remaining fraction; stale at 0 it makes that same first sample silent.
    //   * release_silent suppresses the rest of a block after a ramp finished.
    //
    // The scheduler clears the host-side Voice::is_releasing in stop(), but it cannot clear these two
    // guest-side values, so the reset has to happen here.
    SceNgsEnvelopeStates *state = data.get_state<SceNgsEnvelopeStates>();
    if (state) {
        state->nReleasing = 0;
        state->fReleaseScale = 1.0f;
        // The fresh-playback reset has to cover the host-side counter too: a leftover count would
        // start the next release part-way down, or immediately past its end.
        if (EnvelopeLogicalState *logical = data.get_logical_state<EnvelopeLogicalState>()) {
            logical->release_samples_done = 0.0;
            // Drop the recorded duration with the count, so the next release is measured
            // against whatever the guest has written by then rather than the old value.
            logical->release_last_total_ms = -1;
        }

        // Rewind the point walk as well, but only for a playback that is actually starting.
        //
        // Resetting the release flags alone is not enough: a non-looping envelope whose final point is
        // at zero leaves nCurrentPoint on that point, fPosition on its endpoint and fCurrentHeight at
        // zero. The player restarts the source, the envelope then interpolates zero-to-zero, and the
        // replay is silent for as long as it lasts. Pause and Resume do not change VoiceState, so they
        // never reach this branch and a ramp in progress is left alone.
        if (data.parent->state == VOICE_STATE_ACTIVE && previous != VOICE_STATE_ACTIVE) {
            state->nCurrentPoint = 0;
            state->fPosition = 0.0f;
            state->fCurrentHeight = 0.0f;
            // The segment walk is part of the guest-visible state, so the host counter that drives it
            // has to be rewound in the same place or the next playback resumes partway into point 0.
            if (EnvelopeLogicalState *logical = data.get_logical_state<EnvelopeLogicalState>())
                logical->segment_samples_done = 0.0;
        }
    }

    if (EnvelopeLogicalState *logical = data.get_logical_state<EnvelopeLogicalState>()) {
        logical->release_silent = false;
        logical->release_start = 0.0f;
    }
}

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

    // Milliseconds per sample in double precision.
    //
    // Every position calculation below goes through this rather than accumulating in the float the
    // guest sees; see segment_samples_done for why the float accumulator cannot reach the end of a
    // long segment.
    const double ms_per_sample_double = 1000.0 / static_cast<double>(sample_rate);

    const SceNgsEnvelopeParams *params = data.get_parameters<SceNgsEnvelopeParams>(mem);

    // get_state<T>() and get_logical_state<T>() allocate on first use and return null only if that
    // allocation throws, so neither can hand back a null pointer here. The two checks that used to
    // sit in this condition were therefore dead, and can_handle_release() was right not to repeat
    // them -- a module it accepts cannot fail the same test in here. Asserting the invariant makes
    // that explicit instead of leaving a reader to guess whether the asymmetry was a bug.
    SceNgsEnvelopeStates *state = data.get_state<SceNgsEnvelopeStates>();
    EnvelopeLogicalState *logical = data.get_logical_state<EnvelopeLogicalState>();
    assert(state && logical);

    // Without valid parameters forward the audio rather than silencing it.
    if (!params || params->desc.id != SCE_NGS_ENVELOPE_PARAMS_STRUCT_ID || params->uNumPoints == 0
        || params->uNumPoints > SCE_NGS_ENVELOPE_MAX_POINTS) {
        return false;
    }

    const int32_t num_points = static_cast<int32_t>(params->uNumPoints);
    // Normalise the point index BEFORE anything indexes envelopePoints with it.
    //
    // nCurrentPoint lives in the guest-visible state block, so it survives a parameter update: if the
    // title shortens uNumPoints while a voice is playing, the stored index can still point past the new
    // end. Clamping it here covers every reader below -- including the release-start capture, which
    // used to run between the lower clamp and the upper one and could therefore index the array with
    // a stale value.
    if (state->nCurrentPoint < 0) {
        state->nCurrentPoint = 0;
    }
    if (state->nCurrentPoint >= num_points) {
        state->nCurrentPoint = num_points - 1;
    }

    // The position within the current segment is relative to that segment's length, and the segment
    // may have been replaced by a shorter one. Keeping the old position would make the interpolation
    // parameter exceed 1 for this sample; interpolate() clamps, but the envelope would then jump to the
    // segment end instead of resuming near its start.
    //
    // The counter is authoritative and fPosition is its mirror: clamping the float and reading it back
    // would lose the sub-ulp part of a long segment's progress once per audio block.
    //
    // The upper bound is the raw uMsecsToNextPoint widened straight to double. Going through the float
    // would round the *limit* itself: 0x8000007F ms becomes 2147483648, 127 ms short of the true length,
    // and because this clamp runs at the start of every process() call it would pin the counter there
    // forever. A block advances far less than 127 ms, so the position would never reach the real end and
    // the segment would never complete -- the same freeze this counter exists to fix, reintroduced by
    // the bound instead of the accumulator.
    {
        const double current_segment_ms = static_cast<double>(params->envelopePoints[state->nCurrentPoint].uMsecsToNextPoint);
        if (current_segment_ms > 0.0) {
            logical->segment_samples_done = std::clamp(logical->segment_samples_done, 0.0,
                current_segment_ms / ms_per_sample_double);
            state->fPosition = static_cast<float>(logical->segment_samples_done * ms_per_sample_double);
        } else {
            // A zero-length point is instantaneous, and the counter can hold one of two different
            // things when a block begins on it:
            //
            //   * the fraction of a sample that carried past the previous segment's end. It belongs to
            //     the segment *after* this point, clearing it restarts that segment at its own t = 0.
            //     A genuine carry is always below one sample, because the walk adds one sample at a
            //     time and completes as soon as the position reaches the end.
            //   * the time already elapsed inside this point's own segment, when the guest has just
            //     edited its duration to zero. sceNgsVoiceLockParams permits that edit while the voice
            //     is ACTIVE, and it does not rewind the walk. Half a second into a 1000 ms point that
            //     becomes zero leaves 24000 samples here; carrying those into a 100 ms decay would put
            //     it at t = 5, clamped to 1, and the whole ramp would be skipped.
            //
            // So the size tells them apart. Below one sample is carry and is kept; anything else is
            // elapsed time for a segment that no longer exists and is dropped.
            if (logical->segment_samples_done >= 1.0)
                logical->segment_samples_done = 0.0;
            state->fPosition = 0.0f;
        }
    }

    // Translate the voice's release request into the envelope's own state.
    //
    // VoiceScheduler::off() sets Voice::is_releasing; this is the only place that turns it into a gain.
    // Before this, nothing assigned nReleasing at all, so the release branch in the sample loop below
    // was unreachable: keyOff moved the voice to FINALIZING and the scheduler stopped it without ever
    // running the ramp.
    //
    // nReleasing lives in the guest-visible state block so the title reads back the same value it
    // would from hardware, which is why the flag is mirrored there rather than kept host-side only.
    if (data.parent->is_releasing && !state->nReleasing) {
        state->nReleasing = 1;
        state->fReleaseScale = 1.0f;
        // Every release starts from the beginning, so the sample count does. The recorded
        // duration is dropped with it and re-established from the first released sample below,
        // so a uReleaseMsecs written between two releases is picked up rather than reused.
        logical->release_samples_done = 0.0;
        logical->release_last_total_ms = -1;

        // Capture the gain actually being applied right now, rather than fCurrentHeight.
        //
        // During a segment the applied gain is interpolate(fCurrentHeight, target, t, curve), while
        // fCurrentHeight holds that segment's *start* value until the segment completes. Using it
        // directly made the release jump to the segment start whenever KeyOff landed mid-Attack or
        // mid-Decay, so the first release sample was discontinuous with the one before it. Evaluating
        // the same expression here keeps the ramp starting from the true current gain.
        const SceNgsEnvelopePoint &point = params->envelopePoints[state->nCurrentPoint];
        const float segment_len = static_cast<float>(point.uMsecsToNextPoint);
        if (segment_len > 0.0f) {
            const double t = std::clamp(logical->segment_samples_done * ms_per_sample_double
                    / static_cast<double>(point.uMsecsToNextPoint),
                0.0, 1.0);
            logical->release_start = interpolate(state->fCurrentHeight, point.fAmplitude,
                static_cast<float>(t), point.eCurveType);
        } else {
            logical->release_start = state->fCurrentHeight;
        }

        // A fresh release must not inherit the previous one's finished state.
        logical->release_silent = false;
    }
    bool release_done = false;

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
        //
        // The loop is bounded by num_points. An envelope whose loop region consists entirely of
        // zero-length points would otherwise cycle for ever inside this sample: every point takes no
        // time, so the loop region is re-entered immediately and no time-based exit ever comes. The
        // bound guarantees this sample finishes; the next sample resumes from wherever the walk
        // stopped, so such an envelope still produces a constant amplitude rather than silence.
        bool at_rest = false;
        int32_t instant_steps = 0;
        while (!state->nReleasing && instant_steps < num_points) {
            const SceNgsEnvelopePoint &instant = params->envelopePoints[state->nCurrentPoint];
            if (instant.uMsecsToNextPoint > 0)
                break;

            state->fCurrentHeight = instant.fAmplitude;
            instant_steps++;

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
            // is the same one a positive-length final segment ends in, and the counter goes with it.
            logical->segment_samples_done = 0.0;
            state->fPosition = 0.0f;
            at_rest = true;
            break;
        }

        // Hit the bound: the point list is a cycle of instant points and there is nothing further to
        // derive this sample from, so hold the amplitude reached so far.
        //
        // The walk is also rewound to the loop start. Without that, each sample begins wherever the
        // previous one stopped, so a loop region made only of zero-duration points is entered at a
        // different point every sample and the gain alternates between their amplitudes (0.25, 0.75,
        // 0.25, ...) instead of holding still. Starting from the same point every time makes the walk
        // deterministic, which is what "instant" should sound like. Loops with any positive-duration
        // point never reach this branch: the walk breaks out on `uMsecsToNextPoint > 0` first.
        if (!state->nReleasing && instant_steps >= num_points) {
            at_rest = true;
            if (params->nLoopEnd > 0 && params->uLoopStart < params->uNumPoints)
                state->nCurrentPoint = static_cast<int32_t>(params->uLoopStart);
        }

        const SceNgsEnvelopePoint &point = params->envelopePoints[state->nCurrentPoint];
        const float segment_len = static_cast<float>(point.uMsecsToNextPoint);
        const float target = point.fAmplitude;

        float height;
        if (state->nReleasing) {
            if (params->uReleaseMsecs > 0) {
                // Ramp down over the requested time, measured in samples rather than accumulated as a
                // float fraction.
                //
                // Subtracting a per-sample step from fReleaseScale every sample is what used to happen,
                // and it cannot work for a long release: fReleaseScale is a float32 starting at 1.0,
                // where one ulp is about 5.96e-8, while uReleaseMsecs = 1000000 at 48 kHz gives a step
                // of about 2.08e-8. The subtraction rounds back to 1.0f on every sample, so the ramp
                // never starts, the envelope never reports completion, and the scheduler holds the
                // voice in FINALIZING for ever instead of invoking its finished callback.
                //
                // Counting samples and deriving the fraction from the count has no such floor: the
                // count is a double, and the remaining fraction is exact to float precision for every
                // duration the parameter-copy path accepts. The guest-visible field still receives the
                // value it always did.

                // Rebase the elapsed count when the guest rewrites the duration mid-release.
                //
                // uReleaseMsecs is reachable through sceNgsVoiceLockParams while the voice is in
                // FINALIZING, so a denominator read fresh every sample can shrink under a ramp that
                // is already part-way through it. At 48 kHz, 2400 samples into a 100 ms release the
                // gain is 0.5; rewriting the duration to 200 ms would make the very next sample
                // 0.7499, so the voice gets louder as it is being released.
                //
                // Converting the elapsed count into the fraction already covered, and then restating
                // that same fraction in samples of the new duration, leaves the gain exactly where it
                // was on the changeover sample and lets it keep falling at the new rate. Fraction
                // covered is the thing to preserve rather than elapsed samples, because the duration
                // is what defines how many samples the ramp is long.
                const int64_t total_ms = static_cast<int64_t>(params->uReleaseMsecs);
                if (logical->release_last_total_ms != total_ms) {
                    const int64_t previous_ms = logical->release_last_total_ms;
                    if (previous_ms > 0 && total_ms > 0) {
                        const double previous_total = static_cast<double>(previous_ms) * sample_rate / 1000.0;
                        const double covered = (previous_total > 0.0)
                            ? logical->release_samples_done / previous_total
                            : 1.0;
                        logical->release_samples_done = std::clamp(covered, 0.0, 1.0)
                            * (static_cast<double>(total_ms) * sample_rate / 1000.0);
                    } else if (total_ms > 0) {
                        // First released sample of this ramp: nothing has elapsed to carry over.
                        logical->release_samples_done = 0.0;
                    }
                    logical->release_last_total_ms = total_ms;
                }

                const double total_samples = static_cast<double>(total_ms) * sample_rate / 1000.0;
                logical->release_samples_done += 1.0;
                const double remaining = (total_samples > 0.0)
                    ? std::max(0.0, 1.0 - logical->release_samples_done / total_samples)
                    : 0.0;
                state->fReleaseScale = static_cast<float>(remaining);
                height = logical->release_start * state->fReleaseScale;

                // The ramp has reached silence. Clear the flag so the scheduler stops the voice on its
                // next pass, and report completion for this one when there is nothing left to play.
                if (state->fReleaseScale <= 0.0f) {
                    state->nReleasing = 0;
                    state->fReleaseScale = 0.0f;
                    data.parent->is_releasing = false;
                    logical->release_silent = true;
                    release_done = true;
                }
            } else {
                // uReleaseMsecs == 0 means "release immediately", so the envelope is silent from the
                // first keyed-off sample onward. There is no time to ramp over, and re-evaluating the
                // ordinary segment at a frozen fPosition -- which is what happened before -- kept the
                // voice audible indefinitely instead of releasing it.
                state->fReleaseScale = 0.0f;
                height = 0.0f;
                state->nReleasing = 0;
                data.parent->is_releasing = false;
                logical->release_silent = true;
                release_done = true;
            }
        } else if (logical->release_silent) {
            // The ramp finished earlier in this same audio block. Everything left in it belongs to a
            // voice that is already ending, so it stays silent -- falling through to the ordinary
            // branches below would re-read a non-zero fCurrentHeight and make the tail audible again.
            height = 0.0f;
        } else if (at_rest) {
            height = state->fCurrentHeight;
        } else if (segment_len > 0.0f) {
            const double t = std::clamp(logical->segment_samples_done * ms_per_sample_double
                    / static_cast<double>(point.uMsecsToNextPoint),
                0.0, 1.0);
            height = interpolate(state->fCurrentHeight, target, static_cast<float>(t), point.eCurveType);
        } else {
            // Zero-length point reached while not releasing. The instant-point walk above normally
            // consumes these, so this is the resting case: hold the current amplitude. The
            // segment_len > 0 guard is what keeps the division above from dividing by zero.
            height = state->fCurrentHeight;
        }

        samples[i * 2] *= height;
        samples[i * 2 + 1] *= height;

        // Advance time only when this sample is inside a segment with a length. at_rest covers the
        // resting case; segment_len > 0 covers a zero-length point reached while releasing, where
        // there is no segment to advance through and subtracting it from fPosition would push the
        // position negative.
        //
        // Progress is counted in samples and the endpoint is decided from the count, because the
        // float fPosition cannot represent the step once the position is large: see
        // segment_samples_done. fPosition keeps receiving the value it always did.
        if (!state->nReleasing && !at_rest && segment_len > 0.0f) {
            logical->segment_samples_done += 1.0;
            const double position_ms = logical->segment_samples_done * ms_per_sample_double;
            state->fPosition = static_cast<float>(position_ms);
            if (position_ms >= static_cast<double>(point.uMsecsToNextPoint)) {
                state->fCurrentHeight = target;
                // Carry the overshoot into the next segment, as the float position used to: the
                // counter is rebased rather than zeroed so the sub-sample remainder is not lost.
                logical->segment_samples_done = std::max(0.0, logical->segment_samples_done - static_cast<double>(point.uMsecsToNextPoint) / ms_per_sample_double);
                state->fPosition = static_cast<float>(logical->segment_samples_done * ms_per_sample_double);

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
                    logical->segment_samples_done = 0.0;
                    state->fPosition = 0.0f;
                }
            }
        }
    }

    state->fCurrentHeight = std::clamp(state->fCurrentHeight, 0.0f, 1.0f);

    // Returning true tells the scheduler this module has finished, which is how the voice leaves
    // FINALIZING once the release ramp is complete.
    return release_done;
}
} // namespace ngs
