-- PostgreSQL schema for the shared durable region-authority registry.
-- The adapter must update the singleton revision row and lease row in the same
-- transaction. Do not expose success until COMMIT has completed.
--
-- Numeric(20,0) is used instead of BIGINT because the C++ identifiers,
-- ownership epochs and registry revision are uint64_t values.
CREATE TABLE IF NOT EXISTS dwe_region_authority_revision (
    singleton_id SMALLINT PRIMARY KEY CHECK (singleton_id = 1),
    revision NUMERIC(20, 0) NOT NULL
        CHECK (revision >= 0 AND revision <= 18446744073709551615)
);

INSERT INTO dwe_region_authority_revision (singleton_id, revision)
VALUES (1, 0)
ON CONFLICT (singleton_id) DO NOTHING;

CREATE TABLE IF NOT EXISTS dwe_region_authority_lease (
    region_id NUMERIC(20, 0) PRIMARY KEY
        CHECK (region_id >= 1 AND region_id <= 18446744073709551615),
    owner_server_id NUMERIC(20, 0) NOT NULL
        CHECK (owner_server_id >= 1 AND owner_server_id <= 18446744073709551615),
    ownership_epoch NUMERIC(20, 0) NOT NULL
        CHECK (ownership_epoch >= 1 AND ownership_epoch <= 18446744073709551615)
);

-- Required adapter transaction protocol:
-- 1. Lock the singleton revision row FOR UPDATE before any lease mutation.
-- 2. Assign: inspect region_id; same owner is a no-op, conflicting owner fails;
--    absent row is inserted at epoch 1.
-- 3. Transfer: UPDATE the lease WHERE region_id, owner_server_id and
--    ownership_epoch equal the caller's expected tuple, setting the new owner
--    and epoch+1. Exactly one affected row is required.
-- 4. For a state-changing mutation, increment revision exactly once, refusing
--    UINT64_MAX, then COMMIT. Any failure rolls back both writes.
-- 5. For pagination, read revision and the bounded ordered keyset page under
--    one repeatable-read snapshot. Never read revision in a separate snapshot.
-- 6. All adapter inputs/outputs must be range-checked when converting between
--    NUMERIC and uint64_t; never use floating-point conversion.
