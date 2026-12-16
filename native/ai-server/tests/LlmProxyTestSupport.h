#ifndef FIBER_AI_SERVER_LLM_PROXY_TEST_SUPPORT_H
#define FIBER_AI_SERVER_LLM_PROXY_TEST_SUPPORT_H

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <cerrno>
#include <netinet/in.h>
#include <openssl/hmac.h>
#include <sys/socket.h>
#include <unistd.h>

#include <fiber/async/Sleep.h>
#include <fiber/async/Spawn.h>
#include <fiber/async/WaitGroup.h>
#include <fiber/cat/Cat.h>
#include <fiber/common/Assert.h>
#include <fiber/common/IoError.h>
#include <fiber/common/json/JsonParse.h>
#include <fiber/common/json/JsonStructDecode.h>
#include <fiber/dns/DnsCache2.h>
#include <fiber/event/EventLoop.h>
#include <fiber/event/EventLoopGroup.h>
#include <fiber/http/ClientHttp1Exchange.h>
#include <fiber/http/ClientHttp1Types.h>
#include <fiber/http/Http1ClientConnection.h>
#include <fiber/http/HttpBodySpec.h>
#include <fiber/http/HttpExchange.h>
#include <fiber/http/HttpHeaders.h>
#include <fiber/http/Server.h>
#include <fiber/http/endpoint/Http1Endpoint.h>
#include <fiber/log/LoggerManager.h>
#include <fiber/net/SocketAddress.h>
#include <fiber/net/TcpListener.h>
#include <fiber/net/TcpStream.h>

#include "../../../tests/NacosSnapshotTestBuilder.h"
#include "AiServerLogging.h"
#include "config/LlmConfigSnapshot.h"
#include "limit/RateLimitShardRing.h"
#include "limit/TokenRateLimitCoordinator.h"
#include "limit/TokenRateLimitRemoteClient.h"
#include "limit/TokenRateLimitService.h"
#include "observability/AiServerCatRequest.h"
#include "observability/AiServerMetrics.h"
#include "provider/ProviderConnectionManager.h"
#include "provider/ProviderHttpClient.h"
#include "provider/ProviderRuntime.h"
#include "routing/ProviderRouteKey.h"
#include "sensitive/SensitiveDetectorClient.h"
#include "server/LlmRequestHandler.h"
#include "server/TokenRateLimitHttpHandler.h"

namespace {

using namespace std::chrono_literals;
using fiber::ai_server::AiServerMetrics;
using fiber::ai_server::Bt1Key;
using fiber::ai_server::Bt1KeySnapshot;
using fiber::ai_server::CompiledModelRateLimitRule;
using fiber::ai_server::CompiledModelRoute;
using fiber::ai_server::ConfigMetadata;
using fiber::ai_server::InstanceReportOutcome;
using fiber::ai_server::LlmConfigSnapshot;
using fiber::ai_server::LlmProjectSnapshot;
using fiber::ai_server::LlmRequestHandler;
using fiber::ai_server::LlmWireProtocol;
using fiber::ai_server::ProjectProvider;
using fiber::ai_server::ProviderApiToken;
using fiber::ai_server::ProviderConfigSnapshot;
using fiber::ai_server::ProviderProtocol;
using fiber::ai_server::ProviderProtocolType;
using fiber::ai_server::WeightedRendezvous;

constexpr std::string_view kBt1Kid = "test1";
constexpr std::string_view kBt1Secret = "integration-test-secret";
constexpr std::string_view kRandomBytes = "abcdefghijklmnop";

struct MockReply {
    int status = 200;
    std::string content_type = "application/json";
    std::string body;
    std::string retry_after;
    std::string request_id;
    std::vector<std::string> chunks;
    bool stream = false;
    bool abort_before_header = false;
    bool abort_after_chunks = false;
    bool pause_before_header = false;
    std::size_t pause_after_chunks = 0;
};

struct ObservedProviderRequest {
    std::string path;
    std::string authorization;
    std::string trace_id;
    std::string parent_span_id;
    std::string span_id;
    std::string trace_state;
    std::string trace_parent;
    std::string body;
};

struct ObservedRateLimitRequest {
    std::string path;
    std::string trace_id;
    std::string parent_span_id;
    std::string span_id;
    std::string trace_state;
    std::string trace_parent;
};

struct ClientCatHeaders {
    std::string trace_id;
    std::string parent_span_id;
    std::string span_id;
    std::string trace_state;
    std::string trace_parent;
    std::string user_agent;
    std::string real_ip;
};

struct RawHttpResponse {
    int status = 0;
    std::string trace_id;
    std::string body;
    bool complete = false;
    int system_error = 0;
};

struct FixturePorts {
    std::uint16_t entry = 0;
    std::uint16_t provider = 0;
    std::uint16_t detector = 0;
};

// Scripted reply of the loopback sensitive-information detector.
struct DetectorReply {
    int status = 200;
    std::string body = R"({"sensitive":false})";
    std::chrono::milliseconds delay{0};
    bool abort = false;
};

struct ObservedDetectorRequest {
    std::string path;
    std::string authorization;
    std::string trace_id;
    std::string parent_span_id;
    std::string span_id;
    std::string trace_state;
    std::string trace_parent;
    std::string body;
};

struct SensitiveFixtureOptions {
    fiber::ai_server::SensitiveFilterMode mode = fiber::ai_server::SensitiveFilterMode::Disable;
    std::vector<DetectorReply> replies;
    // false keeps the endpoint table empty (no_endpoint outcome path).
    bool register_endpoints = true;
    std::chrono::milliseconds request_timeout{2000};
    std::size_t max_text_bytes = 1024 * 1024;
};

fiber::common::IoResult<std::uint16_t> bound_port(int fd) noexcept {
    sockaddr_storage storage{};
    socklen_t length = sizeof(storage);
    if (::getsockname(fd, reinterpret_cast<sockaddr *>(&storage), &length) != 0) {
        return std::unexpected(fiber::common::io_err_from_errno(errno));
    }
    fiber::net::SocketAddress address;
    if (!fiber::net::SocketAddress::from_sockaddr(reinterpret_cast<const sockaddr *>(&storage), length, address)) {
        return std::unexpected(fiber::common::IoErr::Invalid);
    }
    return address.port();
}

fiber::common::IoResult<fiber::http::Http1Endpoint *> bind_http1(fiber::http::Server &server,
                                                                 const fiber::net::SocketAddress &address) {
    fiber::http::Http1Endpoint::Options options;
    options.address = address;
    fiber::http::Http1Endpoint *endpoint = server.add_endpoint<fiber::http::Http1Endpoint>(std::move(options));
    if (endpoint == nullptr) {
        return std::unexpected(fiber::common::IoErr::NoMem);
    }
    auto started = server.start();
    if (!started) {
        return std::unexpected(started.error());
    }
    return endpoint;
}

int bind_dropping_dns_socket(std::uint16_t &port) noexcept {
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
        (void) ::close(fd);
        return -1;
    }
    auto resolved_port = bound_port(fd);
    if (!resolved_port) {
        (void) ::close(fd);
        return -1;
    }
    port = *resolved_port;
    return fd;
}

std::size_t drain_dns_packets(int fd) noexcept {
    std::size_t count = 0;
    std::array<std::uint8_t, 512> packet{};
    while (::recv(fd, packet.data(), packet.size(), MSG_DONTWAIT) >= 0) {
        ++count;
    }
    return count;
}

