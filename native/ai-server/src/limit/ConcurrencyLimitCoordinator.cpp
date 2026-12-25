#include "ConcurrencyLimitCoordinator.h"

#include "../observability/AiServerCatRequest.h"

#include <array>
#include <charconv>
#include <chrono>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fiber/async/Sleep.h>
#include <fiber/async/WhenAny.h>
#include <fiber/cat/Event.h>
#include <fiber/cat/Status.h>
#include <fiber/cat/Transaction.h>
#include <fiber/common/Assert.h>

namespace fiber::ai_server {
namespace {

std::string_view concurrency_error_status(ConcurrencyErrorCode code) noexcept { return concurrency_error_name(code); }

template<typename Message, typename Integer>
void add_cat_integer(Message *message, std::string_view key, Integer value) noexcept {
    if (!message) {
        return;
    }
    std::array<char, std::numeric_limits<Integer>::digits10 + 3> buffer{};
    const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    if (converted.ec == std::errc{}) {
        (void) message->add_data(
                key, std::string_view(buffer.data(), static_cast<std::size_t>(converted.ptr - buffer.data())));
    }
}

template<typename Message>
void add_cat_remote_endpoint(Message *message, const RateLimitNode &owner) noexcept {
    if (!message) {
        return;
    }
    (void) message->add_data("owner", owner.node_id);
    if (owner.host.empty() || owner.port == 0) {
        return;
    }
    std::array<char, 80> buffer{};
    if (owner.host.size() + 7 <= buffer.size()) {
        std::memcpy(buffer.data(), owner.host.data(), owner.host.size());
        buffer[owner.host.size()] = ':';
        const auto converted =
                std::to_chars(buffer.data() + owner.host.size() + 1, buffer.data() + buffer.size(), owner.port);
        if (converted.ec == std::errc{}) {
            (void) message->add_data(
                    "remote", std::string_view(buffer.data(), static_cast<std::size_t>(converted.ptr - buffer.data())));
        }
        return;
    }
    std::string endpoint;
    endpoint.reserve(owner.host.size() + 7);
    endpoint.append(owner.host);
    endpoint.push_back(':');
    endpoint.append(std::to_string(owner.port));
    (void) message->add_data("remote", endpoint);
}

std::optional<cat::Event> start_concurrency_event(AiServerCatRequest *cat_request, std::string_view type,
                                                  std::string_view name) noexcept {
    if (!cat_request) {
        return std::nullopt;
    }
    auto event = cat_request->start_event(type, name);
    if (!event) {
        return std::nullopt;
    }
    return std::move(*event);
}

std::optional<cat::Transaction> start_concurrency_transaction(AiServerCatRequest *cat_request, std::string_view type,
                                                              std::string_view name) noexcept {
    if (!cat_request) {
        return std::nullopt;
    }
    auto transaction = cat_request->start_transaction(type, name);
    if (!transaction) {
        return std::nullopt;
    }
    return std::move(*transaction);
}

} // namespace

std::uint64_t generate_concurrency_instance_epoch() noexcept {
    static std::atomic<std::uint64_t> last_epoch{0};
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    std::uint64_t candidate =
            now.count() > 0
                    ? static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count())
                    : 1ULL;
    if (candidate == 0) {
        candidate = 1ULL;
    }
    std::uint64_t prev = last_epoch.load(std::memory_order_relaxed);
    for (;;) {
        const std::uint64_t next = candidate > prev ? candidate : (prev + 1ULL);
        if (last_epoch.compare_exchange_weak(prev, next, std::memory_order_relaxed)) {
            return next;
        }
    }
}

ConcurrencyPermit::ConcurrencyPermit(ConcurrencyPermit &&other) noexcept :
    key_(std::move(other.key_)), owner_(std::move(other.owner_)), active_(other.active_) {
    other.active_ = false;
}

ConcurrencyPermit &ConcurrencyPermit::operator=(ConcurrencyPermit &&other) noexcept {
    if (this != &other) {
        key_ = std::move(other.key_);
        owner_ = std::move(other.owner_);
        active_ = other.active_;
        other.active_ = false;
    }
    return *this;
}

