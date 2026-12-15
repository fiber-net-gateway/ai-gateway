#include "InternalPeerHttpClient.h"

#include "../observability/AiServerCatRequest.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include <fiber/common/mem/BufPool.h>
#include <fiber/event/EventLoop.h>
#include <fiber/http/ClientHttp1Exchange.h>
#include <fiber/http/ClientHttp1Types.h>
#include <fiber/http/HttpBodySpec.h>
#include <fiber/http/HttpConnectionGroupKey.h>
#include <fiber/http/HttpHeaders.h>
#include <fiber/net/IpAddress.h>
#include <fiber/net/SocketAddress.h>

namespace fiber::ai_server {
namespace {

using namespace std::chrono_literals;

InternalPeerHttpError make_error(InternalPeerHttpErrorCode code,
                                 common::IoErr io_error = common::IoErr::None) noexcept {
    return InternalPeerHttpError{
            .code = code,
            .io_error = io_error,
    };
}

std::chrono::milliseconds remaining(std::chrono::steady_clock::time_point deadline) noexcept {
    const auto now = event::EventLoop::current().now();
    if (now >= deadline) {
        return std::chrono::milliseconds::zero();
    }
    return std::max(1ms, std::chrono::ceil<std::chrono::milliseconds>(deadline - now));
}

std::string host_header(const RateLimitNode &node) {
    std::string output;
    output.reserve(node.host.size() + 8);
    output.append(node.host);
    output.push_back(':');
    output.append(std::to_string(node.port));
    return output;
}

} // namespace

async::Task<std::expected<InternalPeerHttpResponse, InternalPeerHttpError>>
post_internal_peer_json(http::StealableHttp1ConnectionPoolSet &pool, const RateLimitNode &node, std::string_view path,
                        std::string_view request_body, std::chrono::milliseconds timeout,
                        std::size_t max_response_bytes, const cat::MessageTraceContext *cat_context,
                        std::string_view trace_state) noexcept {
    net::IpAddress ip;
    if (node.port == 0 || !net::IpAddress::parse(node.host, ip) || !ip.is_v4() || ip.is_unspecified()) {
        co_return std::unexpected(make_error(InternalPeerHttpErrorCode::InvalidNode, common::IoErr::Invalid));
    }
    const auto key =
            http::HttpConnectionGroupKey::make(node.host, node.port, http::HttpConnectionGroupKey::Scheme::Http);
    if (!key) {
        co_return std::unexpected(make_error(InternalPeerHttpErrorCode::InvalidNode, common::IoErr::Invalid));
    }
    auto lease = co_await pool.acquire(*key);
    if (!lease.valid()) {
        co_return std::unexpected(make_error(InternalPeerHttpErrorCode::PoolUnavailable, common::IoErr::Canceled));
    }
    http::Http1ClientConnection *connection = lease.get();
    const auto deadline = event::EventLoop::current().now() + timeout;
    if (!connection) {
        auto emplaced = lease.emplace_connection();
        if (!emplaced) {
            co_return std::unexpected(make_error(InternalPeerHttpErrorCode::Connect, emplaced.error()));
        }
        connection = *emplaced;
        auto connected = co_await connection->connect(net::SocketAddress(ip, node.port), remaining(deadline));
        if (!connected) {
            lease.reset();
            co_return std::unexpected(make_error(InternalPeerHttpErrorCode::Connect, connected.error()));
        }
    }

    mem::BufPool request_pool;
    http::ClientHttp1Exchange exchange(*connection, request_pool);
    http::HttpHeaders headers(request_pool);
    const std::string host = host_header(node);
    headers.set("Host", host);
    headers.set_view("Content-Type", "application/json");
    headers.set_view("Accept", "application/json");
    (void) inject_cat_headers(headers, cat_context, trace_state);
    http::Http1RequestHead head{
            .method = http::HttpMethod::Post,
            .target = path,
            .headers = &headers,
            .body = http::HttpBodySpec::ContentLength(request_body.size()),
    };
    auto sent_header = co_await exchange.send_header(head, request_body.empty(), remaining(deadline));
    if (!sent_header) {
        co_return std::unexpected(make_error(InternalPeerHttpErrorCode::Send, sent_header.error()));
    }
    if (!request_body.empty()) {
        auto sent_body = co_await exchange.write_all(reinterpret_cast<const std::uint8_t *>(request_body.data()),
                                                     request_body.size(), true, remaining(deadline));
        if (!sent_body || *sent_body != request_body.size()) {
            co_return std::unexpected(make_error(InternalPeerHttpErrorCode::Send,
                                                 sent_body ? common::IoErr::Invalid : sent_body.error()));
        }
    }

    const http::Http1ResponseHead *response = nullptr;
    for (;;) {
        auto received = co_await exchange.read_header(remaining(deadline));
        if (!received) {
            co_return std::unexpected(make_error(InternalPeerHttpErrorCode::Receive, received.error()));
        }
        if (!(*received)->is_informational()) {
            response = *received;
            break;
        }
    }
    if (!response) {
        co_return std::unexpected(make_error(InternalPeerHttpErrorCode::Receive, common::IoErr::Invalid));
    }

    InternalPeerHttpResponse output;
    output.status_code = response->status_code;
    output.body.reserve(256);
    for (;;) {
        const std::size_t remaining_bytes = max_response_bytes - output.body.size();
        auto chunk =
                co_await exchange.read_body(std::min<std::size_t>(16 * 1024, remaining_bytes + 1), remaining(deadline));
        if (!chunk) {
            co_return std::unexpected(make_error(InternalPeerHttpErrorCode::Receive, chunk.error()));
        }
        if (chunk->readable_bytes() > remaining_bytes) {
            (void) exchange.abort(common::IoErr::MessageTooLarge);
            co_return std::unexpected(
                    make_error(InternalPeerHttpErrorCode::ResponseTooLarge, common::IoErr::MessageTooLarge));
        }
        while (const mem::IoBuf *part = chunk->first_readable()) {
            const std::size_t size = part->readable();
            output.body.append(reinterpret_cast<const char *>(part->readable_data()), size);
            chunk->consume_and_compact(size);
        }
        if (chunk->complete()) {
            break;
        }
    }
    co_return output;
}

} // namespace fiber::ai_server
