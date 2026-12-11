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

#include "../SceProcessmgr/SceProcessmgr.h"

#include <ngs/state.h>
#include <ngs/system.h>
#include <util/log.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <util/tracy.h>

TRACY_MODULE_NAME(SceNgs);

struct SceNgsVolumeMatrix {
    SceFloat32 matrix[SCE_NGS_MAX_SYSTEM_CHANNELS][SCE_NGS_MAX_SYSTEM_CHANNELS];
};

struct SceNgsPatchAudioPropInfo {
    SceInt32 out_channels;
    SceInt32 in_channels;
    SceNgsVolumeMatrix volume_matrix;
};

struct SceNgsVoiceInfo {
    SceUInt32 voice_state;
    SceUInt32 num_modules;
    SceUInt32 num_inputs;
    SceUInt32 num_outputs;
    SceUInt32 num_patches_per_output;
    SceUInt32 update_passed;
};

static_assert(sizeof(SceNgsPatchAudioPropInfo) == 24);

struct SceNgsPatchDeliveryInfo {
    Ptr<ngs::Voice> source_voice_handle;
    SceInt32 output_index;
    SceInt32 output_subindex;
    Ptr<ngs::Voice> dest_voice_handle;
    SceInt32 input_index;
};

static_assert(sizeof(SceNgsPatchDeliveryInfo) == 20);

// Locks the system that owns this voice and proves the voice is still alive afterwards.
//
// Three separate things have to hold, and only the third one was missing before this round:
//
//  1. The mutex must outlive the wait. `host` is a shared_ptr, so the SystemHostState -- and the
//     scheduler and mutex inside it -- stay allocated even if teardown erases the map entry.
//  2. The wait must serialise against teardown, which it does because both take this same mutex.
//  3. The guest objects must still exist once the lock is held. This is the part a shared_ptr cannot
//     provide: teardown runs Voice/Rack/System destructors, so a caller that was blocked on the mutex
//     would otherwise wake up and dereference objects that are already gone.
//
// (3) is handled by re-checking liveness after acquiring the lock. The generation stamp is read
// before the wait, so an object released and re-created at the same address in the meantime is also
// rejected: the stamp would no longer match.
//
// Lock order matches VoiceScheduler::update: system scheduler first, then the voice.
//
// NOTHING in this class reads the guest Voice before the lock is held and the gate has passed. That
// constraint is the whole reason acquire_owner() exists: an earlier version resolved the owning
// system with `voice->rack->system`, which meant the registry validated a pointer that the next
// statement then dereferenced unguarded. Teardown could free the object in that window, so the
// liveness check was protecting an access that had already happened. The owner now comes out of the
// registry, keyed by the voice's host address, so no guest field is touched until after the gate.
class NgsVoiceAccess {
public:
    explicit NgsVoiceAccess(ngs::Voice *voice)
        : voice(voice) {
        // Stamp and owner both come from the registry, using only the address as a key.
        if (!ngs::Voice::acquire_owner(voice, generation, host))
            return;

        held = std::unique_lock<std::recursive_mutex>(host->scheduler.mutex);

        // The gate. Teardown may have run while this waited; this is what decides whether the guest
        // objects may be touched at all. Only after this point does anything dereference `voice`.
        if (host->scheduler.closing || !ngs::Voice::still_live(voice, generation)) {
            alive = false;
            return;
        }

        alive = true;
    }

    NgsVoiceAccess(const NgsVoiceAccess &) = delete;
    NgsVoiceAccess &operator=(const NgsVoiceAccess &) = delete;

    /// True only when the lock is held AND the voice was still alive under it.
    bool ok() const { return alive && held.owns_lock(); }

    /// The owning system's state. Only meaningful once ok() is true.
    const std::shared_ptr<ngs::SystemHostState> &system_state() const { return host; }

private:
    ngs::Voice *voice = nullptr;
    uint32_t generation = 0;
    bool alive = false;
    std::shared_ptr<ngs::SystemHostState> host; ///< Declared before `held`: must outlive it.
    std::unique_lock<std::recursive_mutex> held;
};

/**
 * @brief Locks the system that owns a patch and keeps it, and the patch's recorded ends, valid.
 *
 * Serves the same purpose for patches that NgsVoiceAccess serves for voices, and exists because the
 * patch exports had been getting it wrong in two distinct ways:
 *
 *  - Checking the source and then reading patch->source anyway. Order matters: the read has to be gated
 *    first, or the check protects an access that already happened.
 *  - Locking with a shared_ptr that died at the end of the inner scope, leaving the mutex owned by a
 *    lock whose backing SystemHostState could already be gone.
 *
 * Both are structural here rather than something each caller has to remember: `host` is a member
 * declared before `held`, so the owner always outlives the lock, and ok() is only true once the two
 * recorded voices have been re-validated under that lock.
 *
 * A patch with no registry record is refused. Teardown erases the record while destroying the patch,
 * so a miss is not "unrouted" -- removing a routing keeps its record and only clears
 * output_sub_index, precisely so the two cases stay distinguishable.
 */
class PatchAccess {
public:
    /// How much of the recorded routing this access has to find alive.
    enum class Require {
        BothEnds, ///< Reads or writes the destination, or the route itself.
        SourceOnly, ///< Only touches the patch's own storage, e.g. the volume matrix.
    };

    explicit PatchAccess(const void *patch, Require require = Require::BothEnds)
        : patch(patch)
        , require(require) {
        if (!ngs::acquire_patch_owner(patch, source, source_generation, dest, dest_generation, host))
            return;
        if (!host)
            return;

        held = std::unique_lock<std::recursive_mutex>(host->scheduler.mutex);

        // The gate. Only past this point may the patch or either voice be touched.
        if (host->scheduler.closing)
            return;

        // Re-read the record now that the lock is held. The snapshot above was taken before waiting,
        // and a patch can be re-routed in the meantime: Voice::patch() rewrites both the guest fields
        // and this record under the same scheduler mutex. If that happened, the old ends may still be
        // alive while describing a routing that no longer exists, so the caller would read patch
        // contents belonging to one routing and channel information from another.
        //
        // Reading host_tables_mutex while holding the scheduler mutex follows the teardown order
        // (scheduler, then host tables); doing it the other way round would deadlock.
        {
            const ngs::Voice *live_source = nullptr;
            const ngs::Voice *live_dest = nullptr;
            uint32_t live_source_generation = 0;
            uint32_t live_dest_generation = 0;
            std::shared_ptr<ngs::SystemHostState> live_owner;

            if (!ngs::acquire_patch_owner(patch, live_source, live_source_generation,
                    live_dest, live_dest_generation, live_owner))
                return;
            if (live_source != source || live_source_generation != source_generation
                || live_dest != dest || live_dest_generation != dest_generation)
                return;
        }

        if (!ngs::Voice::still_live(source, source_generation))
            return;
        // The destination is only demanded by the callers that actually use it.
        //
        // Retiring a route keeps both ends in the owner record so the patch's own storage stays
        // reachable -- see the note in Voice::release_host_state -- and that leaves a record whose
        // destination can legitimately be gone while the source lives on. The volume setters write
        // the matrix and read neither end's routing, so they ask for the source alone; anything that
        // reads the destination still asks for both and is still refused.
        if (require == Require::BothEnds && !ngs::Voice::still_live(dest, dest_generation))
            return;

        alive = true;
    }

    PatchAccess(const PatchAccess &) = delete;
    PatchAccess &operator=(const PatchAccess &) = delete;

    /// True only when the lock is held AND both recorded voices were still alive under it.
    bool ok() const { return alive && held.owns_lock(); }

    /// The recorded source voice. Only meaningful once ok() is true.
    ngs::Voice *source_voice() const { return const_cast<ngs::Voice *>(source); }

