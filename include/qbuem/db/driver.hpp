#pragma once

/**
 * @file qbuem/db/driver.hpp
 * @brief IDBDriver — Unified DB driver interface.
 * @defgroup qbuem_db_driver IDBDriver
 * @ingroup qbuem_db
 *
 * `IDBDriver` is the top-level interface of the unified DB abstraction layer in qbuem-stack.
 *
 * There are only interfaces here, and `ConnectionPool` for any of them. qbuem-db has drivers.
 *
 * ## Implementation Layers
 * ```
 * IDBDriver (interface)
 *   └─ ConnectionPool  (connection pool management)
 *        └─ Connection (single session, begin/prepare/close)
 *             └─ Statement (prepared query + parameter binding)
 *                  └─ ResultSet (async result stream)
 * ```
 *
 * @code
 * auto pool = driver->pool("postgresql://localhost:5432/mydb");
 * auto conn = co_await pool->acquire();
 * auto tx   = co_await conn->begin(db::IsolationLevel::ReadCommitted);
 * auto stmt = co_await conn->prepare("SELECT id, name FROM users WHERE id = $1");
 * auto rs   = co_await stmt->execute(db::BoundParams<1>{{db::Value{int64_t{42}}, 1}}.span());
 * while (auto row = co_await rs->next()) {
 *     auto id   = row->get(0).get<int64_t>();
 *     auto name = row->get(1).get<std::string_view>();
 * }
 * @endcode
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/db/value.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>

namespace qbuem::db {

// ─── Enumerations ─────────────────────────────────────────────────────────────

/** @brief Transaction isolation levels. Follows the SQL:1999 standard. */
enum class IsolationLevel : uint8_t {
    ReadUncommitted = 0,
    ReadCommitted   = 1,
    RepeatableRead  = 2,
    Serializable    = 3,
};

/** @brief Connection state. */
enum class ConnectionState : uint8_t {
    Idle        = 0,  ///< Waiting in the pool
    Active      = 1,  ///< Executing a query
    Transaction = 2,  ///< Inside a transaction
    Closed      = 3,  ///< Connection closed
};

// ─── Row ─────────────────────────────────────────────────────────────────────

/**
 * @brief Interface for a single query result row.
 *
 * Column values are returned as `db::Value`, referencing the buffer directly as a view
 * with no heap allocation.
 */
class IRow {
public:
    virtual ~IRow() = default;

    /** @brief Returns the number of columns. */
    [[nodiscard]] virtual uint16_t column_count() const noexcept = 0;

    /** @brief Returns the column name (zero-copy). */
    [[nodiscard]] virtual std::string_view column_name(uint16_t idx) const noexcept = 0;

    /** @brief Returns the column value as `db::Value` (zero-copy). */
    [[nodiscard]] virtual Value get(uint16_t idx) const noexcept = 0;

    /** @brief Looks up a value by column name. */
    [[nodiscard]] virtual Value get(std::string_view name) const noexcept = 0;
};

// ─── ResultSet ────────────────────────────────────────────────────────────────

/**
 * @brief Async result stream interface.
 *
 * @code
 * while (const db::IRow *row = co_await rows->next()) use(*row);
 * if (rows->error()) co_return std::unexpected(rows->error());   // those were not all
 * @endcode
 */
class IResultSet {
public:
    virtual ~IResultSet() = default;

    /**
     * @brief Asynchronously fetches the next row.
     * @returns The row, valid until the next call; `nullptr` after the last one, or if the query
     *          or the connection failed half-way: see `error()`.
     */
    virtual Step<const IRow*> next() = 0;

    /** @brief Why there are no more rows. No error if there were no more. */
    [[nodiscard]] virtual std::error_code error() const noexcept { return {}; }

    /** @brief Number of rows affected (INSERT/UPDATE/DELETE). */
    [[nodiscard]] virtual uint64_t affected_rows() const noexcept = 0;

    /** @brief Last inserted ID (only for drivers that support it). */
    [[nodiscard]] virtual uint64_t last_insert_id() const noexcept = 0;
};

