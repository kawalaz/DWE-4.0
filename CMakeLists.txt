cmake_minimum_required(VERSION 3.20)
project(DWEFoundation VERSION 0.9.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(DWE_WITH_GNS "Build the EXPERIMENTAL GameNetworkingSockets transport adapter (needs the library)" OFF)
option(DWE_WITH_MTLS "Build the optional OpenSSL mutual-TLS server identity adapter" OFF)
option(DWE_WITH_POSTGRESQL "Build the optional PostgreSQL region authority store (needs libpq)" OFF)
option(DWE_ENABLE_EXPERIMENTAL_MTLS_SEPARATE_PROCESS_TESTS "Build the experimental process-to-process mTLS integration test" OFF)

if(MSVC)
    add_compile_options(/W4 /permissive- /EHsc)
else()
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()

find_package(Threads REQUIRED)

# ---------------------------------------------------------------- libraries
add_library(dwe_core
    engine/core/src/Packet.cpp
    engine/core/src/Crypto.cpp
    engine/core/src/SecretFile.cpp
)
target_include_directories(dwe_core PUBLIC engine/core/include)
if(WIN32)
    target_link_libraries(dwe_core PUBLIC bcrypt)
endif()

add_library(dwe_network
    engine/network/src/UdpSocket.cpp
    engine/network/src/TcpSocket.cpp
    engine/network/src/UdpTransport.cpp
    engine/network/src/Authenticator.cpp
    engine/network/src/ReliableChannel.cpp
    engine/network/src/ChannelManager.cpp
    engine/network/src/RateLimiter.cpp
    engine/network/src/ConnectionManager.cpp
    engine/network/src/SimulatedNetwork.cpp
    engine/network/src/Server.cpp
    engine/network/src/ClientConnection.cpp
    engine/network/src/TransportFactory.cpp
)
target_include_directories(dwe_network PUBLIC engine/network/include)
target_link_libraries(dwe_network PUBLIC dwe_core)

if(WIN32)
    target_link_libraries(dwe_network PUBLIC ws2_32)
    target_compile_definitions(dwe_network PUBLIC NOMINMAX)
endif()

if(DWE_WITH_GNS)
    # Experimental and untested against the real library: see docs/decisions/ADR-0004-gns-adapter.md.
    find_package(GameNetworkingSockets CONFIG REQUIRED)
    target_sources(dwe_network PRIVATE engine/network/src/GnsTransport.cpp)
    target_compile_definitions(dwe_network PUBLIC DWE_WITH_GNS=1)
    if(TARGET GameNetworkingSockets::GameNetworkingSockets)
        target_link_libraries(dwe_network PUBLIC GameNetworkingSockets::GameNetworkingSockets)
    elseif(TARGET GameNetworkingSockets::shared)
        target_link_libraries(dwe_network PUBLIC GameNetworkingSockets::shared)
    elseif(TARGET GameNetworkingSockets::GameNetworkingSockets_s)
        target_link_libraries(dwe_network PUBLIC GameNetworkingSockets::GameNetworkingSockets_s)
    else()
        message(FATAL_ERROR "GameNetworkingSockets was found but exports none of the expected targets")
    endif()
endif()

# ---------------------------------------------------------- world replication
add_library(dwe_world INTERFACE)
target_include_directories(dwe_world INTERFACE engine/world/include)
target_link_libraries(dwe_world INTERFACE dwe_network)

# --------------------------------------------------- durable region authority
if(DWE_WITH_POSTGRESQL)
    find_package(PostgreSQL REQUIRED)
    add_library(dwe_postgresql engine/world/src/PostgreSqlRegionAuthorityStore.cpp)
    target_include_directories(dwe_postgresql PUBLIC engine/world/include)
    target_link_libraries(dwe_postgresql PUBLIC dwe_world PostgreSQL::PostgreSQL)
    add_executable(dwe_postgresql_region_authority_integration_tests
        tests/integration/PostgreSqlRegionAuthorityIntegrationTests.cpp)
    target_link_libraries(dwe_postgresql_region_authority_integration_tests PRIVATE dwe_postgresql Threads::Threads)
    add_test(NAME dwe_postgresql_region_authority_integration_tests
        COMMAND dwe_postgresql_region_authority_integration_tests)
    set_tests_properties(dwe_postgresql_region_authority_integration_tests PROPERTIES TIMEOUT 60)
endif()

# --------------------------------------------------------- server control plane
if(DWE_WITH_MTLS)
    find_package(OpenSSL 1.1.1 REQUIRED COMPONENTS SSL Crypto)
    add_library(dwe_mtls
        engine/world/src/OpenSslMtlsPeerRegistry.cpp
        engine/world/src/OpenSslMtlsConnection.cpp
        engine/world/src/OpenSslMtlsControlChannel.cpp
        engine/world/src/OpenSslMtlsControlPlane.cpp
        engine/world/src/ControlPlaneService.cpp
        engine/world/src/OpenSslPlayerReconnectCredentialCrypto.cpp
    )
    target_include_directories(dwe_mtls PUBLIC engine/world/include)
    target_link_libraries(dwe_mtls PUBLIC dwe_world OpenSSL::SSL OpenSSL::Crypto Threads::Threads)

endif()

# --------------------------------------------------------------- programs
add_executable(dwe_server server/runtime/main.cpp)
target_link_libraries(dwe_server PRIVATE dwe_network)

add_executable(dwe_client client/console/main.cpp)
target_link_libraries(dwe_client PRIVATE dwe_network)

add_executable(dwe_token tools/token/main.cpp)
target_link_libraries(dwe_token PRIVATE dwe_network)

add_executable(dwe_loadgen tools/loadgen/main.cpp)
target_link_libraries(dwe_loadgen PRIVATE dwe_network Threads::Threads)

add_executable(dwe_replication_loadgen tools/replication_loadgen/main.cpp)
target_link_libraries(dwe_replication_loadgen PRIVATE dwe_world Threads::Threads)

# ------------------------------------------------------------------ tests
enable_testing()

if(DWE_WITH_MTLS)
    add_executable(dwe_mtls_tests tests/unit/OpenSslMtlsPeerRegistryTests.cpp)
    target_link_libraries(dwe_mtls_tests PRIVATE dwe_mtls)
    add_test(NAME dwe_mtls_tests COMMAND dwe_mtls_tests)

    add_executable(dwe_openssl_reconnect_credential_crypto_tests tests/unit/OpenSslPlayerReconnectCredentialCryptoTests.cpp)
    target_link_libraries(dwe_openssl_reconnect_credential_crypto_tests PRIVATE dwe_mtls)
    add_test(NAME dwe_openssl_reconnect_credential_crypto_tests COMMAND dwe_openssl_reconnect_credential_crypto_tests)

    add_executable(dwe_openssl_reconnect_v2_wire_tests tests/integration/OpenSslPlayerReconnectV2WireTests.cpp)
    target_link_libraries(dwe_openssl_reconnect_v2_wire_tests PRIVATE dwe_mtls)
    add_test(NAME dwe_openssl_reconnect_v2_wire_tests COMMAND dwe_openssl_reconnect_v2_wire_tests)

    add_executable(dwe_openssl_reconnect_two_server_tests tests/integration/OpenSslPlayerReconnectTwoServerTests.cpp)
    target_link_libraries(dwe_openssl_reconnect_two_server_tests PRIVATE dwe_mtls)
    add_test(NAME dwe_openssl_reconnect_two_server_tests COMMAND dwe_openssl_reconnect_two_server_tests)
    set_tests_properties(dwe_openssl_reconnect_two_server_tests PROPERTIES TIMEOUT 30)

    add_executable(dwe_mtls_control_plane_tests tests/unit/OpenSslMtlsControlPlaneTests.cpp)
    target_link_libraries(dwe_mtls_control_plane_tests PRIVATE dwe_mtls)
    add_test(NAME dwe_mtls_control_plane_tests COMMAND dwe_mtls_control_plane_tests)

    # Keep process-based mTLS integration opt-in; it launches multiple OS processes.
    if(DWE_ENABLE_EXPERIMENTAL_MTLS_SEPARATE_PROCESS_TESTS)
        add_executable(dwe_mtls_separate_process_tests tests/integration/OpenSslMtlsSeparateProcessTests.cpp)
        target_link_libraries(dwe_mtls_separate_process_tests PRIVATE dwe_mtls)
        add_test(NAME dwe_mtls_separate_process_tests COMMAND dwe_mtls_separate_process_tests)
        # The test runs inbound and outbound multi-peer rotation scenarios sequentially.
        set_tests_properties(dwe_mtls_separate_process_tests PROPERTIES TIMEOUT 180)
    endif()

    add_executable(dwe_mtls_reconnect_policy_tests tests/unit/OutboundPeerReconnectPolicyTests.cpp)
    target_link_libraries(dwe_mtls_reconnect_policy_tests PRIVATE dwe_world)
    add_test(NAME dwe_mtls_reconnect_policy_tests COMMAND dwe_mtls_reconnect_policy_tests)

    add_executable(dwe_mtls_control_plane_service_tests tests/unit/ControlPlaneServiceTests.cpp)
    target_link_libraries(dwe_mtls_control_plane_service_tests PRIVATE dwe_mtls)
    add_test(NAME dwe_mtls_control_plane_service_tests COMMAND dwe_mtls_control_plane_service_tests)

    add_executable(dwe_mtls_heartbeat_tests tests/unit/ControlPlaneHeartbeatTests.cpp)
    target_link_libraries(dwe_mtls_heartbeat_tests PRIVATE dwe_mtls)
    add_test(NAME dwe_mtls_heartbeat_tests COMMAND dwe_mtls_heartbeat_tests)

    add_executable(dwe_region_handoff_control_plane_dispatcher_tests tests/unit/RegionHandoffControlPlaneDispatcherTests.cpp)
    target_link_libraries(dwe_region_handoff_control_plane_dispatcher_tests PRIVATE dwe_mtls)
    add_test(NAME dwe_region_handoff_control_plane_dispatcher_tests COMMAND dwe_region_handoff_control_plane_dispatcher_tests)

    add_executable(dwe_region_handoff_world_thread_bridge_tests tests/unit/RegionHandoffWorldThreadBridgeTests.cpp)
    target_link_libraries(dwe_region_handoff_world_thread_bridge_tests PRIVATE dwe_mtls)
    add_test(NAME dwe_region_handoff_world_thread_bridge_tests COMMAND dwe_region_handoff_world_thread_bridge_tests)

    add_executable(dwe_region_handoff_world_thread_registry_tests tests/unit/RegionHandoffWorldThreadRegistryTests.cpp)
    target_link_libraries(dwe_region_handoff_world_thread_registry_tests PRIVATE dwe_mtls)
    add_test(NAME dwe_region_handoff_world_thread_registry_tests COMMAND dwe_region_handoff_world_thread_registry_tests)

    add_executable(dwe_player_reconnect_control_plane_dispatcher_tests tests/unit/PlayerReconnectControlPlaneDispatcherTests.cpp)
    target_link_libraries(dwe_player_reconnect_control_plane_dispatcher_tests PRIVATE dwe_mtls)
    add_test(NAME dwe_player_reconnect_control_plane_dispatcher_tests COMMAND dwe_player_reconnect_control_plane_dispatcher_tests)
endif()

add_executable(dwe_tests tests/unit/PacketTests.cpp)
target_link_libraries(dwe_tests PRIVATE dwe_core)
add_test(NAME dwe_tests COMMAND dwe_tests)

add_executable(dwe_sequence_tests tests/unit/SequenceTests.cpp)
target_link_libraries(dwe_sequence_tests PRIVATE dwe_core)
add_test(NAME dwe_sequence_tests COMMAND dwe_sequence_tests)

add_executable(dwe_crypto_tests tests/unit/CryptoTests.cpp)
target_link_libraries(dwe_crypto_tests PRIVATE dwe_core)
add_test(NAME dwe_crypto_tests COMMAND dwe_crypto_tests)

add_executable(dwe_cli_tests tests/unit/CliTests.cpp)
target_link_libraries(dwe_cli_tests PRIVATE dwe_core)
add_test(NAME dwe_cli_tests COMMAND dwe_cli_tests)

add_executable(dwe_reliable_tests tests/unit/ReliableChannelTests.cpp)
target_link_libraries(dwe_reliable_tests PRIVATE dwe_network)
add_test(NAME dwe_reliable_tests COMMAND dwe_reliable_tests)

add_executable(dwe_auth_tests tests/unit/AuthenticatorTests.cpp)
target_link_libraries(dwe_auth_tests PRIVATE dwe_network)
add_test(NAME dwe_auth_tests COMMAND dwe_auth_tests)

add_executable(dwe_admission_tests tests/unit/AdmissionResilienceTests.cpp)
target_link_libraries(dwe_admission_tests PRIVATE dwe_network)
add_test(NAME dwe_admission_tests COMMAND dwe_admission_tests)

add_executable(dwe_keys_tests tests/unit/KeyManagementTests.cpp)
target_link_libraries(dwe_keys_tests PRIVATE dwe_network)
add_test(NAME dwe_keys_tests COMMAND dwe_keys_tests)

add_executable(dwe_channel_tests tests/unit/ChannelManagerTests.cpp)
target_link_libraries(dwe_channel_tests PRIVATE dwe_network)
add_test(NAME dwe_channel_tests COMMAND dwe_channel_tests)

add_executable(dwe_ratelimit_tests tests/unit/RateLimiterTests.cpp)
target_link_libraries(dwe_ratelimit_tests PRIVATE dwe_network)
add_test(NAME dwe_ratelimit_tests COMMAND dwe_ratelimit_tests)

add_executable(dwe_simnet_tests tests/unit/SimulatedNetworkTests.cpp)
target_link_libraries(dwe_simnet_tests PRIVATE dwe_network)
add_test(NAME dwe_simnet_tests COMMAND dwe_simnet_tests)

add_executable(dwe_network_tests tests/unit/UdpSocketTests.cpp)
target_link_libraries(dwe_network_tests PRIVATE dwe_network)
add_test(NAME dwe_network_tests COMMAND dwe_network_tests)

add_executable(dwe_tcp_socket_tests tests/unit/TcpSocketTests.cpp)
target_link_libraries(dwe_tcp_socket_tests PRIVATE dwe_network Threads::Threads)
add_test(NAME dwe_tcp_socket_tests COMMAND dwe_tcp_socket_tests)
set_tests_properties(dwe_tcp_socket_tests PROPERTIES TIMEOUT 15)

add_executable(dwe_connection_tests tests/unit/ConnectionManagerTests.cpp)
target_link_libraries(dwe_connection_tests PRIVATE dwe_network)
add_test(NAME dwe_connection_tests COMMAND dwe_connection_tests)

add_executable(dwe_reliability_tests tests/integration/ReliabilityTests.cpp)
target_link_libraries(dwe_reliability_tests PRIVATE dwe_network)
add_test(NAME dwe_reliability_tests COMMAND dwe_reliability_tests)

add_executable(dwe_security_tests tests/integration/SecurityTests.cpp)
target_link_libraries(dwe_security_tests PRIVATE dwe_network)
add_test(NAME dwe_security_tests COMMAND dwe_security_tests)

add_executable(dwe_resilience_tests tests/integration/ResilienceTests.cpp)
target_link_libraries(dwe_resilience_tests PRIVATE dwe_network)
add_test(NAME dwe_resilience_tests COMMAND dwe_resilience_tests)

add_executable(dwe_integration_tests tests/integration/ConnectionFlowTests.cpp)
target_link_libraries(dwe_integration_tests PRIVATE dwe_network)
add_test(NAME dwe_integration_tests COMMAND dwe_integration_tests)

add_executable(dwe_transport_contract tests/integration/TransportContractTests.cpp)
target_link_libraries(dwe_transport_contract PRIVATE dwe_network)
add_test(NAME dwe_transport_contract COMMAND dwe_transport_contract)

# Small end-to-end load run: 200 clients through a lossy, duplicating, reordering simulated network.
# Fails (non-zero exit) if any reliable message is lost, duplicated or reordered.
add_test(NAME dwe_loadgen_smoke
    COMMAND dwe_loadgen --mode sim --clients 200 --duration 5 --loss 0.1 --latency 30 --jitter 10 --dup 0.05 --reorder 0.2)

# Same, with signed-token logins and 20 000 forged Hello packets per second from random source addresses.
# Fails if the flood creates a session, or if any reliable message is lost, duplicated or reordered.
add_test(NAME dwe_loadgen_smoke_auth
    COMMAND dwe_loadgen --mode sim --clients 100 --duration 4 --auth --spoof-flood 20000 --loss 0.1 --latency 30 --jitter 10 --dup 0.05 --reorder 0.2)

# Exercise the real loopback UDP DWRP path in CI with a small deterministic workload.
add_test(NAME dwe_replication_loadgen_smoke
    COMMAND dwe_replication_loadgen --clients 8 --entities 32 --ticks 3 --timeout 10)

set_tests_properties(dwe_reliability_tests dwe_security_tests dwe_resilience_tests dwe_integration_tests dwe_transport_contract dwe_loadgen_smoke dwe_loadgen_smoke_auth
    PROPERTIES TIMEOUT 180)

add_executable(dwe_world_replication_tests tests/unit/WorldReplicationTests.cpp)
target_link_libraries(dwe_world_replication_tests PRIVATE dwe_world)
add_test(NAME dwe_world_replication_tests COMMAND dwe_world_replication_tests)

add_executable(dwe_region_replication_publication_tests tests/unit/RegionReplicationPublicationTests.cpp)
target_link_libraries(dwe_region_replication_publication_tests PRIVATE dwe_world)
add_test(NAME dwe_region_replication_publication_tests COMMAND dwe_region_replication_publication_tests)

add_executable(dwe_replication_wire_tests tests/unit/ReplicationWireTests.cpp)
target_link_libraries(dwe_replication_wire_tests PRIVATE dwe_world)
add_test(NAME dwe_replication_wire_tests COMMAND dwe_replication_wire_tests)

add_executable(dwe_replication_receiver_tests tests/unit/ReplicationClientReceiverTests.cpp)
target_link_libraries(dwe_replication_receiver_tests PRIVATE dwe_world)
add_test(NAME dwe_replication_receiver_tests COMMAND dwe_replication_receiver_tests)

add_executable(dwe_replication_control_tests tests/unit/ReplicationControlTests.cpp)
target_link_libraries(dwe_replication_control_tests PRIVATE dwe_world)
add_test(NAME dwe_replication_control_tests COMMAND dwe_replication_control_tests)

add_executable(dwe_replication_load_metrics_tests tests/unit/ReplicationLoadMetricsTests.cpp)
target_link_libraries(dwe_replication_load_metrics_tests PRIVATE dwe_world)
add_test(NAME dwe_replication_load_metrics_tests COMMAND dwe_replication_load_metrics_tests)

add_executable(dwe_replication_transport_tests tests/integration/ReplicationTransportTests.cpp)
target_link_libraries(dwe_replication_transport_tests PRIVATE dwe_world)
add_test(NAME dwe_replication_transport_tests COMMAND dwe_replication_transport_tests)
set_tests_properties(dwe_replication_transport_tests PROPERTIES TIMEOUT 30)

add_executable(dwe_region_replication_transport_tests tests/integration/RegionReplicationTransportTests.cpp)
target_link_libraries(dwe_region_replication_transport_tests PRIVATE dwe_world)
add_test(NAME dwe_region_replication_transport_tests COMMAND dwe_region_replication_transport_tests)
set_tests_properties(dwe_region_replication_transport_tests PROPERTIES TIMEOUT 30)

add_executable(dwe_region_replication_client_dispatcher_tests tests/integration/RegionReplicationClientDispatcherTests.cpp)
target_link_libraries(dwe_region_replication_client_dispatcher_tests PRIVATE dwe_world)
add_test(NAME dwe_region_replication_client_dispatcher_tests COMMAND dwe_region_replication_client_dispatcher_tests)
set_tests_properties(dwe_region_replication_client_dispatcher_tests PROPERTIES TIMEOUT 30)
set_tests_properties(dwe_replication_loadgen_smoke PROPERTIES TIMEOUT 60)


add_executable(dwe_world_region_directory_tests tests/unit/WorldRegionDirectoryTests.cpp)
target_link_libraries(dwe_world_region_directory_tests PRIVATE dwe_world)
add_test(NAME dwe_world_region_directory_tests COMMAND dwe_world_region_directory_tests)


add_executable(dwe_region_migration_coordinator_tests tests/unit/RegionMigrationCoordinatorTests.cpp)
target_link_libraries(dwe_region_migration_coordinator_tests PRIVATE dwe_world)
add_test(NAME dwe_region_migration_coordinator_tests COMMAND dwe_region_migration_coordinator_tests)

add_executable(dwe_region_entity_mutation_service_tests tests/unit/RegionEntityMutationServiceTests.cpp)
target_link_libraries(dwe_region_entity_mutation_service_tests PRIVATE dwe_world)
add_test(NAME dwe_region_entity_mutation_service_tests COMMAND dwe_region_entity_mutation_service_tests)

add_executable(dwe_region_state_transfer_tests tests/unit/RegionStateTransferTests.cpp)
target_link_libraries(dwe_region_state_transfer_tests PRIVATE dwe_world)
add_test(NAME dwe_region_state_transfer_tests COMMAND dwe_region_state_transfer_tests)

add_executable(dwe_region_handoff_coordinator_tests tests/unit/RegionHandoffCoordinatorTests.cpp)
target_link_libraries(dwe_region_handoff_coordinator_tests PRIVATE dwe_world)
add_test(NAME dwe_region_handoff_coordinator_tests COMMAND dwe_region_handoff_coordinator_tests)

add_executable(dwe_region_handoff_journal_tests tests/unit/RegionHandoffJournalTests.cpp)
target_link_libraries(dwe_region_handoff_journal_tests PRIVATE dwe_world)
add_test(NAME dwe_region_handoff_journal_tests COMMAND dwe_region_handoff_journal_tests)

add_executable(dwe_region_replication_interest_registry_tests tests/unit/RegionReplicationInterestRegistryTests.cpp)
target_link_libraries(dwe_region_replication_interest_registry_tests PRIVATE dwe_world)
add_test(NAME dwe_region_replication_interest_registry_tests COMMAND dwe_region_replication_interest_registry_tests)

add_executable(dwe_player_region_assignment_store_tests tests/unit/PlayerRegionAssignmentStoreTests.cpp)
target_link_libraries(dwe_player_region_assignment_store_tests PRIVATE dwe_world)
add_test(NAME dwe_player_region_assignment_store_tests COMMAND dwe_player_region_assignment_store_tests)

add_executable(dwe_player_reconnect_resolver_tests tests/unit/PlayerReconnectResolverTests.cpp)
target_link_libraries(dwe_player_reconnect_resolver_tests PRIVATE dwe_world)
add_test(NAME dwe_player_reconnect_resolver_tests COMMAND dwe_player_reconnect_resolver_tests)

add_executable(dwe_player_reconnect_control_plane_tests tests/unit/PlayerReconnectControlPlaneTests.cpp)
target_link_libraries(dwe_player_reconnect_control_plane_tests PRIVATE dwe_world)
add_test(NAME dwe_player_reconnect_control_plane_tests COMMAND dwe_player_reconnect_control_plane_tests)
add_executable(dwe_player_reconnect_control_plane_v2_tests tests/unit/PlayerReconnectControlPlaneV2Tests.cpp)
target_link_libraries(dwe_player_reconnect_control_plane_v2_tests PRIVATE dwe_world)
add_test(NAME dwe_player_reconnect_control_plane_v2_tests COMMAND dwe_player_reconnect_control_plane_v2_tests)

add_executable(dwe_player_reconnect_control_plane_v2_adapter_tests tests/unit/PlayerReconnectControlPlaneV2AdapterTests.cpp)
target_link_libraries(dwe_player_reconnect_control_plane_v2_adapter_tests PRIVATE dwe_world)
add_test(NAME dwe_player_reconnect_control_plane_v2_adapter_tests COMMAND dwe_player_reconnect_control_plane_v2_adapter_tests)

add_executable(dwe_player_reconnect_two_server_tests tests/integration/PlayerReconnectTwoServerTests.cpp)
target_link_libraries(dwe_player_reconnect_two_server_tests PRIVATE dwe_world)
add_test(NAME dwe_player_reconnect_two_server_tests COMMAND dwe_player_reconnect_two_server_tests)

add_executable(dwe_player_reconnect_credential_tests tests/unit/PlayerReconnectCredentialTests.cpp)
target_link_libraries(dwe_player_reconnect_credential_tests PRIVATE dwe_world)
add_test(NAME dwe_player_reconnect_credential_tests COMMAND dwe_player_reconnect_credential_tests)

add_executable(dwe_region_handoff_wire_tests tests/unit/RegionHandoffWireTests.cpp)
target_link_libraries(dwe_region_handoff_wire_tests PRIVATE dwe_world)
add_test(NAME dwe_region_handoff_wire_tests COMMAND dwe_region_handoff_wire_tests)

add_executable(dwe_server_control_frame_tests tests/unit/ServerControlFrameTests.cpp)
target_link_libraries(dwe_server_control_frame_tests PRIVATE dwe_world)
add_test(NAME dwe_server_control_frame_tests COMMAND dwe_server_control_frame_tests)
