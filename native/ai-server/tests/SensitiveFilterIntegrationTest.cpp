#include "LlmProxyTestSupport.h"

namespace {

using fiber::ai_server::SensitiveFilterMode;

constexpr std::string_view kProviderBody =
        R"({"id":"ok","choices":[{"message":{"role":"assistant","content":"done"}}],"usage":{"prompt_tokens":2,"completion_tokens":3,"total_tokens":5}})";

constexpr std::string_view kHitVerdict =
        R"({"sensitive":true,"rule_version":"2026-11-01","hits":[{"index":0,"offset":5,"length":11,"labels":["phone"],"score":0.99},{"index":0,"offset":0,"length":4,"labels":["id_card"]}]})";

constexpr std::string_view kCleanVerdict = R"({"sensitive":false,"rule_version":"2026-11-01"})";

RawHttpResponse post_chat(FixtureHarness &fixture, std::string_view body, std::string_view target,
                          ClientCatHeaders cat_headers = {}) {
    return post_json(fixture.entry_port(), issue_token(), body, std::move(cat_headers), target);
}

TEST(SensitiveFilterIntegrationTest, DryRunHitForwardsAndRecordsLabelsWithoutCoordinates) {
    FixtureHarness fixture({MockReply{.body = std::string(kProviderBody)}}, false, false,
                           fiber::ai_server::kDefaultLlmAuditMaxRecordBytes, true, {}, false, true,
                           SensitiveFixtureOptions{
                                   .mode = SensitiveFilterMode::DryRun,
                                   .replies = {DetectorReply{.body = std::string(kHitVerdict)}},
                           });
    ASSERT_TRUE(fixture.valid());
    const std::string token = issue_token();
    ASSERT_FALSE(token.empty());

    const RawHttpResponse response =
            post_json(fixture.entry_port(), token,
                      R"({"model":"logical","stream":false,"messages":[{"role":"user","content":"call 13800138000"}]})",
                      ClientCatHeaders{.user_agent = "sensitive-client/1.0"});
    ASSERT_EQ(response.system_error, 0);
    EXPECT_EQ(response.status, 200);
    EXPECT_TRUE(response.complete);
    EXPECT_EQ(response.body, kProviderBody);
    EXPECT_EQ(fixture.observed().size(), 1u);

    ASSERT_TRUE(fixture.wait_for_detector_calls(1));
    const auto detector = fixture.observed_detector();
    ASSERT_EQ(detector.size(), 1u);
    EXPECT_EQ(detector[0].path, "/sensitive-app/api/v1/detect");
    EXPECT_EQ(detector[0].authorization, "Bearer detector-loopback-token");
    EXPECT_NE(detector[0].body.find(R"("texts":["call 13800138000"])"), std::string::npos);
    EXPECT_NE(detector[0].body.find(R"("user":"alice")"), std::string::npos);
    EXPECT_NE(detector[0].body.find(R"("user_agent":"sensitive-client/1.0")"), std::string::npos);
    EXPECT_NE(detector[0].body.find(R"("request_id":")"), std::string::npos);

    ASSERT_TRUE(fixture.wait_for_audit_records(1));
    const std::string audit = fixture.audit_contents();
    EXPECT_NE(audit.find(R"("sensitive_filter":{"mode":"dry_run","outcome":"allowed","hits":2,)"
                         R"("rule_version":"2026-11-01","labels":"phone,id_card"})"),
              std::string::npos);
    // Hit coordinates and replacement suggestions never reach the audit record.
    EXPECT_EQ(audit.find("offset"), std::string::npos);
    EXPECT_EQ(audit.find("replace"), std::string::npos);
    EXPECT_EQ(audit.find("score"), std::string::npos);

    // CAT: a successful detection still records which instance served it, and
    // never carries a failure event.
    EXPECT_TRUE(fixture.wait_for_cat_frame("endpoint=127.0.0.1:"));
    EXPECT_FALSE(fixture.cat_frame_contains("LLM.SensitiveError"));

    auto metrics = fixture.settlement_metrics();
    ASSERT_TRUE(metrics);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_total{protocol=\"openai\",mode=\"dry_run\","
                            "outcome=\"allowed\"} 1"),
              std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_model_total{model=\"logical\",mode=\"dry_run\","
                            "outcome=\"allowed\"} 1"),
              std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_endpoints 1"), std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_latency_seconds_count{protocol=\"openai\"} 1"),
              std::string::npos);
}