std::string consume_chain(fiber::mem::IoBufChain chain) {
    std::string output;
    while (const fiber::mem::IoBuf *part = chain.first_readable()) {
        output.append(reinterpret_cast<const char *>(part->readable_data()), part->readable());
        chain.consume_and_compact(part->readable());
    }
    return output;
}

std::string cat_nt1_type_and_name(std::string_view type, std::string_view name) {
    FIBER_ASSERT(type.size() < 128 && name.size() < 128);
    std::string encoded;
    encoded.reserve(type.size() + name.size() + 2);
    encoded.push_back(static_cast<char>(type.size()));
    encoded.append(type);
    encoded.push_back(static_cast<char>(name.size()));
    encoded.append(name);
    return encoded;
}

std::string cat_nt1_type_name_and_status(std::string_view type, std::string_view name, std::string_view status) {
    FIBER_ASSERT(status.size() < 128);
    std::string encoded = cat_nt1_type_and_name(type, name);
    encoded.push_back(static_cast<char>(status.size()));
    encoded.append(status);
    return encoded;
}

fiber::async::Task<fiber::common::IoResult<std::string>> read_body(fiber::http::HttpExchange &exchange) noexcept {
    std::string output;
    for (;;) {
        auto chunk = co_await exchange.read_body(64 * 1024);
        if (!chunk) {
            co_return std::unexpected(chunk.error());
        }
        const bool complete = chunk->complete();
        output.append(consume_chain(std::move(*chunk)));
        if (complete) {
            break;
        }
    }
    co_return output;
}

fiber::async::Task<fiber::common::IoResult<void>> read_exact_bytes(fiber::net::TcpStream &stream, std::uint8_t *data,
                                                                   std::size_t size) noexcept {
    std::size_t offset = 0;
    while (offset < size) {
        auto read = co_await stream.read(data + offset, size - offset, 30s);
        if (!read) {
            co_return std::unexpected(read.error());
        }
        if (*read == 0) {
            co_return std::unexpected(fiber::common::IoErr::NotConnected);
        }
        offset += *read;
    }
    co_return fiber::common::IoResult<void>{};
}

std::string base64url_encode(std::string_view bytes) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string output;
    output.reserve((bytes.size() * 4 + 2) / 3);
    std::size_t pos = 0;
    while (pos + 3 <= bytes.size()) {
        const auto a = static_cast<std::uint8_t>(bytes[pos]);
        const auto b = static_cast<std::uint8_t>(bytes[pos + 1]);
        const auto c = static_cast<std::uint8_t>(bytes[pos + 2]);
        output.push_back(alphabet[a >> 2]);
        output.push_back(alphabet[((a & 0x03U) << 4) | (b >> 4)]);
        output.push_back(alphabet[((b & 0x0fU) << 2) | (c >> 6)]);
        output.push_back(alphabet[c & 0x3fU]);
        pos += 3;
    }
    if (pos < bytes.size()) {
        const auto a = static_cast<std::uint8_t>(bytes[pos]);
        output.push_back(alphabet[a >> 2]);
        if (pos + 1 == bytes.size()) {
            output.push_back(alphabet[(a & 0x03U) << 4]);
        } else {
            const auto b = static_cast<std::uint8_t>(bytes[pos + 1]);
            output.push_back(alphabet[((a & 0x03U) << 4) | (b >> 4)]);
            output.push_back(alphabet[(b & 0x0fU) << 2]);
        }
    }
    return output;
}

std::string issue_token(std::string_view username = "alice") {
    const auto expires =
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
                    .count() +
            3600;
    std::string signing_input = "BT1.";
    signing_input.append(kBt1Kid);
    signing_input.push_back('.');
    signing_input.append(base64url_encode(username));
    signing_input.push_back('.');
    signing_input.append(std::to_string(expires));
    signing_input.push_back('.');
    signing_input.append(base64url_encode(kRandomBytes));

    std::array<std::uint8_t, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0;
    if (!HMAC(EVP_sha256(), kBt1Secret.data(), kBt1Secret.size(),
              reinterpret_cast<const std::uint8_t *>(signing_input.data()), signing_input.size(), digest.data(),
              &digest_size)) {
        return {};
    }
    signing_input.push_back('.');
    signing_input.append(
            base64url_encode({reinterpret_cast<const char *>(digest.data()), static_cast<std::size_t>(digest_size)}));
    return signing_input;
}

RawHttpResponse post_json(std::uint16_t port, std::string_view token, std::string_view body,
                          ClientCatHeaders cat_headers = {}, std::string_view target = "/v1/chat/completions") {
    fiber::event::EventLoop loop;
    std::promise<RawHttpResponse> promise;
    auto future = promise.get_future();
    fiber::async::spawn(
            loop,
            [&loop, port, token = std::string(token), body = std::string(body), cat_headers = std::move(cat_headers),
             target = std::string(target), &promise]() mutable -> fiber::async::DetachedTask {
                RawHttpResponse response;
                const fiber::net::SocketAddress peer(fiber::net::IpAddress::loopback_v4(), port);
                fiber::http::Http1ClientConnection connection(loop);
                auto connected = co_await connection.connect(peer, 5s);
                if (!connected) {
                    response.system_error = static_cast<int>(connected.error());
                    promise.set_value(std::move(response));
                    loop.stop();
                    co_return;
                }

                fiber::mem::BufPool pool;
                fiber::http::HttpHeaders headers(pool);
                headers.set_view("Host", "127.0.0.1");
                headers.set_view("Content-Type", "application/json");
                std::string authorization = "Bearer ";
                authorization.append(token);
                headers.set("Authorization", authorization);
                if (!cat_headers.trace_id.empty()) {
                    headers.set("HI-TRACE-ID", cat_headers.trace_id);
                }
                if (!cat_headers.parent_span_id.empty()) {
                    headers.set("HI-SPAN-ID-PARENT", cat_headers.parent_span_id);
                }
                if (!cat_headers.span_id.empty()) {
                    headers.set("HI-SPAN-ID", cat_headers.span_id);
                }
                if (!cat_headers.trace_state.empty()) {
                    headers.set("tracestate", cat_headers.trace_state);
                }
                if (!cat_headers.trace_parent.empty()) {
                    headers.set("traceparent", cat_headers.trace_parent);
                }
                if (!cat_headers.user_agent.empty()) {
                    headers.set("User-Agent", cat_headers.user_agent);
                }
                if (!cat_headers.real_ip.empty()) {
                    headers.set("X-Real-Ip", cat_headers.real_ip);
                }
                fiber::http::ClientHttp1Exchange exchange(connection, pool);
                auto sent_header = co_await exchange.send_header(
                        fiber::http::Http1RequestHead{
                                .method = fiber::http::HttpMethod::Post,
                                .target = target,
                                .headers = &headers,
                                .body = fiber::http::HttpBodySpec::ContentLength(body.size()),
                        },
                        body.empty(), 5s);
                if (!sent_header) {
                    response.system_error = static_cast<int>(sent_header.error());
                    promise.set_value(std::move(response));
                    loop.stop();
                    co_return;
                }
                if (!body.empty()) {
                    auto written = co_await exchange.write_all(reinterpret_cast<const std::uint8_t *>(body.data()),
                                                               body.size(), true, 5s);
                    if (!written) {
                        response.system_error = static_cast<int>(written.error());
                        promise.set_value(std::move(response));
                        loop.stop();
                        co_return;
                    }
                }

                const fiber::http::Http1ResponseHead *head = nullptr;
                for (;;) {
                    auto received = co_await exchange.read_header(5s);
                    if (!received) {
                        response.system_error = static_cast<int>(received.error());
                        promise.set_value(std::move(response));
                        loop.stop();
                        co_return;
                    }
                    if (!(*received)->is_informational()) {
                        head = *received;
                        break;
                    }
                }
                response.status = head->status_code;
                response.trace_id = std::string(head->headers.get("hi-trace-id"));
                for (;;) {
                    auto chunk = co_await exchange.read_body(64 * 1024, 5s);
                    if (!chunk) {
                        response.system_error = static_cast<int>(chunk.error());
                        break;
                    }
                    const bool complete = chunk->complete();
                    response.body.append(consume_chain(std::move(*chunk)));
                    if (complete) {
                        response.complete = true;
                        break;
                    }
                }
                promise.set_value(std::move(response));
                loop.stop();
            });
    loop.run();
    return future.get();
}

