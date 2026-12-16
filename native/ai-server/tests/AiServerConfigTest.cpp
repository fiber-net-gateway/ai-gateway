#include <gtest/gtest.h>

#include <chrono>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

#include <fiber/event/EventLoop.h>
#include <fiber/event/EventLoopGroup.h>

#include "AiServerConfig.h"
#include "AiServerRuntime.h"

namespace {

using fiber::ai_server::AiServerConfig;
using fiber::ai_server::AiServerConfigErrorCode;

std::expected<fiber::net::LocalIpv4Selection, fiber::net::LocalIpv4Error> detect_test_local_ipv4() noexcept {
    return fiber::net::LocalIpv4Selection{
            .address = fiber::net::IpAddress::v4({10, 20, 30, 40}),
            .interface_index = 7,
    };
}

std::expected<fiber::net::LocalIpv4Selection, fiber::net::LocalIpv4Error> fail_test_local_ipv4() noexcept {
    return std::unexpected(fiber::net::LocalIpv4Error{
            .code = fiber::net::LocalIpv4ErrorCode::NotFound,
    });
}

TEST(AiServerConfigTest, LoadsHttpAndNacosSettings) {
    constexpr std::string_view input = R"(
# ai-server process configuration
export AI_SERVER_LISTEN_ADDRESS=127.0.0.1
AI_SERVER_LISTEN_PORT=18080
AI_SERVER_ADVERTISE_ADDRESS=127.0.0.2
AI_SERVER_SERVICE_NAME=custom-ai-server
AI_SERVER_SERVICE_GROUP=AI_GROUP
AI_SERVER_ZONE=daily1
AI_SERVER_CLUSTER=gray
NACOS_SERVER_ADDRESSES=127.0.0.1, [2001:db8::1], 127.0.0.1
NACOS_HTTP_PORT=18848
NACOS_GRPC_PORT=19848
NACOS_NAMESPACE_ID='llm-dev'
NACOS_TENANT=tenant-a
NACOS_USERNAME=nacos
NACOS_PASSWORD="pa\"ss"
NACOS_CLIENT_VERSION=fiber-ai-server/1.0 # inline comment
CAT_APP_KEY=ploto-ai-server
CAT_HOSTNAME=ai-host-1
CAT_IP=127.0.0.3
CAT_ROUTER_ADDRESSES=127.0.0.10:8080,[2001:db8::10]:8081
CAT_COLLECTOR_ADDRESSES=127.0.0.11:2280
CAT_PROVIDER_TRACE_HEADERS=on
AI_SERVER_LOG_CONFIG_PATH=/tmp/custom-ai-server.logging.json
AI_SERVER_INITIAL_CONFIG_TIMEOUT_MS=15000
AI_SERVER_POOL_MAX_IDLE_PER_GROUP=32
AI_SERVER_POOL_MAX_IDLE_TOTAL=512
AI_SERVER_POOL_IDLE_TIMEOUT_MS=45000
AI_SERVER_INSTANCE_ID=ai-server:gray-1
AUDIT_INGEST_TOKEN=0123456789abcdef0123456789abcdef
AUDIT_HTTP_QUEUE_CAPACITY_BYTES=1048576
AUDIT_HTTP_BATCH_SIZE=50
AUDIT_HTTP_BATCH_MAX_BYTES=524288
AUDIT_HTTP_FLUSH_INTERVAL_MS=500
AUDIT_HTTP_CONNECT_TIMEOUT_MS=1500
AUDIT_HTTP_REQUEST_TIMEOUT_MS=7500
)";

    auto result = AiServerConfig::load_from_string(input);