ConcurrencyLimitCoordinator::ConcurrencyLimitCoordinator(ConcurrencyLimitService &service, RateLimitShardRing &ring,
                                                         ConcurrencyLimitRemoteTransport *transport,
                                                         std::string self_node_id,
                                                         ConcurrencyCoordinatorOptions options) noexcept :
    service_(&service), ring_(&ring), transport_(transport), self_node_id_(std::move(self_node_id)), options_(options),
    instance_epoch_(options.instance_epoch != 0 ? options.instance_epoch : generate_concurrency_instance_epoch()) {
    FIBER_ASSERT(options_.keepalive_interval_millis > 0);
    FIBER_ASSERT(options_.keepalive_scan_interval.count() > 0);
    FIBER_ASSERT(options_.keepalive_max_batch_per_shard > 0);
}

ConcurrencyLimitCoordinator::~ConcurrencyLimitCoordinator() {
    FIBER_ASSERT(!initialized_);
    FIBER_ASSERT(keepalive_tasks_.empty());
    FIBER_ASSERT(remote_syncs_.empty());
}

bool ConcurrencyLimitCoordinator::init() noexcept {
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
    auto ring_updates = ring_->subscribe_updates();
    const std::uint64_t initial_update_version = ring_updates.current().version;
    auto initial_ring = ring_->snapshot();
    keepalive_tasks_.add(2);
    async::spawn(service_->primary_loop(), [this]() { return run_keepalive_loop(); });
    async::spawn(service_->primary_loop(), [this, initial_ring = std::move(initial_ring),
                                            updates = std::move(ring_updates), initial_update_version]() mutable {
        return run_ring_watch_loop(std::move(initial_ring), std::move(updates), initial_update_version);
    });
    return true;
}

async::Task<void> ConcurrencyLimitCoordinator::shutdown() noexcept {
    if (!initialized_) {
        co_return;
    }
    stopping_.store(true, std::memory_order_release);
    if (stop_publisher_) {
        stop_publisher_->publish(true);
    }
    co_await keepalive_tasks_.join();
    co_await remote_syncs_.join();
    initialized_ = false;
}

std::optional<std::string> ConcurrencyLimitCoordinator::resolve_self_node_id() const noexcept {
    if (!self_node_id_.empty()) {
        return self_node_id_;
    }
    return ring_->local_node_id();
}

std::optional<RateLimitNode>
ConcurrencyLimitCoordinator::resolve_node(std::string_view node_id,
                                          const std::optional<RateLimitNode> &fallback) const noexcept {
    if (const auto snap = ring_->snapshot()) {
        for (const RateLimitNode &node: snap->nodes) {
            if (node.node_id == node_id) {
                return node;
            }
        }
    }
    if (fallback && fallback->node_id == node_id) {
        return fallback;
    }
    return std::nullopt;
}

void ConcurrencyLimitCoordinator::schedule_sync(ConcurrencySyncAction action,
                                                std::optional<RateLimitNode> fallback_owner,
                                                std::unique_ptr<mem::BufPool> cat_context_pool,
                                                std::optional<cat::MessageTraceContext> cat_context,
                                                std::optional<W3cTraceContext> w3c) noexcept {
    if (!initialized_ || stopping_.load(std::memory_order_acquire)) {
        return;
    }
    remote_syncs_.add();
    async::spawn(service_->primary_loop(),
                 [this, action = std::move(action), fallback_owner = std::move(fallback_owner),
                  cat_context_pool = std::move(cat_context_pool), cat_context = std::move(cat_context),
                  w3c = std::move(w3c)]() mutable {
                     return run_detached_sync(std::move(action), std::move(fallback_owner), std::move(cat_context_pool),
                                              std::move(cat_context), std::move(w3c));
                 });
}

async::DetachedTask ConcurrencyLimitCoordinator::run_detached_release(
        std::string key, RateLimitNode original_owner, std::unique_ptr<mem::BufPool> cat_context_pool,
        std::optional<cat::MessageTraceContext> cat_context, std::optional<W3cTraceContext> w3c) noexcept {
    const auto current_owner = ring_->locate_key(key);
    const bool is_local_owner = current_owner && current_owner->local;
    auto action = co_await service_->release_local(
            key, is_local_owner, current_owner ? std::string_view(current_owner->node_id) : std::string_view{});
    if (action) {
        (void) co_await run_sync_chain(std::move(*action), std::move(original_owner),
                                       cat_context ? &*cat_context : nullptr, w3c ? *w3c : W3cTraceContext{});
    }
    (void) cat_context_pool;
    remote_syncs_.done();
}

