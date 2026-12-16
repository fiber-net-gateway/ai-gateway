#ifndef FIBER_AI_SERVER_AI_SERVER_CAT_REQUEST_H
#define FIBER_AI_SERVER_AI_SERVER_CAT_REQUEST_H

#include <cstddef>
#include <expected>
#include <optional>
#include <string_view>

#include <fiber/cat/Event.h>
#include <fiber/cat/MessageTrace.h>
#include <fiber/cat/Transaction.h>
#include <fiber/common/NonCopyable.h>
#include <fiber/common/NonMovable.h>

#include "W3cTraceContext.h"

namespace fiber::cat {
class CatClient;
}

namespace fiber::mem {
class BufPool;
}

namespace fiber::http {
class HttpExchange;
class HttpHeaders;
} // namespace fiber::http

namespace fiber::ai_server {

inline constexpr std::size_t kMaxAiServerCatUserAgentBytes = 1024;

[[nodiscard]] cat::MessageTraceContext read_cat_trace_context(const http::HttpHeaders &headers) noexcept;

[[nodiscard]] bool inject_cat_headers(http::HttpHeaders &headers, const cat::MessageTraceContext *context,
                                      const W3cTraceContext &w3c = {}) noexcept;

// Copies both views into `pool` so a detached remote call can keep using them after the
// request arena is gone. Returns nullopt when the pool allocation fails.
[[nodiscard]] std::optional<W3cTraceContext> copy_w3c_trace_context(const W3cTraceContext &source,
                                                                    mem::BufPool &pool) noexcept;

class AiServerCatRequest final : public common::NonCopyable, public common::NonMovable {
public:
    AiServerCatRequest(http::HttpExchange &exchange, cat::CatClient *client) noexcept;
    ~AiServerCatRequest();

    [[nodiscard]] cat::Transaction *root_transaction() noexcept { return root_ && root_->valid() ? &*root_ : nullptr; }
    [[nodiscard]] std::string_view request_id() const noexcept;
    // Views into the inbound request headers; valid for the lifetime of the exchange.
    [[nodiscard]] W3cTraceContext w3c_trace_context() const noexcept {
        return {.trace_parent = trace_parent_, .trace_state = trace_state_};
    }
    void set_model_failed(bool failed) noexcept { model_failed_ = failed; }
    void inject_response_header(http::HttpHeaders &headers) const noexcept;
    cat::RecordError add_root_data(std::string_view key, std::string_view value) noexcept;
    cat::RecordError set_root_model_name(std::string_view model) noexcept;

    [[nodiscard]] std::expected<cat::MessageTraceContext, cat::RecordError>
    create_remote_context(cat::Transaction *parent = nullptr) noexcept;
    [[nodiscard]] std::expected<cat::MessageTraceContext, cat::RecordError>
    create_remote_context(mem::BufPool &destination_pool, cat::Transaction *parent = nullptr) noexcept;
    [[nodiscard]] std::expected<cat::Event, cat::RecordError> start_event(std::string_view type,
                                                                          std::string_view name) noexcept;
    [[nodiscard]] std::expected<cat::Transaction, cat::RecordError> start_transaction(std::string_view type,
                                                                                      std::string_view name) noexcept;

private:
    http::HttpExchange *exchange_ = nullptr;
    std::optional<cat::Transaction> root_;
    std::optional<cat::MessageTraceContext> context_;
    std::string_view trace_parent_;
    std::string_view trace_state_;
    std::string_view user_agent_;
    bool model_failed_ = false;
};

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_AI_SERVER_CAT_REQUEST_H
