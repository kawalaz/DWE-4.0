#include "dwe/world/PostgreSqlRegionAuthorityStore.h"

#include <libpq-fe.h>

#include <charconv>
#include <limits>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

namespace dwe::world {
namespace {

using Connection = std::unique_ptr<PGconn, decltype(&PQfinish)>;
using Result = std::unique_ptr<PGresult, decltype(&PQclear)>;

Connection connect(const std::string& connection_string,
                   const PostgreSqlRegionAuthorityStoreOptions& timeout_options) {
    // PostgreSQL timeout GUCs are non-negative 32-bit millisecond values.
    // Reject invalid configuration before opening a network connection.
    constexpr auto max_timeout = std::numeric_limits<int>::max();
    const auto valid_timeout = [max_timeout](std::chrono::milliseconds value) {
        return value.count() >= 0 && value.count() <= max_timeout;
    };
    if (!valid_timeout(timeout_options.statement_timeout) ||
        !valid_timeout(timeout_options.lock_timeout))
        return Connection(nullptr, &PQfinish);

    // libpq accepts a NUL-terminated C string; reject embedded NUL bytes rather
    // than silently connecting with a truncated, potentially different target.
    if (connection_string.find('\0') != std::string::npos)
        return Connection(nullptr, &PQfinish);

    // Parse both libpq keyword strings and PostgreSQL URIs, preserving caller
    // options while supplying a bounded default for connection establishment.
    char* parse_error = nullptr;
    auto* options = PQconninfoParse(connection_string.c_str(), &parse_error);
    if (!options) {
        if (parse_error) PQfreemem(parse_error);
        return Connection(nullptr, &PQfinish);
    }

    std::vector<const char*> keywords;
    std::vector<const char*> values;
    bool has_connect_timeout = false;
    for (auto* option = options; option->keyword; ++option) {
        if (!option->val) continue;
        keywords.push_back(option->keyword);
        values.push_back(option->val);
        if (std::string_view(option->keyword) == "connect_timeout")
            has_connect_timeout = true;
    }
    if (!has_connect_timeout) {
        keywords.push_back("connect_timeout");
        values.push_back("5");
    }
    keywords.push_back(nullptr);
    values.push_back(nullptr);

    Connection connection(PQconnectdbParams(keywords.data(), values.data(), 0), &PQfinish);
    PQconninfoFree(options);
    if (!connection || PQstatus(connection.get()) != CONNECTION_OK)
        return Connection(nullptr, &PQfinish);

    // Apply bounded execution and lock waits to every short-lived adapter session.
    // set_config parameters avoid interpolating caller-controlled values into SQL.
    const auto statement_timeout = std::to_string(timeout_options.statement_timeout.count()) + "ms";
    const auto lock_timeout = std::to_string(timeout_options.lock_timeout.count()) + "ms";
    const char* timeout_values[] = {statement_timeout.c_str(), lock_timeout.c_str()};
    Result timeout_result(PQexecParams(
        connection.get(),
        "SELECT set_config('statement_timeout', $1, false), "
        "set_config('lock_timeout', $2, false)",
        2, nullptr, timeout_values, nullptr, nullptr, 0), &PQclear);
    if (!timeout_result || PQresultStatus(timeout_result.get()) != PGRES_TUPLES_OK)
        return Connection(nullptr, &PQfinish);
    return connection;
}

Result execute(PGconn* connection, const char* sql) {
    Result result(PQexec(connection, sql), &PQclear);
    if (!result || PQresultStatus(result.get()) != PGRES_COMMAND_OK)
        return Result(nullptr, &PQclear);
    return result;
}

Result query(PGconn* connection, const char* sql,
             const std::vector<std::string>& parameters) {
    std::vector<const char*> values;
    values.reserve(parameters.size());
    for (const auto& parameter : parameters) values.push_back(parameter.c_str());
    Result result(PQexecParams(connection, sql, static_cast<int>(values.size()), nullptr,
                               values.data(), nullptr, nullptr, 0), &PQclear);
    if (!result || PQresultStatus(result.get()) != PGRES_TUPLES_OK)
        return Result(nullptr, &PQclear);
    return result;
}

bool parse_u64(const char* value, std::uint64_t& output) {
    if (!value || *value == '\0') return false;
    const auto* end = value;
    while (*end != '\0') ++end;
    const auto parsed = std::from_chars(value, end, output);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

bool read_revision(PGconn* connection, std::uint64_t& revision, bool lock) {
    const char* sql = lock
        ? "SELECT revision::text FROM dwe_region_authority_revision WHERE singleton_id = 1 FOR UPDATE"
        : "SELECT revision::text FROM dwe_region_authority_revision WHERE singleton_id = 1";
    auto result = query(connection, sql, {});
    return result && PQntuples(result.get()) == 1 &&
           parse_u64(PQgetvalue(result.get(), 0, 0), revision);
}

bool increment_revision(PGconn* connection) {
    auto result = query(connection,
        "UPDATE dwe_region_authority_revision SET revision = revision + 1 "
        "WHERE singleton_id = 1 AND revision < 18446744073709551615 RETURNING revision::text", {});
    return result && PQntuples(result.get()) == 1;
}

class Transaction {
public:
    explicit Transaction(PGconn* connection) : connection_(connection) {
        active_ = static_cast<bool>(execute(connection_, "BEGIN"));
    }
    ~Transaction() {
        if (active_) (void)execute(connection_, "ROLLBACK");
    }
    bool active() const noexcept { return active_; }
    bool commit() {
        if (!active_ || !execute(connection_, "COMMIT")) return false;
        active_ = false;
        return true;
    }
private:
    PGconn* connection_;
    bool active_{false};
};

} // namespace

PostgreSqlRegionAuthorityStore::PostgreSqlRegionAuthorityStore(
    std::string connection_string, PostgreSqlRegionAuthorityStoreOptions options)
    : connection_string_(std::move(connection_string)), options_(options) {}

bool PostgreSqlRegionAuthorityStore::assign(RegionID region, ServerID owner) {
    if (!region || !owner) return false;
    auto connection = connect(connection_string_, options_);
    if (!connection) return false;
    Transaction transaction(connection.get());
    if (!transaction.active()) return false;
    std::uint64_t revision = 0;
    if (!read_revision(connection.get(), revision, true)) return false;

    const auto region_text = std::to_string(region.value);
    auto existing = query(connection.get(),
        "SELECT owner_server_id::text FROM dwe_region_authority_lease "
        "WHERE region_id = $1::numeric FOR UPDATE", {region_text});
    if (!existing) return false;
    if (PQntuples(existing.get()) == 1) {
        std::uint64_t existing_owner = 0;
        if (!parse_u64(PQgetvalue(existing.get(), 0, 0), existing_owner) ||
            existing_owner != owner.value) return false;
        return transaction.commit(); // idempotent retry: no revision change
    }

    auto inserted = query(connection.get(),
        "INSERT INTO dwe_region_authority_lease(region_id, owner_server_id, ownership_epoch) "
        "VALUES ($1::numeric, $2::numeric, 1) RETURNING region_id::text",
        {region_text, std::to_string(owner.value)});
    if (!inserted || PQntuples(inserted.get()) != 1 ||
        revision == std::numeric_limits<std::uint64_t>::max() ||
        !increment_revision(connection.get())) return false;
    return transaction.commit();
}

bool PostgreSqlRegionAuthorityStore::can_transfer(
    RegionID region, ServerID expected_owner, std::uint64_t expected_epoch,
    ServerID next_owner) const {
    if (!region || !expected_owner || !next_owner ||
        expected_epoch == std::numeric_limits<std::uint64_t>::max()) return false;
    auto connection = connect(connection_string_, options_);
    if (!connection) return false;
    std::uint64_t revision = 0;
    if (!read_revision(connection.get(), revision, false) ||
        revision == std::numeric_limits<std::uint64_t>::max()) return false;
    auto result = query(connection.get(),
        "SELECT 1 FROM dwe_region_authority_lease WHERE region_id = $1::numeric "
        "AND owner_server_id = $2::numeric AND ownership_epoch = $3::numeric",
        {std::to_string(region.value), std::to_string(expected_owner.value),
         std::to_string(expected_epoch)});
    return result && PQntuples(result.get()) == 1;
}

bool PostgreSqlRegionAuthorityStore::transfer(
    RegionID region, ServerID expected_owner, std::uint64_t expected_epoch,
    ServerID next_owner) {
    if (!region || !expected_owner || !next_owner ||
        expected_epoch == std::numeric_limits<std::uint64_t>::max()) return false;
    auto connection = connect(connection_string_, options_);
    if (!connection) return false;
    Transaction transaction(connection.get());
    if (!transaction.active()) return false;
    std::uint64_t revision = 0;
    if (!read_revision(connection.get(), revision, true) ||
        revision == std::numeric_limits<std::uint64_t>::max()) return false;
    auto updated = query(connection.get(),
        "UPDATE dwe_region_authority_lease SET owner_server_id = $4::numeric, "
        "ownership_epoch = ownership_epoch + 1 "
        "WHERE region_id = $1::numeric AND owner_server_id = $2::numeric "
        "AND ownership_epoch = $3::numeric "
        "AND ownership_epoch < 18446744073709551615 RETURNING ownership_epoch::text",
        {std::to_string(region.value), std::to_string(expected_owner.value),
         std::to_string(expected_epoch), std::to_string(next_owner.value)});
    if (!updated || PQntuples(updated.get()) != 1 ||
        !increment_revision(connection.get())) return false;
    return transaction.commit();
}

std::optional<RegionLease> PostgreSqlRegionAuthorityStore::lease(RegionID region) const {
    if (!region) return std::nullopt;
    auto connection = connect(connection_string_, options_);
    if (!connection) return std::nullopt;
    auto result = query(connection.get(),
        "SELECT owner_server_id::text, ownership_epoch::text "
        "FROM dwe_region_authority_lease WHERE region_id = $1::numeric",
        {std::to_string(region.value)});
    if (!result || PQntuples(result.get()) != 1) return std::nullopt;
    std::uint64_t owner = 0, epoch = 0;
    if (!parse_u64(PQgetvalue(result.get(), 0, 0), owner) ||
        !parse_u64(PQgetvalue(result.get(), 0, 1), epoch) || owner == 0 || epoch == 0)
        return std::nullopt;
    return RegionLease{ServerID{owner}, epoch};
}

bool PostgreSqlRegionAuthorityStore::is_revision_current(
    std::uint64_t expected_revision) const {
    auto connection = connect(connection_string_, options_);
    if (!connection) return false;
    std::uint64_t revision = 0;
    return read_revision(connection.get(), revision, false) &&
           revision == expected_revision;
}

std::optional<RegionAuthorityPage> PostgreSqlRegionAuthorityStore::list_leases_after(
    RegionID after_region, std::size_t limit) const {
    if (limit == 0 || limit > kMaxRegionAuthorityPageSize) return std::nullopt;
    auto connection = connect(connection_string_, options_);
    if (!connection) return std::nullopt;
    if (!execute(connection.get(), "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY"))
        return std::nullopt;

    RegionAuthorityPage page;
    std::uint64_t revision = 0;
    if (!read_revision(connection.get(), revision, false)) {
        (void)execute(connection.get(), "ROLLBACK");
        return std::nullopt;
    }
    auto rows = query(connection.get(),
        "SELECT region_id::text, owner_server_id::text, ownership_epoch::text "
        "FROM dwe_region_authority_lease WHERE region_id > $1::numeric "
        "ORDER BY region_id ASC LIMIT $2::bigint",
        {std::to_string(after_region.value), std::to_string(limit + 1)});
    if (!rows) {
        (void)execute(connection.get(), "ROLLBACK");
        return std::nullopt;
    }

    const auto count = static_cast<std::size_t>(PQntuples(rows.get()));
    page.has_more = count > limit;
    const auto included = page.has_more ? limit : count;
    page.leases.reserve(included);
    for (std::size_t i = 0; i < included; ++i) {
        std::uint64_t region = 0, owner = 0, epoch = 0;
        const auto row = static_cast<int>(i);
        if (!parse_u64(PQgetvalue(rows.get(), row, 0), region) || region == 0 ||
            !parse_u64(PQgetvalue(rows.get(), row, 1), owner) || owner == 0 ||
            !parse_u64(PQgetvalue(rows.get(), row, 2), epoch) || epoch == 0) {
            (void)execute(connection.get(), "ROLLBACK");
            return std::nullopt;
        }
        page.leases.push_back({RegionID{region}, RegionLease{ServerID{owner}, epoch}});
    }
    page.next_after = page.leases.empty() ? after_region : page.leases.back().region;
    page.revision = revision;
    if (!execute(connection.get(), "COMMIT")) return std::nullopt;
    return page;
}

} // namespace dwe::world