    ASSERT_TRUE(result) << result.error().detail;
    EXPECT_EQ(result->listen_address().to_string(), "127.0.0.1:18080");
    EXPECT_EQ(result->advertise_address().to_string(), "127.0.0.2");
    EXPECT_FALSE(result->detected_local_ipv4());
    EXPECT_EQ(result->service_name(), "custom-ai-server");
    EXPECT_EQ(result->service_group(), "AI_GROUP");
    EXPECT_EQ(result->zone(), "daily1");
    EXPECT_EQ(result->cluster(), "gray");
    EXPECT_EQ(result->nacos_cluster(), "daily1-gray");
    const auto &nacos = result->nacos_config();
    ASSERT_EQ(nacos.server_hosts().size(), 2u);
    EXPECT_EQ(nacos.server_hosts()[0].value(), "127.0.0.1");
    EXPECT_EQ(nacos.server_hosts()[1].value(), "2001:db8::1");
    EXPECT_FALSE(nacos.has_hostname_server());
    EXPECT_EQ(nacos.http_port(), 18848);
    EXPECT_EQ(nacos.grpc_port(), 19848);
    EXPECT_EQ(nacos.namespace_id(), "llm-dev");
    EXPECT_EQ(nacos.tenant(), "tenant-a");
    EXPECT_EQ(nacos.username(), "nacos");
    EXPECT_EQ(nacos.password(), "pa\"ss");
    EXPECT_EQ(nacos.client_version(), "fiber-ai-server/1.0");
    EXPECT_EQ(result->initial_config_timeout(), std::chrono::milliseconds(15000));
    ASSERT_TRUE(result->cat_config());
    EXPECT_EQ(result->cat_config()->app_key(), "ploto-ai-server");
    EXPECT_EQ(result->cat_config()->hostname(), "ai-host-1");
    EXPECT_EQ(result->cat_config()->ip(), "127.0.0.3");
    ASSERT_EQ(result->cat_config()->routers().size(), 2u);
    EXPECT_EQ(result->cat_config()->routers()[1].host, "2001:db8::10");
    ASSERT_EQ(result->cat_config()->bootstrap_collectors().size(), 1u);
    EXPECT_EQ(result->cat_config()->bootstrap_collectors()[0].to_string(), "127.0.0.11:2280");
    EXPECT_TRUE(result->cat_provider_trace_headers());
    EXPECT_EQ(result->logging_config_path(), "/tmp/custom-ai-server.logging.json");
    EXPECT_EQ(result->provider_pool().max_idle_per_group, 32u);
    EXPECT_EQ(result->provider_pool().max_idle_total, 512u);
    EXPECT_EQ(result->provider_pool().idle_timeout, std::chrono::milliseconds(45000));
#if AI_SERVER_AUDIT_HTTP
    const auto &audit = result->audit_delivery_options();
    EXPECT_EQ(audit.instance_id, "ai-server:gray-1");
    EXPECT_EQ(audit.ingest_token, "0123456789abcdef0123456789abcdef");
    EXPECT_EQ(audit.queue_capacity_bytes, 1048576u);
    EXPECT_EQ(audit.batch_size, 50u);
    EXPECT_EQ(audit.batch_max_bytes, 524288u);
    EXPECT_EQ(audit.flush_interval, std::chrono::milliseconds(500));
    EXPECT_EQ(audit.connect_timeout, std::chrono::milliseconds(1500));
    EXPECT_EQ(audit.request_timeout, std::chrono::milliseconds(7500));
#endif
}

TEST(AiServerConfigTest, AppliesDefaultsForOptionalSettings) {
    auto result = AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                   "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n",
                                                   detect_test_local_ipv4);

    ASSERT_TRUE(result) << result.error().detail;
    EXPECT_EQ(result->listen_address().to_string(), "0.0.0.0:8080");
    EXPECT_EQ(result->nacos_config().http_port(), 8848);
    EXPECT_EQ(result->nacos_config().grpc_port(), 9848);
    EXPECT_EQ(result->nacos_config().namespace_id(), "public");
    EXPECT_TRUE(result->nacos_config().tenant().empty());
    EXPECT_TRUE(result->nacos_config().username().empty());
    EXPECT_TRUE(result->nacos_config().password().empty());
    EXPECT_EQ(result->initial_config_timeout(), std::chrono::milliseconds(60000));
    EXPECT_EQ(result->advertise_address().to_string(), "10.20.30.40");
    ASSERT_TRUE(result->detected_local_ipv4());
    EXPECT_EQ(result->detected_local_ipv4()->interface_index, 7u);
    EXPECT_EQ(result->service_name(), "fiber-ai-server");
    EXPECT_EQ(result->service_group(), "DEFAULT_GROUP");
    EXPECT_EQ(result->zone(), "daily1");
    EXPECT_EQ(result->cluster(), "dev");
    EXPECT_EQ(result->nacos_cluster(), "daily1-dev");
    EXPECT_FALSE(result->cat_config());
    EXPECT_FALSE(result->cat_provider_trace_headers());
    EXPECT_EQ(result->logging_config_path(), "ai-server.logging.json");
    EXPECT_EQ(result->provider_pool().max_idle_per_group, 100u);
    EXPECT_EQ(result->provider_pool().max_idle_total, 10000u);
    EXPECT_EQ(result->provider_pool().idle_timeout, std::chrono::milliseconds(30000));