// ─── Statement ────────────────────────────────────────────────────────────────

/**
 * @brief Prepared Statement interface.
 *
 * Repeatedly executes a query pre-parsed and optimized on the server side.
 * Parameter binding is passed as a `db::Value` span with no heap allocation.
 */
class IStatement {
public:
    virtual ~IStatement() = default;

    /**
     * @brief Executes the query with bound parameters.
     * @param params Array of `db::Value` (created via BoundParams::span()).
     * @returns Async result stream.
     */
    virtual Step<Result<std::unique_ptr<IResultSet>>>
    execute(std::span<const Value> params = {}) = 0;

    /** @brief Executes without a result set (INSERT/UPDATE/DELETE). */
    virtual Step<Result<uint64_t>>
    execute_dml(std::span<const Value> params = {}) = 0;
};

// ─── Transaction ──────────────────────────────────────────────────────────────

/**
 * @brief Transaction interface.
 *
 * Supports ACID transactions and Savepoints.
 */
class ITransaction {
public:
    virtual ~ITransaction() = default;

    /** @brief Commits the transaction. */
    virtual Step<Result<void>> commit() = 0;

    /** @brief Rolls back the transaction. */
    virtual Step<Result<void>> rollback() = 0;

    /** @brief Creates a savepoint. */
    virtual Step<Result<void>> savepoint(std::string_view name) = 0;

    /** @brief Rolls back to a savepoint. */
    virtual Step<Result<void>> rollback_to(std::string_view name) = 0;

    /** @brief Executes a query directly within this transaction context. */
    virtual Step<Result<uint64_t>>
    execute(std::string_view sql, std::span<const Value> params = {}) = 0;
};

// ─── Connection ───────────────────────────────────────────────────────────────

/**
 * @brief One session with a database. It does one thing at a time.
 *
 * One from a pool goes back there when it is destroyed.
 */
class IConnection {
public:
    virtual ~IConnection() = default;

    /** @brief Returns the current connection state. */
    [[nodiscard]] virtual ConnectionState state() const noexcept = 0;

    /**
     * @brief Creates a Prepared Statement.
     * @param sql SQL string. Parameters use `$1`, `$2` ... or `?` placeholders.
     */
    virtual Step<Result<std::unique_ptr<IStatement>>>
    prepare(std::string_view sql) = 0;

    /**
     * @brief Executes a query directly (without prepare).
     * @param sql SQL string.
     * @param params Binding parameters.
     */
    virtual Step<Result<std::unique_ptr<IResultSet>>>
    query(std::string_view sql, std::span<const Value> params = {}) = 0;

    /**
     * @brief Begins a transaction.
     * @param level Isolation level.
     */
    virtual Step<Result<std::unique_ptr<ITransaction>>>
    begin(IsolationLevel level = IsolationLevel::ReadCommitted) = 0;

    /** @brief Closes the connection (returns to pool). */
    virtual Step<Result<void>> close() = 0;

    /** @brief Ask the server whether it is still there. */
    [[nodiscard]] virtual Step<bool> ping() = 0;

    /**
     * @brief The pool calls this when the connection comes back, on the thread that used it.
     *
     * The next user may be on another one: a driver calls `Reactor::forget()` for its socket here.
     */
    virtual void rest() noexcept {}

    /**
     * @brief What the database said about the last error of this connection, for a log.
     *
     * Valid until the next operation. It may contain values out of the query: do not send it to
     * a client.
     */
    [[nodiscard]] virtual std::string_view error_message() const noexcept { return {}; }
};

// ─── ConnectionPool ───────────────────────────────────────────────────────────

/**
 * @brief DB connection pool interface. `ConnectionPool` implements it for any kind of connection.
 */
class IConnectionPool {
public:
    virtual ~IConnectionPool() = default;

    /**
     * @brief Acquires a connection.
     *
     * Waits if all connections are in use.
     *
     * @returns A connection that goes back to the pool when it is destroyed.
     */
    virtual Step<Result<std::unique_ptr<IConnection>>> acquire() = 0;