async::DetachedTask ConcurrencyLimitCoordinator::run_detached_sync(ConcurrencySyncAction action,
                                                                   std::optional<RateLimitNode> fallback_owner,
                                                                   std::unique_ptr<mem::BufPool> cat_context_pool,
                                                                   std::optional<cat::MessageTraceContext> cat_context,
                                                                   std::optional<W3cTraceContext> w3c) noexcept {
    (void) co_await run_sync_chain(std::move(action), std::move(fallback_owner), cat_context ? &*cat_context : nullptr,
                                   w3c ? *w3c : W3cTraceContext{});
    (void) cat_context_pool;
    remote_syncs_.done();
}

async::Task<std::expected<ConcurrencySyncResult, ConcurrencyError>>
ConcurrencyLimitCoordinator::send_sync_with_retries(const RateLimitNode &owner, const ConcurrencySyncAction &action,
                                                    const cat::MessageTraceContext *cat_context,
                                                    const W3cTraceContext &w3c) noexcept {
    if (transport_ == nullptr || owner.local) {
        co_return std::unexpected(ConcurrencyError{.code = ConcurrencyErrorCode::OwnerRequestFailed});
    }
    const auto caller_node_id = resolve_self_node_id();
    if (!caller_node_id || caller_node_id->empty()) {
        co_return std::unexpected(ConcurrencyError{.code = ConcurrencyErrorCode::RingUnavailable});
    }
    const std::size_t attempts = options_.sync_max_retries + 1;
    auto stop = stop_.subscribe();
    auto stop_snapshot = stop.current();
    ConcurrencyError last_error{.code = ConcurrencyErrorCode::OwnerRequestFailed};
    for (std::size_t attempt = 0; attempt < attempts; ++attempt) {
        auto response = co_await transport_->sync(owner,
                                                  ConcurrencyRemoteSyncRequest{
                                                          .key = action.key,
                                                          .caller_node_id = *caller_node_id,
                                                          .instance_epoch = instance_epoch_,
                                                          .seq = action.seq,
                                                          .count = action.count,
                                                  },
                                                  cat_context, w3c);
        if (response) {
            co_return *response;
        }
        last_error = response.error();
        if (last_error.code == ConcurrencyErrorCode::InvalidRequest ||
            last_error.code == ConcurrencyErrorCode::StaleEpoch) {
            co_return std::unexpected(last_error);
        }
        if (attempt + 1 >= attempts || stopping_.load(std::memory_order_acquire)) {
            break;
        }
        if (options_.sync_retry_delay.count() > 0) {
            auto waited =
                    co_await async::when_any([delay = options_.sync_retry_delay]() { return async::sleep(delay); },
                                             [&stop, version = stop_snapshot.version]() { return stop.next(version); });
            if (waited.is<1>()) {
                std::move(waited).get<1>();
                break;
            }
            std::move(waited).get<0>();
            stop_snapshot = stop.current();
        }
    }
    co_return std::unexpected(last_error);
}

async::Task<std::expected<ConcurrencySyncResult, ConcurrencyError>>
ConcurrencyLimitCoordinator::run_sync_chain(ConcurrencySyncAction action, std::optional<RateLimitNode> fallback_owner,
                                            const cat::MessageTraceContext *cat_context,
                                            const W3cTraceContext &w3c) noexcept {
    std::expected<ConcurrencySyncResult, ConcurrencyError> last_result =
            std::unexpected(ConcurrencyError{.code = ConcurrencyErrorCode::OwnerRequestFailed});
    for (;;) {
        const auto target = resolve_node(action.owner_node_id, fallback_owner);
        bool succeeded = false;
        if (target && !target->local) {
            last_result = co_await send_sync_with_retries(*target, action, cat_context, w3c);
            succeeded = last_result.has_value();
        } else if (target && target->local) {
            last_result = ConcurrencySyncResult{.applied = true, .stale = false, .current_total = 0};
            succeeded = true;
        }
        if (!action.tracked_in_flight) {
            co_return last_result;
        }
        auto next = co_await service_->finish_remote_sync(action.key, succeeded);
        if (!next) {
            co_return last_result;
        }
        action = std::move(*next);
    }
}

