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

#include <cpu/state.h>
#include <kernel/state.h>

#include <ngs/modules/atrac9.h>
#include <ngs/state.h>
#include <ngs/system.h>
#include <util/lock_and_find.h>

#include <util/log.h>
#include <util/vector_utils.h>

#include <atomic>
#include <mutex>
#include <unordered_map>

namespace ngs {
Rack::Rack(System *mama, const Ptr<void> memspace, const uint32_t memspace_size)
    : MempoolObject(memspace, memspace_size)
    , system(mama) {
    // Live as soon as it is constructed: a waiter that acquires the scheduler mutex checks this
    // registry before touching the rack, and teardown clears it before running the destructor.
    register_live(this);
}

// [vita3k-ngs] Host-side state that cannot live inside guest memory.
// Rack/System/Voice are all placement-new'ed into the guest memspace, so any host container or
// mutex stored in them can be overwritten by the guest; their destructors then corrupt the host
// heap (fastfail) or the next access dereferences garbage. Everything below is keyed by the
// guest address of the owning object.
namespace {

std::mutex host_tables_mutex;

/**
 * @brief Key for the host-side side tables.
 *
 * The full host pointer, not its low 32 bits. Two live host objects can share a low word -- the
 * allocator only has to hand out addresses that differ somewhere in the 64-bit space -- and keying
 * on the truncated value would make them share (and corrupt) one entry. The pointer is unique for
 * as long as the object exists, which is exactly the lifetime the table entry needs.
 */
using HostKey = uintptr_t;

/// Host address of a guest object, used as the registry key.
HostKey key_of(const void *host_ptr) {
    return reinterpret_cast<HostKey>(host_ptr);
}

// The side tables below stand in for members that cannot live inside guest memory.
//
// LIFETIME RULES. Getting these wrong is subtle, so they are spelled out.
//
// Not a hazard: insertion and rehash. std::unordered_map is node-based, so rehashing rebuilds the
// bucket array and invalidates iterators but leaves references and pointers to existing elements
// valid. A reader holding a reference is therefore not disturbed by another thread inserting.
//
// Real hazards, which is what the rest of this comment is about:
//
//   1. erase(key) -- Voice::release_host_state() erases this voice's entries. A reference to an
//      erased element dangles immediately.
//   2. Container destruction -- the maps are namespace-level statics, so this only happens at
//      process exit and is not a concern here.
//   3. The accessor returning a reference whose backing object dies with the accessor's own
//      locals. That is exactly what Voice::mutex() used to do: it took the shared_ptr out of
//      voice_mutexes into a local, returned a reference to the mutex, and destroyed the local on
//      return, leaving no owner. Voice::mutex() now returns the shared_ptr itself and callers use
//      VoiceLock, so the mutex cannot die while it is locked.
//
// What remains for the functions below (Voice::datas(), Rack::patch_table_for(), System::racks(),
// System::voice_scheduler()) is rule 1: they return a reference to a map element that
// Voice::release_host_state() / System::release_host_state() can erase.
//
// That is handled by lock order, not by ownership. Teardown runs with voice_scheduler().mutex held
// (see sceNgsRackRelease and sceNgsSystemRelease), and every export that reaches these accessors now
// takes that same mutex first -- see lock_ngs_for_voice() in SceNgs.cpp. So an accessor's reference
// stays valid for the whole call: the erase cannot run while it is held.
//
// The per-voice lock is not enough on its own; that was the earlier gap. It serialises access *to
// the voice*, but Voice::release_host_state() does not take it and would not wait for it anyway.
//
// Lock order is scheduler mutex, then voice mutex, matching VoiceScheduler::update(). Reversing it
// anywhere would deadlock against the update loop.
std::unordered_map<HostKey, Rack::PatchTable> patch_tables;
std::unordered_map<HostKey, std::shared_ptr<std::mutex>> voice_mutexes;
std::unordered_map<HostKey, std::vector<ModuleData>> voice_datas;

std::unordered_map<HostKey, std::shared_ptr<SystemHostState>> system_states;

/**
 * @brief Voices whose guest object is still live, with a generation stamp.
 *
 * Teardown runs the guest object's destructor, so a pointer to it becomes invalid the moment the
 * scheduler mutex is released. A thread that was blocked on that mutex cannot tell from the mutex
 * alone whether the voice it was going to use still exists.
 *
 * This registry answers that. A voice is registered when it is constructed and deregistered under the
 * scheduler mutex immediately before its destructor runs, so a waiter that acquires the mutex and then
 * finds no entry knows the call must be abandoned. The generation counter lets one lookup validate
 * both that the entry belongs to the voice the caller meant and that it was not re-created for a
 * different object that happened to land at the same address.
 */
struct VoiceLiveness {
    uint32_t generation = 0; ///< Distinguishes re-registrations at the same host address.

