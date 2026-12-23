/**
 * @file tests/enhancement_test.cpp
 * @brief Enhancement: LockFreeConnectionPool, JwtAuthAction layout/basic tests.
 */

#include <gtest/gtest.h>

// ── Enhancement headers ───────────────────────────────────────────────────────
#include <qbuem/db/connection_pool.hpp>
#include <qbuem/security/jwt_action.hpp>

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

// ─── JwtAuthAction ───────────────────────────────────────────────────────────

TEST(JwtAction, JwtClaimsDefault) {
    using namespace qbuem::security;
    JwtClaims c{};
    EXPECT_TRUE(c.sub.empty());
    EXPECT_TRUE(c.iss.empty());
    EXPECT_EQ(c.exp, -1);
    EXPECT_EQ(c.iat, -1);
    EXPECT_EQ(c.nbf, -1);
}

TEST(JwtAction, JwtClaimsIsValidAt) {
    using namespace qbuem::security;
    JwtClaims c{};
    c.exp = 2000000000LL; // future expiry
    int64_t now = 1700000000LL;
    EXPECT_TRUE(c.is_valid_at(now));
}

TEST(JwtAction, JwtClaimsExpired) {
    using namespace qbuem::security;
    JwtClaims c{};
    c.exp = 1000000000LL; // past expiry
    int64_t now = 1700000000LL;
    EXPECT_FALSE(c.is_valid_at(now));
}

TEST(JwtAction, JwtClaimsLeeway) {
    using namespace qbuem::security;
    JwtClaims c{};
    c.exp = 1700000000LL;
    int64_t now = 1700000005LL; // 5 seconds past expiry
    EXPECT_FALSE(c.is_valid_at(now, 0));
    EXPECT_TRUE(c.is_valid_at(now, 10));  // leeway of 10 seconds allowed
}

TEST(JwtAction, JwtClaimsNbf) {
    using namespace qbuem::security;
    JwtClaims c{};
    c.nbf = 1700000010LL;
    int64_t now = 1700000000LL;  // before nbf
    EXPECT_FALSE(c.is_valid_at(now));
    EXPECT_TRUE(c.is_valid_at(now, 15));  // leeway allowed
}

TEST(JwtAction, JwtAuthConfigDefaults) {
    using namespace qbuem::security;
    JwtAuthConfig cfg{};
    EXPECT_EQ(cfg.leeway_sec,   0);
    EXPECT_EQ(cfg.cache_size, 256u);
    EXPECT_TRUE(cfg.require_exp);
    EXPECT_FALSE(cfg.require_sub);
    EXPECT_EQ(cfg.auth_header, "authorization");
    EXPECT_EQ(JwtAuthConfig::kBearerPrefixLen, 7u);
}

TEST(JwtAction, JwtAuthResultValues) {
    using namespace qbuem::security;
    EXPECT_EQ(static_cast<uint8_t>(JwtAuthResult::OK),              0u);
    EXPECT_EQ(static_cast<uint8_t>(JwtAuthResult::NoToken),         1u);
    EXPECT_EQ(static_cast<uint8_t>(JwtAuthResult::InvalidFormat),   2u);
    EXPECT_EQ(static_cast<uint8_t>(JwtAuthResult::Expired),         3u);
    EXPECT_EQ(static_cast<uint8_t>(JwtAuthResult::NotYetValid),     4u);
    EXPECT_EQ(static_cast<uint8_t>(JwtAuthResult::SignatureInvalid),5u);
    EXPECT_EQ(static_cast<uint8_t>(JwtAuthResult::MissingClaim),    6u);
    EXPECT_EQ(static_cast<uint8_t>(JwtAuthResult::CacheHit),        7u);
}
