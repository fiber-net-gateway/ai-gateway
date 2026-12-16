#ifndef FIBER_AI_SERVER_INTERNAL_PEER_HTTP_CLIENT_H
#define FIBER_AI_SERVER_INTERNAL_PEER_HTTP_CLIENT_H

#include "../observability/W3cTraceContext.h"
#include "RateLimitShardRing.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include <fiber/async/Task.h>
#include <fiber/common/IoError.h>
#include <fiber/http/StealableHttp1ConnectionPoolSet.h>

namespace fiber::cat {
struct MessageTraceContext;
}

namespace fiber::ai_server {

enum class InternalPeerHttpErrorCode : std::uint8_t {
    InvalidNode,
    PoolUnavailable,
    Connect,
    Send,
    Receive,
    ResponseTooLarge,
};

struct InternalPeerHttpError {
    InternalPeerHttpErrorCode code = InternalPeerHttpErrorCode::InvalidNode;
    common::IoErr io_error = common::IoErr::None;
};

struct InternalPeerHttpResponse {
    int status_code = 0;
    std::string body;
};

[[nodiscard]] async::Task<std::expected<InternalPeerHttpResponse, InternalPeerHttpError>>
post_internal_peer_json(http::StealableHttp1ConnectionPoolSet &pool, const RateLimitNode &node, std::string_view path,
                        std::string_view request_body, std::chrono::milliseconds timeout,
                        std::size_t max_response_bytes, const cat::MessageTraceContext *cat_context = nullptr,
                        const W3cTraceContext &w3c = {}) noexcept;

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_INTERNAL_PEER_HTTP_CLIENT_H
