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

#include <kernel/types.h>
#include <util/ref.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <concepts>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

// Thread manager object classes, with the values sceKernelGetThreadmgrUIDClass reports
enum class UidClass : SceUInt32 {
    // A class the thread manager doesn't report, like a waitable or a memory block
    none = 0,
    thread = 1,
    semaphore = 2,
    event_flag = 3,
    mutex = 4,
    cond = 5,
    timer = 6,
    msg_pipe = 7,
    callback = 8,
    thread_event = 9,
    lw_mutex = 10,
    lw_cond = 11,
    rw_lock = 12,
    simple_event = 13,
};

// A class of kernel objects, the class it is a subclass of and its thread manager number
struct KernelClass {
    const KernelClass *parent;
    UidClass uid_class;
};

// The counts of what a process makes that the Vita limits. The creates take from them, and what a
// create made gives back once its last UID goes. They start over with the process.
enum class ProcessCount {
    threads,
    // Thread manager objects made without SCE_KERNEL_ATTR_OPENABLE, callbacks included
    objects,
    openable_objects,
    // The pages of every message pipe buffer
    msgpipe_pages,
};
constexpr std::size_t PROCESS_COUNT_KINDS = 4;

class ProcessCounts {
public:
    // The most there can be, how many there are and the most there were at once
    struct Count {
        SceUInt32 limit;
        SceUInt32 used;
        SceUInt32 peak;
    };

    ProcessCounts() { reset(); }

    // Takes amount from the count, or returns false and takes nothing if less than that is left
    bool take(ProcessCount kind, SceUInt32 amount = 1) {
        const std::lock_guard<std::mutex> lock(mutex);
        Count &count = counts[static_cast<std::size_t>(kind)];
        if (amount > count.limit - count.used)
            return false;
        count.used += amount;
        count.peak = std::max(count.peak, count.used);
        return true;
    }

    // Gives back amount that a take took
    void give_back(ProcessCount kind, SceUInt32 amount = 1) {
        const std::lock_guard<std::mutex> lock(mutex);
        Count &count = counts[static_cast<std::size_t>(kind)];
        assert(amount <= count.used);
        count.used -= amount;
    }

    [[nodiscard]] Count get(ProcessCount kind) const {
        const std::lock_guard<std::mutex> lock(mutex);
        return counts[static_cast<std::size_t>(kind)];
    }

    // Starts every count over, with what a new process already holds
    void reset() {
        const std::lock_guard<std::mutex> lock(mutex);
        // System modules hold 16 objects and 20 openable ones before the app runs. The vitasdk C
        // runtime makes four more lightweight mutexes before main through the guest calls, so an app
        // finds 0x7EC objects left. The pipes of system modules hold 28 pages of the 32 MiB.
        counts = { {
            { .limit = 128, .used = 0, .peak = 0 },
            { .limit = 0x800, .used = 16, .peak = 16 },
            { .limit = 0x100, .used = 20, .peak = 20 },
            { .limit = MSGPIPE_PAGE_LIMIT, .used = 28, .peak = 28 },
        } };
    }

    static constexpr SceUInt32 MSGPIPE_PAGE_LIMIT = 0x2000;

private:
    mutable std::mutex mutex;
    std::array<Count, PROCESS_COUNT_KINDS> counts;
};

// What a create took from the process counts for one object, which the object gives back once
class ProcessCharge {
public:
    // Records amount that a take from counts took for the object
    void add(ProcessCounts &counts, ProcessCount kind, SceUInt32 amount = 1) {
        assert(!this->counts || this->counts == &counts);
        this->counts = &counts;
        taken[static_cast<std::size_t>(kind)] += amount;
    }

    // Gives back the amount recorded of kind
    void give_back(ProcessCount kind) {
        const SceUInt32 amount = std::exchange(taken[static_cast<std::size_t>(kind)], 0);
        if (amount)
            counts->give_back(kind, amount);
    }

    // Gives back everything recorded
    void give_back() {
        for (std::size_t kind = 0; kind < PROCESS_COUNT_KINDS; ++kind)
            give_back(static_cast<ProcessCount>(kind));
    }

private:
    ProcessCounts *counts = nullptr;
    std::array<SceUInt32, PROCESS_COUNT_KINDS> taken{};
};

