#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <openssl/hmac.h>

#include <fiber/async/Sleep.h>
#include <fiber/async/Spawn.h>
#include <fiber/cat/CatClient.h>
#include <fiber/common/mem/BufPool.h>
#include <fiber/common/util/Base64.h>
#include <fiber/dns/DnsCache2.h>
#include <fiber/event/EventLoopGroup.h>
#include <fiber/http/HttpExchange.h>
#include <fiber/http/HttpExchangeIo.h>
#include <fiber/http/HttpHeaders.h>
#include <fiber/http/Server.h>
#include <fiber/http/StealableHttp1ConnectionPoolSet.h>
#include <fiber/http/endpoint/Http1Endpoint.h>
#include <fiber/net/IpAddress.h>
#include <fiber/net/SocketAddress.h>
#include <fiber/net/TcpListener.h>
#include <fiber/net/TcpStream.h>

#include "auth/Bt1TokenVerifier.h"
#include "config/LlmConfigSnapshot.h"
#include "limit/ConcurrencyLimitCoordinator.h"
#include "limit/ConcurrencyLimitHttpCodec.h"
#include "limit/ConcurrencyLimitRemoteClient.h"
#include "limit/ConcurrencyLimitService.h"
#include "limit/ConcurrencyLimitStore.h"
#include "limit/ConcurrencyMemoryBudget.h"
#include "limit/RateLimitHash.h"
#include "limit/RateLimitShardRing.h"
#include "limit/TokenRateLimitCoordinator.h"
#include "limit/TokenRateLimitRemoteClient.h"
#include "limit/TokenRateLimitService.h"
#include "observability/AiServerCatRequest.h"
#include "observability/AiServerMetrics.h"
#include "provider/ProviderConnectionManager.h"
#include "provider/ProviderHttpClient.h"
#include "provider/ProviderRuntime.h"
#include "server/ConcurrencyLimitHttpHandler.h"
#include "server/HttpResponse.h"
#include "server/LlmRequestHandler.h"

namespace {

using namespace std::chrono_literals;

using fiber::ai_server::ConcurrencyAcquireOutcome;
using fiber::ai_server::ConcurrencyCoordinatorOptions;
using fiber::ai_server::ConcurrencyDecision;
using fiber::ai_server::ConcurrencyError;
using fiber::ai_server::ConcurrencyErrorCode;
using fiber::ai_server::ConcurrencyHttpRecordRequest;
using fiber::ai_server::ConcurrencyHttpRecordResponse;
using fiber::ai_server::ConcurrencyHttpSyncRequest;
using fiber::ai_server::ConcurrencyHttpSyncResponse;
using fiber::ai_server::ConcurrencyLimitCoordinator;
using fiber::ai_server::ConcurrencyLimitHttpHandler;
using fiber::ai_server::ConcurrencyLimitRemoteClient;
using fiber::ai_server::ConcurrencyLimitRemoteTransport;
using fiber::ai_server::ConcurrencyLimitService;
using fiber::ai_server::ConcurrencyLimitStore;
using fiber::ai_server::ConcurrencyMemoryBudget;
using fiber::ai_server::ConcurrencyPayloadErrorCode;
using fiber::ai_server::ConcurrencyPermit;
using fiber::ai_server::ConcurrencyRecordResult;
using fiber::ai_server::ConcurrencyRemoteRecordRequest;
using fiber::ai_server::ConcurrencyRemoteSyncRequest;
using fiber::ai_server::ConcurrencyServiceOptions;
using fiber::ai_server::ConcurrencyStoreOptions;
using fiber::ai_server::ConcurrencySyncAction;
using fiber::ai_server::ConcurrencySyncResult;
using fiber::ai_server::decode_concurrency_http_error;
using fiber::ai_server::decode_concurrency_record_request;
using fiber::ai_server::decode_concurrency_record_response;
using fiber::ai_server::decode_concurrency_sync_request;
using fiber::ai_server::decode_concurrency_sync_response;
using fiber::ai_server::encode_concurrency_record_request;
using fiber::ai_server::encode_concurrency_record_response;
using fiber::ai_server::encode_concurrency_sync_request;
using fiber::ai_server::encode_concurrency_sync_response;
using fiber::ai_server::kConcurrencyLimitRecordPath;
using fiber::ai_server::kConcurrencyLimitSyncPath;
using fiber::ai_server::LocalAcquirePlanKind;
using fiber::ai_server::LocalConcurrencyMemoryBudget;
using fiber::ai_server::rate_limit_hash64;
using fiber::ai_server::RateLimitNode;
using fiber::ai_server::RateLimitShardRing;
using fiber::ai_server::RemoteAcquireOutcome;
using fiber::ai_server::TokenRateLimitRemoteClient;

RateLimitNode make_node(std::string id, std::string host, std::uint16_t port, bool local) {
    return RateLimitNode{
            .node_id = std::move(id),
            .host = std::move(host),
            .port = port,
            .weight = 1,
            .local = local,
    };
}

std::string find_key_owned_by(const RateLimitShardRing &ring, std::string_view expected_owner) {
    for (int i = 0; i < 10000; ++i) {
        std::string candidate = "user-key-" + std::to_string(i);
        const auto owner = ring.locate_key(candidate);
        if (owner && owner->node_id == expected_owner) {
            return candidate;
        }
    }
    return {};
}

class InProcessClusterTransport final : public ConcurrencyLimitRemoteTransport {
public:
    void register_node(std::string node_id, ConcurrencyLimitService *service) {
        std::lock_guard guard(mutex_);
        nodes_[std::move(node_id)] = service;
    }

    void set_fail_next_syncs(std::size_t count) { fail_next_syncs_.store(count, std::memory_order_release); }
    void set_fail_all_records(bool fail) { fail_all_records_.store(fail, std::memory_order_release); }
    void set_delay_record_seq(std::uint64_t seq, std::chrono::milliseconds delay) {
        std::lock_guard guard(mutex_);
        delayed_record_seq_ = seq;
        delayed_record_duration_ = delay;
    }

    std::size_t record_calls() const { return record_calls_.load(std::memory_order_acquire); }
    std::size_t sync_calls() const { return sync_calls_.load(std::memory_order_acquire); }

    fiber::async::Task<std::expected<ConcurrencyRecordResult, ConcurrencyError>>
    record(const RateLimitNode &owner, const ConcurrencyRemoteRecordRequest &request,
           const fiber::cat::MessageTraceContext *cat_context = nullptr,
           const fiber::ai_server::W3cTraceContext &w3c = {}) noexcept override {
        (void) cat_context;
        (void) w3c;
        record_calls_.fetch_add(1, std::memory_order_relaxed);
        std::chrono::milliseconds delay{0};
        ConcurrencyLimitService *target = nullptr;
        {
            std::lock_guard guard(mutex_);
            if (delayed_record_seq_ != 0 && request.seq == delayed_record_seq_) {
                delay = delayed_record_duration_;
                delayed_record_seq_ = 0;
            }
            const auto found = nodes_.find(owner.node_id);
            if (found != nodes_.end()) {
                target = found->second;
            }
        }
        if (delay.count() > 0) {
            co_await fiber::async::sleep(delay);
        }
        if (fail_all_records_.load(std::memory_order_acquire) || target == nullptr) {
            co_return std::unexpected(ConcurrencyError{.code = ConcurrencyErrorCode::OwnerRequestFailed});
        }
        auto result =
                co_await target->apply_remote_record(request.key, request.caller_node_id, request.instance_epoch,
                                                     request.seq, request.proposed_count, request.max_concurrency);
        if (!result) {
            co_return std::unexpected(ConcurrencyError{.code = result.error()});
        }
        co_return *result;
    }

