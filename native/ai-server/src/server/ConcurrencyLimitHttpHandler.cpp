#include "ConcurrencyLimitHttpHandler.h"

#include "HttpResponse.h"

#include "../limit/ConcurrencyLimitHttpCodec.h"
#include "../observability/AiServerCatRequest.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <optional>
#include <string_view>

#include <fiber/cat/Status.h>
#include <fiber/common/IoError.h>
#include <fiber/common/mem/IoBuf.h>
#include <fiber/http/HttpBodySpec.h>
#include <fiber/http/HttpExchange.h>
#include <fiber/http/HttpExchangeIo.h>
#include <fiber/http/HttpHeaders.h>

namespace fiber::ai_server {
namespace {

enum class BodyReadError : std::uint8_t {
    Read,
    TooLarge,
    OutOfMemory,
};

template<typename Integer>
void add_cat_integer(cat::Event *event, std::string_view key, Integer value) noexcept {
    if (!event) {
        return;
    }
    std::array<char, std::numeric_limits<Integer>::digits10 + 3> buffer{};
    const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    if (converted.ec == std::errc{}) {
        (void) event->add_data(
                key, std::string_view(buffer.data(), static_cast<std::size_t>(converted.ptr - buffer.data())));
    }
}

std::optional<cat::Event> start_concurrency_event(AiServerCatRequest *cat_request, std::string_view type) noexcept {
    if (!cat_request) {
        return std::nullopt;
    }
    auto event = cat_request->start_event(type, "local");
    if (!event) {
        return std::nullopt;
    }
    return std::move(*event);
}

bool ascii_equal_ci(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t i = 0; i < left.size(); ++i) {
        unsigned char l = static_cast<unsigned char>(left[i]);
        unsigned char r = static_cast<unsigned char>(right[i]);
        if (l >= 'A' && l <= 'Z') {
            l = static_cast<unsigned char>(l - 'A' + 'a');
        }
        if (r >= 'A' && r <= 'Z') {
            r = static_cast<unsigned char>(r - 'A' + 'a');
        }
        if (l != r) {
            return false;
        }
    }
    return true;
}

std::string_view trim_ascii(std::string_view value) noexcept {
    while (!value.empty() &&
           (value.front() == ' ' || value.front() == '\t' || value.front() == '\r' || value.front() == '\n')) {
        value.remove_prefix(1);
    }
    while (!value.empty() &&
           (value.back() == ' ' || value.back() == '\t' || value.back() == '\r' || value.back() == '\n')) {
        value.remove_suffix(1);
    }
    return value;
}

bool is_json_content_type(std::string_view value) noexcept {
    const std::size_t semicolon = value.find(';');
    if (semicolon != std::string_view::npos) {
        value = value.substr(0, semicolon);
    }
    return ascii_equal_ci(trim_ascii(value), "application/json");
}

bool ensure_capacity(mem::IoBuf &buffer, std::size_t required) noexcept {
    if (buffer && buffer.capacity() >= required) {
        return true;
    }
    std::size_t capacity = std::max<std::size_t>(buffer.capacity(), 1024);
    while (capacity < required) {
        const std::size_t next =
                capacity > kMaxConcurrencyLimitHttpBodyBytes / 2 ? kMaxConcurrencyLimitHttpBodyBytes : capacity * 2;
        if (next <= capacity) {
            return false;
        }
        capacity = next;
    }
    mem::IoBuf replacement = mem::IoBuf::allocate(capacity);
    if (!replacement) {
        return false;
    }
    if (buffer && buffer.readable() != 0) {
        std::memcpy(replacement.writable_data(), buffer.readable_data(), buffer.readable());
        replacement.commit(buffer.readable());
    }
    buffer = std::move(replacement);
    return true;
}

async::Task<std::expected<mem::IoBuf, BodyReadError>> read_body(http::HttpExchange &exchange) noexcept {
    const http::HttpBodySpec spec = exchange.request_body_spec();
    if (spec.is_content_length() && spec.content_length() > kMaxConcurrencyLimitHttpBodyBytes) {
        co_return std::unexpected(BodyReadError::TooLarge);
    }
    mem::IoBuf body;
    if (spec.is_content_length()) {
        body = mem::IoBuf::allocate(std::max<std::size_t>(spec.content_length(), 1));
        if (!body) {
            co_return std::unexpected(BodyReadError::OutOfMemory);
        }
    }
    for (;;) {
        const std::size_t current = body ? body.readable() : 0;
        const std::size_t remaining = kMaxConcurrencyLimitHttpBodyBytes - current;
        auto chunk = co_await exchange.read_body(std::min<std::size_t>(remaining + 1, 16 * 1024));
        if (!chunk) {
            co_return std::unexpected(chunk.error() == common::IoErr::MessageTooLarge ? BodyReadError::TooLarge
                                                                                      : BodyReadError::Read);
        }
        if (chunk->readable_bytes() > remaining) {
            co_return std::unexpected(BodyReadError::TooLarge);
        }
        const std::size_t required = current + chunk->readable_bytes();
        if (!ensure_capacity(body, std::max<std::size_t>(required, 1))) {
            co_return std::unexpected(BodyReadError::OutOfMemory);
        }
        while (const mem::IoBuf *part = chunk->first_readable()) {
            const std::size_t size = part->readable();
            std::memcpy(body.writable_data(), part->readable_data(), size);
            body.commit(size);
            chunk->consume_and_compact(size);
        }
        if (chunk->complete()) {
            break;
        }
    }
    co_return std::move(body);
}

async::Task<void> send_json(http::HttpExchange &exchange, AiServerCatRequest *cat_request, int status,
                            std::string_view body, bool allow_post = false) noexcept {
    http::HttpHeaders headers(exchange.pool());
    headers.set_view("Content-Type", "application/json");
    if (allow_post) {
        headers.set_view("Allow", "POST");
    }
    if (cat_request) {
        cat_request->inject_response_header(headers);
    }
    (void) co_await send_fixed_response(exchange, headers, status, reinterpret_cast<const std::uint8_t *>(body.data()),
                                        body.size());
}

async::Task<bool> prepare_request(http::HttpExchange &exchange, AiServerCatRequest *cat_request,
                                  std::expected<mem::IoBuf, BodyReadError> &body) noexcept {
    if (exchange.method() != http::HttpMethod::Post) {
        co_await send_json(exchange, cat_request, 405,
                           R"({"ok":false,"code":"method_not_allowed","message":"method not allowed"})", true);
        co_return false;
    }
    const auto *content_type = exchange.content_type_header();
    if (!content_type || !is_json_content_type(content_type->value_view())) {
        co_await send_json(
                exchange, cat_request, 415,
                R"({"ok":false,"code":"unsupported_media_type","message":"content-type must be application/json"})");
        co_return false;
    }
    body = co_await read_body(exchange);
    if (body) {
        co_return true;
    }
    if (body.error() == BodyReadError::TooLarge) {
        co_await send_json(exchange, cat_request, 413,
                           R"({"ok":false,"code":"payload_too_large","message":"request body is too large"})");
    } else if (body.error() == BodyReadError::OutOfMemory) {
        co_await send_json(exchange, cat_request, 500,
                           R"({"ok":false,"code":"internal_error","message":"process request failed"})");
    } else {
        co_await send_json(exchange, cat_request, 400,
                           R"({"ok":false,"code":"invalid_request","message":"invalid json request body"})");
    }
    co_return false;
}

std::string_view body_view(const mem::IoBuf &body) noexcept {
    return body ? std::string_view(reinterpret_cast<const char *>(body.readable_data()), body.readable())
                : std::string_view{};
}

async::Task<void> send_payload_error(http::HttpExchange &exchange, AiServerCatRequest *cat_request,
                                     const ConcurrencyPayloadError &error) noexcept {
    if (error.code == ConcurrencyPayloadErrorCode::TooLarge) {
        co_await send_json(exchange, cat_request, 413,
                           R"({"ok":false,"code":"payload_too_large","message":"request body is too large"})");
        co_return;
    }
    if (error.code == ConcurrencyPayloadErrorCode::InvalidValue) {
        co_await send_json(exchange, cat_request, 400,
                           R"({"ok":false,"code":"invalid_request","message":"invalid concurrency limit request"})");
        co_return;
    }
    co_await send_json(exchange, cat_request, 400,
                       R"({"ok":false,"code":"invalid_request","message":"invalid json request body"})");
}

async::Task<void> send_service_error(http::HttpExchange &exchange, AiServerCatRequest *cat_request,
                                     cat::Event *cat_event, ConcurrencyErrorCode code) noexcept {
    if (cat_event) {
        (void) cat_event->add_data("result", concurrency_error_name(code));
        (void) cat_event->complete(cat::status::Fail);
    }
    switch (code) {
        case ConcurrencyErrorCode::CapacityExceeded:
            co_await send_json(
                    exchange, cat_request, 507,
                    R"({"ok":false,"code":"capacity_exceeded","message":"concurrency limit memory capacity exceeded"})");
            co_return;
        case ConcurrencyErrorCode::InvalidRequest:
            co_await send_json(
                    exchange, cat_request, 400,
                    R"({"ok":false,"code":"invalid_request","message":"invalid concurrency limit request"})");
            co_return;
        case ConcurrencyErrorCode::Stopping:
            co_await send_json(exchange, cat_request, 503,
                               R"({"ok":false,"code":"stopping","message":"concurrency limit service is stopping"})");
            co_return;
        case ConcurrencyErrorCode::StaleEpoch:
            co_await send_json(
                    exchange, cat_request, 409,
                    R"({"ok":false,"code":"stale_epoch","message":"concurrency limit caller instance epoch is stale"})");
            co_return;
        case ConcurrencyErrorCode::RingUnavailable:
        case ConcurrencyErrorCode::OwnerRequestFailed:
            break;
    }
    co_await send_json(exchange, cat_request, 500,
                       R"({"ok":false,"code":"internal_error","message":"process request failed"})");
}

} // namespace