class KernelObject;

// A class of the tree, which names itself
template <typename T>
concept KernelObjectClass = std::derived_from<T, KernelObject> && std::same_as<typename T::Self, T>;

// A kernel object that guest code refers to by UID.
class KernelObject : public RefCounted {
public:
    static constexpr KernelClass kernel_class{ nullptr, UidClass::none };

    // Whether the object is a T
    template <KernelObjectClass T>
    bool is() const {
        if constexpr (std::is_final_v<T>)
            return &get_class() == &T::kernel_class;
        for (const KernelClass *c = &get_class(); c; c = c->parent) {
            if (c == &T::kernel_class)
                return true;
        }
        return false;
    }

    // Returns the class of the object.
    virtual const KernelClass &get_class() const = 0;
    // Returns the class reported by sceKernelGetThreadmgrUIDClass.
    UidClass get_uid_class() const { return get_class().uid_class; }
    // Whether open calls find the object by its name.
    virtual bool is_openable() const { return false; }
    // Run when a delete call by the thread deleter is about to take the creating UID, or a close
    // call by the thread closer an opened one, before on_delete() if that is the last UID. One that
    // returns false refuses the call, and the UID stays.
    virtual bool on_delete_call(SceUID deleter) { return true; }
    virtual bool on_close_call(SceUID closer) { return true; }
    // Ends what the object is doing when its last UID goes, which happens once. deleter is the
    // thread whose delete or close took it.
    virtual void on_delete(SceUID deleter) {}

    // The UID its create gave, which it keeps once that UID is deleted
    SceUID uid{};
    char name[SCE_UID_NAMELEN + 1] = {};
    // The UIDs on the object, guarded by the lock of the table they are in
    SceUInt32 handles = 0;
    // What its create took from the process counts, given back when its last UID goes. A table
    // that is cleared gives nothing back, since the counts start over with the process.
    ProcessCharge charge;

protected:
    explicit KernelObject(std::string_view name) {
        std::ranges::copy(name.substr(0, SCE_UID_NAMELEN), this->name);
    }
};

// The name behind a pointer from kernel code, up to the SCE_UID_NAMELEN characters an object keeps
// of it, so a name with no terminator isn't read past them
inline std::string_view uid_name(const char *name) {
    return { name, strnlen(name, SCE_UID_NAMELEN) };
}

struct MemState;

// The name an object keeps, its first SCE_UID_NAMELEN characters and a terminator
using UidName = std::array<char, SCE_UID_NAMELEN + 1>;

// Copies a name from the app to out. NULL gives ILLEGAL_ADDR and a byte the app can't read gives
// INVALID_MEMORY_ACCESS. A name of 32 or more characters gives UID_NAME_TOO_LONG with
// SCE_KERNEL_ATTR_OPENABLE in attr, and is cut to its first 31 characters without it.
SceInt32 copy_uid_name(const MemState &mem, Ptr<const char> name, SceUInt32 attr, UidName &out);

// A reference to object as a T, or nothing if it is of another class or there is no object
template <KernelObjectClass T>
[[nodiscard]] Ref<T> ref_cast(const Ref<KernelObject> &object) {
    if (!object || !object->template is<T>())
        return nullptr;
    return Ref<T>::from(static_cast<T &>(*object));
}

// The class S, a subclass of Base's class
template <typename S, std::derived_from<KernelObject> Base>
class WithClass : public Base {
public:
    using Base::Base;
    using Self = S;
    // The number sceKernelGetThreadmgrUIDClass reports, none unless S sets its own
    static constexpr UidClass uid_class = UidClass::none;
    static const KernelClass kernel_class;
    const KernelClass &get_class() const override { return kernel_class; }
};

// Defined outside the class, so it reads S::uid_class once S is complete
template <typename S, std::derived_from<KernelObject> Base>
inline constinit const KernelClass WithClass<S, Base>::kernel_class{ &Base::kernel_class, S::uid_class };

// The cache class, the parent of the waitable class
class Cache : public WithClass<Cache, KernelObject> {
protected:
    using WithClass::WithClass;
};

