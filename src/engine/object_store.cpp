#include "proscenia/engine/object_store.hpp"

#include <algorithm>

namespace proscenia {

InstanceId ObjectStore::allocate(EngineObjectKind kind, std::string name) {
    const InstanceId id = next_id_++;
    records_.emplace(id, ObjectRecord{id, kind, std::move(name), true, false});
    ++alive_count_;
    return id;
}

bool ObjectStore::is_alive(InstanceId id) const noexcept {
    const auto it = records_.find(id);
    return it != records_.end() && it->second.alive;
}

const ObjectRecord* ObjectStore::find(InstanceId id) const noexcept {
    const auto it = records_.find(id);
    if (it == records_.end() || !it->second.alive) {
        return nullptr;
    }
    return &it->second;
}

ObjectRecord* ObjectStore::find_mut(InstanceId id) noexcept {
    const auto it = records_.find(id);
    if (it == records_.end() || !it->second.alive) {
        return nullptr;
    }
    return &it->second;
}

void ObjectStore::mark_destroy_deferred(InstanceId id) {
    auto it = records_.find(id);
    if (it == records_.end() || !it->second.alive || it->second.pending_destroy) {
        return;
    }
    it->second.pending_destroy = true;
    pending_destroys_.push_back(id);
}

bool ObjectStore::destroy_immediate(InstanceId id) {
    auto it = records_.find(id);
    if (it == records_.end() || !it->second.alive) {
        return false;
    }
    it->second.alive = false;
    it->second.pending_destroy = false;
    --alive_count_;
    pending_destroys_.erase(
        std::remove(pending_destroys_.begin(), pending_destroys_.end(), id),
        pending_destroys_.end());
    return true;
}

std::vector<InstanceId> ObjectStore::flush_deferred_destroys() {
    std::vector<InstanceId> destroyed;
    if (pending_destroys_.empty()) {
        return destroyed;
    }
    std::vector<InstanceId> batch;
    batch.swap(pending_destroys_);
    destroyed.reserve(batch.size());
    for (InstanceId id : batch) {
        auto it = records_.find(id);
        if (it != records_.end() && it->second.alive) {
            it->second.alive = false;
            it->second.pending_destroy = false;
            --alive_count_;
            destroyed.push_back(id);
        }
    }
    return destroyed;
}

} // namespace proscenia
