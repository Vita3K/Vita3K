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
    // Ends what the object is doing when the thread deleter deletes it, which happens once
    virtual void on_delete(SceUID deleter) {}
    // The creating UID was deleted, but the opened UIDs still own the object.
    virtual void on_creator_delete(SceUID deleter) {}

    SceUID uid{};
    char name[SCE_UID_NAMELEN + 1] = {};

private:
    friend class KernelObjects;
    // Both fields are guarded by the object table lock.
    unsigned opened_count = 0;
    SceUID creator_deleter = 0;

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

// The message pipe buffer pages a process holds, which a pipe gives back when it goes
class PipePages {
public:
    // The pages a Vita lets a process hold, 32 MiB, and the ones its system modules already hold
    static constexpr SceUInt32 LIMIT = 0x2000;
    static constexpr SceUInt32 SYSTEM = 28;

    // Pages taken from one process, which go back to that process only
    struct Charge {
        SceUInt32 count = 0;
        SceUInt32 generation = 0;
    };

    // Takes count pages, or returns nothing when there isn't room for them
    std::optional<Charge> charge(SceUInt32 count) {
        const std::lock_guard<std::mutex> lock(mutex);
        if (count > LIMIT - held)
            return std::nullopt;
        held += count;
        return Charge{ count, generation };
    }
    void uncharge(const Charge &charge) {
        const std::lock_guard<std::mutex> lock(mutex);
        // A pipe that outlived a reset of the process took its pages from the one before
        if (charge.generation != generation)
            return;
        assert(charge.count <= held - SYSTEM);
        held -= charge.count;
    }
    // Starts the count again for a new process
    void reset() {
        const std::lock_guard<std::mutex> lock(mutex);
        held = SYSTEM;
        ++generation;
    }

private:
    std::mutex mutex;
    SceUInt32 held = SYSTEM;
    SceUInt32 generation = 0;
};

// The kernel objects by UID. UIDs are shared by objects of all classes.
class KernelObjects {
public:
    // How many objects a Vita lets a process have at once. Thread manager objects take room from one of
    // two pools, a plain one and one for openable objects, and threads have a limit of their own.
    static constexpr unsigned PLAIN_LIMIT = 0x800;
    static constexpr unsigned OPENABLE_LIMIT = 0x100;
    static constexpr unsigned THREAD_LIMIT = 128;
    // The room the system modules of every process already take, with objects Vita3K doesn't make. A
    // vitasdk app's C runtime makes 4 lightweight mutexes of its own before main, which Vita3K counts
    // as on a Vita, so 0x800 - 20 = 0x7EC plain objects fit in a new app, as measured on a Vita.
    static constexpr unsigned SYSTEM_PLAIN = 16;
    static constexpr unsigned SYSTEM_OPENABLE = 20;
    // How many times one object can be opened, measured on a Vita, unless its create sets a limit
    static constexpr SceUInt32 DEFAULT_OPEN_LIMIT = 238;

    // Adds obj under uid and returns uid. An openable object with the name of an openable one that is
    // here isn't added, and gets DUPLICATE_NAME. One whose pool is full isn't added, and gets
    // UID_RL_OVERFLOW.
    SceUID add(Ref<KernelObject> obj, SceUID uid) {
        assert(uid > 0);
        const std::lock_guard<std::mutex> lock(mutex);
        if (obj->is_openable() && find_openable_locked(obj->name))
            return SCE_KERNEL_ERROR_DUPLICATE_NAME;
        const Pool pool = pool_of(*obj);
        if (pool != Pool::none) {
            if (counts[pool] >= LIMITS[pool])
                return SCE_KERNEL_ERROR_UID_RL_OVERFLOW;
            ++counts[pool];
        }
        obj->uid = uid;
        objects.emplace(uid, std::move(obj));
        return uid;
    }

    // The message pipe buffer pages the process holds
    PipePages pipe_pages;

    // Returns the object with this UID, of any class, or null.
    [[nodiscard]] Ref<KernelObject> find(SceUID uid) const {
        const std::lock_guard<std::mutex> lock(mutex);
        return find_locked(uid);
    }

    // Returns the openable object with this name, of any class, or null.
    [[nodiscard]] Ref<KernelObject> find_openable(std::string_view name) const {
        const std::lock_guard<std::mutex> lock(mutex);
        return find_openable_locked(name);
    }

    // Returns the T with this UID, or null.
    template <KernelObjectClass T>
    [[nodiscard]] Ref<T> find(SceUID uid) const {
        const std::lock_guard<std::mutex> lock(mutex);
        // The reference is taken with the table locked, so the object can't go away before it
        return ref_cast<T>(find_locked(uid));
    }

    // Add a distinct UID for an object still present under its creating UID.
    SceInt32 open(const Ref<KernelObject> &object, SceUID uid, std::optional<SceUInt32> limit = std::nullopt) {
        const std::lock_guard<std::mutex> lock(mutex);
        if (!objects.contains(object->uid) && object->opened_count == 0)
            return SCE_KERNEL_ERROR_UID_CANNOT_FIND_BY_NAME;
        if (object->opened_count >= limit.value_or(DEFAULT_OPEN_LIMIT))
            return SCE_KERNEL_ERROR_UID_MAX_OPEN;
        opened.emplace(uid, object);
        ++object->opened_count;
        return SCE_KERNEL_OK;
    }