    /** @brief Current number of active connections. */
    [[nodiscard]] virtual size_t active_count() const noexcept = 0;

    /** @brief Current number of idle connections. */
    [[nodiscard]] virtual size_t idle_count() const noexcept = 0;

    /** @brief Maximum pool size. */
    [[nodiscard]] virtual size_t max_size() const noexcept = 0;

    /** @brief Drains the pool (closes all connections). */
    virtual Task<void> drain() = 0;

    /** @brief The same as destroying the connection. */
    virtual void return_connection(std::unique_ptr<IConnection>) noexcept {}
};

// ─── PoolConfig ───────────────────────────────────────────────────────────────

/** @brief ConnectionPool configuration struct. */
struct PoolConfig {
    size_t   min_size{2};          ///< Minimum number of connections to maintain
    size_t   max_size{16};         ///< Maximum number of connections
    uint32_t connect_timeout_ms{5000};  ///< Connection timeout (ms)
    uint32_t idle_timeout_ms{60000};    ///< Idle connection release time (ms)
    uint32_t acquire_timeout_ms{5000};  ///< How long to wait for a connection if all are in use (ms)
    uint32_t check_after_ms{1000};      ///< Ping a connection first if it has been idle for this long (ms)
    uint32_t query_timeout_ms{30000};   ///< Query timeout (ms)
    bool     tls{false};                ///< Whether TLS is enabled
};

// ─── IDBDriver ────────────────────────────────────────────────────────────────

/**
 * @brief Unified DB driver interface.
 *
 * Concrete drivers (PostgreSQL, Redis, ScyllaDB, etc.) implement this interface.
 * `IDBDriver` acts as a factory for `ConnectionPool`.
 */
class IDBDriver {
public:
    virtual ~IDBDriver() = default;

    /**
     * @brief Returns the driver identifier.
     * @returns e.g. "postgresql", "redis", "mysql"
     */
    [[nodiscard]] virtual std::string_view driver_name() const noexcept = 0;

    /**
     * @brief Creates a ConnectionPool from a DSN.
     * @param dsn Data Source Name (e.g. "postgresql://user:pass@host:5432/db").
     * @param config Pool configuration.
     */
    virtual Step<Result<std::unique_ptr<IConnectionPool>>>
    pool(std::string_view dsn, PoolConfig config = {}) = 0;

    /**
     * @brief Checks whether this driver can handle the given DSN.
     * @param dsn Data Source Name.
     * @returns true if this driver accepts the DSN.
     */
    [[nodiscard]] virtual bool accepts(std::string_view dsn) const noexcept = 0;
};

// ─── DriverRegistry ───────────────────────────────────────────────────────────

/**
 * @brief Global driver registry.
 *
 * Drivers are registered via `DriverRegistry::register_driver()` and
 * the appropriate driver is automatically selected based on the DSN.
 *
 * @note Thread-safe. Registration should be performed once at program startup.
 */
class DriverRegistry {
public:
    /** @brief Maximum number of registered drivers (no dynamic allocation). */
    static constexpr size_t kMaxDrivers = 8;

    /** @brief Registers a driver. */
    static bool register_driver(IDBDriver* driver) noexcept {
        for (auto& slot : instance().drivers_) {
            IDBDriver* none = nullptr;
            if (slot.compare_exchange_strong(none, driver, std::memory_order_release)) return true;
        }
        return false;
    }

    /**
     * @brief Returns the driver matching the given DSN.
     * @param dsn Data Source Name.
     * @returns Driver pointer, or nullptr if not found.
     */
    static IDBDriver* find(std::string_view dsn) noexcept {
        for (auto& slot : instance().drivers_) {
            auto* d = slot.load(std::memory_order_acquire);
            if (d != nullptr && d->accepts(dsn))
                return d;
        }
        return nullptr;
    }

private:
    DriverRegistry() = default;
    static DriverRegistry& instance() {
        static DriverRegistry reg;
        return reg;
    }

    std::array<std::atomic<IDBDriver*>, kMaxDrivers> drivers_{};
};

} // namespace qbuem::db

/** @} */
