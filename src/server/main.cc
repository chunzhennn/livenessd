#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <memory>
#include <thread>

#include <grpcpp/security/server_credentials.h>
#include <grpcpp/server_builder.h>

#include "common/cli.h"
#include "common/config.h"
#include "common/logging.h"
#include "server/service.h"
#include "server/state_store.h"
#include "server/webhook.h"

namespace {
volatile std::sig_atomic_t stopping = 0;
void handleSignal(int) { stopping = 1; }

liveness::Event makeServerEvent(const char* type, const char* oldState, const char* newState) {
  liveness::Event event;
  event.id = liveness::newUuid();
  event.type = type;
  event.old_state = oldState;
  event.new_state = newState;
  event.timestamp_ms = liveness::unixTimeMs();
  return event;
}
}

int main(int argc, char** argv) {
  try {
    const auto commandLine = liveness::parseCommandLine(argc, argv, "livenessd");
    if (commandLine.help) return 0;
    auto loaded = liveness::loadServerConfig(commandLine.config_path);
    if (!loaded) {
      std::cerr << "livenessd: " << loaded.error().message << '\n';
      return 1;
    }
    const auto config = std::move(*loaded);
    if (commandLine.check_config) {
      std::cout << "Configuration is valid\n";
      return 0;
    }

    for (const auto& webhook : config.webhooks) {
      if (webhook.url.rfind("http://", 0) == 0) {
        LIVENESS_WARN("Webhook uses plaintext HTTP: ", webhook.url);
      }
      if (!webhook.verify_tls) {
        LIVENESS_WARN("Webhook TLS verification is disabled: ", webhook.url);
      }
    }
    liveness::StateStore store(config.limits);
    liveness::server::WebhookDispatcher webhooks(config.webhooks);
    liveness::server::AgentControlService service(config, store, webhooks);

    const auto privateKey = liveness::readTextFile(config.tls.private_key);
    const auto certificate = liveness::readTextFile(config.tls.certificate);
    const auto caCertificate = liveness::readTextFile(config.tls.ca_cert);
    if (!privateKey) throw std::runtime_error(privateKey.error().message);
    if (!certificate) throw std::runtime_error(certificate.error().message);
    if (!caCertificate) throw std::runtime_error(caCertificate.error().message);
    grpc::SslServerCredentialsOptions::PemKeyCertPair keyPair{*privateKey, *certificate};
    grpc::SslServerCredentialsOptions tls(GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY);
    tls.pem_root_certs = *caCertificate;
    tls.pem_key_cert_pairs.push_back(keyPair);

    grpc::ServerBuilder builder;
    builder.AddListeningPort(config.bind_address, grpc::SslServerCredentials(tls));
    builder.RegisterService(&service);
    builder.SetMaxReceiveMessageSize(16 * 1024 * 1024);
    builder.SetMaxSendMessageSize(16 * 1024 * 1024);
    auto server = builder.BuildAndStart();
    if (!server) throw std::runtime_error("cannot start gRPC server");
    webhooks.publish({makeServerEvent("server.started", "STARTING", "RUNNING")});
    LIVENESS_INFO("livenessd listening on ", config.listen_address);

    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);
    while (stopping == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      webhooks.publish(store.CheckTimeouts(config.heartbeat_timeout_ms));
    }
    service.beginShutdown();
    webhooks.publish({makeServerEvent("server.stopping", "RUNNING", "STOPPING")});
    // Mark agents offline so their heartbeat loops can exit before the shutdown
    // deadline; beginShutdown suppresses the resulting disconnect events.
    const std::int64_t shutdownAt = liveness::unixTimeMs();
    for (const auto& agent : store.GetSnapshot()) {
      if (agent.online) {
        (void)store.Disconnect(agent.agent_id, agent.session_id, shutdownAt);
      }
    }
    // The bare Shutdown() waits for every RPC handler to return, and an agent
    // keeps its bidirectional stream open until it notices the transport is
    // gone. Combined with systemd's shutdown timeout this made every restart
    // end in SIGKILL, which also skipped the webhook flush below. A bounded
    // deadline lets gRPC cancel the remaining handlers instead.
    server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(5));
    // A slow receiver must not block exit either: bound the flush, then join.
    const auto flushDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (webhooks.queued() > 0 && std::chrono::steady_clock::now() < flushDeadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    const auto undelivered = webhooks.queued();
    webhooks.stop();
    if (undelivered > 0) {
      LIVENESS_WARN("Dropped ", undelivered, " queued webhook events on shutdown");
    }
    LIVENESS_INFO("livenessd stopped");
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "livenessd: " << error.what() << '\n';
    return 1;
  }
}