// The doubly linked class, the parent of the memory block class
class DLink : public WithClass<DLink, KernelObject> {
protected:
    using WithClass::WithClass;
};

// The attribute of a UID an open made, which info calls through it report
constexpr SceUInt32 UID_ATTR_OPENED = 0x00080000;

// The kernel objects by UID. UIDs are shared by objects of all classes.
class KernelObjects {
public:
    static constexpr SceUInt32 DEFAULT_OPEN_LIMIT = 238;

    // Adds obj under uid and returns uid. An openable object with the name of an openable one that is
    // here isn't added, and gets DUPLICATE_NAME.
    SceUID add(Ref<KernelObject> obj, SceUID uid) {
        assert(uid > 0);
        const std::lock_guard<std::mutex> lock(mutex);
        if (obj->is_openable() && find_openable_locked(obj->name))
            return SCE_KERNEL_ERROR_DUPLICATE_NAME;
        obj->uid = uid;
        ++obj->handles;
        objects.emplace(uid, Entry{ std::move(obj) });
        return uid;
    }

    // Returns the object with this UID, of any class, or null.
    [[nodiscard]] Ref<KernelObject> find(SceUID uid) const {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto it = objects.find(uid);
        return it == objects.end() ? nullptr : it->second.object;
    }

    // Returns the object with this UID, of any class, and writes the attribute of the UID to attr, or
    // returns null.
    [[nodiscard]] Ref<KernelObject> find(SceUID uid, SceUInt32 &attr) const {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto it = objects.find(uid);
        if (it == objects.end())
            return nullptr;
        attr = it->second.attr;
        return it->second.object;
    }

    // Returns the openable object with this name, of any class, or null.
    [[nodiscard]] Ref<KernelObject> find_openable(std::string_view name) const {
        const std::lock_guard<std::mutex> lock(mutex);
        return find_openable_locked(name);
    }

    // Adds uid as a UID an open made on obj and returns it, or returns 0 if its name no longer finds
    // obj, whose last UID went since the caller found it.
    SceUID open(const Ref<KernelObject> &obj, SceUID uid, std::optional<SceUInt32> limit = std::nullopt) {
        assert(uid > 0);
        const std::lock_guard<std::mutex> lock(mutex);
        if (find_openable_locked(obj->name) != obj)
            return 0;
        // The creating UID can already be gone. Only opens count against the limit.
        if (obj->handles - objects.count(obj->uid) >= limit.value_or(DEFAULT_OPEN_LIMIT))
            return SCE_KERNEL_ERROR_UID_MAX_OPEN;
        ++obj->handles;
        objects.emplace(uid, Entry{ obj, UID_ATTR_OPENED });
        return uid;
    }

    // Returns the T with this UID, or null.
    template <KernelObjectClass T>
    [[nodiscard]] Ref<T> find(SceUID uid) const {
        const std::lock_guard<std::mutex> lock(mutex);
        // The reference is taken with the table locked, so the object can't go away before it
        const auto it = objects.find(uid);
        return it == objects.end() ? nullptr : ref_cast<T>(it->second.object);
    }

    // Returns the T with this UID and writes the attribute of the UID to attr, or returns null.
    template <KernelObjectClass T>
    [[nodiscard]] Ref<T> find(SceUID uid, SceUInt32 &attr) const {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto it = objects.find(uid);
        if (it == objects.end())
            return nullptr;
        attr = it->second.attr;
        return ref_cast<T>(it->second.object);
    }

    // Runs the on_delete_call() of the T with this creating UID for the thread deleter, then removes
    // the UID, so no later lookup finds it, and runs on_delete() if that was the object's last UID.
    // Returns false if there is none or the object refuses the delete.
    template <KernelObjectClass T>
    bool remove(SceUID uid, SceUID deleter) {
        return release<T>(uid, deleter, 0);
    }

    // Runs the on_close_call() of the T with this UID an open made for the thread closer, then
    // removes the UID and runs on_delete() if that was the object's last UID. Returns false if there
    // is none or the object refuses the close.
    template <KernelObjectClass T>
    bool close(SceUID uid, SceUID closer) {
        return release<T>(uid, closer, UID_ATTR_OPENED);
    }

