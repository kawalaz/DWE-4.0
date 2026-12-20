#pragma once

#include "dwe/world/AuthenticatedServerTransport.h"
#include "dwe/world/ServerControlFrame.h"

#include <cstdint>
#include <string>

namespace dwe::world {

enum class ControlPlaneFailureReason : std::uint8_t {
    None, TcpConnect, TcpConnectTimeout, TlsHandshake, TlsHandshakeTimeout,
    HeartbeatTimeout, CertificateVerification, PeerCertificate, PeerIdentity,
    Protocol, TransportClosed, ResourceLimit, Unknown, AdministrativeShutdown
};

enum class ControlPlaneServiceEventKind : std::uint8_t {
    PeerAuthenticated, FrameReceived, PeerDisconnected, PeerConnectFailed,
    CommandRejected, WorkerFailed, PeerRemoved, TlsContextsRotated,
    PeerRetirementStarted, PeerRetired
};

struct ControlPlaneServiceEvent {
    ControlPlaneServiceEventKind kind{ControlPlaneServiceEventKind::CommandRejected};
    dwe::core::SessionId session{0};
    ServerID server{};
    ServerControlFrame frame{};
    std::string message;
    bool retryable{false};
    ControlPlaneFailureReason failure_reason{ControlPlaneFailureReason::None};
    int ssl_error{0};
    int native_error{0};
    unsigned long openssl_error{0};
    long certificate_verify_result{0};
};

} // namespace dwe::world
