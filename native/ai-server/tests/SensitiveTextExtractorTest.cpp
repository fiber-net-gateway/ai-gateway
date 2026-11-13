#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <vector>

#include "sensitive/SensitiveTextExtractor.h"

namespace {

using fiber::ai_server::LlmWireProtocol;
using fiber::ai_server::SensitiveTextExtraction;

std::vector<std::string> extract_segments(LlmWireProtocol protocol, std::string_view body,
                                          std::size_t max_segments = 1024, std::size_t max_bytes = 1024 * 1024,
                                          std::size_t *total_bytes = nullptr, bool *tail_merged = nullptr,
                                          bool *ok = nullptr) {
    fiber::mem::BufPool pool;
    SensitiveTextExtraction out;
    const bool extracted =
            fiber::ai_server::extract_sensitive_texts(protocol, body, pool, max_segments, max_bytes, out);
    if (ok != nullptr) {
        *ok = extracted;
    }
    if (total_bytes != nullptr) {
        *total_bytes = out.total_bytes;
    }
    if (tail_merged != nullptr) {
        *tail_merged = out.tail_merged;
    }
    std::vector<std::string> segments;
    for (std::size_t i = 0; i < out.segment_count; ++i) {
        segments.emplace_back(out.segments[i].view());
    }
    return segments;
}

TEST(SensitiveTextExtractorTest, ExtractsChatMessageContents) {
    bool ok = false;
    std::size_t total = 0;
    const auto segments = extract_segments(LlmWireProtocol::OpenAiChatCompletions,
                                           R"({"model":"m","messages":[{"role":"system","content":"be brief"},)"
                                           R"({"role":"user","content":"hello"}],"temperature":0.5})",
                                           1024, 1024 * 1024, &total, nullptr, &ok);
    EXPECT_TRUE(ok);
    EXPECT_EQ(segments, (std::vector<std::string>{"be brief", "hello"}));
    EXPECT_EQ(total, 13u);
}

TEST(SensitiveTextExtractorTest, ExtractsChatMultimodalTextPartsOnly) {
    const auto segments = extract_segments(
            LlmWireProtocol::OpenAiChatCompletions,
            R"({"messages":[{"role":"user","content":[{"type":"text","text":"part one"},)"
            R"({"type":"image_url","image_url":{"url":"https://example.test/cat.png"}},)"
            R"({"type":"input_audio","input_audio":{"data":"AAAA"}},{"type":"text","text":"part two"}]}]})");
    EXPECT_EQ(segments, (std::vector<std::string>{"part one", "part two"}));
}

TEST(SensitiveTextExtractorTest, ExtractsAnthropicSystemAndMessages) {
    const auto segments =
            extract_segments(LlmWireProtocol::AnthropicMessages,
                             R"({"system":"sys text","max_tokens":8,"messages":[{"role":"user","content":"u1"},)"
                             R"({"role":"assistant","content":[{"type":"text","text":"a1"}]}]})");
    EXPECT_EQ(segments, (std::vector<std::string>{"sys text", "u1", "a1"}));
}

TEST(SensitiveTextExtractorTest, ExtractsAnthropicSystemBlocks) {
    const auto segments =
            extract_segments(LlmWireProtocol::AnthropicMessages,
                             R"({"system":[{"type":"text","text":"s1"},{"type":"text","text":"s2"}],"messages":[]})");
    EXPECT_EQ(segments, (std::vector<std::string>{"s1", "s2"}));
}

TEST(SensitiveTextExtractorTest, ExtractsResponsesInstructionsAndInputItems) {
    const auto segments = extract_segments(
            LlmWireProtocol::OpenAiResponses,
            R"({"instructions":"do things","input":[{"role":"user","content":[{"type":"input_text","text":"i1"}]},)"
            R"({"type":"function_call_output","output":"tool raw"},)"
            R"({"role":"assistant","content":[{"type":"output_text","text":"o1"}]}]})");
    EXPECT_EQ(segments, (std::vector<std::string>{"do things", "i1", "o1"}));
}

TEST(SensitiveTextExtractorTest, ExtractsResponsesStringInputElements) {
    const auto segments = extract_segments(LlmWireProtocol::OpenAiResponses, R"({"input":["plain","words"]})");
    EXPECT_EQ(segments, (std::vector<std::string>{"plain", "words"}));
}

TEST(SensitiveTextExtractorTest, ExtractsEmbeddingStringAndStringArrays) {
    const auto single = extract_segments(LlmWireProtocol::OpenAiEmbedding, R"({"input":"single"})");
    EXPECT_EQ(single, (std::vector<std::string>{"single"}));

    const auto multiple = extract_segments(LlmWireProtocol::OpenAiEmbedding, R"({"input":["e1","e2","e3"]})");
    EXPECT_EQ(multiple, (std::vector<std::string>{"e1", "e2", "e3"}));
}

TEST(SensitiveTextExtractorTest, EmbeddingTokenIdsYieldNoTextWithoutFailing) {
    bool ok = false;
    std::size_t total = 123;
    const auto segments = extract_segments(LlmWireProtocol::OpenAiEmbedding, R"({"input":[[1,2,3],[4,5]]})", 1024,
                                           1024 * 1024, &total, nullptr, &ok);
    EXPECT_TRUE(ok);
    EXPECT_TRUE(segments.empty());
    EXPECT_EQ(total, 0u);

    const auto mixed = extract_segments(LlmWireProtocol::OpenAiEmbedding, R"({"input":["a",[1,2],"b"]})");
    EXPECT_EQ(mixed, (std::vector<std::string>{"a", "b"}));
}

TEST(SensitiveTextExtractorTest, DecodesEscapedTextsIntoStableCopies) {
    bool ok = false;
    const auto segments = extract_segments(LlmWireProtocol::OpenAiChatCompletions,
                                           R"({"messages":[{"role":"user","content":"line1\nline2 \"quoted\" é"}]})",
                                           1024, 1024 * 1024, nullptr, nullptr, &ok);
    EXPECT_TRUE(ok);
    ASSERT_EQ(segments.size(), 1u);
    EXPECT_EQ(segments[0], "line1\nline2 \"quoted\" \xC3\xA9");
}