async::DetachedTask ConcurrencyLimitCoordinator::run_keepalive_loop() noexcept {
    FIBER_ASSERT(service_->primary_loop().in_loop());
    auto stop = stop_.subscribe();
    auto stop_snapshot = stop.current();
    while (!stop_snapshot.value || !*stop_snapshot.value) {
        auto result = co_await async::when_any(
                [interval = options_.keepalive_scan_interval]() { return async::sleep(interval); },
                [&stop, version = stop_snapshot.version]() { return stop.next(version); });
        if (result.is<1>()) {
            std::move(result).get<1>();
            break;
        }
        std::move(result).get<0>();
        (void) co_await trigger_keepalive_now();
        stop_snapshot = stop.current();
    }
    keepalive_tasks_.done();
}

async::DetachedTask
ConcurrencyLimitCoordinator::run_ring_watch_loop(std::shared_ptr<const RateLimitRingSnapshot> initial_ring,
                                                 async::Watch<std::uint64_t>::Subscriber updates,
                                                 std::uint64_t initial_update_version) noexcept {
    FIBER_ASSERT(service_->primary_loop().in_loop());
    auto stop = stop_.subscribe();
    auto stop_snapshot = stop.current();
    std::uint64_t update_version = initial_update_version;
    std::shared_ptr<const RateLimitRingSnapshot> prev_ring = std::move(initial_ring);
    while (!stop_snapshot.value || !*stop_snapshot.value) {
        auto result =
                co_await async::when_any([&updates, update_version]() { return updates.next(update_version); },
                                         [&stop, version = stop_snapshot.version]() { return stop.next(version); });
        if (result.is<1>()) {
            std::move(result).get<1>();
            break;
        }
        update_version = std::move(result).get<0>().version;
        stop_snapshot = stop.current();
        if (stop_snapshot.value && *stop_snapshot.value) {
            break;
        }
        const auto current_ring = ring_->snapshot();
        if (prev_ring && current_ring) {
            for (const RateLimitNode &old_node: prev_ring->nodes) {
                if (old_node.local) {
                    continue;
                }
                bool still_present = false;
                for (const RateLimitNode &new_node: current_ring->nodes) {
                    if (new_node.node_id == old_node.node_id) {
                        still_present = true;
                        break;
                    }
                }
                if (!still_present) {
                    (void) co_await service_->purge_peer(old_node.node_id);
                }
            }
        }
        prev_ring = current_ring;
    }
    keepalive_tasks_.done();
}

async::Task<std::size_t> ConcurrencyLimitCoordinator::trigger_keepalive_now() noexcept {
    if (!initialized_ || stopping_.load(std::memory_order_acquire)) {
        co_return 0;
    }
    remote_syncs_.add();
    auto actions = co_await service_->collect_due_keepalives(options_.keepalive_interval_millis,
                                                             options_.keepalive_max_batch_per_shard);
    const std::size_t count = actions.size();
    for (auto &action: actions) {
        schedule_sync(std::move(action), std::nullopt);
    }
    remote_syncs_.done();
    co_return count;
}

