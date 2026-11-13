#include "SensitiveTextExtractor.h"

#include <cstring>
#include <limits>
#include <utility>

#include <fiber/common/Assert.h>
#include <fiber/common/json/JsonPath.h>

namespace fiber::ai_server {
namespace {

constexpr std::uint32_t kActionText = 1;

const json::JsonPathProgram &chat_request_program() {
    static const json::JsonPathProgram program = [] {
        constexpr json::JsonPathRule rules[] = {
                {.expression = "$.messages[*m].content", .action = kActionText},
        };
        auto compiled = json::JsonPathProgram::compile(rules);
        FIBER_ASSERT(compiled.has_value());
        return std::move(*compiled);
    }();
    return program;
}

const json::JsonPathProgram &anthropic_request_program() {
    static const json::JsonPathProgram program = [] {
        constexpr json::JsonPathRule rules[] = {
                {.expression = "$.system", .action = kActionText},
                {.expression = "$.messages[*m].content", .action = kActionText},
        };
        auto compiled = json::JsonPathProgram::compile(rules);
        FIBER_ASSERT(compiled.has_value());
        return std::move(*compiled);
    }();
    return program;
}

const json::JsonPathProgram &responses_request_program() {
    static const json::JsonPathProgram program = [] {
        constexpr json::JsonPathRule rules[] = {
                {.expression = "$.instructions", .action = kActionText},
                // Terminal on the whole input: a bare string matches directly,
                // an array is dispatched to the elements program in on_match.
                {.expression = "$.input", .action = kActionText},
        };
        auto compiled = json::JsonPathProgram::compile(rules);
        FIBER_ASSERT(compiled.has_value());
        return std::move(*compiled);
    }();
    return program;
}

const json::JsonPathProgram &embedding_request_program() {
    static const json::JsonPathProgram program = [] {
        constexpr json::JsonPathRule rules[] = {
                {.expression = "$.input", .action = kActionText},
        };
        auto compiled = json::JsonPathProgram::compile(rules);
        FIBER_ASSERT(compiled.has_value());
        return std::move(*compiled);
    }();
    return program;
}

// Shared nested program for content block arrays ([{type:"text","text":...}]).
const json::JsonPathProgram &block_texts_program() {
    static const json::JsonPathProgram program = [] {
        constexpr json::JsonPathRule rules[] = {
                {.expression = "$[*b].text", .action = kActionText},
        };
        auto compiled = json::JsonPathProgram::compile(rules);
        FIBER_ASSERT(compiled.has_value());
        return std::move(*compiled);
    }();
    return program;
}

// Nested program for Responses and Embedding input arrays: the elements
// themselves are the texts (["a","b"]). Object items ({role, content}) match
// StartObj and dispatch to the Responses item program; token-id arrays
// ([[1,2],[3]]) match no Text token and yield nothing, which is correct:
// numbers carry no prompt text.
const json::JsonPathProgram &array_elements_program() {
    static const json::JsonPathProgram program = [] {
        constexpr json::JsonPathRule rules[] = {
                {.expression = "$[*b]", .action = kActionText},
        };
        auto compiled = json::JsonPathProgram::compile(rules);
        FIBER_ASSERT(compiled.has_value());
        return std::move(*compiled);
    }();
    return program;
}

// Nested program for Responses input items ({"content":[{"text":...}]}).
const json::JsonPathProgram &responses_item_program() {
    static const json::JsonPathProgram program = [] {
        constexpr json::JsonPathRule rules[] = {
                {.expression = "$.content[*b].text", .action = kActionText},
        };
        auto compiled = json::JsonPathProgram::compile(rules);
        FIBER_ASSERT(compiled.has_value());
        return std::move(*compiled);
    }();
    return program;
}

const json::JsonPathProgram &request_program(LlmWireProtocol protocol) noexcept {
    switch (protocol) {
        case LlmWireProtocol::OpenAiChatCompletions:
            return chat_request_program();
        case LlmWireProtocol::AnthropicMessages:
            return anthropic_request_program();
        case LlmWireProtocol::OpenAiResponses:
            return responses_request_program();
        case LlmWireProtocol::OpenAiEmbedding:
            return embedding_request_program();
        case LlmWireProtocol::Count:
            break;
    }
    return chat_request_program();
}

struct ExtractState {
    SensitiveTextExtraction *out = nullptr;
    mem::BufPool *pool = nullptr;
    std::string_view body;
    std::size_t max_segments = 0;
    std::size_t max_bytes = 0;
    // Program applied to an array-valued match: content block arrays visit
    // their .text fields, embedding input arrays visit the elements directly.
    const json::JsonPathProgram *array_program = nullptr;
    // Input string of the visit currently running. Match spans are relative to
    // the visit's own input, not to the raw body, so deeper nesting levels
    // must slice from this view. Saved/restored around each nested visit
    // because the visitor invokes on_match inline.
    std::string_view visit_body;
    char *merge_buffer = nullptr;
    std::size_t merge_capacity = 0;
    std::size_t merge_size = 0;
    bool failed = false;