    fiber::async::Task<std::expected<ConcurrencySyncResult, ConcurrencyError>>
    sync(const RateLimitNode &owner, const ConcurrencyRemoteSyncRequest &request,
         const fiber::cat::MessageTraceContext *cat_context = nullptr,
         const fiber::ai_server::W3cTraceContext &w3c = {}) noexcept override {
        (void) cat_context;
        (void) w3c;
        sync_calls_.fetch_add(1, std::memory_order_relaxed);
        std::size_t fail_left = fail_next_syncs_.load(std::memory_order_acquire);
        while (fail_left > 0) {
            if (fail_next_syncs_.compare_exchange_weak(fail_left, fail_left - 1, std::memory_order_acq_rel)) {
                co_return std::unexpected(ConcurrencyError{.code = ConcurrencyErrorCode::OwnerRequestFailed});
            }
        }
        ConcurrencyLimitService *target = nullptr;
        {
            std::lock_guard guard(mutex_);
            const auto found = nodes_.find(owner.node_id);
            if (found != nodes_.end()) {
                target = found->second;
            }
        }
        if (target == nullptr) {
            co_return std::unexpected(ConcurrencyError{.code = ConcurrencyErrorCode::OwnerRequestFailed});
        }
        auto result = co_await target->apply_remote_sync(request.key, request.caller_node_id, request.instance_epoch,
                                                         request.seq, request.count);
        if (!result) {
            co_return std::unexpected(ConcurrencyError{.code = result.error()});
        }
        co_return *result;
    }

private:
    std::mutex mutex_;
    std::map<std::string, ConcurrencyLimitService *> nodes_;
    std::atomic<std::size_t> record_calls_{0};
    std::atomic<std::size_t> sync_calls_{0};
    std::atomic<std::size_t> fail_next_syncs_{0};
    std::atomic<bool> fail_all_records_{false};
    std::uint64_t delayed_record_seq_ = 0;
    std::chrono::milliseconds delayed_record_duration_{0};
};

TEST(ConcurrencyMemoryBudgetTest, GlobalAndLocalTwoLevelAccounting) {
    ConcurrencyMemoryBudget global(1024 * 1024);
    EXPECT_EQ(global.max_bytes(), 1024U * 1024U);
    EXPECT_EQ(global.used_bytes(), 0U);

    {
        LocalConcurrencyMemoryBudget local_a(global);
        LocalConcurrencyMemoryBudget local_b(global);

        EXPECT_TRUE(local_a.try_reserve(100));
        EXPECT_EQ(local_a.used_bytes(), 100U);
        EXPECT_GT(local_a.cached_reserve_bytes(), 0U);
        const std::size_t global_after_first = global.used_bytes();

        // Second small reservation is served from local cache without touching global budget.
        EXPECT_TRUE(local_a.try_reserve(200));
        EXPECT_EQ(local_a.used_bytes(), 300U);
        EXPECT_EQ(global.used_bytes(), global_after_first);

        // Both shards can share up to the global limit.
        const std::size_t remaining = global.max_bytes() - global.used_bytes();
        EXPECT_TRUE(local_b.try_reserve(remaining));
        EXPECT_FALSE(local_b.try_reserve(1));

        local_a.release(300);
        local_a.flush();
        EXPECT_TRUE(local_b.try_reserve(100));
        local_b.release(remaining + 100);
    }

    EXPECT_EQ(global.used_bytes(), 0U);
}

TEST(ConcurrencyLimitStoreTest, OwnerAggregatesLocalAndMultipleRemoteNodes) {
    ConcurrencyMemoryBudget budget;
    ConcurrencyLimitStore store(budget);
    const std::string_view key = "tenant-a";
    const std::uint64_t hash = rate_limit_hash64(key);

    auto local1 = store.begin_local_acquire(key, hash, /*max_concurrency=*/5, /*is_local_owner=*/true, {}, 1000);
    ASSERT_TRUE(local1.has_value());
    EXPECT_EQ(local1->kind, LocalAcquirePlanKind::CompletedAllowed);
    EXPECT_EQ(local1->current_total, 1U);

    auto rem_b = store.apply_remote_record(key, hash, "node-b", /*epoch=*/10, /*seq=*/1, /*proposed=*/2,
                                           /*max_concurrency=*/5, 1001);
    ASSERT_TRUE(rem_b.has_value());
    EXPECT_EQ(rem_b->decision, ConcurrencyDecision::Allowed);
    EXPECT_EQ(rem_b->current_total, 3U);

    auto rem_c = store.apply_remote_record(key, hash, "node-c", /*epoch=*/20, /*seq=*/1, /*proposed=*/2,
                                           /*max_concurrency=*/5, 1002);
    ASSERT_TRUE(rem_c.has_value());
    EXPECT_EQ(rem_c->decision, ConcurrencyDecision::Allowed);
    EXPECT_EQ(rem_c->current_total, 5U);

    // Exceeding limit is denied without mutating state.
    auto local_denied = store.begin_local_acquire(key, hash, 5, true, {}, 1003);
    ASSERT_TRUE(local_denied.has_value());
    EXPECT_EQ(local_denied->kind, LocalAcquirePlanKind::CompletedDenied);
    EXPECT_EQ(local_denied->current_total, 5U);

    auto rem_denied = store.apply_remote_record(key, hash, "node-b", 10, 2, 3, 5, 1004);
    ASSERT_TRUE(rem_denied.has_value());
    EXPECT_EQ(rem_denied->decision, ConcurrencyDecision::Denied);
    EXPECT_EQ(rem_denied->current_total, 5U);

    // Syncing node-b down to 1 frees a slot.
    auto sync_b = store.apply_remote_sync(key, hash, "node-b", 10, 3, 1, 1005);
    ASSERT_TRUE(sync_b.has_value());
    EXPECT_TRUE(sync_b->applied);
    EXPECT_EQ(sync_b->current_total, 4U);

    // Resetting all counts reclaims TotalRecord completely.
    (void) store.release_local(key, hash, true, {}, 1006);
    auto reset_b = store.apply_remote_sync(key, hash, "node-b", 10, 4, 0, 1007);
    ASSERT_TRUE(reset_b.has_value());
    auto reset_c = store.apply_remote_sync(key, hash, "node-c", 20, 2, 0, 1008);
    ASSERT_TRUE(reset_c.has_value());
    EXPECT_EQ(reset_c->current_total, 0U);
    EXPECT_EQ(store.stats().record_count, 0U);
    EXPECT_EQ(store.stats().remote_node_count, 0U);
}

TEST(ConcurrencyLimitStoreTest, OutOfOrderSequenceAndEpochRestartPurge) {
    ConcurrencyMemoryBudget budget;
    ConcurrencyLimitStore store(budget);
    const std::string_view k1 = "k1";
    const std::string_view k2 = "k2";
    const std::uint64_t h1 = rate_limit_hash64(k1);
    const std::uint64_t h2 = rate_limit_hash64(k2);

    // seq=2 arrives before seq=1: seq=2 sets count=2, stale seq=1 is allowed without downgrading count.
    auto r2 = store.apply_remote_record(k1, h1, "node-b", 100, 2, 2, 5, 1000);
    ASSERT_TRUE(r2.has_value());
    EXPECT_EQ(r2->decision, ConcurrencyDecision::Allowed);
    EXPECT_EQ(r2->current_total, 2U);

    auto r1 = store.apply_remote_record(k1, h1, "node-b", 100, 1, 1, 5, 1001);
    ASSERT_TRUE(r1.has_value());
    EXPECT_EQ(r1->decision, ConcurrencyDecision::Allowed);
    EXPECT_EQ(r1->current_total, 2U);

    // Stale sync with older seq is ignored.
    auto stale_sync = store.apply_remote_sync(k1, h1, "node-b", 100, 1, 0, 1002);
    ASSERT_TRUE(stale_sync.has_value());
    EXPECT_FALSE(stale_sync->applied);
    EXPECT_TRUE(stale_sync->stale);
    EXPECT_EQ(store.query_total(k1, h1), 2U);

    // Add a second key under epoch 100.
    auto r_k2 = store.apply_remote_record(k2, h2, "node-b", 100, 1, 3, 5, 1003);
    ASSERT_TRUE(r_k2.has_value());
    EXPECT_EQ(store.stats().remote_node_count, 2U);

    // node-b restarts with epoch=101: all epoch=100 records for node-b are purged immediately.
    auto r_new = store.apply_remote_record(k1, h1, "node-b", 101, 1, 1, 5, 1004);
    ASSERT_TRUE(r_new.has_value());
    EXPECT_EQ(r_new->decision, ConcurrencyDecision::Allowed);
    EXPECT_EQ(r_new->current_total, 1U);
    EXPECT_EQ(store.query_total(k2, h2), 0U);
    EXPECT_EQ(store.stats().remote_node_count, 1U);

    // Late packet from old epoch=100 is ignored on sync and rejected as StaleEpoch (not Denied) on record.
    auto old_epoch = store.apply_remote_sync(k1, h1, "node-b", 100, 99, 5, 1005);
    ASSERT_TRUE(old_epoch.has_value());
    EXPECT_TRUE(old_epoch->stale);
    EXPECT_EQ(store.query_total(k1, h1), 1U);

    auto old_epoch_record = store.apply_remote_record(k1, h1, "node-b", 100, 100, 1, 5, 1006);
    ASSERT_FALSE(old_epoch_record.has_value());
    EXPECT_EQ(old_epoch_record.error(), ConcurrencyErrorCode::StaleEpoch);
    EXPECT_EQ(store.query_total(k1, h1), 1U);
}

TEST(ConcurrencyLimitStoreTest, ExpiryOnlyAffectsRemoteNodesAndNeverExpiresLocalSelf) {
    ConcurrencyMemoryBudget budget;
    ConcurrencyStoreOptions opts;
    opts.expire_ttl_millis = 5000;
    ConcurrencyLimitStore store(budget, opts);

    const std::string_view key = "long-running";
    const std::uint64_t hash = rate_limit_hash64(key);

    ASSERT_TRUE(store.begin_local_acquire(key, hash, 10, true, {}, 1000).has_value());
    ASSERT_TRUE(store.apply_remote_record(key, hash, "node-b", 1, 1, 2, 10, 1000).has_value());
    ASSERT_TRUE(store.apply_remote_record(key, hash, "node-c", 1, 1, 3, 10, 2000).has_value());
    EXPECT_EQ(store.query_total(key, hash), 6U);

    // Refresh node-b at t=4000 (now expires at 9000), while node-c expires at 7000.
    ASSERT_TRUE(store.apply_remote_sync(key, hash, "node-b", 1, 2, 2, 4000).has_value());

    EXPECT_EQ(store.sweep_expired(6999), 0U);
    EXPECT_EQ(store.sweep_expired(7000), 1U); // node-c expired
    EXPECT_EQ(store.query_total(key, hash), 3U);

    EXPECT_EQ(store.sweep_expired(9000), 1U); // node-b expired
    EXPECT_EQ(store.query_total(key, hash), 1U);
    EXPECT_EQ(store.query_local_active(key, hash), 1U); // local self is NEVER expired!
}

TEST(ConcurrencyLimitStoreTest, MemoryBudgetEnforcesCapWithOpportunisticEvictionAndUnblockedReset) {
    // Tight budget that holds buckets + 1 peer + a small number of keys.
    ConcurrencyMemoryBudget budget(2048);
    ConcurrencyStoreOptions opts;
    opts.expire_ttl_millis = 1000;
    ConcurrencyLimitStore store(budget, opts);

    std::size_t inserted = 0;
    bool hit_capacity = false;
    for (int i = 0; i < 200; ++i) {
        const std::string key = "cap-key-" + std::to_string(i);
        auto res = store.apply_remote_record(key, rate_limit_hash64(key), "node-b", 1, 1, 1, 10, 1000);
        if (!res) {
            EXPECT_EQ(res.error(), ConcurrencyErrorCode::CapacityExceeded);
            hit_capacity = true;
            break;
        }
        ++inserted;
    }
    ASSERT_TRUE(hit_capacity);
    ASSERT_GT(inserted, 0U);

    // Even at full capacity, resetting an existing key to 0 MUST succeed and free space.
    const std::string first_key = "cap-key-0";
    auto reset = store.apply_remote_sync(first_key, rate_limit_hash64(first_key), "node-b", 1, 2, 0, 1001);
    ASSERT_TRUE(reset.has_value());
    EXPECT_TRUE(reset->applied);

    // Fill back up to capacity, then advance past TTL: opportunistic eviction must let a new key succeed!
    (void) store.apply_remote_record(first_key, rate_limit_hash64(first_key), "node-b", 1, 3, 1, 10, 1001);
    const std::string fresh_key = "fresh-after-ttl";
    auto after_ttl = store.apply_remote_record(fresh_key, rate_limit_hash64(fresh_key), "node-b", 1, 1, 1, 10, 3000);
    ASSERT_TRUE(after_ttl.has_value());
    EXPECT_EQ(after_ttl->decision, ConcurrencyDecision::Allowed);
}

TEST(ConcurrencyLimitStoreTest, CallerStateMachineCoalescesPendingAndKeepalive) {
    ConcurrencyMemoryBudget budget;
    ConcurrencyLimitStore store(budget);
    const std::string_view key = "caller-key";
    const std::uint64_t hash = rate_limit_hash64(key);

    // R1 and R2 enter concurrently while Caller -> pending=2.
    auto p1 = store.begin_local_acquire(key, hash, 1, false, "owner-1", 1000);
    auto p2 = store.begin_local_acquire(key, hash, 1, false, "owner-1", 1000);
    ASSERT_TRUE(p1.has_value() && p2.has_value());
    EXPECT_EQ(p1->kind, LocalAcquirePlanKind::NeedsRemoteRecord);
    EXPECT_EQ(p1->proposed_count, 1U);
    EXPECT_EQ(p2->proposed_count, 2U);

    // R1 returns Allowed -> active=1, pending=1.
    auto s1 = store.finish_remote_acquire(key, hash, RemoteAcquireOutcome::Allowed, "owner-1", 1010);
    EXPECT_FALSE(s1.has_value());
    EXPECT_EQ(store.query_local_active(key, hash), 1U);

    // R1 finishes while R2 is still pending -> active=0, pending=1, sync is deferred (dirty=true)!
    auto rel1 = store.release_local(key, hash, false, "owner-1", 1020);
    EXPECT_FALSE(rel1.has_value());
    EXPECT_EQ(store.query_local_active(key, hash), 0U);

    // R2 returns Denied -> pending=0, immediately flushes coalesced sync(count=0)!
    auto s2 = store.finish_remote_acquire(key, hash, RemoteAcquireOutcome::Denied, "owner-1", 1030);
    ASSERT_TRUE(s2.has_value());
    EXPECT_EQ(s2->owner_node_id, "owner-1");
    EXPECT_EQ(s2->count, 0U);
    EXPECT_GT(s2->seq, p2->seq);

    // Completing sync reclaims TotalRecord completely.
    auto next = store.finish_remote_sync(key, hash, true, 1040);
    EXPECT_FALSE(next.has_value());
    EXPECT_EQ(store.stats().record_count, 0U);

    // Verify keepalive scheduling for long-running active Caller key.
    auto p3 = store.begin_local_acquire(key, hash, 5, false, "owner-1", 2000);
    ASSERT_TRUE(p3.has_value());
    EXPECT_FALSE(store.finish_remote_acquire(key, hash, RemoteAcquireOutcome::Allowed, "owner-1", 2000).has_value());

    std::vector<ConcurrencySyncAction> keepalives;
    store.collect_due_keepalives(100'000, 150'000, 16, keepalives);
    EXPECT_TRUE(keepalives.empty());

    store.collect_due_keepalives(160'000, 150'000, 16, keepalives);
    ASSERT_EQ(keepalives.size(), 1U);
    EXPECT_EQ(keepalives[0].count, 1U);
    EXPECT_EQ(keepalives[0].owner_node_id, "owner-1");

    // While sync_in_flight, keepalive must not double-fire.
    keepalives.clear();
    store.collect_due_keepalives(161'000, 150'000, 16, keepalives);
    EXPECT_TRUE(keepalives.empty());

    EXPECT_FALSE(store.finish_remote_sync(key, hash, true, 161'000).has_value());
}

TEST(ConcurrencyLimitStoreTest, MonotonicSeqSurvivesRecordReclaimAfterFailedSync) {
    ConcurrencyMemoryBudget budget;
    ConcurrencyLimitStore owner(budget);
    ConcurrencyLimitStore caller(budget);
    const std::string_view key = "seq-reclaim-key";
    const std::uint64_t hash = rate_limit_hash64(key);

    // Caller acquires 2 permits on Owner.
    auto p1 = caller.begin_local_acquire(key, hash, 2, false, "owner-1", 1000);
    ASSERT_TRUE(p1.has_value());
    auto o1 = owner.apply_remote_record(key, hash, "caller-1", 10, p1->seq, p1->proposed_count, 2, 1000);
    ASSERT_TRUE(o1.has_value() && o1->decision == ConcurrencyDecision::Allowed);
    EXPECT_FALSE(
            caller.finish_remote_acquire(key, hash, RemoteAcquireOutcome::Allowed, "owner-1", 1001, p1->proposed_count)
                    .has_value());

    auto p2 = caller.begin_local_acquire(key, hash, 2, false, "owner-1", 1002);
    ASSERT_TRUE(p2.has_value());
    auto o2 = owner.apply_remote_record(key, hash, "caller-1", 10, p2->seq, p2->proposed_count, 2, 1002);
    ASSERT_TRUE(o2.has_value() && o2->decision == ConcurrencyDecision::Allowed);
    EXPECT_FALSE(
            caller.finish_remote_acquire(key, hash, RemoteAcquireOutcome::Allowed, "owner-1", 1003, p2->proposed_count)
                    .has_value());
    EXPECT_EQ(owner.query_total(key, hash), 2U);

    // Caller releases both; sync(count=0) fails and Caller reclaims TotalRecord while Owner retains count=2.
    auto rel1 = caller.release_local(key, hash, false, "owner-1", 1004);
    ASSERT_TRUE(rel1.has_value());
    EXPECT_FALSE(caller.release_local(key, hash, false, "owner-1", 1005).has_value());
    auto rel2 = caller.finish_remote_sync(key, hash, false, 1006);
    ASSERT_TRUE(rel2.has_value());
    EXPECT_EQ(rel2->count, 0U);
    EXPECT_FALSE(caller.finish_remote_sync(key, hash, false, 1007).has_value());
    EXPECT_EQ(caller.stats().record_count, 0U);
    EXPECT_EQ(owner.query_total(key, hash), 2U);

    // Caller recreates TotalRecord for the same key: seq must stay strictly greater than Owner's last_seq,
    // so both the new record and its release sync(0) are accepted instead of ignored as stale.
    auto p3 = caller.begin_local_acquire(key, hash, 2, false, "owner-1", 1010);
    ASSERT_TRUE(p3.has_value());
    EXPECT_GT(p3->seq, p2->seq);
    auto o3 = owner.apply_remote_record(key, hash, "caller-1", 10, p3->seq, p3->proposed_count, 2, 1010);
    ASSERT_TRUE(o3.has_value());
    EXPECT_EQ(o3->decision, ConcurrencyDecision::Allowed);
    EXPECT_EQ(o3->current_total, 1U);
    EXPECT_FALSE(
            caller.finish_remote_acquire(key, hash, RemoteAcquireOutcome::Allowed, "owner-1", 1011, p3->proposed_count)
                    .has_value());

    auto rel3 = caller.release_local(key, hash, false, "owner-1", 1012);
    ASSERT_TRUE(rel3.has_value());
    EXPECT_EQ(rel3->count, 0U);
    auto o_sync = owner.apply_remote_sync(key, hash, "caller-1", 10, rel3->seq, rel3->count, 1012);
    ASSERT_TRUE(o_sync.has_value());
    EXPECT_TRUE(o_sync->applied);
    EXPECT_FALSE(o_sync->stale);
    EXPECT_EQ(owner.query_total(key, hash), 0U);
}

TEST(ConcurrencyLimitStoreTest, OverlappingDeniedAndAllowedReconcilesOverProposedCount) {
    ConcurrencyMemoryBudget budget;
    ConcurrencyLimitStore store(budget);
    const std::string_view key_a = "overlap-order-a";
    const std::uint64_t hash_a = rate_limit_hash64(key_a);

    // Order A: R1(proposed=1) finishes Denied, then R2(proposed=2) finishes Allowed -> must sync(count=1).
    auto a1 = store.begin_local_acquire(key_a, hash_a, 2, false, "owner-1", 1000);
    auto a2 = store.begin_local_acquire(key_a, hash_a, 2, false, "owner-1", 1000);
    ASSERT_TRUE(a1.has_value() && a2.has_value());
    EXPECT_EQ(a1->proposed_count, 1U);
    EXPECT_EQ(a2->proposed_count, 2U);

    EXPECT_FALSE(store.finish_remote_acquire(key_a, hash_a, RemoteAcquireOutcome::Denied, "owner-1", 1001,
                                             a1->proposed_count)
                         .has_value());
    auto sync_a = store.finish_remote_acquire(key_a, hash_a, RemoteAcquireOutcome::Allowed, "owner-1", 1002,
                                              a2->proposed_count);
    ASSERT_TRUE(sync_a.has_value());
    EXPECT_EQ(sync_a->owner_node_id, "owner-1");
    EXPECT_EQ(sync_a->count, 1U);
    EXPECT_FALSE(store.finish_remote_sync(key_a, hash_a, true, 1003).has_value());

    // Normal non-overlapping Denied when active=1 must NOT trigger an unnecessary sync.
    auto a3 = store.begin_local_acquire(key_a, hash_a, 1, false, "owner-1", 1010);
    ASSERT_TRUE(a3.has_value());
    EXPECT_FALSE(store.finish_remote_acquire(key_a, hash_a, RemoteAcquireOutcome::Denied, "owner-1", 1011,
                                             a3->proposed_count)
                         .has_value());

    // Order B: R2(proposed=2) finishes Allowed first, then R1(proposed=1) finishes Denied -> must sync(count=1).
    const std::string_view key_b = "overlap-order-b";
    const std::uint64_t hash_b = rate_limit_hash64(key_b);
    auto b1 = store.begin_local_acquire(key_b, hash_b, 2, false, "owner-1", 2000);
    auto b2 = store.begin_local_acquire(key_b, hash_b, 2, false, "owner-1", 2000);
    ASSERT_TRUE(b1.has_value() && b2.has_value());

    EXPECT_FALSE(store.finish_remote_acquire(key_b, hash_b, RemoteAcquireOutcome::Allowed, "owner-1", 2001,
                                             b2->proposed_count)
                         .has_value());
    auto sync_b = store.finish_remote_acquire(key_b, hash_b, RemoteAcquireOutcome::Denied, "owner-1", 2002,
                                              b1->proposed_count);
    ASSERT_TRUE(sync_b.has_value());
    EXPECT_EQ(sync_b->owner_node_id, "owner-1");
    EXPECT_EQ(sync_b->count, 1U);
    EXPECT_FALSE(store.finish_remote_sync(key_b, hash_b, true, 2003).has_value());
}

TEST(ConcurrencyLimitStoreTest, OwnerCallerRoleTransitionsCleanUpProperly) {
    ConcurrencyMemoryBudget budget;
    ConcurrencyLimitStore store(budget);
    const std::string_view key = "migrating-key";
    const std::uint64_t hash = rate_limit_hash64(key);

    // Start as Owner with 1 local + 2 remote.
    ASSERT_TRUE(store.begin_local_acquire(key, hash, 10, true, {}, 1000).has_value());
    ASSERT_TRUE(store.apply_remote_record(key, hash, "node-b", 1, 1, 2, 10, 1000).has_value());
    EXPECT_EQ(store.query_total(key, hash), 3U);

    // Ring changes: now we are Caller for "owner-2"!
    // Remote nodes must be cleared and proposed count must ONLY reflect local self (1 + 1 = 2, NOT 3 + 1 = 4!).
    auto caller_plan = store.begin_local_acquire(key, hash, 10, false, "owner-2", 1010);
    ASSERT_TRUE(caller_plan.has_value());
    EXPECT_EQ(caller_plan->kind, LocalAcquirePlanKind::NeedsRemoteRecord);
    EXPECT_EQ(caller_plan->proposed_count, 2U);
    EXPECT_EQ(store.stats().remote_node_count, 0U);
    EXPECT_FALSE(store.finish_remote_acquire(key, hash, RemoteAcquireOutcome::Allowed, "owner-2", 1015).has_value());
    EXPECT_EQ(store.query_local_active(key, hash), 2U);

    // Ring changes back: now we are Owner again!
    // Must keep active_count=2 in place, admit +1 -> 3, AND emit old_owner_reset(count=0) for "owner-2"!
    auto back_to_owner = store.begin_local_acquire(key, hash, 10, true, {}, 1020);
    ASSERT_TRUE(back_to_owner.has_value());
    EXPECT_EQ(back_to_owner->kind, LocalAcquirePlanKind::CompletedAllowed);
    EXPECT_EQ(back_to_owner->current_total, 3U);
    ASSERT_TRUE(back_to_owner->old_owner_reset.has_value());
    EXPECT_EQ(back_to_owner->old_owner_reset->owner_node_id, "owner-2");
    EXPECT_EQ(back_to_owner->old_owner_reset->count, 0U);
}

TEST(ConcurrencyLimitServiceTest, MultiWorkerCrossEventLoopRoutingAndAutoSweep) {
    fiber::event::EventLoopGroup workers(4);
    workers.start();

    ConcurrencyServiceOptions opts;
    opts.store.expire_ttl_millis = 40;
    opts.sweep_interval = 15ms;
    ConcurrencyLimitService service(workers, opts);
    ASSERT_TRUE(service.init());

    std::promise<bool> done;
    fiber::async::spawn(workers.at(0), [&]() -> fiber::async::DetachedTask {
        bool ok = true;
        // Exercise keys landing across all 4 EventLoop shards from worker 0.
        for (int i = 0; i < 32; ++i) {
            const std::string key = "shard-key-" + std::to_string(i);
            auto res = co_await service.apply_remote_record(key, "peer-1", 1, 1, 2, 5);
            if (!res || res->decision != ConcurrencyDecision::Allowed || res->current_total != 2) {
                ok = false;
                break;
            }
        }
        auto before = co_await service.stats();
        ok = ok && before.record_count == 32 && before.remote_node_count == 32;

        // Wait for automatic per-shard sweep timers to expire all 32 remote nodes.
        co_await fiber::async::sleep(120ms);
        auto after = co_await service.stats();
        ok = ok && after.record_count == 0 && after.remote_node_count == 0;

        co_await service.shutdown();
        done.set_value(ok);
    });

    EXPECT_TRUE(done.get_future().get());
    workers.stop();
    workers.join();
}

TEST(ConcurrencyLimitCoordinatorTest, TwoNodeClusterAggregationRetryRestartAndKeepalive) {
    fiber::event::EventLoopGroup workers_a(2);
    fiber::event::EventLoopGroup workers_b(2);
    workers_a.start();
    workers_b.start();

    ConcurrencyServiceOptions svc_opts;
    svc_opts.store.expire_ttl_millis = 140;
    svc_opts.sweep_interval = 20ms;

    ConcurrencyLimitService service_a(workers_a, svc_opts);
    ConcurrencyLimitService service_b(workers_b, svc_opts);
    ASSERT_TRUE(service_a.init());
    ASSERT_TRUE(service_b.init());

    RateLimitShardRing ring_a;
    RateLimitShardRing ring_b;
    ASSERT_TRUE(ring_a.update(1, {make_node("node-a", "127.0.0.1", 18001, true),
                                  make_node("node-b", "127.0.0.1", 18002, false)})
                        .has_value());
    ASSERT_TRUE(ring_b.update(1, {make_node("node-a", "127.0.0.1", 18001, false),
                                  make_node("node-b", "127.0.0.1", 18002, true)})
                        .has_value());

    const std::string key = find_key_owned_by(ring_a, "node-a");
    ASSERT_FALSE(key.empty());

    InProcessClusterTransport transport;
    transport.register_node("node-a", &service_a);
    transport.register_node("node-b", &service_b);

    ConcurrencyCoordinatorOptions coord_opts_a;
    coord_opts_a.instance_epoch = 10;
    coord_opts_a.keepalive_interval_millis = 40;
    coord_opts_a.keepalive_scan_interval = 20ms;
    coord_opts_a.sync_retry_delay = 10ms;

    ConcurrencyCoordinatorOptions coord_opts_b = coord_opts_a;
    coord_opts_b.instance_epoch = 20;

    ConcurrencyLimitCoordinator coord_a(service_a, ring_a, &transport, "node-a", coord_opts_a);
    ConcurrencyLimitCoordinator coord_b(service_b, ring_b, &transport, "node-b", coord_opts_b);
    ASSERT_TRUE(coord_a.init());
    ASSERT_TRUE(coord_b.init());

    std::promise<bool> done;
    fiber::async::spawn(workers_b.at(0), [&]() -> fiber::async::DetachedTask {
        bool ok = true;

        // 1. Node A (Owner) acquires 1 locally -> zero remote RPCs.
        auto a1 = co_await coord_a.acquire(key, 3);
        EXPECT_TRUE(a1.has_value());
        EXPECT_EQ(a1->decision, ConcurrencyDecision::Allowed);
        EXPECT_EQ(a1->current_total, 1U);
        EXPECT_EQ(transport.record_calls(), 0U);

        // 2. Node B (Caller) acquires 2 remotely -> total reaches 3.
        auto b1 = co_await coord_b.acquire(key, 3);
        auto b2 = co_await coord_b.acquire(key, 3);
        EXPECT_TRUE(b1.has_value());
        EXPECT_TRUE(b2.has_value());
        EXPECT_EQ(b1->decision, ConcurrencyDecision::Allowed);
        EXPECT_EQ(b2->decision, ConcurrencyDecision::Allowed);
        EXPECT_EQ(b2->current_total, 3U);

        // 3. 4th request from either Node A or Node B is Denied.
        auto a_denied = co_await coord_a.acquire(key, 3);
        auto b_denied = co_await coord_b.acquire(key, 3);
        EXPECT_TRUE(a_denied.has_value());
        EXPECT_EQ(a_denied->decision, ConcurrencyDecision::Denied);
        EXPECT_TRUE(b_denied.has_value());
        EXPECT_EQ(b_denied->decision, ConcurrencyDecision::Denied);

        // 4. Hold permits longer than expire_ttl_millis (140ms): keepalive (40ms) keeps Node B's 2 alive!
        co_await fiber::async::sleep(220ms);
        EXPECT_EQ(co_await service_a.query_total(key), 3U);

        // 5. Inject 1 transient sync failure on release: retry recovers and Owner drops to 2 then 1.
        transport.set_fail_next_syncs(1);
        co_await coord_b.release_and_wait(std::move(b1->permit));
        EXPECT_EQ(co_await service_a.query_total(key), 2U);

        co_await coord_b.release_and_wait(std::move(b2->permit));
        EXPECT_EQ(co_await service_a.query_total(key), 1U);

        co_await coord_a.release_and_wait(std::move(a1->permit));
        EXPECT_EQ(co_await service_a.query_total(key), 0U);

        // 6. Simulate Node B acquiring 2 permits, "crashing" (shutting down without releasing),
        //    and restarting with a newer epoch (21): Owner immediately purges old epoch=20 count!
        auto crash_p1 = co_await coord_b.acquire(key, 3);
        auto crash_p2 = co_await coord_b.acquire(key, 3);
        EXPECT_TRUE(crash_p1.has_value());
        EXPECT_TRUE(crash_p2.has_value());
        EXPECT_EQ(co_await service_a.query_total(key), 2U);

        co_await coord_b.shutdown();
        co_await service_b.shutdown();
        EXPECT_TRUE(service_b.init());

        ConcurrencyCoordinatorOptions coord_opts_b_restarted = coord_opts_b;
        coord_opts_b_restarted.instance_epoch = 21;
        ConcurrencyLimitCoordinator coord_b_restarted(service_b, ring_b, &transport, "node-b", coord_opts_b_restarted);
        EXPECT_TRUE(coord_b_restarted.init());

        auto after_restart = co_await coord_b_restarted.acquire(key, 3);
        EXPECT_TRUE(after_restart.has_value());
        if (after_restart) {
            EXPECT_EQ(after_restart->decision, ConcurrencyDecision::Allowed);
            EXPECT_EQ(after_restart->current_total, 1U);
            co_await coord_b_restarted.release_and_wait(std::move(after_restart->permit));
        }
        EXPECT_EQ(co_await service_a.query_total(key), 0U);

        // 7. Error propagation: remote failure returns OwnerRequestFailed so caller decides fail-open/close.
        transport.set_fail_all_records(true);
        auto failed = co_await coord_b_restarted.acquire(key, 3);
        EXPECT_FALSE(failed.has_value());
        if (!failed) {
            EXPECT_EQ(failed.error().code, ConcurrencyErrorCode::OwnerRequestFailed);
        }
        transport.set_fail_all_records(false);

        co_await coord_b_restarted.shutdown();
        co_await coord_a.shutdown();
        co_await service_b.shutdown();
        co_await service_a.shutdown();
        done.set_value(!::testing::Test::HasFailure());
    });

    EXPECT_TRUE(done.get_future().get());
    workers_b.stop();
    workers_b.join();
    workers_a.stop();
    workers_a.join();
}

TEST(ConcurrencyLimitCoordinatorTest, OwnerCapacityExceededPropagatesToCallerWithoutLeakingPending) {
    fiber::event::EventLoopGroup workers_a(1);
    fiber::event::EventLoopGroup workers_b(1);
    workers_a.start();
    workers_b.start();

    ConcurrencyServiceOptions tight_owner_opts;
    tight_owner_opts.max_memory_bytes = 512; // Too small to hold hash buckets + peer + record
    ConcurrencyLimitService service_a(workers_a, tight_owner_opts);
    ConcurrencyLimitService service_b(workers_b);
    ASSERT_TRUE(service_a.init());
    ASSERT_TRUE(service_b.init());

    RateLimitShardRing ring_a;
    RateLimitShardRing ring_b;
    ASSERT_TRUE(ring_a.update(1, {make_node("node-a", "127.0.0.1", 18001, true),
                                  make_node("node-b", "127.0.0.1", 18002, false)})
                        .has_value());
    ASSERT_TRUE(ring_b.update(1, {make_node("node-a", "127.0.0.1", 18001, false),
                                  make_node("node-b", "127.0.0.1", 18002, true)})
                        .has_value());

    const std::string key = find_key_owned_by(ring_a, "node-a");
    ASSERT_FALSE(key.empty());

    InProcessClusterTransport transport;
    transport.register_node("node-a", &service_a);
    transport.register_node("node-b", &service_b);

    ConcurrencyLimitCoordinator coord_b(service_b, ring_b, &transport, "node-b");
    ASSERT_TRUE(coord_b.init());

    std::promise<bool> done;
    fiber::async::spawn(workers_b.at(0), [&]() -> fiber::async::DetachedTask {
        auto res = co_await coord_b.acquire(key, 5);
        bool ok = !res && res.error().code == ConcurrencyErrorCode::CapacityExceeded;
        auto stats_b = co_await service_b.stats();
        // Caller rolled back pending_count and reclaimed TotalRecord cleanly.
        ok = ok && stats_b.record_count == 0;

        co_await coord_b.shutdown();
        co_await service_b.shutdown();
        co_await service_a.shutdown();
        done.set_value(ok);
    });

    EXPECT_TRUE(done.get_future().get());
    workers_b.stop();
    workers_b.join();
    workers_a.stop();
    workers_a.join();
}

TEST(ConcurrencyLimitCoordinatorTest, ConcurrentOutOfOrderAcquireAndLiveRoleSwitchConverge) {
    fiber::event::EventLoopGroup workers_a(2);
    fiber::event::EventLoopGroup workers_b(2);
    workers_a.start();
    workers_b.start();

    ConcurrencyLimitService service_a(workers_a);
    ConcurrencyLimitService service_b(workers_b);
    ASSERT_TRUE(service_a.init());
    ASSERT_TRUE(service_b.init());

    RateLimitShardRing ring_a;
    RateLimitShardRing ring_b;
    ASSERT_TRUE(ring_a.update(1, {make_node("node-a", "127.0.0.1", 18001, true),
                                  make_node("node-b", "127.0.0.1", 18002, false)})
                        .has_value());
    ASSERT_TRUE(ring_b.update(1, {make_node("node-a", "127.0.0.1", 18001, false),
                                  make_node("node-b", "127.0.0.1", 18002, true)})
                        .has_value());

    const std::string key = find_key_owned_by(ring_a, "node-a");
    ASSERT_FALSE(key.empty());

    InProcessClusterTransport transport;
    transport.register_node("node-a", &service_a);
    transport.register_node("node-b", &service_b);

    ConcurrencyCoordinatorOptions opts_a;
    opts_a.instance_epoch = 1;
    ConcurrencyCoordinatorOptions opts_b;
    opts_b.instance_epoch = 2;

    ConcurrencyLimitCoordinator coord_a(service_a, ring_a, &transport, "node-a", opts_a);
    ConcurrencyLimitCoordinator coord_b(service_b, ring_b, &transport, "node-b", opts_b);
    ASSERT_TRUE(coord_a.init());
    ASSERT_TRUE(coord_b.init());

    // Delay seq=1 so seq=2 reaches Owner Node A BEFORE seq=1!
    transport.set_delay_record_seq(1, 30ms);

    std::promise<bool> done;
    fiber::async::spawn(workers_b.at(0), [&]() -> fiber::async::DetachedTask {
        std::optional<ConcurrencyAcquireOutcome> r1;
        std::optional<ConcurrencyAcquireOutcome> r2;
        fiber::async::WaitGroup wg;
        wg.add(2);

        fiber::async::spawn(workers_b.at(0), [&]() -> fiber::async::DetachedTask {
            auto res = co_await coord_b.acquire(key, 2);
            if (res) {
                r1.emplace(std::move(*res));
            }
            wg.done();
        });
        fiber::async::spawn(workers_b.at(0), [&]() -> fiber::async::DetachedTask {
            auto res = co_await coord_b.acquire(key, 2);
            if (res) {
                r2.emplace(std::move(*res));
            }
            wg.done();
        });
        co_await wg.join();

        EXPECT_TRUE(r1.has_value());
        EXPECT_TRUE(r2.has_value());
        if (r1 && r2) {
            EXPECT_EQ(r1->decision, ConcurrencyDecision::Allowed);
            EXPECT_EQ(r2->decision, ConcurrencyDecision::Allowed);
            EXPECT_EQ(co_await service_a.query_total(key), 2U);
            EXPECT_EQ(co_await service_b.query_local_active(key), 2U);

            // Live ring update: Node A leaves ring, Node B becomes sole Owner of `key`!
            EXPECT_TRUE(ring_b.update(2, {make_node("node-b", "127.0.0.1", 18002, true)}).has_value());

            // Node B acquires a 3rd permit locally as new Owner (preserves active=2 -> total=3, limit=3).
            auto r3 = co_await coord_b.acquire(key, 3);
            EXPECT_TRUE(r3.has_value());
            if (r3) {
                EXPECT_EQ(r3->decision, ConcurrencyDecision::Allowed);
                EXPECT_EQ(r3->current_total, 3U);
                co_await coord_b.release_and_wait(std::move(r3->permit));
            }
            co_await coord_b.release_and_wait(std::move(r1->permit));
            co_await coord_b.release_and_wait(std::move(r2->permit));
        }

        EXPECT_EQ(co_await service_b.query_total(key), 0U);
        EXPECT_EQ((co_await service_b.stats()).record_count, 0U);

        co_await coord_b.shutdown();
        co_await coord_a.shutdown();
        co_await service_b.shutdown();
        co_await service_a.shutdown();
        done.set_value(!::testing::Test::HasFailure());
    });

    EXPECT_TRUE(done.get_future().get());
    workers_b.stop();
    workers_b.join();
    workers_a.stop();
    workers_a.join();
}

TEST(ConcurrencyLimitCoordinatorTest, GeneratedInstanceEpochIsStrictlyMonotonic) {
    std::uint64_t previous = fiber::ai_server::generate_concurrency_instance_epoch();
    ASSERT_GT(previous, 0U);
    for (int i = 0; i < 1000; ++i) {
        const std::uint64_t current = fiber::ai_server::generate_concurrency_instance_epoch();
        EXPECT_GT(current, previous);
        previous = current;
    }
}

TEST(ConcurrencyLimitCoordinatorTest, RingPeerRemovalPurgesGhostQuotaAndResetsEpoch) {
    fiber::event::EventLoopGroup workers_a(2);
    fiber::event::EventLoopGroup workers_b(2);
    workers_a.start();
    workers_b.start();

    ConcurrencyLimitService service_a(workers_a);
    ConcurrencyLimitService service_b(workers_b);
    ASSERT_TRUE(service_a.init());
    ASSERT_TRUE(service_b.init());

    RateLimitShardRing ring_a;
    RateLimitShardRing ring_b;
    ASSERT_TRUE(ring_a.update(1, {make_node("node-a", "127.0.0.1", 18001, true),
                                  make_node("node-b", "127.0.0.1", 18002, false)})
                        .has_value());
    ASSERT_TRUE(ring_b.update(1, {make_node("node-a", "127.0.0.1", 18001, false),
                                  make_node("node-b", "127.0.0.1", 18002, true)})
                        .has_value());

    const std::string key = find_key_owned_by(ring_a, "node-a");
    ASSERT_FALSE(key.empty());

    InProcessClusterTransport transport;
    transport.register_node("node-a", &service_a);
    transport.register_node("node-b", &service_b);

    ConcurrencyCoordinatorOptions opts_a;
    opts_a.instance_epoch = 100;
    ConcurrencyCoordinatorOptions opts_b;
    opts_b.instance_epoch = 500;

    ConcurrencyLimitCoordinator coord_a(service_a, ring_a, &transport, "node-a", opts_a);
    ConcurrencyLimitCoordinator coord_b(service_b, ring_b, &transport, "node-b", opts_b);
    ASSERT_TRUE(coord_a.init());
    ASSERT_TRUE(coord_b.init());

    std::promise<bool> done;
    fiber::async::spawn(workers_b.at(0), [&]() -> fiber::async::DetachedTask {
        // Node B fills the quota (2/2), so Node A is denied.
        auto b1 = co_await coord_b.acquire(key, 2);
        auto b2 = co_await coord_b.acquire(key, 2);
        EXPECT_TRUE(b1.has_value() && b1->decision == ConcurrencyDecision::Allowed);
        EXPECT_TRUE(b2.has_value() && b2->decision == ConcurrencyDecision::Allowed);
        auto a_denied = co_await coord_a.acquire(key, 2);
        EXPECT_TRUE(a_denied.has_value() && a_denied->decision == ConcurrencyDecision::Denied);

        // Node B leaves membership (e.g. crash/scale-in): ring watcher on Node A purges Node B immediately.
        EXPECT_TRUE(ring_a.update(2, {make_node("node-a", "127.0.0.1", 18001, true)}).has_value());
        bool purged = false;
        for (int attempt = 0; attempt < 50; ++attempt) {
            const auto stats = co_await service_a.stats();
            if (co_await service_a.query_total(key) == 0U && stats.peer_count == 0U) {
                purged = true;
                break;
            }
            co_await fiber::async::sleep(5ms);
        }
        EXPECT_TRUE(purged);

        // Node A can immediately acquire without waiting for the 5-minute TTL.
        auto a_allowed = co_await coord_a.acquire(key, 2);
        EXPECT_TRUE(a_allowed.has_value() && a_allowed->decision == ConcurrencyDecision::Allowed);
        if (a_allowed && a_allowed->permit.active()) {
            co_await coord_a.release_and_wait(std::move(a_allowed->permit));
        }

        // Node B rejoins with a smaller epoch (simulating host replacement with clock skew): must NOT be 429'd!
        co_await coord_b.shutdown();
        co_await service_b.shutdown();
        EXPECT_TRUE(service_b.init());
        EXPECT_TRUE(ring_a.update(3, {make_node("node-a", "127.0.0.1", 18001, true),
                                      make_node("node-b", "127.0.0.1", 18002, false)})
                            .has_value());
        ConcurrencyCoordinatorOptions opts_b_rejoined;
        opts_b_rejoined.instance_epoch = 100;
        ConcurrencyLimitCoordinator coord_b_rejoined(service_b, ring_b, &transport, "node-b", opts_b_rejoined);
        EXPECT_TRUE(coord_b_rejoined.init());

        auto b_rejoined = co_await coord_b_rejoined.acquire(key, 2);
        EXPECT_TRUE(b_rejoined.has_value());
        if (b_rejoined) {
            EXPECT_EQ(b_rejoined->decision, ConcurrencyDecision::Allowed);
            EXPECT_EQ(b_rejoined->current_total, 1U);
            co_await coord_b_rejoined.release_and_wait(std::move(b_rejoined->permit));
        }
        EXPECT_EQ(co_await service_a.query_total(key), 0U);

        co_await coord_b_rejoined.shutdown();
        co_await coord_a.shutdown();
        co_await service_b.shutdown();
        co_await service_a.shutdown();
        done.set_value(!::testing::Test::HasFailure());
    });

    EXPECT_TRUE(done.get_future().get());
    workers_b.stop();
    workers_b.join();
    workers_a.stop();
    workers_a.join();
}

std::uint16_t listener_bound_port(int fd) {
    sockaddr_storage storage{};
    socklen_t len = sizeof(storage);
    if (::getsockname(fd, reinterpret_cast<sockaddr *>(&storage), &len) != 0) {
        return 0;
    }
    fiber::net::SocketAddress addr;
    if (!fiber::net::SocketAddress::from_sockaddr(reinterpret_cast<sockaddr *>(&storage), len, addr)) {
        return 0;
    }
    return addr.port();
}

int send_raw_http_status(std::uint16_t port, std::string_view raw_request) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return 0;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return 0;
    }
    const char *ptr = raw_request.data();
    std::size_t left = raw_request.size();
    while (left > 0) {
        const ssize_t written = ::send(fd, ptr, left, 0);
        if (written <= 0) {
            ::close(fd);
            return 0;
        }
        ptr += written;
        left -= static_cast<std::size_t>(written);
    }
    std::string response;
    char buf[1024];
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        response.append(buf, static_cast<std::size_t>(n));
        if (response.find("\r\n") != std::string::npos) {
            break;
        }
    }
    ::close(fd);
    const std::size_t sp1 = response.find(' ');
    if (sp1 == std::string::npos || sp1 + 4 > response.size()) {
        return 0;
    }
    return std::stoi(response.substr(sp1 + 1, 3));
}

