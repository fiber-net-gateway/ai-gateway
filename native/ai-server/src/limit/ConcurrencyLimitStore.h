#ifndef FIBER_AI_SERVER_CONCURRENCY_LIMIT_STORE_H
#define FIBER_AI_SERVER_CONCURRENCY_LIMIT_STORE_H

#include "ConcurrencyMemoryBudget.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fiber/common/IntrusiveList.h>
#include <fiber/common/NonCopyable.h>
#include <fiber/common/NonMovable.h>

namespace fiber::ai_server {

inline constexpr std::int64_t kDefaultConcurrencyExpireMillis = 5LL * 60LL * 1000LL;
inline constexpr std::int64_t kDefaultConcurrencyKeepaliveMillis = 150LL * 1000LL;
inline constexpr std::size_t kDefaultConcurrencyMaxKeyBytes = 512;
inline constexpr std::size_t kDefaultConcurrencyMaxNodeIdBytes = 128;
inline constexpr std::size_t kDefaultConcurrencyOpportunisticEvictBatch = 32;

enum class ConcurrencyDecision : std::uint8_t {
    Allowed,
    Denied,
};

enum class ConcurrencyErrorCode : std::uint8_t {
    RingUnavailable,
    CapacityExceeded,
    InvalidRequest,
    OwnerRequestFailed,
    Stopping,
    StaleEpoch,
};

[[nodiscard]] inline constexpr std::string_view concurrency_error_name(ConcurrencyErrorCode code) noexcept {
    switch (code) {
        case ConcurrencyErrorCode::RingUnavailable:
            return "ring_unavailable";
        case ConcurrencyErrorCode::CapacityExceeded:
            return "capacity_exceeded";
        case ConcurrencyErrorCode::InvalidRequest:
            return "invalid_request";
        case ConcurrencyErrorCode::OwnerRequestFailed:
            return "owner_request_failed";
        case ConcurrencyErrorCode::Stopping:
            return "stopping";
        case ConcurrencyErrorCode::StaleEpoch:
            return "stale_epoch";
    }
    return "unknown_error";
}

struct ConcurrencyError {
    ConcurrencyErrorCode code = ConcurrencyErrorCode::InvalidRequest;
    int status_code = 0;
};

struct ConcurrencyRecordResult {
    ConcurrencyDecision decision = ConcurrencyDecision::Denied;
    std::uint64_t current_total = 0;
    std::uint64_t max_concurrency = 0;
};

struct ConcurrencySyncResult {
    bool applied = false;
    bool stale = false;
    std::uint64_t current_total = 0;
};

struct ConcurrencyStoreOptions {
    std::int64_t expire_ttl_millis = kDefaultConcurrencyExpireMillis;
    std::size_t max_key_bytes = kDefaultConcurrencyMaxKeyBytes;
    std::size_t max_node_id_bytes = kDefaultConcurrencyMaxNodeIdBytes;
    std::size_t opportunistic_evict_batch = kDefaultConcurrencyOpportunisticEvictBatch;
};

struct ConcurrencyStoreStats {
    std::size_t record_count = 0;
    std::size_t remote_node_count = 0;
    std::size_t peer_count = 0;
    std::size_t keepalive_count = 0;
    std::size_t used_bytes = 0;
    std::size_t cached_reserve_bytes = 0;
};

struct ConcurrencySyncAction {
    std::string key;
    std::uint64_t key_hash = 0;
    std::string owner_node_id;
    std::uint64_t seq = 0;
    std::uint64_t count = 0;
    bool tracked_in_flight = true;
};

enum class LocalAcquirePlanKind : std::uint8_t {
    CompletedAllowed,
    CompletedDenied,
    NeedsRemoteRecord,
};

struct LocalAcquirePlan {
    LocalAcquirePlanKind kind = LocalAcquirePlanKind::CompletedDenied;
    std::uint64_t current_total = 0;
    std::uint64_t max_concurrency = 0;
    std::uint64_t seq = 0;
    std::uint64_t proposed_count = 0;
    std::optional<ConcurrencySyncAction> old_owner_reset;
};

enum class RemoteAcquireOutcome : std::uint8_t {
    Allowed,
    Denied,
    Failed,
};

class ConcurrencyLimitStore final : public common::NonCopyable, public common::NonMovable {
public:
    ConcurrencyLimitStore(ConcurrencyMemoryBudget &global_budget, ConcurrencyStoreOptions options = {}) noexcept;
    ~ConcurrencyLimitStore();

    // Owner-side handlers for remote Caller messages.
    [[nodiscard]] std::expected<ConcurrencyRecordResult, ConcurrencyErrorCode>
    apply_remote_record(std::string_view key, std::uint64_t key_hash, std::string_view peer_node_id,
                        std::uint64_t instance_epoch, std::uint64_t seq, std::uint64_t proposed_count,
                        std::uint64_t max_concurrency, std::int64_t now_ms) noexcept;

