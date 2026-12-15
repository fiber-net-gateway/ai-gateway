#include <gtest/gtest.h>

#include <string_view>

#include "config/LlmConfigCodec.h"

namespace {

using fiber::ai_server::LlmConfigErrorCode;
using fiber::ai_server::parse_bt1_key_config;
using fiber::ai_server::parse_models_config;
using fiber::ai_server::parse_provider_config;
using fiber::ai_server::parse_user_group_config;
using fiber::ai_server::ProviderProtocolType;

TEST(LlmConfigCodecTest, ParsesBt1EnvelopeAndDecodesSecrets) {
    constexpr std::string_view input = R"({
        "version": 7,
        "ignored": true,
        "data": {
            "clockSkewSec": 30,
            "keys": [
                {"kid": "key-b", "secret": "base64:c2VjcmV0"},
                {"kid": "key-a", "secret": "plain"}
            ]
        }
    })";

    auto result = parse_bt1_key_config(input, "bt1-md5");

    ASSERT_TRUE(result) << result.error().message;
    EXPECT_EQ(result->metadata.version, 7);
    EXPECT_EQ(result->metadata.md5, "bt1-md5");
    EXPECT_EQ(result->clock_skew_seconds, 30);
    ASSERT_EQ(result->keys.size(), 2u);
    EXPECT_EQ(result->keys[0].kid, "key-a");
    EXPECT_EQ(result->keys[0].secret, "plain");
    EXPECT_EQ(result->keys[1].kid, "key-b");
    EXPECT_EQ(result->keys[1].secret, "secret");
    ASSERT_NE(result->find_key("key-b"), nullptr);
    EXPECT_EQ(result->find_key("key-b")->secret, "secret");
}

TEST(LlmConfigCodecTest, RejectsDuplicateBt1KeysAndInvalidBase64) {
    auto duplicate = parse_bt1_key_config(
            R"({"data":{"keys":[{"kid":"same","secret":"one"},{"kid":"same","secret":"two"}]}})", "duplicate");
    ASSERT_FALSE(duplicate);
    EXPECT_EQ(duplicate.error().code, LlmConfigErrorCode::DuplicateValue);

    auto invalid = parse_bt1_key_config(R"({"data":{"keys":[{"kid":"key","secret":"base64:%%%"}]}})", "invalid");
    ASSERT_FALSE(invalid);
    EXPECT_EQ(invalid.error().field, "data.keys[0].secret");
}

TEST(LlmConfigCodecTest, ParsesProviderAliasesAndAllowsNoApiTokens) {
    constexpr std::string_view input = R"({
        "version": 3,
        "data": {
            "provider": "openai",
            "baseUrl": "https://api.example.test///",
            "apiTokens": [],
            "protocols": [{
                "type": "openai-chat-completions",
                "path": "/v1/chat/completions",
                "model": "gpt-test"
            }]
        }
    })";

    auto result = parse_provider_config(input, "provider-md5", "openai");

    ASSERT_TRUE(result) << result.error().message;
    EXPECT_EQ(result->base_url, "https://api.example.test");
    EXPECT_TRUE(result->api_tokens.empty());
    const auto *protocol = result->find_protocol(ProviderProtocolType::OpenAiChatCompletions);
    ASSERT_NE(protocol, nullptr);
    EXPECT_EQ(protocol->path, "/v1/chat/completions");
    EXPECT_EQ(protocol->model, "gpt-test");
}

TEST(LlmConfigCodecTest, ParsesModelsWithJavaDefaultsAndAliases) {
    constexpr std::string_view input = R"({
        "version": -2,
        "data": [{
            "modelName": "chat.main",
            "providers": ["openai"],
            "fallbackProvider": "backup",
            "allowUserGroups": ["staff", "staff"],
            "loadBalance": {
                "serviceInstancePolicy": " weighted-rendezvous-hash ",
                "prefixMaxBytes": 4096,
                "maxPrimaryAttempts": 2,
                "fallbackEnabled": false,
                "retryableStatus": [503, 429, 503]
            },
            "rateLimit": {
                "windowDurationMillis": 60000,
                "maxTokensPerWindow": 1000
            }
        }]
    })";

    auto result = parse_models_config(input, "models-md5");

    ASSERT_TRUE(result) << result.error().message;
    EXPECT_EQ(result->metadata.version, -2);
    ASSERT_EQ(result->models.size(), 1u);
    const auto &model = result->models[0];
    EXPECT_EQ(model.model_name, "chat.main");
    EXPECT_EQ(model.providers, std::vector<std::string>({"openai"}));
    ASSERT_TRUE(model.fallback_provider);
    EXPECT_EQ(*model.fallback_provider, "backup");
    EXPECT_EQ(model.allow_user_groups, std::vector<std::string>({"staff"}));
    EXPECT_EQ(model.load_balance.prefix_max_bytes, 4096);
    EXPECT_EQ(model.load_balance.max_primary_attempts, 2);
    EXPECT_FALSE(model.load_balance.fallback_enabled);
    EXPECT_EQ(model.load_balance.retryable_statuses, std::vector<std::int32_t>({429, 503}));
    ASSERT_TRUE(model.rate_limit);
    EXPECT_EQ(model.rate_limit->window_duration_millis, 60000);
    EXPECT_EQ(model.rate_limit->max_tokens_per_window, 1000);
}