async::Task<std::expected<ConcurrencyAcquireOutcome, ConcurrencyError>>
ConcurrencyLimitCoordinator::acquire(std::string_view key, std::uint64_t max_concurrency,
                                     AiServerCatRequest *cat_request) noexcept {
    if (!initialized_ || stopping_.load(std::memory_order_acquire)) {
        auto event = start_concurrency_event(cat_request, "ConcurrencyLimit.Record", "unavailable");
        if (event) {
            (void) event->add_data("result", "stopping");
            (void) event->complete("stopping");
        }
        co_return std::unexpected(ConcurrencyError{.code = ConcurrencyErrorCode::Stopping});
    }
    const auto owner = ring_->locate_key(key);
    if (!owner) {
        auto event = start_concurrency_event(cat_request, "ConcurrencyLimit.Record", "unavailable");
        if (event) {
            (void) event->add_data("result", "ring_unavailable");
            (void) event->complete("ring_unavailable");
        }
        co_return std::unexpected(ConcurrencyError{.code = ConcurrencyErrorCode::RingUnavailable});
    }

    auto plan = co_await service_->begin_local_acquire(
            key, max_concurrency, owner->local, owner->local ? std::string_view{} : std::string_view(owner->node_id));
    if (!plan) {
        const std::string_view err_status = concurrency_error_status(plan.error());
        auto event = start_concurrency_event(cat_request, "ConcurrencyLimit.Record",
                                             owner->local ? std::string_view("local") : std::string_view("remote"));
        if (event) {
            add_cat_remote_endpoint(&*event, *owner);
            add_cat_integer(&*event, "max", max_concurrency);
            (void) event->add_data("result", err_status);
            (void) event->complete(err_status);
        }
        co_return std::unexpected(ConcurrencyError{.code = plan.error()});
    }
    if (plan->old_owner_reset) {
        schedule_sync(std::move(*plan->old_owner_reset), std::nullopt);
    }

    if (plan->kind == LocalAcquirePlanKind::CompletedAllowed) {
        auto event = start_concurrency_event(cat_request, "ConcurrencyLimit.Record", "local");
        if (event) {
            add_cat_remote_endpoint(&*event, *owner);
            add_cat_integer(&*event, "total", plan->current_total);
            add_cat_integer(&*event, "max", plan->max_concurrency);
            (void) event->add_data("result", "allow");
            (void) event->complete(cat::status::Success);
        }
        co_return ConcurrencyAcquireOutcome{
                .decision = ConcurrencyDecision::Allowed,
                .current_total = plan->current_total,
                .max_concurrency = plan->max_concurrency,
                .permit = ConcurrencyPermit(std::string(key), *owner),
        };
    }
    if (plan->kind == LocalAcquirePlanKind::CompletedDenied) {
        auto event = start_concurrency_event(cat_request, "ConcurrencyLimit.Record", "local");
        if (event) {
            add_cat_remote_endpoint(&*event, *owner);
            add_cat_integer(&*event, "total", plan->current_total);
            add_cat_integer(&*event, "max", plan->max_concurrency);
            (void) event->add_data("result", "deny");
            (void) event->complete(cat::status::Success);
        }
        co_return ConcurrencyAcquireOutcome{
                .decision = ConcurrencyDecision::Denied,
                .current_total = plan->current_total,
                .max_concurrency = plan->max_concurrency,
        };
    }

    // Caller path: start a CAT child transaction for the remote RPC to the Owner machine.
    auto remote_tx = start_concurrency_transaction(cat_request, "ConcurrencyLimit.Record", "remote");
    if (remote_tx) {
        add_cat_remote_endpoint(&*remote_tx, *owner);
        add_cat_integer(&*remote_tx, "proposed", plan->proposed_count);
        add_cat_integer(&*remote_tx, "max", max_concurrency);
    }

    const auto caller_node_id = resolve_self_node_id();
    if (!caller_node_id || caller_node_id->empty()) {
        auto follow_up = co_await service_->finish_remote_acquire(key, RemoteAcquireOutcome::Denied, owner->node_id);
        if (follow_up) {
            schedule_sync(std::move(*follow_up), *owner);
        }
        if (remote_tx) {
            (void) remote_tx->add_data("result", "ring_unavailable");
            (void) remote_tx->complete("ring_unavailable");
        }
        co_return std::unexpected(ConcurrencyError{.code = ConcurrencyErrorCode::RingUnavailable});
    }
    if (transport_ == nullptr) {
        auto follow_up = co_await service_->finish_remote_acquire(key, RemoteAcquireOutcome::Denied, owner->node_id);
        if (follow_up) {
            schedule_sync(std::move(*follow_up), *owner);
        }
        if (remote_tx) {
            (void) remote_tx->add_data("result", "owner_request_failed");
            (void) remote_tx->complete("owner_request_failed");
        }
        co_return std::unexpected(ConcurrencyError{.code = ConcurrencyErrorCode::OwnerRequestFailed});
    }

    std::optional<cat::MessageTraceContext> remote_context;
    if (cat_request) {
        auto created = cat_request->create_remote_context(remote_tx ? &*remote_tx : nullptr);
        if (created) {
            remote_context.emplace(std::move(*created));
        }
    }

    auto remote = co_await transport_->record(*owner,
                                              ConcurrencyRemoteRecordRequest{
                                                      .key = key,
                                                      .caller_node_id = *caller_node_id,
                                                      .instance_epoch = instance_epoch_,
                                                      .seq = plan->seq,
                                                      .proposed_count = plan->proposed_count,
                                                      .max_concurrency = max_concurrency,
                                              },
                                              remote_context ? &*remote_context : nullptr,
                                              cat_request ? cat_request->w3c_trace_context() : W3cTraceContext{});
    if (!remote) {
        const RemoteAcquireOutcome rollback_outcome = (remote.error().code == ConcurrencyErrorCode::CapacityExceeded ||
                                                       remote.error().code == ConcurrencyErrorCode::InvalidRequest ||
                                                       remote.error().code == ConcurrencyErrorCode::StaleEpoch)
                                                              ? RemoteAcquireOutcome::Denied
                                                              : RemoteAcquireOutcome::Failed;
        auto follow_up = co_await service_->finish_remote_acquire(key, rollback_outcome, owner->node_id);
        if (follow_up) {
            schedule_sync(std::move(*follow_up), *owner);
        }
        if (remote_tx) {
            const std::string_view err_status = concurrency_error_status(remote.error().code);
            if (remote.error().status_code != 0) {
                add_cat_integer(&*remote_tx, "http_status", remote.error().status_code);
            }
            (void) remote_tx->add_data("result", err_status);
            (void) remote_tx->complete(err_status);
        }
        co_return std::unexpected(remote.error());
    }

    if (remote->decision == ConcurrencyDecision::Allowed) {
        auto follow_up = co_await service_->finish_remote_acquire(key, RemoteAcquireOutcome::Allowed, owner->node_id,
                                                                  plan->proposed_count);
        if (follow_up) {
            schedule_sync(std::move(*follow_up), *owner);
        }
        if (remote_tx) {
            add_cat_integer(&*remote_tx, "total", remote->current_total);
            (void) remote_tx->add_data("result", "allow");
            (void) remote_tx->complete(cat::status::Success);
        }
        co_return ConcurrencyAcquireOutcome{
                .decision = ConcurrencyDecision::Allowed,
                .current_total = remote->current_total,
                .max_concurrency = remote->max_concurrency,
                .permit = ConcurrencyPermit(std::string(key), *owner),
        };
    }

    auto follow_up = co_await service_->finish_remote_acquire(key, RemoteAcquireOutcome::Denied, owner->node_id);
    if (follow_up) {
        schedule_sync(std::move(*follow_up), *owner);
    }
    if (remote_tx) {
        add_cat_integer(&*remote_tx, "total", remote->current_total);
        (void) remote_tx->add_data("result", "deny");
        (void) remote_tx->complete(cat::status::Success);
    }
    co_return ConcurrencyAcquireOutcome{
            .decision = ConcurrencyDecision::Denied,
            .current_total = remote->current_total,
            .max_concurrency = remote->max_concurrency,
    };
}

