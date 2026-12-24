/**
 * @file tests/enhancement_test.cpp
 * @brief Enhancement: LockFreeConnectionPool basic tests.
 */

#include <gtest/gtest.h>

// ── Enhancement headers ───────────────────────────────────────────────────────
#include <qbuem/db/connection_pool.hpp>

#include <cstring>
#include <type_traits>
#include <atomic>

// ─── LockFreeConnectionPool ──────────────────────────────────────────────────

TEST(ConnectionPool, LockFreeConnectionPoolIsNotCopyable) {
    using T = qbuem::db::LockFreeConnectionPool;
    EXPECT_FALSE(std::is_copy_constructible_v<T>);
    EXPECT_FALSE(std::is_copy_assignable_v<T>);
}

TEST(ConnectionPool, PooledConnectionDefault) {
    qbuem::db::PooledConnection pc{};
    EXPECT_FALSE(pc.valid());
}

TEST(ConnectionPool, PooledConnectionMoveOnly) {
    using T = qbuem::db::PooledConnection;
    EXPECT_FALSE(std::is_copy_constructible_v<T>);
    EXPECT_FALSE(std::is_copy_assignable_v<T>);
    EXPECT_TRUE(std::is_move_constructible_v<T>);
    EXPECT_TRUE(std::is_move_assignable_v<T>);
}
