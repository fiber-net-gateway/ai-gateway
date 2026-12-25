#ifndef FIBER_AI_SERVER_CONCURRENCY_LIMIT_COORDINATOR_H
#define FIBER_AI_SERVER_CONCURRENCY_LIMIT_COORDINATOR_H

#include "../observability/W3cTraceContext.h"
#include "ConcurrencyLimitService.h"
#include "RateLimitShardRing.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <fiber/async/Spawn.h>
#include <fiber/async/Task.h>
#include <fiber/async/WaitGroup.h>
#include <fiber/async/Watch.h>
#include <fiber/cat/MessageTrace.h>
#include <fiber/common/NonCopyable.h>
#include <fiber/common/NonMovable.h>
#include <fiber/common/mem/BufPool.h>

namespace fiber::ai_server {

class AiServerCatRequest;

struct ConcurrencyRemoteRecordRequest {
    std::string_view key;
    std::string_view caller_node_id;
    std::uint64_t instance_epoch = 0;
    std::uint64_t seq = 0;
    std::uint64_t proposed_count = 0;
    std::uint64_t max_concurrency = 0;
};

struct ConcurrencyRemoteSyncRequest {
    std::string_view key;
    std::string_view caller_node_id;
    std::uint64_t instance_epoch = 0;
    std::uint64_t seq = 0;
    std::uint64_t count = 0;
};

class ConcurrencyLimitRemoteTransport {
public:
    virtual ~ConcurrencyLimitRemoteTransport() = default;

    [[nodiscard]] virtual async::Task<std::expected<ConcurrencyRecordResult, ConcurrencyError>>
    record(const RateLimitNode &owner, const ConcurrencyRemoteRecordRequest &request,
           const cat::MessageTraceContext *cat_context = nullptr, const W3cTraceContext &w3c = {}) noexcept = 0;

    [[nodiscard]] virtual async::Task<std::expected<ConcurrencySyncResult, ConcurrencyError>>
    sync(const RateLimitNode &owner, const ConcurrencyRemoteSyncRequest &request,
         const cat::MessageTraceContext *cat_context = nullptr, const W3cTraceContext &w3c = {}) noexcept = 0;
};

class ConcurrencyPermit final : public common::NonCopyable {
public:
    ConcurrencyPermit() noexcept = default;
    ConcurrencyPermit(ConcurrencyPermit &&other) noexcept;
    ConcurrencyPermit &operator=(ConcurrencyPermit &&other) noexcept;
    ~ConcurrencyPermit() = default;

    [[nodiscard]] bool active() const noexcept { return active_; }
    [[nodiscard]] std::string_view key() const noexcept { return key_; }
    [[nodiscard]] const RateLimitNode &owner() const noexcept { return owner_; }

private:
    friend class ConcurrencyLimitCoordinator;

    ConcurrencyPermit(std::string key, RateLimitNode owner) noexcept :
        key_(std::move(key)), owner_(std::move(owner)), active_(true) {}

    std::string key_;
    RateLimitNode owner_;
    bool active_ = false;
};

struct ConcurrencyAcquireOutcome {
    ConcurrencyDecision decision = ConcurrencyDecision::Denied;
    std::uint64_t current_total = 0;
    std::uint64_t max_concurrency = 0;
    ConcurrencyPermit permit;
};

struct ConcurrencyCoordinatorOptions {
    std::uint64_t instance_epoch = 0; // 0 = auto-generate non-zero epoch
    std::int64_t keepalive_interval_millis = kDefaultConcurrencyKeepaliveMillis;
    std::chrono::milliseconds keepalive_scan_interval{60'000};
    std::size_t keepalive_max_batch_per_shard = 64;
    std::size_t sync_max_retries = 2;
    std::chrono::milliseconds sync_retry_delay{50};
};

[[nodiscard]] std::uint64_t generate_concurrency_instance_epoch() noexcept;

class ConcurrencyLimitCoordinator final : public common::NonCopyable, public common::NonMovable {
public:
    ConcurrencyLimitCoordinator(ConcurrencyLimitService &service, RateLimitShardRing &ring,
                                ConcurrencyLimitRemoteTransport *transport, std::string self_node_id = {},
                                ConcurrencyCoordinatorOptions options = {}) noexcept;
    ~ConcurrencyLimitCoordinator();

