#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "discovery/WeightedRendezvous.h"
#include "provider/ExecutionPlan.h"
#include "provider/ProviderEndpoint.h"
#include "provider/ProviderRuntime.h"
#include "routing/ModelAuthorization.h"
#include "routing/ProviderRouteKey.h"

namespace {

using namespace std::chrono_literals;
using fiber::ai_server::AuthorizedModel;
using fiber::ai_server::CompiledModelRoute;
using fiber::ai_server::ExecutionPlanErrorCode;
using fiber::ai_server::LlmConfigSnapshot;
using fiber::ai_server::LlmProjectSnapshot;
using fiber::ai_server::LlmRoutingData;
using fiber::ai_server::LlmWireProtocol;
using fiber::ai_server::ModelAuthorizationErrorCode;
using fiber::ai_server::ProjectProvider;
using fiber::ai_server::ProviderApiToken;
using fiber::ai_server::ProviderConfigSnapshot;
using fiber::ai_server::ProviderProtocol;
using fiber::ai_server::ProviderProtocolType;
using fiber::ai_server::ProviderRuntimeRegistry;
using fiber::ai_server::ProviderRuntimeState;
using fiber::mem::BufPool;

std::shared_ptr<const ProjectProvider> make_provider(std::string name, std::vector<ProviderProtocolType> protocol_types,
                                                     std::vector<std::string> token_names = {"default"},
                                                     bool service_ready = true) {
    auto config = std::make_shared<ProviderConfigSnapshot>();
    config->name = name;
    config->base_url = "https://" + name + ".example.test";
    for (const std::string &token_name: token_names) {
        config->api_tokens.push_back(ProviderApiToken{
                .name = token_name,
                .token = "secret-" + token_name,
        });
    }
    for (ProviderProtocolType type: protocol_types) {
        config->protocols.push_back(ProviderProtocol{
                .type = type,
                .path = type == ProviderProtocolType::AnthropicMessages ? "/v1/messages" : "/v1/chat/completions",
                .model = name + "-model",
        });
    }
    auto provider = std::make_shared<ProjectProvider>();
    provider->name = std::move(name);
    provider->config = std::move(config);
    if (!service_ready) {
        auto mutable_config = std::const_pointer_cast<ProviderConfigSnapshot>(provider->config);
        mutable_config->base_url = "service://empty";
        provider->service = std::make_shared<fiber::ai_server::WeightedRendezvous>();
    }
    return provider;
}

std::shared_ptr<const LlmProjectSnapshot> make_project(CompiledModelRoute route,
                                                       std::vector<std::shared_ptr<const ProjectProvider>> providers) {
    return std::make_shared<LlmProjectSnapshot>(fiber::ai_server::ConfigMetadata{}, 1, std::move(providers),
                                                std::vector<CompiledModelRoute>{std::move(route)});
}

fiber::ai_server::ProviderRouteKey route_key(std::string_view value) {
    fiber::ai_server::ProviderRouteKey result;
    const bool hashed = fiber::ai_server::digest_opaque_route_key("test-route-key", value, result.digest);
    EXPECT_TRUE(hashed);
    result.source = fiber::ai_server::PromptRouteKeySource::OpenAiSemanticAnchor;
    return result;
}

TEST(LlmRoutingTest, AuthorizesGroupMembersAndZhangwangBypass) {
    auto provider = make_provider("provider-a", {ProviderProtocolType::OpenAiChatCompletions});
    auto group = std::make_shared<fiber::ai_server::UserGroupSnapshot>();
    group->name = "staff";
    group->users = {"alice"};
    CompiledModelRoute route{
            .model_name = "chat.public",
            .providers = {provider},
            .allow_user_groups = {group},
    };
    LlmConfigSnapshot config{.project = make_project(std::move(route), {provider})};

    auto allowed = fiber::ai_server::authorize_model(config, "alice", "chat.public", nullptr);
    auto bypassed = fiber::ai_server::authorize_model(config, "zhangwang", "chat.public", nullptr);
    auto denied = fiber::ai_server::authorize_model(config, "mallory", "chat.public", nullptr);

    ASSERT_TRUE(allowed);
    EXPECT_EQ(allowed->model_name, "chat.public");
    ASSERT_TRUE(bypassed);
    EXPECT_EQ(bypassed->model_name, "chat.public");
    ASSERT_FALSE(denied);
    EXPECT_EQ(denied.error().code, ModelAuthorizationErrorCode::ModelNotAvailable);
}

TEST(LlmRoutingTest, ValidatesModelAndHidesMissingFromUnauthorized) {
    LlmConfigSnapshot unavailable;
    auto missing = fiber::ai_server::authorize_model(unavailable, "alice", "", nullptr);
    auto invalid = fiber::ai_server::authorize_model(unavailable, "alice", "../secret", nullptr);
    auto no_config = fiber::ai_server::authorize_model(unavailable, "alice", "chat", nullptr);

    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().code, ModelAuthorizationErrorCode::ModelRequired);
    ASSERT_FALSE(invalid);
    EXPECT_EQ(invalid.error().code, ModelAuthorizationErrorCode::InvalidModelName);
    ASSERT_FALSE(no_config);
    EXPECT_EQ(no_config.error().code, ModelAuthorizationErrorCode::ModelConfigUnavailable);
}

