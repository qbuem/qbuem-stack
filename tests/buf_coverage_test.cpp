// SPDX-License-Identifier: MIT
/**
 * @file tests/buf_coverage_test.cpp
 * @brief Additional coverage for the qbuem::buf module group.
 *
 * Edge cases of IntrusiveList and GenerationPool.
 */

#include <gtest/gtest.h>

#include <qbuem/buf/intrusive_list.hpp>
#include <qbuem/buf/generation_pool.hpp>

#include <cstdint>
#include <cstring>
#include <new>
#include <system_error>
#include <vector>

using namespace qbuem;

// ───────────────────────── IntrusiveList ─────────────────────────────────────

namespace {

struct Node : public IntrusiveNode {
    int value{0};
    explicit Node(int v = 0) : value(v) {}
};

} // namespace

TEST(IntrusiveListTest, DefaultConstructedIsEmpty) {
    IntrusiveList<Node> list;
    EXPECT_TRUE(list.empty());
    EXPECT_EQ(list.size(), 0u);
    EXPECT_EQ(list.begin(), list.end());
}

TEST(IntrusiveListTest, NodeStartsUnlinked) {
    Node n{1};
    EXPECT_FALSE(n.linked());
}

TEST(IntrusiveListTest, PushBackPreservesOrder) {
    IntrusiveList<Node> list;
    Node a{1}, b{2}, c{3};
    list.push_back(&a);
    list.push_back(&b);
    list.push_back(&c);

    EXPECT_FALSE(list.empty());
    EXPECT_EQ(list.size(), 3u);
    EXPECT_EQ(list.front()->value, 1);
    EXPECT_EQ(list.back()->value, 3);
    EXPECT_TRUE(a.linked());

    std::vector<int> seen;
    for (Node& n : list) seen.push_back(n.value);
    EXPECT_EQ(seen, (std::vector<int>{1, 2, 3}));

    // Clean up before nodes go out of scope (header lifetime contract).
    list.remove(&a);
    list.remove(&b);
    list.remove(&c);
}

TEST(IntrusiveListTest, PushFrontReversesInsertionOrder) {
    IntrusiveList<Node> list;
    Node a{1}, b{2}, c{3};
    list.push_front(&a);
    list.push_front(&b);
    list.push_front(&c);

    EXPECT_EQ(list.size(), 3u);
    std::vector<int> seen;
    for (Node& n : list) seen.push_back(n.value);
    EXPECT_EQ(seen, (std::vector<int>{3, 2, 1}));
    EXPECT_EQ(list.front()->value, 3);
    EXPECT_EQ(list.back()->value, 1);

    while (!list.empty()) (void)list.pop_front();
}

TEST(IntrusiveListTest, RemoveMiddleNode) {
    IntrusiveList<Node> list;
    Node a{1}, b{2}, c{3};
    list.push_back(&a);
    list.push_back(&b);
    list.push_back(&c);

    list.remove(&b);
    EXPECT_FALSE(b.linked());
    EXPECT_EQ(list.size(), 2u);

    std::vector<int> seen;
    for (Node& n : list) seen.push_back(n.value);
    EXPECT_EQ(seen, (std::vector<int>{1, 3}));

    list.remove(&a);
    list.remove(&c);
    EXPECT_TRUE(list.empty());
}

TEST(IntrusiveListTest, PopFrontAndPopBackReturnEndpoints) {
    IntrusiveList<Node> list;
    Node a{10}, b{20}, c{30};
    list.push_back(&a);
    list.push_back(&b);
    list.push_back(&c);

    Node* f = list.pop_front();
    EXPECT_EQ(f, &a);
    EXPECT_FALSE(a.linked());
    EXPECT_EQ(list.size(), 2u);

    Node* bk = list.pop_back();
    EXPECT_EQ(bk, &c);
    EXPECT_FALSE(c.linked());
    EXPECT_EQ(list.size(), 1u);
    EXPECT_EQ(list.front(), &b);

    (void)list.pop_back();
    EXPECT_TRUE(list.empty());
}

