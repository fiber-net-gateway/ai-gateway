#include "SensitiveDetectorClient.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

#include <fiber/common/Assert.h>
#include <fiber/common/json/JsonPath.h>
#include <fiber/event/EventLoop.h>
#include <fiber/event/EventLoopGroup.h>
#include <fiber/http/ClientHttp1Exchange.h>
#include <fiber/http/HttpConnectionGroupKey.h>
#include <fiber/net/SocketAddress.h>

#include "../observability/AiServerCatRequest.h"

namespace fiber::ai_server {
namespace {

constexpr std::string_view kContentType = "application/json; charset=utf-8";
constexpr std::string_view kAcceptEncoding = "identity";
constexpr std::string_view kBearerPrefix = "Bearer ";
// Contract sections 3/6: request body stays within 2 MiB after control
// character sanitation, responses within 64 KiB.
constexpr std::size_t kMaxRequestBodyBytes = 2 * 1024 * 1024;
constexpr std::size_t kMaxHits = 1024;

constexpr std::uint32_t kActionSensitive = 1;
constexpr std::uint32_t kActionRuleVersion = 2;
constexpr std::uint32_t kActionHitIndex = 3;
constexpr std::uint32_t kActionHitOffset = 4;
constexpr std::uint32_t kActionHitLength = 5;
constexpr std::uint32_t kActionHitLabel = 6;

const json::JsonPathProgram &verdict_program() {
    static const json::JsonPathProgram program = [] {
        constexpr json::JsonPathRule rules[] = {
                {.expression = "$.sensitive", .action = kActionSensitive},
                {.expression = "$.rule_version", .action = kActionRuleVersion},
                {.expression = "$.hits[*h].index", .action = kActionHitIndex},
                {.expression = "$.hits[*h].offset", .action = kActionHitOffset},
                {.expression = "$.hits[*h].length", .action = kActionHitLength},
                {.expression = "$.hits[*h].labels[*l]", .action = kActionHitLabel},
        };
        auto compiled = json::JsonPathProgram::compile(rules);
        FIBER_ASSERT(compiled.has_value());
        return std::move(*compiled);
    }();
    return program;
}

bool is_ip_literal(std::string_view value) noexcept {
    net::IpAddress parsed;
    return net::IpAddress::parse(value, parsed);
}

std::uint64_t endpoint_token(const net::IpAddress &address, std::uint16_t port) noexcept {
    const std::string text = address.to_string();
    std::uint64_t hash = 1469598103934665603ULL;
    const auto mix = [&hash](const char *data, std::size_t size) {
        for (std::size_t i = 0; i < size; ++i) {
            hash ^= static_cast<unsigned char>(data[i]);
            hash *= 1099511628211ULL;
        }
    };
    mix(text.data(), text.size());
    const std::array<char, sizeof(port)> port_bytes{static_cast<char>(port & 0xFF),
                                                    static_cast<char>((port >> 8) & 0xFF)};
    mix(port_bytes.data(), port_bytes.size());
    return hash == 0 ? 1 : hash;
}

// JSON string append with contract sanitation: control characters other than
// tab/CR/LF become spaces, everything else is escaped per RFC 8259. `value`
// must be valid UTF-8 (request bodies are validated at parse time).
//
// Escape-free spans are located with a SWAR word scan instead of a per-byte
// loop: only '"', '\\' and bytes < 0x20 need attention, and UTF-8 multi-byte
// lead/continuation bytes (>= 0x80) pass through, so CJK-heavy text takes the
// same fast path as ASCII.
constexpr std::uint64_t kLaneOnes = 0x0101010101010101ULL;
constexpr std::uint64_t kLaneHigh = 0x8080808080808080ULL;
constexpr std::uint64_t kLaneQuote = 0x2222222222222222ULL;
constexpr std::uint64_t kLaneBackslash = 0x5c5c5c5c5c5c5c5cULL;
constexpr std::uint64_t kLaneCtrlMask = 0xe0e0e0e0e0e0e0e0ULL;

// Lane-wise zero-byte detector: the MSB of each lane is set iff that lane is
// zero. Spurious lanes can only appear directly above a genuine zero lane, so
// the first set lane (address order) always marks a genuine zero.
[[nodiscard]] std::uint64_t zero_lanes(std::uint64_t word) noexcept { return (word - kLaneOnes) & ~word & kLaneHigh; }

// Number of leading bytes from `offset` that need neither escaping nor
// sanitation: none of '"', '\\' and no byte < 0x20 (a byte < 0x20 has all of
// bits 5-7 clear, which the lane-wise AND detects without carry).
[[nodiscard]] std::size_t escape_free_prefix(std::string_view value, std::size_t offset) noexcept {
    const std::size_t size = value.size();
    std::size_t i = offset;
    while (size - i >= sizeof(std::uint64_t)) {
        std::uint64_t word = 0;
        std::memcpy(&word, value.data() + i, sizeof(word));
        const std::uint64_t special =
                zero_lanes(word ^ kLaneQuote) | zero_lanes(word ^ kLaneBackslash) | zero_lanes(word & kLaneCtrlMask);
        if (special != 0) {
            if constexpr (std::endian::native == std::endian::little) {
                i += static_cast<std::size_t>(std::countr_zero(special) / 8);
            } else {
                i += static_cast<std::size_t>(std::countl_zero(special) / 8);
            }
            return i - offset;
        }
        i += sizeof(std::uint64_t);
    }
    while (i < size) {
        const auto byte = static_cast<unsigned char>(value[i]);
        if (byte == '"' || byte == '\\' || byte < 0x20) {
            break;
        }
        ++i;
    }
    return i - offset;
}

void append_json_string(char *&cursor, std::string_view value) noexcept {
    *cursor++ = '"';
    const std::size_t size = value.size();
    std::size_t start = 0;
    std::size_t i = 0;
    while (i < size) {
        i += escape_free_prefix(value, i);
        if (i == size) {
            break;
        }
        const auto ch = static_cast<unsigned char>(value[i]);
        char escape = 0;
        switch (ch) {
            case '"':
                escape = '"';
                break;
            case '\\':
                escape = '\\';
                break;
            case '\b':
                escape = 'b';
                break;
            case '\f':
                escape = 'f';
                break;
            case '\n':
                escape = 'n';
                break;
            case '\r':
                escape = 'r';
                break;
            case '\t':
                escape = 't';
                break;
            default:
                if (ch < 0x20) {
                    if (i > start) {
                        std::memcpy(cursor, value.data() + start, i - start);
                        cursor += i - start;
                    }
                    *cursor++ = ' ';
                    start = i + 1;
                }
                break;
        }
        if (escape != 0) {
            if (i > start) {
                std::memcpy(cursor, value.data() + start, i - start);
                cursor += i - start;
            }
            *cursor++ = '\\';
            *cursor++ = escape;
            start = i + 1;
        }
        ++i;
    }
    if (size > start) {
        std::memcpy(cursor, value.data() + start, size - start);
        cursor += size - start;
    }
    *cursor++ = '"';
}

std::size_t encoded_string_size(std::string_view value) noexcept {
    std::size_t size = 2;
    std::size_t i = 0;
    const std::size_t total = value.size();
    while (i < total) {
        const std::size_t span = escape_free_prefix(value, i);
        size += span;
        i += span;
        if (i == total) {
            break;
        }
        // Upper bound: the five named controls are written as two-byte escapes,
        // other control bytes as a single space.
        size += 2;
        ++i;
    }
    return size;
}

// Replaces bytes that are invalid in UTF-8 or forbidden in JSON strings with
// spaces and truncates to `limit` on a UTF-8 sequence boundary.
std::string_view sanitize_untrusted(std::string_view value, char *buffer, std::size_t limit) noexcept {
    std::size_t write = 0;
    std::size_t read = 0;
    while (read < value.size() && write < limit) {
        const auto lead = static_cast<unsigned char>(value[read]);
        std::size_t sequence = 1;
        if (lead < 0x80) {
            sequence = 1;
        } else if ((lead & 0xE0) == 0xC0) {
            sequence = 2;
        } else if ((lead & 0xF0) == 0xE0) {
            sequence = 3;
        } else if ((lead & 0xF8) == 0xF0) {
            sequence = 4;
        } else {
            sequence = 0;
        }
        bool valid = sequence != 0 && read + sequence <= value.size();
        for (std::size_t i = 1; valid && i < sequence; ++i) {
            valid = (static_cast<unsigned char>(value[read + i]) & 0xC0) == 0x80;
        }
        if (valid && (sequence == 1 ? lead >= 0x20 || lead == '\t' || lead == '\n' || lead == '\r' : true) &&
            write + sequence <= limit) {
            std::memcpy(buffer + write, value.data() + read, sequence);
            write += sequence;
        } else {
            buffer[write++] = ' ';
        }
        read += valid ? sequence : 1;
    }
    return {buffer, write};
}

struct HitRecord {
    std::int64_t index = -1;
    std::int64_t offset = -1;
    std::int64_t length = -1;
};

struct VerdictState {
    SensitiveDetectResult *out = nullptr;
    const SensitiveTextExtraction *texts = nullptr;
    HitRecord *hits = nullptr;
    std::size_t hit_records = 0;
    bool has_sensitive = false;
    bool sensitive = false;
    bool invalid = false;