    /// The recorded destination voice. Only meaningful once ok() is true.
    ngs::Voice *dest_voice() const { return const_cast<ngs::Voice *>(dest); }

private:
    const void *patch = nullptr;
    Require require = Require::BothEnds;
    const ngs::Voice *source = nullptr;
    uint32_t source_generation = 0;
    const ngs::Voice *dest = nullptr;
    uint32_t dest_generation = 0;
    bool alive = false;
    std::shared_ptr<ngs::SystemHostState> host; ///< Declared before `held`: must outlive it.
    std::unique_lock<std::recursive_mutex> held;
};
enum SceNgsErrorCode : uint32_t {
    SCE_NGS_OK = 0,
    SCE_NGS_ERROR = 0x804A0001,
    SCE_NGS_ERROR_INVALID_ARG = 0x804A0002,
    SCE_NGS_ERROR_INVALID_STATE = 0x804A0010,
    SCE_NGS_ERROR_PARAM_OUT_OF_RANGE = 0x804A0009,
    SCE_NGS_ERROR_INVALID_HANDLE = 0x804A000C,
    SCE_NGS_ERROR_PATCH_NOT_AVAIL = 0x804A000E,
    SCE_NGS_SIZE_MISMATCH = 0x804A000D
};

enum SceNgsVoiceState : uint32_t {
    SCE_NGS_VOICE_STATE_AVAILABLE = 0,
    SCE_NGS_VOICE_STATE_ACTIVE = 1 << 0,
    SCE_NGS_VOICE_STATE_FINALIZE = 1 << 2,
    SCE_NGS_VOICE_STATE_UNLOADING = 1 << 3,
    SCE_NGS_VOICE_STATE_PENDING = 1 << 4,
    SCE_NGS_VOICE_STATE_PAUSED = 1 << 5,
    SCE_NGS_VOICE_STATE_KEY_OFF = 1 << 6
};

static constexpr SceUInt32 SCE_NGS_MODULE_FLAG_NOT_BYPASSED = 0;
static constexpr SceUInt32 SCE_NGS_MODULE_FLAG_BYPASSED = 2;

enum SceNgsVoiceInitFlag {
    SCE_NGS_VOICE_INIT_BASE = 0,
    SCE_NGS_VOICE_INIT_ROUTING = 1,
    SCE_NGS_VOICE_INIT_PRESET = 2,
    SCE_NGS_VOICE_INIT_CALLBACKS = 4,
    SCE_NGS_VOICE_INIT_ALL = 7
};

static constexpr uint32_t SCE_NGS_SAMPLE_OFFSET_FROM_AT9_HEADER = 1 << 31;

EXPORT(int, sceNgsAT9GetSectionDetails, uint32_t samples_start, const uint32_t num_samples, uint32_t config_data, SceNgsAT9SkipBufferInfo *info) {
    TRACY_FUNC(sceNgsAT9GetSectionDetails, samples_start, num_samples, config_data, info);
    if (!emuenv.cfg.current_config.ngs_enable)
        return -1;

    if (!info)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    // Check magic!
    if ((config_data & 0xFF) != 0xFE)
        return RET_ERROR(SCE_NGS_ERROR);

    // the following content is reverse engineered
    const uint8_t sample_rate_index = ((config_data & (0b1111 << 12)) >> 12);
    const uint32_t frame_bytes = ((((config_data & 0xFF0000) >> 16) << 3) | ((config_data & (0b111 << 29)) >> 29)) + 1;

    int nb_samples_per_frame;
    if (sample_rate_index == 1)
        nb_samples_per_frame = 64;
    else if (sample_rate_index == 4)
        nb_samples_per_frame = 128;
    else if (sample_rate_index == 7)
        nb_samples_per_frame = 256;
    else
        return RET_ERROR(SCE_NGS_ERROR);

    const bool is_superframe = static_cast<bool>(config_data & (0b11 << 27));

    // SCE_NGS_SAMPLE_OFFSET_FROM_AT9_HEADER was added in sdk 3.36
    const int sdk_version = CALL_EXPORT(sceKernelGetMainModuleSdkVersion);
    const bool is_sdk_recent = sdk_version >= (336 << 16);

    if (is_sdk_recent && (samples_start & SCE_NGS_SAMPLE_OFFSET_FROM_AT9_HEADER)) {
        samples_start &= ~SCE_NGS_SAMPLE_OFFSET_FROM_AT9_HEADER;

        // remove nb_samples_per_frame from it
        samples_start = (samples_start > nb_samples_per_frame) ? (samples_start - nb_samples_per_frame) : 0;
    }

    info->is_super_packet = static_cast<bool>(is_superframe);
    if (is_superframe) {
        // there are 4 frames per superframe
        const int superframe_bytes = frame_bytes * 4;
        const int nb_samples_per_superframe = nb_samples_per_frame * 4;

        samples_start += nb_samples_per_frame;

        const int superframes_offset = samples_start / nb_samples_per_superframe;

        info->start_byte_offset = superframes_offset * superframe_bytes;

        const int start_skip_samples = samples_start - superframes_offset * nb_samples_per_superframe;
        info->start_skip = static_cast<SceInt16>(start_skip_samples);

        const int total_superframes = (samples_start + num_samples + nb_samples_per_superframe - 1) / nb_samples_per_superframe;
        const int total_bytes_read = (total_superframes - superframes_offset) * superframe_bytes;
        info->num_bytes = total_bytes_read;

        info->end_skip = static_cast<SceInt16>(total_superframes * nb_samples_per_superframe - (samples_start + num_samples));

        // some special case, make sure to put a good amound of skipped samples
        if (start_skip_samples < nb_samples_per_frame && superframes_offset > 0) {
            // transfer one superframe into the skipped samples
            info->start_byte_offset -= superframe_bytes;
            info->start_skip += nb_samples_per_superframe;
            info->num_bytes += superframe_bytes;
        }
    } else {
        const int frames_offset = samples_start / nb_samples_per_frame;
        info->start_byte_offset = frames_offset * frame_bytes;
        // a frame is always added to skip
        const int start_skip_samples = (samples_start + nb_samples_per_frame) - frames_offset * nb_samples_per_frame;
        info->start_skip = static_cast<SceInt16>(start_skip_samples);

        const int total_frames = (start_skip_samples + num_samples + nb_samples_per_frame - 1) / nb_samples_per_frame;
        info->num_bytes = total_frames * frame_bytes;

        info->end_skip = static_cast<SceInt16>(total_frames * nb_samples_per_frame - (start_skip_samples + num_samples));
    }
    return 0;
}