TEST(ConcurrencyLimitHttpCodecTest, RoundTripsRecordAndSyncIncludingUint64Max) {
    constexpr std::uint64_t kMaxU64 = std::numeric_limits<std::uint64_t>::max();
    const std::string tricky_key = "user:\"a\\b\nc";

    auto enc_rec_req = encode_concurrency_record_request(ConcurrencyHttpRecordRequest{
            .key = tricky_key,
            .caller_node_id = "node-01",
            .instance_epoch = kMaxU64,
            .seq = kMaxU64 - 1,
            .proposed_count = 7,
            .max_concurrency = 0,
    });
    ASSERT_TRUE(enc_rec_req.has_value());

    fiber::mem::BufPool pool;
    auto dec_rec_req = decode_concurrency_record_request(*enc_rec_req, pool);
    ASSERT_TRUE(dec_rec_req.has_value());
    EXPECT_EQ(dec_rec_req->key, tricky_key);
    EXPECT_EQ(dec_rec_req->caller_node_id, "node-01");
    EXPECT_EQ(dec_rec_req->instance_epoch, kMaxU64);
    EXPECT_EQ(dec_rec_req->seq, kMaxU64 - 1);
    EXPECT_EQ(dec_rec_req->proposed_count, 7U);
    EXPECT_EQ(dec_rec_req->max_concurrency, 0U);

    auto enc_rec_resp = encode_concurrency_record_response(ConcurrencyHttpRecordResponse{
            .allowed = true,
            .current_total = kMaxU64,
            .max_concurrency = kMaxU64,
    });
    ASSERT_TRUE(enc_rec_resp.has_value());
    auto dec_rec_resp = decode_concurrency_record_response(*enc_rec_resp, pool);
    ASSERT_TRUE(dec_rec_resp.has_value());
    EXPECT_TRUE(dec_rec_resp->allowed);
    EXPECT_EQ(dec_rec_resp->current_total, kMaxU64);
    EXPECT_EQ(dec_rec_resp->max_concurrency, kMaxU64);

    auto enc_sync_req = encode_concurrency_sync_request(ConcurrencyHttpSyncRequest{
            .key = "k-sync",
            .caller_node_id = "node-02",
            .instance_epoch = kMaxU64,
            .seq = 12345,
            .count = 0,
    });
    ASSERT_TRUE(enc_sync_req.has_value());
    auto dec_sync_req = decode_concurrency_sync_request(*enc_sync_req, pool);
    ASSERT_TRUE(dec_sync_req.has_value());
    EXPECT_EQ(dec_sync_req->key, "k-sync");
    EXPECT_EQ(dec_sync_req->caller_node_id, "node-02");
    EXPECT_EQ(dec_sync_req->instance_epoch, kMaxU64);
    EXPECT_EQ(dec_sync_req->seq, 12345U);
    EXPECT_EQ(dec_sync_req->count, 0U);

    auto enc_sync_resp = encode_concurrency_sync_response(ConcurrencyHttpSyncResponse{
            .applied = false,
            .stale = true,
            .current_total = 42,
    });
    ASSERT_TRUE(enc_sync_resp.has_value());
    auto dec_sync_resp = decode_concurrency_sync_response(*enc_sync_resp, pool);
    ASSERT_TRUE(dec_sync_resp.has_value());
    EXPECT_FALSE(dec_sync_resp->applied);
    EXPECT_TRUE(dec_sync_resp->stale);
    EXPECT_EQ(dec_sync_resp->current_total, 42U);
}