    void add_label(std::string_view label) noexcept {
        if (label.empty()) {
            return;
        }
        std::string_view labels = out->labels_view();
        for (std::size_t begin = 0; begin < labels.size();) {
            const std::size_t comma = labels.find(',', begin);
            const std::size_t end = comma == std::string_view::npos ? labels.size() : comma;
            if (labels.substr(begin, end - begin) == label) {
                return;
            }
            begin = end + 1;
        }
        if (out->label_bytes >= SensitiveDetectResult::kMaxLabels ||
            out->label_bytes + 1 + label.size() > SensitiveDetectResult::kMaxLabelBytes) {
            return;
        }
        if (out->label_bytes != 0) {
            out->labels[out->label_bytes++] = ',';
        }
        const std::size_t copy = std::min(label.size(), SensitiveDetectResult::kMaxLabelBytes - out->label_bytes);
        std::memcpy(out->labels + out->label_bytes, label.data(), copy);
        out->label_bytes += copy;
    }
};

bool on_verdict_match(void *opaque, const json::JsonPathMatch &match) noexcept {
    auto &state = *static_cast<VerdictState *>(opaque);
    if (state.invalid) {
        return false;
    }
    const json::JsonPathCapture *hit = match.variables.find("h");
    const std::size_t hit_position = hit ? hit->index : 0;
    switch (match.action) {
        case kActionSensitive:
            if (match.token.kind != json::TokenKind::Bool) {
                state.invalid = true;
                return false;
            }
            state.has_sensitive = true;
            state.sensitive = match.token.bval;
            return true;
        case kActionRuleVersion:
            if (match.token.kind == json::TokenKind::Text) {
                const std::size_t copy = std::min(match.token.view.size(), SensitiveDetectResult::kMaxRuleVersionBytes);
                std::memcpy(state.out->rule_version, match.token.view.data(), copy);
                state.out->rule_version_bytes = copy;
            }
            return true;
        case kActionHitIndex:
        case kActionHitOffset:
        case kActionHitLength: {
            if (match.token.kind != json::TokenKind::Integer || hit_position >= kMaxHits) {
                state.invalid = true;
                return false;
            }
            if (hit_position >= state.hit_records) {
                state.hit_records = hit_position + 1;
            }
            HitRecord &record = state.hits[hit_position];
            const std::int64_t value = match.token.inum;
            if (match.action == kActionHitIndex) {
                record.index = value;
                ++state.out->hit_count;
            } else if (match.action == kActionHitOffset) {
                record.offset = value;
            } else {
                record.length = value;
            }
            return true;
        }
        case kActionHitLabel:
            if (match.token.kind == json::TokenKind::Text) {
                state.add_label(match.token.view);
            }
            return true;
        default:
            return true;
    }
}

bool finish_verdict(VerdictState &state) noexcept {
    if (!state.has_sensitive) {
        return false;
    }
    state.out->sensitive = state.sensitive;
    if (state.out->hit_count == 0 && state.sensitive) {
        // Allowed by the contract (sensitive is authoritative); nothing to validate.
        return true;
    }
    for (std::size_t i = 0; i < state.hit_records; ++i) {
        const HitRecord &record = state.hits[i];
        if (record.index < 0 || static_cast<std::size_t>(record.index) >= state.texts->segment_count) {
            return false;
        }
        const std::uint32_t size = state.texts->segments[record.index].size;
        if (record.offset < 0 || record.length <= 0 || record.offset > size ||
            record.length > static_cast<std::int64_t>(size) - record.offset) {
            return false;
        }
    }
    return true;
}

std::chrono::milliseconds remaining_budget(const std::chrono::steady_clock::time_point &deadline) noexcept {
    const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - event::EventLoop::current().now());
    if (remaining <= std::chrono::milliseconds::zero()) {
        return std::chrono::milliseconds(1);
    }
    return remaining;
}

} // namespace