EXPORT(int, sceNgsModuleGetNumPresets, ngs::System *system, const SceUInt32 module, SceUInt32 *num_presets) {
    TRACY_FUNC(sceNgsModuleGetNumPresets, system, module, num_presets);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNgsModuleGetPreset, ngs::System *system, const SceUInt32 module, const SceUInt32 preset_index, void *params_buffer) {
    TRACY_FUNC(sceNgsModuleGetPreset, system, module, preset_index, params_buffer);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNgsPatchCreateRouting, SceNgsPatchSetupInfo *patch_info, Ptr<ngs::Patch> *handle) {
    TRACY_FUNC(sceNgsPatchCreateRouting, patch_info, handle);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }

    if (!patch_info || !handle)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    if (!patch_info->source || !patch_info->dest)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    // Make the scheduler order this right based on dependencies request.
    //
    // patch_info is a guest buffer the caller just passed, so reading it here is fine -- unlike a
    // handle the guest kept from an earlier call. The source voice it names is resolved through
    // NgsVoiceAccess, which yields the owning system from the registry without dereferencing the
    // guest Voice; only after the gate may source->rack be read.
    ngs::Voice *source = patch_info->source.get(emuenv.mem);

    if (!source)
        return RET_ERROR(SCE_NGS_ERROR);

    // patch() walks both voices' routing tables and inserts an entry, so it has to run with the
    // system locked and its state owned -- the tables it touches are host-side and erased by
    // teardown.
    {
        NgsVoiceAccess access(source);
        if (!access.ok())
            return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

        const std::shared_ptr<ngs::SystemHostState> &source_system = access.system_state();

        // The destination has to belong to the same system.
        //
        // VoiceScheduler::patch() takes the dest voice and manipulates this scheduler's queue with it
        // (get_position(dest), resort_to_respect_dependencies). Locking only the source's system would
        // leave a dest voice in another system free to be torn down concurrently, and its queue
        // position would be looked up in this scheduler's tables where it does not belong.
        // SceNgsPatchSetupInfo carries no system of its own, so routing is defined within one system;
        // refusing anything else keeps the single-lock protection honest rather than pretending to
        // cover two systems.
        uint32_t dest_generation = 0;
        std::shared_ptr<ngs::SystemHostState> dest_system;
        if (!ngs::Voice::acquire_owner(patch_info->dest.get(emuenv.mem), dest_generation, dest_system)
            || dest_system != source_system) {
            LOG_WARN_ONCE("sceNgsPatchCreateRouting: source and destination belong to different NGS systems.");
            return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
        }

        // Same system, so the mutex is already held; this only re-validates the destination.
        if (!ngs::Voice::still_live(patch_info->dest.get(emuenv.mem), dest_generation))
            return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

        // Safe only now: both voices are alive under this system's scheduler mutex.
        *handle = source_system->scheduler.patch(emuenv.mem, patch_info);
    }

    if (!*handle) {
        return RET_ERROR(SCE_NGS_ERROR);
    }

    return SCE_NGS_OK;
}

EXPORT(SceInt32, sceNgsPatchGetInfo, ngs::Patch *patch, SceNgsPatchAudioPropInfo *prop_info, SceNgsPatchDeliveryInfo *deli_info) {
    TRACY_FUNC(sceNgsPatchGetInfo, patch, prop_info, deli_info);
    if (!emuenv.cfg.current_config.ngs_enable)
        return SCE_NGS_OK;

    if (!patch) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    // The guard re-validates BOTH recorded ends under the lock before anything is read. That order is
    // the whole point: an earlier version checked the source and then read patch->source / patch->dest
    // anyway, so a release_rack() that slipped in between was read through. Reading the patch is safe
    // only after this.
    PatchAccess access(patch);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    ngs::Voice *source = access.source_voice();
    ngs::Voice *dest = access.dest_voice();

    if (prop_info) {
        memcpy(prop_info->volume_matrix.matrix, patch->volume_matrix, sizeof(patch->volume_matrix));
        prop_info->in_channels = dest->rack->channels_per_voice;
        prop_info->out_channels = source->rack->channels_per_voice;
    }

    if (deli_info) {
        deli_info->input_index = patch->dest_index;
        deli_info->output_index = patch->output_index;
        deli_info->output_subindex = patch->output_sub_index;
        deli_info->source_voice_handle = patch->source;
        deli_info->dest_voice_handle = patch->dest;
    }

    return SCE_NGS_OK;
}

EXPORT(int, sceNgsPatchRemoveRouting, Ptr<ngs::Patch> patch) {
    TRACY_FUNC(sceNgsPatchRemoveRouting, patch);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }

    if (!patch) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    // The search and the removal both read host-side tables that teardown erases, so both have to run
    // with the owning system locked and its state owned.
    //
    // The owner is looked up in the patch registry by the patch's address, so nothing about the patch
    // is dereferenced first. Reading patch->source to find the voice -- which this used to do -- is an
    // unguarded access to guest memory that teardown may have freed along with the rack; validating the
    // voice afterwards cannot undo that. The registry entry was written in Voice::patch() while both
    // objects were certainly valid.
    // The source comes from the registry rather than from a walk over ngs::systems.
    //
    // That walk was unsound: ngs::State::systems is a plain vector with no global mutex, and
    // release_system() erases from it while holding only the released system's own scheduler mutex.
    // A caller holding system A's mutex therefore did not exclude system B from mutating the vector or
    // freeing B's racks while it was being traversed.
    PatchAccess access(patch.get(emuenv.mem));
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    if (!access.source_voice()->remove_patch(emuenv.mem, patch)) {
        return RET_ERROR(SCE_NGS_ERROR);
    }

    return 0;
}

EXPORT(int, sceNgsRackGetRequiredMemorySize, ngs::System *system, SceNgsRackDescription *description, uint32_t *size) {
    TRACY_FUNC(sceNgsRackGetRequiredMemorySize, system, description, size);
    if (!emuenv.cfg.current_config.ngs_enable) {
        *size = 1;
        return 0;
    }

    if (!system) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);
    }
    if (!description || !description->definition || !size)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    auto definition = description->definition.get(emuenv.mem);
    if (definition->output_count == 0 || definition->type >= ngs::BussType::BUSS_MAX)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    if (description->voice_count <= 0 || description->channels_per_voice < 0 || description->channels_per_voice > 2
        || description->max_patches_per_input < 0 || description->patches_per_output < 0) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    // A size of 0 means the request cannot be expressed, not that it needs no memory: a rack always
    // occupies at least its header. Reporting that as success with a saturated *size left the title
    // holding a number it could never allocate, with no way to know the query had been refused.
    const uint32_t required = ngs::Rack::get_required_memspace_size(emuenv.mem, description);
    if (required == 0)
        return RET_ERROR(SCE_NGS_ERROR_PARAM_OUT_OF_RANGE);

    *size = required;
    return 0;
}

EXPORT(SceUInt32, sceNgsRackGetVoiceHandle, ngs::Rack *rack, const uint32_t index, Ptr<ngs::Voice> *voice) {
    TRACY_FUNC(sceNgsRackGetVoiceHandle, rack, index, voice);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }

    if (!rack || !voice) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    // rack->voices lives in guest memory and is freed with the rack, so the rack has to be proven
    // alive under its system's scheduler lock before the vector is touched.
    uint32_t rack_generation = 0;
    std::shared_ptr<ngs::SystemHostState> host;
    if (!ngs::Rack::acquire_owner(rack, rack_generation, host))
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    std::unique_lock<std::recursive_mutex> scheduler_lock(host->scheduler.mutex);
    if (host->scheduler.closing || !ngs::Rack::still_live(rack, rack_generation))
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    if (index >= rack->voices.size()) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    *voice = rack->voices[index];
    return SCE_NGS_OK;
}

EXPORT(SceUInt32, sceNgsRackInit, ngs::System *system, SceNgsBufferInfo *info, const SceNgsRackDescription *description, Ptr<ngs::Rack> *rack) {
    TRACY_FUNC(sceNgsRackInit, system, info, description, rack);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }
    if (!info || !system || !description || !description->definition || !rack) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    if (!ngs::init_rack(emuenv.ngs, emuenv.mem, system, info, description)) {
        return RET_ERROR(SCE_NGS_ERROR);
    }

    *rack = info->data.cast<ngs::Rack>();
    return SCE_NGS_OK;
}

