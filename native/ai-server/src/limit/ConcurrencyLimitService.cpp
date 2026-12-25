#include "ConcurrencyLimitService.h"

#include "RateLimitHash.h"

#include <chrono>
#include <coroutine>
#include <optional>
#include <type_traits>
#include <utility>

#include <fiber/async/Sleep.h>
#include <fiber/async/WhenAny.h>
#include <fiber/common/Assert.h>
#include <fiber/event/EventLoop.h>

namespace fiber::ai_server {
namespace {

std::int64_t steady_now_millis(const event::EventLoop &loop) noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(loop.now().time_since_epoch()).count();
}

} // namespace

template<typename Fn>
struct ConcurrencyLimitService::ShardCallAwaiter {
    using Result = std::invoke_result_t<Fn &, ConcurrencyLimitStore &, std::int64_t>;

    event::EventLoop *target_loop = nullptr;
    ConcurrencyLimitStore *store = nullptr;
    event::EventLoop *caller_loop = nullptr;
    Fn fn;
    std::coroutine_handle<> handle{};
    event::EventLoop::NotifyEntry to_target{};
    event::EventLoop::NotifyEntry to_caller{};
    std::conditional_t<std::is_void_v<Result>, char, std::optional<Result>> result{};

    bool await_ready() noexcept {
        if (target_loop->in_loop()) {
            invoke();
            return true;
        }
        return false;
    }

    void await_suspend(std::coroutine_handle<> awaiting) noexcept {
        handle = awaiting;
        caller_loop = &event::EventLoop::current();
        target_loop->post<ShardCallAwaiter, &ShardCallAwaiter::to_target, &ShardCallAwaiter::on_target>(*this);
    }

    Result await_resume() noexcept {
        if constexpr (!std::is_void_v<Result>) {
            return std::move(*result);
        }
    }

    void invoke() noexcept {
        const std::int64_t now_ms = steady_now_millis(*target_loop);
        if constexpr (std::is_void_v<Result>) {
            fn(*store, now_ms);
        } else {
            result.emplace(fn(*store, now_ms));
        }
    }

    static void on_target(ShardCallAwaiter *self) noexcept {
        self->invoke();
        self->caller_loop->post<ShardCallAwaiter, &ShardCallAwaiter::to_caller, &ShardCallAwaiter::on_caller>(*self);
    }

    static void on_caller(ShardCallAwaiter *self) noexcept { self->handle.resume(); }
};

template<typename Fn>
ConcurrencyLimitService::ShardCallAwaiter<Fn> ConcurrencyLimitService::call_on_shard(Shard &shard, Fn &&fn) noexcept {
    return ShardCallAwaiter<Fn>{
            .target_loop = shard.loop,
            .store = &shard.store,
            .fn = std::forward<Fn>(fn),
    };
}

ConcurrencyLimitService::ConcurrencyLimitService(event::EventLoopGroup &workers, ConcurrencyServiceOptions options) :
    workers_(&workers), options_(options), budget_(options.max_memory_bytes) {
    FIBER_ASSERT(workers_->size() > 0);
    FIBER_ASSERT(options_.sweep_interval.count() > 0);
    FIBER_ASSERT(options_.sweep_max_batch > 0);
    shards_.reserve(workers_->size());
    for (std::size_t i = 0; i < workers_->size(); ++i) {
        shards_.push_back(std::make_unique<Shard>(workers_->at(i), budget_, options_.store));
    }
}

ConcurrencyLimitService::~ConcurrencyLimitService() {
    FIBER_ASSERT(!initialized_);
    FIBER_ASSERT(sweep_tasks_.empty());
    FIBER_ASSERT(in_flight_ops_.empty());
}

bool ConcurrencyLimitService::init() noexcept {
    if (initialized_) {
        return true;
    }
    stopping_.store(false, std::memory_order_release);
    if (!stop_publisher_) {
        stop_publisher_ = stop_.acquire_publisher();
        if (!stop_publisher_) {
            return false;
        }
    }
    stop_publisher_->publish(false);
    initialized_ = true;
    sweep_tasks_.add(shards_.size());
    for (std::size_t i = 0; i < shards_.size(); ++i) {
        async::spawn(*shards_[i]->loop, [this, i]() { return run_shard_sweep(i); });
    }
    return true;
}

async::Task<void> ConcurrencyLimitService::shutdown() noexcept {
    if (!initialized_) {
        co_return;
    }
    stopping_.store(true, std::memory_order_release);
    if (stop_publisher_) {
        stop_publisher_->publish(true);
    }
    co_await sweep_tasks_.join();
    co_await in_flight_ops_.join();
    for (const auto &shard: shards_) {
        co_await call_on_shard(*shard, [](ConcurrencyLimitStore &store, std::int64_t) noexcept { store.clear(); });
    }
    initialized_ = false;
}

