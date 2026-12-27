#pragma once

#include "dwe/world/RegionMigrationCoordinator.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <optional>
#include <vector>

namespace dwe::world {

enum class RegionRoutingBootstrapState : std::uint8_t {
    NotStarted,
    Reconciling,
    Ready,
    Failed
};

enum class RegionRoutingBootstrapFailure : std::uint8_t {
    None,
    AuthorityReadFailed,
    InvalidPage,
    AuthorityChanged,
    RejectedLease
};

struct RegionRoutingBootstrapConfig {
    std::size_t page_size{256};
    std::size_t max_pages_per_advance{4};
    std::size_t max_rejected_region_samples{64};
};

struct RegionRoutingBootstrapStatus {
    RegionRoutingBootstrapState state{RegionRoutingBootstrapState::NotStarted};
    RegionRoutingBootstrapFailure failure{RegionRoutingBootstrapFailure::None};
    RegionID next_after{};
    std::size_t pages_processed{0};
    std::size_t leases_processed{0};
    std::size_t leases_reconciled{0};
    std::size_t rejected_leases{0};
    std::vector<RegionID> rejected_region_samples;

    bool ready() const noexcept {
        return state == RegionRoutingBootstrapState::Ready;
    }
};

// Drives bounded startup reconciliation without monopolizing the host thread.
// The host must keep region-serving admission closed until status().ready() is true.
// A Ready result means every lease in the completed scan was reconciled against one
// registry revision and that revision was rechecked immediately before readiness. This is a
// point-in-time fence, not a lock: mutations may still happen afterwards, so serving paths must
// continue checking the live lease. The host must keep admission closed on AuthorityChanged and
// retry a full pass. Backing stores must capture page revisions atomically and increment them
// for every successful lease mutation. Failed scans remain fail-closed. start()
// resets the cursor, revision fence, and counters for a fresh pass.
class RegionRoutingBootstrap {
public:
    explicit RegionRoutingBootstrap(RegionMigrationCoordinator& coordinator,
                                    RegionRoutingBootstrapConfig config = {})
        : coordinator_(coordinator), config_(config) {
        if (config_.page_size == 0 || config_.page_size > kMaxRegionAuthorityPageSize ||
            config_.max_pages_per_advance == 0)
            throw std::invalid_argument("invalid region routing bootstrap limits");
    }

    void start() {
        status_ = {};
        authority_revision_.reset();
        status_.state = RegionRoutingBootstrapState::Reconciling;
    }

    const RegionRoutingBootstrapStatus& advance() {
        if (status_.state != RegionRoutingBootstrapState::Reconciling)
            return status_;

        for (std::size_t page_index = 0;
             page_index < config_.max_pages_per_advance &&
             status_.state == RegionRoutingBootstrapState::Reconciling;
             ++page_index) {
            const auto page = coordinator_.reconcile_page(status_.next_after,
                                                           config_.page_size,
                                                           authority_revision_);
            if (!page) {
                fail(RegionRoutingBootstrapFailure::AuthorityReadFailed);
                break;
            }
            if (page->authority_changed) {
                fail(RegionRoutingBootstrapFailure::AuthorityChanged);
                break;
            }
            if (page->processed > config_.page_size ||
                page->reconciled > page->processed ||
                page->rejected_regions.size() != page->processed - page->reconciled ||
                (page->processed != 0 &&
                 page->next_after.value <= status_.next_after.value) ||
                (page->has_more && page->processed == 0)) {
                fail(RegionRoutingBootstrapFailure::InvalidPage);
                break;
            }

            if (authority_revision_ &&
                *authority_revision_ != page->authority_revision) {
                fail(RegionRoutingBootstrapFailure::AuthorityChanged);
                break;
            }
            authority_revision_ = page->authority_revision;

            ++status_.pages_processed;
            status_.leases_processed += page->processed;
            status_.leases_reconciled += page->reconciled;
            status_.rejected_leases += page->rejected_regions.size();
            const auto remaining_samples =
                config_.max_rejected_region_samples - status_.rejected_region_samples.size();
            const auto sample_count = std::min(remaining_samples,
                                               page->rejected_regions.size());
            status_.rejected_region_samples.insert(
                status_.rejected_region_samples.end(),
                page->rejected_regions.begin(),
                page->rejected_regions.begin() + static_cast<std::ptrdiff_t>(sample_count));
            status_.next_after = page->next_after;

            if (!page->has_more) {
                if (status_.rejected_leases != 0) {
                    fail(RegionRoutingBootstrapFailure::RejectedLease);
                } else if (!coordinator_.is_authority_revision_current(
                               page->authority_revision)) {
                    fail(RegionRoutingBootstrapFailure::AuthorityChanged);
                } else {
                    status_.state = RegionRoutingBootstrapState::Ready;
                }
            }
        }
        return status_;
    }

    const RegionRoutingBootstrapStatus& status() const noexcept { return status_; }

private:
    void fail(RegionRoutingBootstrapFailure failure) noexcept {
        status_.failure = failure;
        status_.state = RegionRoutingBootstrapState::Failed;
    }

    RegionMigrationCoordinator& coordinator_;
    RegionRoutingBootstrapConfig config_;
    RegionRoutingBootstrapStatus status_;
    std::optional<std::uint64_t> authority_revision_;
};

} // namespace dwe::world