TEST(SensitiveFilterIntegrationTest, DetectorCallPropagatesCatTraceContext) {
    FixtureHarness fixture({MockReply{.body = std::string(kProviderBody)}}, false, false,
                           fiber::ai_server::kDefaultLlmAuditMaxRecordBytes, true, {}, false, true,
                           SensitiveFixtureOptions{
                                   .mode = SensitiveFilterMode::DryRun,
                                   .replies = {DetectorReply{.body = std::string(kCleanVerdict)}},
                           });
    ASSERT_TRUE(fixture.valid());
    const std::string token = issue_token();
    ASSERT_FALSE(token.empty());

    // Inbound CAT context must reach the detector as HI-TRACE-ID (inbound root),
    // HI-SPAN-ID-PARENT (inbound span) and a fresh HI-SPAN-ID per call, with the
    // W3C pair (traceparent, tracestate) passed through unchanged — the same
    // propagation contract as the rate-limit remotes. The provider call in this
    // fixture leaves CAT propagation off and is asserted separately.
    const std::string trace_parent = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
    const RawHttpResponse response =
            post_json(fixture.entry_port(), token,
                      R"({"model":"logical","stream":false,"messages":[{"role":"user","content":"hello"}]})",
                      ClientCatHeaders{
                              .trace_id = "detector-root",
                              .parent_span_id = "detector-parent",
                              .span_id = "detector-span",
                              .trace_state = "tenant=blue",
                              .trace_parent = trace_parent,
                      });
    ASSERT_EQ(response.system_error, 0);
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.trace_id, "detector-root");

    ASSERT_TRUE(fixture.wait_for_detector_calls(1));
    const auto detector = fixture.observed_detector();
    ASSERT_EQ(detector.size(), 1u);
    EXPECT_EQ(detector[0].trace_id, "detector-root");
    EXPECT_EQ(detector[0].parent_span_id, "detector-span");
    EXPECT_FALSE(detector[0].span_id.empty());
    EXPECT_NE(detector[0].span_id, "detector-span");
    EXPECT_EQ(detector[0].trace_state, "tenant=blue");
    EXPECT_EQ(detector[0].trace_parent, trace_parent);

    // The outbound call is linked to the LLM.Sensitive transaction by a
    // RemoteCall event carrying the propagated message id.
    EXPECT_TRUE(fixture.wait_for_cat_frame("LLM.Sensitive", "RemoteCall"));
}

TEST(SensitiveFilterIntegrationTest, PayloadEscapingCoversQuotesBackslashesControlsAndMultibyte) {
    FixtureHarness fixture({MockReply{.body = std::string(kProviderBody)}}, false, false,
                           fiber::ai_server::kDefaultLlmAuditMaxRecordBytes, false, {}, false, true,
                           SensitiveFixtureOptions{
                                   .mode = SensitiveFilterMode::DryRun,
                                   .replies = {DetectorReply{.body = std::string(kCleanVerdict)}},
                           });
    ASSERT_TRUE(fixture.valid());
    const std::string token = issue_token();
    ASSERT_FALSE(token.empty());

    // Word-aligned ASCII run, then every byte class that must stop the fast
    // path: quote, backslash, the five named controls, an unnamed control
    // (0x01), then multi-byte UTF-8 (3-byte CJK and 4-byte emoji) which must
    // pass through unescaped.
    const RawHttpResponse response =
            post_json(fixture.entry_port(), token,
                      R"({"model":"logical","stream":false,"messages":[{"role":"user",)"
                      R"("content":"abcdefghijklmnopqrstuvwxyz0123\"\\\t\b\f\r\u0001你好😀"}]})",
                      ClientCatHeaders{.user_agent = "sensitive-client/1.0"});
    ASSERT_EQ(response.system_error, 0);
    EXPECT_EQ(response.status, 200);

    ASSERT_TRUE(fixture.wait_for_detector_calls(1));
    const auto detector = fixture.observed_detector();
    ASSERT_EQ(detector.size(), 1u);
    std::string expected = "\"texts\":[\"abcdefghijklmnopqrstuvwxyz0123";
    expected += "\\\""; // quote escaped
    expected += "\\\\"; // backslash escaped
    expected += "\\t"; // tab escaped
    expected += "\\b"; // backspace escaped
    expected += "\\f"; // form feed escaped
    expected += "\\r"; // carriage return escaped
    expected += " "; // 0x01 sanitized to one space
    expected += "你好😀"; // multi-byte UTF-8 passes through raw
    expected += "\"]";
    EXPECT_NE(detector[0].body.find(expected), std::string::npos);
}