int open_json_request(std::uint16_t port, std::string_view token, std::string_view body,
                      std::string_view target = "/v1/chat/completions",
                      std::optional<std::size_t> declared_content_length = {}) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    timeval timeout{
            .tv_sec = 5,
            .tv_usec = 0,
    };
    (void) ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void) ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    sockaddr_in address{
            .sin_family = AF_INET,
            .sin_port = htons(port),
            .sin_addr = {.s_addr = htonl(INADDR_LOOPBACK)},
    };
    if (::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
        (void) ::close(fd);
        return -1;
    }

    std::string request = "POST " + std::string(target) +
                          " HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                          "Content-Type: application/json\r\nAuthorization: Bearer ";
    request.append(token);
    request.append("\r\nContent-Length: ");
    request.append(std::to_string(declared_content_length.value_or(body.size())));
    request.append("\r\n\r\n");
    request.append(body);
    std::size_t sent = 0;
    while (sent < request.size()) {
        const ssize_t written = ::send(fd, request.data() + sent, request.size() - sent, MSG_NOSIGNAL);
        if (written <= 0) {
            (void) ::close(fd);
            return -1;
        }
        sent += static_cast<std::size_t>(written);
    }
    return fd;
}

bool wait_for_socket_text(int fd, std::string_view expected, std::string &received) {
    std::array<char, 4096> buffer{};
    while (received.find(expected) == std::string::npos) {
        const ssize_t read = ::recv(fd, buffer.data(), buffer.size(), 0);
        if (read <= 0) {
            return false;
        }
        received.append(buffer.data(), static_cast<std::size_t>(read));
    }
    return true;
}

void reset_http_client(int fd) noexcept {
    if (fd < 0) {
        return;
    }
    linger reset{
            .l_onoff = 1,
            .l_linger = 0,
    };
    (void) ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
    (void) ::close(fd);
}

std::string bearer_token_name(std::string_view authorization) {
    constexpr std::string_view prefix = "Bearer ";
    return authorization.starts_with(prefix) ? std::string(authorization.substr(prefix.size())) : std::string{};
}

class ProxyFixture {
public:
    ProxyFixture(fiber::event::EventLoopGroup &group, std::vector<MockReply> replies, bool fail_settle,
                 bool service_rendezvous, std::size_t audit_max_record_bytes, bool enable_cat,
                 fiber::ai_server::WorkerDnsService::Options dns_options, bool primary_dns_timeout,
                 bool fallback_enabled, SensitiveFixtureOptions sensitive = {}, bool provider_trace_headers = false) :
        group_(&group), replies_(std::move(replies)), fail_settle_(fail_settle),
        service_rendezvous_(service_rendezvous), audit_max_record_bytes_(audit_max_record_bytes),
        enable_cat_(enable_cat), primary_dns_timeout_(primary_dns_timeout), fallback_enabled_(fallback_enabled),
        sensitive_mode_(sensitive.mode), sensitive_replies_(std::move(sensitive.replies)),
        sensitive_register_endpoints_(sensitive.register_endpoints), rate_limiters_(1), remote_client_(group),
        coordinator_(rate_limiters_, ring_, remote_client_),
        connections_(group, dns_cache_, fiber::ai_server::ProviderPoolOptions{}, std::move(dns_options)),
        provider_client_(connections_, provider_trace_headers), metrics_(group),
        sensitive_detector_(sensitive.mode != fiber::ai_server::SensitiveFilterMode::Disable
                                    ? std::make_unique<fiber::ai_server::SensitiveDetectorClient>(
                                              group, connections_.pool(),
                                              fiber::ai_server::SensitiveDetectorOptions{
                                                      .token = "detector-loopback-token",
                                                      .request_timeout = sensitive.request_timeout,
                                                      .max_text_bytes = sensitive.max_text_bytes,
                                              })
                                    : nullptr),
        cat_collector_(group.at(0)),
        provider_server_(group.at(0),
                         [this](fiber::http::HttpExchange &exchange) { return handle_provider(exchange); }),
        failing_provider_server_(
                group.at(0), [this](fiber::http::HttpExchange &exchange) { return handle_failing_provider(exchange); }),
        detector_server_(group.at(0),
                         [this](fiber::http::HttpExchange &exchange) { return handle_detector(exchange); }),
        entry_server_(group.at(0), [this](fiber::http::HttpExchange &exchange) { return handle_entry(exchange); }) {}

    ~ProxyFixture() = default;
    void stop_audit_sender() noexcept {
#if AI_SERVER_AUDIT_HTTP
        if (audit_sender_)
            audit_sender_->shutdown();
#endif
    }
    std::vector<std::string> audit_batches() const {
        std::lock_guard lock(mutex_);
        return audit_batches_;
    }

