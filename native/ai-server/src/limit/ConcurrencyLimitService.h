#ifndef FIBER_AI_SERVER_CONCURRENCY_LIMIT_SERVICE_H
#define FIBER_AI_SERVER_CONCURRENCY_LIMIT_SERVICE_H

#include "ConcurrencyLimitStore.h"
#include "ConcurrencyMemoryBudget.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include <fiber/async/Spawn.h>
#include <fiber/async/Task.h>
#include <fiber/async/WaitGroup.h>
#include <fiber/async/Watch.h>
#include <fiber/common/NonCopyable.h>
#include <fiber/common/NonMovable.h>
#include <fiber/event/EventLoopGroup.h>

namespace fiber::ai_server {

struct ConcurrencyServiceOptions {
    std::size_t max_memory_bytes = kDefaultConcurrencyMemoryBudgetBytes;
    ConcurrencyStoreOptions store;
    std::chrono::milliseconds sweep_interval{1000};
    std::size_t sweep_max_batch = 256;
};

class ConcurrencyLimitService final : public common::NonCopyable, public common::NonMovable {
public:
    ConcurrencyLimitService(event::EventLoopGroup &workers, ConcurrencyServiceOptions options = {});
    ~ConcurrencyLimitService();

    [[nodiscard]] bool init() noexcept;
    [[nodiscard]] async::Task<void> shutdown() noexcept;

    // Owner-side RPC handlers.
    [[nodiscard]] async::Task<std::expected<ConcurrencyRecordResult, ConcurrencyErrorCode>>
    apply_remote_record(std::string_view key, std::string_view peer_node_id, std::uint64_t instance_epoch,
                        std::uint64_t seq, std::uint64_t proposed_count, std::uint64_t max_concurrency) noexcept;

    [[nodiscard]] async::Task<std::expected<ConcurrencySyncResult, ConcurrencyErrorCode>>
    apply_remote_sync(std::string_view key, std::string_view peer_node_id, std::uint64_t instance_epoch,
                      std::uint64_t seq, std::uint64_t count) noexcept;

    // Unified Caller/Owner local lifecycle operations.
    [[nodiscard]] async::Task<std::expected<LocalAcquirePlan, ConcurrencyErrorCode>>
    begin_local_acquire(std::string_view key, std::uint64_t max_concurrency, bool is_local_owner,
                        std::string_view target_owner_node_id) noexcept;

    [[nodiscard]] async::Task<std::optional<ConcurrencySyncAction>>
    finish_remote_acquire(std::string_view key, RemoteAcquireOutcome outcome, std::string_view target_owner_node_id,
                          std::uint64_t proposed_count = 0) noexcept;

    [[nodiscard]] async::Task<std::optional<ConcurrencySyncAction>>
    release_local(std::string_view key, bool is_local_owner, std::string_view target_owner_node_id) noexcept;

    [[nodiscard]] async::Task<std::optional<ConcurrencySyncAction>> finish_remote_sync(std::string_view key,
                                                                                       bool succeeded) noexcept;

    // Maintenance and inspection across shards.
    [[nodiscard]] async::Task<std::vector<ConcurrencySyncAction>>
    collect_due_keepalives(std::int64_t keepalive_interval_ms, std::size_t max_batch_per_shard = 64) noexcept;

    [[nodiscard]] async::Task<std::size_t> purge_peer(std::string_view peer_node_id) noexcept;
    [[nodiscard]] async::Task<std::size_t> sweep_expired_now() noexcept;
    [[nodiscard]] async::Task<std::uint64_t> query_total(std::string_view key) noexcept;
    [[nodiscard]] async::Task<std::uint64_t> query_local_active(std::string_view key) noexcept;
    [[nodiscard]] async::Task<ConcurrencyStoreStats> stats() noexcept;

    [[nodiscard]] std::size_t shard_count() const noexcept { return shards_.size(); }
    [[nodiscard]] event::EventLoop &primary_loop() const noexcept { return *shards_[0]->loop; }
    [[nodiscard]] std::size_t shard_index_for(std::uint64_t key_hash) const noexcept {
        return static_cast<std::size_t>(key_hash % shards_.size());
    }
    [[nodiscard]] std::size_t budget_used_bytes() const noexcept { return budget_.used_bytes(); }
    [[nodiscard]] std::size_t budget_max_bytes() const noexcept { return budget_.max_bytes(); }

private:
    struct Shard final : public common::NonCopyable, public common::NonMovable {
        Shard(event::EventLoop &target_loop, ConcurrencyMemoryBudget &global_budget,
              ConcurrencyStoreOptions store_options) noexcept :
            loop(&target_loop), store(global_budget, store_options) {}

        event::EventLoop *loop = nullptr;
        ConcurrencyLimitStore store;
    };

    struct InFlightGuard final : public common::NonCopyable, public common::NonMovable {
        explicit InFlightGuard(async::WaitGroup &group) noexcept : group_(&group) { group_->add(); }
        ~InFlightGuard() { group_->done(); }

        async::WaitGroup *group_ = nullptr;
    };

    template<typename Fn>
    struct ShardCallAwaiter;

    template<typename Fn>
    [[nodiscard]] ShardCallAwaiter<Fn> call_on_shard(Shard &shard, Fn &&fn) noexcept;

    [[nodiscard]] async::DetachedTask run_shard_sweep(std::size_t shard_index) noexcept;

    event::EventLoopGroup *workers_ = nullptr;
    ConcurrencyServiceOptions options_;
    ConcurrencyMemoryBudget budget_;
    std::vector<std::unique_ptr<Shard>> shards_;
    async::Watch<bool> stop_{false};
    std::optional<async::Watch<bool>::Publisher> stop_publisher_;
    async::WaitGroup sweep_tasks_;
    async::WaitGroup in_flight_ops_;
    std::atomic<bool> stopping_{false};
    bool initialized_ = false;
};

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_CONCURRENCY_LIMIT_SERVICE_H