TEST(SensitiveFilterIntegrationTest, BlockHitReturns400ForEveryProtocolWithoutRateLimitOrProvider) {
    FixtureHarness fixture({}, false, false, fiber::ai_server::kDefaultLlmAuditMaxRecordBytes, false, {}, false, true,
                           SensitiveFixtureOptions{
                                   .mode = SensitiveFilterMode::Block,
                                   .replies = {DetectorReply{.body = std::string(kHitVerdict)},
                                               DetectorReply{.body = std::string(kHitVerdict)},
                                               DetectorReply{.body = std::string(kHitVerdict)},
                                               DetectorReply{.body = std::string(kHitVerdict)}},
                           });
    ASSERT_TRUE(fixture.valid());
    const std::string token = issue_token();
    ASSERT_FALSE(token.empty());

    struct Case {
        std::string_view target;
        std::string_view body;
        // The Anthropic error envelope carries type + message only (no code).
        std::string_view marker;
    };
    const Case cases[] = {
            {"/v1/chat/completions",
             R"({"model":"logical","stream":false,"messages":[{"content":"call 13800138000"}]})",
             "sensitive_information_detected"},
            {"/v1/messages",
             R"({"model":"logical","max_tokens":8,"messages":[{"role":"user","content":"call 13800138000"}]})",
             "request blocked by sensitive information filter"},
            {"/v1/responses", R"({"model":"logical","input":"call 13800138000"})", "sensitive_information_detected"},
            {"/v1/embeddings", R"({"model":"logical","input":"call 13800138000"})", "sensitive_information_detected"},
    };
    for (const Case &test_case: cases) {
        const RawHttpResponse response = post_chat(fixture, test_case.body, test_case.target);
        ASSERT_EQ(response.system_error, 0) << test_case.target;
        EXPECT_EQ(response.status, 400) << test_case.target;
        EXPECT_TRUE(response.complete) << test_case.target;
        EXPECT_NE(response.body.find(test_case.marker), std::string::npos) << test_case.target;
        EXPECT_NE(response.body.find("invalid_request_error"), std::string::npos) << test_case.target;
    }

    ASSERT_TRUE(fixture.wait_for_detector_calls(4));
    EXPECT_TRUE(fixture.observed().empty());
    // Blocked requests consume no distributed rate-limit ticket.
    EXPECT_TRUE(fixture.observed_rate_limits().empty());

    ASSERT_TRUE(fixture.wait_for_audit_records(4));
    const std::string audit = fixture.audit_contents();
    EXPECT_NE(audit.find(R"("mode":"block","outcome":"blocked","hits":2)"), std::string::npos);

    auto metrics = fixture.settlement_metrics();
    ASSERT_TRUE(metrics);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_total{protocol=\"openai\",mode=\"block\","
                            "outcome=\"blocked\"} 1"),
              std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_total{protocol=\"anthropic\",mode=\"block\","
                            "outcome=\"blocked\"} 1"),
              std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_total{protocol=\"openai-responses\",mode=\"block\","
                            "outcome=\"blocked\"} 1"),
              std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_total{protocol=\"openai-embedding\",mode=\"block\","
                            "outcome=\"blocked\"} 1"),
              std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_model_total{model=\"logical\",mode=\"block\","
                            "outcome=\"blocked\"} 4"),
              std::string::npos);
}

