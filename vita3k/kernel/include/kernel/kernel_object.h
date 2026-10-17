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
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string_view>
#include <type_traits>
#include <vector>

// Thread manager object classes, with the values sceKernelGetThreadmgrUIDClass reports
enum class UidClass : SceUInt32 {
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

// A class of kernel objects, and the class it is a subclass of
struct KernelClass {
    const KernelClass *parent;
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
    static constexpr KernelClass kernel_class{ nullptr };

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
    virtual UidClass get_uid_class() const = 0;
    // Whether open calls find the object by its name.
    virtual bool is_openable() const { return false; }
    // Ends what the object is doing when the thread deleter deletes it, which happens once
    virtual void on_delete(SceUID deleter) {}
    virtual void on_delete(SceUID deleter, SceUID process_id) { on_delete(deleter); }

    SceUID uid{};
    char name[SCE_UID_NAMELEN + 1] = {};

protected:
    explicit KernelObject(const char *name) {
        std::ranges::copy(std::string_view(name, strnlen(name, SCE_UID_NAMELEN)), this->name);
    }
};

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
    static constexpr KernelClass kernel_class{ &Base::kernel_class };
    const KernelClass &get_class() const override { return kernel_class; }
};

// A leaf class, with the number sceKernelGetThreadmgrUIDClass reports
template <typename S, std::derived_from<KernelObject> Base, UidClass C>
class WithUidClass : public WithClass<S, Base> {
public:
    using WithClass<S, Base>::WithClass;
    static constexpr UidClass uid_class = C;
    UidClass get_uid_class() const final { return C; }
};

// The kernel objects by UID. UIDs are shared by objects of all classes.
class KernelObjects {
public:
    // Adds obj under uid. Returns uid.
    SceUID add(Ref<KernelObject> obj, SceUID uid) {
        assert(uid > 0);
        obj->uid = uid;
        const std::lock_guard<std::mutex> lock(mutex);
        objects.emplace(uid, std::move(obj));
        return uid;
    }

    // Returns the object with this UID, of any class, or null.
    [[nodiscard]] Ref<KernelObject> find(SceUID uid) const {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto it = find_handle(uid);
        return it == objects.end() ? nullptr : it->second;
    }

    // Returns the openable object with this name, of any class, or null.
    [[nodiscard]] Ref<KernelObject> find_openable(const char *name) const {
        const std::lock_guard<std::mutex> lock(mutex);
        for (const auto &[uid, obj] : objects) {
            if (!is_closed_owner(uid) && !closed_semaphore_owners.contains(uid)
                && obj->is_openable() && strncmp(obj->name, name, sizeof(obj->name)) == 0)
                return obj;
        }
        return nullptr;
    }

    // Returns the T with this UID, or null.
    template <KernelObjectClass T>
    [[nodiscard]] Ref<T> find(SceUID uid) const {
        const std::lock_guard<std::mutex> lock(mutex);
        // The reference is taken with the table locked, so the object can't go away before it
        const auto it = lookup<T>(uid);
        return it == objects.end() ? nullptr : ref_cast<T>(it->second);
    }

