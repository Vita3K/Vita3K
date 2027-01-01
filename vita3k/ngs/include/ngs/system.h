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

#pragma once

#include <mem/mempool.h>
#include <mem/ptr.h>
#include <ngs/common.h>
#include <ngs/scheduler.h>
#include <ngs/types.h>
#include <util/types.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

struct MemState;
struct KernelState;

namespace ngs {
// random number of bytes to make sure nothing bad happens
constexpr uint32_t default_passthrough_parameter_size = 140;
constexpr uint32_t default_normal_parameter_size = 100;

struct State;
struct Voice;
enum VoiceState {
    VOICE_STATE_AVAILABLE,
    VOICE_STATE_ACTIVE,
    VOICE_STATE_FINALIZING,
    VOICE_STATE_UNLOADING,
};

struct Patch {
    int32_t output_index;
    int32_t output_sub_index;
    int32_t dest_index;
    Ptr<ngs::Voice> dest;
    Ptr<ngs::Voice> source;

    float volume_matrix[2][2];

    bool is_active() const;
};

struct ModuleLogicalState {
    virtual ~ModuleLogicalState() = default;
};

struct ModuleRuntimeState {
    virtual ~ModuleRuntimeState() = default;
};

struct PCMFrameQueue {
    std::vector<float> samples;
    uint32_t read_offset_frames = 0;

    void clear() {
        samples.clear();
        read_offset_frames = 0;
    }

    bool empty() const {
        return available_frames() == 0;
    }

    uint32_t total_frames() const {
        return static_cast<uint32_t>(samples.size() / 2);
    }

    uint32_t available_frames() const {
        const uint32_t total = total_frames();
        return (read_offset_frames >= total) ? 0 : (total - read_offset_frames);
    }

    void compact() {
        if (read_offset_frames == 0) {
            return;
        }

        if (read_offset_frames >= total_frames()) {
            clear();
            return;
        }

        samples.erase(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(read_offset_frames) * 2);
        read_offset_frames = 0;
    }

    uint8_t *append_uninitialized_bytes(const uint32_t frames) {
        const size_t old_samples = samples.size();
        samples.resize(old_samples + static_cast<size_t>(frames) * 2);
        return reinterpret_cast<uint8_t *>(samples.data() + old_samples);
    }

    void append_bytes(const uint8_t *source, const uint32_t frames) {
        if (frames == 0) {
            return;
        }

        uint8_t *dest = append_uninitialized_bytes(frames);
        std::memcpy(dest, source, static_cast<size_t>(frames) * sizeof(float) * 2);
    }

    void append_frame(const float left, const float right) {
        samples.push_back(left);
        samples.push_back(right);
    }

    uint8_t *read_bytes() {
        if (samples.empty()) {
            return nullptr;
        }

        return reinterpret_cast<uint8_t *>(samples.data() + static_cast<size_t>(read_offset_frames) * 2);
    }

    void ensure_available_frames(const uint32_t frames) {
        const size_t required_samples = static_cast<size_t>(read_offset_frames + frames) * 2;
        if (samples.size() < required_samples) {
            samples.resize(required_samples, 0.0f);
        }
    }

    void consume_frames(const uint32_t frames) {
        read_offset_frames += std::min(frames, available_frames());
    }
};

struct ModuleData {
    Voice *parent;
    uint32_t index;

    Ptr<void> callback;
    Ptr<void> user_data;

    bool is_bypassed;

    std::vector<uint8_t> guest_state_data; ///< guest-visible voice state
    std::vector<uint8_t> scratch_data; ///< temp local data storage for module
    std::unique_ptr<ModuleLogicalState> logical_state; ///< non-guest state needed to resume processing later
    std::unique_ptr<ModuleRuntimeState> runtime_state; ///< host runtime objects rebuilt from logical state

    SceNgsBufferInfo info;
    std::vector<uint8_t> last_info;

    enum Flags {
        PARAMS_LOCK = 1 << 0,
    };

    uint8_t flags;

    explicit ModuleData();