TEST(SensitiveFilterIntegrationTest, BlockModeForwardsCleanVerdicts) {
    FixtureHarness fixture({MockReply{.body = std::string(kProviderBody)}}, false, false,
                           fiber::ai_server::kDefaultLlmAuditMaxRecordBytes, false, {}, false, true,
                           SensitiveFixtureOptions{
                                   .mode = SensitiveFilterMode::Block,
                                   .replies = {DetectorReply{.body = std::string(kCleanVerdict)}},
                           });
    ASSERT_TRUE(fixture.valid());
    const std::string token = issue_token();
    ASSERT_FALSE(token.empty());

    const RawHttpResponse response = post_json(
            fixture.entry_port(), token, R"({"model":"logical","stream":false,"messages":[{"content":"hello"}]})");
    ASSERT_EQ(response.system_error, 0);
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(fixture.observed().size(), 1u);
    ASSERT_TRUE(fixture.wait_for_detector_calls(1));

    auto metrics = fixture.settlement_metrics();
    ASSERT_TRUE(metrics);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_total{protocol=\"openai\",mode=\"block\","
                            "outcome=\"allowed\"} 1"),
              std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_model_total{model=\"logical\",mode=\"block\","
                            "outcome=\"allowed\"} 1"),
              std::string::npos);
}

TEST(SensitiveFilterIntegrationTest, DetectorTimeoutFailsOpen) {
    FixtureHarness fixture({MockReply{.body = std::string(kProviderBody)}}, false, false,
                           fiber::ai_server::kDefaultLlmAuditMaxRecordBytes, true, {}, false, true,
                           SensitiveFixtureOptions{
                                   .mode = SensitiveFilterMode::Block,
                                   .replies = {DetectorReply{.body = std::string(kHitVerdict), .delay = 900ms}},
                                   .request_timeout = 150ms,
                           });
    ASSERT_TRUE(fixture.valid());
    const std::string token = issue_token();
    ASSERT_FALSE(token.empty());

    const RawHttpResponse response = post_json(fixture.entry_port(), token,
                                               R"({"model":"logical","stream":false,"messages":[{"content":"x"}]})");
    ASSERT_EQ(response.system_error, 0);
    // Fixed fail-open: even a block-mode model forwards when detection failed.
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(fixture.observed().size(), 1u);
    ASSERT_TRUE(fixture.wait_for_detector_calls(1));

    ASSERT_TRUE(fixture.wait_for_audit_records(1));
    const std::string audit = fixture.audit_contents();
    EXPECT_NE(audit.find(R"("mode":"block","outcome":"error","hits":0,"rule_version":null,"labels":null)"),
              std::string::npos);

    // CAT: one LLM.SensitiveError event inside the sensitive transaction names
    // the failed stage (read_header timeout) and the detector instance used.
    EXPECT_TRUE(fixture.wait_for_cat_frame(cat_nt1_type_and_name("LLM.SensitiveError", "read_header")));
    EXPECT_TRUE(fixture.cat_frame_contains("io_error=timed_out"));
    EXPECT_TRUE(fixture.cat_frame_contains("endpoint=127.0.0.1:"));

    auto metrics = fixture.settlement_metrics();
    ASSERT_TRUE(metrics);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_total{protocol=\"openai\",mode=\"block\","
                            "outcome=\"error\"} 1"),
              std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_model_total{model=\"logical\",mode=\"block\","
                            "outcome=\"error\"} 1"),
              std::string::npos);
}