#if AI_SERVER_AUDIT_HTTP
    EXPECT_EQ(result->audit_delivery_options().instance_id, "fiber-ai-server");
    EXPECT_TRUE(result->audit_delivery_options().ingest_token.empty());
#endif
}

TEST(AiServerConfigTest, ParsesProviderTraceHeaderToggleOnlyWithCat) {
    constexpr std::string_view base = "NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                      "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n";
    constexpr std::string_view cat = "CAT_APP_KEY=ploto-ai-server\n"
                                     "CAT_HOSTNAME=host-a\n"
                                     "CAT_ROUTER_ADDRESSES=127.0.0.10:8080\n";

    auto explicit_off =
            AiServerConfig::load_from_string(std::string(base) + std::string(cat) + "CAT_PROVIDER_TRACE_HEADERS=off\n");
    ASSERT_TRUE(explicit_off) << explicit_off.error().detail;
    ASSERT_TRUE(explicit_off->cat_config());
    EXPECT_FALSE(explicit_off->cat_provider_trace_headers());

    auto enabled =
            AiServerConfig::load_from_string(std::string(base) + std::string(cat) + "CAT_PROVIDER_TRACE_HEADERS=on\n");
    ASSERT_TRUE(enabled) << enabled.error().detail;
    ASSERT_TRUE(enabled->cat_config());
    EXPECT_TRUE(enabled->cat_provider_trace_headers());

    auto invalid = AiServerConfig::load_from_string(std::string(base) + std::string(cat) +
                                                    "CAT_PROVIDER_TRACE_HEADERS=true\n");
    ASSERT_FALSE(invalid);
    EXPECT_EQ(invalid.error().code, AiServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(invalid.error().key, "CAT_PROVIDER_TRACE_HEADERS");
    EXPECT_EQ(invalid.error().line, 6u);

    // The toggle never turns CAT on by itself: `on` without any CAT_* setting is a
    // relationship error reported on the toggle's line.
    auto without_cat = AiServerConfig::load_from_string(std::string(base) + "CAT_PROVIDER_TRACE_HEADERS=on\n");
    ASSERT_FALSE(without_cat);
    EXPECT_EQ(without_cat.error().code, AiServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(without_cat.error().key, "CAT_PROVIDER_TRACE_HEADERS");
    EXPECT_EQ(without_cat.error().line, 3u);
    EXPECT_FALSE(without_cat.error().detail.empty());

    // An empty CAT_* value is not a CAT setting either.
    auto empty_cat = AiServerConfig::load_from_string(std::string(base) + "CAT_APP_KEY=\n"
                                                                          "CAT_PROVIDER_TRACE_HEADERS=on\n");
    ASSERT_FALSE(empty_cat);
    EXPECT_EQ(empty_cat.error().code, AiServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(empty_cat.error().key, "CAT_PROVIDER_TRACE_HEADERS");
}

#if AI_SERVER_AUDIT_HTTP
TEST(AiServerConfigTest, RejectsInvalidAuditDeliverySettings) {
    auto short_token = AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                        "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n"
                                                        "AUDIT_INGEST_TOKEN=too-short\n");
    ASSERT_FALSE(short_token);
    EXPECT_EQ(short_token.error().code, AiServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(short_token.error().key, "AUDIT_INGEST_TOKEN");

    auto oversized_batch = AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                            "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n"
                                                            "AUDIT_HTTP_BATCH_SIZE=101\n");
    ASSERT_FALSE(oversized_batch);
    EXPECT_EQ(oversized_batch.error().code, AiServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(oversized_batch.error().key, "AUDIT_HTTP_BATCH_SIZE");
}
#endif

TEST(AiServerConfigTest, RejectsInvalidProviderPoolSettings) {
    const auto load = [](std::string_view pool_lines) {
        return AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n" +
                                                std::string(pool_lines));
    };

    auto oversized_per_group = load("AI_SERVER_POOL_MAX_IDLE_PER_GROUP=1000001\n");
    ASSERT_FALSE(oversized_per_group);
    EXPECT_EQ(oversized_per_group.error().code, AiServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(oversized_per_group.error().key, "AI_SERVER_POOL_MAX_IDLE_PER_GROUP");

    auto oversized_total = load("AI_SERVER_POOL_MAX_IDLE_TOTAL=10000001\n");
    ASSERT_FALSE(oversized_total);
    EXPECT_EQ(oversized_total.error().code, AiServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(oversized_total.error().key, "AI_SERVER_POOL_MAX_IDLE_TOTAL");

    auto zero_timeout = load("AI_SERVER_POOL_IDLE_TIMEOUT_MS=0\n");
    ASSERT_FALSE(zero_timeout);
    EXPECT_EQ(zero_timeout.error().code, AiServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(zero_timeout.error().key, "AI_SERVER_POOL_IDLE_TIMEOUT_MS");

    auto oversized_timeout = load("AI_SERVER_POOL_IDLE_TIMEOUT_MS=3600001\n");
    ASSERT_FALSE(oversized_timeout);
    EXPECT_EQ(oversized_timeout.error().code, AiServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(oversized_timeout.error().key, "AI_SERVER_POOL_IDLE_TIMEOUT_MS");

    // The per-group limit is reported because its line wins the tie against the
    // earlier total line, mirroring the Nacos cluster check.
    auto per_group_above_total = load("AI_SERVER_POOL_MAX_IDLE_TOTAL=100\n"
                                      "AI_SERVER_POOL_MAX_IDLE_PER_GROUP=200\n");
    ASSERT_FALSE(per_group_above_total);
    EXPECT_EQ(per_group_above_total.error().code, AiServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(per_group_above_total.error().key, "AI_SERVER_POOL_MAX_IDLE_PER_GROUP");
    EXPECT_EQ(per_group_above_total.error().line, 4u);

    auto disabled = load("AI_SERVER_POOL_MAX_IDLE_PER_GROUP=0\n"
                         "AI_SERVER_POOL_MAX_IDLE_TOTAL=0\n");
    ASSERT_TRUE(disabled) << disabled.error().detail;
    EXPECT_EQ(disabled->provider_pool().max_idle_per_group, 0u);
    EXPECT_EQ(disabled->provider_pool().max_idle_total, 0u);
}

TEST(AiServerConfigTest, UsesResolvedHostIpv4ForNacosAndCatDefaults) {
    auto result = AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                   "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n"
                                                   "CAT_APP_KEY=ploto-ai-server\n"
                                                   "CAT_HOSTNAME=host-a\n"
                                                   "CAT_ROUTER_ADDRESSES=127.0.0.10:8080\n",
                                                   detect_test_local_ipv4);

    ASSERT_TRUE(result) << result.error().detail;
    EXPECT_EQ(result->advertise_address().to_string(), "10.20.30.40");
    ASSERT_TRUE(result->cat_config());
    EXPECT_EQ(result->cat_config()->ip(), "10.20.30.40");
}

TEST(AiServerConfigTest, ConcreteListenAddressAvoidsInterfaceDetection) {
    auto result = AiServerConfig::load_from_string("AI_SERVER_LISTEN_ADDRESS=127.0.0.2\n"
                                                   "NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                   "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n"
                                                   "CAT_APP_KEY=ploto-ai-server\n"
                                                   "CAT_HOSTNAME=host-a\n"
                                                   "CAT_ROUTER_ADDRESSES=127.0.0.10:8080\n",
                                                   fail_test_local_ipv4);

    ASSERT_TRUE(result) << result.error().detail;
    EXPECT_EQ(result->advertise_address().to_string(), "127.0.0.2");
    EXPECT_FALSE(result->detected_local_ipv4());
    ASSERT_TRUE(result->cat_config());
    EXPECT_EQ(result->cat_config()->ip(), "127.0.0.2");
}

TEST(AiServerConfigTest, ReportsMissingUsableLocalIpv4) {
    auto result = AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                   "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n",
                                                   fail_test_local_ipv4);

    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, AiServerConfigErrorCode::LocalAddressUnavailable);
    EXPECT_EQ(result.error().key, "AI_SERVER_ADVERTISE_ADDRESS");
}

TEST(AiServerConfigTest, RequiresNacosServerAddresses) {
    auto result = AiServerConfig::load_from_string("AI_SERVER_LISTEN_PORT=8080\n"
                                                   "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n");

    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, AiServerConfigErrorCode::MissingRequiredKey);
    EXPECT_EQ(result.error().key, "NACOS_SERVER_ADDRESSES");
}

TEST(AiServerConfigTest, RequiresLoggingConfigPath) {
    auto result = AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n");

    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, AiServerConfigErrorCode::MissingRequiredKey);
    EXPECT_EQ(result.error().key, "AI_SERVER_LOG_CONFIG_PATH");
}

TEST(AiServerConfigTest, RejectsDuplicateAndUnknownKeys) {
    auto duplicate =
            AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\nNACOS_SERVER_ADDRESSES=127.0.0.2\n");
    ASSERT_FALSE(duplicate);
    EXPECT_EQ(duplicate.error().code, AiServerConfigErrorCode::DuplicateKey);
    EXPECT_EQ(duplicate.error().line, 2u);

    auto unknown = AiServerConfig::load_from_string("NACOS_SERVER_ADDRESS=127.0.0.1\n");
    ASSERT_FALSE(unknown);
    EXPECT_EQ(unknown.error().code, AiServerConfigErrorCode::UnknownKey);
    EXPECT_EQ(unknown.error().key, "NACOS_SERVER_ADDRESS");

    auto legacy_audit = AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                         "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n"
                                                         "AI_SERVER_AUDIT_LOG_PATH=ai-server-audit.ndjson\n");
    ASSERT_FALSE(legacy_audit);
    EXPECT_EQ(legacy_audit.error().code, AiServerConfigErrorCode::UnknownKey);
    EXPECT_EQ(legacy_audit.error().key, "AI_SERVER_AUDIT_LOG_PATH");
}

TEST(AiServerConfigTest, RejectsConfigurableNacosContextPath) {
    auto result = AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                   "NACOS_CONTEXT_PATH=/custom\n"
                                                   "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n");

    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, AiServerConfigErrorCode::UnknownKey);
    EXPECT_EQ(result.error().key, "NACOS_CONTEXT_PATH");
}