    template <typename T>
    T *get_state() {
        if (guest_state_data.empty()) {
            guest_state_data.resize(sizeof(T));
            new (&guest_state_data[0]) T();
        }

        return reinterpret_cast<T *>(&guest_state_data[0]);
    }

    template <typename T>
    T *get_logical_state() {
        if (!logical_state) {
            logical_state = std::make_unique<T>();
        }

        return static_cast<T *>(logical_state.get());
    }

    template <typename T>
    T *get_runtime_state() {
        if (!runtime_state) {
            runtime_state = std::make_unique<T>();
        }

        return static_cast<T *>(runtime_state.get());
    }

    template <typename T>
    T *get_parameters(const MemState &mem) {
        if (flags & PARAMS_LOCK) {
            // Use our previous set of data
            return reinterpret_cast<T *>(&last_info[0]);
        }

        return info.data.cast<T>().get(mem);
    }

    void invoke_callback(KernelState &kern, const MemState &mem, const SceUID thread_id, const uint32_t reason1,
        const uint32_t reason2, Address reason_ptr);

    SceNgsBufferInfo *lock_params(const MemState &mem);
    bool unlock_params(const MemState &mem);

    void ensure_scratch_size(const size_t size) {
        if (scratch_data.size() < size) {
            scratch_data.resize(size);
        }
    }
};

class Module {
public:
    virtual ~Module() = default;

    virtual void set_default_preset(const MemState &mem, ModuleData &data) {}
    virtual bool process(KernelState &kern, const MemState &mem, const SceUID thread_id, ModuleData &data, std::unique_lock<std::recursive_mutex> &scheduler_lock, std::unique_lock<std::mutex> &voice_lock) = 0;
    virtual uint32_t module_id() const { return 0; }
    virtual uint32_t get_buffer_parameter_size() const = 0;
    virtual uint32_t get_guest_state_size() const { return 0; }
    virtual std::unique_ptr<ModuleLogicalState> create_logical_state() const { return nullptr; }
    virtual std::unique_ptr<ModuleRuntimeState> create_runtime_state() const { return nullptr; }
    virtual void on_state_change(const MemState &mem, ModuleData &v, const VoiceState previous) {}

    /**
     * @brief Whether this module performs the voice's release ramp when the voice is keyed off.
     *
     * The scheduler keeps a FINALIZING voice queued while Voice::is_releasing is set, and stops it as
     * soon as a module reports completion. If no module in the chain takes responsibility for the
     * release, nothing would ever clear the flag, so the scheduler stops the voice itself on its first
     * pass -- the behaviour before the release ramp existed.
     *
     * Told to the scheduler explicitly rather than inferred from "no module returned true": an
     * envelope still ramping also returns false, and treating that as "nobody handles this" is what
     * cut every release off after a single audio block.
     */
    virtual bool owns_release() const { return false; }

    /**
     * @brief Whether *this pass* is in a position to advance that release.
     *
     * owns_release() answers a question about the module type: does it implement a release ramp. That
     * is a static property, so it stays true even on a pass where the module cannot do anything --
     * bypassed, no input product to read, unusable parameters, zero granularity. EnvelopeModule::
     * process() returns early on all of those paths, which means it neither advances the ramp nor
     * touches is_releasing.
     *
     * The scheduler used to treat the static answer as sufficient. A voice whose envelope was bypassed
     * or whose input had gone away was then kept in FINALIZING indefinitely: the module never reported
     * completion, and because a release owner existed the fallback that stops a chain with no owner
     * never fired either. The voice stayed alive, holding its slot and its products, until the rack was
     * torn down.
     *
     * So the module is asked a second, per-pass question, and only an affirmative answer keeps the
     * voice queued.
     */
    virtual bool can_handle_release(const MemState &mem, ModuleData &data) const { return true; }
    virtual void on_param_change(const MemState &mem, ModuleData &data) {}
    virtual void cleanup_voice_state(ModuleData &data) {}