    // Takes the UID out of the table without its object's on_delete(), for an object whose delete
    // ends elsewhere
    void erase(SceUID uid) {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto it = objects.find(uid);
        if (it == objects.end())
            return;
        drop_handle(*it->second.object);
        objects.erase(it);
    }

    // Calls fn on every T, in UID order. The table isn't locked while fn runs, so fn can meet a T
    // deleted meanwhile, and fn locks the ones it reads.
    template <KernelObjectClass T>
    void for_each(std::invocable<T &> auto fn) const {
        SceUID last = 0;
        while (const Ref<KernelObject> obj = next<T>(last))
            fn(*ref_cast<T>(obj));
    }

    // Removes every object.
    void clear() {
        const std::lock_guard<std::mutex> lock(mutex);
        objects.clear();
    }

    // Set for an app built for system software below 3.10, whose delete and close take any UID
    bool any_uid_kind = false;

private:
    // Takes a UID off obj, and returns whether it was the last, which gives back its charge. The
    // mutex is held.
    static bool drop_handle(KernelObject &obj) {
        if (--obj.handles)
            return false;
        obj.charge.give_back();
        return true;
    }

    // A UID and what it names
    struct Entry {
        Ref<KernelObject> object;
        // UID_ATTR_OPENED for a UID an open made
        SceUInt32 attr = 0;
        // Set while a delete or close call is ending the UID, so only one call ends it
        bool ending = false;
    };
    using Map = std::map<SceUID, Entry>;

    // Returns the openable object with this name, or null, with the mutex held.
    Ref<KernelObject> find_openable_locked(std::string_view name) const {
        for (const auto &[_, entry] : objects) {
            if (entry.object->is_openable() && name == entry.object->name)
                return entry.object;
        }
        return nullptr;
    }

    // Whether it is the UID its object is met at, so an object with many UIDs is met once. That is
    // its creating UID, or its lowest UID once the creating one was deleted. The mutex is held.
    bool is_first_uid_locked(Map::const_iterator it) const {
        const Ref<KernelObject> &object = it->second.object;
        if (it->first == object->uid || object->handles == 1)
            return true;
        const auto creating = objects.find(object->uid);
        if (creating != objects.end() && creating->second.object == object)
            return false;
        const auto first = std::ranges::find_if(objects, [&](const auto &entry) { return entry.second.object == object; });
        return first == it;
    }

    // Returns the first T met at a UID above last and moves last to that UID, or returns null.
    template <KernelObjectClass T>
    Ref<KernelObject> next(SceUID &last) const {
        const std::lock_guard<std::mutex> lock(mutex);
        for (auto it = objects.upper_bound(last); it != objects.end(); ++it) {
            if (it->second.object->template is<T>() && is_first_uid_locked(it)) {
                last = it->first;
                return it->second.object;
            }
        }
        return nullptr;
    }

    // Ends a UID of a T whose attribute has attr, the opened bit for a close or none for a delete.
    // Runs the object's hook for the call, then removes the UID and runs on_delete() if it was the
    // object's last. A hook that refuses the call leaves the UID.
    template <KernelObjectClass T>
    bool release(SceUID uid, SceUID ender, SceUInt32 attr) {
        Ref<KernelObject> obj;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            const auto it = objects.find(uid);
            if (it == objects.end() || it->second.ending || !it->second.object->template is<T>())
                return false;
            if (!any_uid_kind && (it->second.attr & UID_ATTR_OPENED) != attr)
                return false;
            it->second.ending = true;
            obj = it->second.object;
        }
        // Without the table lock, so lookups never wait for the hooks. The UID stays until its hook
        // ran, so the object keeps its name and a last UID that goes meanwhile can't end it first.
        const bool done = attr == 0 ? obj->on_delete_call(ender) : obj->on_close_call(ender);
        bool last;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            const auto it = objects.find(uid);
            // Gone only if the whole table was cleared meanwhile
            if (it == objects.end())
                return false;
            if (!done) {
                it->second.ending = false;
                return false;
            }
            objects.erase(it);
            last = drop_handle(*obj);
        }
        if (last)
            obj->on_delete(ender);
        return true;
    }

    // Held for one step on the table only, so it can be taken under any other kernel lock
    mutable std::mutex mutex;
    Map objects;
};