void ConcurrencyLimitCoordinator::release_async(ConcurrencyPermit &&permit, AiServerCatRequest *cat_request) noexcept {
    if (!permit.active_) {
        return;
    }
    std::string key = std::move(permit.key_);
    RateLimitNode original_owner = std::move(permit.owner_);
    permit.active_ = false;

    std::optional<cat::Transaction> remote_tx;
    if (!original_owner.local) {
        remote_tx = start_concurrency_transaction(cat_request, "ConcurrencyLimit.Sync", "remote");
        if (remote_tx) {
            add_cat_remote_endpoint(&*remote_tx, original_owner);
        }
    }

    if (!initialized_ || stopping_.load(std::memory_order_acquire)) {
        if (remote_tx) {
            (void) remote_tx->add_data("result", "stopping");
            (void) remote_tx->complete("stopping");
        }
        return;
    }

    std::unique_ptr<mem::BufPool> remote_context_pool;
    std::optional<cat::MessageTraceContext> remote_context;
    std::optional<W3cTraceContext> w3c;
    if (!original_owner.local && cat_request) {
        remote_context_pool.reset(new (std::nothrow) mem::BufPool);
        if (remote_context_pool) {
            auto created = cat_request->create_remote_context(*remote_context_pool, remote_tx ? &*remote_tx : nullptr);
            if (created) {
                remote_context.emplace(std::move(*created));
                w3c = copy_w3c_trace_context(cat_request->w3c_trace_context(), *remote_context_pool);
            }
        }
    }
    if (remote_tx) {
        (void) remote_tx->add_data("result", "scheduled");
        (void) remote_tx->complete(cat::status::Success);
        remote_tx.reset();
    }

    remote_syncs_.add();
    async::spawn(service_->primary_loop(), [this, key = std::move(key), original_owner = std::move(original_owner),
                                            remote_context_pool = std::move(remote_context_pool),
                                            remote_context = std::move(remote_context),
                                            w3c = std::move(w3c)]() mutable {
        return run_detached_release(std::move(key), std::move(original_owner), std::move(remote_context_pool),
                                    std::move(remote_context), std::move(w3c));
    });
}