    virtual void initialize_voice_data(ModuleData &data) const {
        const uint32_t guest_state_size = get_guest_state_size();
        if (guest_state_size != 0) {
            data.guest_state_data.assign(guest_state_size, 0);
        } else {
            data.guest_state_data.clear();
        }

        data.scratch_data.clear();
        data.logical_state = create_logical_state();
        data.runtime_state = create_runtime_state();
    }
};

static constexpr uint32_t MAX_VOICE_OUTPUT = 4;

struct VoiceDefinition {
    BussType type;
    uint32_t output_count;
};

struct VoiceProduct {
    uint8_t reserved[2];
    uint8_t *data;
};

struct VoiceInputManager {
    using PCMInput = std::vector<uint8_t>;
    using PCMInputs = std::vector<PCMInput>;

    PCMInputs inputs;

    void init(const uint32_t granularity, const uint16_t total_input);
    void reset_inputs();

    PCMInput *get_input_buffer_queue(const int32_t index);
    int32_t receive(const MemState &mem, Patch *patch, const VoiceProduct &data);
};

struct Voice {
    Rack *rack;

    // [vita3k-ngs] Voice is placement-new'ed into the guest memspace, so it must not carry host
    // containers: `datas` (vector<ModuleData>, each ModuleData owning 4 vectors + 2
    // unique_ptrs), the patch routing table and the per-voice mutex all live host-side, keyed
    // by this voice's guest address. Guest writes over those members used to leave the host
    // holding corrupt objects (null derefs / fastfail). Access via datas() / mutex().
    VoiceState state;
    bool is_pending;
    bool is_paused;
    bool is_keyed_off;
    /// Set while the voice is keyed off and its envelope is still ramping down. The scheduler
    /// keeps running the module chain for a FINALIZING voice while this is set, and stops it only
    /// once the envelope reports the release has finished.
    ///
    /// Host-side state on the Voice object this module constructs itself, so it does not consume
    /// any of the guest audio carve-out the title is billed for.
    bool is_releasing;
    uint32_t frame_count;

    using Patches = std::vector<Ptr<Patch>>;
    using ModuleDatas = std::vector<ModuleData>;

    ModuleDatas &datas();
    const ModuleDatas &datas() const;

    /**
     * @brief Host-side mutex guarding this voice.
     *
     * Returned by shared ownership rather than by reference. The mutex lives in a host-side map
     * keyed by the voice's address, and that entry is erased by Voice::release_host_state() when
     * the voice is torn down. A bare reference would stop being backed by an owner the moment the
     * accessor returned -- the local shared_ptr it was taken from is destroyed -- so a caller that
     * then locked it would be locking freed memory. Holding the shared_ptr for as long as the lock
     * is needed keeps the mutex alive even if teardown erases the map entry concurrently.
     */
    std::shared_ptr<std::mutex> mutex();

    /**
     * @brief Input queues for this voice.
     *
     * Unlike `datas` and the patch table, this stays inside the guest-allocated Voice. A reviewer
     * is right to ask why, so here is the argument, with what it does and does not cover.
     *
     * What makes a member dangerous to keep here is a guest write landing on it. Guest writes go
     * through the mempool: `sceNgsVoiceSetParamsBlock` and friends are handed a SceNgsBufferInfo
     * whose address comes from MempoolObject::alloc_raw(), which carves a block out of the same
     * memspace the Rack and Voice headers occupy. alloc_raw returns blocks in allocation order, and
     * the rack's own header is allocated first (init_rack does alloc<Rack>() before anything else),
     * so the parameter buffers follow it. `inputs` is inside the Voice header, which precedes the
     * voice's parameter buffers in that same allocation sequence. In practice the blocks a title
     * writes to therefore start after the header rather than overlapping it.
     *
     * That is an argument about allocation order, not a guarantee the format enforces: nothing stops
     * a title from passing a SceNgsBufferInfo that points back into its own rack header, and if one
     * did, `inputs` would be overwritten exactly like `datas` was. The reason the three members were
     * moved and this one was not is evidence, not principle -- overwriting `datas`, the patch table
     * and the mutex was observed as crashes on the titles this work targets, while `inputs` was not.
     *
     * VoiceInputManager holds vector<vector<uint8_t>>, so a corrupt copy is a corrupt pointer, not a
     * bounded buffer. Moving it host-side would mean threading a state table through
     * receive()/reset_inputs()/init() and every caller, which is the kind of change this PR avoids
     * without a failing title to justify it. Recorded here so the gap is visible instead of silent.
     */
    VoiceInputManager inputs;