TEST(SensitiveTextExtractorTest, SkipsEmptyTextsAndCountsAllBytes) {
    bool ok = false;
    std::size_t total = 0;
    const auto segments = extract_segments(LlmWireProtocol::OpenAiChatCompletions,
                                           R"({"messages":[{"content":""},{"content":"x"},{"content":""}]})", 1024,
                                           1024 * 1024, &total, nullptr, &ok);
    EXPECT_TRUE(ok);
    EXPECT_EQ(segments, (std::vector<std::string>{"x"}));
    EXPECT_EQ(total, 1u);
}

TEST(SensitiveTextExtractorTest, MergesTailTextsIntoFinalSegmentAtTheCap) {
    bool ok = false;
    std::size_t total = 0;
    bool merged = false;
    // The final slot is always reserved for merging, so a cap of 3 places two
    // texts and merges everything after them.
    const auto segments =
            extract_segments(LlmWireProtocol::OpenAiChatCompletions,
                             R"({"messages":[{"content":"a"},{"content":"b"},{"content":"c"},{"content":"d"}]})", 3,
                             4096, &total, &merged, &ok);
    EXPECT_TRUE(ok);
    EXPECT_TRUE(merged);
    ASSERT_EQ(segments.size(), 3u);
    EXPECT_EQ(segments[0], "a");
    EXPECT_EQ(segments[1], "b");
    EXPECT_EQ(segments[2], "cd");
    EXPECT_EQ(total, 4u);
}

TEST(SensitiveTextExtractorTest, OversizeTailIsCountedSoTheCallerCanSkipSending) {
    bool ok = false;
    std::size_t total = 0;
    bool merged = false;
    // max_bytes=3 cannot hold the merged tail; total_bytes still counts every
    // text so the caller detects oversize and never sends a truncated request.
    const auto segments =
            extract_segments(LlmWireProtocol::OpenAiChatCompletions,
                             R"({"messages":[{"content":"aa"},{"content":"bb"},{"content":"cc"},{"content":"dd"}]})", 3,
                             3, &total, &merged, &ok);
    EXPECT_TRUE(ok);
    EXPECT_TRUE(merged);
    ASSERT_EQ(segments.size(), 3u);
    EXPECT_EQ(total, 8u);
    EXPECT_GT(total, 3u);
}

TEST(SensitiveTextExtractorTest, RejectsInvalidJsonAndEmptyBody) {
    bool ok = true;
    extract_segments(LlmWireProtocol::OpenAiChatCompletions, R"({"messages":[{"content":"a")", 1024, 1024 * 1024,
                     nullptr, nullptr, &ok);
    EXPECT_FALSE(ok);

    ok = false;
    const auto segments =
            extract_segments(LlmWireProtocol::OpenAiChatCompletions, "", 1024, 1024 * 1024, nullptr, nullptr, &ok);
    EXPECT_TRUE(ok);
    EXPECT_TRUE(segments.empty());
}

} // namespace