TEST(SensitiveFilterIntegrationTest, DetectorBadVerdictAndHttpErrorFailOpen) {
    FixtureHarness fixture(
            {MockReply{.body = std::string(kProviderBody)}, MockReply{.body = std::string(kProviderBody)}}, false,
            false, fiber::ai_server::kDefaultLlmAuditMaxRecordBytes, true, {}, false, true,
            SensitiveFixtureOptions{
                    .mode = SensitiveFilterMode::DryRun,
                    .replies = {DetectorReply{.status = 200, .body = "not json"},
                                DetectorReply{.status = 500, .body = R"({"error":"internal"})"}},
            });
    ASSERT_TRUE(fixture.valid());
    const std::string token = issue_token();
    ASSERT_FALSE(token.empty());
    constexpr std::string_view request = R"({"model":"logical","stream":false,"messages":[{"content":"x"}]})";

    const RawHttpResponse invalid = post_json(fixture.entry_port(), token, request);
    ASSERT_EQ(invalid.system_error, 0);
    EXPECT_EQ(invalid.status, 200);
    const RawHttpResponse server_error = post_json(fixture.entry_port(), token, request);
    ASSERT_EQ(server_error.system_error, 0);
    EXPECT_EQ(server_error.status, 200);
    EXPECT_EQ(fixture.observed().size(), 2u);
    ASSERT_TRUE(fixture.wait_for_detector_calls(2));

    auto metrics = fixture.settlement_metrics();
    ASSERT_TRUE(metrics);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_total{protocol=\"openai\",mode=\"dry_run\","
                            "outcome=\"error\"} 2"),
              std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_model_total{model=\"logical\",mode=\"dry_run\","
                            "outcome=\"error\"} 2"),
              std::string::npos);

    // CAT: the malformed 200 body fails at parse, the 500 at status, each with
    // its own LLM.SensitiveError event naming the stage.
    EXPECT_TRUE(fixture.wait_for_cat_frame(cat_nt1_type_and_name("LLM.SensitiveError", "parse")));
    EXPECT_TRUE(fixture.wait_for_cat_frame(cat_nt1_type_and_name("LLM.SensitiveError", "status")));
    EXPECT_TRUE(fixture.cat_frame_contains("status=500"));
}

TEST(SensitiveFilterIntegrationTest, MissingEndpointsForwardWithoutCalling) {
    FixtureHarness fixture({MockReply{.body = std::string(kProviderBody)}}, false, false,
                           fiber::ai_server::kDefaultLlmAuditMaxRecordBytes, true, {}, false, true,
                           SensitiveFixtureOptions{
                                   .mode = SensitiveFilterMode::Block,
                                   .register_endpoints = false,
                           });
    ASSERT_TRUE(fixture.valid());
    const std::string token = issue_token();
    ASSERT_FALSE(token.empty());

    const RawHttpResponse response = post_json(fixture.entry_port(), token,
                                               R"({"model":"logical","stream":false,"messages":[{"content":"x"}]})");
    ASSERT_EQ(response.system_error, 0);
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(fixture.observed().size(), 1u);
    EXPECT_TRUE(fixture.observed_detector().empty());

    auto metrics = fixture.settlement_metrics();
    ASSERT_TRUE(metrics);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_total{protocol=\"openai\",mode=\"block\","
                            "outcome=\"no_endpoint\"} 1"),
              std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_model_total{model=\"logical\",mode=\"block\","
                            "outcome=\"no_endpoint\"} 1"),
              std::string::npos);

    // CAT: the failure event names the no_endpoint stage and carries no
    // instance endpoint (none was ever selected).
    EXPECT_TRUE(fixture.wait_for_cat_frame(cat_nt1_type_and_name("LLM.SensitiveError", "no_endpoint")));
    EXPECT_FALSE(fixture.cat_frame_contains("endpoint="));
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_endpoints 0"), std::string::npos);
}

TEST(SensitiveFilterIntegrationTest, OversizeTextsSkipDetectionEntirely) {
    FixtureHarness fixture({MockReply{.body = std::string(kProviderBody)}}, false, false,
                           fiber::ai_server::kDefaultLlmAuditMaxRecordBytes, false, {}, false, true,
                           SensitiveFixtureOptions{
                                   .mode = SensitiveFilterMode::Block,
                                   .replies = {DetectorReply{.body = std::string(kHitVerdict)}},
                                   .max_text_bytes = 16,
                           });
    ASSERT_TRUE(fixture.valid());
    const std::string token = issue_token();
    ASSERT_FALSE(token.empty());

    const RawHttpResponse response = post_json(
            fixture.entry_port(), token,
            R"({"model":"logical","stream":false,"messages":[{"content":"this text is far larger than the cap"}]})");
    ASSERT_EQ(response.system_error, 0);
    // Never truncate: oversize requests are not sent, so nothing can block.
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(fixture.observed().size(), 1u);
    EXPECT_TRUE(fixture.observed_detector().empty());

    auto metrics = fixture.settlement_metrics();
    ASSERT_TRUE(metrics);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_total{protocol=\"openai\",mode=\"block\","
                            "outcome=\"oversize\"} 1"),
              std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_model_total{model=\"logical\",mode=\"block\","
                            "outcome=\"oversize\"} 1"),
              std::string::npos);
}