SensitiveDetectorClient::SensitiveDetectorClient(event::EventLoopGroup &workers,
                                                 http::StealableHttp1ConnectionPoolSet &pool,
                                                 SensitiveDetectorOptions options) noexcept :
    options_(options), pool_(&pool) {
    Selector::Options selector_options;
    selector_options.max_fails = options.instance_max_fails;
    selector_options.fail_timeout = options.instance_fail_timeout;
    worker_states_.reserve(workers.size());
    for (std::size_t i = 0; i < workers.size(); ++i) {
        worker_states_.push_back(std::make_unique<WorkerState>(selector_options));
    }
}

SensitiveDetectorClient::~SensitiveDetectorClient() = default;

void SensitiveDetectorClient::update_endpoints(const std::shared_ptr<const nacos::ServiceInfo> &service) noexcept {
    auto next = std::make_shared<Table>();
    if (service) {
        try {
            next->endpoints.reserve(service->hosts.size());
            next->weights.reserve(service->hosts.size());
            for (const nacos::ServiceInstance &host: service->hosts) {
                if (!host.healthy || !host.enabled || host.weight <= 0 || host.port == 0 || !is_ip_literal(host.ip)) {
                    continue;
                }
                net::IpAddress address;
                if (!net::IpAddress::parse(host.ip, address)) {
                    continue;
                }
                next->endpoints.push_back(Endpoint{.address = address, .port = host.port});
                next->weights.push_back(host.weight);
            }
        } catch (...) {
            return;
        }
    }
    {
        std::lock_guard lock(mutex_);
        table_ = std::move(next);
        ++table_generation_;
    }
}