TEST(LlmRoutingTest, DirectKeysWinThenAffinityAndPrincipalModelFallback) {
    LlmRoutingData routing;
    ASSERT_TRUE(fiber::ai_server::digest_opaque_route_key("direct", "session-a", routing.direct_route_key.digest));
    routing.direct_route_key.source = fiber::ai_server::PromptRouteKeySource::AnthropicMetadataUserId;
    routing.direct_route_key.available = true;
    ASSERT_TRUE(fiber::ai_server::digest_opaque_route_key("affinity", "prompt-a", routing.prompt_affinity.digest));
    routing.prompt_affinity.source = fiber::ai_server::PromptRouteKeySource::AnthropicExplicitCacheAnchor;
    routing.prompt_affinity.available = true;

    auto direct =
            fiber::ai_server::build_provider_route_key(LlmWireProtocol::AnthropicMessages, "alice", "chat", routing);
    ASSERT_TRUE(direct);
    EXPECT_EQ(direct->source, fiber::ai_server::PromptRouteKeySource::AnthropicMetadataUserId);

    routing.direct_route_key.available = false;
    auto affinity =
            fiber::ai_server::build_provider_route_key(LlmWireProtocol::AnthropicMessages, "alice", "chat", routing);
    ASSERT_TRUE(affinity);
    EXPECT_EQ(affinity->source, fiber::ai_server::PromptRouteKeySource::AnthropicExplicitCacheAnchor);

    auto other_principal =
            fiber::ai_server::build_provider_route_key(LlmWireProtocol::AnthropicMessages, "bob", "chat", routing);
    ASSERT_TRUE(other_principal);
    EXPECT_NE(affinity->digest, other_principal->digest);

    routing.prompt_affinity.available = false;
    auto fallback =
            fiber::ai_server::build_provider_route_key(LlmWireProtocol::AnthropicMessages, "alice", "chat", routing);
    ASSERT_TRUE(fallback);
    EXPECT_EQ(fallback->source, fiber::ai_server::PromptRouteKeySource::PrincipalModelFallback);
}

TEST(LlmRoutingTest, ProviderRuntimeAppliesTokenTtlAndThreeFailureCircuit) {
    ProviderRuntimeState state;
    const ProviderRuntimeState::TimePoint now{100s};

    state.mark_token_unavailable("token-a", now, 30s);
    EXPECT_FALSE(state.token_available("token-a", now + 29s));
    EXPECT_TRUE(state.token_available("token-a", now + 30s));

    state.record_provider_failure(now);
    state.record_provider_failure(now);
    EXPECT_TRUE(state.available(now));
    state.record_provider_failure(now);
    EXPECT_FALSE(state.available(now + 29s));
    EXPECT_TRUE(state.available(now + 30s));
}

