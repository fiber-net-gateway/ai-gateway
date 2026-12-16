#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <string_view>

#include <fiber/common/mem/BufPool.h>
#include <fiber/http/HttpHeaders.h>

#include "observability/AiServerCatRequest.h"

namespace {

using fiber::ai_server::W3cTraceContext;

const fiber::cat::MessageTraceContext kCompleteContext{
        .message_id = "child-id",
        .root_message_id = "root-id",
        .parent_message_id = "current-id",
};

// W3C Trace Context recommendation example: version 00, 32-hex trace-id, 16-hex parent-id, sampled.
constexpr std::string_view kSampleTraceParent = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";

TEST(AiServerCatRequestTest, MapsJavaCompatibleInboundHeaders) {
    fiber::mem::BufPool pool;
    fiber::http::HttpHeaders headers(pool);
    ASSERT_NE(headers.set("Hi-Trace-Id", "root-id"), nullptr);
    ASSERT_NE(headers.set("hi-span-id-parent", "parent-id"), nullptr);
    ASSERT_NE(headers.set("HI-SPAN-ID", "span-id"), nullptr);

    const fiber::cat::MessageTraceContext context = fiber::ai_server::read_cat_trace_context(headers);

    EXPECT_EQ(context.root_message_id, "root-id");
    EXPECT_EQ(context.parent_message_id, "parent-id");
    EXPECT_EQ(context.message_id, "span-id");
}

TEST(AiServerCatRequestTest, InjectsCompleteOutboundContextAndTraceState) {
    fiber::mem::BufPool pool;
    fiber::http::HttpHeaders headers(pool);

    EXPECT_TRUE(fiber::ai_server::inject_cat_headers(headers, &kCompleteContext, {.trace_state = "tenant=blue"}));
    EXPECT_EQ(headers.get("hi-trace-id"), "root-id");
    EXPECT_EQ(headers.get("hi-span-id-parent"), "current-id");
    EXPECT_EQ(headers.get("hi-span-id"), "child-id");
    EXPECT_EQ(headers.get("tracestate"), "tenant=blue");
    EXPECT_FALSE(headers.contains("traceparent"));
}

TEST(AiServerCatRequestTest, RejectsIncompleteOutboundContextWithoutPartialHeaders) {
    const fiber::cat::MessageTraceContext context{
            .message_id = "local-id",
    };
    fiber::mem::BufPool pool;
    fiber::http::HttpHeaders headers(pool);

    EXPECT_FALSE(fiber::ai_server::inject_cat_headers(headers, &context, {.trace_parent = kSampleTraceParent}));
    EXPECT_FALSE(headers.contains("hi-trace-id"));
    EXPECT_FALSE(headers.contains("hi-span-id-parent"));
    EXPECT_FALSE(headers.contains("hi-span-id"));
    EXPECT_FALSE(headers.contains("traceparent"));
    EXPECT_FALSE(headers.contains("tracestate"));
}

TEST(AiServerCatRequestTest, DropsOversizedTraceStateWithoutDroppingCatIds) {
    fiber::mem::BufPool pool;
    fiber::http::HttpHeaders headers(pool);
    const std::string oversized(fiber::ai_server::kMaxAiServerTraceStateBytes + 1, 'x');

    EXPECT_TRUE(fiber::ai_server::inject_cat_headers(headers, &kCompleteContext, {.trace_state = oversized}));
    EXPECT_EQ(headers.get("hi-trace-id"), "root-id");
    EXPECT_EQ(headers.get("hi-span-id-parent"), "current-id");
    EXPECT_EQ(headers.get("hi-span-id"), "child-id");
    EXPECT_FALSE(headers.contains("tracestate"));
}

TEST(AiServerCatRequestTest, ForwardsVersion00TraceParentUnchangedNextToCatIds) {
    fiber::mem::BufPool pool;
    fiber::http::HttpHeaders headers(pool);

    EXPECT_TRUE(fiber::ai_server::inject_cat_headers(
            headers, &kCompleteContext, {.trace_parent = kSampleTraceParent, .trace_state = "tenant=blue"}));
    EXPECT_EQ(headers.get("traceparent"), kSampleTraceParent);
    EXPECT_EQ(headers.get("hi-trace-id"), "root-id");
    EXPECT_EQ(headers.get("hi-span-id"), "child-id");
    EXPECT_EQ(headers.get("tracestate"), "tenant=blue");
}

TEST(AiServerCatRequestTest, ForwardsUppercaseHexTraceParentWithoutNormalizing) {
    const std::string upper = "00-4BF92F3577B34DA6A3CE929D0E0E4736-00F067AA0BA902B7-01";
    fiber::mem::BufPool pool;
    fiber::http::HttpHeaders headers(pool);

    EXPECT_TRUE(fiber::ai_server::inject_cat_headers(headers, &kCompleteContext, {.trace_parent = upper}));
    EXPECT_EQ(headers.get("traceparent"), upper);
}

TEST(AiServerCatRequestTest, DropsTraceParentThatIsNotVersion00OrMalformed) {
    const std::string_view rejected[] = {
            // Wrong version.
            "01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
            "ff-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
            // Truncated trace-id and missing flags.
            "00-4bf92f3577b34da6a3ce929d0e0e473-00f067aa0ba902b7-01",
            "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7",
            // Non-hex characters in each field.
            "00-4bf92f3577b34da6a3ce929d0e0e473g-00f067aa0ba902b7-01",
            "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902bX-01",
            "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-0x",
            // Separator in the wrong place.
            "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b-701",
            // All-zero ids are invalid.
            "00-00000000000000000000000000000000-00f067aa0ba902b7-01",
            "00-4bf92f3577b34da6a3ce929d0e0e4736-0000000000000000-01",
    };
    for (const std::string_view value: rejected) {
        fiber::mem::BufPool pool;
        fiber::http::HttpHeaders headers(pool);

        EXPECT_TRUE(fiber::ai_server::inject_cat_headers(headers, &kCompleteContext, {.trace_parent = value})) << value;
        EXPECT_FALSE(headers.contains("traceparent")) << value;
        EXPECT_EQ(headers.get("hi-trace-id"), "root-id") << value;
        EXPECT_EQ(headers.get("hi-span-id"), "child-id") << value;
    }
}

TEST(AiServerCatRequestTest, DropsTraceParentWithoutCatContext) {
    fiber::mem::BufPool pool;
    fiber::http::HttpHeaders headers(pool);

    EXPECT_TRUE(fiber::ai_server::inject_cat_headers(headers, nullptr, {.trace_parent = kSampleTraceParent}));
    EXPECT_FALSE(headers.contains("traceparent"));
    EXPECT_FALSE(headers.contains("tracestate"));
}

TEST(AiServerCatRequestTest, CopiesW3cContextIntoDetachedPool) {
    char parent[56] = {};
    std::copy(kSampleTraceParent.begin(), kSampleTraceParent.end(), parent);
    const std::string state = "tenant=blue";
    const W3cTraceContext source{.trace_parent = std::string_view(parent, kSampleTraceParent.size()),
                                 .trace_state = state};
    fiber::mem::BufPool pool;

    auto copied = fiber::ai_server::copy_w3c_trace_context(source, pool);

    ASSERT_TRUE(copied.has_value());
    EXPECT_EQ(copied->trace_parent, kSampleTraceParent);
    EXPECT_EQ(copied->trace_state, "tenant=blue");
    EXPECT_NE(copied->trace_parent.data(), source.trace_parent.data());
    EXPECT_NE(copied->trace_state.data(), source.trace_state.data());

    // The copy owns its bytes: mutating the request-side storage must not leak into it.
    parent[3] = 'f';
    EXPECT_EQ(copied->trace_parent, kSampleTraceParent);

    fiber::http::HttpHeaders headers(pool);
    EXPECT_TRUE(fiber::ai_server::inject_cat_headers(headers, &kCompleteContext, *copied));
    EXPECT_EQ(headers.get("traceparent"), kSampleTraceParent);
    EXPECT_EQ(headers.get("tracestate"), "tenant=blue");
}

TEST(AiServerCatRequestTest, CopiesEmptyW3cContextWithoutAllocating) {
    fiber::mem::BufPool pool;

    auto copied = fiber::ai_server::copy_w3c_trace_context(W3cTraceContext{}, pool);

    ASSERT_TRUE(copied.has_value());
    EXPECT_TRUE(copied->trace_parent.empty());
    EXPECT_TRUE(copied->trace_state.empty());
}

TEST(AiServerCatRequestTest, CopiesTraceStateWithoutTraceParent) {
    fiber::mem::BufPool pool;

    auto copied = fiber::ai_server::copy_w3c_trace_context({.trace_state = "tenant=blue"}, pool);

    ASSERT_TRUE(copied.has_value());
    EXPECT_TRUE(copied->trace_parent.empty());
    EXPECT_EQ(copied->trace_state, "tenant=blue");
}

} // namespace