    VoiceProduct products[MAX_VOICE_OUTPUT];

    Ptr<void> finished_callback;
    Ptr<void> finished_callback_user_data;

    void init(Rack *mama);

    ModuleData *module_storage(const uint32_t index);

    bool remove_patch(const MemState &mem, const Ptr<Patch> patch);
    Ptr<Patch> patch(const MemState &mem, const int32_t index, int32_t subindex, int32_t dest_index, Ptr<Voice> source, Ptr<Voice> dest);

    void transition(const MemState &mem, const VoiceState new_state);
    bool parse_params(const MemState &mem, const SceNgsModuleParamHeader *header);
    // Return the number of errors that happened
    SceInt32 parse_params_block(const MemState &mem, const SceNgsModuleParamHeader *header, const SceUInt32 size);
    bool set_preset(const MemState &mem, const SceNgsVoicePreset *preset);

    void invoke_callback(KernelState &kernel, const MemState &mem, const SceUID thread_id, Ptr<void> callback, Ptr<void> user_data,
        const uint32_t module_id, const uint32_t reason = 0, const uint32_t reason2 = 0, Address reason_ptr = 0);

    /**
     * @brief Drop every host-side entry belonging to this voice.
     *
     * The side tables (module data, mutex, patch routing) are keyed by the voice's host address,
     * so they must be erased when the voice is destroyed. Leaving them behind leaks host memory
     * and hands a recycled voice the previous one's routing table. Takes the host pointer so the
     * key matches the one the accessors use -- see the definition for why the guest Ptr would
     * not.
     */
    static void release_host_state(const Voice *self, const MemState &mem);

    /**
     * @brief Reads this voice's liveness stamp and its owning system state, or false if not live.
     *
     * Both are taken before blocking on the scheduler mutex, and the owner comes out of the registry
     * rather than from voice->rack. That distinction is the point: resolving the owner by reading the
     * guest Voice would be an unguarded access to memory that teardown can free between the liveness
     * lookup and the read, which would leave the registry protecting nothing.
     *
     * The returned @p owner keeps the scheduler -- and the mutex about to be locked -- alive even if
     * teardown erases the map entry meanwhile. The stamp is re-checked with still_live() once the lock
     * is held; if teardown ran in between, the call must be abandoned.
     */
    static bool acquire_owner(const Voice *self, uint32_t &generation,
        std::shared_ptr<SystemHostState> &owner);

    /// True when @p self is still live and carries @p generation.
    static bool still_live(const Voice *self, uint32_t generation);

    /// Records this voice as live, together with the system that owns it.
    /// Called from init(), before any export can reach it.
    static void register_live(const Voice *self);

    /// Clears the record. Called from teardown before the guest object's destructor runs.
    static void unregister_live(const Voice *self);
};

/**
 * @brief Locks a voice and keeps the mutex alive for the duration of the lock.
 *
 * Voice::mutex() hands back shared ownership precisely so a lock cannot outlive it, but spelling
 * out "take the shared_ptr, then lock what it points at" at every call site is easy to get wrong
 * -- capture the pointer and let the shared_ptr die, and the lock is on freed memory. This holds
 * both and only exposes the lock, so a plain lock_guard-style scope is enough.
 *
 * Deliberately not a drop-in for std::unique_lock: callers that need to unlock and relock around a
 * guest callback (VoiceScheduler::update) hold the shared_ptr and a unique_lock themselves, because
 * Module::process takes a std::unique_lock<std::mutex>& by reference.
 */
class VoiceLock {
public:
    explicit VoiceLock(Voice &voice) { open(&voice); }
    explicit VoiceLock(Voice *voice) { open(voice); }

    VoiceLock(const VoiceLock &) = delete;
    VoiceLock &operator=(const VoiceLock &) = delete;

    /// Always true: Voice::mutex() creates the mutex on demand. Kept so a caller can assert that.
    bool owns_lock() const { return held.owns_lock(); }

private:
    void open(Voice *voice) {
        if (!voice)
            return;
        owner = voice->mutex();
        if (owner)
            held = std::unique_lock<std::mutex>(*owner);
    }

