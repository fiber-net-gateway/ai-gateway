#include "ConcurrencyLimitRemoteClient.h"

#include "InternalPeerHttpClient.h"

#include <utility>

#include <fiber/common/Assert.h>
#include <fiber/common/mem/BufPool.h>

namespace fiber::ai_server {
namespace {

ConcurrencyError make_error(ConcurrencyErrorCode code, int status_code = 0) noexcept {
    return ConcurrencyError{
            .code = code,
            .status_code = status_code,
    };
}

} // namespace

ConcurrencyLimitRemoteClient::ConcurrencyLimitRemoteClient(event::EventLoopGroup &workers,
                                                           ConcurrencyRemoteClientOptions options) noexcept :
    options_(options), owned_pool_(std::in_place, workers,
                                   http::Http1ConnectionPoolCore::Options{
                                           .max_idle_per_group = 2,
                                           .max_idle_total = 64,
                                           .idle_timeout = std::chrono::seconds(30),
                                           .initial_group_capacity = 8,
                                   }),
    pool_(&*owned_pool_) {
    FIBER_ASSERT(options_.record_timeout.count() > 0);
    FIBER_ASSERT(options_.sync_timeout.count() > 0);
}

ConcurrencyLimitRemoteClient::ConcurrencyLimitRemoteClient(http::StealableHttp1ConnectionPoolSet &shared_pool,
                                                           ConcurrencyRemoteClientOptions options) noexcept :
    options_(options), pool_(&shared_pool) {
    FIBER_ASSERT(options_.record_timeout.count() > 0);
    FIBER_ASSERT(options_.sync_timeout.count() > 0);
}

ConcurrencyLimitRemoteClient::~ConcurrencyLimitRemoteClient() { FIBER_ASSERT(!initialized_); }

bool ConcurrencyLimitRemoteClient::init() noexcept {
    if (initialized_) {
        return true;
    }
    if (owned_pool_ && !owned_pool_->init()) {
        return false;
    }
    initialized_ = true;
    return true;
}

async::Task<void> ConcurrencyLimitRemoteClient::shutdown() noexcept {
    if (!initialized_) {
        co_return;
    }
    if (owned_pool_) {
        co_await owned_pool_->shutdown_async();
    }
    initialized_ = false;
}

async::Task<std::expected<ConcurrencyRecordResult, ConcurrencyError>>
ConcurrencyLimitRemoteClient::record(const RateLimitNode &owner, const ConcurrencyRemoteRecordRequest &request,
                                     const cat::MessageTraceContext *cat_context,
                                     std::string_view trace_state) noexcept {
    if (!initialized_ || pool_ == nullptr) {
        co_return std::unexpected(make_error(ConcurrencyErrorCode::Stopping));
    }
    auto encoded = encode_concurrency_record_request(ConcurrencyHttpRecordRequest{
            .key = request.key,
            .caller_node_id = request.caller_node_id,
            .instance_epoch = request.instance_epoch,
            .seq = request.seq,
            .proposed_count = request.proposed_count,
            .max_concurrency = request.max_concurrency,
    });
    if (!encoded) {
        co_return std::unexpected(make_error(ConcurrencyErrorCode::InvalidRequest));
    }
    auto response = co_await post_internal_peer_json(*pool_, owner, kConcurrencyLimitRecordPath, *encoded,
                                                     options_.record_timeout, kMaxConcurrencyLimitHttpBodyBytes,
                                                     cat_context, trace_state);
    if (!response) {
        co_return std::unexpected(make_error(ConcurrencyErrorCode::OwnerRequestFailed));
    }
    mem::BufPool pool;
    if (response->status_code < 200 || response->status_code >= 300) {
        const ConcurrencyErrorCode mapped = decode_concurrency_http_error(response->status_code, response->body, pool);
        co_return std::unexpected(make_error(mapped, response->status_code));
    }
    auto decoded = decode_concurrency_record_response(response->body, pool);
    if (!decoded) {
        co_return std::unexpected(make_error(ConcurrencyErrorCode::OwnerRequestFailed, response->status_code));
    }
    co_return ConcurrencyRecordResult{
            .decision = decoded->allowed ? ConcurrencyDecision::Allowed : ConcurrencyDecision::Denied,
            .current_total = decoded->current_total,
            .max_concurrency = decoded->max_concurrency,
    };
}

async::Task<std::expected<ConcurrencySyncResult, ConcurrencyError>>
ConcurrencyLimitRemoteClient::sync(const RateLimitNode &owner, const ConcurrencyRemoteSyncRequest &request,
                                   const cat::MessageTraceContext *cat_context, std::string_view trace_state) noexcept {
    if (!initialized_ || pool_ == nullptr) {
        co_return std::unexpected(make_error(ConcurrencyErrorCode::Stopping));
    }
    auto encoded = encode_concurrency_sync_request(ConcurrencyHttpSyncRequest{
            .key = request.key,
            .caller_node_id = request.caller_node_id,
            .instance_epoch = request.instance_epoch,
            .seq = request.seq,
            .count = request.count,
    });
    if (!encoded) {
        co_return std::unexpected(make_error(ConcurrencyErrorCode::InvalidRequest));
    }
    auto response =
            co_await post_internal_peer_json(*pool_, owner, kConcurrencyLimitSyncPath, *encoded, options_.sync_timeout,
                                             kMaxConcurrencyLimitHttpBodyBytes, cat_context, trace_state);
    if (!response) {
        co_return std::unexpected(make_error(ConcurrencyErrorCode::OwnerRequestFailed));
    }
    mem::BufPool pool;
    if (response->status_code < 200 || response->status_code >= 300) {
        const ConcurrencyErrorCode mapped = decode_concurrency_http_error(response->status_code, response->body, pool);
        co_return std::unexpected(make_error(mapped, response->status_code));
    }
    auto decoded = decode_concurrency_sync_response(response->body, pool);
    if (!decoded) {
        co_return std::unexpected(make_error(ConcurrencyErrorCode::OwnerRequestFailed, response->status_code));
    }
    co_return ConcurrencySyncResult{
            .applied = decoded->applied,
            .stale = decoded->stale,
            .current_total = decoded->current_total,
    };
}

} // namespace fiber::ai_server
