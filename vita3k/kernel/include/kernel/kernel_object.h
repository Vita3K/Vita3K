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
#include <util/log.h>
#include <util/ref.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <type_traits>
#include <vector>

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
    proc_event_handler = 14,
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

constexpr bool event_flag_legacy_uid_rules(SceUInt32 sdk_version) {
    return sdk_version != 0 && sdk_version < 0x03100000;
}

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
    virtual bool on_delete_call(SceUID deleter, SceUID process_id) { return true; }
    virtual bool on_close_call(SceUID closer, SceUID process_id) { return true; }
    // Ends what the object is doing when its last UID goes, which happens once. deleter is the
    // thread whose delete or close took it.
    virtual void on_delete(SceUID deleter) {}
    virtual void on_delete(SceUID deleter, SceUID process_id) { on_delete(deleter); }

    // The UID its create gave, which it keeps once that UID is deleted
    SceUID uid{};
    char name[SCE_UID_NAMELEN + 1] = {};
    // The UIDs on the object, guarded by the lock of the table they are in
    SceUInt32 handles = 0;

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
        const auto it = find_handle(uid);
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
    SceUID open(const Ref<KernelObject> &obj, SceUID uid) {
        assert(uid > 0);
        const std::lock_guard<std::mutex> lock(mutex);
        if (find_openable_locked(obj->name) != obj)
            return 0;
        ++obj->handles;
        objects.emplace(uid, Entry{ obj, UID_ATTR_OPENED });
        return uid;
    }

    // Returns the T with this UID, or null.
    template <KernelObjectClass T>
    [[nodiscard]] Ref<T> find(SceUID uid) const {
        const std::lock_guard<std::mutex> lock(mutex);
        // The reference is taken with the table locked, so the object can't go away before it
        const auto it = lookup<T>(uid);
        return it == objects.end() ? nullptr : ref_cast<T>(it->second.object);
    }

    // Returns the T with this UID and writes the attribute of the UID to attr, or returns null.
    template <KernelObjectClass T>
    [[nodiscard]] Ref<T> find(SceUID uid, SceUInt32 &attr) const {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto it = find_handle(uid);
        if (it == objects.end())
            return nullptr;
        attr = event_flag_references.contains(uid) || msg_pipe_references.contains(uid) ? UID_ATTR_OPENED : it->second.attr;
        return ref_cast<T>(it->second.object);
    }

    // Runs the on_delete_call() of the T with this creating UID for the thread deleter, then removes
    // the UID, so no later lookup finds it, and runs on_delete() if that was the object's last UID.
    // Returns false if there is none or the object refuses the delete.
    template <KernelObjectClass T>
    bool remove(SceUID uid, SceUID deleter, SceUID process_id = 0) {
        if constexpr (T::uid_class == UidClass::event_flag)
            return remove_event_flag_reference(uid, deleter, false, true);
        if constexpr (T::uid_class == UidClass::msg_pipe)
            return remove_msg_pipe_owner<T>(uid, deleter, process_id);
        return release<T>(uid, deleter, 0, process_id);
    }

    // Runs the on_close_call() of the T with this UID an open made for the thread closer, then
    // removes the UID and runs on_delete() if that was the object's last UID. Returns false if there
    // is none or the object refuses the close.
    template <KernelObjectClass T>
    bool close(SceUID uid, SceUID closer, SceUID process_id = 0) {
        return release<T>(uid, closer, UID_ATTR_OPENED, process_id);
    }

    // Takes the UID out of the table without its object's on_delete(), for an object whose delete
    // ends elsewhere
    void erase(SceUID uid) {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto it = objects.find(uid);
        if (it == objects.end())
            return;
        --it->second.object->handles;
        objects.erase(it);
    }

    // Opens a separate event-flag UID while holding the table lock, so the object cannot disappear
    // between the name lookup and creation of the reference.
    template <KernelObjectClass T>
    bool open_event_flag_reference(SceUID uid, std::predicate<const T &> auto pick) {
        static_assert(T::uid_class == UidClass::event_flag);
        const std::lock_guard<std::mutex> lock(mutex);
        if (!uid_available(uid))
            return false;
        for (const auto &[owner, obj] : objects) {
            if (obj.object->get_uid_class() != T::uid_class || closed_event_flag_owners.contains(owner))
                continue;
            if (!pick(static_cast<const T &>(*obj.object)))
                continue;
            event_flag_references.emplace(uid, owner);
            ++event_flag_reference_counts[owner];
            return true;
        }
        return false;
    }

    template <KernelObjectClass T>
    bool open_msg_pipe_reference(SceUID uid, SceUID owner, SceUID process_id) {
        static_assert(T::uid_class == UidClass::msg_pipe);
        const std::lock_guard<std::mutex> lock(mutex);
        if (!uid_available(uid))
            return false;
        const auto it = objects.find(owner);
        if (it == objects.end() || it->second.ending || it->second.object->get_uid_class() != T::uid_class
            || closed_msg_pipe_owners.contains(owner))
            return false;
        msg_pipe_references.emplace(uid, MsgPipeReference{ owner, process_id });
        return true;
    }

    template <KernelObjectClass T>
    [[nodiscard]] Ref<T> close_msg_pipe_reference(SceUID uid, SceUID process_id) {
        static_assert(T::uid_class == UidClass::msg_pipe);
        const std::lock_guard<std::mutex> lock(mutex);
        const auto reference = msg_pipe_references.find(uid);
        if (reference == msg_pipe_references.end() || reference->second.process_id != process_id)
            return nullptr;
        const SceUID owner_uid = reference->second.owner;
        const auto owner = objects.find(owner_uid);
        msg_pipe_references.erase(reference);
        if (owner == objects.end() || owner->second.object->get_uid_class() != T::uid_class)
            return nullptr;
        Ref<T> msgpipe = ref_cast<T>(owner->second.object);
        if (closed_msg_pipe_owners.contains(owner_uid) && !has_msg_pipe_references(owner_uid)) {
            closed_msg_pipe_owners.erase(owner_uid);
            remove_entry_locked(owner);
        }
        return msgpipe;
    }

    template <KernelObjectClass T>
    void close_msg_pipes_for_process(SceUID process_id, SceUID deleter) {
        static_assert(T::uid_class == UidClass::msg_pipe);
        std::vector<Ref<KernelObject>> retired;
        std::vector<Ref<KernelObject>> deleted;
        std::vector<Ref<T>> closed_references;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            for (auto it = msg_pipe_references.begin(); it != msg_pipe_references.end();) {
                if (it->second.process_id == process_id) {
                    const auto owner = objects.find(it->second.owner);
                    if (owner != objects.end() && owner->second.object->get_uid_class() == T::uid_class
                        && !closed_msg_pipe_owners.contains(it->second.owner)
                        && static_cast<const T &>(*owner->second.object).get_creator_process_id() != process_id)
                        closed_references.push_back(ref_cast<T>(owner->second.object));
                    it = msg_pipe_references.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto it = objects.begin(); it != objects.end();) {
                if (it->second.ending || it->second.object->get_uid_class() != UidClass::msg_pipe) {
                    ++it;
                    continue;
                }
                const SceUID owner = it->first;
                const bool closed = closed_msg_pipe_owners.contains(owner);
                const bool owned = static_cast<const T &>(*it->second.object).get_creator_process_id() == process_id;
                if (!closed && owned) {
                    deleted.push_back(it->second.object);
                    if (has_msg_pipe_references(owner)) {
                        closed_msg_pipe_owners.insert(owner);
                        ++it;
                        continue;
                    }
                } else if (!closed || has_msg_pipe_references(owner)) {
                    ++it;
                    continue;
                }
                closed_msg_pipe_owners.erase(owner);
                auto current = it++;
                if (auto object = remove_entry_locked(current))
                    retired.push_back(std::move(object));
            }
        }
        for (const auto &object : deleted) {
            if (object->on_delete_call(deleter, process_id))
                object->on_delete(deleter, process_id);
        }
        for (const Ref<T> &pipe : closed_references) {
            if (pipe->set_system_event(SCE_KERNEL_EVENT_CLOSE, static_cast<SceUInt64>(process_id)) != SCE_KERNEL_OK)
                LOG_DEBUG("Message pipe '{}' was deleted before process {} exit notification", pipe->name, process_id);
        }
    }

    template <KernelObjectClass T>
    bool remove_msg_pipe_owner(SceUID uid, SceUID deleter, SceUID process_id) {
        Ref<KernelObject> object;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            const auto it = objects.find(uid);
            if (it == objects.end() || it->second.ending || it->second.attr & UID_ATTR_OPENED
                || !it->second.object->template is<T>() || closed_msg_pipe_owners.contains(uid))
                return false;
            it->second.ending = true;
            object = it->second.object;
        }
        const bool done = object->on_delete_call(deleter, process_id);
        bool end_object = false;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            const auto it = objects.find(uid);
            if (it == objects.end())
                return false;
            if (!done) {
                it->second.ending = false;
                return false;
            }
            if (has_msg_pipe_references(uid)) {
                closed_msg_pipe_owners.insert(uid);
                it->second.ending = false;
                end_object = true;
            } else {
                end_object = static_cast<bool>(remove_entry_locked(it));
            }
        }
        if (end_object)
            object->on_delete(deleter, process_id);
        return true;
    }

    bool open_semaphore_reference(SceUID uid, SceUID process_id) {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto object = objects.find(uid);
        if (closed_semaphore_owners.contains(uid) || object == objects.end() || object->second.ending
            || object->second.object->get_uid_class() != UidClass::semaphore)
            return false;
        ++semaphore_references[uid][process_id];
        return true;
    }

    bool close_semaphore_reference(SceUID uid, SceUID process_id, SceUID deleter) {
        Ref<KernelObject> deleted;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            auto references = semaphore_references.find(uid);
            if (references == semaphore_references.end())
                return false;
            const auto process = references->second.find(process_id);
            if (process == references->second.end())
                return false;
            if (--process->second == 0)
                references->second.erase(process);
            if (references->second.empty()) {
                semaphore_references.erase(references);
                if (closed_semaphore_owners.erase(uid) != 0) {
                    const auto object = objects.find(uid);
                    if (object != objects.end() && object->second.object->get_uid_class() == UidClass::semaphore)
                        deleted = remove_entry_locked(object);
                }
            }
        }
        if (deleted)
            deleted->on_delete(deleter);
        return true;
    }

    void close_semaphore_references_for_process(SceUID process_id, SceUID deleter) {
        std::vector<Ref<KernelObject>> deleted;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            for (auto references = semaphore_references.begin(); references != semaphore_references.end();) {
                references->second.erase(process_id);
                if (!references->second.empty()) {
                    ++references;
                    continue;
                }
                const SceUID uid = references->first;
                references = semaphore_references.erase(references);
                if (closed_semaphore_owners.erase(uid) == 0)
                    continue;
                const auto object = objects.find(uid);
                if (object != objects.end() && object->second.object->get_uid_class() == UidClass::semaphore) {
                    if (auto removed = remove_entry_locked(object))
                        deleted.push_back(std::move(removed));
                }
            }
        }
        for (const auto &object : deleted)
            object->on_delete(deleter);
    }

    template <KernelObjectClass T>
    [[nodiscard]] std::pair<Ref<T>, bool> find_event_flag_reference(SceUID uid) const {
        static_assert(T::uid_class == UidClass::event_flag);
        const std::lock_guard<std::mutex> lock(mutex);
        const auto it = lookup<T>(uid);
        if (it == objects.end())
            return { nullptr, false };
        return { ref_cast<T>(it->second.object), event_flag_references.contains(uid) || (it->second.attr & UID_ATTR_OPENED) != 0 };
    }

    // Removes one event-flag UID. Older SDKs accept either kind of UID for close or delete.
    bool remove_event_flag_reference(SceUID uid, SceUID deleter, bool close, bool legacy) {
        Ref<KernelObject> deleted;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            const auto reference = event_flag_references.find(uid);
            const bool opened = reference != event_flag_references.end();
            const SceUID owner = opened ? reference->second : uid;
            const auto it = objects.find(owner);
            if (it == objects.end() || it->second.object->get_uid_class() != UidClass::event_flag
                || (!opened && closed_event_flag_owners.contains(owner)) || (!legacy && close != opened))
                return false;

            if (opened) {
                event_flag_references.erase(reference);
                const auto count = event_flag_reference_counts.find(owner);
                assert(count != event_flag_reference_counts.end() && count->second > 0);
                if (--count->second == 0)
                    event_flag_reference_counts.erase(count);
            } else {
                closed_event_flag_owners.insert(owner);
            }
            if (closed_event_flag_owners.contains(owner) && !event_flag_reference_counts.contains(owner)) {
                closed_event_flag_owners.erase(owner);
                deleted = remove_entry_locked(it);
            }
        }
        if (deleted)
            deleted->on_delete(deleter);
        return true;
    }

    // Returns the first T, in UID order, that pick accepts, or null.
    template <KernelObjectClass T>
    [[nodiscard]] Ref<T> find_if(std::predicate<const T &> auto pick) const {
        const std::lock_guard<std::mutex> lock(mutex);
        for (const auto &[uid, obj] : objects) {
            if (!obj.object->template is<T>() || is_closed_owner(uid))
                continue;
            if constexpr (T::uid_class == UidClass::semaphore) {
                if (closed_semaphore_owners.contains(uid))
                    continue;
            }
            if (pick(static_cast<const T &>(*obj.object)))
                return ref_cast<T>(obj.object);
        }
        return nullptr;
    }

    // Calls fn on every T, in UID order. The table isn't locked while fn runs, so fn can meet a T
    // deleted meanwhile, and fn locks the ones it reads.
    template <KernelObjectClass T>
    void for_each(std::invocable<T &> auto fn) const {
        SceUID last = 0;
        while (const Ref<KernelObject> obj = next<T>(last))
            fn(*ref_cast<T>(obj));
    }

    // Removes every T accepted by pick, then runs on_delete() without the table lock.
    template <KernelObjectClass T>
    void remove_if(std::predicate<const T &> auto pick, SceUID deleter, SceUID process_id = 0) {
        std::vector<Ref<KernelObject>> removed;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            for (auto it = objects.begin(); it != objects.end();) {
                const SceUID uid = it->first;
                if (it->second.ending || !it->second.object->template is<T>() || !pick(static_cast<const T &>(*it->second.object))) {
                    ++it;
                    continue;
                }
                if constexpr (T::uid_class == UidClass::semaphore) {
                    if (has_semaphore_references(uid)) {
                        closed_semaphore_owners.insert(uid);
                        ++it;
                        continue;
                    }
                }
                bool already_deleted = false;
                if constexpr (T::uid_class == UidClass::msg_pipe) {
                    already_deleted = closed_msg_pipe_owners.erase(uid) != 0;
                    erase_msg_pipe_references(uid);
                }
                if constexpr (T::uid_class == UidClass::event_flag) {
                    erase_event_flag_references(uid);
                }
                auto current = it++;
                if (auto object = remove_entry_locked(current); object && !already_deleted)
                    removed.push_back(std::move(object));
            }
        }
        for (const auto &object : removed)
            object->on_delete(deleter, process_id);
    }

    // Removes every object.
    void clear() {
        const std::lock_guard<std::mutex> lock(mutex);
        objects.clear();
        event_flag_references.clear();
        event_flag_reference_counts.clear();
        closed_event_flag_owners.clear();
        msg_pipe_references.clear();
        closed_msg_pipe_owners.clear();
        semaphore_references.clear();
        closed_semaphore_owners.clear();
    }

    // Set for an app built for system software below 3.10, whose delete and close take any UID
    bool any_uid_kind = false;