TEST(AiServerConfigTest, RejectsInvalidValuesAndPartialCredentials) {
    // Hostname NACOS servers are accepted since the shared DNS cache landed;
    // parsing proceeds to the next missing required key instead of failing.
    auto hostname = AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=nacos.internal\n");
    ASSERT_FALSE(hostname);
    EXPECT_EQ(hostname.error().code, AiServerConfigErrorCode::MissingRequiredKey);
    EXPECT_EQ(hostname.error().key, "AI_SERVER_LOG_CONFIG_PATH");

    auto invalid_hostname = AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=nacos..internal\n");
    ASSERT_FALSE(invalid_hostname);
    EXPECT_EQ(invalid_hostname.error().code, AiServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(invalid_hostname.error().key, "NACOS_SERVER_ADDRESSES");

    auto invalid_port =
            AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\nAI_SERVER_LISTEN_PORT=70000\n");
    ASSERT_FALSE(invalid_port);
    EXPECT_EQ(invalid_port.error().code, AiServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(invalid_port.error().line, 2u);

    auto partial_credentials = AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                                "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n"
                                                                "NACOS_USERNAME=nacos\n");
    ASSERT_FALSE(partial_credentials);
    EXPECT_EQ(partial_credentials.error().code, AiServerConfigErrorCode::InvalidNacosConfig);
    EXPECT_EQ(partial_credentials.error().key, "NACOS_PASSWORD");

    auto invalid_timeout = AiServerConfig::load_from_string(
            "NACOS_SERVER_ADDRESSES=127.0.0.1\nAI_SERVER_INITIAL_CONFIG_TIMEOUT_MS=-1\n");
    ASSERT_FALSE(invalid_timeout);
    EXPECT_EQ(invalid_timeout.error().code, AiServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(invalid_timeout.error().key, "AI_SERVER_INITIAL_CONFIG_TIMEOUT_MS");

    auto invalid_advertise = AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                              "AI_SERVER_ADVERTISE_ADDRESS=::1\n");
    ASSERT_FALSE(invalid_advertise);
    EXPECT_EQ(invalid_advertise.error().code, AiServerConfigErrorCode::InvalidValue);

    auto partial_cat = AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                        "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n"
                                                        "CAT_APP_KEY=ploto-ai-server\n"
                                                        "CAT_ROUTER_ADDRESSES=127.0.0.10:8080\n",
                                                        detect_test_local_ipv4);
    ASSERT_FALSE(partial_cat);
    EXPECT_EQ(partial_cat.error().code, AiServerConfigErrorCode::MissingRequiredKey);
    EXPECT_EQ(partial_cat.error().key, "CAT_HOSTNAME");

    auto invalid_cat_endpoint = AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                                 "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n"
                                                                 "CAT_APP_KEY=ploto-ai-server\n"
                                                                 "CAT_HOSTNAME=host-a\n"
                                                                 "CAT_IP=127.0.0.1\n"
                                                                 "CAT_ROUTER_ADDRESSES=localhost:8080\n");
    ASSERT_FALSE(invalid_cat_endpoint);
    EXPECT_EQ(invalid_cat_endpoint.error().code, AiServerConfigErrorCode::InvalidValue);
}

