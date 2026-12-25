#include "ConcurrencyLimitHttpCodec.h"

#include <array>
#include <charconv>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include <fiber/common/json/JsonEncode.h>
#include <fiber/common/json/JsonParser.h>
#include <fiber/common/json/JsonStructDecode.h>

namespace fiber::ai_server::detail {

struct RawConcurrencyErrorResponse {
    std::optional<bool> ok;
    std::optional<std::string_view> code;
    std::optional<std::string_view> message;
};

} // namespace fiber::ai_server::detail

FIBER_JSON_STRUCT(fiber::ai_server::ConcurrencyHttpRecordRequest, FIBER_JSON_FIELD(key),
                  FIBER_JSON_FIELD(caller_node_id), FIBER_JSON_FIELD(instance_epoch), FIBER_JSON_FIELD(seq),
                  FIBER_JSON_FIELD(proposed_count), FIBER_JSON_FIELD(max_concurrency));

FIBER_JSON_STRUCT(fiber::ai_server::ConcurrencyHttpRecordResponse, FIBER_JSON_FIELD(allowed),
                  FIBER_JSON_FIELD(current_total), FIBER_JSON_FIELD(max_concurrency));

FIBER_JSON_STRUCT(fiber::ai_server::ConcurrencyHttpSyncRequest, FIBER_JSON_FIELD(key), FIBER_JSON_FIELD(caller_node_id),
                  FIBER_JSON_FIELD(instance_epoch), FIBER_JSON_FIELD(seq), FIBER_JSON_FIELD(count));

FIBER_JSON_STRUCT(fiber::ai_server::ConcurrencyHttpSyncResponse, FIBER_JSON_FIELD(applied), FIBER_JSON_FIELD(stale),
                  FIBER_JSON_FIELD(current_total));

FIBER_JSON_STRUCT(fiber::ai_server::detail::RawConcurrencyErrorResponse, FIBER_JSON_OPTIONAL_FIELD(ok),
                  FIBER_JSON_OPTIONAL_FIELD(code), FIBER_JSON_OPTIONAL_FIELD(message));

namespace fiber::ai_server {
namespace {

class BoundedJsonBuilder {
public:
    explicit BoundedJsonBuilder(std::size_t reserve_bytes = 256) { output_.reserve(reserve_bytes); }

    [[nodiscard]] bool append_raw(std::string_view text) {
        if (text.size() > kMaxConcurrencyLimitHttpBodyBytes - output_.size()) {
            too_large_ = true;
            return false;
        }
        output_.append(text);
        return true;
    }

    [[nodiscard]] bool append_json_string(std::string_view value) {
        class StringSink final : public json::OutputSink {
        public:
            explicit StringSink(BoundedJsonBuilder &builder) noexcept : builder_(&builder) {}

            [[nodiscard]] bool write(const char *data, std::size_t len) override {
                if (!data && len != 0) {
                    return false;
                }
                return builder_->append_raw(std::string_view(data ? data : "", len));
            }

        private:
            BoundedJsonBuilder *builder_ = nullptr;
        };

        StringSink sink(*this);
        json::Generator generator(sink);
        return generator.string(value.data(), value.size()) == json::Generator::Result::OK;
    }

    [[nodiscard]] bool append_uint64(std::uint64_t value) {
        std::array<char, std::numeric_limits<std::uint64_t>::digits10 + 2> buffer{};
        const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
        if (converted.ec != std::errc{}) {
            return false;
        }
        return append_raw(std::string_view(buffer.data(), static_cast<std::size_t>(converted.ptr - buffer.data())));
    }

    [[nodiscard]] bool append_bool(bool value) {
        return append_raw(value ? std::string_view("true") : std::string_view("false"));
    }