    std::shared_ptr<std::mutex> owner; ///< Declared first: must outlive `held`.
    std::unique_lock<std::mutex> held;
};

struct System;

struct Rack : public MempoolObject {
    System *system;
    VoiceDefinition *vdef;

    int32_t channels_per_voice;
    int32_t max_patches_per_input;
    int32_t patches_per_output;

    // Both of these stay inside the guest-allocated Rack, for the same reason and with the same
    // caveat as Voice::inputs: guest parameter writes go to mempool blocks allocated after the rack
    // header, so they do not land here in practice, but nothing in the format enforces that, and a
    // title pointing a SceNgsBufferInfo back at its own header would corrupt them. They were kept
    // because no title in this work was observed overwriting them, not because they are proven safe.
    // `modules` is the more sensitive of the two: it owns unique_ptrs, so a corrupted copy is a
    // corrupted pointer. Moving either host-side would ripple through init_rack, release_rack and
    // every place that iterates a rack's modules, which is more than this PR should do without a
    // failing case to point at.
    std::vector<Ptr<Voice>> voices;
    std::vector<std::unique_ptr<Module>> modules;

    using PatchTable = std::array<std::vector<Ptr<Patch>>, MAX_OUTPUT_PORT>;

    // [vita3k-ngs] Per-voice patch routing tables live host-side, keyed by the voice's host address.
    // Both Rack and Voice sit in guest memory, so these cannot be members there. Entries are
    // released by Voice::release_host_state(), so no separate drop function is needed.
    PatchTable &patch_table_for(const Ptr<Voice> voice, const MemState &mem);
    PatchTable *find_patch_table(const Ptr<Voice> voice, const MemState &mem);

    /// Host-pointer forms, for callers that already hold the Voice and must not round-trip it.
    ///
    /// The tables are keyed by the host address of the Voice, recorded once when the rack is
    /// constructed. Recovering that address from a Ptr<Voice> means asking the memory system to map it
    /// back, which only agrees with the original when the address maps linearly -- with an external
    /// mapping that produced the pointer, the reverse lookup need not land on the value the entry was
    /// filed under, and the lookup then misses the voice's own routing table. A caller holding the
    /// Voice passes it directly instead, so registration and lookup use one key by construction.
    PatchTable &patch_table_for(const Voice *voice);
    PatchTable *find_patch_table(const Voice *voice);

    explicit Rack(System *mama, const Ptr<void> memspace, const uint32_t memspace_size);

    static uint32_t get_required_memspace_size(MemState &mem, SceNgsRackDescription *description);

    /**
     * @brief Whether this rack's guest object is still live.
     *
     * A rack can be released on its own, so a system-level gate does not cover it. Teardown clears
     * this before running the destructor; a waiter that acquires the scheduler mutex afterwards sees
     * false and abandons the call.
     */
    /**
     * @brief Reads this rack's liveness stamp and its owning system state, or false if not live.
     *
     * Same reasoning as Voice::acquire_owner: the owner comes out of the registry instead of from
     * rack->system, because reading that field is an unguarded access to guest-owned memory that
     * teardown can free between the liveness lookup and the read.
     *
     * A rack can be released on its own, so a system-level gate does not cover it. Teardown clears the
     * record before running the destructor; a waiter that acquires the scheduler mutex afterwards sees
     * the stamp gone or changed and abandons the call.
     */
    static bool acquire_owner(const Rack *self, uint32_t &generation,
        std::shared_ptr<SystemHostState> &owner);

    /// True when @p self is still live and carries @p generation.
    static bool still_live(const Rack *self, uint32_t generation);

    /// Records this rack as live, together with the system that owns it. Called from its constructor.
    static void register_live(const Rack *self);

    /// Clears the record. Called from teardown before the destructor runs.
    static void unregister_live(const Rack *self);
};

struct System : public MempoolObject {
    // [vita3k-ngs] `racks` and VoiceScheduler (which embeds recursive_mutex and
    // condition_variable_any) live host-side too -- see system_host_state() in ngs.cpp.
    int32_t max_voices;
    int32_t granularity;
    int32_t sample_rate;