TEST(LlmRoutingTest, ResolvesSameProtocolAndExpandsTokensInStableOrder) {
    auto openai =
            make_provider("openai-a", {ProviderProtocolType::OpenAiChatCompletions}, {"first", "second", "third"});
    auto anthropic = make_provider("anthropic-a", {ProviderProtocolType::AnthropicMessages});
    CompiledModelRoute route{
            .model_name = "chat",
            .providers = {openai, anthropic},
    };
    ProviderRuntimeRegistry runtime;
    BufPool first_pool;
    BufPool second_pool;
    const AuthorizedModel model{.model_name = "chat", .route = &route};
    const ProviderRuntimeState::TimePoint now{100s};

    auto first = fiber::ai_server::resolve_execution_plan(model, LlmWireProtocol::OpenAiChatCompletions,
                                                          route_key("same-key"), runtime, now, first_pool);
    auto second = fiber::ai_server::resolve_execution_plan(model, LlmWireProtocol::OpenAiChatCompletions,
                                                           route_key("same-key"), runtime, now, second_pool);

    ASSERT_TRUE(first) << first.error().message;
    ASSERT_TRUE(second) << second.error().message;
    ASSERT_EQ(first->attempts.size(), 3u);
    ASSERT_EQ(second->attempts.size(), 3u);
    for (std::size_t i = 0; i < first->attempts.size(); ++i) {
        EXPECT_EQ(first->attempts[i].provider->name, "openai-a");
        ASSERT_NE(first->attempts[i].api_token, nullptr);
        ASSERT_NE(second->attempts[i].api_token, nullptr);
        EXPECT_EQ(first->attempts[i].api_token->name, second->attempts[i].api_token->name);
    }
}

TEST(LlmRoutingTest, EnforcesPrimaryProviderLimitButKeepsSelectedProviderTokens) {
    auto first = make_provider("provider-a", {ProviderProtocolType::OpenAiChatCompletions}, {"a", "b"});
    auto second = make_provider("provider-b", {ProviderProtocolType::OpenAiChatCompletions}, {"a", "b"});
    auto fallback = make_provider("provider-f", {ProviderProtocolType::OpenAiChatCompletions}, {});
    CompiledModelRoute route{
            .model_name = "chat",
            .providers = {first, second},
            .fallback_provider = fallback,
    };
    route.load_balance.max_primary_attempts = 1;
    ProviderRuntimeRegistry runtime;
    BufPool pool;

    auto plan = fiber::ai_server::resolve_execution_plan(AuthorizedModel{.model_name = "chat", .route = &route},
                                                         LlmWireProtocol::OpenAiChatCompletions, route_key("limit"),
                                                         runtime, ProviderRuntimeState::TimePoint{100s}, pool);

    ASSERT_TRUE(plan) << plan.error().message;
    ASSERT_EQ(plan->attempts.size(), 3u);
    EXPECT_EQ(plan->attempts[0].provider->name, plan->attempts[1].provider->name);
    EXPECT_FALSE(plan->attempts[0].fallback);
    EXPECT_TRUE(plan->attempts[2].fallback);
    EXPECT_EQ(plan->attempts[2].provider->name, "provider-f");
    EXPECT_EQ(plan->attempts[2].api_token, nullptr);
}

TEST(LlmRoutingTest, ReportsTokenProtocolAndServiceAvailabilityFailures) {
    const ProviderRuntimeState::TimePoint now{100s};
    ProviderRuntimeRegistry runtime;

    auto token_provider = make_provider("provider-token", {ProviderProtocolType::OpenAiChatCompletions}, {"only"});
    CompiledModelRoute token_route{.model_name = "chat", .providers = {token_provider}};
    runtime.state_for("provider-token").mark_token_unavailable("only", now, 1min);
    BufPool token_pool;
    auto token_error = fiber::ai_server::resolve_execution_plan(
            AuthorizedModel{.model_name = "chat", .route = &token_route}, LlmWireProtocol::OpenAiChatCompletions, {},
            runtime, now, token_pool);
    ASSERT_FALSE(token_error);
    EXPECT_EQ(token_error.error().code, ExecutionPlanErrorCode::ProviderTokenUnavailable);

    auto wrong_protocol = make_provider("anthropic", {ProviderProtocolType::AnthropicMessages});
    CompiledModelRoute protocol_route{.model_name = "chat", .providers = {wrong_protocol}};
    BufPool protocol_pool;
    auto protocol_error = fiber::ai_server::resolve_execution_plan(
            AuthorizedModel{.model_name = "chat", .route = &protocol_route}, LlmWireProtocol::OpenAiChatCompletions, {},
            runtime, now, protocol_pool);
    ASSERT_FALSE(protocol_error);
    EXPECT_EQ(protocol_error.error().code, ExecutionPlanErrorCode::ProviderProtocolUnsupported);

    auto empty_service = make_provider("service", {ProviderProtocolType::OpenAiChatCompletions}, {"token"}, false);
    CompiledModelRoute service_route{.model_name = "chat", .providers = {empty_service}};
    BufPool service_pool;
    auto service_error = fiber::ai_server::resolve_execution_plan(
            AuthorizedModel{.model_name = "chat", .route = &service_route}, LlmWireProtocol::OpenAiChatCompletions, {},
            runtime, now, service_pool);
    ASSERT_FALSE(service_error);
    EXPECT_EQ(service_error.error().code, ExecutionPlanErrorCode::ProviderConfigUnavailable);
}