    [[nodiscard]] std::expected<std::string, ConcurrencyPayloadError> finish(bool ok) {
        if (!ok) {
            return std::unexpected(ConcurrencyPayloadError{
                    .code = too_large_ ? ConcurrencyPayloadErrorCode::TooLarge
                                       : ConcurrencyPayloadErrorCode::EncodeFailed,
                    .message = too_large_ ? "concurrency limit payload is too large"
                                          : "failed to encode concurrency limit payload",
            });
        }
        return std::move(output_);
    }

private:
    std::string output_;
    bool too_large_ = false;
};

template<typename T>
std::expected<T, ConcurrencyPayloadError> decode_json(std::string_view body, mem::BufPool &pool) noexcept {
    if (body.empty()) {
        return std::unexpected(ConcurrencyPayloadError{
                .code = ConcurrencyPayloadErrorCode::EmptyBody,
                .message = "request body is empty",
        });
    }
    if (body.size() > kMaxConcurrencyLimitHttpBodyBytes) {
        return std::unexpected(ConcurrencyPayloadError{
                .code = ConcurrencyPayloadErrorCode::TooLarge,
                .message = "request body is too large",
        });
    }
    json::JsonParser parser;
    if (!parser.feed(body.data(), body.size())) {
        return std::unexpected(ConcurrencyPayloadError{
                .code = ConcurrencyPayloadErrorCode::InvalidJson,
                .message = "invalid json request body",
        });
    }
    parser.finish();
    T output;
    auto value_parser = [](json::JsonParser &value_parser, mem::BufPool &value_pool, T &value) noexcept {
        return json::parse_value(value_parser, value_pool, value);
    };
    if (json::parse_document(parser, pool, output, value_parser) != json::ParseStatus::Done) {
        return std::unexpected(ConcurrencyPayloadError{
                .code = ConcurrencyPayloadErrorCode::InvalidJson,
                .message = "invalid json request body",
        });
    }
    return output;
}

} // namespace

std::expected<ConcurrencyHttpRecordRequest, ConcurrencyPayloadError>
decode_concurrency_record_request(std::string_view body, mem::BufPool &pool) noexcept {
    auto decoded = decode_json<ConcurrencyHttpRecordRequest>(body, pool);
    if (!decoded) {
        return decoded;
    }
    if (decoded->key.empty() || decoded->caller_node_id.empty() || decoded->instance_epoch == 0 || decoded->seq == 0 ||
        decoded->proposed_count == 0) {
        return std::unexpected(ConcurrencyPayloadError{
                .code = ConcurrencyPayloadErrorCode::InvalidValue,
                .message = "invalid concurrency limit record request",
        });
    }
    return decoded;
}

std::expected<ConcurrencyHttpRecordResponse, ConcurrencyPayloadError>
decode_concurrency_record_response(std::string_view body, mem::BufPool &pool) noexcept {
    return decode_json<ConcurrencyHttpRecordResponse>(body, pool);
}

std::expected<ConcurrencyHttpSyncRequest, ConcurrencyPayloadError>
decode_concurrency_sync_request(std::string_view body, mem::BufPool &pool) noexcept {
    auto decoded = decode_json<ConcurrencyHttpSyncRequest>(body, pool);
    if (!decoded) {
        return decoded;
    }
    if (decoded->key.empty() || decoded->caller_node_id.empty() || decoded->instance_epoch == 0 || decoded->seq == 0) {
        return std::unexpected(ConcurrencyPayloadError{
                .code = ConcurrencyPayloadErrorCode::InvalidValue,
                .message = "invalid concurrency limit sync request",
        });
    }
    return decoded;
}

std::expected<ConcurrencyHttpSyncResponse, ConcurrencyPayloadError>
decode_concurrency_sync_response(std::string_view body, mem::BufPool &pool) noexcept {
    return decode_json<ConcurrencyHttpSyncResponse>(body, pool);
}

std::expected<std::string, ConcurrencyPayloadError>
encode_concurrency_record_request(const ConcurrencyHttpRecordRequest &value) {
    if (value.key.empty() || value.caller_node_id.empty() || value.instance_epoch == 0 || value.seq == 0 ||
        value.proposed_count == 0) {
        return std::unexpected(ConcurrencyPayloadError{
                .code = ConcurrencyPayloadErrorCode::InvalidValue,
                .message = "invalid concurrency limit record request",
        });
    }
    BoundedJsonBuilder builder(value.key.size() + value.caller_node_id.size() + 160);
    const bool ok = builder.append_raw(R"({"key":)") && builder.append_json_string(value.key) &&
                    builder.append_raw(R"(,"caller_node_id":)") && builder.append_json_string(value.caller_node_id) &&
                    builder.append_raw(R"(,"instance_epoch":)") && builder.append_uint64(value.instance_epoch) &&
                    builder.append_raw(R"(,"seq":)") && builder.append_uint64(value.seq) &&
                    builder.append_raw(R"(,"proposed_count":)") && builder.append_uint64(value.proposed_count) &&
                    builder.append_raw(R"(,"max_concurrency":)") && builder.append_uint64(value.max_concurrency) &&
                    builder.append_raw("}");
    return builder.finish(ok);
}

std::expected<std::string, ConcurrencyPayloadError>
encode_concurrency_record_response(const ConcurrencyHttpRecordResponse &value) {
    BoundedJsonBuilder builder(96);
    const bool ok = builder.append_raw(R"({"allowed":)") && builder.append_bool(value.allowed) &&
                    builder.append_raw(R"(,"current_total":)") && builder.append_uint64(value.current_total) &&
                    builder.append_raw(R"(,"max_concurrency":)") && builder.append_uint64(value.max_concurrency) &&
                    builder.append_raw("}");
    return builder.finish(ok);
}

std::expected<std::string, ConcurrencyPayloadError>
encode_concurrency_sync_request(const ConcurrencyHttpSyncRequest &value) {
    if (value.key.empty() || value.caller_node_id.empty() || value.instance_epoch == 0 || value.seq == 0) {
        return std::unexpected(ConcurrencyPayloadError{
                .code = ConcurrencyPayloadErrorCode::InvalidValue,
                .message = "invalid concurrency limit sync request",
        });
    }
    BoundedJsonBuilder builder(value.key.size() + value.caller_node_id.size() + 144);
    const bool ok = builder.append_raw(R"({"key":)") && builder.append_json_string(value.key) &&
                    builder.append_raw(R"(,"caller_node_id":)") && builder.append_json_string(value.caller_node_id) &&
                    builder.append_raw(R"(,"instance_epoch":)") && builder.append_uint64(value.instance_epoch) &&
                    builder.append_raw(R"(,"seq":)") && builder.append_uint64(value.seq) &&
                    builder.append_raw(R"(,"count":)") && builder.append_uint64(value.count) && builder.append_raw("}");
    return builder.finish(ok);
}

std::expected<std::string, ConcurrencyPayloadError>
encode_concurrency_sync_response(const ConcurrencyHttpSyncResponse &value) {
    BoundedJsonBuilder builder(96);
    const bool ok = builder.append_raw(R"({"applied":)") && builder.append_bool(value.applied) &&
                    builder.append_raw(R"(,"stale":)") && builder.append_bool(value.stale) &&
                    builder.append_raw(R"(,"current_total":)") && builder.append_uint64(value.current_total) &&
                    builder.append_raw("}");
    return builder.finish(ok);
}

ConcurrencyErrorCode decode_concurrency_http_error(int status_code, std::string_view body,
                                                   mem::BufPool &pool) noexcept {
    if (!body.empty() && body.size() <= kMaxConcurrencyLimitHttpBodyBytes) {
        auto decoded = decode_json<detail::RawConcurrencyErrorResponse>(body, pool);
        if (decoded && decoded->code) {
            if (*decoded->code == "capacity_exceeded") {
                return ConcurrencyErrorCode::CapacityExceeded;
            }
            if (*decoded->code == "invalid_request") {
                return ConcurrencyErrorCode::InvalidRequest;
            }
            if (*decoded->code == "stopping") {
                return ConcurrencyErrorCode::Stopping;
            }
            if (*decoded->code == "stale_epoch") {
                return ConcurrencyErrorCode::StaleEpoch;
            }
        }
    }
    if (status_code == 507) {
        return ConcurrencyErrorCode::CapacityExceeded;
    }
    if (status_code == 400) {
        return ConcurrencyErrorCode::InvalidRequest;
    }
    if (status_code == 409) {
        return ConcurrencyErrorCode::StaleEpoch;
    }
    return ConcurrencyErrorCode::OwnerRequestFailed;
}

ConcurrencyHttpRecordResponse to_http_response(const ConcurrencyRecordResult &value) noexcept {
    return ConcurrencyHttpRecordResponse{
            .allowed = value.decision == ConcurrencyDecision::Allowed,
            .current_total = value.current_total,
            .max_concurrency = value.max_concurrency,
    };
}

ConcurrencyHttpSyncResponse to_http_response(const ConcurrencySyncResult &value) noexcept {
    return ConcurrencyHttpSyncResponse{
            .applied = value.applied,
            .stale = value.stale,
            .current_total = value.current_total,
    };
}

} // namespace fiber::ai_server