    template <KernelObjectClass T>
    struct Closed {
        Ref<T> object;
        SceUID creator_deleter = 0;
    };

    // Close only an opened UID. The caller ends the object if this was its last
    // reference after deletion of the creating UID.
    template <KernelObjectClass T>
    Closed<T> close(SceUID uid, bool require_creator = false) {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto it = opened.find(uid);
        if (it == opened.end() || !it->second->template is<T>() || (require_creator && it->second->creator_deleter))
            return {};
        auto object = ref_cast<T>(it->second);
        opened.erase(it);
        const SceUID deleter = --object->opened_count == 0 ? object->creator_deleter : 0;
        return { std::move(object), deleter };
    }

    // Removes the T with this UID, so no later lookup finds it, then runs its on_delete() for the
    // thread deleter. Returns false if there is none.
    template <KernelObjectClass T>
    bool remove(SceUID uid, SceUID deleter) {
        Ref<KernelObject> obj;
        bool retained;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            const auto it = objects.find(uid);
            if (it == objects.end() || !it->second->template is<T>())
                return false;
            obj = std::move(objects.extract(it).mapped());
            release_room(*obj);
            retained = obj->opened_count != 0;
            if (retained)
                obj->creator_deleter = deleter;
        }
        // Without the table lock, so lookups never wait for object teardown.
        if (retained)
            obj->on_creator_delete(deleter);
        else
            obj->on_delete(deleter);
        return true;
    }

    // Takes the object with this UID out of the table without its on_delete(), for an object whose
    // delete ends elsewhere
    void erase(SceUID uid) {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto it = objects.find(uid);
        if (it == objects.end())
            return;
        release_room(*it->second);
        objects.erase(it);
    }

    // Calls fn on every T, in UID order. The table isn't locked while fn runs, so fn can meet a T
    // deleted meanwhile, and fn locks the ones it reads.
    template <KernelObjectClass T>
    void for_each(std::invocable<T &> auto fn) const {
        SceUID last = 0;
        while (const Ref<KernelObject> obj = next<T>(last)) {
            last = obj->uid;
            fn(*ref_cast<T>(obj));
        }
    }

    // Removes every object.
    void clear() {
        const std::lock_guard<std::mutex> lock(mutex);
        opened.clear();
        objects.clear();
        counts = INITIAL_COUNTS;
        pipe_pages.reset();
    }

private:
    using Map = std::map<SceUID, Ref<KernelObject>>;

    enum Pool : unsigned { plain,
        openable,
        thread,
        none };
    static constexpr std::array<unsigned, 3> LIMITS = { PLAIN_LIMIT, OPENABLE_LIMIT, THREAD_LIMIT };
    static constexpr std::array<unsigned, 3> INITIAL_COUNTS = { SYSTEM_PLAIN, SYSTEM_OPENABLE, 0 };

    // The pool an object takes room from. Memory blocks and thread event handlers take none.
    static Pool pool_of(const KernelObject &obj) {
        switch (obj.get_uid_class()) {
        case UidClass::none:
        case UidClass::thread_event:
            return Pool::none;
        case UidClass::thread:
            return Pool::thread;
        default:
            return obj.is_openable() ? Pool::openable : Pool::plain;
        }
    }

    // Gives back the room of an object that leaves the table, with the mutex held
    void release_room(const KernelObject &obj) {
        const Pool pool = pool_of(obj);
        if (pool != Pool::none) {
            assert(counts[pool] > 0);
            --counts[pool];
        }
    }

    // The room each pool has taken, guarded by the mutex
    std::array<unsigned, 3> counts = INITIAL_COUNTS;

    // Returns the openable object with this name, or null, with the mutex held.
    Ref<KernelObject> find_openable_locked(std::string_view name) const {
        for (const auto &[_, obj] : objects) {
            if (obj->is_openable() && name == obj->name)
                return obj;
        }
        // A retained object remains discoverable until its final opened UID closes.
        for (const auto &[_, obj] : opened) {
            if (obj->creator_deleter && name == obj->name)
                return obj;
        }
        return nullptr;
    }

    // Returns the first T with a UID above last, or null.
    template <KernelObjectClass T>
    Ref<KernelObject> next(SceUID last) const {
        const std::lock_guard<std::mutex> lock(mutex);
        for (auto it = objects.upper_bound(last); it != objects.end(); ++it) {
            if (it->second->template is<T>())
                return it->second;
        }
        return nullptr;
    }

    // Held for one step on the table only, so it can be taken under any other kernel lock
    mutable std::mutex mutex;
    Map objects;

    Ref<KernelObject> find_locked(SceUID uid) const {
        if (const auto it = objects.find(uid); it != objects.end())
            return it->second;
        const auto it = opened.find(uid);
        return it == opened.end() ? nullptr : it->second;
    }

    Map opened;
};