TEST(AiServerConfigTest, RejectsInvalidNacosClusterComponents) {
    auto empty_zone = AiServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                       "AI_SERVER_ZONE=\n"
                                                       "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n");
    ASSERT_FALSE(empty_zone);
    EXPECT_EQ(empty_zone.error().code, AiServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(empty_zone.error().key, "AI_SERVER_ZONE");

    const std::string oversized = "NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                  "AI_SERVER_ZONE=" +
                                  std::string(200, 'z') +
                                  "\n"
                                  "AI_SERVER_CLUSTER=" +
                                  std::string(100, 'c') +
                                  "\n"
                                  "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n";
    auto oversized_cluster = AiServerConfig::load_from_string(oversized);
    ASSERT_FALSE(oversized_cluster);
    EXPECT_EQ(oversized_cluster.error().code, AiServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(oversized_cluster.error().key, "AI_SERVER_CLUSTER");
}

TEST(AiServerConfigTest, ReportsMissingFiles) {
    auto result = AiServerConfig::load_from_file("/path/that/does/not/exist/ai-server.env");

    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, AiServerConfigErrorCode::OpenFailed);
}

TEST(AiServerConfigTest, LoadsExampleFile) {
    auto result = AiServerConfig::load_from_file(FIBER_AI_SERVER_TEST_ENV_PATH);

    ASSERT_TRUE(result) << result.error().detail;
    EXPECT_EQ(result->listen_address().to_string(), "0.0.0.0:8080");
    ASSERT_EQ(result->nacos_config().server_hosts().size(), 1u);
    EXPECT_EQ(result->nacos_config().server_hosts()[0].value(), "127.0.0.1");
    EXPECT_EQ(result->initial_config_timeout(), std::chrono::milliseconds(60000));
    EXPECT_EQ(result->provider_pool().max_idle_per_group, 100u);
    EXPECT_EQ(result->provider_pool().max_idle_total, 10000u);
    EXPECT_EQ(result->provider_pool().idle_timeout, std::chrono::milliseconds(30000));
    const auto expected_logging_path =
            (std::filesystem::path(FIBER_AI_SERVER_TEST_ENV_PATH).parent_path() / "ai-server.logging.json")
                    .lexically_normal();
    EXPECT_EQ(result->logging_config_path(), expected_logging_path.string());
}

TEST(AiServerRuntimeTest, CreateDoesNotBindListener) {
    const std::string config_text = "NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                    "AI_SERVER_INITIAL_CONFIG_TIMEOUT_MS=0\n"
                                    "AI_SERVER_LOG_CONFIG_PATH=ai-server.logging.json\n";
    auto config = AiServerConfig::load_from_string(config_text, detect_test_local_ipv4);
    ASSERT_TRUE(config);

    fiber::event::EventLoop accept_loop;
    fiber::event::EventLoop nacos_loop;
    fiber::event::EventLoop cat_loop;
    fiber::event::EventLoopGroup workers(1);
    auto runtime = fiber::ai_server::AiServerRuntime::create(accept_loop, nacos_loop, cat_loop, workers, *config,
                                                             128 * 1024 * 1024, fiber::log::kInvalidAppenderId);

    ASSERT_TRUE(runtime);
    EXPECT_EQ((*runtime)->state(), fiber::ai_server::AiServerRuntimeState::Created);
    EXPECT_LT((*runtime)->fd(), 0);
    runtime->reset();
}

} // namespace
