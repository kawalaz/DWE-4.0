#pragma once

#include "dwe/world/WorldReplication.h"

#include <chrono>
#include <string>

namespace dwe::world {

// Optional libpq-backed implementation of the shared, durable region authority
// contract. Each operation owns its connection; callers may safely share this
// object across threads. PostgreSQL must be reachable by every server process.
// The connection string may use libpq keyword syntax or a PostgreSQL URI. A
// five-second connect_timeout is applied unless the caller explicitly supplies one.
// A false mutation result can be ambiguous if the connection is lost around COMMIT; callers
// must resolve uncertain outcomes with an authoritative lease() read before retrying a transfer.
struct PostgreSqlRegionAuthorityStoreOptions {
    // Per-statement execution bound and per-lock wait bound. Values must be in
    // [0, INT_MAX] milliseconds; zero disables a bound. Invalid values fail closed.
    std::chrono::milliseconds statement_timeout{5000};
    std::chrono::milliseconds lock_timeout{2000};
};

class PostgreSqlRegionAuthorityStore final : public IRegionAuthorityStore {
public:
    explicit PostgreSqlRegionAuthorityStore(
        std::string connection_string,
        PostgreSqlRegionAuthorityStoreOptions options = {});

    bool assign(RegionID region, ServerID owner) override;
    bool can_transfer(RegionID region, ServerID expected_owner,
                      std::uint64_t expected_epoch, ServerID next_owner) const override;
    bool transfer(RegionID region, ServerID expected_owner,
                  std::uint64_t expected_epoch, ServerID next_owner) override;
    std::optional<RegionLease> lease(RegionID region) const override;
    bool is_revision_current(std::uint64_t expected_revision) const override;
    std::optional<RegionAuthorityPage> list_leases_after(
        RegionID after_region, std::size_t limit) const override;

private:
    std::string connection_string_;
    PostgreSqlRegionAuthorityStoreOptions options_;
};

} // namespace dwe::world