TEST(LlmConfigCodecTest, ParsesSensitiveFilterModes) {
    using fiber::ai_server::SensitiveFilterMode;
    const auto parse = [](std::string_view extra) {
        std::string body = R"({"data":[{"model-name":"chat","providers":["openai"])";
        if (!extra.empty()) {
            body.push_back(',');
            body.append(extra);
        }
        body.append(R"(}]})");
        return parse_models_config(body, "models-md5");
    };

    auto absent = parse("");
    ASSERT_TRUE(absent) << absent.error().message;
    EXPECT_EQ(absent->models[0].sensitive_filter, SensitiveFilterMode::Disable);

    auto null_field = parse(R"("sensitive-filter":null)");
    ASSERT_TRUE(null_field) << null_field.error().message;
    EXPECT_EQ(null_field->models[0].sensitive_filter, SensitiveFilterMode::Disable);

    auto empty = parse(R"("sensitive-filter":"")");
    ASSERT_TRUE(empty) << empty.error().message;
    EXPECT_EQ(empty->models[0].sensitive_filter, SensitiveFilterMode::Disable);

    auto disable = parse(R"("sensitive-filter":"disable")");
    ASSERT_TRUE(disable) << disable.error().message;
    EXPECT_EQ(disable->models[0].sensitive_filter, SensitiveFilterMode::Disable);

    auto dry_run = parse(R"("sensitive-filter":"dry_run")");
    ASSERT_TRUE(dry_run) << dry_run.error().message;
    EXPECT_EQ(dry_run->models[0].sensitive_filter, SensitiveFilterMode::DryRun);

    auto block = parse(R"("sensitive-filter":"block")");
    ASSERT_TRUE(block) << block.error().message;
    EXPECT_EQ(block->models[0].sensitive_filter, SensitiveFilterMode::Block);

    auto camel_block = parse(R"("sensitiveFilter":"block")");
    ASSERT_TRUE(camel_block) << camel_block.error().message;
    EXPECT_EQ(camel_block->models[0].sensitive_filter, SensitiveFilterMode::Block);
}

TEST(LlmConfigCodecTest, RejectsInvalidSensitiveFilterValues) {
    auto wrong_type = parse_models_config(
            R"({"data":[{"model-name":"chat","providers":["openai"],"sensitive-filter":true}]})", "models-md5");
    ASSERT_FALSE(wrong_type);
    EXPECT_EQ(wrong_type.error().field, "data[0].sensitive-filter");

    auto unknown_mode = parse_models_config(
            R"({"data":[{"model-name":"chat","providers":["openai"],"sensitive-filter":"enforce"}]})", "models-md5");
    ASSERT_FALSE(unknown_mode);
    EXPECT_EQ(unknown_mode.error().field, "data[0].sensitive-filter");

    auto camel_unknown = parse_models_config(
            R"({"data":[{"model-name":"chat","providers":["openai"],"sensitiveFilter":"enforce"}]})", "models-md5");
    ASSERT_FALSE(camel_unknown);
    EXPECT_EQ(camel_unknown.error().field, "data[0].sensitive-filter");
}

