#ifndef FIBER_AI_SERVER_CONCURRENCY_LIMIT_HTTP_CODEC_H
#define FIBER_AI_SERVER_CONCURRENCY_LIMIT_HTTP_CODEC_H

#include "ConcurrencyLimitStore.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include <fiber/common/mem/BufPool.h>

namespace fiber::ai_server {

inline constexpr std::size_t kMaxConcurrencyLimitHttpBodyBytes = 64 * 1024;
inline constexpr std::string_view kConcurrencyLimitRecordPath = "/internal/llm/concurrency-limit/record";
inline constexpr std::string_view kConcurrencyLimitSyncPath = "/internal/llm/concurrency-limit/sync";

struct ConcurrencyHttpRecordRequest {
    std::string_view key;
    std::string_view caller_node_id;
    std::uint64_t instance_epoch = 0;
    std::uint64_t seq = 0;
    std::uint64_t proposed_count = 0;
    std::uint64_t max_concurrency = 0;
};

struct ConcurrencyHttpRecordResponse {
    bool allowed = false;
    std::uint64_t current_total = 0;
    std::uint64_t max_concurrency = 0;
};

struct ConcurrencyHttpSyncRequest {
    std::string_view key;
    std::string_view caller_node_id;
    std::uint64_t instance_epoch = 0;
    std::uint64_t seq = 0;
    std::uint64_t count = 0;
};

struct ConcurrencyHttpSyncResponse {
    bool applied = false;
    bool stale = false;
    std::uint64_t current_total = 0;
};

enum class ConcurrencyPayloadErrorCode : std::uint8_t {
    EmptyBody,
    InvalidJson,
    InvalidValue,
    TooLarge,
    EncodeFailed,
};

struct ConcurrencyPayloadError {
    ConcurrencyPayloadErrorCode code = ConcurrencyPayloadErrorCode::InvalidJson;
    const char *message = nullptr;
};

[[nodiscard]] std::expected<ConcurrencyHttpRecordRequest, ConcurrencyPayloadError>
decode_concurrency_record_request(std::string_view body, mem::BufPool &pool) noexcept;
[[nodiscard]] std::expected<ConcurrencyHttpRecordResponse, ConcurrencyPayloadError>
decode_concurrency_record_response(std::string_view body, mem::BufPool &pool) noexcept;
[[nodiscard]] std::expected<ConcurrencyHttpSyncRequest, ConcurrencyPayloadError>
decode_concurrency_sync_request(std::string_view body, mem::BufPool &pool) noexcept;
[[nodiscard]] std::expected<ConcurrencyHttpSyncResponse, ConcurrencyPayloadError>
decode_concurrency_sync_response(std::string_view body, mem::BufPool &pool) noexcept;

[[nodiscard]] std::expected<std::string, ConcurrencyPayloadError>
encode_concurrency_record_request(const ConcurrencyHttpRecordRequest &value);
[[nodiscard]] std::expected<std::string, ConcurrencyPayloadError>
encode_concurrency_record_response(const ConcurrencyHttpRecordResponse &value);
[[nodiscard]] std::expected<std::string, ConcurrencyPayloadError>
encode_concurrency_sync_request(const ConcurrencyHttpSyncRequest &value);
[[nodiscard]] std::expected<std::string, ConcurrencyPayloadError>
encode_concurrency_sync_response(const ConcurrencyHttpSyncResponse &value);

[[nodiscard]] ConcurrencyErrorCode decode_concurrency_http_error(int status_code, std::string_view body,
                                                                 mem::BufPool &pool) noexcept;

[[nodiscard]] ConcurrencyHttpRecordResponse to_http_response(const ConcurrencyRecordResult &value) noexcept;
[[nodiscard]] ConcurrencyHttpSyncResponse to_http_response(const ConcurrencySyncResult &value) noexcept;

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_CONCURRENCY_LIMIT_HTTP_CODEC_H