void SensitiveDetectorClient::clear_endpoints() noexcept {
    {
        std::lock_guard lock(mutex_);
        table_ = std::make_shared<Table>();
        ++table_generation_;
    }
}

SensitiveDetectorStats SensitiveDetectorClient::stats() const noexcept {
    std::lock_guard lock(mutex_);
    return SensitiveDetectorStats{.endpoint_count = table_ ? table_->endpoints.size() : 0};
}

SensitiveDetectorClient::WorkerState &SensitiveDetectorClient::current_worker() noexcept {
    const std::size_t index = event::EventLoop::current().group_index();
    FIBER_ASSERT(index < worker_states_.size());
    return *worker_states_[index];
}

void SensitiveDetectorClient::refresh_worker_table(WorkerState &worker, std::uint64_t generation,
                                                   const std::shared_ptr<const Table> &table) noexcept {
    if (worker.table_generation == generation) {
        return;
    }
    try {
        std::vector<Selector::WeightedInstance> instances;
        instances.reserve(table->endpoints.size());
        for (std::size_t i = 0; i < table->endpoints.size(); ++i) {
            instances.push_back(Selector::WeightedInstance{
                    .selection_token = endpoint_token(table->endpoints[i].address, table->endpoints[i].port),
                    .instance = table->endpoints[i],
                    .weight = table->weights[i],
            });
        }
        if (worker.selector.update(std::move(instances))) {
            worker.table_generation = generation;
        }
    } catch (...) {
        // Keep the previous table; the next request retries the refresh.
    }
}