    [[nodiscard]] std::expected<ConcurrencySyncResult, ConcurrencyErrorCode>
    apply_remote_sync(std::string_view key, std::uint64_t key_hash, std::string_view peer_node_id,
                      std::uint64_t instance_epoch, std::uint64_t seq, std::uint64_t count,
                      std::int64_t now_ms) noexcept;

    // Unified local request lifecycle (behaves as Owner when is_local_owner == true, else Caller).
    [[nodiscard]] std::expected<LocalAcquirePlan, ConcurrencyErrorCode>
    begin_local_acquire(std::string_view key, std::uint64_t key_hash, std::uint64_t max_concurrency,
                        bool is_local_owner, std::string_view target_owner_node_id, std::int64_t now_ms) noexcept;

    [[nodiscard]] std::optional<ConcurrencySyncAction>
    finish_remote_acquire(std::string_view key, std::uint64_t key_hash, RemoteAcquireOutcome outcome,
                          std::string_view target_owner_node_id, std::int64_t now_ms,
                          std::uint64_t proposed_count = 0) noexcept;

    [[nodiscard]] std::optional<ConcurrencySyncAction> release_local(std::string_view key, std::uint64_t key_hash,
                                                                     bool is_local_owner,
                                                                     std::string_view target_owner_node_id,
                                                                     std::int64_t now_ms) noexcept;

    [[nodiscard]] std::optional<ConcurrencySyncAction> finish_remote_sync(std::string_view key, std::uint64_t key_hash,
                                                                          bool succeeded, std::int64_t now_ms) noexcept;

    // Maintenance and inspection.
    [[nodiscard]] std::size_t sweep_expired(std::int64_t now_ms, std::size_t max_batch = 256) noexcept;
    void collect_due_keepalives(std::int64_t now_ms, std::int64_t keepalive_interval_ms, std::size_t max_batch,
                                std::vector<ConcurrencySyncAction> &out_actions) noexcept;
    [[nodiscard]] std::size_t purge_peer(std::string_view peer_node_id) noexcept;
    [[nodiscard]] std::uint64_t query_total(std::string_view key, std::uint64_t key_hash) const noexcept;
    [[nodiscard]] std::uint64_t query_local_active(std::string_view key, std::uint64_t key_hash) const noexcept;
    [[nodiscard]] ConcurrencyStoreStats stats() const noexcept;
    void clear() noexcept;

private:
    struct TotalRecord;
    struct PeerEntry;

    struct RemoteNodeRecord {
        TotalRecord *parent = nullptr;
        PeerEntry *peer = nullptr;
        std::uint64_t instance_epoch = 0;
        std::uint64_t last_seq = 0;
        std::uint64_t count = 0;
        std::int64_t expire_at_ms = 0;

        common::IntrusiveListHook key_hook;
        common::IntrusiveListHook peer_hook;
        common::IntrusiveListHook expire_hook;
    };

    struct LocalSelfState {
        std::uint64_t active_count = 0;
        std::uint64_t pending_count = 0;
        std::uint64_t max_allowed_proposed = 0;
        std::int64_t last_synced_ms = 0;
        PeerEntry *synced_owner = nullptr;
        bool dirty = false;
        bool sync_in_flight = false;
    };

    using KeyRemoteList = common::IntrusiveList<RemoteNodeRecord, offsetof(RemoteNodeRecord, key_hook)>;
    using PeerRemoteList = common::IntrusiveList<RemoteNodeRecord, offsetof(RemoteNodeRecord, peer_hook)>;
    using ExpireList = common::IntrusiveList<RemoteNodeRecord, offsetof(RemoteNodeRecord, expire_hook)>;

    struct PeerEntry {
        PeerEntry *hash_next = nullptr;
        std::uint64_t node_id_hash = 0;
        std::uint32_t peer_id = 0;
        std::uint32_t node_id_len = 0;
        std::uint64_t instance_epoch = 0;
        std::uint32_t remote_ref_count = 0;
        std::uint32_t synced_owner_ref_count = 0;
        PeerRemoteList nodes;

        [[nodiscard]] char *node_id_data() noexcept { return reinterpret_cast<char *>(this) + sizeof(PeerEntry); }
        [[nodiscard]] const char *node_id_data() const noexcept {
            return reinterpret_cast<const char *>(this) + sizeof(PeerEntry);
        }
        [[nodiscard]] std::string_view node_id_view() const noexcept {
            return std::string_view(node_id_data(), node_id_len);
        }
    };