    explicit System(const Ptr<void> memspace, const uint32_t memspace_size);
    static uint32_t get_required_memspace_size(SceNgsSystemInitParams *parameters);

    std::vector<Rack *> &racks();
    VoiceScheduler &voice_scheduler();

    /**
     * @brief Shared ownership of this system's host-side state.
     *
     * racks() and voice_scheduler() return references into an entry that System::release_host_state()
     * erases. A caller that holds only such a reference can have the whole SystemHostState -- and with
     * it the scheduler and its mutex -- destroyed underneath it.
     *
     * Holding this shared_ptr for the duration of a call keeps that state alive even if teardown runs
     * concurrently: erase() only drops the map's reference, and the object survives until the last
     * holder is done. Callers that take the scheduler mutex should take this first.
     */
    std::shared_ptr<SystemHostState> host_state();

    /**
     * @brief Creates this system's host state if it does not exist yet, and returns it.
     *
     * Separate from host_state() on purpose: initialisation legitimately has to create the state,
     * while a caller that is merely using an existing system must never resurrect the state of one
     * that has already been released. That distinction is what makes host_state() safe to use as a
     * liveness check.
     */
    std::shared_ptr<SystemHostState> ensure_host_state();

    /// Drop the host-side state owned by this system (its rack list and scheduler).
    void release_host_state();
};

bool deliver_data(const MemState &mem, const std::vector<Voice *> &voice_queue, Voice *source, const uint8_t output_port,
    const VoiceProduct &data_to_deliver);

/**
 * @brief Remembers both ends of a patch's routing, and the system that owns them.
 *
 * Called from Voice::patch() while the patch and both voices are certainly valid. It exists so the
 * patch exports -- which receive nothing but a patch handle -- can resolve owners and re-validate
 * liveness without reading patch->source / patch->dest, guest fields that may already have been freed
 * with their racks.
 *
 * Both ends are recorded because a patch dies with either rack: the destination can be released on its
 * own while the source lives on, and a check that only covered the source would happily read a
 * destination that is gone.
 */
void register_patch_owner(const void *patch, const Voice *source, uint32_t source_generation,
    const Voice *dest, uint32_t dest_generation, int32_t output_index, int32_t output_sub_index,
    std::shared_ptr<SystemHostState> owner);

/**
 * @brief Looks up everything recorded for a patch; touches no guest memory.
 *
 * The voice pointers come back so callers never have to walk ngs::systems to find them. That walk had
 * no global lock of its own: release_system() erases from the vector under the released system's own
 * scheduler mutex, which a caller holding a different system's mutex does not exclude.
 *
 * @return false when the patch has no record. Teardown erases the record from
 *         Voice::release_host_state() as part of destroying the patch, so a miss means the patch is
 *         gone -- not merely unrouted.
 */
bool acquire_patch_owner(const void *patch, const Voice *&source, uint32_t &source_generation,
    const Voice *&dest, uint32_t &dest_generation, std::shared_ptr<SystemHostState> &owner);

/// Drops a patch's owner record. Called from teardown alongside the patch table.
void forget_patch_owner(const void *patch);

bool init_system(State &ngs, const MemState &mem, SceNgsSystemInitParams *parameters, Ptr<void> memspace, const uint32_t memspace_size);
void release_system(State &ngs, const MemState &mem, System *system,
    const std::shared_ptr<SystemHostState> &host_state);
bool init_rack(State &ngs, const MemState &mem, System *system, SceNgsBufferInfo *init_info, const SceNgsRackDescription *description);
void release_rack(State &ngs, const MemState &mem, System *system, Rack *rack);

void voice_definition_init(State &ngs, MemState &mem);
Ptr<VoiceDefinition> get_voice_definition(State &ngs, MemState &mem, ngs::BussType type);
void apply_voice_definition(VoiceDefinition *definition, std::vector<std::unique_ptr<ngs::Module>> &mods);
uint32_t get_voice_definition_size(VoiceDefinition *definition);
} // namespace ngs