EXPORT(SceInt32, sceNgsRackRelease, ngs::Rack *rack, Ptr<void> callback) {
    TRACY_FUNC(sceNgsRackRelease, rack, callback);
    if (!emuenv.cfg.current_config.ngs_enable)
        return SCE_NGS_OK;

    if (!rack)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    // Resolve the owning system from the registry, not from rack->system.
    //
    // Reading rack->system here would be an unguarded dereference of guest-owned memory: a concurrent
    // sceNgsSystemRelease can be running the rack's destructor right now, and this read would race it.
    // The registry records the owner while the rack is constructed, so the lookup needs nothing but the
    // address. The shared_ptr then keeps the scheduler -- and the mutex below -- alive even if teardown
    // erases the entry while this waits.
    uint32_t rack_generation = 0;
    std::shared_ptr<ngs::SystemHostState> host;
    if (!ngs::Rack::acquire_owner(rack, rack_generation, host))
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    std::unique_lock<std::recursive_mutex> lock(host->scheduler.mutex);

    // The gate. Only past this point may `rack` or `rack->system` be touched.
    if (host->scheduler.closing || !ngs::Rack::still_live(rack, rack_generation))
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    if (!host->scheduler.is_updating) {
        // Mark the rack dead before its destructor runs, so a waiter that acquires the mutex after this
        // returns sees it and abandons its call.
        ngs::Rack::unregister_live(rack);
        ngs::release_rack(emuenv.ngs, emuenv.mem, rack->system, rack);
    } else if (!callback) {
        // wait for the update to finish
        // if this is called in an interrupt handler it will softlock ngs
        // but I don't think this is allowed (and if it is I don't know how to prevent this)
        LOG_WARN_ONCE("sceNgsRackRelease called in a synchronous way during a ngs update, contact devs if your game softlocks now.");

        // Wait for the scheduler to be idle, not merely for one notification.
        //
        // The bare wait below was wrong in two ways. It reacquires the mutex on any notification, and
        // it returns at once on a spurious wakeup, without either of them meaning the update has
        // finished. Worse, "an update finished" is not the same as "no update is running": between
        // the notifying update clearing is_updating and this thread reacquiring the mutex, another
        // scheduler pass can take the mutex and start a new update. That pass holds the rack's voices
        // through its queue copy and can release the mutex again around a guest callback, which is
        // exactly when this thread would wake. Checking only `closing` and the generation let the
        // rack be destroyed underneath a running update.
        //
        // Predicating on the scheduler being idle closes that gap, and covers spurious wakeups for
        // free. It is the same condition sceNgsSystemRelease waits on.
        host->scheduler.condvar.wait(lock, [&host] {
            return !host->scheduler.is_updating || host->scheduler.closing;
        });

        // The predicate can also be satisfied by a teardown, which returns here having freed the
        // system rather than idled it. Re-check both gates before touching anything.
        //
        // What remains after this line is a scheduler that is provably idle: the predicate excludes
        // is_updating, `closing` returns above, and the mutex has not been released since, so no
        // update can have started in between. That is what makes release_rack below safe -- there is
        // no pass left holding these voices.
        //
        // The wait released the mutex, and the update that held it can process a *deferred* release of
        // this very rack before notifying waiters. Re-read the registration stamp captured before the
        // wait, and touch no rack field until it checks out: rack->system in particular is inside the
        // object the update may have just destroyed.
        if (host->scheduler.closing || !ngs::Rack::still_live(rack, rack_generation))
            return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

        ngs::Rack::unregister_live(rack);
        ngs::release_rack(emuenv.ngs, emuenv.mem, rack->system, rack);
    } else {
        // destroy rack asynchronously
        //
        // Only once per registration: a title can release the same rack twice from callback context
        // within one update, and the second entry would otherwise be handed the rack the first entry
        // already destroyed. The stamp travels with the entry so the scheduler can re-check it at
        // execution time as well.
        bool already_queued = false;
        for (const ngs::OperationPending &pending : host->scheduler.operations_pending)
            if (pending.type == ngs::PendingType::ReleaseRack && pending.release_data.rack == rack
                && pending.release_data.rack_generation == rack_generation)
                already_queued = true;

        // A second release for a rack that is already queued cannot be honoured: the scheduler
        // releases the rack once, from the first entry's callback. Replying SCE_NGS_OK to the second
        // call told its caller the request had been accepted when nothing would ever notify it, so a
        // title waiting on that callback waited for ever. Reporting the handle as no longer valid is
        // the honest answer -- the rack is on its way out and the request was not taken. The teardown
        // itself still happens exactly once.
        if (already_queued) {
            LOG_WARN_ONCE("sceNgsRackRelease queued twice for the same rack; the release is already pending.");
            return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);
        }

        ngs::OperationPending op;
        op.type = ngs::PendingType::ReleaseRack;
        op.system = rack->system;
        op.release_data.state = &emuenv.ngs;
        op.release_data.rack = rack;
        op.release_data.rack_generation = rack_generation;
        op.release_data.callback = callback.address();
        host->scheduler.operations_pending.push_back(op);
    }

    return SCE_NGS_OK;
}

EXPORT(int, sceNgsRackSetParamErrorCallback) {
    TRACY_FUNC(sceNgsRackSetParamErrorCallback);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNgsSystemGetRequiredMemorySize, SceNgsSystemInitParams *params, uint32_t *size) {
    TRACY_FUNC(sceNgsSystemGetRequiredMemorySize, params, size);
    if (!params || !size)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    if (!emuenv.cfg.current_config.ngs_enable) {
        *size = 1;
        return 0;
    }
    *size = ngs::System::get_required_memspace_size(params); // System struct size
    return 0;
}

EXPORT(SceUInt32, sceNgsSystemInit, Ptr<void> memspace, const uint32_t memspace_size, SceNgsSystemInitParams *params,
    Ptr<ngs::System> *system) {
    TRACY_FUNC(sceNgsSystemInit, memspace, memspace_size, params, system);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }

    if (!ngs::init_system(emuenv.ngs, emuenv.mem, params, memspace, memspace_size)) {
        return RET_ERROR(SCE_NGS_ERROR); // TODO: Better error code
    }

    *system = memspace.cast<ngs::System>();
    return SCE_NGS_OK;
}

EXPORT(int, sceNgsSystemLock) {
    TRACY_FUNC(sceNgsSystemLock);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceNgsSystemRelease, ngs::System *system) {
    TRACY_FUNC(sceNgsSystemRelease, system);
    if (!emuenv.cfg.current_config.ngs_enable)
        return SCE_NGS_OK;

    if (!system)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    // The teardown has to happen inside the same lock scope as the wait, and `closing` has to be set
    // before anything is destroyed.
    //
    // Previously the lock was released when the block ended and release_system() then ran unlocked, so
    // between "the update has finished" and "the state is gone" another thread could enter an NGS call
    // and take the very scheduler mutex this is about to destroy. Even with the lock held, a thread
    // already blocked on that mutex would wake up after the teardown and use destroyed guest objects,
    // which is what `closing` prevents: it is set under the mutex, and every waiter re-checks it after
    // acquiring the lock (see NgsVoiceAccess).
    const std::shared_ptr<ngs::SystemHostState> host = system->host_state();
    if (!host)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    {
        std::unique_lock<std::recursive_mutex> lock(host->scheduler.mutex);

        // The host state was resolved before the lock was taken, and the address-keyed lookup does not
        // tie it to this system's identity: if another thread released the system in between and the
        // guest reinitialised a system at the same address, `host` describes an object that is already
        // gone. `closing` is set under this mutex by whoever tears down, so seeing it set here means
        // exactly that, and the release must not run again against the new occupant.
        if (host->scheduler.closing) {
            LOG_WARN_ONCE("sceNgsSystemRelease called twice for the same system.");
            return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);
        }

        if (host->scheduler.is_updating) {
            LOG_WARN_ONCE("sceNgsSystemRelease called during a ngs update, contact devs if your game softlocks now.");

            // Wait until the scheduler is genuinely idle, not for a single notification.
            //
            // A bare wait() returns on the first notify, and update A's notify can be consumed by
            // update B acquiring the mutex first. B then drops the mutex during a finished callback,
            // this waiter wakes, still sees closing == false, and destroys the system while B is
            // holding a voice snapshot. Requiring !is_updating (or closing, which makes the retry
            // pointless) closes that.
            host->scheduler.condvar.wait(lock, [&host] {
                return !host->scheduler.is_updating || host->scheduler.closing;
            });

            if (host->scheduler.closing)
                return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);
        }

        // From here on the system is going away. Anyone queued on the mutex will see this and refuse.
        host->scheduler.closing = true;

        // Still holding the lock: nothing new can be running or start running against this state.
        //
        // The already-resolved state is passed in, so release_system cannot pick up a different
        // occupant of the same address by looking the system up again.
        ngs::release_system(emuenv.ngs, emuenv.mem, system, host);
    }

    return SCE_NGS_OK;
}