    // Adds one text. `token` is the matched JSON string token; escaped strings
    // are copied because parser decode views only survive until the next match.
    bool add(const json::Token &token) noexcept {
        if (token.view.empty()) {
            return true;
        }
        if (token.view.size() > std::numeric_limits<std::uint32_t>::max()) {
            failed = true;
            return false;
        }
        out->total_bytes += token.view.size();
        if (out->segment_count + 1 < max_segments) {
            std::string_view stable = token.view;
            if (token.kind == json::TokenKind::Text && !copy_if_needed(stable)) {
                return false;
            }
            out->segments[out->segment_count++] =
                    SensitiveTextSegment{stable.data(), static_cast<std::uint32_t>(stable.size())};
            return true;
        }
        // At the segment cap: merge this and every later text into the final
        // segment. The merge buffer is bounded by the byte budget, so text that
        // no longer fits is only counted (the caller then sees oversize).
        if (merge_buffer == nullptr) {
            const std::size_t outside = out->total_bytes - token.view.size();
            merge_capacity = max_bytes > outside ? max_bytes - outside : token.view.size();
            merge_buffer = static_cast<char *>(pool->alloc(merge_capacity, alignof(char)));
            if (merge_buffer == nullptr) {
                failed = true;
                return false;
            }
            merge_size = 0;
            out->tail_merged = true;
        }
        if (merge_size + token.view.size() <= merge_capacity) {
            std::memcpy(merge_buffer + merge_size, token.view.data(), token.view.size());
            merge_size += token.view.size();
        }
        out->segments[max_segments - 1] = SensitiveTextSegment{merge_buffer, static_cast<std::uint32_t>(merge_size)};
        out->segment_count = max_segments;
        return true;
    }

    [[nodiscard]] bool copy_if_needed(std::string_view &view) noexcept {
        if (view.data() >= body.data() && view.data() + view.size() <= body.data() + body.size()) {
            return true; // direct view into the raw body, stable
        }
        char *copy = static_cast<char *>(pool->alloc(view.size(), alignof(char)));
        if (copy == nullptr) {
            failed = true;
            return false;
        }
        std::memcpy(copy, view.data(), view.size());
        view = std::string_view(copy, view.size());
        return true;
    }
};

bool on_match(void *opaque, const json::JsonPathMatch &match) noexcept {
    auto &state = *static_cast<ExtractState *>(opaque);
    if (state.failed) {
        return false;
    }
    if (match.token.kind == json::TokenKind::Text) {
        return state.add(match.token);
    }
    if (match.token.kind == json::TokenKind::StartArr) {
        const std::string_view nested = state.visit_body.substr(match.span.begin, match.span.size());
        const std::string_view saved_body = state.visit_body;
        state.visit_body = nested;
        auto visited = json::visit_json_paths(*state.array_program, nested, *state.pool,
                                              json::JsonPathVisitor{.context = &state, .on_match = &on_match});
        state.visit_body = saved_body;
        if (!visited) {
            state.failed = true;
            return false;
        }
        return true;
    }
    if (match.token.kind == json::TokenKind::StartObj) {
        const std::string_view nested = state.visit_body.substr(match.span.begin, match.span.size());
        const std::string_view saved_body = state.visit_body;
        state.visit_body = nested;
        auto visited = json::visit_json_paths(responses_item_program(), nested, *state.pool,
                                              json::JsonPathVisitor{.context = &state, .on_match = &on_match});
        state.visit_body = saved_body;
        if (!visited) {
            state.failed = true;
            return false;
        }
        return true;
    }
    return true;
}

} // namespace

bool extract_sensitive_texts(LlmWireProtocol protocol, std::string_view body, mem::BufPool &pool,
                             std::size_t max_segments, std::size_t max_bytes, SensitiveTextExtraction &out) noexcept {
    if (max_segments == 0 || body.empty()) {
        out.segments = nullptr;
        out.segment_count = 0;
        out.total_bytes = 0;
        out.tail_merged = false;
        return true;
    }
    SensitiveTextExtraction result;
    result.segments = pool.alloc<SensitiveTextSegment>(max_segments);
    if (result.segments == nullptr) {
        return false;
    }
    ExtractState state{
            .out = &result,
            .pool = &pool,
            .body = body,
            .max_segments = max_segments,
            .max_bytes = max_bytes,
            .array_program =
                    protocol == LlmWireProtocol::OpenAiEmbedding || protocol == LlmWireProtocol::OpenAiResponses
                            ? &array_elements_program()
                            : &block_texts_program(),
            .visit_body = body,
    };
    auto visited = json::visit_json_paths(request_program(protocol), body, pool,
                                          json::JsonPathVisitor{.context = &state, .on_match = &on_match});
    if (!visited || state.failed) {
        out.segments = nullptr;
        out.segment_count = 0;
        out.total_bytes = 0;
        out.tail_merged = false;
        return false;
    }
    out = result;
    return true;
}

} // namespace fiber::ai_server