TEST(ConcurrencyLimitHttpCodecTest, RejectsInvalidFieldsAndMapsHttpErrors) {
    fiber::mem::BufPool pool;

    auto empty = decode_concurrency_record_request("", pool);
    ASSERT_FALSE(empty.has_value());
    EXPECT_EQ(empty.error().code, ConcurrencyPayloadErrorCode::EmptyBody);

    auto missing = decode_concurrency_record_request(
            R"({"key":"u1","caller_node_id":"n1","instance_epoch":1,"seq":1,"proposed_count":1})", pool);
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().code, ConcurrencyPayloadErrorCode::InvalidJson);

    auto zero_proposed = decode_concurrency_record_request(
            R"({"key":"u1","caller_node_id":"n1","instance_epoch":1,"seq":1,"proposed_count":0,"max_concurrency":1})",
            pool);
    ASSERT_FALSE(zero_proposed.has_value());
    EXPECT_EQ(zero_proposed.error().code, ConcurrencyPayloadErrorCode::InvalidValue);

    auto negative = decode_concurrency_sync_request(
            R"({"key":"u1","caller_node_id":"n1","instance_epoch":1,"seq":1,"count":-1})", pool);
    ASSERT_FALSE(negative.has_value());

    std::string huge(fiber::ai_server::kMaxConcurrencyLimitHttpBodyBytes + 1, 'a');
    auto too_large = decode_concurrency_sync_request(huge, pool);
    ASSERT_FALSE(too_large.has_value());
    EXPECT_EQ(too_large.error().code, ConcurrencyPayloadErrorCode::TooLarge);

    EXPECT_EQ(decode_concurrency_http_error(507, R"({"ok":false,"code":"capacity_exceeded","message":"full"})", pool),
              ConcurrencyErrorCode::CapacityExceeded);
    EXPECT_EQ(decode_concurrency_http_error(500, R"({"code":"capacity_exceeded"})", pool),
              ConcurrencyErrorCode::CapacityExceeded);
    EXPECT_EQ(decode_concurrency_http_error(507, "", pool), ConcurrencyErrorCode::CapacityExceeded);
    EXPECT_EQ(decode_concurrency_http_error(400, R"({"ok":false,"code":"invalid_request","message":"bad"})", pool),
              ConcurrencyErrorCode::InvalidRequest);
    EXPECT_EQ(decode_concurrency_http_error(503, R"({"ok":false,"code":"stopping","message":"bye"})", pool),
              ConcurrencyErrorCode::Stopping);
    EXPECT_EQ(decode_concurrency_http_error(409, R"({"ok":false,"code":"stale_epoch","message":"stale"})", pool),
              ConcurrencyErrorCode::StaleEpoch);
    EXPECT_EQ(decode_concurrency_http_error(409, "", pool), ConcurrencyErrorCode::StaleEpoch);
    EXPECT_EQ(decode_concurrency_http_error(500, R"({"ok":false,"code":"internal_error"})", pool),
              ConcurrencyErrorCode::OwnerRequestFailed);
}