async::DetachedTask ConcurrencyLimitService::run_shard_sweep(std::size_t shard_index) noexcept {
    Shard &shard = *shards_[shard_index];
    FIBER_ASSERT(shard.loop->in_loop());
    auto stop = stop_.subscribe();
    auto stop_snapshot = stop.current();
    while (!stop_snapshot.value || !*stop_snapshot.value) {
        auto result =
                co_await async::when_any([interval = options_.sweep_interval]() { return async::sleep(interval); },
                                         [&stop, version = stop_snapshot.version]() { return stop.next(version); });
        if (result.is<1>()) {
            std::move(result).get<1>();
            break;
        }
        std::move(result).get<0>();
        (void) shard.store.sweep_expired(steady_now_millis(*shard.loop), options_.sweep_max_batch);
        stop_snapshot = stop.current();
    }
    sweep_tasks_.done();
}

async::Task<std::expected<ConcurrencyRecordResult, ConcurrencyErrorCode>>
ConcurrencyLimitService::apply_remote_record(std::string_view key, std::string_view peer_node_id,
                                             std::uint64_t instance_epoch, std::uint64_t seq,
                                             std::uint64_t proposed_count, std::uint64_t max_concurrency) noexcept {
    if (!initialized_ || stopping_.load(std::memory_order_acquire)) {
        co_return std::unexpected(ConcurrencyErrorCode::Stopping);
    }
    InFlightGuard guard(in_flight_ops_);
    const std::uint64_t key_hash = rate_limit_hash64(key);
    Shard &shard = *shards_[shard_index_for(key_hash)];
    co_return co_await call_on_shard(shard,
                                     [key, key_hash, peer_node_id, instance_epoch, seq, proposed_count,
                                      max_concurrency](ConcurrencyLimitStore &store, std::int64_t now_ms) noexcept {
                                         return store.apply_remote_record(key, key_hash, peer_node_id, instance_epoch,
                                                                          seq, proposed_count, max_concurrency, now_ms);
                                     });
}

async::Task<std::expected<ConcurrencySyncResult, ConcurrencyErrorCode>>
ConcurrencyLimitService::apply_remote_sync(std::string_view key, std::string_view peer_node_id,
                                           std::uint64_t instance_epoch, std::uint64_t seq,
                                           std::uint64_t count) noexcept {
    if (!initialized_ || stopping_.load(std::memory_order_acquire)) {
        co_return std::unexpected(ConcurrencyErrorCode::Stopping);
    }
    InFlightGuard guard(in_flight_ops_);
    const std::uint64_t key_hash = rate_limit_hash64(key);
    Shard &shard = *shards_[shard_index_for(key_hash)];
    co_return co_await call_on_shard(shard, [key, key_hash, peer_node_id, instance_epoch, seq,
                                             count](ConcurrencyLimitStore &store, std::int64_t now_ms) noexcept {
        return store.apply_remote_sync(key, key_hash, peer_node_id, instance_epoch, seq, count, now_ms);
    });
}

async::Task<std::expected<LocalAcquirePlan, ConcurrencyErrorCode>>
ConcurrencyLimitService::begin_local_acquire(std::string_view key, std::uint64_t max_concurrency, bool is_local_owner,
                                             std::string_view target_owner_node_id) noexcept {
    if (!initialized_ || stopping_.load(std::memory_order_acquire)) {
        co_return std::unexpected(ConcurrencyErrorCode::Stopping);
    }
    InFlightGuard guard(in_flight_ops_);
    const std::uint64_t key_hash = rate_limit_hash64(key);
    Shard &shard = *shards_[shard_index_for(key_hash)];
    co_return co_await call_on_shard(shard, [key, key_hash, max_concurrency, is_local_owner, target_owner_node_id](
                                                    ConcurrencyLimitStore &store, std::int64_t now_ms) noexcept {
        return store.begin_local_acquire(key, key_hash, max_concurrency, is_local_owner, target_owner_node_id, now_ms);
    });
}

async::Task<std::optional<ConcurrencySyncAction>>
ConcurrencyLimitService::finish_remote_acquire(std::string_view key, RemoteAcquireOutcome outcome,
                                               std::string_view target_owner_node_id,
                                               std::uint64_t proposed_count) noexcept {
    if (!initialized_) {
        co_return std::nullopt;
    }
    InFlightGuard guard(in_flight_ops_);
    const std::uint64_t key_hash = rate_limit_hash64(key);
    Shard &shard = *shards_[shard_index_for(key_hash)];
    co_return co_await call_on_shard(shard, [key, key_hash, outcome, target_owner_node_id, proposed_count](
                                                    ConcurrencyLimitStore &store, std::int64_t now_ms) noexcept {
        return store.finish_remote_acquire(key, key_hash, outcome, target_owner_node_id, now_ms, proposed_count);
    });
}

async::Task<std::optional<ConcurrencySyncAction>>
ConcurrencyLimitService::release_local(std::string_view key, bool is_local_owner,
                                       std::string_view target_owner_node_id) noexcept {
    if (!initialized_) {
        co_return std::nullopt;
    }
    InFlightGuard guard(in_flight_ops_);
    const std::uint64_t key_hash = rate_limit_hash64(key);
    Shard &shard = *shards_[shard_index_for(key_hash)];
    co_return co_await call_on_shard(shard, [key, key_hash, is_local_owner, target_owner_node_id](
                                                    ConcurrencyLimitStore &store, std::int64_t now_ms) noexcept {
        return store.release_local(key, key_hash, is_local_owner, target_owner_node_id, now_ms);
    });
}