TEST(LlmConfigCodecTest, ValidatesDynamicConfigNamesAndRelationships) {
    auto wrong_group = parse_user_group_config(R"({"data":{"name":"other","users":["alice"]}})", "group-md5", "staff");
    ASSERT_FALSE(wrong_group);
    EXPECT_EQ(wrong_group.error().field, "data.name");

    auto duplicate_fallback = parse_models_config(
            R"({"data":[{"model-name":"chat","providers":["openai"],"fallback-provider":"openai"}]})", "models-md5");
    ASSERT_FALSE(duplicate_fallback);
    EXPECT_EQ(duplicate_fallback.error().code, LlmConfigErrorCode::DuplicateValue);

    auto invalid_service_policy = parse_models_config(
            R"({"data":[{"model-name":"chat","providers":["openai"],"load-balance":{"service-instance-policy":"random"}}]})",
            "models-md5");
    ASSERT_FALSE(invalid_service_policy);
    EXPECT_EQ(invalid_service_policy.error().field, "data[0].load-balance.service-instance-policy");

    auto swrr = parse_models_config(
            R"({"data":[{"model-name":"chat","providers":["openai"],"load-balance":{"service-instance-policy":"smooth-weighted-round-robin"}}]})",
            "models-md5");
    ASSERT_FALSE(swrr);
    EXPECT_EQ(swrr.error().field, "data[0].load-balance.service-instance-policy");
}

TEST(LlmConfigCodecTest, ParsesAndValidatesModelConcurrencyLimit) {
    const std::string valid_json = R"({
        "version": 3,
        "data": [
            {
                "model-name": "m-kebab",
                "providers": ["openai"],
                "concurrency-limit": {
                    "max-concurrency-per-user": 8
                }
            },
            {
                "modelName": "m-camel",
                "providers": ["openai"],
                "concurrencyLimit": {
                    "maxConcurrencyPerUser": 4
                }
            },
            {
                "model-name": "m-none",
                "providers": ["openai"]
            }
        ]
    })";
    auto parsed = parse_models_config(valid_json, "models-md5");
    ASSERT_TRUE(parsed) << parsed.error().message;
    ASSERT_EQ(parsed->models.size(), 3u);
    ASSERT_TRUE(parsed->models[0].concurrency_limit.has_value());
    EXPECT_EQ(parsed->models[0].concurrency_limit->max_concurrency_per_user, 8u);
    ASSERT_TRUE(parsed->models[1].concurrency_limit.has_value());
    EXPECT_EQ(parsed->models[1].concurrency_limit->max_concurrency_per_user, 4u);
    EXPECT_FALSE(parsed->models[2].concurrency_limit.has_value());

    auto zero = parse_models_config(
            R"({"data":[{"model-name":"m","providers":["openai"],"concurrency-limit":{"max-concurrency-per-user":0}}]})",
            "models-md5");
    ASSERT_FALSE(zero);
    EXPECT_EQ(zero.error().field, "data[0].concurrency-limit.max-concurrency-per-user");

    auto negative = parse_models_config(
            R"({"data":[{"model-name":"m","providers":["openai"],"concurrency-limit":{"max-concurrency-per-user":-2}}]})",
            "models-md5");
    ASSERT_FALSE(negative);
    EXPECT_EQ(negative.error().field, "data[0].concurrency-limit.max-concurrency-per-user");

    auto missing = parse_models_config(R"({"data":[{"model-name":"m","providers":["openai"],"concurrency-limit":{}}]})",
                                       "models-md5");
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().field, "data[0].concurrency-limit.max-concurrency-per-user");
}