TEST(SensitiveFilterIntegrationTest, ConsecutiveFailuresEjectEndpointThenNoEndpoint) {
    FixtureHarness fixture(
            {MockReply{.body = std::string(kProviderBody)}, MockReply{.body = std::string(kProviderBody)},
             MockReply{.body = std::string(kProviderBody)}, MockReply{.body = std::string(kProviderBody)}},
            false, false, fiber::ai_server::kDefaultLlmAuditMaxRecordBytes, false, {}, false, true,
            SensitiveFixtureOptions{
                    .mode = SensitiveFilterMode::DryRun,
                    // Three transport failures eject the single endpoint; the
                    // fourth request then finds no endpoint (fail-open).
                    .replies = {DetectorReply{.abort = true}, DetectorReply{.abort = true},
                                DetectorReply{.abort = true}, DetectorReply{.body = std::string(kCleanVerdict)}},
            });
    ASSERT_TRUE(fixture.valid());
    const std::string token = issue_token();
    ASSERT_FALSE(token.empty());
    constexpr std::string_view request = R"({"model":"logical","stream":false,"messages":[{"content":"x"}]})";

    for (std::size_t i = 0; i < 4; ++i) {
        const RawHttpResponse response = post_json(fixture.entry_port(), token, request);
        ASSERT_EQ(response.system_error, 0) << i;
        EXPECT_EQ(response.status, 200) << i;
    }
    EXPECT_EQ(fixture.observed().size(), 4u);
    // Only the first three requests reached the detector before ejection.
    ASSERT_TRUE(fixture.wait_for_detector_calls(3));
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(fixture.observed_detector().size(), 3u);

    auto metrics = fixture.settlement_metrics();
    ASSERT_TRUE(metrics);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_total{protocol=\"openai\",mode=\"dry_run\","
                            "outcome=\"error\"} 3"),
              std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_model_total{model=\"logical\",mode=\"dry_run\","
                            "outcome=\"error\"} 3"),
              std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_total{protocol=\"openai\",mode=\"dry_run\","
                            "outcome=\"no_endpoint\"} 1"),
              std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_model_total{model=\"logical\",mode=\"dry_run\","
                            "outcome=\"no_endpoint\"} 1"),
              std::string::npos);
}

TEST(SensitiveFilterIntegrationTest, EmptyExtractionSkipsDetectionAndCountsAllowed) {
    FixtureHarness fixture({MockReply{.body = std::string(kProviderBody)}}, false, false,
                           fiber::ai_server::kDefaultLlmAuditMaxRecordBytes, false, {}, false, true,
                           SensitiveFixtureOptions{
                                   .mode = SensitiveFilterMode::DryRun,
                                   .replies = {DetectorReply{.body = std::string(kHitVerdict)}},
                           });
    ASSERT_TRUE(fixture.valid());
    const std::string token = issue_token();
    ASSERT_FALSE(token.empty());

    const RawHttpResponse response =
            post_json(fixture.entry_port(), token, R"({"model":"logical","stream":false,"messages":[]})");
    ASSERT_EQ(response.system_error, 0);
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(fixture.observed().size(), 1u);
    // No prompt text at all: no detection call is made.
    EXPECT_TRUE(fixture.observed_detector().empty());

    auto metrics = fixture.settlement_metrics();
    ASSERT_TRUE(metrics);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_total{protocol=\"openai\",mode=\"dry_run\","
                            "outcome=\"allowed\"} 1"),
              std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_model_total{model=\"logical\",mode=\"dry_run\","
                            "outcome=\"allowed\"} 1"),
              std::string::npos);
    EXPECT_NE(metrics->find("ai_server_sensitive_filter_latency_seconds_count{protocol=\"openai\"} 0"),
              std::string::npos);
}

} // namespace
