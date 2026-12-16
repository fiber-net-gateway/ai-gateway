#ifndef FIBER_AI_SERVER_AI_SERVER_CONFIG_H
#define FIBER_AI_SERVER_AI_SERVER_CONFIG_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include "provider/ProviderPoolOptions.h"

#include <fiber/cat/CatClientConfig.h>
#include <fiber/nacos/NacosClientConfig.h>
#include <fiber/net/LocalAddress.h>
#include <fiber/net/SocketAddress.h>

#if AI_SERVER_AUDIT_HTTP
#include "audit/LlmAuditHttpSender.h"
#else
struct LlmAuditDeliveryOptions;
#endif

namespace fiber::ai_server {

using LocalIpv4Detector = std::expected<net::LocalIpv4Selection, net::LocalIpv4Error> (*)() noexcept;

// External sensitive-information detection service settings
// (docs/sensitive-filter-design.md section 4). Values come from the
// SENSITIVE_APP_* configuration keys.
struct SensitiveAppSettings {
    std::string service{"sensitive-app.app"};
    std::string group{"DEFAULT_GROUP"};
    std::string path{"/sensitive-app/api/v1/detect"};
    std::string token;
    std::chrono::milliseconds connect_timeout{1000};
    std::chrono::milliseconds request_timeout{2000};
    std::size_t max_text_bytes = 1024 * 1024;
};

enum class AiServerConfigErrorCode : std::uint8_t {
    OpenFailed,
    ReadFailed,
    InvalidSyntax,
    DuplicateKey,
    UnknownKey,
    MissingRequiredKey,
    InvalidValue,
    InvalidNacosConfig,
    InvalidCatConfig,
    LocalAddressUnavailable,
};

struct AiServerConfigError {
    AiServerConfigErrorCode code = AiServerConfigErrorCode::InvalidSyntax;
    std::size_t line = 0;
    std::string key;
    std::string detail;
};

class AiServerConfig {
public:
    [[nodiscard]] static std::expected<AiServerConfig, AiServerConfigError>
    load_from_file(std::string_view path, LocalIpv4Detector detector = net::detect_local_ipv4);
    [[nodiscard]] static std::expected<AiServerConfig, AiServerConfigError>
    load_from_string(std::string_view input, LocalIpv4Detector detector = net::detect_local_ipv4);

    [[nodiscard]] const net::SocketAddress &listen_address() const noexcept { return listen_address_; }
    [[nodiscard]] const nacos::NacosClientConfig &nacos_config() const noexcept { return nacos_config_; }
    [[nodiscard]] std::chrono::milliseconds initial_config_timeout() const noexcept { return initial_config_timeout_; }
    [[nodiscard]] const net::IpAddress &advertise_address() const noexcept { return advertise_address_; }
    [[nodiscard]] const std::optional<net::LocalIpv4Selection> &detected_local_ipv4() const noexcept {
        return detected_local_ipv4_;
    }
    [[nodiscard]] std::string_view service_name() const noexcept { return service_name_; }
    [[nodiscard]] std::string_view service_group() const noexcept { return service_group_; }
    [[nodiscard]] std::string_view zone() const noexcept { return zone_; }
    [[nodiscard]] std::string_view cluster() const noexcept { return cluster_; }
    [[nodiscard]] std::string nacos_cluster() const;
    [[nodiscard]] const std::optional<cat::CatClientConfig> &cat_config() const noexcept { return cat_config_; }
    // Whether CAT/W3C trace headers are propagated to Provider requests. Off by default:
    // external Providers do not consume them, and the ids disclose the gateway's CAT domain,
    // internal IPv4 and the calling application's trace identity. Sensitive-app and internal
    // rate-limit peers always receive them.
    [[nodiscard]] bool cat_provider_trace_headers() const noexcept { return cat_provider_trace_headers_; }
    [[nodiscard]] std::string_view logging_config_path() const noexcept { return logging_config_path_; }
    [[nodiscard]] const ProviderPoolOptions &provider_pool() const noexcept { return provider_pool_; }
    [[nodiscard]] const SensitiveAppSettings &sensitive_app() const noexcept { return sensitive_app_; }
#if AI_SERVER_AUDIT_HTTP
    [[nodiscard]] const LlmAuditDeliveryOptions &audit_delivery_options() const noexcept {
        return audit_delivery_options_;
    }
#endif

private:
    AiServerConfig(net::SocketAddress listen_address, nacos::NacosClientConfig nacos_config,
                   std::chrono::milliseconds initial_config_timeout, net::IpAddress advertise_address,
                   std::optional<net::LocalIpv4Selection> detected_local_ipv4, std::string service_name,
                   std::string service_group, std::string zone, std::string cluster,
                   std::optional<cat::CatClientConfig> cat_config, bool cat_provider_trace_headers,
                   std::string logging_config_path, ProviderPoolOptions provider_pool,
                   SensitiveAppSettings sensitive_app
#if AI_SERVER_AUDIT_HTTP
                   ,
                   LlmAuditDeliveryOptions audit_delivery_options
#endif
                   ) noexcept;

    net::SocketAddress listen_address_;
    nacos::NacosClientConfig nacos_config_;
    std::chrono::milliseconds initial_config_timeout_;
    net::IpAddress advertise_address_;
    std::optional<net::LocalIpv4Selection> detected_local_ipv4_;
    std::string service_name_;
    std::string service_group_;
    std::string zone_;
    std::string cluster_;
    std::optional<cat::CatClientConfig> cat_config_;
    bool cat_provider_trace_headers_ = false;
    std::string logging_config_path_;
    ProviderPoolOptions provider_pool_{};
    SensitiveAppSettings sensitive_app_{};
#if AI_SERVER_AUDIT_HTTP
    LlmAuditDeliveryOptions audit_delivery_options_;
#endif
};

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_AI_SERVER_CONFIG_H