    [[nodiscard]] bool init() noexcept;
    [[nodiscard]] async::Task<void> shutdown() noexcept;

    [[nodiscard]] async::Task<std::expected<ConcurrencyAcquireOutcome, ConcurrencyError>>
    acquire(std::string_view key, std::uint64_t max_concurrency, AiServerCatRequest *cat_request = nullptr) noexcept;

    void release_async(ConcurrencyPermit &&permit, AiServerCatRequest *cat_request = nullptr) noexcept;
    [[nodiscard]] async::Task<void> release(ConcurrencyPermit &&permit,
                                            AiServerCatRequest *cat_request = nullptr) noexcept;
    [[nodiscard]] async::Task<void> release_and_wait(ConcurrencyPermit &&permit,
                                                     AiServerCatRequest *cat_request = nullptr) noexcept;

    [[nodiscard]] async::Task<std::size_t> trigger_keepalive_now() noexcept;

    [[nodiscard]] std::string_view self_node_id() const noexcept { return self_node_id_; }
    [[nodiscard]] std::uint64_t instance_epoch() const noexcept { return instance_epoch_; }

private:
    [[nodiscard]] std::optional<std::string> resolve_self_node_id() const noexcept;
    [[nodiscard]] std::optional<RateLimitNode>
    resolve_node(std::string_view node_id, const std::optional<RateLimitNode> &fallback) const noexcept;
    void schedule_sync(ConcurrencySyncAction action, std::optional<RateLimitNode> fallback_owner,
                       std::unique_ptr<mem::BufPool> cat_context_pool = nullptr,
                       std::optional<cat::MessageTraceContext> cat_context = std::nullopt,
                       std::optional<W3cTraceContext> w3c = {}) noexcept;
    [[nodiscard]] async::DetachedTask run_detached_release(std::string key, RateLimitNode original_owner,
                                                           std::unique_ptr<mem::BufPool> cat_context_pool,
                                                           std::optional<cat::MessageTraceContext> cat_context,
                                                           std::optional<W3cTraceContext> w3c) noexcept;
    [[nodiscard]] async::DetachedTask run_detached_sync(ConcurrencySyncAction action,
                                                        std::optional<RateLimitNode> fallback_owner,
                                                        std::unique_ptr<mem::BufPool> cat_context_pool,
                                                        std::optional<cat::MessageTraceContext> cat_context,
                                                        std::optional<W3cTraceContext> w3c) noexcept;
    [[nodiscard]] async::Task<std::expected<ConcurrencySyncResult, ConcurrencyError>>
    run_sync_chain(ConcurrencySyncAction action, std::optional<RateLimitNode> fallback_owner,
                   const cat::MessageTraceContext *cat_context = nullptr, const W3cTraceContext &w3c = {}) noexcept;
    [[nodiscard]] async::Task<std::expected<ConcurrencySyncResult, ConcurrencyError>>
    send_sync_with_retries(const RateLimitNode &owner, const ConcurrencySyncAction &action,
                           const cat::MessageTraceContext *cat_context, const W3cTraceContext &w3c) noexcept;
    [[nodiscard]] async::DetachedTask run_keepalive_loop() noexcept;
    [[nodiscard]] async::DetachedTask run_ring_watch_loop(std::shared_ptr<const RateLimitRingSnapshot> initial_ring,
                                                          async::Watch<std::uint64_t>::Subscriber updates,
                                                          std::uint64_t initial_update_version) noexcept;

    ConcurrencyLimitService *service_ = nullptr;
    RateLimitShardRing *ring_ = nullptr;
    ConcurrencyLimitRemoteTransport *transport_ = nullptr;
    std::string self_node_id_;
    ConcurrencyCoordinatorOptions options_;
    std::uint64_t instance_epoch_ = 0;
    async::Watch<bool> stop_{false};
    std::optional<async::Watch<bool>::Publisher> stop_publisher_;
    async::WaitGroup keepalive_tasks_;
    async::WaitGroup remote_syncs_;
    std::atomic<bool> stopping_{false};
    bool initialized_ = false;
};

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_CONCURRENCY_LIMIT_COORDINATOR_H