async::Task<void> ConcurrencyLimitCoordinator::release(ConcurrencyPermit &&permit,
                                                       AiServerCatRequest *cat_request) noexcept {
    if (!permit.active_) {
        co_return;
    }
    const std::string key = std::move(permit.key_);
    const RateLimitNode original_owner = std::move(permit.owner_);
    permit.active_ = false;

    const auto current_owner = ring_->locate_key(key);
    const bool is_local_owner = current_owner && current_owner->local;
    auto action = co_await service_->release_local(
            key, is_local_owner, current_owner ? std::string_view(current_owner->node_id) : std::string_view{});
    if (!action) {
        co_return;
    }

    std::optional<cat::Transaction> remote_tx;
    std::unique_ptr<mem::BufPool> remote_context_pool;
    std::optional<cat::MessageTraceContext> remote_context;
    std::optional<W3cTraceContext> w3c;
    const auto target = resolve_node(action->owner_node_id, original_owner);
    if (target && !target->local && cat_request) {
        remote_tx = start_concurrency_transaction(cat_request, "ConcurrencyLimit.Sync", "remote");
        if (remote_tx) {
            add_cat_remote_endpoint(&*remote_tx, *target);
            add_cat_integer(&*remote_tx, "count", action->count);
        }
        remote_context_pool.reset(new (std::nothrow) mem::BufPool);
        if (remote_context_pool) {
            auto created = cat_request->create_remote_context(*remote_context_pool, remote_tx ? &*remote_tx : nullptr);
            if (created) {
                remote_context.emplace(std::move(*created));
                w3c = copy_w3c_trace_context(cat_request->w3c_trace_context(), *remote_context_pool);
            }
        }
        if (remote_tx) {
            (void) remote_tx->add_data("result", "scheduled");
            (void) remote_tx->complete(cat::status::Success);
            remote_tx.reset();
        }
    }
    schedule_sync(std::move(*action), original_owner, std::move(remote_context_pool), std::move(remote_context),
                  std::move(w3c));
}

async::Task<void> ConcurrencyLimitCoordinator::release_and_wait(ConcurrencyPermit &&permit,
                                                                AiServerCatRequest *cat_request) noexcept {
    if (!permit.active_) {
        co_return;
    }
    const std::string key = std::move(permit.key_);
    const RateLimitNode original_owner = std::move(permit.owner_);
    permit.active_ = false;

    const auto current_owner = ring_->locate_key(key);
    const bool is_local_owner = current_owner && current_owner->local;
    auto action = co_await service_->release_local(
            key, is_local_owner, current_owner ? std::string_view(current_owner->node_id) : std::string_view{});
    if (action) {
        std::optional<cat::Transaction> remote_tx;
        std::optional<cat::MessageTraceContext> remote_context;
        const auto target = resolve_node(action->owner_node_id, original_owner);
        if (target && !target->local && cat_request) {
            remote_tx = start_concurrency_transaction(cat_request, "ConcurrencyLimit.Sync", "remote");
            if (remote_tx) {
                add_cat_remote_endpoint(&*remote_tx, *target);
                add_cat_integer(&*remote_tx, "count", action->count);
            }
            auto created = cat_request->create_remote_context(remote_tx ? &*remote_tx : nullptr);
            if (created) {
                remote_context.emplace(std::move(*created));
            }
        }
        auto sync_result =
                co_await run_sync_chain(std::move(*action), original_owner, remote_context ? &*remote_context : nullptr,
                                        cat_request ? cat_request->w3c_trace_context() : W3cTraceContext{});
        if (remote_tx) {
            if (sync_result) {
                add_cat_integer(&*remote_tx, "total", sync_result->current_total);
                (void) remote_tx->add_data("result", sync_result->applied ? "applied" : "stale");
                (void) remote_tx->complete(cat::status::Success);
            } else {
                const std::string_view err_status = concurrency_error_status(sync_result.error().code);
                if (sync_result.error().status_code != 0) {
                    add_cat_integer(&*remote_tx, "http_status", sync_result.error().status_code);
                }
                (void) remote_tx->add_data("result", err_status);
                (void) remote_tx->complete(err_status);
            }
        }
    } else if (!is_local_owner) {
        // Another sync (e.g. keepalive) is already in flight and will coalesce this update before finishing.
        co_await remote_syncs_.join();
    }
}

} // namespace fiber::ai_server