    fiber::async::DetachedTask start(std::promise<FixturePorts> *promise) noexcept {
        FixturePorts ports;
        if (!metrics_.valid() || !coordinator_.init()) {
            promise->set_value(ports);
            co_return;
        }
        // start() and shutdown() both run on group.at(0); the cache is bound to
        // that loop so shutdown() can release it inline.
        dns_cache_initialized_ = dns_cache_.init(fiber::event::EventLoop::current());
        if (!dns_cache_initialized_ || !co_await connections_.init()) {
            promise->set_value(ports);
            co_return;
        }
        initialized_ = true;
        if (enable_cat_ && !start_cat()) {
            promise->set_value(ports);
            co_return;
        }

        const fiber::net::SocketAddress address(fiber::net::IpAddress::loopback_v4(), 0);
        auto provider_bound = bind_http1(provider_server_, address);
        if (!provider_bound) {
            promise->set_value(ports);
            co_return;
        }
        provider_endpoint_ = *provider_bound;
        auto provider_port = bound_port(provider_endpoint_->listener_fd());
        if (!provider_port) {
            promise->set_value(ports);
            co_return;
        }
        ports.provider = *provider_port;
        std::uint16_t failing_provider_port = 0;
        if (service_rendezvous_) {
            auto failing_bound = bind_http1(failing_provider_server_, address);
            if (!failing_bound) {
                promise->set_value(ports);
                co_return;
            }
            failing_provider_endpoint_ = *failing_bound;
            auto failed_port = bound_port(failing_provider_endpoint_->listener_fd());
            if (!failed_port) {
                promise->set_value(ports);
                co_return;
            }
            failing_provider_port = *failed_port;
        }
        if (sensitive_detector_) {
            auto detector_bound = bind_http1(detector_server_, address);
            if (!detector_bound) {
                promise->set_value(ports);
                co_return;
            }
            detector_endpoint_ = *detector_bound;
            auto detector_port = bound_port(detector_endpoint_->listener_fd());
            if (!detector_port) {
                promise->set_value(ports);
                co_return;
            }
            ports.detector = *detector_port;
            fiber::async::spawn([this]() -> fiber::async::DetachedTask { co_await detector_server_.serve(); });
            if (sensitive_register_endpoints_) {
                fiber::tests::ServiceInfoTestData detector_data;
                detector_data.name = "sensitive-app.app";
                detector_data.group_name = "DEFAULT_GROUP";
                detector_data.checksum = "detector-v1";
                detector_data.hosts = {make_service_instance("detector-1", ports.detector)};
                sensitive_detector_->update_endpoints(fiber::tests::make_service_info(std::move(detector_data)));
            }
        }
#if AI_SERVER_AUDIT_HTTP
        audit_sender_ = std::make_unique<fiber::ai_server::LlmAuditHttpSender>(
                fiber::ai_server::LlmAuditDeliveryOptions{.instance_id = "responses-loopback",
                                                          .ingest_token = "synthetic-audit-token-for-loopback-only",
                                                          .batch_size = 1,
                                                          .flush_interval = 1ms,
                                                          .connect_timeout = 1s,
                                                          .request_timeout = 1s});
        if (!audit_sender_->start()) {
            promise->set_value({});
            co_return;
        }
        fiber::tests::ServiceInfoTestData audit_service;
        audit_service.name = "loopback-audit";
        audit_service.hosts = {make_service_instance("audit", *provider_port)};
        audit_sender_->update_endpoints(fiber::tests::make_service_info(std::move(audit_service)));
#endif
        config_ = make_config(*provider_port, failing_provider_port);
        runtime_.reconcile(*config_->project);

        auto entry_bound = bind_http1(entry_server_, address);
        if (!entry_bound) {
            promise->set_value(ports);
            co_return;
        }
        entry_endpoint_ = *entry_bound;
        auto entry_port = bound_port(entry_endpoint_->listener_fd());
        if (!entry_port) {
            promise->set_value(ports);
            co_return;
        }
        ports.entry = *entry_port;
        if (!ring_.update(1, {
                                     {
                                             .node_id = "remote-owner",
                                             .host = "127.0.0.1",
                                             .port = ports.entry,
                                     },
                             })) {
            promise->set_value({});
            co_return;
        }
        fiber::async::spawn([this]() -> fiber::async::DetachedTask { co_await provider_server_.serve(); });
        if (service_rendezvous_) {
            fiber::async::spawn([this]() -> fiber::async::DetachedTask { co_await failing_provider_server_.serve(); });
        }
        fiber::async::spawn([this]() -> fiber::async::DetachedTask { co_await entry_server_.serve(); });
        promise->set_value(ports);
    }

    fiber::async::DetachedTask shutdown(std::promise<void> *promise) noexcept {
        release_provider();
        provider_server_.stop();
        detector_server_.stop();
        if (service_rendezvous_) {
            failing_provider_server_.stop();
        }
        if (initialized_) {
            co_await coordinator_.shutdown();
            co_await connections_.shutdown();
            initialized_ = false;
        }
        if (dns_cache_initialized_) {
            dns_cache_.shutdown();
            dns_cache_initialized_ = false;
        }
        entry_server_.stop();
        co_await entry_server_.stop_and_wait();
        co_await provider_server_.stop_and_wait();
        co_await detector_server_.stop_and_wait();
        if (service_rendezvous_) {
            co_await failing_provider_server_.stop_and_wait();
        }
        if (cat_client_) {
            (void) co_await cat_client_->detach_current_event_loop();
            co_await cat_client_->shutdown();
        }
        cat_collector_.close();
        co_await cat_collector_tasks_.join();
        metrics_.stop_collecting();
        co_await metrics_.wait_for_idle();
        promise->set_value();
    }

    fiber::async::DetachedTask token_available(std::string token_name, std::chrono::seconds after,
                                               std::promise<bool> *promise) noexcept {
        const bool available = runtime_.state_for("primary").token_available(
                token_name, fiber::event::EventLoop::current().now() + after);
        promise->set_value(available);
        co_return;
    }

    fiber::async::DetachedTask
    collect_settlement_metrics(std::promise<fiber::common::IoResult<std::string>> *promise) noexcept {
        co_await coordinator_.shutdown();
        const fiber::ai_server::SensitiveDetectorStats *sensitive_stats = nullptr;
        fiber::ai_server::SensitiveDetectorStats stats;
        if (sensitive_detector_) {
            stats = sensitive_detector_->stats();
            sensitive_stats = &stats;
        }
        auto collected = co_await metrics_.collect(rate_limiters_.stats(), 1, nullptr, nullptr, sensitive_stats);
        if (!collected) {
            promise->set_value(std::unexpected(collected.error()));
        } else {
            promise->set_value(consume_chain(std::move(*collected)));
        }
    }

    std::vector<ObservedProviderRequest> observed() const {
        std::lock_guard lock(mutex_);
        return observed_;
    }

    std::vector<ObservedDetectorRequest> observed_detector() const {
        std::lock_guard lock(mutex_);
        return observed_detector_;
    }

    std::vector<ObservedRateLimitRequest> observed_rate_limits() const {
        std::lock_guard lock(mutex_);
        return observed_rate_limits_;
    }