TEST(IntrusiveListTest, SingleElementFrontEqualsBack) {
    IntrusiveList<Node> list;
    Node only{7};
    list.push_back(&only);
    EXPECT_EQ(list.front(), list.back());
    EXPECT_EQ(list.front()->value, 7);
    EXPECT_EQ(list.size(), 1u);
    list.remove(&only);
}

TEST(IntrusiveListTest, BidirectionalIteration) {
    IntrusiveList<Node> list;
    Node a{1}, b{2}, c{3};
    list.push_back(&a);
    list.push_back(&b);
    list.push_back(&c);

    auto it = list.begin();
    EXPECT_EQ(it->value, 1);
    ++it;
    EXPECT_EQ(it->value, 2);
    auto post = it++;          // post-increment returns old position
    EXPECT_EQ(post->value, 2);
    EXPECT_EQ(it->value, 3);
    --it;                      // step back
    EXPECT_EQ(it->value, 2);

    while (!list.empty()) (void)list.pop_front();
}

TEST(IntrusiveListTest, ConstIteration) {
    IntrusiveList<Node> list;
    Node a{5}, b{6};
    list.push_back(&a);
    list.push_back(&b);

    const IntrusiveList<Node>& cref = list;
    int sum = 0;
    for (auto it = cref.cbegin(); it != cref.cend(); ++it) sum += it->value;
    EXPECT_EQ(sum, 11);
    EXPECT_EQ(cref.front()->value, 5);
    EXPECT_EQ(cref.back()->value, 6);

    list.remove(&a);
    list.remove(&b);
}

TEST(IntrusiveListTest, MoveConstructTransfersNodes) {
    IntrusiveList<Node> src;
    Node a{1}, b{2}, c{3};
    src.push_back(&a);
    src.push_back(&b);
    src.push_back(&c);

    IntrusiveList<Node> dst(std::move(src));
    EXPECT_EQ(dst.size(), 3u);
    EXPECT_TRUE(src.empty());            // moved-from list is empty
    EXPECT_EQ(dst.front()->value, 1);
    EXPECT_EQ(dst.back()->value, 3);

    std::vector<int> seen;
    for (Node& n : dst) seen.push_back(n.value);
    EXPECT_EQ(seen, (std::vector<int>{1, 2, 3}));

    while (!dst.empty()) (void)dst.pop_front();
}

TEST(IntrusiveListTest, MoveAssignFromEmptyLeavesTargetEmpty) {
    IntrusiveList<Node> src;       // empty
    IntrusiveList<Node> dst;
    Node a{1};
    dst.push_back(&a);
    dst.remove(&a);                // dst empty again, then assign empty src

    dst = std::move(src);
    EXPECT_TRUE(dst.empty());
    EXPECT_EQ(dst.size(), 0u);
}

TEST(IntrusiveListTest, MoveAssignSelfIsNoop) {
    IntrusiveList<Node> list;
    Node a{1}, b{2};
    list.push_back(&a);
    list.push_back(&b);

    IntrusiveList<Node>& alias = list;
    list = std::move(alias);       // self-move guarded in header
    EXPECT_EQ(list.size(), 2u);
    EXPECT_EQ(list.front()->value, 1);

    list.remove(&a);
    list.remove(&b);
}

TEST(IntrusiveListTest, RemoveResetsNodePointers) {
    IntrusiveList<Node> list;
    Node a{1};
    list.push_back(&a);
    EXPECT_TRUE(a.linked());
    list.remove(&a);
    EXPECT_FALSE(a.linked());
    // After removal the node may be re-pushed into any list.
    IntrusiveList<Node> other;
    other.push_back(&a);
    EXPECT_EQ(other.front(), &a);
    other.remove(&a);
}

// ───────────────────────── GenerationPool (new edge cases) ───────────────────

namespace {
struct PoolObj {
    int    a{0};
    double b{0.0};
};
} // namespace

TEST(GenerationPoolCovTest, CapacityGetterReflectsConstruction) {
    GenerationPool<PoolObj> pool(7);
    EXPECT_EQ(pool.capacity(), 7u);
}

