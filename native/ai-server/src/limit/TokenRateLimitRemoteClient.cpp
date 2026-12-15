#include "TokenRateLimitRemoteClient.h"

#include "InternalPeerHttpClient.h"

#include <chrono>
#include <string_view>
#include <utility>

#include <fiber/common/Assert.h>
#include <fiber/common/mem/BufPool.h>

namespace fiber::ai_server {
namespace {

constexpr std::chrono::milliseconds kRequestTimeout{3000};
constexpr std::string_view kCheckPath = "/internal/llm/rate-limit/check";
constexpr std::string_view kSettlePath = "/internal/llm/rate-limit/settle";

RateLimitRemoteError error(RateLimitRemoteErrorCode code, common::IoErr io_error = common::IoErr::None,
                           int status_code = 0) noexcept {
    return RateLimitRemoteError{
            .code = code,
            .io_error = io_error,
            .status_code = status_code,
    };
}

RateLimitRemoteError map_transport_error(const InternalPeerHttpError &err) noexcept {
    switch (err.code) {
        case InternalPeerHttpErrorCode::InvalidNode:
            return error(RateLimitRemoteErrorCode::InvalidNode, err.io_error);
        case InternalPeerHttpErrorCode::PoolUnavailable:
            return error(RateLimitRemoteErrorCode::PoolUnavailable, err.io_error);
        case InternalPeerHttpErrorCode::Connect:
            return error(RateLimitRemoteErrorCode::Connect, err.io_error);
        case InternalPeerHttpErrorCode::Send:
            return error(RateLimitRemoteErrorCode::Send, err.io_error);
        case InternalPeerHttpErrorCode::Receive:
            return error(RateLimitRemoteErrorCode::Receive, err.io_error);
        case InternalPeerHttpErrorCode::ResponseTooLarge:
            return error(RateLimitRemoteErrorCode::ResponseTooLarge, err.io_error);
    }
    return error(RateLimitRemoteErrorCode::InvalidResponse, err.io_error);
}

} // namespace

TokenRateLimitRemoteClient::TokenRateLimitRemoteClient(event::EventLoopGroup &workers) noexcept :
    owned_pool_(std::in_place, workers,
                http::Http1ConnectionPoolCore::Options{
                        .max_idle_per_group = 2,
                        .max_idle_total = 64,
                        .idle_timeout = std::chrono::seconds(30),
                        .initial_group_capacity = 8,
                }),
    pool_(&*owned_pool_) {}

TokenRateLimitRemoteClient::TokenRateLimitRemoteClient(http::StealableHttp1ConnectionPoolSet &shared_pool) noexcept :
    pool_(&shared_pool) {}

TokenRateLimitRemoteClient::~TokenRateLimitRemoteClient() { FIBER_ASSERT(!initialized_); }

bool TokenRateLimitRemoteClient::init() noexcept {
    if (initialized_) {
        return true;
    }
    if (owned_pool_ && !owned_pool_->init()) {
        return false;
    }
    initialized_ = true;
    return true;
}

async::Task<void> TokenRateLimitRemoteClient::shutdown() noexcept {
    if (!initialized_) {
        co_return;
    }
    if (owned_pool_) {
        co_await owned_pool_->shutdown_async();
    }
    initialized_ = false;
}

async::Task<std::expected<RateLimitCheckResponse, RateLimitRemoteError>>
TokenRateLimitRemoteClient::check(const RateLimitNode &node, const RateLimitCheckRequest &request,
                                  const cat::MessageTraceContext *cat_context, std::string_view trace_state) noexcept {
    auto encoded = encode_rate_limit_check_request(request);
    if (!encoded) {
        co_return std::unexpected(
                error(RateLimitRemoteErrorCode::InvalidNode, encoded.error().code == RateLimitPayloadErrorCode::TooLarge
                                                                     ? common::IoErr::MessageTooLarge
                                                                     : common::IoErr::Invalid));
    }
    auto response = co_await post(node, kCheckPath, std::move(*encoded), cat_context, trace_state);
    if (!response) {
        co_return std::unexpected(response.error());
    }
    mem::BufPool pool;
    auto decoded = decode_rate_limit_check_response(*response, pool);
    if (!decoded) {
        co_return std::unexpected(error(RateLimitRemoteErrorCode::InvalidResponse,
                                        decoded.error().code == RateLimitPayloadErrorCode::TooLarge
                                                ? common::IoErr::MessageTooLarge
                                                : common::IoErr::Invalid));
    }
    co_return *decoded;
}

async::Task<std::expected<RateLimitSettleResponse, RateLimitRemoteError>>
TokenRateLimitRemoteClient::settle(const RateLimitNode &node, const RateLimitSettleRequest &request,
                                   const cat::MessageTraceContext *cat_context, std::string_view trace_state) noexcept {
    auto encoded = encode_rate_limit_settle_request(request);
    if (!encoded) {
        co_return std::unexpected(
                error(RateLimitRemoteErrorCode::InvalidNode, encoded.error().code == RateLimitPayloadErrorCode::TooLarge
                                                                     ? common::IoErr::MessageTooLarge
                                                                     : common::IoErr::Invalid));
    }
    auto response = co_await post(node, kSettlePath, std::move(*encoded), cat_context, trace_state);
    if (!response) {
        co_return std::unexpected(response.error());
    }
    mem::BufPool pool;
    auto decoded = decode_rate_limit_settle_response(*response, pool);
    if (!decoded) {
        co_return std::unexpected(error(RateLimitRemoteErrorCode::InvalidResponse,
                                        decoded.error().code == RateLimitPayloadErrorCode::TooLarge
                                                ? common::IoErr::MessageTooLarge
                                                : common::IoErr::Invalid));
    }
    co_return *decoded;
}

async::Task<std::expected<std::string, RateLimitRemoteError>>
TokenRateLimitRemoteClient::post(const RateLimitNode &node, std::string_view path, std::string request_body,
                                 const cat::MessageTraceContext *cat_context, std::string_view trace_state) noexcept {
    if (!initialized_ || pool_ == nullptr) {
        co_return std::unexpected(error(RateLimitRemoteErrorCode::PoolUnavailable, common::IoErr::Canceled));
    }
    auto response = co_await post_internal_peer_json(*pool_, node, path, request_body, kRequestTimeout,
                                                     kMaxRateLimitHttpBodyBytes, cat_context, trace_state);
    if (!response) {
        co_return std::unexpected(map_transport_error(response.error()));
    }
    if (response->status_code < 200 || response->status_code >= 300) {
        co_return std::unexpected(
                error(RateLimitRemoteErrorCode::HttpStatus, common::IoErr::Invalid, response->status_code));
    }
    if (response->body.empty()) {
        co_return std::unexpected(error(RateLimitRemoteErrorCode::InvalidResponse, common::IoErr::Invalid));
    }
    co_return std::move(response->body);
}

} // namespace fiber::ai_server