    [[nodiscard]] bool cat_frame_contains(std::string_view first, std::string_view second = {}) const {
        std::lock_guard lock(mutex_);
        for (const auto &frame: cat_frames_) {
            const bool contains_first =
                    std::search(frame.begin(), frame.end(), first.begin(), first.end()) != frame.end();
            const bool contains_second = second.empty() || std::search(frame.begin(), frame.end(), second.begin(),
                                                                       second.end()) != frame.end();
            if (contains_first && contains_second) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] int entry_calls() const noexcept { return entry_calls_.load(std::memory_order_acquire); }
    [[nodiscard]] int completed_entry_calls() const noexcept {
        return completed_entry_calls_.load(std::memory_order_acquire);
    }
    [[nodiscard]] int failing_provider_calls() const noexcept {
        return failing_provider_calls_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool provider_paused() const noexcept {
        return provider_pause_reached_.load(std::memory_order_acquire);
    }
    void release_provider() noexcept { provider_pause_released_.store(true, std::memory_order_release); }

    void stop_entry() noexcept { entry_server_.stop(); }
    [[nodiscard]] std::string_view rendezvous_route_key() const noexcept { return rendezvous_route_key_; }

private:
    fiber::async::Task<void> pause_provider() noexcept {
        provider_pause_reached_.store(true, std::memory_order_release);
        while (!provider_pause_released_.load(std::memory_order_acquire)) {
            co_await fiber::async::sleep(1ms);
        }
    }

    fiber::async::DetachedTask collect_cat_frames() noexcept {
        auto accepted = co_await cat_collector_.accept();
        if (!accepted) {
            cat_collector_tasks_.done();
            co_return;
        }
        cat_collector_.close();
        fiber::net::TcpStream stream(fiber::event::EventLoop::current(), accepted->release_fd(), accepted->take_peer());
        for (;;) {
            std::array<std::uint8_t, 4> prefix{};
            auto prefix_result = co_await read_exact_bytes(stream, prefix.data(), prefix.size());
            if (!prefix_result) {
                break;
            }
            const std::size_t payload_size = static_cast<std::size_t>(prefix[0]) << 24U |
                                             static_cast<std::size_t>(prefix[1]) << 16U |
                                             static_cast<std::size_t>(prefix[2]) << 8U | prefix[3];
            if (payload_size == 0 || payload_size > 2 * 1024 * 1024) {
                break;
            }
            std::vector<std::uint8_t> frame(prefix.begin(), prefix.end());
            frame.resize(prefix.size() + payload_size);
            auto payload_result = co_await read_exact_bytes(stream, frame.data() + prefix.size(), payload_size);
            if (!payload_result) {
                break;
            }
            std::lock_guard lock(mutex_);
            cat_frames_.push_back(std::move(frame));
        }
        stream.close();
        cat_collector_tasks_.done();
    }

    bool start_cat() noexcept {
        auto bound = cat_collector_.bind({fiber::net::IpAddress::loopback_v4(), 0}, {});
        if (!bound) {
            return false;
        }
        auto collector_port = bound_port(cat_collector_.fd());
        if (!collector_port) {
            cat_collector_.close();
            return false;
        }
        cat_collector_tasks_.add();
        fiber::async::spawn([this]() { return collect_cat_frames(); });

        fiber::cat::CatClientConfigParams params{
                .app_key = "ai-server-test",
                .hostname = "test-host",
                .ip = "127.0.0.1",
                .thread_group_name = "test",
                .thread_id = "0",
                .thread_name = "worker",
        };
        params.bootstrap_collectors.emplace_back(fiber::net::IpAddress::loopback_v4(), *collector_port);
        auto config = fiber::cat::CatClientConfig::create(std::move(params));
        if (!config) {
            return false;
        }
        fiber::cat::CatClientOptions options;
        options.enable_heartbeat = false;
        options.enable_system_stats = false;
        options.collector_connect_timeout = 10ms;
        options.collector_write_timeout = 10ms;
        options.reconnect_initial_delay = 10ms;
        options.reconnect_max_delay = 10ms;
        options.shutdown_drain_timeout = 20ms;
        options.aggregation_flush_interval = 10ms;
        auto created = fiber::cat::CatClient::create(group_->at(0), std::move(*config), options);
        if (!created) {
            return false;
        }
        cat_client_ = std::move(*created);
        const auto started = cat_client_->start();
        if (!started) {
            cat_client_.reset();
            return false;
        }
        return true;
    }

    static fiber::nacos::Instance make_service_instance(std::string id, std::uint16_t port) {
        return fiber::nacos::Instance{
                .instance_id = std::move(id),
                .ip = "127.0.0.1",
                .port = port,
                .weight = 1.0,
        };
    }

    std::shared_ptr<const LlmConfigSnapshot> make_config(std::uint16_t provider_port,
                                                         std::uint16_t failing_provider_port) {
        auto keys = std::make_shared<Bt1KeySnapshot>();
        keys->keys.push_back(Bt1Key{
                .kid = std::string(kBt1Kid),
                .secret = std::string(kBt1Secret),
        });

        const std::string direct_base_url = "http://127.0.0.1:" + std::to_string(provider_port);
        auto primary_config = std::make_shared<ProviderConfigSnapshot>();
        primary_config->metadata.version = 11;
        primary_config->name = "primary";
        primary_config->base_url =
                service_rendezvous_
                        ? "service://mock-provider"
                        : (primary_dns_timeout_ ? "http://dns-timeout.invalid:" + std::to_string(provider_port)
                                                : direct_base_url);
        primary_config->api_tokens = {
                {.name = "token-a", .token = "token-a"},
                {.name = "token-b", .token = "token-b"},
                {.name = "token-c", .token = "token-c"},
        };
        primary_config->protocols.push_back(ProviderProtocol{
                .type = ProviderProtocolType::OpenAiChatCompletions,
                .path = "/provider/chat",
                .model = "upstream-primary",
        });
        primary_config->protocols.push_back(ProviderProtocol{
                .type = ProviderProtocolType::AnthropicMessages,
                .path = "/provider/messages",
                .model = "upstream-anthropic-primary",
        });

        primary_config->protocols.push_back(ProviderProtocol{.type = ProviderProtocolType::OpenAiEmbedding,
                                                             .path = "/provider/embeddings",
                                                             .model = "upstream-embedding"});
        primary_config->protocols.push_back(ProviderProtocol{.type = ProviderProtocolType::OpenAiResponses,
                                                             .path = "/provider/responses",
                                                             .model = "upstream-responses-primary"});
        auto fallback_config = std::make_shared<ProviderConfigSnapshot>();
        fallback_config->metadata.version = 12;
        fallback_config->name = "fallback";
        fallback_config->base_url = direct_base_url;
        fallback_config->api_tokens = {
                {.name = "token-f", .token = "token-f"},
        };
        fallback_config->protocols.push_back(ProviderProtocol{
                .type = ProviderProtocolType::OpenAiChatCompletions,
                .path = "/provider/chat",
                .model = "upstream-fallback",
        });
        fallback_config->protocols.push_back(ProviderProtocol{
                .type = ProviderProtocolType::AnthropicMessages,
                .path = "/provider/messages",
                .model = "upstream-anthropic-fallback",
        });

        fallback_config->protocols.push_back(ProviderProtocol{.type = ProviderProtocolType::OpenAiEmbedding,
                                                              .path = "/provider/embeddings",
                                                              .model = "upstream-embedding"});
        fallback_config->protocols.push_back(ProviderProtocol{.type = ProviderProtocolType::OpenAiResponses,
                                                              .path = "/provider/responses",
                                                              .model = "upstream-responses-fallback"});
        auto primary = std::make_shared<ProjectProvider>();
        primary->name = "primary";
        primary->config = std::move(primary_config);
        if (service_rendezvous_) {
            primary->service = std::make_shared<WeightedRendezvous>();
            fiber::tests::ServiceInfoTestData service_data;
            service_data.name = "mock-provider";
            service_data.group_name = "DEFAULT_GROUP";
            service_data.checksum = "service-v1";
            service_data.hosts = {
                    make_service_instance("healthy", provider_port),
                    make_service_instance("failing", failing_provider_port),
            };
            const auto service_snapshot = fiber::tests::make_service_info(std::move(service_data));
            (void) primary->service->update(*service_snapshot);
            for (std::size_t i = 0; i < 1024; ++i) {
                std::string candidate = "service-route-" + std::to_string(i);
                fiber::ai_server::LlmRoutingData routing;
                FIBER_ASSERT(fiber::ai_server::digest_opaque_route_key("openai-prompt-cache-key", candidate,
                                                                       routing.direct_route_key.digest));
                routing.direct_route_key.source = fiber::ai_server::PromptRouteKeySource::OpenAiPromptCacheKey;
                routing.direct_route_key.available = true;
                auto route_key = fiber::ai_server::build_provider_route_key(LlmWireProtocol::OpenAiChatCompletions,
                                                                            "alice", "logical", routing);
                FIBER_ASSERT(route_key.has_value());
                const std::uint64_t key = fiber::ai_server::rendezvous_score(*route_key, primary->name);
                auto selected = primary->service->select(key, {}, WeightedRendezvous::TimePoint{});
                FIBER_ASSERT(selected.has_value());
                const bool selects_failing = selected->port() == failing_provider_port;
                selected->report(InstanceReportOutcome::Neutral, WeightedRendezvous::TimePoint{});
                if (selects_failing) {
                    rendezvous_route_key_ = std::move(candidate);
                    break;
                }
            }
            FIBER_ASSERT(!rendezvous_route_key_.empty());
        }
        auto fallback = std::make_shared<ProjectProvider>();
        fallback->name = "fallback";
        fallback->config = std::move(fallback_config);

        CompiledModelRoute route;
        route.model_name = "logical";
        route.providers.push_back(primary);
        auto allowed_group = std::make_shared<fiber::ai_server::UserGroupSnapshot>();
        allowed_group->name = "integration-users";
        allowed_group->users.push_back("alice");
        route.allow_user_groups.push_back(std::move(allowed_group));
        if (fallback_enabled_) {
            route.fallback_provider = fallback;
        }
        route.load_balance.max_primary_attempts = 1;
        route.load_balance.fallback_enabled = fallback_enabled_;
        route.sensitive_filter = sensitive_mode_;
        route.rate_limit = CompiledModelRateLimitRule{
                .revision = 17,
                .window_duration_millis = 60'000,
                .max_tokens_per_window = 1'000,
        };

        auto vip_config = std::make_shared<ProviderConfigSnapshot>();
        vip_config->metadata.version = 13;
        vip_config->name = "vip-provider";
        vip_config->base_url = direct_base_url;
        vip_config->api_tokens = {
                {.name = "shared-key", .token = "secret-shared-key"},
        };
        vip_config->vip_keys = {
                fiber::ai_server::ProviderVipKey{
                        .authed_user = "vip-alice",
                        .api_tokens =
                                {
                                        {.name = "vip-alice-key", .token = "secret-vip-alice-key"},
                                },
                },
        };
        vip_config->protocols.push_back(ProviderProtocol{
                .type = ProviderProtocolType::OpenAiChatCompletions,
                .path = "/provider/chat",
                .model = "upstream-vip",
        });
        auto vip_provider = std::make_shared<ProjectProvider>();
        vip_provider->name = "vip-provider";
        vip_provider->config = std::move(vip_config);

        CompiledModelRoute vip_route;
        vip_route.model_name = "vip-logical";
        vip_route.providers.push_back(vip_provider);
        vip_route.load_balance.max_primary_attempts = 1;
        vip_route.load_balance.fallback_enabled = false;

        std::vector<std::shared_ptr<const ProjectProvider>> providers{primary, fallback, vip_provider};
        std::vector<CompiledModelRoute> routes;
        routes.push_back(std::move(route));
        routes.push_back(std::move(vip_route));
        auto project =
                std::make_shared<LlmProjectSnapshot>(ConfigMetadata{}, 1, std::move(providers), std::move(routes));

        auto snapshot = std::make_shared<LlmConfigSnapshot>();
        snapshot->generation = 1;
        snapshot->bt1_keys = std::move(keys);
        snapshot->project = std::move(project);
        return snapshot;
    }

    fiber::async::Task<void> handle_provider(fiber::http::HttpExchange &exchange) noexcept {
        if (exchange.uri().path == "/api/internal/llm-call-audits/batches") {
            auto body = co_await read_body(exchange);
            if (body) {
                std::lock_guard lock(mutex_);
                audit_batches_.push_back(*body);
            }
            fiber::http::HttpHeaders headers(exchange.pool());
            (void) co_await exchange.send_header({.kind = fiber::http::OutgoingHeaderKind::Final,
                                                  .status_code = 202,
                                                  .headers = &headers,
                                                  .body = fiber::http::HttpBodySpec::None(),
                                                  .end_stream = true});
            co_return;
        }
        auto body = co_await read_body(exchange);
        if (!body) {
            co_return;
        }

        MockReply reply;
        {
            std::lock_guard lock(mutex_);
            observed_.push_back(ObservedProviderRequest{
                    .path = std::string(exchange.uri().path),
                    .authorization = std::string(exchange.request_headers().get("authorization")),
                    .trace_id = std::string(exchange.request_headers().get("hi-trace-id")),
                    .parent_span_id = std::string(exchange.request_headers().get("hi-span-id-parent")),
                    .span_id = std::string(exchange.request_headers().get("hi-span-id")),
                    .trace_state = std::string(exchange.request_headers().get("tracestate")),
                    .trace_parent = std::string(exchange.request_headers().get("traceparent")),
                    .body = std::move(*body),
            });
            if (reply_index_ < replies_.size()) {
                reply = replies_[reply_index_++];
            } else {
                reply = MockReply{
                        .status = 500,
                        .body = R"({"error":{"code":"unexpected_call"}})",
                };
            }
        }
        if (reply.abort_before_header) {
            (void) exchange.abort(fiber::common::IoErr::Canceled);
            co_return;
        }
        if (reply.pause_before_header) {
            co_await pause_provider();
        }

        fiber::http::HttpHeaders headers(exchange.pool());
        headers.set("Content-Type", reply.content_type);
        if (!reply.retry_after.empty()) {
            headers.set("Retry-After", reply.retry_after);
        }
        if (!reply.request_id.empty()) {
            headers.set("X-Request-Id", reply.request_id);
        }
        const std::size_t body_size = reply.stream ? 0 : reply.body.size();
        auto sent = co_await exchange.send_header({
                .kind = fiber::http::OutgoingHeaderKind::Final,
                .status_code = reply.status,
                .headers = &headers,
                .body = reply.stream ? fiber::http::HttpBodySpec::Stream()
                                     : fiber::http::HttpBodySpec::ContentLength(body_size),
                .connection_mode = fiber::http::ResponseConnectionMode::Auto,
                .end_stream = !reply.stream && body_size == 0,
        });
        if (!sent) {
            co_return;
        }
        if (!reply.stream) {
            if (body_size != 0) {
                (void) co_await exchange.write_all(reinterpret_cast<const std::uint8_t *>(reply.body.data()),
                                                   reply.body.size(), true);
            }
            co_return;
        }

        for (std::size_t i = 0; i < reply.chunks.size(); ++i) {
            const bool end = i + 1 == reply.chunks.size() && !reply.abort_after_chunks;
            const std::string &chunk = reply.chunks[i];
            auto written = co_await exchange.write_all(reinterpret_cast<const std::uint8_t *>(chunk.data()),
                                                       chunk.size(), end);
            if (!written) {
                co_return;
            }
            if (reply.pause_after_chunks == i + 1) {
                co_await pause_provider();
            }
        }
        if (reply.abort_after_chunks) {
            (void) exchange.abort(fiber::common::IoErr::Canceled);
        } else if (reply.chunks.empty()) {
            (void) co_await exchange.write_all(nullptr, 0, true);
        }
    }

    fiber::async::Task<void> handle_failing_provider(fiber::http::HttpExchange &exchange) noexcept {
        failing_provider_calls_.fetch_add(1, std::memory_order_release);
        (void) exchange.abort(fiber::common::IoErr::Canceled);
        co_return;
    }

    fiber::async::Task<void> handle_detector(fiber::http::HttpExchange &exchange) noexcept {
        auto body = co_await read_body(exchange);
        if (!body) {
            co_return;
        }
        DetectorReply reply;
        {
            std::lock_guard lock(mutex_);
            observed_detector_.push_back(ObservedDetectorRequest{
                    .path = std::string(exchange.uri().path),
                    .authorization = std::string(exchange.request_headers().get("authorization")),
                    .trace_id = std::string(exchange.request_headers().get("hi-trace-id")),
                    .parent_span_id = std::string(exchange.request_headers().get("hi-span-id-parent")),
                    .span_id = std::string(exchange.request_headers().get("hi-span-id")),
                    .trace_state = std::string(exchange.request_headers().get("tracestate")),
                    .trace_parent = std::string(exchange.request_headers().get("traceparent")),
                    .body = std::move(*body),
            });
            if (detector_reply_index_ < sensitive_replies_.size()) {
                reply = sensitive_replies_[detector_reply_index_++];
            }
        }
        if (reply.delay > std::chrono::milliseconds::zero()) {
            co_await fiber::async::sleep(reply.delay);
        }
        if (reply.abort) {
            (void) exchange.abort(fiber::common::IoErr::Canceled);
            co_return;
        }
        fiber::http::HttpHeaders headers(exchange.pool());
        headers.set("Content-Type", "application/json");
        auto sent = co_await exchange.send_header({
                .kind = fiber::http::OutgoingHeaderKind::Final,
                .status_code = reply.status,
                .headers = &headers,
                .body = fiber::http::HttpBodySpec::ContentLength(reply.body.size()),
                .end_stream = reply.body.empty(),
        });
        if (!sent) {
            co_return;
        }
        if (!reply.body.empty()) {
            (void) co_await exchange.write_all(reinterpret_cast<const std::uint8_t *>(reply.body.data()),
                                               reply.body.size(), true);
        }
    }

    fiber::async::Task<void> handle_entry(fiber::http::HttpExchange &exchange) noexcept {
        fiber::ai_server::AiServerCatRequest cat_request(exchange, cat_client_.get());
        if (exchange.uri().path == "/internal/llm/rate-limit/check") {
            {
                std::lock_guard lock(mutex_);
                observed_rate_limits_.push_back(ObservedRateLimitRequest{
                        .path = std::string(exchange.uri().path),
                        .trace_id = std::string(exchange.request_headers().get("hi-trace-id")),
                        .parent_span_id = std::string(exchange.request_headers().get("hi-span-id-parent")),
                        .span_id = std::string(exchange.request_headers().get("hi-span-id")),
                        .trace_state = std::string(exchange.request_headers().get("tracestate")),
                        .trace_parent = std::string(exchange.request_headers().get("traceparent")),
                });
            }
            fiber::ai_server::TokenRateLimitHttpHandler handler(rate_limiters_, &cat_request);
            co_await handler.handle_check(exchange);
            co_return;
        }
        if (exchange.uri().path == "/internal/llm/rate-limit/settle") {
            if (fail_settle_) {
                (void) exchange.abort(fiber::common::IoErr::Canceled);
                co_return;
            }
            {
                std::lock_guard lock(mutex_);
                observed_rate_limits_.push_back(ObservedRateLimitRequest{
                        .path = std::string(exchange.uri().path),
                        .trace_id = std::string(exchange.request_headers().get("hi-trace-id")),
                        .parent_span_id = std::string(exchange.request_headers().get("hi-span-id-parent")),
                        .span_id = std::string(exchange.request_headers().get("hi-span-id")),
                        .trace_state = std::string(exchange.request_headers().get("tracestate")),
                        .trace_parent = std::string(exchange.request_headers().get("traceparent")),
                });
            }
            fiber::ai_server::TokenRateLimitHttpHandler handler(rate_limiters_, &cat_request);
            co_await handler.handle_settle(exchange);
            co_return;
        }
        entry_calls_.fetch_add(1, std::memory_order_release);
        const LlmWireProtocol protocol = exchange.uri().path == "/v1/embeddings"  ? LlmWireProtocol::OpenAiEmbedding
                                         : exchange.uri().path == "/v1/responses" ? LlmWireProtocol::OpenAiResponses
                                         : exchange.uri().path == "/v1/chat/completions"
                                                 ? LlmWireProtocol::OpenAiChatCompletions
                                                 : LlmWireProtocol::AnthropicMessages;
        AiServerMetrics::Worker &metrics = metrics_.worker(0);
        metrics.request_started(protocol);
        const auto started = fiber::event::EventLoop::current().now();
        LlmRequestHandler handler(provider_client_, runtime_, coordinator_, metrics, audit_max_record_bytes_
#if AI_SERVER_AUDIT_HTTP
                                  ,
                                  audit_sender_.get()
#else
                                  ,
                                  nullptr
#endif
                                          ,
                                  nullptr, sensitive_detector_.get());
        co_await handler.handle(exchange, protocol, config_, &cat_request);
        metrics.request_finished(protocol, exchange.response_stats(),
                                 std::chrono::duration_cast<std::chrono::microseconds>(
                                         fiber::event::EventLoop::current().now() - started));
        completed_entry_calls_.fetch_add(1, std::memory_order_release);
    }

    fiber::event::EventLoopGroup *group_ = nullptr;
    mutable std::mutex mutex_;
    std::vector<MockReply> replies_;
    std::vector<std::string> audit_batches_;
#if AI_SERVER_AUDIT_HTTP
    std::unique_ptr<fiber::ai_server::LlmAuditHttpSender> audit_sender_;
#endif
    std::vector<ObservedProviderRequest> observed_;
    std::vector<ObservedRateLimitRequest> observed_rate_limits_;
    std::vector<std::vector<std::uint8_t>> cat_frames_;
    std::size_t reply_index_ = 0;
    std::atomic<int> entry_calls_{0};
    std::atomic<int> completed_entry_calls_{0};
    std::atomic<int> failing_provider_calls_{0};
    std::atomic<bool> provider_pause_reached_{false};
    std::atomic<bool> provider_pause_released_{false};
    bool fail_settle_ = false;
    bool service_rendezvous_ = false;
    std::size_t audit_max_record_bytes_ = 0;
    bool enable_cat_ = false;
    bool primary_dns_timeout_ = false;
    bool fallback_enabled_ = true;
    fiber::ai_server::SensitiveFilterMode sensitive_mode_ = fiber::ai_server::SensitiveFilterMode::Disable;
    std::vector<DetectorReply> sensitive_replies_;
    bool sensitive_register_endpoints_ = true;
    std::string rendezvous_route_key_;
    std::unique_ptr<fiber::cat::CatClient> cat_client_;
    fiber::ai_server::TokenRateLimitService rate_limiters_;
    fiber::ai_server::RateLimitShardRing ring_;
    fiber::ai_server::TokenRateLimitRemoteClient remote_client_;
    fiber::ai_server::TokenRateLimitCoordinator coordinator_;
    fiber::dns::SharedDnsCache2 dns_cache_;
    fiber::ai_server::ProviderConnectionManager connections_;
    fiber::ai_server::ProviderHttpClient provider_client_;
    AiServerMetrics metrics_;
    std::unique_ptr<fiber::ai_server::SensitiveDetectorClient> sensitive_detector_;
    std::vector<ObservedDetectorRequest> observed_detector_;
    std::size_t detector_reply_index_ = 0;
    fiber::ai_server::ProviderRuntimeRegistry runtime_;
    std::shared_ptr<const LlmConfigSnapshot> config_;
    fiber::net::TcpListener cat_collector_;
    fiber::async::WaitGroup cat_collector_tasks_;
    fiber::http::Server provider_server_;
    fiber::http::Server failing_provider_server_;
    fiber::http::Server detector_server_;
    fiber::http::Server entry_server_;
    fiber::http::Http1Endpoint *provider_endpoint_ = nullptr;
    fiber::http::Http1Endpoint *failing_provider_endpoint_ = nullptr;
    fiber::http::Http1Endpoint *detector_endpoint_ = nullptr;
    fiber::http::Http1Endpoint *entry_endpoint_ = nullptr;
    bool initialized_ = false;
    bool dns_cache_initialized_ = false;
};

class FixtureHarness {
public:
    explicit FixtureHarness(std::vector<MockReply> replies, bool fail_settle = false, bool service_rendezvous = false,
                            std::size_t audit_max_record_bytes = fiber::ai_server::kDefaultLlmAuditMaxRecordBytes,
                            bool enable_cat = false, fiber::ai_server::WorkerDnsService::Options dns_options = {},
                            bool primary_dns_timeout = false, bool fallback_enabled = true,
                            SensitiveFixtureOptions sensitive = {}, bool provider_trace_headers = false) {
        fiber::log::LoggerManager::global().shutdown();
        char path[] = "/tmp/fiber-llm-audit-XXXXXX";
        const int fd = ::mkstemp(path);
        if (fd < 0) {
            return;
        }
        (void) ::close(fd);
        audit_path_ = path;
        const std::string logging_config =
                R"({
  "version": 1,
  "queue": {"capacity_bytes": 67108864},
  "appenders": [
    {
      "name": "test_stderr",
      "type": "console",
      "stream": "stderr",
      "min_level": "fatal",
      "max_level": "fatal"
    }
  ],
  "root_logger": {
    "level": "fatal",
    "appenders": ["test_stderr"]
  },
  "loggers": [],
  "audit": {
    "path": ")" +
                audit_path_ + R"(",
    "max_record_bytes": )" +
                std::to_string(audit_max_record_bytes) + R"(,
    "rotate_bytes": 0,
    "max_archives": 30
  }
})";
        auto log_config =
                fiber::ai_server::parse_ai_server_log_config(logging_config, "/tmp/ai-server-test-logging.json");
        if (!log_config) {
            (void) ::unlink(audit_path_.c_str());
            audit_path_.clear();
            return;
        }
        audit_appender_id_ = log_config->audit_appender_id;
        if (!fiber::log::LoggerManager::global().initialize(std::move(log_config->config))) {
            (void) ::unlink(audit_path_.c_str());
            audit_path_.clear();
            return;
        }
        logging_started_ = true;
        fixture_ = std::make_unique<ProxyFixture>(group_, std::move(replies), fail_settle, service_rendezvous,
                                                  audit_max_record_bytes, enable_cat, std::move(dns_options),
                                                  primary_dns_timeout, fallback_enabled, std::move(sensitive),
                                                  provider_trace_headers);
        group_.start();
        groups_started_ = true;
        std::promise<FixturePorts> promise;
        auto future = promise.get_future();
        fiber::async::spawn(group_.at(0), [this, &promise]() { return fixture_->start(&promise); });
        if (future.wait_for(5s) == std::future_status::ready) {
            ports_ = future.get();
        }
    }

    ~FixtureHarness() {
        if (fixture_)
            fixture_->stop_audit_sender();
        if (groups_started_) {
            fixture_->release_provider();
            std::promise<void> promise;
            auto future = promise.get_future();
            fiber::async::spawn(group_.at(0), [this, &promise]() { return fixture_->shutdown(&promise); });
            (void) future.wait_for(5s);
            group_.stop();
            group_.join();
        }
        fixture_.reset();
        if (logging_started_) {
            fiber::log::LoggerManager::global().shutdown();
        }
        if (!audit_path_.empty()) {
            (void) ::unlink(audit_path_.c_str());
        }
    }

    [[nodiscard]] bool valid() const noexcept {
        return fixture_ && logging_started_ && ports_.entry != 0 && ports_.provider != 0;
    }

    [[nodiscard]] std::uint16_t entry_port() const noexcept { return ports_.entry; }

    [[nodiscard]] std::vector<ObservedProviderRequest> observed() const { return fixture_->observed(); }
    [[nodiscard]] std::vector<ObservedDetectorRequest> observed_detector() const {
        return fixture_->observed_detector();
    }

    [[nodiscard]] bool wait_for_detector_calls(std::size_t count) const {
        for (std::size_t i = 0; i < 5000; ++i) {
            if (fixture_->observed_detector().size() >= count) {
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }
    [[nodiscard]] std::vector<ObservedRateLimitRequest> observed_rate_limits() const {
        return fixture_->observed_rate_limits();
    }

    [[nodiscard]] bool wait_for_rate_limit_requests(std::size_t count) const {
        for (std::size_t i = 0; i < 5000; ++i) {
            if (fixture_->observed_rate_limits().size() >= count) {
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    [[nodiscard]] bool wait_for_cat_frame(std::string_view first, std::string_view second = {}) const {
        for (std::size_t i = 0; i < 5000; ++i) {
            if (fixture_->cat_frame_contains(first, second)) {
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    [[nodiscard]] bool cat_frame_contains(std::string_view first, std::string_view second = {}) const {
        return fixture_->cat_frame_contains(first, second);
    }

    [[nodiscard]] int entry_calls() const noexcept { return fixture_->entry_calls(); }
    [[nodiscard]] int completed_entry_calls() const noexcept { return fixture_->completed_entry_calls(); }
    [[nodiscard]] int failing_provider_calls() const noexcept { return fixture_->failing_provider_calls(); }
    [[nodiscard]] std::string rendezvous_route_key() const { return std::string(fixture_->rendezvous_route_key()); }

    [[nodiscard]] bool wait_for_provider_pause() const noexcept {
        for (std::size_t i = 0; i < 5000; ++i) {
            if (fixture_->provider_paused()) {
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    void release_provider() noexcept { fixture_->release_provider(); }

    [[nodiscard]] bool stop_entry() {
        auto promise = std::make_shared<std::promise<void>>();
        auto future = promise->get_future();
        fiber::async::spawn(group_.at(0), [this, promise]() -> fiber::async::DetachedTask {
            fixture_->stop_entry();
            promise->set_value();
            co_return;
        });
        return future.wait_for(5s) == std::future_status::ready;
    }

    [[nodiscard]] bool wait_for_completed_entry_calls(int count) const noexcept {
        for (std::size_t i = 0; i < 5000; ++i) {
            if (fixture_->completed_entry_calls() >= count) {
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    [[nodiscard]] bool wait_for_audit_records(std::uint64_t count) const noexcept {
        for (std::size_t i = 0; i < 5000; ++i) {
            fiber::log::LoggerManager::global().flush();
#if AI_SERVER_AUDIT_HTTP
            if (fixture_->audit_batches().size() >= count) {
#else
            if (fiber::log::LoggerManager::global().appender_stats(audit_appender_id_).written_records >= count) {
#endif
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    [[nodiscard]] std::string audit_contents() const {
        fiber::log::LoggerManager::global().flush();
#if AI_SERVER_AUDIT_HTTP
        std::string result;
        for (const auto &batch: fixture_->audit_batches())
            result += batch + "\n";
        return result;
#else
        std::ifstream input(audit_path_, std::ios::binary);
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
#endif
    }

    [[nodiscard]] fiber::log::AppenderStats audit_stats() const noexcept {
        fiber::log::LoggerManager::global().flush();
        return fiber::log::LoggerManager::global().appender_stats(audit_appender_id_);
    }

    bool token_available(std::string token_name, std::chrono::seconds after) {
        std::promise<bool> promise;
        auto future = promise.get_future();
        fiber::async::spawn(group_.at(0), [this, token_name = std::move(token_name), after, &promise]() mutable {
            return fixture_->token_available(std::move(token_name), after, &promise);
        });
        return future.wait_for(5s) == std::future_status::ready && future.get();
    }

    fiber::common::IoResult<std::string> settlement_metrics() {
        std::promise<fiber::common::IoResult<std::string>> promise;
        auto future = promise.get_future();
        fiber::async::spawn(group_.at(0),
                            [this, &promise]() { return fixture_->collect_settlement_metrics(&promise); });
        if (future.wait_for(5s) != std::future_status::ready) {
            return std::unexpected(fiber::common::IoErr::TimedOut);
        }
        return future.get();
    }

private:
    fiber::event::EventLoopGroup group_{1};
    std::string audit_path_;
    std::unique_ptr<ProxyFixture> fixture_;
    FixturePorts ports_;
    fiber::log::AppenderId audit_appender_id_ = fiber::log::kInvalidAppenderId;
    bool groups_started_ = false;
    bool logging_started_ = false;
};

} // namespace

#endif