EXPORT(int, sceNgsSystemSetFlags) {
    TRACY_FUNC(sceNgsSystemSetFlags);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNgsSystemSetParamErrorCallback) {
    TRACY_FUNC(sceNgsSystemSetParamErrorCallback);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNgsSystemUnlock) {
    TRACY_FUNC(sceNgsSystemUnlock);
    return UNIMPLEMENTED();
}

EXPORT(SceUInt32, sceNgsSystemUpdate, ngs::System *system) {
    TRACY_FUNC(sceNgsSystemUpdate, system);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }

    if (!system)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    // No voice to key the guard on here, so the system itself is checked. host_state() is
    // acquire-only, which means a released system reports no state rather than being resurrected.
    //
    // This function deliberately does NOT take the scheduler mutex itself, and does NOT read `closing`
    // either. VoiceScheduler::update acquires the mutex, and that lock is recursive: holding it out
    // here as well means `update` owns an *inner* acquisition which it drops to run the guest's
    // finished callback (scheduler.cpp, the voice_lock.unlock()/scheduler_lock.unlock() pair), while
    // the outer acquisition is still held by this frame. A callback that then needs another thread
    // which calls any of these exports on the same system waits forever for a mutex only the blocked
    // callback thread can release.
    //
    // `closing` is written by sceNgsSystemRelease under that same mutex, so reading it here without
    // the lock would be a data race, and checking it before locking and then locking anyway would
    // leave the window it appeared to close. The check therefore lives inside update(), under the
    // acquisition it can release; the shared_ptr here only keeps the state alive across the call.
    const std::shared_ptr<ngs::SystemHostState> host = system->host_state();
    if (!host)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    switch (host->scheduler.update(emuenv.kernel, emuenv.mem, thread_id)) {
    case ngs::VoiceScheduler::UpdateResult::Ok:
        return SCE_NGS_OK;
    case ngs::VoiceScheduler::UpdateResult::Closing:
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);
    case ngs::VoiceScheduler::UpdateResult::Busy:
        // A pass started from inside a running pass (a finished callback calling back in). Reporting
        // success would claim the queue advanced when it did not.
        LOG_WARN_ONCE("sceNgsSystemUpdate re-entered from a callback; ignoring the nested call.");
        return RET_ERROR(SCE_NGS_ERROR);
    }

    return SCE_NGS_OK;
}

EXPORT(SceInt32, sceNgsVoiceBypassModule, ngs::Voice *voice, const SceUInt32 module, const SceUInt32 bypass_flag) {
    TRACY_FUNC(sceNgsVoiceBypassModule, voice, module, bypass_flag);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }

    if (!voice)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    // Teardown can run concurrently and erases the host-side tables this call is about to use, so the
    // voice has to be proven alive under the system's scheduler lock before anything is read from it.
    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    ngs::ModuleData *storage = voice->module_storage(module);

    if (!storage)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    storage->is_bypassed = (bypass_flag & SCE_NGS_MODULE_FLAG_BYPASSED);

    return SCE_NGS_OK;
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetAtrac9Voice) {
    TRACY_FUNC(sceNgsVoiceDefGetAtrac9Voice);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_ATRAC9);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetCompressorBuss) {
    TRACY_FUNC(sceNgsVoiceDefGetCompressorBuss);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_COMPRESSOR);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetCompressorSideChainBuss) {
    TRACY_FUNC(sceNgsVoiceDefGetCompressorSideChainBuss);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_SIDE_CHAIN_COMPRESSOR);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetDelayBuss) {
    TRACY_FUNC(sceNgsVoiceDefGetDelayBuss);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_DELAY);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetDistortionBuss) {
    TRACY_FUNC(sceNgsVoiceDefGetDistortionBuss);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_DISTORTION);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetEnvelopeBuss) {
    TRACY_FUNC(sceNgsVoiceDefGetEnvelopeBuss);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_ENVELOPE);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetEqBuss) {
    TRACY_FUNC(sceNgsVoiceDefGetEqBuss);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_EQUALIZATION);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetMasterBuss) {
    TRACY_FUNC(sceNgsVoiceDefGetMasterBuss);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_MASTER);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetMixerBuss) {
    TRACY_FUNC(sceNgsVoiceDefGetMixerBuss);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_MIXER);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetPauserBuss) {
    TRACY_FUNC(sceNgsVoiceDefGetPauserBuss);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_PAUSER);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetPitchShiftBuss) {
    TRACY_FUNC(sceNgsVoiceDefGetPitchShiftBuss);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_PITCH_SHIFT);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetReverbBuss) {
    TRACY_FUNC(sceNgsVoiceDefGetReverbBuss);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_REVERB);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetSasEmuVoice) {
    TRACY_FUNC(sceNgsVoiceDefGetSasEmuVoice);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_SAS_EMULATION);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetScreamAtrac9Voice) {
    TRACY_FUNC(sceNgsVoiceDefGetScreamAtrac9Voice);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_SCREAM_ATRAC9);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetScreamVoice) {
    TRACY_FUNC(sceNgsVoiceDefGetScreamVoice);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_SCREAM);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetSimpleAtrac9Voice) {
    TRACY_FUNC(sceNgsVoiceDefGetSimpleAtrac9Voice);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_SIMPLE_ATRAC9);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetSimpleVoice) {
    TRACY_FUNC(sceNgsVoiceDefGetSimpleVoice);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_SIMPLE);
}

EXPORT(Ptr<ngs::VoiceDefinition>, sceNgsVoiceDefGetTemplate1) {
    TRACY_FUNC(sceNgsVoiceDefGetTemplate1);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return Ptr<ngs::VoiceDefinition>(0);
    }

    return ngs::get_voice_definition(emuenv.ngs, emuenv.mem, ngs::BussType::BUSS_NORMAL_PLAYER);
}

static SceUInt32 ngsVoiceStateFromHLEState(const ngs::Voice *voice) {
    SceUInt32 state;
    switch (voice->state) {
    case ngs::VoiceState::VOICE_STATE_AVAILABLE:
        state = SCE_NGS_VOICE_STATE_AVAILABLE;
        break;

    case ngs::VoiceState::VOICE_STATE_ACTIVE:
        state = SCE_NGS_VOICE_STATE_ACTIVE;
        break;

    case ngs::VoiceState::VOICE_STATE_FINALIZING:
        state = SCE_NGS_VOICE_STATE_FINALIZE;
        break;

    case ngs::VoiceState::VOICE_STATE_UNLOADING:
        state = SCE_NGS_VOICE_STATE_UNLOADING;
        break;

    default:
        assert(false && "Invalid voice state to translate");
        return 0;
    }

    if (voice->is_pending)
        state |= SCE_NGS_VOICE_STATE_PENDING;

    if (voice->is_paused)
        state |= SCE_NGS_VOICE_STATE_PAUSED;

    if (voice->is_keyed_off)
        state |= SCE_NGS_VOICE_STATE_KEY_OFF;

    return state;
}