TEST(LlmConfigCodecTest, ParsesAndValidatesProviderVipKeys) {
    constexpr std::string_view input = R"({
        "version": 5,
        "data": {
            "provider": "openai",
            "baseurl": "https://api.example.test",
            "api-tokens": [
                {"name": "shared-1", "token": "sk-shared-1"}
            ],
            "vip-key": [
                {
                    "authed-user": "bob",
                    "api-tokens": [
                        {"name": "vip-bob-1", "token": "sk-shared-1"}
                    ]
                },
                {
                    "authedUser": "alice",
                    "apiTokens": [
                        {"name": "vip-alice-1", "token": "sk-vip-a1"},
                        {"name": "vip-alice-2", "token": "sk-vip-a2"}
                    ]
                }
            ],
            "protocol": [{
                "type": "openai-chat-completions",
                "path": "/v1/chat/completions",
                "model": "gpt-test"
            }]
        }
    })";

    auto parsed = parse_provider_config(input, "vip-md5", "openai");
    ASSERT_TRUE(parsed) << parsed.error().message;
    EXPECT_TRUE(parsed->has_any_tokens());
    ASSERT_EQ(parsed->api_tokens.size(), 1u);
    ASSERT_EQ(parsed->vip_keys.size(), 2u);
    EXPECT_EQ(parsed->vip_keys[0].authed_user, "alice");
    ASSERT_EQ(parsed->vip_keys[0].api_tokens.size(), 2u);
    EXPECT_EQ(parsed->vip_keys[1].authed_user, "bob");
    ASSERT_EQ(parsed->vip_keys[1].api_tokens.size(), 1u);

    const auto alice_pool = parsed->resolve_token_pool("alice");
    EXPECT_TRUE(alice_pool.is_vip);
    ASSERT_EQ(alice_pool.tokens.size(), 2u);
    EXPECT_EQ(alice_pool.tokens[0].name, "vip-alice-1");

    const auto other_pool = parsed->resolve_token_pool("charlie");
    EXPECT_FALSE(other_pool.is_vip);
    ASSERT_EQ(other_pool.tokens.size(), 1u);
    EXPECT_EQ(other_pool.tokens[0].name, "shared-1");

    // Alias vipKey + VIP-only provider (empty shared api-tokens)
    auto vip_only = parse_provider_config(
            R"({"data":{"provider":"openai","baseurl":"https://api.example.test","api-tokens":[],"vipKey":[{"authed-user":"alice","api-tokens":[{"name":"vip-1","token":"sk-1"}]}],"protocol":[{"type":"openai-chat-completions","path":"/v1/chat/completions","model":"gpt"}]}})",
            "vip-only-md5", "openai");
    ASSERT_TRUE(vip_only) << vip_only.error().message;
    EXPECT_TRUE(vip_only->has_any_tokens());
    EXPECT_TRUE(vip_only->api_tokens.empty());
    EXPECT_FALSE(vip_only->resolve_token_pool("bob").is_vip);
    EXPECT_TRUE(vip_only->resolve_token_pool("bob").tokens.empty());

    // Duplicate authed-user rejected
    auto dup_user = parse_provider_config(
            R"({"data":{"provider":"openai","baseurl":"https://api.example.test","vip-key":[{"authed-user":"alice","api-tokens":[{"name":"k1","token":"t1"}]},{"authed-user":"alice","api-tokens":[{"name":"k2","token":"t2"}]}],"protocol":[{"type":"openai-chat-completions","path":"/v1/chat/completions","model":"gpt"}]}})",
            "dup-user", "openai");
    ASSERT_FALSE(dup_user);
    EXPECT_EQ(dup_user.error().code, LlmConfigErrorCode::DuplicateValue);
    EXPECT_EQ(dup_user.error().field, "data.vip-key[1].authed-user");

    // Empty api-tokens under vip-key rejected
    auto empty_tokens = parse_provider_config(
            R"({"data":{"provider":"openai","baseurl":"https://api.example.test","vip-key":[{"authed-user":"alice","api-tokens":[]}],"protocol":[{"type":"openai-chat-completions","path":"/v1/chat/completions","model":"gpt"}]}})",
            "empty-tokens", "openai");
    ASSERT_FALSE(empty_tokens);
    EXPECT_EQ(empty_tokens.error().code, LlmConfigErrorCode::InvalidField);
    EXPECT_EQ(empty_tokens.error().field, "data.vip-key[0].api-tokens");

    // Cross-pool duplicate token name rejected
    auto dup_token_name = parse_provider_config(
            R"({"data":{"provider":"openai","baseurl":"https://api.example.test","api-tokens":[{"name":"shared-1","token":"t1"}],"vip-key":[{"authed-user":"alice","api-tokens":[{"name":"shared-1","token":"t2"}]}],"protocol":[{"type":"openai-chat-completions","path":"/v1/chat/completions","model":"gpt"}]}})",
            "dup-name", "openai");
    ASSERT_FALSE(dup_token_name);
    EXPECT_EQ(dup_token_name.error().code, LlmConfigErrorCode::DuplicateValue);
    EXPECT_EQ(dup_token_name.error().field, "data.vip-key[0].api-tokens[0].name");

    // Overlong authed-user rejected
    const std::string long_user(65, 'a');
    auto overlong = parse_provider_config(
            R"({"data":{"provider":"openai","baseurl":"https://api.example.test","vip-key":[{"authed-user":")" +
                    long_user +
                    R"(","api-tokens":[{"name":"k1","token":"t1"}]}],"protocol":[{"type":"openai-chat-completions","path":"/v1/chat/completions","model":"gpt"}]}})",
            "long-user", "openai");
    ASSERT_FALSE(overlong);
    EXPECT_EQ(overlong.error().code, LlmConfigErrorCode::InvalidField);
    EXPECT_EQ(overlong.error().field, "data.vip-key[0].authed-user");
}

} // namespace