TEST(LlmRoutingTest, ParsesProviderAddressAndServiceEndpointsStrictly) {
    auto https = fiber::ai_server::parse_provider_endpoint("https://[2001:db8::1]:8443/gateway");
    ASSERT_TRUE(https) << https.error().message;
    EXPECT_TRUE(https->tls());
    EXPECT_TRUE(https->host_is_ip);
    EXPECT_EQ(https->host, "2001:db8::1");
    EXPECT_EQ(https->port, 8443);
    EXPECT_EQ(https->base_path, "/gateway");

    auto service = fiber::ai_server::parse_provider_endpoint("service://llm.internal");
    ASSERT_TRUE(service) << service.error().message;
    EXPECT_TRUE(service->is_service());
    EXPECT_EQ(service->host, "llm.internal");

    EXPECT_FALSE(fiber::ai_server::parse_provider_endpoint("http://host:"));
    EXPECT_FALSE(fiber::ai_server::parse_provider_endpoint("https://user@host"));
    EXPECT_FALSE(fiber::ai_server::parse_provider_endpoint("http://bad host"));
    EXPECT_FALSE(fiber::ai_server::parse_provider_endpoint("service://name/path"));
}

TEST(LlmRoutingTest, IsolatesVipTokensAndFailsOverAcrossProvidersWithoutSharedFallback) {
    const ProviderRuntimeState::TimePoint now{100s};
    ProviderRuntimeRegistry runtime;

    auto primary = make_provider("provider-a", {ProviderProtocolType::OpenAiChatCompletions}, {"shared-1", "shared-2"});
    auto mutable_primary = std::const_pointer_cast<ProviderConfigSnapshot>(primary->config);
    mutable_primary->vip_keys.push_back(fiber::ai_server::ProviderVipKey{
            .authed_user = "alice",
            .api_tokens =
                    {
                            ProviderApiToken{.name = "vip-alice-1", .token = "secret-vip-1"},
                            ProviderApiToken{.name = "vip-alice-2", .token = "secret-vip-2"},
                    },
    });
    auto secondary = make_provider("provider-b", {ProviderProtocolType::OpenAiChatCompletions}, {"p2-shared"});

    // Single-provider route: VIP user only gets VIP keys; normal user only gets shared keys.
    CompiledModelRoute single_route{.model_name = "chat", .providers = {primary}};
    const AuthorizedModel single_model{.model_name = "chat", .route = &single_route};
    {
        BufPool pool;
        auto alice_plan = fiber::ai_server::resolve_execution_plan(single_model, LlmWireProtocol::OpenAiChatCompletions,
                                                                   route_key("k"), runtime, now, pool, "alice");
        ASSERT_TRUE(alice_plan) << alice_plan.error().message;
        ASSERT_EQ(alice_plan->attempts.size(), 2u);
        for (std::size_t i = 0; i < alice_plan->attempts.size(); ++i) {
            ASSERT_NE(alice_plan->attempts[i].api_token, nullptr);
            EXPECT_TRUE(alice_plan->attempts[i].vip_token);
            EXPECT_TRUE(alice_plan->attempts[i].api_token->name.starts_with("vip-alice-"));
        }
    }
    {
        BufPool pool;
        auto bob_plan = fiber::ai_server::resolve_execution_plan(single_model, LlmWireProtocol::OpenAiChatCompletions,
                                                                 route_key("k"), runtime, now, pool, "bob");
        ASSERT_TRUE(bob_plan) << bob_plan.error().message;
        ASSERT_EQ(bob_plan->attempts.size(), 2u);
        for (std::size_t i = 0; i < bob_plan->attempts.size(); ++i) {
            ASSERT_NE(bob_plan->attempts[i].api_token, nullptr);
            EXPECT_FALSE(bob_plan->attempts[i].vip_token);
            EXPECT_TRUE(bob_plan->attempts[i].api_token->name.starts_with("shared-"));
        }
    }

    // Cool down both VIP keys for alice: must NOT fall back to provider-a shared keys.
    runtime.state_for("provider-a").mark_token_unavailable("vip-alice-1", now, 1min);
    runtime.state_for("provider-a").mark_token_unavailable("vip-alice-2", now, 1min);
    {
        BufPool pool;
        auto alice_err = fiber::ai_server::resolve_execution_plan(single_model, LlmWireProtocol::OpenAiChatCompletions,
                                                                  route_key("k"), runtime, now, pool, "alice");
        ASSERT_FALSE(alice_err);
        EXPECT_EQ(alice_err.error().code, ExecutionPlanErrorCode::ProviderTokenUnavailable);
    }
    // Normal user is completely unaffected by alice's VIP cooldown.
    {
        BufPool pool;
        auto bob_plan = fiber::ai_server::resolve_execution_plan(single_model, LlmWireProtocol::OpenAiChatCompletions,
                                                                 route_key("k"), runtime, now, pool, "bob");
        ASSERT_TRUE(bob_plan) << bob_plan.error().message;
        ASSERT_EQ(bob_plan->attempts.size(), 2u);
    }

    // Multi-provider route: when provider-a VIP keys are unavailable, alice may fail over to provider-b.
    CompiledModelRoute multi_route{.model_name = "chat", .providers = {primary, secondary}};
    const AuthorizedModel multi_model{.model_name = "chat", .route = &multi_route};
    {
        BufPool pool;
        auto alice_failover = fiber::ai_server::resolve_execution_plan(
                multi_model, LlmWireProtocol::OpenAiChatCompletions, route_key("k"), runtime, now, pool, "alice");
        ASSERT_TRUE(alice_failover) << alice_failover.error().message;
        ASSERT_EQ(alice_failover->attempts.size(), 1u);
        EXPECT_EQ(alice_failover->attempts[0].provider->name, "provider-b");
        EXPECT_FALSE(alice_failover->attempts[0].vip_token);
        ASSERT_NE(alice_failover->attempts[0].api_token, nullptr);
        EXPECT_EQ(alice_failover->attempts[0].api_token->name, "p2-shared");
    }

    // Reconcile retains cooldown state for both shared and VIP tokens.
    runtime.state_for("provider-a").mark_token_unavailable("shared-1", now, 1min);
    runtime.state_for("provider-a").mark_token_unavailable("stale-token", now, 1min);
    auto project = make_project(single_route, {primary});
    runtime.reconcile(*project);
    EXPECT_FALSE(runtime.state_for("provider-a").token_available("vip-alice-1", now + 10s));
    EXPECT_FALSE(runtime.state_for("provider-a").token_available("shared-1", now + 10s));
    EXPECT_TRUE(runtime.state_for("provider-a").token_available("stale-token", now + 10s));
}

