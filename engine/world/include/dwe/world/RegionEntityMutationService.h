#pragma once

#include "dwe/world/RegionRoutingAdmissionGate.h"
#include "dwe/world/WorldReplication.h"

#include <cmath>
#include <optional>

namespace dwe::world {

// Host-facing mutation boundary for region-owned entities. Calls must be serialized on
// the same world thread as EntityRegistry, SpatialHashGrid, routing, and authority updates.
// Raw EntityRegistry methods remain low-level primitives; authoritative host code must use
// this service (or an equivalent fenced storage transaction) for every region mutation.
class RegionEntityMutationService {
public:
    RegionEntityMutationService(const RegionRoutingAdmissionGate& gate,
                                EntityRegistry& entities,
                                SpatialHashGrid& spatial)
        : gate_(gate), entities_(entities), spatial_(spatial) {}

    std::optional<EntityID> create(RegionID region, ServerID owner,
                                   std::uint64_t expected_epoch, EntityType type,
                                   WorldID world, Vec3 position) {
        if (!valid(position)) return std::nullopt;

        EntityID created{};
        const bool committed = gate_.commit_if_authoritative(
            region, owner, expected_epoch,
            [&](RegionID, ServerID, std::uint64_t) {
                created = entities_.create(type, world, region, position);
                try {
                    spatial_.upsert(created, position);
                } catch (...) {
                    entities_.destroy(created);
                    created = {};
                    throw;
                }
                return true;
            });
        return committed && created ? std::optional<EntityID>{created} : std::nullopt;
    }

    bool update(RegionID region, ServerID owner, std::uint64_t expected_epoch,
                EntityID entity, Vec3 position, Vec3 velocity = {}) {
        if (!valid(position) || !valid(velocity)) return false;
        const auto* current = entities_.find(entity);
        if (!current || current->region != region) return false;
        const Vec3 previous_position = current->state.position;

        return gate_.commit_if_authoritative(
            region, owner, expected_epoch,
            [&](RegionID, ServerID, std::uint64_t) {
                // Update the spatial index first: a coordinate-validation failure must
                // not leave the authoritative entity state partially changed.
                spatial_.upsert(entity, position);
                if (entities_.update(entity, position, velocity)) return true;
                spatial_.upsert(entity, previous_position);
                return false;
            });
    }

    bool destroy(RegionID region, ServerID owner, std::uint64_t expected_epoch,
                 EntityID entity) {
        const auto* current = entities_.find(entity);
        if (!current || current->region != region) return false;
        const Vec3 previous_position = current->state.position;

        return gate_.commit_if_authoritative(
            region, owner, expected_epoch,
            [&](RegionID, ServerID, std::uint64_t) {
                spatial_.remove(entity);
                if (entities_.destroy(entity)) return true;
                spatial_.upsert(entity, previous_position);
                return false;
            });
    }

private:
    static bool valid(Vec3 value) noexcept {
        return std::isfinite(value.x) && std::isfinite(value.y) &&
               std::isfinite(value.z);
    }

    const RegionRoutingAdmissionGate& gate_;
    EntityRegistry& entities_;
    SpatialHashGrid& spatial_;
};

} // namespace dwe::world