TEST(ConcurrencyLimitHttpIntegrationTest, TwoNodeLoopbackHttpWithSharedStealablePoolAndCapacity507) {
    fiber::event::EventLoopGroup accept_a(1);
    fiber::event::EventLoopGroup workers_a(2);
    fiber::event::EventLoopGroup workers_b(2);
    accept_a.start();
    workers_a.start();
    workers_b.start();

    // Node A runs an HTTP/1.1 server exposing /internal/llm/concurrency-limit/{record,sync}.
    ConcurrencyLimitService service_a(workers_a);
    ASSERT_TRUE(service_a.init());

    // Node A2 runs a tiny-budget server to test real HTTP 507 CapacityExceeded round-trip.
    ConcurrencyServiceOptions tiny_opts;
    tiny_opts.max_memory_bytes = 512;
    ConcurrencyLimitService service_tiny(workers_a, tiny_opts);
    ASSERT_TRUE(service_tiny.init());

    fiber::http::Server server_a(
            accept_a.at(0),
            [&](fiber::http::HttpExchange &exchange) -> fiber::async::Task<void> {
                const std::string_view path = exchange.uri().path;
                ConcurrencyLimitHttpHandler handler(service_a);
                if (path == kConcurrencyLimitRecordPath) {
                    co_await handler.handle_record(exchange);
                } else if (path == kConcurrencyLimitSyncPath) {
                    co_await handler.handle_sync(exchange);
                }
            },
            &workers_a);

    fiber::http::Server server_tiny(
            accept_a.at(0),
            [&](fiber::http::HttpExchange &exchange) -> fiber::async::Task<void> {
                const std::string_view path = exchange.uri().path;
                ConcurrencyLimitHttpHandler handler(service_tiny);
                if (path == kConcurrencyLimitRecordPath) {
                    co_await handler.handle_record(exchange);
                } else if (path == kConcurrencyLimitSyncPath) {
                    co_await handler.handle_sync(exchange);
                }
            },
            &workers_a);

    std::promise<std::pair<std::uint16_t, std::uint16_t>> ports_promise;
    fiber::async::spawn(accept_a.at(0), [&]() -> fiber::async::DetachedTask {
        fiber::http::Http1Endpoint::Options opts;
        opts.address = fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 0);
        auto *ep_a = server_a.add_endpoint<fiber::http::Http1Endpoint>(opts);
        auto *ep_tiny = server_tiny.add_endpoint<fiber::http::Http1Endpoint>(opts);
        const bool started = ep_a != nullptr && ep_tiny != nullptr && server_a.start().has_value() &&
                             server_tiny.start().has_value();
        if (!started) {
            ports_promise.set_value({0, 0});
            co_return;
        }
        fiber::async::spawn(accept_a.at(0), [&]() -> fiber::async::DetachedTask { co_await server_a.serve(); });
        fiber::async::spawn(accept_a.at(0), [&]() -> fiber::async::DetachedTask { co_await server_tiny.serve(); });
        ports_promise.set_value(
                {listener_bound_port(ep_a->listener_fd()), listener_bound_port(ep_tiny->listener_fd())});
    });

    const auto [port_a, port_tiny] = ports_promise.get_future().get();
    ASSERT_NE(port_a, 0);
    ASSERT_NE(port_tiny, 0);

    // Verify handler HTTP validation directly (405 / 415 / 400).
    EXPECT_EQ(send_raw_http_status(port_a, "GET /internal/llm/concurrency-limit/record HTTP/1.1\r\n"
                                           "Host: 127.0.0.1\r\nConnection: close\r\n\r\n"),
              405);
    EXPECT_EQ(send_raw_http_status(port_a, "POST /internal/llm/concurrency-limit/record HTTP/1.1\r\n"
                                           "Host: 127.0.0.1\r\nContent-Type: text/plain\r\n"
                                           "Content-Length: 2\r\nConnection: close\r\n\r\n{}"),
              415);
    EXPECT_EQ(send_raw_http_status(port_a, "POST /internal/llm/concurrency-limit/record HTTP/1.1\r\n"
                                           "Host: 127.0.0.1\r\nContent-Type: application/json\r\n"
                                           "Content-Length: 2\r\nConnection: close\r\n\r\n{}"),
              400);

    // Node B shares ONE StealableHttp1ConnectionPoolSet across both TokenRateLimitRemoteClient and
    // ConcurrencyLimitRemoteClient (Plan B).
    fiber::http::StealableHttp1ConnectionPoolSet shared_pool(workers_b, fiber::http::Http1ConnectionPoolCore::Options{
                                                                                .max_idle_per_group = 4,
                                                                                .max_idle_total = 32,
                                                                                .idle_timeout = 30s,
                                                                                .initial_group_capacity = 8,
                                                                        });
    ASSERT_TRUE(shared_pool.init());

    TokenRateLimitRemoteClient token_client(shared_pool);
    ConcurrencyLimitRemoteClient concurrency_client(shared_pool);
    ASSERT_TRUE(token_client.init());
    ASSERT_TRUE(concurrency_client.init());

    ConcurrencyLimitService service_b(workers_b);
    ASSERT_TRUE(service_b.init());

    RateLimitShardRing ring_b;
    ASSERT_TRUE(ring_b.update(1, {make_node("node-a", "127.0.0.1", port_a, false),
                                  make_node("node-b", "127.0.0.1", 19002, true)})
                        .has_value());
    EXPECT_EQ(ring_b.local_node_id(), std::optional<std::string>("node-b"));

    const std::string key = find_key_owned_by(ring_b, "node-a");
    ASSERT_FALSE(key.empty());

    // Empty self_node_id -> Coordinator resolves automatically from ring_b.local_node_id()!
    ConcurrencyLimitCoordinator coord_b(service_b, ring_b, &concurrency_client);
    ASSERT_TRUE(coord_b.init());

    std::promise<bool> done;
    fiber::async::spawn(workers_b.at(0), [&]() -> fiber::async::DetachedTask {
        // 1. Acquire 2 permits from worker 0 over real HTTP/1.1 -> Owner Node A aggregates to 2.
        auto p1 = co_await coord_b.acquire(key, 2);
        auto p2 = co_await coord_b.acquire(key, 2);
        EXPECT_TRUE(p1.has_value());
        EXPECT_TRUE(p2.has_value());
        if (p1 && p2) {
            EXPECT_EQ(p1->decision, ConcurrencyDecision::Allowed);
            EXPECT_EQ(p2->decision, ConcurrencyDecision::Allowed);
            EXPECT_EQ(p2->current_total, 2U);
            EXPECT_EQ(co_await service_a.query_total(key), 2U);

            // 3rd request is Denied over real HTTP/1.1.
            auto p3 = co_await coord_b.acquire(key, 2);
            EXPECT_TRUE(p3.has_value());
            if (p3) {
                EXPECT_EQ(p3->decision, ConcurrencyDecision::Denied);
                EXPECT_EQ(p3->current_total, 2U);
            }

            // Release both -> Owner Node A drops cleanly back to 0.
            co_await coord_b.release_and_wait(std::move(p1->permit));
            EXPECT_EQ(co_await service_a.query_total(key), 1U);
            co_await coord_b.release_and_wait(std::move(p2->permit));
            EXPECT_EQ(co_await service_a.query_total(key), 0U);
        }

        // 2. Point ring to tiny-budget Owner -> real HTTP 507 maps to CapacityExceeded without leaking pending!
        EXPECT_TRUE(ring_b.update(2, {make_node("node-a", "127.0.0.1", port_tiny, false),
                                      make_node("node-b", "127.0.0.1", 19002, true)})
                            .has_value());
        auto oom = co_await coord_b.acquire(key, 5);
        EXPECT_FALSE(oom.has_value());
        if (!oom) {
            EXPECT_EQ(oom.error().code, ConcurrencyErrorCode::CapacityExceeded);
            EXPECT_EQ(oom.error().status_code, 507);
        }
        EXPECT_EQ((co_await service_b.stats()).record_count, 0U);

        // Shutdown in strict Plan B order: coordinator -> clients -> service -> shared pool.
        co_await coord_b.shutdown();
        co_await token_client.shutdown();
        co_await concurrency_client.shutdown();
        co_await service_b.shutdown();
        co_await shared_pool.shutdown_async();
        done.set_value(!::testing::Test::HasFailure());
    });

    EXPECT_TRUE(done.get_future().get());

    std::promise<void> stop_a_done;
    fiber::async::spawn(accept_a.at(0), [&]() -> fiber::async::DetachedTask {
        co_await server_a.stop_and_wait();
        co_await server_tiny.stop_and_wait();
        co_await service_a.shutdown();
        co_await service_tiny.shutdown();
        stop_a_done.set_value();
    });
    stop_a_done.get_future().get();

    workers_b.stop();
    workers_b.join();
    workers_a.stop();
    workers_a.join();
    accept_a.stop();
    accept_a.join();
}