async::Task<void> ConcurrencyLimitHttpHandler::handle_record(http::HttpExchange &exchange) noexcept {
    std::expected<mem::IoBuf, BodyReadError> body = std::unexpected(BodyReadError::Read);
    if (!co_await prepare_request(exchange, cat_request_, body)) {
        co_return;
    }
    auto request = decode_concurrency_record_request(body_view(*body), exchange.pool());
    if (!request) {
        co_await send_payload_error(exchange, cat_request_, request.error());
        co_return;
    }
    auto cat_event = start_concurrency_event(cat_request_, "ConcurrencyLimit.Record");
    if (cat_event) {
        (void) cat_event->add_data("caller", request->caller_node_id);
        add_cat_integer(&*cat_event, "proposed", request->proposed_count);
        add_cat_integer(&*cat_event, "max", request->max_concurrency);
    }

    auto result =
            co_await service_->apply_remote_record(request->key, request->caller_node_id, request->instance_epoch,
                                                   request->seq, request->proposed_count, request->max_concurrency);
    if (!result) {
        co_await send_service_error(exchange, cat_request_, cat_event ? &*cat_event : nullptr, result.error());
        co_return;
    }
    if (cat_event) {
        add_cat_integer(&*cat_event, "total", result->current_total);
        (void) cat_event->add_data("result", result->decision == ConcurrencyDecision::Allowed
                                                     ? std::string_view("allow")
                                                     : std::string_view("deny"));
        (void) cat_event->complete(cat::status::Success);
    }
    auto encoded = encode_concurrency_record_response(to_http_response(*result));
    if (!encoded) {
        co_await send_json(exchange, cat_request_, 500,
                           R"({"ok":false,"code":"internal_error","message":"process request failed"})");
        co_return;
    }
    co_await send_json(exchange, cat_request_, 200, *encoded);
}

