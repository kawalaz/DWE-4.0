#pragma once

#include "dwe/world/WorldReplication.h"

#include <string>

namespace dwe::world {

// Optional libpq-backed implementation of the shared, durable region authority
// contract. Each operation owns its connection; callers may safely share this
// object across threads. PostgreSQL must be reachable by every server process.
// The connection string may use libpq keyword syntax or a PostgreSQL URI. A
// five-second connect_timeout is applied unless the caller explicitly supplies one.
class PostgreSqlRegionAuthorityStore final : public IRegionAuthorityStore {
public:
    explicit PostgreSqlRegionAuthorityStore(std::string connection_string);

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
};

} // namespace dwe::world
