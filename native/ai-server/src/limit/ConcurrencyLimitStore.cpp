#include "ConcurrencyLimitStore.h"

#include "RateLimitHash.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>
#include <utility>

#include <fiber/common/Assert.h>

namespace fiber::ai_server {
namespace {

constexpr std::size_t kInitialRecordBuckets = 64;
constexpr std::size_t kMinRecordBuckets = 8;
constexpr std::size_t kInitialPeerBuckets = 16;
constexpr std::size_t kMinPeerBuckets = 4;

std::size_t align_up(std::size_t size, std::size_t alignment) noexcept {
    return (size + alignment - 1) & ~(alignment - 1);
}

std::int64_t saturating_add_i64(std::int64_t left, std::int64_t right) noexcept {
    if (right > 0 && left > std::numeric_limits<std::int64_t>::max() - right) {
        return std::numeric_limits<std::int64_t>::max();
    }
    if (right < 0 && left < std::numeric_limits<std::int64_t>::min() - right) {
        return std::numeric_limits<std::int64_t>::min();
    }
    return left + right;
}

std::uint64_t saturating_add_u64(std::uint64_t left, std::uint64_t right) noexcept {
    if (right > std::numeric_limits<std::uint64_t>::max() - left) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    return left + right;
}

} // namespace

ConcurrencyLimitStore::ConcurrencyLimitStore(ConcurrencyMemoryBudget &global_budget,
                                             ConcurrencyStoreOptions options) noexcept :
    budget_(global_budget), options_(options) {
    FIBER_ASSERT(options_.expire_ttl_millis > 0);
    FIBER_ASSERT(options_.max_key_bytes > 0);
    FIBER_ASSERT(options_.max_node_id_bytes > 0);
}

ConcurrencyLimitStore::~ConcurrencyLimitStore() { clear(); }

bool ConcurrencyLimitStore::valid_key(std::string_view key) const noexcept {
    return !key.empty() && key.size() <= options_.max_key_bytes;
}

bool ConcurrencyLimitStore::valid_node_id(std::string_view node_id) const noexcept {
    return !node_id.empty() && node_id.size() <= options_.max_node_id_bytes;
}

std::size_t ConcurrencyLimitStore::total_record_alloc_bytes(std::size_t key_len) noexcept {
    return align_up(sizeof(TotalRecord) + key_len, alignof(TotalRecord));
}

std::size_t ConcurrencyLimitStore::peer_entry_alloc_bytes(std::size_t node_id_len) noexcept {
    return align_up(sizeof(PeerEntry) + node_id_len, alignof(PeerEntry));
}

std::optional<ConcurrencySyncAction>
ConcurrencyLimitStore::build_sync_action(std::string_view key, std::uint64_t key_hash, std::string_view owner_node_id,
                                         std::uint64_t seq, std::uint64_t count, bool tracked_in_flight) noexcept {
    ConcurrencySyncAction action;
    action.key.assign(key);
    action.key_hash = key_hash;
    action.owner_node_id.assign(owner_node_id);
    action.seq = seq;
    action.count = count;
    action.tracked_in_flight = tracked_in_flight;
    return action;
}

bool ConcurrencyLimitStore::reserve_with_eviction(std::size_t bytes, std::int64_t now_ms) noexcept {
    if (budget_.try_reserve(bytes)) {
        return true;
    }
    for (std::size_t i = 0; i < options_.opportunistic_evict_batch; ++i) {
        RemoteNodeRecord *oldest = expire_list_.front();
        if (oldest == nullptr || oldest->expire_at_ms > now_ms) {
            break;
        }
        remove_remote_node(oldest, /*allow_reclaim_parent=*/true);
        if (budget_.try_reserve(bytes)) {
            return true;
        }
    }
    return false;
}

bool ConcurrencyLimitStore::ensure_record_buckets(std::int64_t now_ms) noexcept {
    if (record_buckets_ != nullptr) {
        return true;
    }
    std::size_t count = kInitialRecordBuckets;
    while (count >= kMinRecordBuckets) {
        const std::size_t bytes = count * sizeof(TotalRecord *);
        if (reserve_with_eviction(bytes, now_ms)) {
            auto **buckets = new (std::nothrow) TotalRecord *[count]();
            if (buckets == nullptr) {
                budget_.release(bytes);
                return false;
            }
            record_buckets_ = buckets;
            record_bucket_count_ = count;
            return true;
        }
        count >>= 1U;
    }
    return false;
}

void ConcurrencyLimitStore::maybe_grow_record_buckets(std::int64_t now_ms) noexcept {
    if (record_buckets_ == nullptr || record_count_ <= record_bucket_count_) {
        return;
    }
    if (record_bucket_count_ > std::numeric_limits<std::size_t>::max() / (2 * sizeof(TotalRecord *))) {
        return;
    }
    const std::size_t next_count = record_bucket_count_ * 2;
    const std::size_t next_bytes = next_count * sizeof(TotalRecord *);
    if (!reserve_with_eviction(next_bytes, now_ms)) {
        return;
    }
    auto **next_buckets = new (std::nothrow) TotalRecord *[next_count]();
    if (next_buckets == nullptr) {
        budget_.release(next_bytes);
        return;
    }
    const std::size_t mask = next_count - 1;
    for (std::size_t i = 0; i < record_bucket_count_; ++i) {
        TotalRecord *current = record_buckets_[i];
        while (current != nullptr) {
            TotalRecord *next = current->hash_next;
            const std::size_t slot = static_cast<std::size_t>(current->key_hash) & mask;
            current->hash_next = next_buckets[slot];
            next_buckets[slot] = current;
            current = next;
        }
    }
    const std::size_t old_bytes = record_bucket_count_ * sizeof(TotalRecord *);
    delete[] record_buckets_;
    budget_.release(old_bytes);
    record_buckets_ = next_buckets;
    record_bucket_count_ = next_count;
}

bool ConcurrencyLimitStore::ensure_peer_buckets(std::int64_t now_ms) noexcept {
    if (peer_buckets_ != nullptr) {
        return true;
    }
    std::size_t count = kInitialPeerBuckets;
    while (count >= kMinPeerBuckets) {
        const std::size_t bytes = count * sizeof(PeerEntry *);
        if (reserve_with_eviction(bytes, now_ms)) {
            auto **buckets = new (std::nothrow) PeerEntry *[count]();
            if (buckets == nullptr) {
                budget_.release(bytes);
                return false;
            }
            peer_buckets_ = buckets;
            peer_bucket_count_ = count;
            return true;
        }
        count >>= 1U;
    }
    return false;
}

void ConcurrencyLimitStore::maybe_grow_peer_buckets(std::int64_t now_ms) noexcept {
    if (peer_buckets_ == nullptr || peer_count_ <= peer_bucket_count_) {
        return;
    }
    if (peer_bucket_count_ > std::numeric_limits<std::size_t>::max() / (2 * sizeof(PeerEntry *))) {
        return;
    }
    const std::size_t next_count = peer_bucket_count_ * 2;
    const std::size_t next_bytes = next_count * sizeof(PeerEntry *);
    if (!reserve_with_eviction(next_bytes, now_ms)) {
        return;
    }
    auto **next_buckets = new (std::nothrow) PeerEntry *[next_count]();
    if (next_buckets == nullptr) {
        budget_.release(next_bytes);
        return;
    }
    const std::size_t mask = next_count - 1;
    for (std::size_t i = 0; i < peer_bucket_count_; ++i) {
        PeerEntry *current = peer_buckets_[i];
        while (current != nullptr) {
            PeerEntry *next = current->hash_next;
            const std::size_t slot = static_cast<std::size_t>(current->node_id_hash) & mask;
            current->hash_next = next_buckets[slot];
            next_buckets[slot] = current;
            current = next;
        }
    }
    const std::size_t old_bytes = peer_bucket_count_ * sizeof(PeerEntry *);
    delete[] peer_buckets_;
    budget_.release(old_bytes);
    peer_buckets_ = next_buckets;
    peer_bucket_count_ = next_count;
}

ConcurrencyLimitStore::TotalRecord *ConcurrencyLimitStore::find_record(std::string_view key,
                                                                       std::uint64_t key_hash) const noexcept {
    if (record_buckets_ == nullptr || record_bucket_count_ == 0) {
        return nullptr;
    }
    const std::size_t slot = static_cast<std::size_t>(key_hash) & (record_bucket_count_ - 1);
    for (TotalRecord *current = record_buckets_[slot]; current != nullptr; current = current->hash_next) {
        if (current->key_hash == key_hash && current->key_view() == key) {
            return current;
        }
    }
    return nullptr;
}

ConcurrencyLimitStore::TotalRecord *ConcurrencyLimitStore::create_record(std::string_view key, std::uint64_t key_hash,
                                                                         std::int64_t now_ms) noexcept {
    if (!ensure_record_buckets(now_ms)) {
        return nullptr;
    }
    const std::size_t alloc_bytes = total_record_alloc_bytes(key.size());
    if (!reserve_with_eviction(alloc_bytes, now_ms)) {
        return nullptr;
    }
    void *raw = ::operator new(alloc_bytes, std::align_val_t{alignof(TotalRecord)}, std::nothrow);
    if (raw == nullptr) {
        budget_.release(alloc_bytes);
        return nullptr;
    }
    auto *record = new (raw) TotalRecord();
    record->key_hash = key_hash;
    record->key_len = static_cast<std::uint32_t>(key.size());
    std::memcpy(record->key_data(), key.data(), key.size());

    const std::size_t slot = static_cast<std::size_t>(key_hash) & (record_bucket_count_ - 1);
    record->hash_next = record_buckets_[slot];
    record_buckets_[slot] = record;
    ++record_count_;
    maybe_grow_record_buckets(now_ms);
    return record;
}

void ConcurrencyLimitStore::destroy_record(TotalRecord *record) noexcept {
    FIBER_ASSERT(record != nullptr);
    FIBER_ASSERT(record->remote_nodes.empty());
    FIBER_ASSERT(record->self.synced_owner == nullptr);

    unlink_keepalive(*record);

    const std::size_t slot = static_cast<std::size_t>(record->key_hash) & (record_bucket_count_ - 1);
    TotalRecord **link = &record_buckets_[slot];
    while (*link != nullptr && *link != record) {
        link = &(*link)->hash_next;
    }
    FIBER_ASSERT(*link == record);
    *link = record->hash_next;
    --record_count_;

    const std::size_t alloc_bytes = total_record_alloc_bytes(record->key_len);
    record->~TotalRecord();
    ::operator delete(record, std::align_val_t{alignof(TotalRecord)});
    budget_.release(alloc_bytes);
}

void ConcurrencyLimitStore::maybe_reclaim_record(TotalRecord *record) noexcept {
    if (record != nullptr && record->can_reclaim()) {
        destroy_record(record);
    }
}

ConcurrencyLimitStore::PeerEntry *ConcurrencyLimitStore::find_peer(std::string_view node_id,
                                                                   std::uint64_t node_id_hash) const noexcept {
    if (peer_buckets_ == nullptr || peer_bucket_count_ == 0) {
        return nullptr;
    }
    const std::size_t slot = static_cast<std::size_t>(node_id_hash) & (peer_bucket_count_ - 1);
    for (PeerEntry *current = peer_buckets_[slot]; current != nullptr; current = current->hash_next) {
        if (current->node_id_hash == node_id_hash && current->node_id_view() == node_id) {
            return current;
        }
    }
    return nullptr;
}

ConcurrencyLimitStore::PeerEntry *ConcurrencyLimitStore::find_or_create_peer(std::string_view node_id,
                                                                             std::int64_t now_ms) noexcept {
    const std::uint64_t hash = rate_limit_hash64(node_id);
    if (PeerEntry *existing = find_peer(node_id, hash)) {
        return existing;
    }
    if (!ensure_peer_buckets(now_ms)) {
        return nullptr;
    }
    const std::size_t alloc_bytes = peer_entry_alloc_bytes(node_id.size());
    if (!reserve_with_eviction(alloc_bytes, now_ms)) {
        return nullptr;
    }
    void *raw = ::operator new(alloc_bytes, std::align_val_t{alignof(PeerEntry)}, std::nothrow);
    if (raw == nullptr) {
        budget_.release(alloc_bytes);
        return nullptr;
    }
    auto *peer = new (raw) PeerEntry();
    peer->node_id_hash = hash;
    peer->peer_id = next_peer_id_++;
    peer->node_id_len = static_cast<std::uint32_t>(node_id.size());
    std::memcpy(peer->node_id_data(), node_id.data(), node_id.size());

    const std::size_t slot = static_cast<std::size_t>(hash) & (peer_bucket_count_ - 1);
    peer->hash_next = peer_buckets_[slot];
    peer_buckets_[slot] = peer;
    ++peer_count_;
    maybe_grow_peer_buckets(now_ms);
    return peer;
}

void ConcurrencyLimitStore::destroy_peer(PeerEntry *peer) noexcept {
    FIBER_ASSERT(peer != nullptr);
    FIBER_ASSERT(peer->nodes.empty());
    FIBER_ASSERT(peer->synced_owner_ref_count == 0);

    const std::size_t slot = static_cast<std::size_t>(peer->node_id_hash) & (peer_bucket_count_ - 1);
    PeerEntry **link = &peer_buckets_[slot];
    while (*link != nullptr && *link != peer) {
        link = &(*link)->hash_next;
    }
    FIBER_ASSERT(*link == peer);
    *link = peer->hash_next;
    --peer_count_;

    const std::size_t alloc_bytes = peer_entry_alloc_bytes(peer->node_id_len);
    peer->~PeerEntry();
    ::operator delete(peer, std::align_val_t{alignof(PeerEntry)});
    budget_.release(alloc_bytes);
}

void ConcurrencyLimitStore::set_synced_owner(TotalRecord *record, PeerEntry *owner) noexcept {
    FIBER_ASSERT(record != nullptr);
    if (record->self.synced_owner == owner) {
        return;
    }
    PeerEntry *previous = record->self.synced_owner;
    if (previous != nullptr) {
        FIBER_ASSERT(previous->synced_owner_ref_count > 0);
        --previous->synced_owner_ref_count;
    }
    record->self.synced_owner = owner;
    if (owner != nullptr) {
        ++owner->synced_owner_ref_count;
    }
    if (previous != nullptr && previous->instance_epoch == 0 && previous->remote_ref_count == 0 &&
        previous->synced_owner_ref_count == 0) {
        destroy_peer(previous);
    }
}

ConcurrencyLimitStore::RemoteNodeRecord *ConcurrencyLimitStore::find_remote_node(TotalRecord &record,
                                                                                 const PeerEntry &peer) const noexcept {
    for (RemoteNodeRecord *node = record.remote_nodes.front(); node != nullptr;
         node = record.remote_nodes.next_of(*node)) {
        if (node->peer == &peer) {
            return node;
        }
    }
    return nullptr;
}

ConcurrencyLimitStore::RemoteNodeRecord *ConcurrencyLimitStore::create_remote_node(TotalRecord &record, PeerEntry &peer,
                                                                                   std::int64_t now_ms) noexcept {
    const std::size_t bytes = sizeof(RemoteNodeRecord);
    if (!budget_.try_reserve(bytes)) {
        for (std::size_t i = 0; i < options_.opportunistic_evict_batch; ++i) {
            RemoteNodeRecord *oldest = expire_list_.front();
            if (oldest == nullptr || oldest->expire_at_ms > now_ms) {
                break;
            }
            const bool allow_reclaim = oldest->parent != &record;
            remove_remote_node(oldest, allow_reclaim);
            if (budget_.try_reserve(bytes)) {
                goto reserved;
            }
        }
        return nullptr;
    }

reserved:
    auto *node = new (std::nothrow) RemoteNodeRecord();
    if (node == nullptr) {
        budget_.release(bytes);
        return nullptr;
    }
    node->parent = &record;
    node->peer = &peer;
    record.remote_nodes.push_back(*node);
    ++record.remote_node_count;
    peer.nodes.push_back(*node);
    ++peer.remote_ref_count;
    ++remote_node_count_;
    return node;
}

void ConcurrencyLimitStore::remove_remote_node(RemoteNodeRecord *node, bool allow_reclaim_parent) noexcept {
    FIBER_ASSERT(node != nullptr);
    TotalRecord *parent = node->parent;
    PeerEntry *peer = node->peer;
    FIBER_ASSERT(parent != nullptr);
    FIBER_ASSERT(peer != nullptr);
    FIBER_ASSERT(parent->remote_total >= node->count);
    FIBER_ASSERT(parent->remote_node_count > 0);
    FIBER_ASSERT(peer->remote_ref_count > 0);
    FIBER_ASSERT(remote_node_count_ > 0);

    parent->remote_total -= node->count;
    --parent->remote_node_count;
    --peer->remote_ref_count;
    --remote_node_count_;

    parent->remote_nodes.erase(*node);
    peer->nodes.erase(*node);
    expire_list_.erase(*node);

    delete node;
    budget_.release(sizeof(RemoteNodeRecord));

    if (allow_reclaim_parent) {
        maybe_reclaim_record(parent);
    }
}

void ConcurrencyLimitStore::clear_remote_nodes(TotalRecord &record) noexcept {
    while (RemoteNodeRecord *node = record.remote_nodes.front()) {
        remove_remote_node(node, /*allow_reclaim_parent=*/false);
    }
}

std::size_t ConcurrencyLimitStore::purge_peer_nodes(PeerEntry &peer) noexcept {
    std::size_t removed = 0;
    while (RemoteNodeRecord *node = peer.nodes.front()) {
        remove_remote_node(node, /*allow_reclaim_parent=*/true);
        ++removed;
    }
    return removed;
}

void ConcurrencyLimitStore::refresh_expiry(RemoteNodeRecord &node, std::int64_t now_ms) noexcept {
    node.expire_at_ms = saturating_add_i64(now_ms, options_.expire_ttl_millis);
    expire_list_.erase(node);
    expire_list_.push_back(node);
}

void ConcurrencyLimitStore::link_keepalive(TotalRecord &record) noexcept {
    if (record.keepalive_hook.linked()) {
        keepalive_list_.erase(record);
        keepalive_list_.push_back(record);
        return;
    }
    keepalive_list_.push_back(record);
    ++keepalive_count_;
}

void ConcurrencyLimitStore::unlink_keepalive(TotalRecord &record) noexcept {
    if (!record.keepalive_hook.linked()) {
        return;
    }
    keepalive_list_.erase(record);
    FIBER_ASSERT(keepalive_count_ > 0);
    --keepalive_count_;
}

std::expected<ConcurrencyRecordResult, ConcurrencyErrorCode> ConcurrencyLimitStore::apply_remote_record(
        std::string_view key, std::uint64_t key_hash, std::string_view peer_node_id, std::uint64_t instance_epoch,
        std::uint64_t seq, std::uint64_t proposed_count, std::uint64_t max_concurrency, std::int64_t now_ms) noexcept {
    if (!valid_key(key) || !valid_node_id(peer_node_id) || instance_epoch == 0 || seq == 0 || proposed_count == 0) {
        return std::unexpected(ConcurrencyErrorCode::InvalidRequest);
    }

    const std::uint64_t peer_hash = rate_limit_hash64(peer_node_id);
    PeerEntry *peer = find_peer(peer_node_id, peer_hash);
    if (peer != nullptr) {
        if (peer->instance_epoch != 0 && instance_epoch < peer->instance_epoch) {
            return std::unexpected(ConcurrencyErrorCode::StaleEpoch);
        }
        if (peer->instance_epoch != 0 && instance_epoch > peer->instance_epoch) {
            (void) purge_peer_nodes(*peer);
            peer->instance_epoch = instance_epoch;
        }
    }

    TotalRecord *record = find_record(key, key_hash);
    RemoteNodeRecord *node = (record != nullptr && peer != nullptr) ? find_remote_node(*record, *peer) : nullptr;
    if (node != nullptr && node->instance_epoch == instance_epoch && seq <= node->last_seq) {
        return ConcurrencyRecordResult{
                .decision = ConcurrencyDecision::Allowed,
                .current_total = record->owner_total(),
                .max_concurrency = max_concurrency,
        };
    }

    const std::uint64_t current_total = record != nullptr ? record->owner_total() : 0;
    const std::uint64_t old_count = node != nullptr ? node->count : 0;
    FIBER_ASSERT(current_total >= old_count);
    const std::uint64_t base_total = current_total - old_count;
    const std::uint64_t projected = saturating_add_u64(base_total, proposed_count);
    if (projected > max_concurrency) {
        return ConcurrencyRecordResult{
                .decision = ConcurrencyDecision::Denied,
                .current_total = current_total,
                .max_concurrency = max_concurrency,
        };
    }

    if (peer == nullptr) {
        peer = find_or_create_peer(peer_node_id, now_ms);
        if (peer == nullptr) {
            return std::unexpected(ConcurrencyErrorCode::CapacityExceeded);
        }
        // Eviction inside find_or_create_peer may have reclaimed an expired record; re-lookup safely.
        record = find_record(key, key_hash);
        node = record != nullptr ? find_remote_node(*record, *peer) : nullptr;
    }
    if (peer->instance_epoch == 0) {
        peer->instance_epoch = instance_epoch;
    }

    bool created_record = false;
    if (record == nullptr) {
        record = create_record(key, key_hash, now_ms);
        if (record == nullptr) {
            return std::unexpected(ConcurrencyErrorCode::CapacityExceeded);
        }
        created_record = true;
    }

    if (node == nullptr) {
        node = create_remote_node(*record, *peer, now_ms);
        if (node == nullptr) {
            if (created_record) {
                maybe_reclaim_record(record);
            }
            return std::unexpected(ConcurrencyErrorCode::CapacityExceeded);
        }
    }

    // Recompute projected total safely in case opportunistic eviction removed another expired peer on this record.
    const std::uint64_t updated_base = record->owner_total() - node->count;
    const std::uint64_t updated_projected = saturating_add_u64(updated_base, proposed_count);
    if (updated_projected > max_concurrency) {
        if (node->count == 0) {
            remove_remote_node(node, /*allow_reclaim_parent=*/true);
        }
        return ConcurrencyRecordResult{
                .decision = ConcurrencyDecision::Denied,
                .current_total = record->owner_total(),
                .max_concurrency = max_concurrency,
        };
    }

    record->remote_total = (record->remote_total - node->count) + proposed_count;
    node->count = proposed_count;
    node->instance_epoch = instance_epoch;
    node->last_seq = seq;
    refresh_expiry(*node, now_ms);

    return ConcurrencyRecordResult{
            .decision = ConcurrencyDecision::Allowed,
            .current_total = record->owner_total(),
            .max_concurrency = max_concurrency,
    };
}

std::expected<ConcurrencySyncResult, ConcurrencyErrorCode>
ConcurrencyLimitStore::apply_remote_sync(std::string_view key, std::uint64_t key_hash, std::string_view peer_node_id,
                                         std::uint64_t instance_epoch, std::uint64_t seq, std::uint64_t count,
                                         std::int64_t now_ms) noexcept {
    if (!valid_key(key) || !valid_node_id(peer_node_id) || instance_epoch == 0 || seq == 0) {
        return std::unexpected(ConcurrencyErrorCode::InvalidRequest);
    }

    const std::uint64_t peer_hash = rate_limit_hash64(peer_node_id);
    PeerEntry *peer = find_peer(peer_node_id, peer_hash);
    if (peer != nullptr) {
        if (peer->instance_epoch != 0 && instance_epoch < peer->instance_epoch) {
            const TotalRecord *existing = find_record(key, key_hash);
            return ConcurrencySyncResult{
                    .applied = false,
                    .stale = true,
                    .current_total = existing != nullptr ? existing->owner_total() : 0,
            };
        }
        if (peer->instance_epoch != 0 && instance_epoch > peer->instance_epoch) {
            (void) purge_peer_nodes(*peer);
            peer->instance_epoch = instance_epoch;
        }
    }

    if (count == 0) {
        TotalRecord *record = find_record(key, key_hash);
        if (record == nullptr || peer == nullptr) {
            return ConcurrencySyncResult{
                    .applied = true,
                    .stale = false,
                    .current_total = record != nullptr ? record->owner_total() : 0,
            };
        }
        RemoteNodeRecord *node = find_remote_node(*record, *peer);
        if (node == nullptr) {
            return ConcurrencySyncResult{
                    .applied = true,
                    .stale = false,
                    .current_total = record->owner_total(),
            };
        }
        if (node->instance_epoch == instance_epoch && seq <= node->last_seq) {
            return ConcurrencySyncResult{
                    .applied = false,
                    .stale = true,
                    .current_total = record->owner_total(),
            };
        }
        const std::uint64_t remaining = record->owner_total() - node->count;
        remove_remote_node(node, /*allow_reclaim_parent=*/true);
        return ConcurrencySyncResult{
                .applied = true,
                .stale = false,
                .current_total = remaining,
        };
    }

    if (peer == nullptr) {
        peer = find_or_create_peer(peer_node_id, now_ms);
        if (peer == nullptr) {
            return std::unexpected(ConcurrencyErrorCode::CapacityExceeded);
        }
    }
    if (peer->instance_epoch == 0) {
        peer->instance_epoch = instance_epoch;
    }

    TotalRecord *record = find_record(key, key_hash);
    bool created_record = false;
    if (record == nullptr) {
        record = create_record(key, key_hash, now_ms);
        if (record == nullptr) {
            return std::unexpected(ConcurrencyErrorCode::CapacityExceeded);
        }
        created_record = true;
    }

    RemoteNodeRecord *node = find_remote_node(*record, *peer);
    if (node != nullptr && node->instance_epoch == instance_epoch && seq <= node->last_seq) {
        return ConcurrencySyncResult{
                .applied = false,
                .stale = true,
                .current_total = record->owner_total(),
        };
    }

    if (node == nullptr) {
        node = create_remote_node(*record, *peer, now_ms);
        if (node == nullptr) {
            if (created_record) {
                maybe_reclaim_record(record);
            }
            return std::unexpected(ConcurrencyErrorCode::CapacityExceeded);
        }
    }

    record->remote_total = saturating_add_u64(record->remote_total - node->count, count);
    node->count = count;
    node->instance_epoch = instance_epoch;
    node->last_seq = seq;
    refresh_expiry(*node, now_ms);

    return ConcurrencySyncResult{
            .applied = true,
            .stale = false,
            .current_total = record->owner_total(),
    };
}

std::expected<LocalAcquirePlan, ConcurrencyErrorCode>
ConcurrencyLimitStore::begin_local_acquire(std::string_view key, std::uint64_t key_hash, std::uint64_t max_concurrency,
                                           bool is_local_owner, std::string_view target_owner_node_id,
                                           std::int64_t now_ms) noexcept {
    if (!valid_key(key)) {
        return std::unexpected(ConcurrencyErrorCode::InvalidRequest);
    }
    if (!is_local_owner && !valid_node_id(target_owner_node_id)) {
        return std::unexpected(ConcurrencyErrorCode::InvalidRequest);
    }

    if (is_local_owner) {
        TotalRecord *record = find_record(key, key_hash);
        std::optional<ConcurrencySyncAction> old_owner_reset;
        if (record != nullptr && record->self.synced_owner != nullptr) {
            old_owner_reset = build_sync_action(key, key_hash, record->self.synced_owner->node_id_view(), ++next_seq_,
                                                0, /*tracked_in_flight=*/false);
            set_synced_owner(record, nullptr);
            record->self.dirty = false;
            record->self.max_allowed_proposed = 0;
            unlink_keepalive(*record);
        }

        const std::uint64_t current_total = record != nullptr ? record->owner_total() : 0;
        if (max_concurrency == 0 || current_total >= max_concurrency) {
            maybe_reclaim_record(record);
            return LocalAcquirePlan{
                    .kind = LocalAcquirePlanKind::CompletedDenied,
                    .current_total = current_total,
                    .max_concurrency = max_concurrency,
                    .old_owner_reset = std::move(old_owner_reset),
            };
        }

        if (record == nullptr) {
            record = create_record(key, key_hash, now_ms);
            if (record == nullptr) {
                return std::unexpected(ConcurrencyErrorCode::CapacityExceeded);
            }
        }
        ++record->self.active_count;
        unlink_keepalive(*record);
        return LocalAcquirePlan{
                .kind = LocalAcquirePlanKind::CompletedAllowed,
                .current_total = record->owner_total(),
                .max_concurrency = max_concurrency,
                .old_owner_reset = std::move(old_owner_reset),
        };
    }

    // Caller path.
    if (max_concurrency == 0) {
        return LocalAcquirePlan{
                .kind = LocalAcquirePlanKind::CompletedDenied,
                .current_total = 0,
                .max_concurrency = 0,
        };
    }

    PeerEntry *target_peer = find_or_create_peer(target_owner_node_id, now_ms);
    if (target_peer == nullptr) {
        return std::unexpected(ConcurrencyErrorCode::CapacityExceeded);
    }

    TotalRecord *record = find_record(key, key_hash);
    if (record == nullptr) {
        record = create_record(key, key_hash, now_ms);
        if (record == nullptr) {
            return std::unexpected(ConcurrencyErrorCode::CapacityExceeded);
        }
    }

    // Transitioning Owner -> Caller: purge stale remote nodes immediately to free memory.
    if (record->remote_node_count > 0) {
        clear_remote_nodes(*record);
    }

    std::optional<ConcurrencySyncAction> old_owner_reset;
    if (record->self.synced_owner != nullptr && record->self.synced_owner != target_peer) {
        old_owner_reset = build_sync_action(key, key_hash, record->self.synced_owner->node_id_view(), ++next_seq_, 0,
                                            /*tracked_in_flight=*/false);
        set_synced_owner(record, target_peer);
        record->self.max_allowed_proposed = 0;
    }

    ++record->self.pending_count;
    const std::uint64_t seq = ++next_seq_;
    const std::uint64_t proposed = saturating_add_u64(record->self.active_count, record->self.pending_count);
    return LocalAcquirePlan{
            .kind = LocalAcquirePlanKind::NeedsRemoteRecord,
            .max_concurrency = max_concurrency,
            .seq = seq,
            .proposed_count = proposed,
            .old_owner_reset = std::move(old_owner_reset),
    };
}

std::optional<ConcurrencySyncAction>
ConcurrencyLimitStore::finish_remote_acquire(std::string_view key, std::uint64_t key_hash, RemoteAcquireOutcome outcome,
                                             std::string_view target_owner_node_id, std::int64_t now_ms,
                                             std::uint64_t proposed_count) noexcept {
    TotalRecord *record = find_record(key, key_hash);
    if (record == nullptr || record->self.pending_count == 0) {
        return std::nullopt;
    }

    --record->self.pending_count;
    PeerEntry *target_peer = valid_node_id(target_owner_node_id)
                                     ? find_peer(target_owner_node_id, rate_limit_hash64(target_owner_node_id))
                                     : nullptr;

    switch (outcome) {
        case RemoteAcquireOutcome::Allowed:
            ++record->self.active_count;
            record->self.last_synced_ms = now_ms;
            if (proposed_count > record->self.max_allowed_proposed) {
                record->self.max_allowed_proposed = proposed_count;
            }
            if (target_peer != nullptr) {
                set_synced_owner(record, target_peer);
            }
            if (record->self.synced_owner != nullptr) {
                link_keepalive(*record);
            }
            break;
        case RemoteAcquireOutcome::Denied:
            break;
        case RemoteAcquireOutcome::Failed:
            // Uncertain remote outcome (e.g. timeout): schedule a corrective sync of active_count so the Owner
            // does not retain a ghost count for the full TTL if it actually committed the record.
            if (record->self.synced_owner == nullptr && target_peer != nullptr) {
                set_synced_owner(record, target_peer);
            }
            if (record->self.synced_owner != nullptr) {
                record->self.dirty = true;
            }
            break;
    }

    if (record->self.pending_count == 0) {
        // When concurrent acquires overlapped and an earlier pending acquire was denied while a later acquire
        // with a higher proposed_count was allowed, the Owner holds an over-counted value until reconciled.
        if (record->self.max_allowed_proposed > record->self.active_count && record->self.synced_owner != nullptr) {
            record->self.dirty = true;
        }
        record->self.max_allowed_proposed = 0;
    }

    if (record->self.pending_count == 0 && record->self.dirty && !record->self.sync_in_flight &&
        record->self.synced_owner != nullptr) {
        record->self.dirty = false;
        record->self.sync_in_flight = true;
        return build_sync_action(key, key_hash, record->self.synced_owner->node_id_view(), ++next_seq_,
                                 record->self.active_count, /*tracked_in_flight=*/true);
    }

    if (record->self.active_count == 0 && record->self.pending_count == 0 && !record->self.dirty &&
        !record->self.sync_in_flight) {
        set_synced_owner(record, nullptr);
    }
    maybe_reclaim_record(record);
    return std::nullopt;
}

std::optional<ConcurrencySyncAction> ConcurrencyLimitStore::release_local(std::string_view key, std::uint64_t key_hash,
                                                                          bool is_local_owner,
                                                                          std::string_view target_owner_node_id,
                                                                          std::int64_t now_ms) noexcept {
    (void) target_owner_node_id;
    (void) now_ms;

    TotalRecord *record = find_record(key, key_hash);
    if (record == nullptr || record->self.active_count == 0) {
        return std::nullopt;
    }

    --record->self.active_count;
    if (record->self.active_count == 0) {
        unlink_keepalive(*record);
    }

    if (is_local_owner) {
        std::optional<ConcurrencySyncAction> old_owner_reset;
        if (record->self.synced_owner != nullptr) {
            old_owner_reset = build_sync_action(key, key_hash, record->self.synced_owner->node_id_view(), ++next_seq_,
                                                0, /*tracked_in_flight=*/false);
            set_synced_owner(record, nullptr);
            record->self.dirty = false;
            record->self.max_allowed_proposed = 0;
            unlink_keepalive(*record);
        }
        maybe_reclaim_record(record);
        return old_owner_reset;
    }

    // Caller path: never allocates; relies on previously interned synced_owner.
    if (record->self.synced_owner != nullptr) {
        record->self.dirty = true;
        if (record->self.pending_count == 0 && !record->self.sync_in_flight) {
            record->self.dirty = false;
            record->self.sync_in_flight = true;
            return build_sync_action(key, key_hash, record->self.synced_owner->node_id_view(), ++next_seq_,
                                     record->self.active_count, /*tracked_in_flight=*/true);
        }
        return std::nullopt;
    }

    maybe_reclaim_record(record);
    return std::nullopt;
}

std::optional<ConcurrencySyncAction> ConcurrencyLimitStore::finish_remote_sync(std::string_view key,
                                                                               std::uint64_t key_hash, bool succeeded,
                                                                               std::int64_t now_ms) noexcept {
    TotalRecord *record = find_record(key, key_hash);
    if (record == nullptr) {
        return std::nullopt;
    }

    record->self.sync_in_flight = false;
    if (succeeded) {
        record->self.last_synced_ms = now_ms;
        if (record->self.active_count > 0 && record->self.synced_owner != nullptr) {
            link_keepalive(*record);
        }
    }

    if (record->self.pending_count == 0 && record->self.dirty && record->self.synced_owner != nullptr) {
        record->self.dirty = false;
        record->self.sync_in_flight = true;
        return build_sync_action(key, key_hash, record->self.synced_owner->node_id_view(), ++next_seq_,
                                 record->self.active_count, /*tracked_in_flight=*/true);
    }

    if (record->self.active_count == 0 && record->self.pending_count == 0 && !record->self.dirty) {
        set_synced_owner(record, nullptr);
    }
    maybe_reclaim_record(record);
    return std::nullopt;
}

std::size_t ConcurrencyLimitStore::sweep_expired(std::int64_t now_ms, std::size_t max_batch) noexcept {
    std::size_t removed = 0;
    while (removed < max_batch) {
        RemoteNodeRecord *oldest = expire_list_.front();
        if (oldest == nullptr || oldest->expire_at_ms > now_ms) {
            break;
        }
        remove_remote_node(oldest, /*allow_reclaim_parent=*/true);
        ++removed;
    }
    return removed;
}

void ConcurrencyLimitStore::collect_due_keepalives(std::int64_t now_ms, std::int64_t keepalive_interval_ms,
                                                   std::size_t max_batch,
                                                   std::vector<ConcurrencySyncAction> &out_actions) noexcept {
    if (keepalive_interval_ms <= 0 || max_batch == 0 || keepalive_list_.empty()) {
        return;
    }
    const std::size_t scan_limit = std::min(keepalive_count_, max_batch * 4);
    TotalRecord *current = keepalive_list_.front();
    for (std::size_t scanned = 0; current != nullptr && scanned < scan_limit && out_actions.size() < max_batch;
         ++scanned) {
        TotalRecord *next = keepalive_list_.next_of(*current);
        if (current->self.active_count == 0 || current->self.synced_owner == nullptr) {
            unlink_keepalive(*current);
            current = next;
            continue;
        }
        if (now_ms - current->self.last_synced_ms < keepalive_interval_ms) {
            break;
        }
        if (current->self.pending_count == 0 && !current->self.sync_in_flight) {
            current->self.dirty = false;
            current->self.sync_in_flight = true;
            // Rotate to back so the next scan does not stall on this entry.
            link_keepalive(*current);
            auto action = build_sync_action(current->key_view(), current->key_hash,
                                            current->self.synced_owner->node_id_view(), ++next_seq_,
                                            current->self.active_count, /*tracked_in_flight=*/true);
            if (action) {
                out_actions.push_back(std::move(*action));
            }
        }
        current = next;
    }
}

std::size_t ConcurrencyLimitStore::purge_peer(std::string_view peer_node_id) noexcept {
    if (!valid_node_id(peer_node_id)) {
        return 0;
    }
    PeerEntry *peer = find_peer(peer_node_id, rate_limit_hash64(peer_node_id));
    if (peer == nullptr) {
        return 0;
    }
    const std::size_t removed = purge_peer_nodes(*peer);
    peer->instance_epoch = 0;
    if (peer->remote_ref_count == 0 && peer->synced_owner_ref_count == 0) {
        destroy_peer(peer);
    }
    return removed;
}

std::uint64_t ConcurrencyLimitStore::query_total(std::string_view key, std::uint64_t key_hash) const noexcept {
    const TotalRecord *record = find_record(key, key_hash);
    return record != nullptr ? record->owner_total() : 0;
}

std::uint64_t ConcurrencyLimitStore::query_local_active(std::string_view key, std::uint64_t key_hash) const noexcept {
    const TotalRecord *record = find_record(key, key_hash);
    return record != nullptr ? record->self.active_count : 0;
}

ConcurrencyStoreStats ConcurrencyLimitStore::stats() const noexcept {
    return ConcurrencyStoreStats{
            .record_count = record_count_,
            .remote_node_count = remote_node_count_,
            .peer_count = peer_count_,
            .keepalive_count = keepalive_count_,
            .used_bytes = budget_.used_bytes(),
            .cached_reserve_bytes = budget_.cached_reserve_bytes(),
    };
}

void ConcurrencyLimitStore::clear() noexcept {
    while (RemoteNodeRecord *node = expire_list_.front()) {
        remove_remote_node(node, /*allow_reclaim_parent=*/false);
    }
    if (record_buckets_ != nullptr) {
        for (std::size_t i = 0; i < record_bucket_count_; ++i) {
            while (TotalRecord *record = record_buckets_[i]) {
                set_synced_owner(record, nullptr);
                record->self.active_count = 0;
                record->self.pending_count = 0;
                record->self.sync_in_flight = false;
                record->self.dirty = false;
                destroy_record(record);
            }
        }
        const std::size_t record_bucket_bytes = record_bucket_count_ * sizeof(TotalRecord *);
        delete[] record_buckets_;
        budget_.release(record_bucket_bytes);
        record_buckets_ = nullptr;
        record_bucket_count_ = 0;
    }
    if (peer_buckets_ != nullptr) {
        for (std::size_t i = 0; i < peer_bucket_count_; ++i) {
            while (PeerEntry *peer = peer_buckets_[i]) {
                destroy_peer(peer);
            }
        }
        const std::size_t peer_bucket_bytes = peer_bucket_count_ * sizeof(PeerEntry *);
        delete[] peer_buckets_;
        budget_.release(peer_bucket_bytes);
        peer_buckets_ = nullptr;
        peer_bucket_count_ = 0;
    }
    FIBER_ASSERT(record_count_ == 0);
    FIBER_ASSERT(peer_count_ == 0);
    FIBER_ASSERT(remote_node_count_ == 0);
    FIBER_ASSERT(keepalive_count_ == 0);
    FIBER_ASSERT(expire_list_.empty());
    FIBER_ASSERT(keepalive_list_.empty());
    budget_.flush();
}

} // namespace fiber::ai_server