EXPORT(SceInt32, sceNgsVoiceGetInfo, ngs::Voice *voice, SceNgsVoiceInfo *info) {
    TRACY_FUNC(sceNgsVoiceGetInfo, voice, info);
    if (!emuenv.cfg.current_config.ngs_enable)
        return SCE_NGS_OK;

    if (!voice || !info) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);
    ngs::VoiceLock guard(voice);

    info->voice_state = ngsVoiceStateFromHLEState(voice);
    info->num_modules = static_cast<SceUInt32>(voice->datas().size());
    info->num_inputs = static_cast<SceUInt32>(voice->inputs.inputs.size());
    info->num_outputs = voice->rack->vdef->output_count;
    info->num_patches_per_output = static_cast<SceUInt32>(voice->rack->patches_per_output);
    info->update_passed = voice->frame_count;

    return SCE_NGS_OK;
}

EXPORT(SceInt32, sceNgsVoiceGetModuleBypass, ngs::Voice *voice, const SceUInt32 module, SceUInt32 *bypass_flag) {
    TRACY_FUNC(sceNgsVoiceGetModuleBypass, voice, module, bypass_flag);
    if (!emuenv.cfg.current_config.ngs_enable)
        return SCE_NGS_OK;

    if (!voice)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    // Teardown can run concurrently and erases the host-side tables this call is about to use, so the
    // voice has to be proven alive under the system's scheduler lock before anything is read from it.
    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    ngs::ModuleData *storage = voice->module_storage(module);

    if (!storage)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    if (storage->is_bypassed)
        *bypass_flag = SCE_NGS_MODULE_FLAG_BYPASSED;
    else
        *bypass_flag = SCE_NGS_MODULE_FLAG_NOT_BYPASSED;

    return SCE_NGS_OK;
}

EXPORT(int, sceNgsVoiceGetModuleType, ngs::Voice *voice, const SceUInt32 module, SceUInt32 *module_type) {
    TRACY_FUNC(sceNgsVoiceGetModuleType, voice, module, module_type);
    if (!emuenv.cfg.current_config.ngs_enable)
        return SCE_NGS_OK;

    if (!voice || !module_type)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    // Teardown can run concurrently and erases the host-side tables this call is about to use, so the
    // voice has to be proven alive under the system's scheduler lock before anything is read from it.
    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    if (module >= voice->rack->modules.size())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    *module_type = voice->rack->modules[module]->module_id();
    return SCE_NGS_OK;
}

EXPORT(SceInt32, sceNgsVoiceGetOutputPatch, ngs::Voice *voice, const SceInt32 output_index, const SceInt32 output_subindex, Ptr<ngs::Patch> *patch) {
    TRACY_FUNC(sceNgsVoiceGetOutputPatch, voice, output_index, output_subindex, patch);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }

    if (!voice || !patch) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    if ((output_subindex < 0) || (output_index < 0)) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    // The routing table lives host-side and teardown erases it, so this call has to both serialise
    // against teardown and keep the system state alive while the table pointer is in use.
    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    // These bounds come from guest fields, so they are checked past the gate rather than before it.
    if ((output_index >= static_cast<SceInt32>(voice->rack->vdef->output_count)) || (output_subindex >= voice->rack->patches_per_output)) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    // [vita3k-ngs] routing table is host-side, keyed by the guest voice address
    auto *patch_table = voice->rack->find_patch_table(voice);
    if (!patch_table || output_index >= static_cast<SceInt32>(patch_table->size()))
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);
    if (output_subindex >= static_cast<SceInt32>((*patch_table)[output_index].size()))
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    *patch = (*patch_table)[output_index][output_subindex];
    ngs::Patch *output_patch = nullptr;
    if (*patch) {
        if (!patch->valid(emuenv.mem)) {
            return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);
        }

        output_patch = patch->get(emuenv.mem);
    }

    if (!output_patch || (output_patch->output_sub_index == -1)) {
        if (output_patch)
            *patch = Ptr<ngs::Patch>(0);

        return RET_ERROR(SCE_NGS_ERROR_PATCH_NOT_AVAIL);
    }

    return SCE_NGS_OK;
}

EXPORT(int, sceNgsVoiceGetParamsOutOfRange) {
    TRACY_FUNC(sceNgsVoiceGetParamsOutOfRange);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceNgsVoiceGetStateData, ngs::Voice *voice, const SceUInt32 module, void *mem, const SceUInt32 mem_size) {
    TRACY_FUNC(sceNgsVoiceGetStateData, voice, module, mem, mem_size);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }

    if (!voice)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    // Teardown can run concurrently and erases the host-side tables this call is about to use, so the
    // voice has to be proven alive under the system's scheduler lock before anything is read from it.
    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    ngs::ModuleData *storage = voice->module_storage(module);
    if (!storage)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    if (mem) {
        memset(mem, 0, mem_size);
        memcpy(mem, storage->guest_state_data.data(), std::min<std::size_t>(mem_size, storage->guest_state_data.size()));
    }

    return SCE_NGS_OK;
}

EXPORT(SceInt32, sceNgsVoiceInit, ngs::Voice *voice, const SceNgsVoicePreset *preset, const SceUInt32 init_flags) {
    TRACY_FUNC(sceNgsVoiceInit, voice, preset, init_flags);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }

    if (!voice)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);
    ngs::VoiceLock guard(voice);

    // Checked under both locks, not before them. voice->state is written by VoiceScheduler::update
    // as it advances a voice, so reading it unlocked could see a stale ACTIVE and refuse a valid
    // init, or see AVAILABLE for a voice the scheduler is about to start.
    if (voice->state == ngs::VoiceState::VOICE_STATE_ACTIVE)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_STATE);

    if (init_flags == SCE_NGS_VOICE_INIT_BASE || init_flags == SCE_NGS_VOICE_INIT_ALL) {
        // Cancel a release this reset overtakes, before the state below makes it unreachable.
        //
        // off() moves the voice to FINALIZING and starts an envelope ramp, and re-inserts it into the
        // queue when it is paused so the ramp can still advance. Writing AVAILABLE here used to leave
        // both behind: is_releasing stayed set, so the next Play took the release branch on its very
        // first block and faded the new playback out, and the queue entry could still run against a
        // rack the reset is clearing. The scheduler owns those three pieces, so it retires them.
        //
        // Done here rather than after the assignment because cancel_pending_release needs the state to
        // still read FINALIZING. It takes the scheduler mutex, which NgsVoiceAccess above already holds,
        // and that mutex is recursive, so this is not a second acquisition.
        access.system_state()->scheduler.cancel_pending_release(emuenv.mem, voice);
        voice->state = ngs::VoiceState::VOICE_STATE_AVAILABLE;
    }

    if (init_flags & SCE_NGS_VOICE_INIT_ROUTING) {
        // reset all patches
        // [vita3k-ngs] routing table is host-side, keyed by the guest voice address
        if (auto *table = voice->rack->find_patch_table(voice)) {
            for (auto &patches : *table) {
                for (auto &patch : patches) {
                    if (patch) {
                        patch.get(emuenv.mem)->output_sub_index = -1;
                    }
                }
            }
        }
    }

    if (init_flags & SCE_NGS_VOICE_INIT_PRESET) {
        if (!preset) {
            STUBBED("Default preset not implemented");
            for (size_t i = 0; i < voice->rack->modules.size(); i++) {
                if (voice->rack->modules[i])
                    voice->rack->modules[i]->set_default_preset(emuenv.mem, voice->datas()[i]);
            }
        } else if (!voice->set_preset(emuenv.mem, preset)) {
            return RET_ERROR(SCE_NGS_ERROR);
        }
    }

    if (init_flags & SCE_NGS_VOICE_INIT_CALLBACKS) {
        for (auto &module_data : voice->datas()) {
            module_data.callback = Ptr<void>();
        }
    }

    return SCE_NGS_OK;
}