TEST(LlmRoutingTest, VipOnlyProviderRejectsNonVipUserInsteadOfSendingUnauthenticatedRequest) {
    const ProviderRuntimeState::TimePoint now{100s};
    ProviderRuntimeRegistry runtime;

    auto vip_only = make_provider("vip-only", {ProviderProtocolType::OpenAiChatCompletions}, {});
    auto mutable_config = std::const_pointer_cast<ProviderConfigSnapshot>(vip_only->config);
    mutable_config->vip_keys.push_back(fiber::ai_server::ProviderVipKey{
            .authed_user = "alice",
            .api_tokens = {ProviderApiToken{.name = "vip-only-1", .token = "secret-vip-only-1"}},
    });
    CompiledModelRoute route{.model_name = "chat", .providers = {vip_only}};
    const AuthorizedModel model{.model_name = "chat", .route = &route};

    {
        BufPool pool;
        auto alice_plan = fiber::ai_server::resolve_execution_plan(model, LlmWireProtocol::OpenAiChatCompletions,
                                                                   route_key("k"), runtime, now, pool, "alice");
        ASSERT_TRUE(alice_plan) << alice_plan.error().message;
        ASSERT_EQ(alice_plan->attempts.size(), 1u);
        ASSERT_NE(alice_plan->attempts[0].api_token, nullptr);
        EXPECT_TRUE(alice_plan->attempts[0].vip_token);
        EXPECT_EQ(alice_plan->attempts[0].api_token->name, "vip-only-1");
    }
    {
        BufPool pool;
        auto bob_err = fiber::ai_server::resolve_execution_plan(model, LlmWireProtocol::OpenAiChatCompletions,
                                                                route_key("k"), runtime, now, pool, "bob");
        ASSERT_FALSE(bob_err);
        EXPECT_EQ(bob_err.error().code, ExecutionPlanErrorCode::ProviderTokenUnavailable);
    }
}

} // namespace