private:
    // A UID and what it names
    struct Entry {
        Ref<KernelObject> object;
        // UID_ATTR_OPENED for a UID an open made
        SceUInt32 attr = 0;
        // Set while a delete or close call is ending the UID, so only one call ends it
        bool ending = false;
    };
    using Map = std::map<SceUID, Entry>;

    Ref<KernelObject> remove_entry_locked(Map::iterator it) {
        Ref<KernelObject> object = it->second.object;
        objects.erase(it);
        return --object->handles == 0 ? object : nullptr;
    }

    // Returns the openable object with this name, or null, with the mutex held.
    Ref<KernelObject> find_openable_locked(std::string_view name) const {
        for (const auto &[uid, entry] : objects) {
            if (!is_closed_owner(uid) && !closed_semaphore_owners.contains(uid)
                && entry.object->is_openable() && name == entry.object->name)
                return entry.object;
        }
        return nullptr;
    }

    bool uid_available(SceUID uid) const {
        assert(uid > 0);
        return uid > 0 && !objects.contains(uid) && !event_flag_references.contains(uid)
            && !msg_pipe_references.contains(uid);
    }

    bool is_closed_owner(SceUID uid) const {
        return closed_event_flag_owners.contains(uid) || closed_msg_pipe_owners.contains(uid);
    }

    Map::const_iterator find_handle(SceUID uid) const {
        if (const auto reference = event_flag_references.find(uid); reference != event_flag_references.end())
            return objects.find(reference->second);
        if (const auto reference = msg_pipe_references.find(uid); reference != msg_pipe_references.end())
            return objects.find(reference->second.owner);
        if (is_closed_owner(uid))
            return objects.end();
        return objects.find(uid);
    }

    void erase_msg_pipe_references(SceUID owner) {
        for (auto it = msg_pipe_references.begin(); it != msg_pipe_references.end();) {
            if (it->second.owner == owner)
                it = msg_pipe_references.erase(it);
            else
                ++it;
        }
        closed_msg_pipe_owners.erase(owner);
    }

    void erase_event_flag_references(SceUID owner) {
        for (auto it = event_flag_references.begin(); it != event_flag_references.end();) {
            if (it->second == owner)
                it = event_flag_references.erase(it);
            else
                ++it;
        }
        event_flag_reference_counts.erase(owner);
        closed_event_flag_owners.erase(owner);
    }

    bool has_msg_pipe_references(SceUID owner) const {
        return std::any_of(msg_pipe_references.begin(), msg_pipe_references.end(), [owner](const auto &reference) {
            return reference.second.owner == owner;
        });
    }

    bool has_semaphore_references(SceUID owner) const {
        const auto references = semaphore_references.find(owner);
        return references != semaphore_references.end() && !references->second.empty();
    }

    template <KernelObjectClass T>
    Map::const_iterator lookup(SceUID uid) const {
        const auto it = find_handle(uid);
        if (it == objects.end() || !it->second.object->template is<T>())
            return objects.end();
        return it;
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
    bool release(SceUID uid, SceUID ender, SceUInt32 attr, SceUID process_id = 0) {
        Ref<KernelObject> obj;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            const auto it = objects.find(uid);
            if (it == objects.end() || it->second.ending || !it->second.object->template is<T>())
                return false;
            if constexpr (T::uid_class == UidClass::semaphore) {
                if (closed_semaphore_owners.contains(uid))
                    return false;
            }
            if (!any_uid_kind && (it->second.attr & UID_ATTR_OPENED) != attr)
                return false;
            it->second.ending = true;
            obj = it->second.object;
        }
        // Without the table lock, so lookups never wait for the hooks. The UID stays until its hook
        // ran, so the object keeps its name and a last UID that goes meanwhile can't end it first.
        const bool done = attr == 0 ? obj->on_delete_call(ender, process_id) : obj->on_close_call(ender, process_id);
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
            last = --obj->handles == 0;
        }
        if (last)
            obj->on_delete(ender, process_id);
        return true;
    }

    // Held for one step on the table only, so it can be taken under any other kernel lock
    mutable std::mutex mutex;
    Map objects;
    std::map<SceUID, SceUID> event_flag_references;
    std::map<SceUID, std::size_t> event_flag_reference_counts;
    std::set<SceUID> closed_event_flag_owners;
    struct MsgPipeReference {
        SceUID owner;
        SceUID process_id;
    };
    std::map<SceUID, MsgPipeReference> msg_pipe_references;
    std::set<SceUID> closed_msg_pipe_owners;
    std::map<SceUID, std::map<SceUID, size_t>> semaphore_references;
    std::set<SceUID> closed_semaphore_owners;
};