async::Task<void> ConcurrencyLimitHttpHandler::handle_sync(http::HttpExchange &exchange) noexcept {
    std::expected<mem::IoBuf, BodyReadError> body = std::unexpected(BodyReadError::Read);
    if (!co_await prepare_request(exchange, cat_request_, body)) {
        co_return;
    }
    auto request = decode_concurrency_sync_request(body_view(*body), exchange.pool());
    if (!request) {
        co_await send_payload_error(exchange, cat_request_, request.error());
        co_return;
    }
    auto cat_event = start_concurrency_event(cat_request_, "ConcurrencyLimit.Sync");
    if (cat_event) {
        (void) cat_event->add_data("caller", request->caller_node_id);
        add_cat_integer(&*cat_event, "count", request->count);
    }

    auto result = co_await service_->apply_remote_sync(request->key, request->caller_node_id, request->instance_epoch,
                                                       request->seq, request->count);
    if (!result) {
        co_await send_service_error(exchange, cat_request_, cat_event ? &*cat_event : nullptr, result.error());
        co_return;
    }
    if (cat_event) {
        add_cat_integer(&*cat_event, "total", result->current_total);
        (void) cat_event->add_data("result", result->applied ? std::string_view("applied") : std::string_view("stale"));
        (void) cat_event->complete(cat::status::Success);
    }
    auto encoded = encode_concurrency_sync_response(to_http_response(*result));
    if (!encoded) {
        co_await send_json(exchange, cat_request_, 500,
                           R"({"ok":false,"code":"internal_error","message":"process request failed"})");
        co_return;
    }
    co_await send_json(exchange, cat_request_, 200, *encoded);
}

} // namespace fiber::ai_server