EXPORT(SceInt32, sceNgsVoiceKeyOff, ngs::Voice *voice) {
    TRACY_FUNC(sceNgsVoiceKeyOff, voice);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return SCE_NGS_OK;
    }

    if (!voice) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    // A keyed off voice ends on the next system update, which calls its finished callback
    // outside the game's lock.
    // Reaches the scheduler through the voice, so the voice has to be proven live under the
    // system lock. The guard also keeps the scheduler alive for the duration of the call.
    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    access.system_state()->scheduler.off(emuenv.mem, voice);
    return SCE_NGS_OK;
}

EXPORT(int, sceNgsVoiceKill, ngs::Voice *voice) {
    TRACY_FUNC(sceNgsVoiceKill, voice);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }

    if (!voice) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    // Reaches the scheduler through the voice, so the voice has to be proven live under the
    // system lock. The guard also keeps the scheduler alive for the duration of the call.
    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    access.system_state()->scheduler.stop(emuenv.mem, voice);

    return 0;
}

EXPORT(SceUInt32, sceNgsVoiceLockParams, ngs::Voice *voice, SceUInt32 module, SceUInt32 param_interface_id, SceNgsBufferInfo *buf) {
    TRACY_FUNC(sceNgsVoiceLockParams, voice, module, param_interface_id, buf);
    if (!emuenv.cfg.current_config.ngs_enable) {
        *buf = {
            Ptr<void>(alloc(emuenv.mem, 10, "SceNgs buffer stub")), 10
        };

        return 0;
    }

    if (!voice) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    // Teardown erases the host-side tables the module data lives in, so the voice must be proven alive
    // under the system's scheduler lock before module_storage() hands out a pointer into them.
    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    ngs::ModuleData *data = voice->module_storage(module);
    if (!data) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    SceNgsBufferInfo *info = data->lock_params(emuenv.mem);
    if (!info) {
        return RET_ERROR(SCE_NGS_ERROR);
    }

    info->data.cast<SceNgsParamsDescriptor>().get(emuenv.mem)->id = param_interface_id;

    *buf = *info;
    return SCE_NGS_OK;
}

EXPORT(SceInt32, sceNgsVoicePatchSetVolume, ngs::Patch *patch, const SceInt32 output_channel, const SceInt32 input_channel, const SceFloat32 vol) {
    TRACY_FUNC(sceNgsVoicePatchSetVolume, patch, output_channel, input_channel, vol);
    if (!emuenv.cfg.current_config.ngs_enable)
        return SCE_NGS_OK;

    // [vita3k-ngs] A patch handle stays valid after its routing slot is released (output_sub_index
    // becomes -1), and the title legitimately sets the volume on it before re-routing or to
    // preconfigure the next patch. Rejecting those calls left volume_matrix at zero, so the
    // source mixed to silence: that is why sound effects were inaudible while music (whose
    // patch the title configures after routing) worked.
    if (!patch)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    // Every patch this is called on must have a registry record.
    //
    // Routing removal does not erase the record -- Voice::remove_patch() only clears output_sub_index --
    // so a patch the title configured before routing it, or after un-routing it, still resolves here.
    //
    // Teardown erases it only when the *source* voice leaves: that rack owns the pool the patch was
    // allocated from, so its teardown is what destroys the patch. Releasing the destination alone
    // leaves the record in place because the allocation survives, and this setter must still reach it.
    // That is what lets a title remove A->B, stage the volume for the route it is about to create,
    // release B, and then route A->C: the staging is read back when the route is created instead of
    // having been refused here with SCE_NGS_ERROR_INVALID_HANDLE.
    //
    // So a miss means "the patch is gone", not "the patch is unrouted", and it is refused instead of
    // being treated as a licence to write through a possibly freed pointer. A record whose destination
    // has gone is exactly why this asks for SourceOnly -- the matrix is the patch's own storage, so the
    // destination is never needed here.
    PatchAccess access(patch, PatchAccess::Require::SourceOnly);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    if (output_channel < 0 || output_channel > 1 || input_channel < 0 || input_channel > 1)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    patch->volume_matrix[output_channel][input_channel] = vol;

    return SCE_NGS_OK;
}

EXPORT(SceInt32, sceNgsVoicePatchSetVolumes, ngs::Patch *patch, const SceInt32 output_channel, const SceFloat32 *volumes, const SceInt32 vols) {
    TRACY_FUNC(sceNgsVoicePatchSetVolumes, patch, output_channel, volumes, vols);
    if (!emuenv.cfg.current_config.ngs_enable)
        return SCE_NGS_OK;

    // [vita3k-ngs] see sceNgsVoicePatchSetVolume: do not reject an unrouted patch.
    if (!patch || !volumes)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    // Every patch this is called on must have a registry record.
    //
    // Routing removal does not erase the record -- Voice::remove_patch() only clears output_sub_index --
    // so a patch the title configured before routing it, or after un-routing it, still resolves here.
    //
    // Teardown erases it only when the *source* voice leaves: that rack owns the pool the patch was
    // allocated from, so its teardown is what destroys the patch. Releasing the destination alone
    // leaves the record in place because the allocation survives, and this setter must still reach it.
    // That is what lets a title remove A->B, stage the volume for the route it is about to create,
    // release B, and then route A->C: the staging is read back when the route is created instead of
    // having been refused here with SCE_NGS_ERROR_INVALID_HANDLE.
    //
    // So a miss means "the patch is gone", not "the patch is unrouted", and it is refused instead of
    // being treated as a licence to write through a possibly freed pointer. A record whose destination
    // has gone is exactly why this asks for SourceOnly -- the matrix is the patch's own storage, so the
    // destination is never needed here.
    PatchAccess access(patch, PatchAccess::Require::SourceOnly);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    if (output_channel < 0 || output_channel > 1)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    for (int i = 0; i < std::min(vols, 2); i++)
        patch->volume_matrix[output_channel][i] = volumes[i];

    return SCE_NGS_OK;
}

EXPORT(SceInt32, sceNgsVoicePatchSetVolumesMatrix, ngs::Patch *patch, const SceNgsVolumeMatrix *matrix) {
    TRACY_FUNC(sceNgsVoicePatchSetVolumesMatrix, patch, matrix);
    if (!emuenv.cfg.current_config.ngs_enable)
        return 0;

    // [vita3k-ngs] see sceNgsVoicePatchSetVolume: an unrouted patch must still accept its matrix,
    // otherwise the title believes it muted a source while the matrix stays at its old value,
    // and a newly prepared patch keeps the all-zero matrix that mixes to silence.
    if (!patch || !matrix)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    // Every patch this is called on must have a registry record.
    //
    // Routing removal does not erase the record -- Voice::remove_patch() only clears output_sub_index --
    // so a patch the title configured before routing it, or after un-routing it, still resolves here.
    //
    // Teardown erases it only when the *source* voice leaves: that rack owns the pool the patch was
    // allocated from, so its teardown is what destroys the patch. Releasing the destination alone
    // leaves the record in place because the allocation survives, and this setter must still reach it.
    // That is what lets a title remove A->B, stage the volume for the route it is about to create,
    // release B, and then route A->C: the staging is read back when the route is created instead of
    // having been refused here with SCE_NGS_ERROR_INVALID_HANDLE.
    //
    // So a miss means "the patch is gone", not "the patch is unrouted", and it is refused instead of
    // being treated as a licence to write through a possibly freed pointer. A record whose destination
    // has gone is exactly why this asks for SourceOnly -- the matrix is the patch's own storage, so the
    // destination is never needed here.
    PatchAccess access(patch, PatchAccess::Require::SourceOnly);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    memcpy(patch->volume_matrix, matrix->matrix, sizeof(matrix->matrix));

    return SCE_NGS_OK;
}