async::Task<std::optional<ConcurrencySyncAction>> ConcurrencyLimitService::finish_remote_sync(std::string_view key,
                                                                                              bool succeeded) noexcept {
    if (!initialized_) {
        co_return std::nullopt;
    }
    InFlightGuard guard(in_flight_ops_);
    const std::uint64_t key_hash = rate_limit_hash64(key);
    Shard &shard = *shards_[shard_index_for(key_hash)];
    co_return co_await call_on_shard(
            shard, [key, key_hash, succeeded](ConcurrencyLimitStore &store, std::int64_t now_ms) noexcept {
                return store.finish_remote_sync(key, key_hash, succeeded, now_ms);
            });
}

async::Task<std::vector<ConcurrencySyncAction>>
ConcurrencyLimitService::collect_due_keepalives(std::int64_t keepalive_interval_ms,
                                                std::size_t max_batch_per_shard) noexcept {
    std::vector<ConcurrencySyncAction> all_actions;
    if (!initialized_ || stopping_.load(std::memory_order_acquire)) {
        co_return all_actions;
    }
    InFlightGuard guard(in_flight_ops_);
    for (const auto &shard: shards_) {
        auto shard_actions =
                co_await call_on_shard(*shard, [keepalive_interval_ms, max_batch_per_shard](
                                                       ConcurrencyLimitStore &store, std::int64_t now_ms) noexcept {
                    std::vector<ConcurrencySyncAction> actions;
                    store.collect_due_keepalives(now_ms, keepalive_interval_ms, max_batch_per_shard, actions);
                    return actions;
                });
        for (auto &action: shard_actions) {
            all_actions.push_back(std::move(action));
        }
    }
    co_return all_actions;
}

async::Task<std::size_t> ConcurrencyLimitService::purge_peer(std::string_view peer_node_id) noexcept {
    if (!initialized_ || stopping_.load(std::memory_order_acquire)) {
        co_return 0;
    }
    InFlightGuard guard(in_flight_ops_);
    std::size_t removed = 0;
    for (const auto &shard: shards_) {
        removed += co_await call_on_shard(*shard, [peer_node_id](ConcurrencyLimitStore &store, std::int64_t) noexcept {
            return store.purge_peer(peer_node_id);
        });
    }
    co_return removed;
}

async::Task<std::size_t> ConcurrencyLimitService::sweep_expired_now() noexcept {
    if (!initialized_ || stopping_.load(std::memory_order_acquire)) {
        co_return 0;
    }
    InFlightGuard guard(in_flight_ops_);
    std::size_t removed = 0;
    for (const auto &shard: shards_) {
        removed += co_await call_on_shard(*shard, [max_batch = options_.sweep_max_batch](ConcurrencyLimitStore &store,
                                                                                         std::int64_t now_ms) noexcept {
            return store.sweep_expired(now_ms, max_batch);
        });
    }
    co_return removed;
}

async::Task<std::uint64_t> ConcurrencyLimitService::query_total(std::string_view key) noexcept {
    if (!initialized_) {
        co_return 0;
    }
    InFlightGuard guard(in_flight_ops_);
    const std::uint64_t key_hash = rate_limit_hash64(key);
    Shard &shard = *shards_[shard_index_for(key_hash)];
    co_return co_await call_on_shard(shard, [key, key_hash](ConcurrencyLimitStore &store, std::int64_t) noexcept {
        return store.query_total(key, key_hash);
    });
}

async::Task<std::uint64_t> ConcurrencyLimitService::query_local_active(std::string_view key) noexcept {
    if (!initialized_) {
        co_return 0;
    }
    InFlightGuard guard(in_flight_ops_);
    const std::uint64_t key_hash = rate_limit_hash64(key);
    Shard &shard = *shards_[shard_index_for(key_hash)];
    co_return co_await call_on_shard(shard, [key, key_hash](ConcurrencyLimitStore &store, std::int64_t) noexcept {
        return store.query_local_active(key, key_hash);
    });
}

async::Task<ConcurrencyStoreStats> ConcurrencyLimitService::stats() noexcept {
    ConcurrencyStoreStats total;
    if (!initialized_) {
        co_return total;
    }
    InFlightGuard guard(in_flight_ops_);
    for (const auto &shard: shards_) {
        const ConcurrencyStoreStats current = co_await call_on_shard(
                *shard, [](ConcurrencyLimitStore &store, std::int64_t) noexcept { return store.stats(); });
        total.record_count += current.record_count;
        total.remote_node_count += current.remote_node_count;
        total.peer_count += current.peer_count;
        total.keepalive_count += current.keepalive_count;
        total.used_bytes += current.used_bytes;
        total.cached_reserve_bytes += current.cached_reserve_bytes;
    }
    co_return total;
}

} // namespace fiber::ai_server