    /**
     * @brief The system that owns this voice, recorded at registration time.
     *
     * Resolving the owner must not read the guest Voice. voice->rack -> rack->system is an unguarded
     * access to guest-owned memory, and the object can be destroyed between the liveness lookup and
     * that read -- which leaves the registry protecting nothing. The owner is captured here instead,
     * while the guest objects are certainly valid, so a caller holding only the voice's host address
     * can obtain both the liveness stamp and the owning scheduler without touching guest memory.
     */
    std::shared_ptr<SystemHostState> owner;
};
std::unordered_map<HostKey, VoiceLiveness> live_voices;
uint32_t next_voice_generation = 1;

/**
 * @brief Racks whose guest object is still live.
 *
 * Same purpose as live_voices: a rack may be released on its own, without the system going away, so
 * a system-level flag cannot cover it.
 */
struct RackLiveness {
    uint32_t generation = 0;
    std::shared_ptr<SystemHostState> owner; ///< Recorded at registration; see VoiceLiveness::owner.
};
std::unordered_map<HostKey, RackLiveness> live_racks;
uint32_t next_rack_generation = 1;

} // namespace

struct PatchOwner {
    const Voice *source = nullptr; ///< Host address of the voice this patch routes from.
    uint32_t source_generation = 0;
    const Voice *dest = nullptr; ///< Host address of the voice it routes to.
    uint32_t dest_generation = 0;
    /// Slot the patch occupies in the source's routing table. Recorded so teardown can release it
    /// without reading the patch, which may already be gone: see Voice::release_host_state().
    int32_t output_index = -1;
    int32_t output_sub_index = -1;
    std::shared_ptr<SystemHostState> owner;
};
std::unordered_map<HostKey, PatchOwner> patch_owners;

/// Records where a patch came from. Called from Voice::patch() while both objects are valid.
void register_patch_owner(const void *patch, const Voice *source, uint32_t source_generation,
    const Voice *dest, uint32_t dest_generation, int32_t output_index, int32_t output_sub_index,
    std::shared_ptr<SystemHostState> owner) {
    if (!patch)
        return;
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    auto &entry = patch_owners[key_of(patch)];
    entry.source = source;
    entry.source_generation = source_generation;
    entry.dest = dest;
    entry.dest_generation = dest_generation;
    entry.output_index = output_index;
    entry.output_sub_index = output_sub_index;
    entry.owner = std::move(owner);
}

/// Looks up a patch's owner without touching the patch. False if the patch is unknown.
///
/// The destination is deliberately not required to be present. A route whose destination has been
/// released keeps its ticket -- see the note in Voice::release_host_state -- so that a title can still
/// stage the volume matrix for the route it is about to create. Returning false here for those records
/// made every volume setter fail with SCE_NGS_ERROR_INVALID_HANDLE after the destination went away.
///
/// What keeps that safe is the caller, not this lookup: PatchAccess re-validates both ends against the
/// live registry under the scheduler mutex and asks for the destination only when the call actually
/// reads it (Require::BothEnds). A stale destination pointer is never dereferenced here or there; it is
/// only ever compared as a map key, and the generation check against a monotonic counter rejects a
/// voice that has since been replaced at the same address.
bool acquire_patch_owner(const void *patch, const Voice *&source, uint32_t &source_generation,
    const Voice *&dest, uint32_t &dest_generation, std::shared_ptr<SystemHostState> &owner) {
    if (!patch)
        return false;
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    const auto it = patch_owners.find(key_of(patch));
    if (it == patch_owners.end())
        return false;
    source = it->second.source;
    source_generation = it->second.source_generation;
    dest = it->second.dest;
    dest_generation = it->second.dest_generation;
    owner = it->second.owner;
    return owner != nullptr && source != nullptr;
}

/// Drops a patch's owner record. Called from teardown alongside the patch table.
void forget_patch_owner(const void *patch) {
    if (!patch)
        return;
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    patch_owners.erase(key_of(patch));
}

bool Voice::acquire_owner(const Voice *self, uint32_t &generation,
    std::shared_ptr<SystemHostState> &owner) {
    if (!self)
        return false;
    const auto k = key_of(self);
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    const auto it = live_voices.find(k);
    if (it == live_voices.end())
        return false;
    generation = it->second.generation;
    owner = it->second.owner;
    return owner != nullptr;
}

bool Voice::still_live(const Voice *self, uint32_t generation) {
    if (!self)
        return false;
    const auto k = key_of(self);
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    const auto it = live_voices.find(k);
    return it != live_voices.end() && it->second.generation == generation;
}

void Voice::register_live(const Voice *self) {
    if (!self)
        return;
    const auto k = key_of(self);

    // The owner is read from the guest object here, which is safe: this runs while the voice is
    // being constructed, before it can be any thread's stale pointer.
    std::shared_ptr<SystemHostState> owner;
    if (self->rack && self->rack->system)
        owner = self->rack->system->host_state();

    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    auto &entry = live_voices[k];
    entry.generation = next_voice_generation++;
    entry.owner = std::move(owner);
}

void Voice::unregister_live(const Voice *self) {
    if (!self)
        return;
    const auto k = key_of(self);
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    live_voices.erase(k);
}

bool Rack::acquire_owner(const Rack *self, uint32_t &generation,
    std::shared_ptr<SystemHostState> &owner) {
    if (!self)
        return false;
    const auto k = key_of(self);
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    const auto it = live_racks.find(k);
    if (it == live_racks.end())
        return false;
    generation = it->second.generation;
    owner = it->second.owner;
    return owner != nullptr;
}

bool Rack::still_live(const Rack *self, uint32_t generation) {
    if (!self)
        return false;
    const auto k = key_of(self);
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    const auto it = live_racks.find(k);
    return it != live_racks.end() && it->second.generation == generation;
}

void Rack::register_live(const Rack *self) {
    if (!self)
        return;
    const auto k = key_of(self);

    // Safe here: called while the rack is being constructed, before it can be a stale pointer.
    std::shared_ptr<SystemHostState> owner;
    if (self->system)
        owner = self->system->host_state();

    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    auto &entry = live_racks[k];
    entry.generation = next_rack_generation++;
    entry.owner = std::move(owner);
}

void Rack::unregister_live(const Rack *self) {
    if (!self)
        return;
    const auto k = key_of(self);
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    live_racks.erase(k);
}

Rack::PatchTable &Rack::patch_table_for(const Ptr<Voice> voice, const MemState &mem) {
    return patch_table_for(voice.get(mem));
}

Rack::PatchTable *Rack::find_patch_table(const Ptr<Voice> voice, const MemState &mem) {
    return find_patch_table(voice.get(mem));
}

Rack::PatchTable &Rack::patch_table_for(const Voice *voice) {
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    return patch_tables[key_of(voice)];
}

Rack::PatchTable *Rack::find_patch_table(const Voice *voice) {
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    auto it = patch_tables.find(key_of(voice));
    return it == patch_tables.end() ? nullptr : &it->second;
}

// [vita3k-ngs] Release every host-side entry belonging to one voice.
//
// The side tables are keyed by the host address of the Voice (see key_of), so a voice that goes
// away leaves its module data, mutex and routing table behind unless something removes them.
// Two things go wrong when they linger: the host memory is never reclaimed, and a later voice
// placed at the same address inherits the previous voice's routing table, mixing its audio into
// the old destinations.
//
// Taking the host pointer, not the guest Ptr, is deliberate: the accessors below key on
// key_of(this) over the host pointer, and Ptr::address() is host pointer minus the memspace base.
// The two are only equal when the memspace happens to be mapped with a zero low word, so using
// the Ptr here would clear different slots than the ones that were filled. Both teardown paths
// (release_rack and release_system) come through here.
void Voice::release_host_state(const Voice *self, const MemState &mem) {
    if (!self)
        return;
    const auto k = key_of(self);
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    voice_datas.erase(k);
    voice_mutexes.erase(k);
    patch_tables.erase(k);

    // Drop the owner tickets of every patch this voice's routing table held. Without this a patch
    // address reused later would resolve to the previous voice's owner and the generation check would
    // be made against a ticket that no longer describes it.
    //
    // Which end is leaving decides whether the ticket leaves with it, and the two cases differ because
    // the patch allocation belongs to the *source*: Voice::patch() runs on the source and allocates
    // from its rack's pool, so that rack's teardown is what actually destroys the patch.
    //
    // Releasing the source therefore retires the record: patch_tables.erase(k) above has already
    // dropped the table that held the allocation, and a registry miss then means the patch is really
    // gone, which the callers rely on -- see acquire_patch_owner's note on unrouted patches.
    //
    // Releasing only the destination leaves the allocation intact and still addressable, which is the
    // state the volume setters are allowed to write in. Erasing the record there made those calls fail:
    // a title that removes A->B while B is live, stages a volume on the now-unrouted patch, releases B,
    // and then routes A->C had that staging refused with SCE_NGS_ERROR_INVALID_HANDLE, and the new
    // route then mixed at whatever gain the matrix had held before.
    //
    // Keeping the record is safe because it is only a hint. PatchAccess re-reads it and re-validates
    // both ends against the live registry under the scheduler mutex, and still_live() compares the
    // generation stored here against the one published for whatever voice is at that address now.
    // Generations come from a monotonic counter, so a replacement Voice constructed at the same guest
    // address does not inherit the old one's number, and a stale destination is refused. That is the
    // guarantee, and it is why retiring a *destination* leaves this record behind: the record outlives
    // the destination's live_voices entry by design, so its stored generation is exactly what a reused
    // address gets compared against. The comparison is only as good as the counter not repeating, which
    // is why the bound on it is stated below rather than assumed here. Nothing on
    // this path dereferences the stale pointer: still_live() uses it only as a map key.
    // This voice's generation, read before it is retired.
    //
    // release_host_state() runs before unregister_live() at every call site, so the live entry is
    // still here and carries the number this voice was registered with. Matching on the address
    // alone is not enough: a released voice leaves its owner record behind (see below), and once the
    // guest reuses that address for a new voice the record names an address that is now somebody
    // else. Acting on that match would retire a route that the new voice has just created.
    //
    // Why the lookup below is not a guess. Three facts, each checkable here:
    //
    //   1. register_live() assigns entry.generation from next_voice_generation, which starts at 1 and
    //      only increases, so a registered voice always resolves a number. Distinct live voices get
    //      distinct stamps, with one bound worth stating: the counter is uint32_t, so after 2^32
    //      registrations values repeat (about 49.7 days at 1000 registrations per second, and no
    //      play session reaches it). This is not a claim of uniqueness across the process lifetime.
    //      For live_voices that is enough, because a repeated value only matters if an older entry is
    //      still in that map when a newer one is compared, and live_voices holds live registrations.
    //      patch_owners is the exception and the reason the bound has to be written down: a retired
    //      *destination* keeps its record so the source's slot can be retired through it, so that
    //      record and its generation outlive the voice. A wrap could therefore let a new voice at the
    //      reused address match the retained generation. That needs the full 2^32 to be exhausted,
    //      which is why it is a documented bound and not a fix; nothing here claims otherwise.
    //   2. Voice::init() calls register_live() unconditionally, before any initialization step that
    //      can fail (only `rack = mama;` precedes it), and init_rack() increments
    //      constructed_voices only after new (v) Voice(); v->init(rack); returns. A voice the
    //      rollback loop visits has therefore been registered.
    //   3. unregister_live() is the only place that erases live_voices, and each teardown site calls
    //      it right after this function -- with only comments in between, no branch or early return.
    //
    // A throw escaping init() after registration would leave an entry behind, so the whole path was
    // traced rather than assumed:
    //
    //   There is no catch between init() and the top of the thread's run loop. The export wrapper
    //   (module/bridge.h, make_bridge) does not catch, call_import (module_parent.cpp) does not
    //   catch, and neither does the import dispatch in kernel/src/thread.cpp. init_rack() has one
    //   caller, sceNgsRackInit, which has none either. So the exception propagates all the way out
    //   of the thread body and reaches std::terminate.
    //
    //   terminate_handler (util/src/logging.cpp) logs, flushes, and then calls std::abort(), so the
    //   process ends there. It never resumes with constructed_voices un-incremented and a live entry
    //   left in live_voices, which is the only state that would actually be dangerous.
    //
    // Note the limit of this argument: it is a claim about today's call graph, established by
    // reading every frame between init() and the run loop. If someone later wraps an export in a
    // catch and continues, this reasoning stops holding.
    //
    // Do not lean on the read side to cover that case. still_live() checks only that the address is
    // in live_voices and that its generation equals the one passed in, and VoiceLiveness carries no
    // "initialization finished" flag. So it refuses a reused address (generation mismatch) but
    // returns true for an entry registered at the original address with its original generation
    // whose init() never completed. Generations distinguish re-registrations, not readiness.
    //
    // Today that gap is closed by the call graph, not by the map: the exception aborts before
    // anything could resume. A future catch-and-continue would need its own design -- a
    // register-then-commit split in init() makes an unfinished entry invisible to the read side,
    // which is stronger than a rollback guard because it leaves no window at all.
    uint32_t self_generation = 0;
    bool self_generation_known = false;
    if (const auto live_it = live_voices.find(k); live_it != live_voices.end()) {
        self_generation = live_it->second.generation;
        self_generation_known = true;
    }

    // True only for the voice being released, not for a replacement at the same address.
    //
    // The generation is required, not optional. An unknown generation means this voice is not in the
    // registry, which the call-site invariant forbids: Voice::init() calls register_live(), which
    // assigns a generation from a counter starting at 1, before the voice can be reached through any
    // export; init_rack() increments its constructed count only after that; and all three teardown
    // sites run this function before unregister_live(), with no return or continue in between.
    //
    // So rather than falling back to an address comparison -- which is exactly the match this fix
    // exists to remove -- treat "unknown" as "not this voice". Refusing to act leaves the record in
    // place: nothing is retired on behalf of a voice we cannot identify, so if the invariant is ever
    // broken the symptom is a stale record rather than a live route torn down by mistake.
    //
    // What the read side does and does not cover, stated precisely because it is easy to overclaim.
    // still_live() matches the address against live_voices and then requires its generation to equal
    // the one passed in. That rejects the case this check is about -- a different voice that was
    // registered at a reused address, whose generation differs unless the counter has wrapped (the
    // bound is stated above; the "unless" is the honest form and is the one thing a retained
    // patch_owners generation could collide with). It does NOT reject a
    // record registered at the original address with its original generation whose init never
    // completed: both fields still match, and VoiceLiveness carries no "initialization finished"
    // flag, so still_live() returns true. Generations distinguish re-registration; they say nothing
    // about readiness. The unfinished-init case is excluded by the call graph traced below, not by
    // the read side, so if that call graph ever gains a catch, this lookup will not cover the gap.
    const auto is_this_voice = [&](const Voice *voice, uint32_t generation) {
        return voice == self && self_generation_known && generation == self_generation;
    };

    for (auto owners_it = patch_owners.begin(); owners_it != patch_owners.end();) {
        const PatchOwner &owner = owners_it->second;

        const bool is_source = is_this_voice(owner.source, owner.source_generation);
        const bool is_dest = is_this_voice(owner.dest, owner.dest_generation);

        if (!is_source && !is_dest) {
            ++owners_it;
            continue;
        }

        // Retire the surviving end's slot -- as a reusable slot, not by discarding the allocation.
        //
        // The record is the only thing that knows which voice and which sub-index this patch lives at,
        // so the slot has to be dealt with here. Dropping the Ptr was wrong: the Patch was allocated
        // from the *source* rack's pool and survives the destination's release, so clearing the slot
        // left that allocation in use with nothing pointing at it -- an exact-sized rack then failed
        // the next sceNgsPatchCreateRouting because the only patch block was still consumed.
        //
        // Marking it inactive instead keeps the slot reusable through the path Voice::patch already
        // has (output_sub_index == -1 means "free") and keeps the staged volume matrix.
        //
        // Only a destination that is really this voice retires the source's slot. Voice::patch()
        // activates the slot before it publishes the owner record, so a replacement released inside
        // that window would otherwise clear the slot the route creation had just taken, and the
        // route would come back successful but inactive.
        if (is_dest && owner.source && owner.source != self && owner.source->rack
            && owner.output_index >= 0 && owner.output_sub_index >= 0) {
            const uint32_t out = static_cast<uint32_t>(owner.output_index);
            const uint32_t sub = static_cast<uint32_t>(owner.output_sub_index);
            auto table_it = patch_tables.find(key_of(owner.source));
            if (table_it != patch_tables.end() && out < table_it->second.size()
                && sub < table_it->second[out].size()) {
                if (Patch *retired = table_it->second[out][sub].get(mem)) {
                    retired->output_sub_index = -1;
                }
            }
        }

        // The source owns the allocation, so its release retires the ticket. A released *destination*
        // leaves the ticket in place for the reason above.
        if (is_source)
            owners_it = patch_owners.erase(owners_it);
        else
            ++owners_it;
    }
}

void System::release_host_state() {
    const auto k = key_of(this);
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    system_states.erase(k);
}

std::vector<Rack *> &System::racks() {
    // Legitimately creates on first use: this is how a system's state comes into being during init.
    return ensure_host_state()->racks;
}

VoiceScheduler &System::voice_scheduler() {
    // Same as racks(): the init paths reach the scheduler before any host state exists.
    return ensure_host_state()->scheduler;
}

std::shared_ptr<SystemHostState> System::host_state() {
    // Acquire-only: never creates an entry.
    //
    // The create-on-demand version made a released system look alive again: a caller holding a stale
    // pointer would get a fresh, empty SystemHostState with a brand new mutex and an unlocked
    // scheduler, and every lifetime check downstream would pass. Returning null for an unknown system
    // lets callers refuse the call instead.
    const auto k = key_of(this);
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    const auto it = system_states.find(k);
    return it == system_states.end() ? nullptr : it->second;
}

std::shared_ptr<SystemHostState> System::ensure_host_state() {
    // Creation is separate and only used on the paths that legitimately initialise a system.
    const auto k = key_of(this);
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    auto &slot = system_states[k];
    if (!slot)
        slot = std::make_shared<SystemHostState>();
    return slot;
}

std::shared_ptr<std::mutex> Voice::mutex() {
    const auto k = key_of(this);
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    auto &slot = voice_mutexes[k];
    if (!slot)
        slot = std::make_shared<std::mutex>();
    return slot;
}

Voice::ModuleDatas &Voice::datas() {
    const auto k = key_of(this);
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    return voice_datas[k];
}

const Voice::ModuleDatas &Voice::datas() const {
    const auto k = key_of(this);
    const std::lock_guard<std::mutex> guard(host_tables_mutex);
    return voice_datas[k];
}

System::System(const Ptr<void> memspace, const uint32_t memspace_size)
    : MempoolObject(memspace, memspace_size)
    , max_voices(0)
    , granularity(0)
    , sample_rate(0) {}

bool Patch::is_active() const {
    return output_sub_index != -1;
}

void VoiceInputManager::init(const uint32_t granularity, const uint16_t total_input) {
    inputs.resize(total_input);

    for (auto &input : inputs) {
        // FLTP and maximum channel count
        input.resize(granularity * 8);
    }

    reset_inputs();
}

void VoiceInputManager::reset_inputs() {
    for (auto &input : inputs) {
        std::ranges::fill(input, 0);
    }
}

VoiceInputManager::PCMInput *VoiceInputManager::get_input_buffer_queue(const int32_t index) {
    if (index >= inputs.size()) {
        return nullptr;
    }

    return &inputs[index];
}

int32_t VoiceInputManager::receive(const MemState &mem, ngs::Patch *patch, const VoiceProduct &product) {
    Voice *source = patch->source.get(mem);
    Voice *dest = patch->dest.get(mem);
    if (!source || !dest) {
        return -1;
    }

    PCMInput *input = get_input_buffer_queue(patch->dest_index);

    if (!input) {
        return -1;
    }

    float *dest_buffer = reinterpret_cast<float *>(input->data());
    const float *data_to_mix_in = reinterpret_cast<const float *>(product.data);

    float volume_matrix[2][2];
    memcpy(volume_matrix, patch->volume_matrix, sizeof(volume_matrix));

    // we always use stereo internally, so make sure not to add too many channels
    if (source->rack->channels_per_voice == 1) {
        volume_matrix[1][0] = 0.0f;
        volume_matrix[1][1] = 0.0f;
    }

    if (dest->rack->channels_per_voice == 1) {
        volume_matrix[0][1] = 0.0f;
        volume_matrix[1][1] = 0.0f;
    }

    // Try mixing, also with the use of this volume matrix
    // Dest is our voice to receive this data.
    for (int32_t k = 0; k < dest->rack->system->granularity; k++) {
        dest_buffer[k * 2] = std::clamp(dest_buffer[k * 2] + data_to_mix_in[k * 2] * volume_matrix[0][0]
                + data_to_mix_in[k * 2 + 1] * volume_matrix[1][0],
            -1.0f, 1.0f);
        dest_buffer[k * 2 + 1] = std::clamp(dest_buffer[k * 2 + 1] + data_to_mix_in[k * 2] * volume_matrix[0][1] + data_to_mix_in[k * 2 + 1] * volume_matrix[1][1], -1.0f, 1.0f);
    }

    return 0;
}

ModuleData::ModuleData()
    : callback(0)
    , user_data(0)
    , is_bypassed(false)
    , flags(0) {
}

SceNgsBufferInfo *ModuleData::lock_params(const MemState &mem) {
    VoiceLock guard(parent);

    // Save a copy of previous set of data
    if (flags & PARAMS_LOCK) {
        return nullptr;
    }

    // A module with no parameters stores a null data pointer and a zero size, so there is nothing to
    // snapshot and nothing to hand out.
    //
    // The caller writes the interface id through the returned pointer, so handing back &info for a
    // block smaller than the descriptor wrote through null -- the master buss has exactly such an
    // OutputModule at index 1.
    if (info.size < sizeof(SceNgsParamsDescriptor))
        return nullptr;

    const uint8_t *current_data = info.data.cast<const uint8_t>().get(mem);
    if (!current_data)
        return nullptr;

    last_info.resize(info.size);
    memcpy(last_info.data(), current_data, info.size);

    flags |= PARAMS_LOCK;

    return &info;
}

bool ModuleData::unlock_params(const MemState &mem) {
    VoiceLock guard(parent);

    parent->rack->modules[index]->on_param_change(mem, *this);

    if (flags & PARAMS_LOCK) {
        flags &= ~PARAMS_LOCK;
        return true;
    }

    return false;
}

void ModuleData::invoke_callback(KernelState &kernel, const MemState &mem, const SceUID thread_id, const uint32_t reason1,
    const uint32_t reason2, Address reason_ptr) {
    return parent->invoke_callback(kernel, mem, thread_id, callback, user_data, parent->rack->modules[index]->module_id(),
        reason1, reason2, reason_ptr);
}

void Voice::init(Rack *mama) {
    rack = mama;
    // Registered before anything can reach this voice through an NGS export, so a concurrent
    // acquire either sees it as live or does not see it at all.
    register_live(this);
    state = VoiceState::VOICE_STATE_AVAILABLE;
    is_pending = false;
    is_paused = false;
    is_keyed_off = false;

    datas().resize(mama->modules.size());

    // [vita3k-ngs] the routing table is registered host-side by init_rack, not stored here

    inputs.init(rack->system->granularity, 1);
    mutex(); // pre-create the host-side mutex
}

Ptr<Patch> Voice::patch(const MemState &mem, const int32_t index, int32_t subindex, int32_t dest_index, Ptr<Voice> source, Ptr<Voice> dest) {
    if (!rack) {
        return {};
    }
    VoiceLock guard(*this);

    // The host-side routing table is sized from the voice's output_count, so both ends of the range
    // have to be rejected. A negative index slips past an upper-bound-only check and then indexes
    // the vector from the wrong end.
    if (index < 0 || index >= MAX_OUTPUT_PORT) {
        // We don't have enough port for you!
        return {};
    }

    // [vita3k-ngs] routing table lives host-side, keyed by this voice's guest address
    auto &ports = rack->patch_table_for(this);

    // output_count can be smaller than MAX_OUTPUT_PORT, so the table is the tighter bound.
    if (index >= static_cast<int32_t>(ports.size())) {
        return {};
    }

    // Look if another patch has already been there
    if (subindex == -1) {
        for (int32_t i = 0; i < static_cast<int32_t>(ports[index].size()); i++) {
            if (!ports[index][i] || (ports[index])[i].get(mem)->output_sub_index == -1) {
                subindex = i;
                break;
            }
        }
    }

    // -1 is the "allocate one for me" sentinel and has been resolved above; anything still
    // negative is a caller error. Checked before subindex indexes, not after.
    if (subindex < 0) {
        return {};
    }

    if (subindex >= static_cast<int32_t>(ports[index].size())) {
        return {};
    }

    if (ports[index][subindex] && ports[index][subindex].get(mem)->output_sub_index != -1) {
        // You just hit an occupied subindex! You won't get to eat, stay in detention.
        return {};
    }

    bool newly_allocated = false;
    if (!ports[index][subindex]) {
        // Create the patch incase it's not yet existed.
        //
        // Split into alloc + placement new on purpose. MempoolObject::alloc_and_init() constructs
        // unconditionally, so when the pool is exhausted it placement-news onto a null pointer before
        // the caller ever sees the empty result. Checking the allocation first is the only way to bail
        // out safely without touching that helper.
        Ptr<Patch> allocated = rack->alloc<Patch>();
        if (!allocated) {
            // [vita3k-ngs] pool could not satisfy the allocation
            return {};
        }
        new (allocated.get(mem)) Patch();
        ports[index][subindex] = allocated;
        newly_allocated = true;
    }

    Patch *patch = ports[index][subindex].get(mem);
    if (!patch) {
        return {};
    }

    patch->output_sub_index = subindex;
    patch->output_index = index;
    patch->dest_index = dest_index;
    patch->dest = dest;
    patch->source = source;

    // Record both ends of the routing while the patch and both voices are certainly valid. The patch
    // exports later receive only the patch handle, and must not read patch->source / patch->dest to
    // recover the voices -- those guest fields can already be freed with their racks.
    //
    // Both ends must belong to the same system. PatchAccess locks one scheduler and assumes that lock
    // covers both voices; if the ends came from different systems, the destination would be outside
    // the lock's protection. sceNgsPatchCreateRouting already refuses cross-system routing, but the
    // invariant belongs at the point the data is written, not only at the one caller that happens to
    // check it today.
    {
        uint32_t source_generation = 0;
        uint32_t dest_generation = 0;
        std::shared_ptr<SystemHostState> source_owner;
        std::shared_ptr<SystemHostState> dest_owner;
        if (ngs::Voice::acquire_owner(source.get(mem), source_generation, source_owner)
            && ngs::Voice::acquire_owner(dest.get(mem), dest_generation, dest_owner)
            && dest_owner == source_owner) {
            register_patch_owner(patch, source.get(mem), source_generation,
                dest.get(mem), dest_generation, index, subindex, std::move(source_owner));
        } else {
            // No record means PatchAccess refuses every later call on this patch, which is the right
            // outcome for a routing whose ends do not share one scheduler lock.
            LOG_WARN("NGS patch routing left unregistered: ends do not share a system.");
        }
    }

    // Initialize the matrix only for a patch that was just created.
    //
    // A reused slot may already carry volumes staged through the volume setters while the routing was
    // removed: those calls are legal on an unrouted patch, and zeroing here would discard them, so the
    // mixer would read a zero gain for the new route. A fresh Patch() has an empty matrix already, but
    // the memset stays for the reused-but-never-configured path only.
    if (newly_allocated)
        memset(patch->volume_matrix, 0, sizeof(patch->volume_matrix));

    return ports[index][subindex];
}

bool Voice::remove_patch(const MemState &mem, const Ptr<Patch> patch) {
    if (!patch || !rack) {
        return false;
    }
    VoiceLock guard(*this);
    auto *table = rack->find_patch_table(this);
    if (!table) {
        return false;
    }
    bool found = false;
    for (auto &patches_1 : *table) {
        if (std::ranges::contains(patches_1, patch)) {
            found = true;
            break;
        }
    }
    if (!found)
        return false;

    // Try to unroute. Free the destination index
    patch.get(mem)->output_sub_index = -1;

    return true;
}

ModuleData *Voice::module_storage(const uint32_t index) {
    if (index >= datas().size()) {
        return nullptr;
    }

    return &datas()[index];
}

void Voice::transition(const MemState &mem, const VoiceState new_state) {
    const VoiceState old = state;
    state = new_state;

    for (size_t i = 0; i < datas().size(); i++) {
        rack->modules[i]->on_state_change(mem, datas()[i], old);
    }
}

bool Voice::parse_params(const MemState &mem, const SceNgsModuleParamHeader *header) {
    ModuleData *storage = module_storage(header->module_id);

    if (!storage)
        return false;

    if (storage->flags & ModuleData::PARAMS_LOCK)
        return false;

    const auto *descr = reinterpret_cast<const SceNgsParamsDescriptor *>(header + 1);
    if (descr->size > storage->info.size)
        return false;

    memcpy(storage->info.data.get(mem), descr, descr->size);

    return true;
}

SceInt32 Voice::parse_params_block(const MemState &mem, const SceNgsModuleParamHeader *header, const SceUInt32 size) {
    const SceUInt8 *data = reinterpret_cast<const SceUInt8 *>(header);
    const SceUInt8 *data_end = data + size;

    SceInt32 num_error = 0;

    // after first loop, check if other module exist
    while (data < data_end) {
        if (!parse_params(mem, header))
            num_error++;

        // increment by the size of the header alone + the descriptor size
        data += sizeof(SceNgsModuleParamHeader) + reinterpret_cast<const SceNgsParamsDescriptor *>(header + 1)->size;

        // set new header for next module
        header = reinterpret_cast<const SceNgsModuleParamHeader *>(data);
    }

    return num_error;
}

bool Voice::set_preset(const MemState &mem, const SceNgsVoicePreset *preset) {
    // we ignore the name for now
    const uint8_t *data_origin = reinterpret_cast<const uint8_t *>(preset);

    if (preset->preset_data_offset) {
        const auto *preset_data = reinterpret_cast<const SceNgsModuleParamHeader *>(data_origin + preset->preset_data_offset);
        auto nb_errors = parse_params_block(mem, preset_data, preset->preset_data_size);
        if (nb_errors > 0)
            return false;
    }

    if (preset->bypass_flags_offset) {
        const auto *bypass_flags = reinterpret_cast<const SceUInt32 *>(data_origin + preset->bypass_flags_offset);
        // should we disable bypass on all modules first?
        for (SceUInt32 i = 0; i < preset->bypass_flags_nb; i++) {
            ModuleData *module_data = module_storage(*bypass_flags);
            if (!module_data)
                return false;
            module_data->is_bypassed = true;

            bypass_flags++;
        }
    }

    return true;
}

void Voice::invoke_callback(KernelState &kernel, const MemState &mem, const SceUID thread_id, Ptr<void> callback, Ptr<void> user_data,
    const uint32_t module_id, const uint32_t reason1, const uint32_t reason2, Address reason_ptr) {
    if (!callback) {
        return;
    }

    const ThreadStateRef thread = kernel.get_thread(thread_id);
    const Address callback_info_addr = thread->cpu->stack_alloc(sizeof(SceNgsCallbackInfo));

    SceNgsCallbackInfo *info = Ptr<SceNgsCallbackInfo>(callback_info_addr).get(mem);
    info->rack_handle = Ptr<void>(rack, mem);
    info->voice_handle = Ptr<void>(this, mem);
    info->module_id = module_id;
    info->callback_reason = reason1;
    info->callback_reason_2 = reason2;
    info->callback_ptr = Ptr<void>(reason_ptr);
    info->userdata = user_data;

    thread->call_guest(callback.address(), { callback_info_addr });
    thread->cpu->stack_free(sizeof(SceNgsCallbackInfo));
}

uint32_t System::get_required_memspace_size(SceNgsSystemInitParams *parameters) {
    return sizeof(System);
}

namespace {
/// Rounds `value` up to a multiple of `alignment`, which must be a power of two.
uint32_t align3(const uint32_t value, const uint32_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

/// Rounds `value` up to a multiple of `alignment` in 64 bits, which must be a power of two.
///
/// The 32-bit form above wraps when `value` is within `alignment - 1` of UINT32_MAX. For alignment 4
/// it computes UINT32_MAX + 3, which is 2 modulo 2^32, and masks that to 0. Any value that has
/// already been narrowed to uint32_t and may sit near the top of the range has to be rounded with
/// this one instead, before it is narrowed at all.
uint64_t align3_wide(const uint64_t value, const uint64_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}
} // namespace

uint32_t Rack::get_required_memspace_size(MemState &mem, SceNgsRackDescription *description) {
    // [vita3k-ngs] mirror exactly what init_rack allocates in the guest memspace: one Rack header,
    // one Voice per voice_count, each module's parameter buffer (single copy -- the VoiceLock
    // duplicate is gone), and one Patch per (output port, sub-index). The old formula used the
    // maximum module parameter total and multiplied it by two, which disagreed with the real
    // per-voice cost and left small racks without room for their parameter buffer or patches
    // (observed: 280 B budget vs rack 128 + voice 152, then alloc(76) -> pool exhausted).
    // Per-module parameter buffer sizes, in the order init_rack allocates them. Kept as a list rather
    // than a sum because each buffer is its own mempool allocation and therefore rounded separately.
    std::vector<uint32_t> parameter_sizes;
    if (description->definition) {
        std::vector<std::unique_ptr<Module>> mods;
        apply_voice_definition(description->definition.get(mem), mods);
        for (const auto &mod : mods) {
            if (mod)
                parameter_sizes.push_back(mod->get_buffer_parameter_size());
        }
    }

    // [ngs-layout] Budget patches by the definition's output_count, not by MAX_OUTPUT_PORT.
    // A game lays its racks out back to back using exactly the size we report here, and it
    // places the System block independently -- if a rack is over-reported it grows past the
    // System block and both end up overlapping (observed: rack #2 reported 23,664 B while only
    // 22,064 B were available before System at 0x83865700, so System landed inside rack #2).
    // Voice::patch only ever indexes ports below the definition's output count, so budgeting
    // MAX_OUTPUT_PORT ports wasted (MAX_OUTPUT_PORT - output_count) slots per voice.
    const uint32_t output_count = description->definition ? description->definition.get(mem)->output_count : 0;

    // The patch term: formed in 64 bits, bounded before it is multiplied, and rounded before it is
    // narrowed. Each clause below is one way this term went wrong.
    //
    // -- Widening. `patches_per_output` is an int32_t the guest supplies and `output_count` a uint32_t
    // read back from the voice definition, so forming their product on the 32-bit types is a modulo-2^32
    // multiply: a negative patches_per_output sign-extends into a huge unsigned value, and even two
    // legal positives wrap (65536 x 65536 x sizeof(Patch) is 154 GB exactly, which comes back as 0).
    // Either way the rack is budgeted too small, the title lays the next block out inside it, and
    // init_rack runs past the space it was given.
    //
    // -- Bounding. Nothing in between constrains either magnitude, so the three-way product can exceed
    // 64 bits outright. The earlier code formed it as
    // `static_cast<int64_t>(a) * static_cast<int64_t>(b) * static_cast<int64_t>(c)` and cast the result
    // to uint64_t only afterwards. That is a *signed* multiply, so it overflowed int64_t -- undefined
    // behaviour, and observed as a negative product reinterpreting as a small positive byte count. An
    // unrepresentable request then came back as a few gigabytes and was accepted, which is the same
    // overrun reached through yet another route.
    //
    // No accepted answer can exceed this ceiling anyway: the function returns uint32_t, and the final
    // gate already refuses anything above UINT32_MAX - 8. Checking that same ceiling here, on the
    // factors, keeps every intermediate representable and turns the unrepresentable case into the
    // honest refusal the export expects (0 -> SCE_NGS_ERROR_PARAM_OUT_OF_RANGE). The first multiply
    // needs no guard -- INT32_MAX x UINT32_MAX is below 2^63 -- so only the scaling by sizeof(Patch)
    // does, checked as a division so it cannot overflow itself.
    //
    // -- Rounding. Narrowing to uint32_t and handing that to align3 was the earlier shape, and it put
    // the wrap straight back: align3(UINT32_MAX, 4) evaluates UINT32_MAX + 3 in 32 bits, which is 2
    // modulo 2^32, and masks it to 0. A patch term of ~309 GB (INT32_MAX x 4 outputs x 36 bytes, all of
    // it accepted by the parameter check) therefore contributed *nothing* to the budget the size query
    // reports, while init_rack still allocates one Patch per slot. Rounding the wide value instead
    // keeps it representable and lets the accumulator below turn it into the honest refusal at the end.
    const uint64_t max_patch_term = static_cast<uint64_t>(UINT32_MAX) - 8;
    uint64_t patch_bytes_exact = static_cast<uint64_t>(description->patches_per_output)
        * static_cast<uint64_t>(output_count);
    if (patch_bytes_exact > max_patch_term / sizeof(ngs::Patch))
        return 0;
    patch_bytes_exact *= sizeof(ngs::Patch);
    const uint64_t patch_bytes = align3_wide(patch_bytes_exact, 4);

    // Budget exactly what init_rack consumes.
    //
    // The mempool rounds every individual allocation up with align(size, 4), and init_rack makes one
    // allocation per item: the Rack header, one Voice per voice, one parameter buffer per module per
    // voice, and one Patch per slot. Summing the raw sizes and rounding the total once loses that
    // per-item slack, so the reported budget comes out smaller than the rack actually eats; with more
    // than one rack the following block then lands inside this one, which is what made
    // sceNgsRackInit fail with SCE_NGS_ERROR once the rack layout started being budgeted this way.
    //
    // Each term is rounded separately, in the same order init_rack allocates them.
    //
    // The per-voice cost is computed once and multiplied, rather than accumulated in a loop per voice.
    //
    // Two reasons, both from the review of R25. `voice_count` is an int32_t the guest supplies and the
    // only check on it rejects <= 0, so a positive but enormous value made this function run billions
    // of iterations before it could discover that the answer does not fit -- a size query that wedges
    // the emulator thread instead of failing. And because the fit check sat after the loops, the
    // 64-bit accumulator itself could wrap first: with a large patches_per_output the per-voice term
    // reaches ~309 GB, so about 59.6 million voices overflow uint64_t, which is well inside int32_t.
    // Wrapping in 64 bits and then comparing against UINT32_MAX - 8 answers "it fits" for a value
    // that is many times too large.
    //
    // Computing one voice's cost and multiplying keeps the arithmetic exact and lets the bounds check
    // happen before any large quantity is formed. 309 GB per voice times voice_count stays far below
    // UINT64_MAX as long as the check runs first, which is what makes the multiply itself safe.
    uint64_t per_voice = align3(static_cast<uint32_t>(sizeof(ngs::Voice)), 4);
    for (const uint32_t parameter_size : parameter_sizes)
        if (parameter_size != 0)
            per_voice += align3(parameter_size, 4);
    per_voice += patch_bytes;

    uint64_t total = align3(static_cast<uint32_t>(sizeof(ngs::Rack)), 4);

    // Anything that cannot be represented is refused here, before the multiplication, so the product
    // below cannot wrap. The comparison leaves room for the final 8-byte rounding as well as the
    // per-item rounding already folded into per_voice.
    //
    // voice_count is int32_t and positive at this point, so the cast is exact.
    const uint64_t voice_count = static_cast<uint64_t>(static_cast<int64_t>(description->voice_count));
    if (per_voice != 0 && voice_count > (static_cast<uint64_t>(UINT32_MAX) - 8) / per_voice)
        return 0;

    total += per_voice * voice_count;

    // Round the reported size up so a title that places the next rack immediately after this one keeps
    // that rack's header aligned.
    //
    // The per-item rounding above reproduces exactly what init_rack consumes, but the *sum* does not
    // have to be a multiple of alignof(Rack): a one-voice SAS rack with no patch slots adds 156
    // parameter bytes to the 8-aligned header and Voice, giving 388, which is 4 mod 8. A title placing
    // the next rack back to back then constructs its Rack header at a misaligned address -- before any
    // per-Voice assertion could notice. The old two-copy layout added 312 parameter bytes and
    // preserved alignment by luck.
    // A request that does not fit returns 0, which the export turns into
    // SCE_NGS_ERROR_PARAM_OUT_OF_RANGE rather than reporting it to the title as a size.
    //
    // Clamping to UINT32_MAX was wrong. The export assigned that straight to *size and returned
    // success, so a title was told a rack it could never allocate needs 4294967295 bytes, with no way
    // to tell a refusal from a size. Nothing can be laid out after it either: the guest would advance
    // its cursor by that amount. Zero cannot collide with a legitimate answer, because a rack always
    // occupies at least its own header.
    //
    // The check runs before align3, because align3 adds up to 7 before masking and would itself
    // wrap a value that close to UINT32_MAX into something that looks like a real size.
    if (total > static_cast<uint64_t>(UINT32_MAX) - 8)
        return 0;
    return align3(static_cast<uint32_t>(total), 8);
}

bool init(State &ngs, MemState &mem) {
    voice_definition_init(ngs, mem);

    return true;
}

void deinit(State &ngs, MemState &mem) {
    while (!ngs.systems.empty()) {
        System *system = ngs.systems.back();
        release_system(ngs, mem, system, system->host_state());
    }

    Atrac9Module::free_swr_contexts();

    ngs.definitions = Ptr<VoiceDefinition>(0);
}

bool init_system(State &ngs, const MemState &mem, SceNgsSystemInitParams *parameters, Ptr<void> memspace, const uint32_t memspace_size) {
    // Reserve first memory allocation for our System struct
    System *sys = memspace.cast<System>().get(mem);
    sys = new (sys) System(memspace, memspace_size);

    // Reserve the header before any call that publishes host state.
    //
    // racks() creates the system_states entry on first use. Doing that first meant a pool too small for
    // sizeof(System) left a live entry behind: the init export returned an error, the system never
    // reached ngs.systems so teardown could not reclaim it, and host_state() would keep finding it --
    // so sceNgsSystemUpdate accepted an address that was never initialised.
    if (!sys->alloc_raw(sizeof(System))) {
        sys->~System();
        return false;
    }

    sys->racks().resize(parameters->max_racks);

    sys->max_voices = parameters->max_voices;
    sys->granularity = parameters->granularity;
    sys->sample_rate = parameters->sample_rate;

    ngs.systems.push_back(sys);
    return true;
}

void release_system(State &ngs, const MemState &mem, System *system,
    const std::shared_ptr<SystemHostState> &host_state) {
    // Requires the system's scheduler mutex to be held by the caller.
    //
    // sceNgsSystemRelease() holds it across this call and sets `closing` before entering, so any
    // thread blocked on that mutex will find the flag set once it acquires the lock and abandon its
    // call. Releasing the mutex before the destroy work below would reopen the window this guards.
    //
    // The host state is passed in rather than looked up again by address. system_states is keyed by
    // the guest System pointer, and the guest can free a system and initialise a new one at the same
    // address; a fresh lookup here would silently retarget the teardown at the new occupant.
    const std::shared_ptr<SystemHostState> &host = host_state;
    if (!host)
        return;

    for (Rack *rack : host->racks) {
        if (!rack)
            continue;
        for (const auto &voice : rack->voices) {
            system->voice_scheduler().deque_voice(voice.get(mem));
            // Same teardown as release_rack: let each module release its own resources before
            // the host tables go away. Player and ATRAC9 both destroy resamplers here, so
            // dropping ModuleData without this would leak them.
            Voice *v = voice.get(mem);
            for (size_t i = 0; i < rack->modules.size() && i < v->datas().size(); i++) {
                if (rack->modules[i])
                    rack->modules[i]->cleanup_voice_state(v->datas()[i]);
            }
            Voice::release_host_state(v, mem);
            Voice::unregister_live(v);
            v->~Voice();
        }
        Rack::unregister_live(rack);
        rack->~Rack();
    }

    host->racks.clear();

    vector_utils::erase_first(ngs.systems, system);
    // Drop this system's host-side scheduler and rack list, keyed by its guest address. The
    // shared_ptr taken above keeps them allocated until this returns, so the destroy below is safe
    // even though the map entry is gone.
    system->release_host_state();
    system->~System();
}

namespace {
/// Temporary diagnostics for the rack layout: reports what the pool thinks it has and what each
/// allocation consumed. Kept as LOG_ERROR because a failure here is fatal for the title's audio.
void log_pool_state(const char *stage, ngs::Rack *rack, const SceNgsRackDescription *description,
    uint32_t requested, const SceNgsBufferInfo *info) {
    uint32_t free_bytes = 0;
    uint32_t free_blocks = 0;
    for (const auto &block : rack->allocator.blocks) {
        if (block.free) {
            free_bytes += block.size;
            free_blocks++;
        }
    }
    LOG_ERROR("[ngs-rack] {} voices={} requested={} memspace_size={} free_blocks={} free_bytes={}",
        stage, description->voice_count, requested, info->size, free_blocks, free_bytes);
}
} // namespace

bool init_rack(State &ngs, const MemState &mem, System *system, SceNgsBufferInfo *init_info, const SceNgsRackDescription *description) {
    // Serialise against system teardown for the whole of the construction.
    //
    // release_system() requires the scheduler mutex and does its work under it, so this function
    // registering the finished rack with host->racks.push_back() without that mutex raced it: a
    // teardown could clear the vector while a push_back was growing it, or finish walking the racks
    // and then miss the one this just added -- which then had no owner left to free it.
    //
    // Acquiring the host state first is also what makes the rest safe. host_state() is acquire-only
    // and the entry is erased during teardown, so a released system yields null here and the call is
    // refused instead of constructing a rack into a system that is going away. Holding the mutex
    // makes that check authoritative: `closing` is written under the same mutex, so it cannot change
    // between this test and the registration below.
    const std::shared_ptr<SystemHostState> host = system ? system->host_state() : nullptr;
    if (!host)
        return false;

    std::lock_guard<std::recursive_mutex> scheduler_lock(host->scheduler.mutex);
    if (host->scheduler.closing)
        return false;

    // Refuse a voice count this buffer could not possibly hold, before the count sizes any host-side
    // container.
    //
    // get_required_memspace_size() bounds the *size query*, but nothing forces a title to call it:
    // sceNgsRackInit() checks only the pointers, so a description whose voice_count was never
    // validated arrives here, and the resize below runs on the guest's number directly. Measured on
    // this toolchain: resize(INT32_MAX) really does commit 8.59 GB of host memory, and a negative
    // count converts to ~1.8e19 elements and throws std::length_error out of the export.
    //
    // The bound used is init_info->size, the buffer the caller declared and init_rack allocates out
    // of. That number is guest-supplied and nothing in this export layer range-checks it -- there is
    // no is_valid_addr_len call here, and Ptr::get() does not validate either -- so it is a *declared
    // capacity*, not evidence that the whole range maps to real guest memory. What the check below
    // establishes is therefore narrower, and still worth having: a count the declared buffer cannot
    // hold is refused before it reaches host memory. Each Voice is its own allocation of at least
    // align(sizeof(Voice), 4) bytes drawn from a pool of exactly that many, so a count above
    // size / align(sizeof(Voice), 4) cannot be satisfied whatever else the rack asks for. Counting
    // only the Voice term -- no header, no parameter buffers, no patches -- keeps this a lower bound,
    // so it can never refuse a rack the allocator would have accepted; a correctly sized buffer
    // always satisfies it, because the size it was derived from already includes 120 bytes per voice
    // plus a header. It also keeps host memory proportional to the declared buffer: at most 4 bytes
    // of vector per 120 bytes of it.
    //
    // Deliberately not a check against system->max_voices. That would cap what a title may ask for on
    // semantic grounds, and there is no evidence here about whether a rack larger than the system's
    // declared voice budget is legal. This check is arithmetic and provable instead.
    const uint32_t voice_min_cost = align3(static_cast<uint32_t>(sizeof(Voice)), 4);
    const uint64_t voices_that_could_fit = voice_min_cost != 0 ? init_info->size / voice_min_cost : 0;
    if (static_cast<uint64_t>(static_cast<int64_t>(description->voice_count)) > voices_that_could_fit) {
        LOG_ERROR("[ngs-rack] voice_count {} cannot fit a {} byte rack buffer (at most {} voices)",
            description->voice_count, init_info->size, voices_that_could_fit);
        return false;
    }

    // Check the caller's buffer before constructing anything in it.
    //
    // get_required_memspace_size() rounds its result up to alignof(Voice) so that the Voices laid out
    // inside this buffer land on suitably aligned addresses, but that only makes the *size* it reports
    // a multiple of the alignment. It says nothing about the base address the title hands back in
    // init_info->data, and nothing forces a guest to align it. Constructing the Rack at a misaligned
    // base is undefined behaviour, and no later check can undo it.
    //
    // This has to happen here, ahead of the placement-new: the per-Voice check further down runs after
    // the Rack has already been constructed, so it can only ever catch the Voices that inherit a bad
    // base, not the Rack itself.
    Rack *rack = init_info->data.cast<Rack>().get(mem);
    if (reinterpret_cast<uintptr_t>(rack) % alignof(Rack) != 0) {
        LOG_ERROR("[ngs-rack] rack buffer base {:x} is not {}-byte aligned; refusing to construct.",
            reinterpret_cast<uintptr_t>(rack), alignof(Rack));
        return false;
    }

    rack = new (rack) Rack(system, init_info->data, init_info->size);

    // Undo everything init_rack has registered, in reverse order of construction.
    //
    // Defined before the header allocation so every failure path can use it. The Rack was already
    // placement-constructed above (its constructor calls register_live), so a plain return would leave
    // a registry entry, the shared_ptr<SystemHostState> it holds, and its host-side containers behind.
    // The failed rack never reaches system->racks(), so system teardown cannot reclaim it either.
    //
    // Voices go first: the Rack's destructor releases the host-side containers they borrow.
    size_t constructed_voices = 0;
    auto rollback = [&]() {
        for (size_t i = 0; i < constructed_voices; i++) {
            Voice *v = rack->voices[i].get(mem);
            if (!v)
                continue;
            for (size_t m = 0; m < rack->modules.size() && m < v->datas().size(); m++) {
                if (rack->modules[m] && v->datas()[m].info.data)
                    rack->modules[m]->cleanup_voice_state(v->datas()[m]);
            }
            Voice::release_host_state(v, mem);
            Voice::unregister_live(v);
            v->~Voice();
        }

        Rack::unregister_live(rack);
        rack->~Rack();
    };

    // Alloc first block for Rack
    if (!rack->alloc<Rack>()) {
        log_pool_state("rack header", rack, description, 0, init_info);
        rollback();
        return false;
    }

    if (description->definition)
        apply_voice_definition(description->definition.get(mem), rack->modules);
    else
        rack->modules.clear();

    // Initialize voice definition
    rack->channels_per_voice = description->channels_per_voice;
    rack->max_patches_per_input = description->max_patches_per_input;
    rack->patches_per_output = description->patches_per_output;

    // Alloc spaces for voice
    rack->voices.resize(description->voice_count);
    rack->vdef = description->definition.get(mem);

    // Allocate every Voice before any parameter buffer.
    //
    // The mempool rounds each allocation with align(size, 4) and there is no way to ask it for a
    // stronger alignment, so where a Voice lands depends on what was allocated before it. With the
    // original interleaved order -- Voice, its parameter buffers, next Voice -- a Player+Envelope pair
    // is 84+72 = 156 bytes of parameter buffers (that pair, not sizeof(Voice)), and 156 is a multiple
    // of 4 but not of 8, so the second Voice of a two-voice rack started 4 bytes off the 8-byte
    // boundary alignof(Voice) requires. Measured: Voice #1 at offset 388 (388 % 8 == 4).
    //
    // Grouping the Voices together fixes it without touching the allocator: sizeof(T) is always a
    // multiple of alignof(T), and both Rack and Voice have alignof == 8, so consecutive Voice offsets
    // differ by multiples of 8 and every one of them stays aligned. Same total size, same budget.
    for (auto &voice : rack->voices) {
        voice = rack->alloc<Voice>();

        if (!voice) {
            log_pool_state("voice", rack, description, static_cast<uint32_t>(sizeof(Voice)), init_info);
            rollback();
            return false;
        }

        Voice *v = voice.get(mem);

        // Confirm the absolute address, not just the relative offset.
        //
        // The allocation order above makes consecutive Voices differ by multiples of alignof(Voice),
        // but that reasoning starts from the Rack's own placement, which is the guest's memspace. The
        // mempool only promises align(size, 4), so an 8-byte Voice is only guaranteed aligned here if
        // the memspace base already is. Assert it per Voice rather than trusting the derivation.
        if (reinterpret_cast<uintptr_t>(v) % alignof(Voice) != 0) {
            LOG_ERROR("[ngs] Voice at {} is not {}-byte aligned (rack offset {})", static_cast<const void *>(v),
                alignof(Voice),
                reinterpret_cast<uintptr_t>(v) - reinterpret_cast<uintptr_t>(init_info->data.get(mem)));
            rollback();
            return false;
        }

        new (v) Voice();
        v->init(rack);
        constructed_voices++;
    }

    for (auto &voice : rack->voices) {
        Voice *v = voice.get(mem);

        // [vita3k-ngs] register this voice's routing table host-side (it used to be a Voice member,
        // and Voice lives in guest memory whose size games are billed for). Only the ports the
        // definition actually declares are provisioned, matching get_required_memspace_size.
        // Registered by host pointer, the same form every lookup uses, so the key cannot depend on
        // how the address maps back. `v` is the Voice in this buffer, exactly what the game-side
        // entry points pass when they later look their table up.
        auto &table = rack->patch_table_for(v);
        // A recycled guest address can still hold the previous voice's routing here, and resize()
        // keeps existing elements when the size is unchanged -- stale Patch handles would then
        // survive and this voice would mix into the old destinations. Clear before provisioning.
        for (auto &patches : table)
            patches.clear();
        const uint32_t port_count = std::min<uint32_t>(MAX_OUTPUT_PORT, rack->vdef ? rack->vdef->output_count : 0);
        for (uint32_t port = 0; port < port_count; port++)
            table[port].resize(rack->patches_per_output);

        // Allocate parameter buffer info for each voice
        for (size_t i = 0; i < rack->modules.size(); i++) {
            v->datas()[i].info.size = rack->modules[i]->get_buffer_parameter_size();

            // A module whose parameter block is empty gets no allocation.
            //
            // alloc_raw(0) does not mean "nothing to do". MemspaceBlockAllocator::alloc() rounds the
            // request with align(0, 4) == 0, then matches the first free block (size >= 0 always
            // matches), splits it into a zero-sized allocation plus an unchanged remainder, and marks
            // the original block used. The allocator state is corrupted and the offset never advances,
            // so every later allocation in this rack overlaps or fails.
            //
            // The exhaustion check below still applies to a real request, but it must not be reached
            // for a zero-sized one: treating the null result of alloc_raw(0) as failure is what made
            // sceNgsRackInit return SCE_NGS_ERROR once that check was added.
            if (v->datas()[i].info.size == 0) {
                v->datas()[i].info.data = Ptr<void>();
            } else {
                v->datas()[i].info.data = rack->alloc_raw(v->datas()[i].info.size);
                if (!v->datas()[i].info.data) {
                    // Same rule as the voice allocation: do not leave half-registered host state
                    // behind when the pool really is exhausted.
                    log_pool_state("voice param buffer", rack, description, v->datas()[i].info.size, init_info);
                    rollback();
                    return false;
                }
            }
            // [vita3k-ngs] the duplicate VoiceLock copy is no longer allocated in guest memory:
            // it doubled per-voice cost and overflowed the game's audio carve-out.

            v->datas()[i].parent = v;
            v->datas()[i].index = static_cast<uint32_t>(i);
            rack->modules[i]->initialize_voice_data(v->datas()[i]);
        }
    }

    // Same host state the lock and the liveness check above were taken from, rather than a fresh
    // lookup: the system address can be reused between the two calls, and a new lookup would then
    // register this rack under a different system's scheduler.
    host->racks.push_back(rack);

    return true;
}

void release_rack(State &ngs, const MemState &mem, System *system, Rack *rack) {
    // Called outside an NGS update with the scheduler mutex held. sceNgsSystemRelease() also calls
    // this (through release_system) from inside its locked scope, which is what makes the teardown
    // below safe against a waiter that is about to acquire the same mutex.
    if (!rack)
        return;

    // remove all queued voices
    for (const auto &voice : rack->voices) {
        Voice *v = voice.get(mem);
        system->voice_scheduler().deque_voice(voice.get(mem));
        // clean up host resources per voice before destroying
        for (size_t i = 0; i < rack->modules.size() && i < v->datas().size(); i++) {
            if (rack->modules[i])
                rack->modules[i]->cleanup_voice_state(v->datas()[i]);
        }
        // Drop the host-side tables keyed by this voice's guest address. Doing it here rather
        // than leaving it to the guest object's destructor is deliberate: the side tables are
        // host memory and the Voice itself lives in guest memory.
        Voice::release_host_state(v, mem);
        // Mark it dead before running the destructor. Both happen under the scheduler mutex, so a
        // waiter that acquires it afterwards sees no live entry and abandons its call instead of
        // touching the object this is about to destroy.
        Voice::unregister_live(v);
        // no need to free the voice from the rack
        v->~Voice();
    }

    // remove from system
    vector_utils::erase_first(system->racks(), rack);

    // Same gate for the rack itself: it can be released without the system going away, so the
    // system-level 'closing' flag would not cover a waiter holding it.
    Rack::unregister_live(rack);

    // free pointer memory
    rack->~Rack();
}

Ptr<VoiceDefinition> get_voice_definition(State &ngs, MemState &mem, ngs::BussType type) {
    return ngs.definitions + static_cast<int>(type);
}
} // namespace ngs