EXPORT(int, sceNgsVoicePause, ngs::Voice *voice) {
    TRACY_FUNC(sceNgsVoicePause, voice);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }

    if (!voice) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    // Reaches the scheduler through the voice, so the voice has to be proven live under the
    // system lock. The guard also keeps the scheduler alive for the duration of the call.
    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    // Read only past the gate. is_paused lives in the guest Voice, which teardown may free, and it can
    // also be changed by the scheduler under this same lock -- so reading it before the lock is both
    // unsafe and racy.
    if (voice->is_paused)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_STATE);

    if (!access.system_state()->scheduler.pause(emuenv.mem, voice)) {
        return RET_ERROR(SCE_NGS_ERROR);
    }

    return SCE_NGS_OK;
}

EXPORT(SceUInt32, sceNgsVoicePlay, ngs::Voice *voice) {
    TRACY_FUNC(sceNgsVoicePlay, voice);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }

    if (!voice) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    // Everything below reaches the scheduler through the voice, so the voice has to be proven live
    // under the system lock before any of its fields are touched.
    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    voice->is_pending = true;

    // [vita3k-ngs] VoicePlay on an already-running voice is not an error on hardware, but it also
    // does not restart anything. Answer each state for what it really is rather than reporting
    // success and letting the caller believe a restart happened:
    //
    //   AVAILABLE                 -> actually start it (the normal path)
    //   ACTIVE, already queued    -> success, nothing to do
    //   ACTIVE, not queued        -> requeue through deque_insert so patch dependencies still
    //                                decide where it goes; a plain push_back would put a voice
    //                                ahead of the voices it consumes
    //   FINALIZING                -> refuse. The scheduler's update() calls stop() on this voice
    //                                unconditionally after its finished callback returns, so
    //                                accepting here would promise a restart that cannot happen.
    // Through the guard's recorded owner, not by re-reading voice->rack.
    ngs::VoiceScheduler &sched = access.system_state()->scheduler;
    const bool started = sched.play(emuenv.mem, voice);
    if (!started) {
        if (voice->state == ngs::VoiceState::VOICE_STATE_FINALIZING) {
            // Ending has already been decided this frame; a restart would be undone immediately.
            voice->is_pending = false;
            return RET_ERROR(SCE_NGS_ERROR);
        }

        if (voice->state == ngs::VoiceState::VOICE_STATE_ACTIVE) {
            // Already running. If it slipped out of the queue, put it back through the scheduler
            // so patch dependency order is honoured.
            sched.requeue_active(emuenv.mem, voice);
        } else {
            voice->is_pending = false;
            return RET_ERROR(SCE_NGS_ERROR);
        }
    }
    voice->is_pending = false;

    return SCE_NGS_OK;
}

EXPORT(int, sceNgsVoiceResume, ngs::Voice *voice) {
    TRACY_FUNC(sceNgsVoiceResume, voice);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }

    if (!voice) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    // Reaches the scheduler through the voice, so the voice has to be proven live under the
    // system lock. The guard also keeps the scheduler alive for the duration of the call.
    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    // Read only past the gate, for the same reason as Pause: guest field, written under this lock.
    if (!voice->is_paused)
        return SCE_NGS_OK;

    if (!access.system_state()->scheduler.resume(emuenv.mem, voice)) {
        return RET_ERROR(SCE_NGS_ERROR);
    }

    return SCE_NGS_OK;
}

EXPORT(SceInt32, sceNgsVoiceSetFinishedCallback, ngs::Voice *voice, Ptr<void> callback, Ptr<void> user_data) {
    TRACY_FUNC(sceNgsVoiceSetFinishedCallback, voice, callback, user_data);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }

    if (!voice)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    // Teardown can run concurrently and erases the host-side tables this call is about to use, so the
    // voice has to be proven alive under the system's scheduler lock before anything is read from it.
    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    voice->finished_callback = callback;
    voice->finished_callback_user_data = user_data;

    return SCE_NGS_OK;
}

EXPORT(SceInt32, sceNgsVoiceSetModuleCallback, ngs::Voice *voice, const SceUInt32 module, Ptr<void> callback, Ptr<void> user_data) {
    TRACY_FUNC(sceNgsVoiceSetModuleCallback, voice, module, callback, user_data);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }

    if (!voice)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    // Teardown can run concurrently and erases the host-side tables this call is about to use, so the
    // voice has to be proven alive under the system's scheduler lock before anything is read from it.
    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    ngs::ModuleData *storage = voice->module_storage(module);
    if (!storage) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    storage->callback = callback;
    storage->user_data = user_data;

    return 0;
}

EXPORT(SceInt32, sceNgsVoiceSetParamsBlock, ngs::Voice *voice, const SceNgsModuleParamHeader *header,
    const SceUInt32 size, SceInt32 *pNumErrors) {
    TRACY_FUNC(sceNgsVoiceSetParamsBlock, voice, header, size, pNumErrors);
    if (!emuenv.cfg.current_config.ngs_enable)
        return SCE_NGS_OK;

    if (!voice)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);
    ngs::VoiceLock guard(voice);

    const SceInt32 num_errors = voice->parse_params_block(emuenv.mem, header, size);
    if (pNumErrors != nullptr) {
        *pNumErrors = num_errors;
    }

    if (num_errors == 0)
        return SCE_NGS_OK;
    else
        return RET_ERROR(SCE_NGS_ERROR);
}

EXPORT(SceInt32, sceNgsVoiceSetPreset, ngs::Voice *voice, const SceNgsVoicePreset *preset) {
    TRACY_FUNC(sceNgsVoiceSetPreset, voice, preset);
    if (!emuenv.cfg.current_config.ngs_enable)
        return SCE_NGS_OK;

    if (!voice || !preset)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);
    ngs::VoiceLock guard(voice);
    if (!voice->set_preset(emuenv.mem, preset))
        return RET_ERROR(SCE_NGS_ERROR);

    return SCE_NGS_OK;
}

EXPORT(SceInt32, sceNgsVoiceUnlockParams, ngs::Voice *voice, const SceUInt32 module_index) {
    TRACY_FUNC(sceNgsVoiceUnlockParams, voice, module_index);
    if (!emuenv.cfg.current_config.ngs_enable) {
        return 0;
    }

    if (!voice)
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);

    // Teardown erases the host-side tables the module data lives in, so the voice must be proven alive
    // under the system's scheduler lock before module_storage() hands out a pointer into them.
    NgsVoiceAccess access(voice);
    if (!access.ok())
        return RET_ERROR(SCE_NGS_ERROR_INVALID_HANDLE);

    ngs::ModuleData *data = voice->module_storage(module_index);

    if (!data) {
        return RET_ERROR(SCE_NGS_ERROR_INVALID_ARG);
    }

    if (!data->unlock_params(emuenv.mem)) {
        return RET_ERROR(SCE_NGS_ERROR);
    }

    return SCE_NGS_OK;
}

EXPORT(int, sceSulphaNgsGetDefaultConfig) {
    TRACY_FUNC(sceSulphaNgsGetDefaultConfig);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSulphaNgsGetNeededMemory) {
    TRACY_FUNC(sceSulphaNgsGetNeededMemory);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSulphaNgsInit) {
    TRACY_FUNC(sceSulphaNgsInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSulphaNgsSetRackName) {
    TRACY_FUNC(sceSulphaNgsSetRackName);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSulphaNgsSetSampleName) {
    TRACY_FUNC(sceSulphaNgsSetSampleName);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSulphaNgsSetSynthName) {
    TRACY_FUNC(sceSulphaNgsSetSynthName);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSulphaNgsSetVoiceName) {
    TRACY_FUNC(sceSulphaNgsSetVoiceName);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSulphaNgsShutdown) {
    TRACY_FUNC(sceSulphaNgsShutdown);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSulphaNgsTrace) {
    TRACY_FUNC(sceSulphaNgsTrace);
    return UNIMPLEMENTED();
}