struct SimpleHttpReply {
    int status = 0;
    std::string body;
};

SimpleHttpReply post_llm_json(std::uint16_t port, std::string_view token, std::string_view body) {
    SimpleHttpReply reply;
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return reply;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return reply;
    }
    std::string req;
    req.reserve(body.size() + 256);
    req.append("POST /v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n");
    req.append("traceparent: 00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01\r\n");
    req.append("Authorization: Bearer ");
    req.append(token);
    req.append("\r\nContent-Length: ");
    req.append(std::to_string(body.size()));
    req.append("\r\nConnection: close\r\n\r\n");
    req.append(body);

    const char *ptr = req.data();
    std::size_t left = req.size();
    while (left > 0) {
        const ssize_t n = ::send(fd, ptr, left, 0);
        if (n <= 0) {
            ::close(fd);
            return reply;
        }
        ptr += n;
        left -= static_cast<std::size_t>(n);
    }
    std::string raw;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        raw.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    const std::size_t sp1 = raw.find(' ');
    if (sp1 != std::string::npos && sp1 + 4 <= raw.size()) {
        reply.status = std::stoi(raw.substr(sp1 + 1, 3));
    }
    const std::size_t sep = raw.find("\r\n\r\n");
    if (sep != std::string::npos) {
        reply.body = raw.substr(sep + 4);
    }
    return reply;
}

fiber::async::Task<bool> read_exact_cat_bytes(fiber::net::TcpStream &stream, std::uint8_t *dst,
                                              std::size_t len) noexcept {
    std::size_t offset = 0;
    while (offset < len) {
        auto r = co_await stream.read(dst + offset, len - offset);
        if (!r || *r == 0) {
            co_return false;
        }
        offset += *r;
    }
    co_return true;
}

std::string test_base64url_encode(std::string_view input) {
    std::string encoded =
            fiber::util::base64_encode(reinterpret_cast<const std::uint8_t *>(input.data()), input.size());
    for (char &ch: encoded) {
        if (ch == '+') {
            ch = '-';
        } else if (ch == '/') {
            ch = '_';
        }
    }
    while (!encoded.empty() && encoded.back() == '=') {
        encoded.pop_back();
    }
    return encoded;
}

std::string issue_test_bt1_token(std::string_view kid, std::string_view secret, std::string_view username,
                                 std::int64_t expires_s) {
    constexpr std::string_view kRandomBytes = "0123456789abcdef";
    std::string signing_input = "BT1.";
    signing_input.append(kid);
    signing_input.push_back('.');
    signing_input.append(test_base64url_encode(username));
    signing_input.push_back('.');
    signing_input.append(std::to_string(expires_s));
    signing_input.push_back('.');
    signing_input.append(test_base64url_encode(kRandomBytes));

    std::array<std::uint8_t, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0;
    if (!HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
              reinterpret_cast<const std::uint8_t *>(signing_input.data()), signing_input.size(), digest.data(),
              &digest_size)) {
        return {};
    }
    signing_input.push_back('.');
    signing_input.append(test_base64url_encode(
            std::string_view(reinterpret_cast<const char *>(digest.data()), static_cast<std::size_t>(digest_size))));
    return signing_input;
}