    // Removes the T with this UID, so no later lookup finds it, then runs its on_delete() for the
    // thread deleter. Returns false if there is none.
    template <KernelObjectClass T>
    bool remove(SceUID uid, SceUID deleter, SceUID process_id = 0) {
        static_assert(T::uid_class != UidClass::event_flag);
        Ref<KernelObject> obj;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            if constexpr (T::uid_class == UidClass::msg_pipe) {
                if (msg_pipe_references.contains(uid))
                    return false;
            }
            const auto it = lookup<T>(uid);
            if (it == objects.end())
                return false;
            if constexpr (T::uid_class == UidClass::semaphore) {
                semaphore_references.erase(uid);
                closed_semaphore_owners.erase(uid);
            }
            if constexpr (T::uid_class == UidClass::msg_pipe) {
                if (has_msg_pipe_references(uid)) {
                    closed_msg_pipe_owners.insert(uid);
                    obj = it->second;
                } else {
                    obj = std::move(objects.extract(it).mapped());
                }
            } else {
                obj = std::move(objects.extract(it).mapped());
            }
        }
        // Without the table lock, so lookups never wait for on_delete()
        obj->on_delete(deleter, process_id);
        return true;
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
            if (obj->get_uid_class() != T::uid_class || closed_event_flag_owners.contains(owner))
                continue;
            if (!pick(static_cast<const T &>(*obj)))
                continue;
            event_flag_references.emplace(uid, owner);
            ++event_flag_reference_counts[owner];
            return true;
        }
        return false;
    }

    template <KernelObjectClass T>
    bool open_msg_pipe_reference(SceUID uid, SceUID owner) {
        static_assert(T::uid_class == UidClass::msg_pipe);
        const std::lock_guard<std::mutex> lock(mutex);
        if (!uid_available(uid))
            return false;
        const auto it = objects.find(owner);
        if (it == objects.end() || it->second->get_uid_class() != T::uid_class
            || closed_msg_pipe_owners.contains(owner))
            return false;
        msg_pipe_references.emplace(uid, owner);
        return true;
    }

    template <KernelObjectClass T>
    [[nodiscard]] Ref<T> close_msg_pipe_reference(SceUID uid) {
        static_assert(T::uid_class == UidClass::msg_pipe);
        const std::lock_guard<std::mutex> lock(mutex);
        const auto reference = msg_pipe_references.find(uid);
        if (reference == msg_pipe_references.end())
            return nullptr;
        const SceUID owner_uid = reference->second;
        const auto owner = objects.find(owner_uid);
        msg_pipe_references.erase(reference);
        if (owner == objects.end() || owner->second->get_uid_class() != T::uid_class)
            return nullptr;
        Ref<T> msgpipe = ref_cast<T>(owner->second);
        if (closed_msg_pipe_owners.contains(owner_uid) && !has_msg_pipe_references(owner_uid)) {
            closed_msg_pipe_owners.erase(owner_uid);
            objects.erase(owner);
        }
        return msgpipe;
    }

    bool open_semaphore_reference(SceUID uid, SceUID process_id) {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto object = objects.find(uid);
        if (closed_semaphore_owners.contains(uid) || object == objects.end()
            || object->second->get_uid_class() != UidClass::semaphore)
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
                    if (object != objects.end() && object->second->get_uid_class() == UidClass::semaphore)
                        deleted = std::move(objects.extract(object).mapped());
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
                if (object != objects.end() && object->second->get_uid_class() == UidClass::semaphore)
                    deleted.push_back(std::move(objects.extract(object).mapped()));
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
        return { ref_cast<T>(it->second), event_flag_references.contains(uid) };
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
            if (it == objects.end() || it->second->get_uid_class() != UidClass::event_flag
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
                deleted = std::move(objects.extract(it).mapped());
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
            if (obj->get_uid_class() != T::uid_class || is_closed_owner(uid))
                continue;
            if constexpr (T::uid_class == UidClass::semaphore) {
                if (closed_semaphore_owners.contains(uid))
                    continue;
            }
            if (pick(static_cast<const T &>(*obj)))
                return ref_cast<T>(obj);
        }
        return nullptr;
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

    // Removes every T accepted by pick, then runs on_delete() without the table lock.
    template <KernelObjectClass T>
    void remove_if(std::predicate<const T &> auto pick, SceUID deleter, SceUID process_id = 0) {
        std::vector<Ref<KernelObject>> removed;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            for (auto it = objects.begin(); it != objects.end();) {
                const SceUID uid = it->first;
                if (it->second->get_uid_class() != T::uid_class || !pick(static_cast<const T &>(*it->second))) {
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
                if (!already_deleted)
                    removed.push_back(std::move(it->second));
                it = objects.erase(it);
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

private:
    using Map = std::map<SceUID, Ref<KernelObject>>;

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
            return objects.find(reference->second);
        if (is_closed_owner(uid))
            return objects.end();
        return objects.find(uid);
    }

    void erase_msg_pipe_references(SceUID owner) {
        for (auto it = msg_pipe_references.begin(); it != msg_pipe_references.end();) {
            if (it->second == owner)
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
            return reference.second == owner;
        });
    }

    bool has_semaphore_references(SceUID owner) const {
        const auto references = semaphore_references.find(owner);
        return references != semaphore_references.end() && !references->second.empty();
    }

    template <KernelObjectClass T>
    Map::const_iterator lookup(SceUID uid) const {
        const auto it = find_handle(uid);
        if (it == objects.end() || it->second->get_uid_class() != T::uid_class)
            return objects.end();
        return it;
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
    std::map<SceUID, SceUID> event_flag_references;
    std::map<SceUID, std::size_t> event_flag_reference_counts;
    std::set<SceUID> closed_event_flag_owners;
    std::map<SceUID, SceUID> msg_pipe_references;
    std::set<SceUID> closed_msg_pipe_owners;
    std::map<SceUID, std::map<SceUID, size_t>> semaphore_references;
    std::set<SceUID> closed_semaphore_owners;
};