async::Task<SensitiveDetectResult> SensitiveDetectorClient::detect(const SensitiveTextExtraction &texts,
                                                                   const SensitiveDetectMeta &meta, mem::BufPool &pool,
                                                                   const cat::MessageTraceContext *cat_context,
                                                                   std::string_view trace_state) noexcept {
    SensitiveDetectResult result;
    if (texts.segment_count == 0 || texts.segments == nullptr) {
        result.outcome = SensitiveDetectOutcome::NoEndpoint;
        result.failure_stage = SensitiveDetectFailureStage::NoEndpoint;
        co_return result;
    }

    WorkerState &worker = current_worker();
    std::shared_ptr<const Table> table;
    std::uint64_t generation = 0;
    {
        std::lock_guard lock(mutex_);
        table = table_;
        generation = table_generation_;
    }
    if (!table) {
        result.outcome = SensitiveDetectOutcome::NoEndpoint;
        result.failure_stage = SensitiveDetectFailureStage::NoEndpoint;
        co_return result;
    }
    refresh_worker_table(worker, generation, table);

    const auto started = event::EventLoop::current().now();
    const std::chrono::steady_clock::time_point deadline = started + options_.request_timeout;
    auto selection = worker.selector.select({}, event::EventLoop::current().now());
    if (!selection) {
        result.outcome = SensitiveDetectOutcome::NoEndpoint;
        result.failure_stage = SensitiveDetectFailureStage::NoEndpoint;
        co_return result;
    }

    // Serialize the request body (contract section 3).
    const std::string endpoint_text = selection->instance().address.to_string();
    const bool ipv6 = selection->instance().address.is_v6();
    std::string host_header;
    host_header.reserve(endpoint_text.size() + 8);
    if (ipv6) {
        host_header.push_back('[');
        host_header.append(endpoint_text);
        host_header.push_back(']');
    } else {
        host_header.append(endpoint_text);
    }
    host_header.push_back(':');
    std::array<char, 5> port_text{};
    const auto converted =
            std::to_chars(port_text.data(), port_text.data() + port_text.size(), selection->instance().port);
    host_header.append(port_text.data(), converted.ptr - port_text.data());

    // Selected instance for CAT correlation ("ip:port", bracketed for IPv6);
    // carried on every outcome from here on, success included.
    result.set_endpoint(host_header);

    std::size_t body_size = 96;
    body_size += encoded_string_size(meta.request_id.substr(0, 64));
    body_size += encoded_string_size(meta.user.substr(0, 128));
    body_size += encoded_string_size(meta.user_agent.substr(0, 512));
    for (std::size_t i = 0; i < texts.segment_count; ++i) {
        body_size += encoded_string_size(texts.segments[i].view()) + 1;
    }
    if (body_size > kMaxRequestBodyBytes) {
        selection->report(false, event::EventLoop::current().now());
        result.outcome = SensitiveDetectOutcome::Oversize;
        result.failure_stage = SensitiveDetectFailureStage::Oversize;
        co_return result;
    }
    mem::IoBuf body_buffer = mem::IoBuf::allocate(body_size);
    if (!body_buffer) {
        selection->report(false, event::EventLoop::current().now());
        result.outcome = SensitiveDetectOutcome::Error;
        result.failure_stage = SensitiveDetectFailureStage::Alloc;
        co_return result;
    }
    char *cursor = reinterpret_cast<char *>(body_buffer.writable_data());
    const std::string_view request_id = meta.request_id.substr(0, 64);
    const std::string_view user = meta.user.substr(0, 128);
    std::string_view user_agent = meta.user_agent.substr(0, 512);
    char user_agent_storage[512];
    if (!user_agent.empty()) {
        user_agent = sanitize_untrusted(user_agent, user_agent_storage, sizeof(user_agent_storage));
    }
    std::memcpy(cursor, "{\"request_id\":", 14);
    cursor += 14;
    append_json_string(cursor, request_id);
    std::memcpy(cursor, ",\"texts\":[", 10);
    cursor += 10;
    for (std::size_t i = 0; i < texts.segment_count; ++i) {
        if (i != 0) {
            *cursor++ = ',';
        }
        append_json_string(cursor, texts.segments[i].view());
    }
    std::memcpy(cursor, "],\"meta\":{", 10);
    cursor += 10;
    bool meta_field = false;
    if (!user.empty()) {
        std::memcpy(cursor, "\"user\":", 7);
        cursor += 7;
        append_json_string(cursor, user);
        meta_field = true;
    }
    if (!user_agent.empty()) {
        if (meta_field) {
            *cursor++ = ',';
        }
        std::memcpy(cursor, "\"user_agent\":", 13);
        cursor += 13;
        append_json_string(cursor, user_agent);
        meta_field = true;
    }
    std::memcpy(cursor, "}}", 2);
    cursor += 2;
    const std::size_t request_size =
            static_cast<std::size_t>(cursor - reinterpret_cast<char *>(body_buffer.writable_data()));
    body_buffer.commit(request_size);
    mem::IoBufChain request_body;
    if (!request_body.append(std::move(body_buffer))) {
        selection->report(false, event::EventLoop::current().now());
        result.outcome = SensitiveDetectOutcome::Error;
        result.failure_stage = SensitiveDetectFailureStage::Alloc;
        co_return result;
    }

    // Acquire or dial one connection (no retry; one attempt per request).
    auto key = http::HttpConnectionGroupKey::make(endpoint_text, selection->instance().port,
                                                  http::HttpConnectionGroupKey::Scheme::Http);
    if (!key) {
        selection->report(false, event::EventLoop::current().now());
        result.outcome = SensitiveDetectOutcome::Error;
        result.failure_stage = SensitiveDetectFailureStage::Alloc;
        co_return result;
    }
    auto lease = co_await pool_->acquire(*key);
    if (!lease.valid()) {
        selection->report(false, event::EventLoop::current().now());
        result.outcome = SensitiveDetectOutcome::Error;
        result.failure_stage = SensitiveDetectFailureStage::Pool;
        co_return result;
    }
    http::Http1ClientConnection *connection = nullptr;
    if (lease.has_connection()) {
        connection = lease.get();
    } else {
        auto placed = lease.emplace_connection();
        if (!placed) {
            lease.reset();
            selection->report(false, event::EventLoop::current().now());
            result.outcome = SensitiveDetectOutcome::Error;
            result.failure_stage = SensitiveDetectFailureStage::Pool;
            co_return result;
        }
        const net::SocketAddress peer(selection->instance().address, selection->instance().port);
        auto connected = co_await (*placed)->connect(peer, options_.connect_timeout);
        if (!connected) {
            lease.reset();
            selection->report(false, event::EventLoop::current().now());
            result.outcome = SensitiveDetectOutcome::Error;
            result.failure_stage = SensitiveDetectFailureStage::Connect;
            result.io_error = connected.error();
            co_return result;
        }
        connection = *placed;
    }

    http::ClientHttp1Exchange exchange(*connection, pool);
    http::HttpHeaders headers(pool);
    if (!headers.set("Host", host_header) || !headers.set_view("Content-Type", kContentType) ||
        !headers.set_view("Accept", kContentType) || !headers.set_view("Accept-Encoding", kAcceptEncoding)) {
        lease.reset();
        selection->report(false, event::EventLoop::current().now());
        result.outcome = SensitiveDetectOutcome::Error;
        result.failure_stage = SensitiveDetectFailureStage::Alloc;
        co_return result;
    }
    std::string authorization;
    if (!options_.token.empty()) {
        authorization.reserve(kBearerPrefix.size() + options_.token.size());
        authorization.append(kBearerPrefix);
        authorization.append(options_.token);
        if (!headers.set("Authorization", authorization)) {
            lease.reset();
            selection->report(false, event::EventLoop::current().now());
            result.outcome = SensitiveDetectOutcome::Error;
            result.failure_stage = SensitiveDetectFailureStage::Alloc;
            co_return result;
        }
    }
    // Trace propagation is best effort: a null or incomplete context leaves the
    // headers untouched and the detection proceeds without correlation.
    (void) inject_cat_headers(headers, cat_context, trace_state);
    http::Http1RequestHead request_head{
            .method = http::HttpMethod::Post,
            .target = options_.path,
            .headers = &headers,
            .body = http::HttpBodySpec::ContentLength(request_size),
    };
    auto sent_header = co_await exchange.send_header(request_head, false, remaining_budget(deadline));
    if (!sent_header) {
        (void) exchange.abort(common::IoErr::Canceled);
        lease.reset();
        selection->report(false, event::EventLoop::current().now());
        result.outcome = SensitiveDetectOutcome::Error;
        result.failure_stage = SensitiveDetectFailureStage::SendHeader;
        result.io_error = sent_header.error();
        co_return result;
    }
    auto sent_body = co_await exchange.write_all(std::move(request_body), remaining_budget(deadline));
    if (!sent_body || *sent_body != request_size) {
        (void) exchange.abort(common::IoErr::Canceled);
        lease.reset();
        selection->report(false, event::EventLoop::current().now());
        result.outcome = SensitiveDetectOutcome::Error;
        result.failure_stage = SensitiveDetectFailureStage::WriteBody;
        if (!sent_body) {
            result.io_error = sent_body.error();
        }
        co_return result;
    }

    const http::Http1ResponseHead *response_head = nullptr;
    for (;;) {
        auto received = co_await exchange.read_header(remaining_budget(deadline));
        if (!received) {
            (void) exchange.abort(common::IoErr::Canceled);
            lease.reset();
            selection->report(false, event::EventLoop::current().now());
            result.outcome = SensitiveDetectOutcome::Error;
            result.failure_stage = SensitiveDetectFailureStage::ReadHeader;
            result.io_error = received.error();
            co_return result;
        }
        if (!(*received)->is_informational()) {
            response_head = *received;
            break;
        }
    }
    if (response_head->status_code != 200) {
        // Contract section 5: non-200 responses are never parsed. 429/5xx are
        // instance failures for the circuit; other statuses reached a healthy
        // service instance and stay neutral. 413 maps to the oversize outcome.
        const bool failure = response_head->status_code == 429 || response_head->status_code >= 500;
        (void) exchange.abort(common::IoErr::Canceled);
        lease.reset();
        selection->report(!failure, event::EventLoop::current().now());
        result.outcome =
                response_head->status_code == 413 ? SensitiveDetectOutcome::Oversize : SensitiveDetectOutcome::Error;
        result.failure_stage = SensitiveDetectFailureStage::Status;
        result.status = response_head->status_code;
        co_return result;
    }
    auto response_body = co_await exchange.read_body(options_.max_response_bytes, remaining_budget(deadline));
    bool transport_failed = !response_body;
    bool response_oversize = false;
    if (!transport_failed && response_body->readable_bytes() == options_.max_response_bytes &&
        !exchange.response_complete()) {
        response_oversize = true;
    }
    if (transport_failed || response_oversize) {
        (void) exchange.abort(common::IoErr::Canceled);
        lease.reset();
        selection->report(false, event::EventLoop::current().now());
        result.outcome = SensitiveDetectOutcome::Error;
        result.failure_stage = SensitiveDetectFailureStage::ReadBody;
        if (transport_failed) {
            result.io_error = response_body.error();
        }
        co_return result;
    }

    // Bounded verdict parse. The body is at most max_response_bytes; flatten it
    // into the request arena so the JSON walker sees one contiguous input.
    const std::size_t response_size = response_body->readable_bytes();
    char *flat = static_cast<char *>(pool.alloc(response_size == 0 ? 1 : response_size, alignof(char)));
    if (flat == nullptr) {
        (void) exchange.abort(common::IoErr::Canceled);
        lease.reset();
        selection->report(false, event::EventLoop::current().now());
        result.outcome = SensitiveDetectOutcome::Error;
        result.failure_stage = SensitiveDetectFailureStage::Alloc;
        co_return result;
    }
    {
        std::size_t write = 0;
        mem::IoBufChain &chain = *response_body;
        while (const mem::IoBuf *part = chain.first_readable()) {
            const std::size_t size = part->readable();
            std::memcpy(flat + write, part->readable_data(), size);
            write += size;
            chain.consume_and_compact(size);
        }
    }
    HitRecord *hit_records = pool.alloc<HitRecord>(kMaxHits);
    if (hit_records == nullptr) {
        (void) exchange.abort(common::IoErr::Canceled);
        lease.reset();
        selection->report(false, event::EventLoop::current().now());
        result.outcome = SensitiveDetectOutcome::Error;
        result.failure_stage = SensitiveDetectFailureStage::Alloc;
        co_return result;
    }
    VerdictState state{
            .out = &result,
            .texts = &texts,
            .hits = hit_records,
    };
    auto visited = json::visit_json_paths(verdict_program(), std::string_view(flat, response_size), pool,
                                          json::JsonPathVisitor{.context = &state, .on_match = &on_verdict_match});
    if (!visited || state.invalid || !finish_verdict(state)) {
        (void) exchange.abort(common::IoErr::Canceled);
        lease.reset();
        // Transport succeeded and a 200 arrived; the service answered, so the
        // circuit should not blame the instance for a malformed payload.
        selection->report(true, event::EventLoop::current().now());
        result.sensitive = false;
        result.hit_count = 0;
        result.label_bytes = 0;
        result.rule_version_bytes = 0;
        result.outcome = SensitiveDetectOutcome::Error;
        result.failure_stage = SensitiveDetectFailureStage::Parse;
        co_return result;
    }
    selection->report(true, event::EventLoop::current().now());
    result.outcome = SensitiveDetectOutcome::Allowed;
    co_return result;
}

} // namespace fiber::ai_server