    struct TotalRecord {
        TotalRecord *hash_next = nullptr;
        std::uint64_t key_hash = 0;
        std::uint64_t remote_total = 0;
        std::uint32_t key_len = 0;
        std::uint32_t remote_node_count = 0;
        LocalSelfState self;
        KeyRemoteList remote_nodes;
        common::IntrusiveListHook keepalive_hook;

        [[nodiscard]] char *key_data() noexcept { return reinterpret_cast<char *>(this) + sizeof(TotalRecord); }
        [[nodiscard]] const char *key_data() const noexcept {
            return reinterpret_cast<const char *>(this) + sizeof(TotalRecord);
        }
        [[nodiscard]] std::string_view key_view() const noexcept { return std::string_view(key_data(), key_len); }
        [[nodiscard]] std::uint64_t owner_total() const noexcept { return self.active_count + remote_total; }
        [[nodiscard]] bool can_reclaim() const noexcept {
            return self.active_count == 0 && self.pending_count == 0 && !self.sync_in_flight &&
                   self.synced_owner == nullptr && remote_node_count == 0;
        }
    };

    using KeepaliveList = common::IntrusiveList<TotalRecord, offsetof(TotalRecord, keepalive_hook)>;

    [[nodiscard]] bool valid_key(std::string_view key) const noexcept;
    [[nodiscard]] bool valid_node_id(std::string_view node_id) const noexcept;
    [[nodiscard]] bool reserve_with_eviction(std::size_t bytes, std::int64_t now_ms) noexcept;

    [[nodiscard]] bool ensure_record_buckets(std::int64_t now_ms) noexcept;
    void maybe_grow_record_buckets(std::int64_t now_ms) noexcept;
    [[nodiscard]] bool ensure_peer_buckets(std::int64_t now_ms) noexcept;
    void maybe_grow_peer_buckets(std::int64_t now_ms) noexcept;

    [[nodiscard]] TotalRecord *find_record(std::string_view key, std::uint64_t key_hash) const noexcept;
    [[nodiscard]] TotalRecord *create_record(std::string_view key, std::uint64_t key_hash,
                                             std::int64_t now_ms) noexcept;
    void destroy_record(TotalRecord *record) noexcept;
    void maybe_reclaim_record(TotalRecord *record) noexcept;

    [[nodiscard]] PeerEntry *find_peer(std::string_view node_id, std::uint64_t node_id_hash) const noexcept;
    [[nodiscard]] PeerEntry *find_or_create_peer(std::string_view node_id, std::int64_t now_ms) noexcept;
    void destroy_peer(PeerEntry *peer) noexcept;
    void set_synced_owner(TotalRecord *record, PeerEntry *owner) noexcept;

    [[nodiscard]] RemoteNodeRecord *find_remote_node(TotalRecord &record, const PeerEntry &peer) const noexcept;
    [[nodiscard]] RemoteNodeRecord *create_remote_node(TotalRecord &record, PeerEntry &peer,
                                                       std::int64_t now_ms) noexcept;
    void remove_remote_node(RemoteNodeRecord *node, bool allow_reclaim_parent) noexcept;
    void clear_remote_nodes(TotalRecord &record) noexcept;
    std::size_t purge_peer_nodes(PeerEntry &peer) noexcept;

    void refresh_expiry(RemoteNodeRecord &node, std::int64_t now_ms) noexcept;
    void link_keepalive(TotalRecord &record) noexcept;
    void unlink_keepalive(TotalRecord &record) noexcept;

    [[nodiscard]] static std::size_t total_record_alloc_bytes(std::size_t key_len) noexcept;
    [[nodiscard]] static std::size_t peer_entry_alloc_bytes(std::size_t node_id_len) noexcept;
    [[nodiscard]] static std::optional<ConcurrencySyncAction>
    build_sync_action(std::string_view key, std::uint64_t key_hash, std::string_view owner_node_id, std::uint64_t seq,
                      std::uint64_t count, bool tracked_in_flight) noexcept;

    LocalConcurrencyMemoryBudget budget_;
    ConcurrencyStoreOptions options_;

    TotalRecord **record_buckets_ = nullptr;
    std::size_t record_bucket_count_ = 0;
    std::size_t record_count_ = 0;

    PeerEntry **peer_buckets_ = nullptr;
    std::size_t peer_bucket_count_ = 0;
    std::size_t peer_count_ = 0;
    std::uint32_t next_peer_id_ = 1;
    std::uint64_t next_seq_ = 0;

    std::size_t remote_node_count_ = 0;
    std::size_t keepalive_count_ = 0;
    ExpireList expire_list_;
    KeepaliveList keepalive_list_;
};

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_CONCURRENCY_LIMIT_STORE_H