TEST(GenerationPoolCovTest, SingleSlotCapacity) {
    GenerationPool<PoolObj> pool(1);
    EXPECT_EQ(pool.capacity(), 1u);
    auto r = pool.acquire();
    ASSERT_TRUE(r.has_value());
    EXPECT_TRUE(r->handle.valid());
    // Second acquire on a single-slot pool must be exhausted.
    auto r2 = pool.acquire();
    EXPECT_FALSE(r2.has_value());
    pool.release(r->handle);
}

TEST(GenerationPoolCovTest, PlacementConstructAndResolveRoundTrip) {
    GenerationPool<PoolObj> pool(4);
    auto r = pool.acquire();
    ASSERT_TRUE(r.has_value());
    PoolObj* obj = r->ptr;
    *obj = PoolObj{42, 3.5};
    PoolObj* resolved = pool.resolve(r->handle);
    ASSERT_NE(resolved, nullptr);
    EXPECT_EQ(resolved, obj);
    EXPECT_EQ(resolved->a, 42);
    EXPECT_DOUBLE_EQ(resolved->b, 3.5);
    pool.release(r->handle);
}

TEST(GenerationPoolCovTest, DoubleReleaseIsNoop) {
    GenerationPool<PoolObj> pool(3);
    auto r = pool.acquire();
    ASSERT_TRUE(r.has_value());
    GenerationHandle h = r->handle;
    pool.release(h);
    // Second release of the same (now stale) handle is a safe no-op:
    // generation no longer matches, so nothing is pushed back.
    pool.release(h);
    EXPECT_EQ(pool.resolve(h), nullptr);

    // The pool still has its full capacity (no slot leaked or double-pushed):
    std::vector<GenerationHandle> handles;
    for (size_t i = 0; i < pool.capacity(); ++i) {
        auto a = pool.acquire();
        ASSERT_TRUE(a.has_value());
        handles.push_back(a->handle);
    }
    EXPECT_FALSE(pool.acquire().has_value());  // exhausted, no duplicates
    for (auto hh : handles) pool.release(hh);
}

TEST(GenerationPoolCovTest, ResolveOutOfRangeIndexHandleReturnsNull) {
    GenerationPool<PoolObj> pool(2);
    // Forge a handle whose index is beyond capacity.
    GenerationHandle bad{/*index=*/99, /*gen=*/0};
    EXPECT_EQ(pool.resolve(bad), nullptr);
}

TEST(GenerationPoolCovTest, ResolveWrongGenerationReturnsNull) {
    GenerationPool<PoolObj> pool(2);
    auto r = pool.acquire();
    ASSERT_TRUE(r.has_value());
    uint32_t idx = r->handle.index();
    // Same valid index but a deliberately wrong generation -> stale.
    GenerationHandle forged{idx, r->handle.gen() + 100u};
    EXPECT_EQ(pool.resolve(forged), nullptr);
    // The genuine handle still resolves.
    EXPECT_NE(pool.resolve(r->handle), nullptr);
    pool.release(r->handle);
}

TEST(GenerationPoolCovTest, ReleaseNullHandleIsSafe) {
    GenerationPool<PoolObj> pool(2);
    GenerationHandle null_handle;          // default = invalid
    EXPECT_FALSE(null_handle.valid());
    pool.release(null_handle);             // must not touch any slot
    // Both slots remain acquirable.
    auto a = pool.acquire();
    auto b = pool.acquire();
    EXPECT_TRUE(a.has_value());
    EXPECT_TRUE(b.has_value());
    if (a) pool.release(a->handle);
    if (b) pool.release(b->handle);
}

TEST(GenerationPoolCovTest, HandleEncodingRoundTrip) {
    GenerationHandle h{12345u, 678u};
    EXPECT_EQ(h.index(), 12345u);
    EXPECT_EQ(h.gen(), 678u);
    EXPECT_TRUE(h.valid());
    GenerationHandle same{12345u, 678u};
    EXPECT_EQ(h, same);                      // operator== defaulted
    GenerationHandle different{12345u, 679u};
    EXPECT_NE(h, different);
}