TEST(LlmProxyConcurrencyIntegrationTest, EnforcesPerModelPerUser429FailOpenOrderAndRemoteCatTransactions) {
    using fiber::ai_server::AiServerCatRequest;
    using fiber::ai_server::AiServerMetrics;
    using fiber::ai_server::Bt1Key;
    using fiber::ai_server::Bt1KeySnapshot;
    using fiber::ai_server::CompiledModelConcurrencyLimitRule;
    using fiber::ai_server::CompiledModelRateLimitRule;
    using fiber::ai_server::CompiledModelRoute;
    using fiber::ai_server::ConfigMetadata;
    using fiber::ai_server::LlmConfigSnapshot;
    using fiber::ai_server::LlmProjectSnapshot;
    using fiber::ai_server::LlmRequestHandler;
    using fiber::ai_server::LlmWireProtocol;
    using fiber::ai_server::ProjectProvider;
    using fiber::ai_server::ProviderApiToken;
    using fiber::ai_server::ProviderConfigSnapshot;
    using fiber::ai_server::ProviderConnectionManager;
    using fiber::ai_server::ProviderHttpClient;
    using fiber::ai_server::ProviderProtocol;
    using fiber::ai_server::ProviderProtocolType;
    using fiber::ai_server::ProviderRuntimeRegistry;
    using fiber::ai_server::TokenRateLimitCoordinator;
    using fiber::ai_server::TokenRateLimitService;
    using fiber::ai_server::UserGroupSnapshot;

    constexpr std::string_view kKid = "k1";
    constexpr std::string_view kSecret = "0123456789abcdef0123456789abcdef";
    const auto now_s =
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
                    .count();
    const std::string alice_token_str = issue_test_bt1_token(kKid, kSecret, "alice", now_s + 3600);
    const std::string bob_token_str = issue_test_bt1_token(kKid, kSecret, "bob", now_s + 3600);
    ASSERT_FALSE(alice_token_str.empty());
    ASSERT_FALSE(bob_token_str.empty());
    const std::string *alice_token = &alice_token_str;
    const std::string *bob_token = &bob_token_str;

    fiber::event::EventLoopGroup owner_group(1);
    fiber::event::EventLoopGroup entry_group(1);
    owner_group.start();
    entry_group.start();

    // Remote Owner services: normal + tiny (507 CapacityExceeded).
    ConcurrencyLimitService owner_service(owner_group);
    ASSERT_TRUE(owner_service.init());
    ConcurrencyServiceOptions tiny_opts;
    tiny_opts.max_memory_bytes = 512;
    ConcurrencyLimitService tiny_service(owner_group, tiny_opts);
    ASSERT_TRUE(tiny_service.init());

    std::atomic<std::size_t> owner_record_hits{0};
    std::atomic<std::size_t> owner_cat_header_hits{0};
    std::atomic<bool> pause_first_provider{true};
    std::atomic<bool> first_provider_paused{false};
    std::atomic<bool> release_first_provider{false};

    fiber::http::Server owner_server(
            owner_group.at(0),
            [&](fiber::http::HttpExchange &exchange) -> fiber::async::Task<void> {
                const std::string_view path = exchange.uri().path;
                if (path == kConcurrencyLimitRecordPath) {
                    owner_record_hits.fetch_add(1, std::memory_order_relaxed);
                    // Internal peers always receive the CAT ids plus the inbound traceparent.
                    if (!exchange.request_headers().get("hi-trace-id").empty() &&
                        !exchange.request_headers().get("hi-span-id").empty() &&
                        exchange.request_headers().get("traceparent") ==
                                "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01") {
                        owner_cat_header_hits.fetch_add(1, std::memory_order_relaxed);
                    }
                    ConcurrencyLimitHttpHandler handler(owner_service);
                    co_await handler.handle_record(exchange);
                } else if (path == kConcurrencyLimitSyncPath) {
                    ConcurrencyLimitHttpHandler handler(owner_service);
                    co_await handler.handle_sync(exchange);
                }
            },
            &owner_group);

    fiber::http::Server tiny_server(
            owner_group.at(0),
            [&](fiber::http::HttpExchange &exchange) -> fiber::async::Task<void> {
                ConcurrencyLimitHttpHandler handler(tiny_service);
                if (exchange.uri().path == kConcurrencyLimitRecordPath) {
                    co_await handler.handle_record(exchange);
                } else if (exchange.uri().path == kConcurrencyLimitSyncPath) {
                    co_await handler.handle_sync(exchange);
                }
            },
            &owner_group);

    fiber::http::Server provider_server(
            owner_group.at(0),
            [&](fiber::http::HttpExchange &exchange) -> fiber::async::Task<void> {
                // Drain request body before replying.
                for (;;) {
                    auto chunk = co_await exchange.read_body(16 * 1024);
                    if (!chunk || chunk->complete()) {
                        break;
                    }
                }
                if (pause_first_provider.exchange(false, std::memory_order_acq_rel)) {
                    first_provider_paused.store(true, std::memory_order_release);
                    while (!release_first_provider.load(std::memory_order_acquire)) {
                        co_await fiber::async::sleep(2ms);
                    }
                }
                constexpr std::string_view kReply =
                        R"({"id":"cmpl-1","choices":[{"message":{"role":"assistant","content":"hi"}}]})";
                fiber::http::HttpHeaders headers(exchange.pool());
                headers.set_view("Content-Type", "application/json");
                (void) co_await fiber::ai_server::send_fixed_response(
                        exchange, headers, 200, reinterpret_cast<const std::uint8_t *>(kReply.data()), kReply.size());
            },
            &owner_group);

    std::promise<std::array<std::uint16_t, 3>> owner_ports_promise;
    fiber::async::spawn(owner_group.at(0), [&]() -> fiber::async::DetachedTask {
        fiber::http::Http1Endpoint::Options opts;
        opts.address = fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 0);
        auto *ep_owner = owner_server.add_endpoint<fiber::http::Http1Endpoint>(opts);
        auto *ep_tiny = tiny_server.add_endpoint<fiber::http::Http1Endpoint>(opts);
        auto *ep_provider = provider_server.add_endpoint<fiber::http::Http1Endpoint>(opts);
        if (!ep_owner || !ep_tiny || !ep_provider || !owner_server.start() || !tiny_server.start() ||
            !provider_server.start()) {
            owner_ports_promise.set_value({0, 0, 0});
            co_return;
        }
        fiber::async::spawn(owner_group.at(0), [&]() -> fiber::async::DetachedTask { co_await owner_server.serve(); });
        fiber::async::spawn(owner_group.at(0), [&]() -> fiber::async::DetachedTask { co_await tiny_server.serve(); });
        fiber::async::spawn(owner_group.at(0),
                            [&]() -> fiber::async::DetachedTask { co_await provider_server.serve(); });
        owner_ports_promise.set_value({listener_bound_port(ep_owner->listener_fd()),
                                       listener_bound_port(ep_tiny->listener_fd()),
                                       listener_bound_port(ep_provider->listener_fd())});
    });
    const auto [owner_port, tiny_port, provider_port] = owner_ports_promise.get_future().get();
    ASSERT_NE(owner_port, 0);
    ASSERT_NE(tiny_port, 0);
    ASSERT_NE(provider_port, 0);

    // Entry node with fake CAT collector, unified StealableHttp1ConnectionPoolSet, Token & Concurrency coordinators.
    fiber::net::TcpListener cat_collector(entry_group.at(0));
    fiber::async::WaitGroup cat_collector_wg;
    std::mutex cat_mutex;
    std::string cat_blob;
    std::unique_ptr<fiber::cat::CatClient> cat_client;

    fiber::http::StealableHttp1ConnectionPoolSet shared_pool(entry_group, fiber::http::Http1ConnectionPoolCore::Options{
                                                                                  .max_idle_per_group = 4,
                                                                                  .max_idle_total = 32,
                                                                                  .idle_timeout = 30s,
                                                                                  .initial_group_capacity = 8,
                                                                          });
    fiber::dns::SharedDnsCache2 dns_cache;
    ProviderConnectionManager provider_connections(entry_group, dns_cache, shared_pool);
    ProviderHttpClient provider_client(provider_connections, /*propagate_trace_headers=*/false);
    ProviderRuntimeRegistry provider_runtime;
    AiServerMetrics metrics(entry_group);

    RateLimitShardRing token_ring;
    TokenRateLimitService token_service(1);
    TokenRateLimitRemoteClient token_remote(shared_pool);
    TokenRateLimitCoordinator token_coordinator(token_service, token_ring, token_remote);

    RateLimitShardRing concurrency_ring;
    ConcurrencyLimitService entry_concurrency_service(entry_group);
    ConcurrencyLimitRemoteClient concurrency_remote(shared_pool);
    ConcurrencyLimitCoordinator concurrency_coordinator(entry_concurrency_service, concurrency_ring,
                                                        &concurrency_remote, "entry-node");

    std::shared_ptr<const LlmConfigSnapshot> config;
    fiber::http::Server entry_server(
            entry_group.at(0),
            [&](fiber::http::HttpExchange &exchange) -> fiber::async::Task<void> {
                AiServerCatRequest cat_request(exchange, cat_client.get());
                LlmRequestHandler handler(provider_client, provider_runtime, token_coordinator, metrics.worker(0), 0,
                                          nullptr, &concurrency_coordinator);
                co_await handler.handle(exchange, LlmWireProtocol::OpenAiChatCompletions, config, &cat_request);
            },
            &entry_group);

    std::promise<std::uint16_t> entry_port_promise;
    fiber::async::spawn(entry_group.at(0), [&]() -> fiber::async::DetachedTask {
        // Start local CAT TCP collector + CatClient.
        if (!cat_collector.bind({fiber::net::IpAddress::loopback_v4(), 0}, {})) {
            entry_port_promise.set_value(0);
            co_return;
        }
        const std::uint16_t cat_port = listener_bound_port(cat_collector.fd());
        cat_collector_wg.add();
        fiber::async::spawn(entry_group.at(0), [&]() -> fiber::async::DetachedTask {
            auto accepted = co_await cat_collector.accept();
            if (accepted) {
                cat_collector.close();
                fiber::net::TcpStream stream(entry_group.at(0), accepted->release_fd(), accepted->take_peer());
                for (;;) {
                    std::array<std::uint8_t, 4> prefix{};
                    if (!co_await read_exact_cat_bytes(stream, prefix.data(), prefix.size())) {
                        break;
                    }
                    const std::size_t size = (static_cast<std::size_t>(prefix[0]) << 24U) |
                                             (static_cast<std::size_t>(prefix[1]) << 16U) |
                                             (static_cast<std::size_t>(prefix[2]) << 8U) | prefix[3];
                    if (size == 0 || size > 2 * 1024 * 1024) {
                        break;
                    }
                    std::string frame(size, '\0');
                    if (!co_await read_exact_cat_bytes(stream, reinterpret_cast<std::uint8_t *>(frame.data()), size)) {
                        break;
                    }
                    std::lock_guard lock(cat_mutex);
                    cat_blob.append(frame);
                }
                stream.close();
            }
            cat_collector_wg.done();
        });

        fiber::cat::CatClientConfigParams cat_params{
                .app_key = "ai-server-concurrency-test",
                .hostname = "test-host",
                .ip = "127.0.0.1",
                .thread_group_name = "test",
                .thread_id = "0",
                .thread_name = "worker",
        };
        cat_params.bootstrap_collectors.emplace_back(fiber::net::IpAddress::loopback_v4(), cat_port);
        auto cat_cfg = fiber::cat::CatClientConfig::create(std::move(cat_params));
        fiber::cat::CatClientOptions cat_opts;
        cat_opts.enable_heartbeat = false;
        cat_opts.enable_system_stats = false;
        cat_opts.collector_connect_timeout = 50ms;
        cat_opts.collector_write_timeout = 50ms;
        cat_opts.reconnect_initial_delay = 10ms;
        cat_opts.reconnect_max_delay = 10ms;
        cat_opts.shutdown_drain_timeout = 50ms;
        cat_opts.aggregation_flush_interval = 10ms;
        if (!cat_cfg) {
            entry_port_promise.set_value(0);
            co_return;
        }
        auto created_cat = fiber::cat::CatClient::create(entry_group.at(0), std::move(*cat_cfg), cat_opts);
        if (!created_cat || !(*created_cat)->start()) {
            entry_port_promise.set_value(0);
            co_return;
        }
        cat_client = std::move(*created_cat);

        // Build LLM config with two models:
        // 1) "m-conc": max_concurrency_per_user = 1 (no token limit)
        // 2) "m-token-first": max_tokens_per_window = 0 AND max_concurrency_per_user = 1
        auto keys = std::make_shared<Bt1KeySnapshot>();
        keys->keys.push_back(Bt1Key{.kid = std::string(kKid), .secret = std::string(kSecret)});
        auto group = std::make_shared<UserGroupSnapshot>();
        group->name = "staff";
        group->users = {"alice", "bob"};
        auto prov_cfg = std::make_shared<ProviderConfigSnapshot>();
        prov_cfg->name = "primary";
        prov_cfg->base_url = "http://127.0.0.1:" + std::to_string(provider_port);
        prov_cfg->api_tokens = {{.name = "tok", .token = "tok"}};
        prov_cfg->protocols = {{.type = ProviderProtocolType::OpenAiChatCompletions,
                                .path = "/v1/chat/completions",
                                .model = "upstream"}};
        auto prov = std::make_shared<ProjectProvider>(ProjectProvider{.name = "primary", .config = prov_cfg});

        CompiledModelRoute route_conc;
        route_conc.model_name = "m-conc";
        route_conc.providers = {prov};
        route_conc.allow_user_groups = {group};
        route_conc.concurrency_limit = CompiledModelConcurrencyLimitRule{.max_concurrency_per_user = 1};

        CompiledModelRoute route_token_first;
        route_token_first.model_name = "m-token-first";
        route_token_first.providers = {prov};
        route_token_first.allow_user_groups = {group};
        route_token_first.rate_limit =
                CompiledModelRateLimitRule{.revision = 1, .window_duration_millis = 60'000, .max_tokens_per_window = 0};
        route_token_first.concurrency_limit = CompiledModelConcurrencyLimitRule{.max_concurrency_per_user = 1};

        auto project = std::make_shared<LlmProjectSnapshot>(
                ConfigMetadata{}, 1, std::vector<std::shared_ptr<const ProjectProvider>>{prov},
                std::vector<CompiledModelRoute>{route_conc, route_token_first});
        provider_runtime.reconcile(*project);
        config = std::make_shared<LlmConfigSnapshot>(
                LlmConfigSnapshot{.generation = 1, .bt1_keys = keys, .project = project});

        if (!dns_cache.init(entry_group.at(0)) || !shared_pool.init() || !co_await provider_connections.init() ||
            !token_ring.update(1, {make_node("entry-node", "127.0.0.1", 19001, true)}).has_value() ||
            !token_coordinator.init() ||
            !concurrency_ring.update(1, {make_node("owner-node", "127.0.0.1", owner_port, false)}).has_value() ||
            !concurrency_remote.init() || !entry_concurrency_service.init() || !concurrency_coordinator.init()) {
            entry_port_promise.set_value(0);
            co_return;
        }

        fiber::http::Http1Endpoint::Options ep_opts;
        ep_opts.address = fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 0);
        auto *ep = entry_server.add_endpoint<fiber::http::Http1Endpoint>(ep_opts);
        if (!ep || !entry_server.start()) {
            entry_port_promise.set_value(0);
            co_return;
        }
        fiber::async::spawn(entry_group.at(0), [&]() -> fiber::async::DetachedTask { co_await entry_server.serve(); });
        entry_port_promise.set_value(listener_bound_port(ep->listener_fd()));
    });
    const std::uint16_t entry_port = entry_port_promise.get_future().get();
    ASSERT_NE(entry_port, 0);

    // 1. Token rate limit runs BEFORE Concurrency limit: m-token-first returns 429 token_rate_limit_exceeded with
    //    ZERO concurrency record RPCs sent to Owner!
    const SimpleHttpReply token_blocked = post_llm_json(
            entry_port, *alice_token, R"({"model":"m-token-first","messages":[{"role":"user","content":"hi"}]})");
    EXPECT_EQ(token_blocked.status, 429);
    EXPECT_NE(token_blocked.body.find("token_rate_limit_exceeded"), std::string::npos);
    EXPECT_EQ(owner_record_hits.load(std::memory_order_acquire), 0U);

    // 2. Start Request 1 for alice (m-conc, limit=1) and wait until it is in-flight at mock provider.
    auto req1_future = std::async(std::launch::async, [&]() {
        return post_llm_json(entry_port, *alice_token,
                             R"({"model":"m-conc","messages":[{"role":"user","content":"first"}]})");
    });
    const auto wait_deadline = std::chrono::steady_clock::now() + 3s;
    while (!first_provider_paused.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < wait_deadline) {
        std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(first_provider_paused.load(std::memory_order_acquire));

    // 3. Concurrent Request 2 for alice (same user & model) is rejected with HTTP 429 concurrency_limit_exceeded!
    const SimpleHttpReply req2 = post_llm_json(entry_port, *alice_token,
                                               R"({"model":"m-conc","messages":[{"role":"user","content":"second"}]})");
    EXPECT_EQ(req2.status, 429);
    EXPECT_NE(req2.body.find("concurrency_limit_exceeded"), std::string::npos);

    // 4. Concurrent Request 3 for bob (different user, same model) is allowed (200)!
    const SimpleHttpReply req3 =
            post_llm_json(entry_port, *bob_token, R"({"model":"m-conc","messages":[{"role":"user","content":"bob"}]})");
    EXPECT_EQ(req3.status, 200);

    // 5. Release Request 1 -> completes (200) -> RAII release_async frees alice's slot on remote Owner.
    release_first_provider.store(true, std::memory_order_release);
    const SimpleHttpReply req1 = req1_future.get();
    EXPECT_EQ(req1.status, 200);

    // Wait briefly for detached release_async sync to settle on Owner, then verify alice succeeds again!
    bool alice_reallowed = false;
    for (int i = 0; i < 40; ++i) {
        std::this_thread::sleep_for(10ms);
        const SimpleHttpReply retry = post_llm_json(
                entry_port, *alice_token, R"({"model":"m-conc","messages":[{"role":"user","content":"after"}]})");
        if (retry.status == 200) {
            alice_reallowed = true;
            break;
        }
    }
    EXPECT_TRUE(alice_reallowed);
    EXPECT_GT(owner_cat_header_hits.load(std::memory_order_acquire), 0U);

    // 6. Fail-Open on StaleEpoch (409 state mismatch): Owner has a newer epoch for entry-node -> LLM proxy allows 200
    //    and emits a CAT Error event instead of falsely returning 429!
    {
        std::promise<void> bump_done;
        fiber::async::spawn(owner_group.at(0), [&]() -> fiber::async::DetachedTask {
            (void) co_await owner_service.apply_remote_sync("alice:m-conc", "entry-node",
                                                            concurrency_coordinator.instance_epoch() + 1000, 1, 0);
            bump_done.set_value();
        });
        bump_done.get_future().get();
    }
    const SimpleHttpReply stale_epoch_fail_open = post_llm_json(
            entry_port, *alice_token, R"({"model":"m-conc","messages":[{"role":"user","content":"stale-epoch"}]})");
    EXPECT_EQ(stale_epoch_fail_open.status, 200);

    // 7. Fail-Open on remote 507 CapacityExceeded: point ring to tiny_server -> LLM proxy still returns 200!
    ASSERT_TRUE(concurrency_ring.update(2, {make_node("tiny-owner", "127.0.0.1", tiny_port, false)}).has_value());
    const SimpleHttpReply oom_fail_open = post_llm_json(
            entry_port, *alice_token, R"({"model":"m-conc","messages":[{"role":"user","content":"oom"}]})");
    EXPECT_EQ(oom_fail_open.status, 200);

    // 8. Fail-Open on remote Owner failure (closed port) -> LLM proxy still returns 200!
    ASSERT_TRUE(concurrency_ring.update(3, {make_node("dead-owner", "127.0.0.1", 1, false)}).has_value());
    const SimpleHttpReply dead_fail_open = post_llm_json(
            entry_port, *alice_token, R"({"model":"m-conc","messages":[{"role":"user","content":"dead"}]})");
    EXPECT_EQ(dead_fail_open.status, 200);

    // 9. Token rate limit Fail-Open on remote Owner failure (closed port) -> LLM proxy returns 200 + CAT Error!
    ASSERT_TRUE(token_ring.update(2, {make_node("dead-token-owner", "127.0.0.1", 1, false)}).has_value());
    const SimpleHttpReply token_dead_fail_open = post_llm_json(
            entry_port, *alice_token, R"({"model":"m-token-first","messages":[{"role":"user","content":"dead"}]})");
    EXPECT_EQ(token_dead_fail_open.status, 200);

    // 10. Token rate limit Fail-Open on empty ring (RingUnavailable) -> LLM proxy returns 200 + CAT Error!
    ASSERT_TRUE(token_ring.update(3, {}).has_value());
    const SimpleHttpReply token_ring_fail_open = post_llm_json(
            entry_port, *alice_token, R"({"model":"m-token-first","messages":[{"role":"user","content":"empty"}]})");
    EXPECT_EQ(token_ring_fail_open.status, 200);

    // Shutdown cleanly and flush CAT frames.
    std::promise<void> stop_entry_done;
    fiber::async::spawn(entry_group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await entry_server.stop_and_wait();
        co_await token_coordinator.shutdown();
        co_await concurrency_coordinator.shutdown();
        co_await concurrency_remote.shutdown();
        co_await entry_concurrency_service.shutdown();
        co_await provider_connections.shutdown();
        dns_cache.shutdown();
        co_await shared_pool.shutdown_async();
        if (cat_client) {
            (void) co_await cat_client->detach_current_event_loop();
            co_await cat_client->shutdown();
        }
        cat_collector.close();
        co_await cat_collector_wg.join();
        metrics.stop_collecting();
        co_await metrics.wait_for_idle();
        stop_entry_done.set_value();
    });
    stop_entry_done.get_future().get();

    std::promise<void> stop_owner_done;
    fiber::async::spawn(owner_group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await owner_server.stop_and_wait();
        co_await tiny_server.stop_and_wait();
        co_await provider_server.stop_and_wait();
        co_await owner_service.shutdown();
        co_await tiny_service.shutdown();
        stop_owner_done.set_value();
    });
    stop_owner_done.get_future().get();

    entry_group.stop();
    entry_group.join();
    owner_group.stop();
    owner_group.join();

    // Verify CAT frames recorded child transactions with remote ip:port and call result statuses!
    const std::string expected_owner_endpoint = "remote=127.0.0.1:" + std::to_string(owner_port);
    const std::string expected_tiny_endpoint = "remote=127.0.0.1:" + std::to_string(tiny_port);
    EXPECT_NE(cat_blob.find("ConcurrencyLimit.Record"), std::string::npos);
    EXPECT_NE(cat_blob.find("ConcurrencyLimit.Sync"), std::string::npos);
    EXPECT_NE(cat_blob.find(expected_owner_endpoint), std::string::npos);
    EXPECT_NE(cat_blob.find(expected_tiny_endpoint), std::string::npos);
    EXPECT_NE(cat_blob.find("result=allow"), std::string::npos);
    EXPECT_NE(cat_blob.find("result=deny"), std::string::npos);
    EXPECT_NE(cat_blob.find("ConcurrencyLimit.FailOpen"), std::string::npos);
    EXPECT_NE(cat_blob.find("RateLimit.FailOpen"), std::string::npos);
    EXPECT_NE(cat_blob.find("ring_unavailable"), std::string::npos);
    EXPECT_NE(cat_blob.find("stale_epoch"), std::string::npos);
    EXPECT_NE(cat_blob.find("capacity_exceeded"), std::string::npos);
    EXPECT_NE(cat_blob.find("owner_request_failed"), std::string::npos);
}

} // namespace
