#pragma once

/**
 * @file qbuem/buf/grid_bitset.hpp
 * @brief Spatial bitset for 2D / 2.5D / 3D grids with wait-free atomic reads.
 * @defgroup qbuem_buf_grid GridBitset
 * @ingroup qbuem_buf
 *
 * ## Overview
 * `GridBitset<W, H, D>` is a flat, cache-line-aware spatial bitset tuned for
 * nanosecond-range point queries, layer-range queries, and box queries.
 *
 * ### Dimension Modes
 * | D      | Mode  | Storage per (x,y)       | Max layers |
 * |--------|-------|--------------------------|------------|
 * | 1      | 2D    | 1 bit (packed uint64_t)  | –          |
 * | 2..64  | 2.5D  | 1 uint64_t (64 layers)   | D ≤ 64     |
 *
 * ### 2.5D "SIMD Verticality" (primary mode, D ≤ 64)
 * Each (x, y) cell stores up to 64 vertical layers in one `uint64_t`.
 * A layer-range query ("any obstacle between floor 2 and 5?") is a
 * single bitwise-AND + compare — approximately 1 ns.
 *
 * ```cpp
 * // Build a 256×256 grid with 16 vertical layers
 * GridBitset<256, 256, 16> grid;
 * grid.set(10, 20, 3);                           // set layer 3 at (10,20)
 * bool hit = grid.any_in_range(10, 20, 2, 5);   // is anything on floors 2-5?
 * uint64_t col = grid.snapshot(10, 20);          // full layer bitmap
 * ```
 *
 * ### 2D Mode (D == 1)
 * Uses `GridBitset2D<W, H>` directly.  Bits are tightly packed into
 * `uint64_t` words with Morton-code spatial layout (using BMI2 PDEP/PEXT
 * when available) so that nearby cells are also nearby in memory.
 *
 * ```cpp
 * GridBitset2D<64, 64> map;
 * map.set(3, 7);
 * bool occupied = map.test(3, 7);
 * ```
 *
 * ### Morton Code (cache-line blocking)
 * Super-blocks of 8×8 = 64 bits are stored with Morton order, so
 * "find-in-box" queries touch the minimum number of cache lines.
 * On x86 with BMI2 (`-mbmi2`), `_pdep_u32` interleaves in O(1).
 * A portable fallback is compiled otherwise.
 *
 * ### Game-Ready API Extensions
 * Both `GridBitset` and `GridBitset2D` expose a uniform set of APIs designed
 * for game and simulation workloads:
 *
 * | API | Description |
 * |-----|-------------|
 * | `toggle(x,y[,layer])` | XOR-flip one bit — doors, switches, destructibles |
 * | `lowest_layer / highest_layer` | Ground/ceiling detection (BSF/CLZ, ~1 ns) |
 * | `count_layers / count_all` | Population counts (POPCNT) |
 * | `any_in_column` | Broad-phase: any obstacle at (x,y)? |
 * | `for_each_set[_in_box]` | Iterate occupied cells with sparse-skip |
 * | `merge_from` | OR — union two grids (spawn, merge zones) |
 * | `intersect_with` | AND — shared visibility, overlap detection |
 * | `diff_from` | AND-NOT — remove destroyed obstacles |
 * | `clear_box` | Bulk-clear a rectangular region |
 * | `raycast / raycast_2d` | Bresenham DDA line-of-sight / bullet trace |
 *
 * ### Thread Safety
 * - Reads (`test`, `any_in_range`, `snapshot`, `any_in_box`, `for_each_set`,
 *   `raycast`, `raycast_2d`, `lowest_layer`, `highest_layer`, `count_*`) are wait-free.
 * - Writes (`set`, `clear`, `toggle`, `merge_from`, `diff_from`,
 *   `intersect_with`, `clear_box`) use `fetch_or`/`fetch_and`/`fetch_xor`
 *   (`memory_order_release` / `memory_order_acquire`).
 * - Multiple writers to different cells are fully safe.
 * - Concurrent write + read of the **same cell** is safe (atomic).
 *
 * @code
 * // 2.5D player visibility grid (256×256, 64 floors)
 * GridBitset<256, 256, 64> visibility;
 * visibility.set(px, py, floor);
 * bool can_see = visibility.any_in_range(px, py, 0, 10);
 *
 * // 2D obstacle map
 * GridBitset2D<128, 128> obstacles;
 * obstacles.set(x, y);
 * bool blocked = obstacles.test(x, y);
 * @endcode
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>

// ── SIMD / BMI2 detection ─────────────────────────────────────────────────────
// Several cells are loaded with one instruction. On the CPUs below that is as good as relaxed atomic
// loads, since no 8 byte part of an aligned load is ever torn, but C++ has no word for it and the
// thread sanitizer reports it: there the cells are loaded one by one.
#if defined(__SANITIZE_THREAD__)
#  define QBUEM_GRID_ONE_BY_ONE 1
#elif defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define QBUEM_GRID_ONE_BY_ONE 1
#  endif
#endif

#if defined(QBUEM_GRID_ONE_BY_ONE)
#elif defined(__AVX512F__) && defined(__AVX512VL__)
#  include <immintrin.h>
#  define QBUEM_GRID_SIMD_AVX512 1
#elif defined(__AVX2__)
#  include <immintrin.h>
#  define QBUEM_GRID_SIMD_AVX2   1
#elif defined(__ARM_NEON)
#  include <arm_neon.h>
#  define QBUEM_GRID_SIMD_NEON   1
#elif defined(__SSE2__)
#  include <emmintrin.h>
#  define QBUEM_GRID_SIMD_SSE2   1
#endif

#if defined(__BMI2__)
#  ifndef QBUEM_GRID_SIMD_AVX512
#  ifndef QBUEM_GRID_SIMD_AVX2
#    include <immintrin.h>
#  endif
#  endif
#  define QBUEM_HAS_BMI2 1
#else
#  define QBUEM_HAS_BMI2 0
#endif

namespace qbuem {

// ── Morton code utilities ──────────────────────────────────────────────────────

namespace detail {

/**
 * @brief Interleave bits of x (even bits) and y (odd bits) — 2D Morton code.
 *
 * On BMI2 hardware: uses PDEP (one instruction, O(1)).
 * Portable fallback: bit-spreading via successive OR+shift.
 *
 * @param x Coordinate; upper 16 bits are ignored.
 * @param y Coordinate; upper 16 bits are ignored.
 * @returns 32-bit Morton code Z(x, y).
 */
[[nodiscard]] inline uint32_t morton2d(uint32_t x, uint32_t y) noexcept {
#if QBUEM_HAS_BMI2
    // PDEP: scatter bits of x into even positions, y into odd positions.
    return _pdep_u32(x, 0x55555555u) | _pdep_u32(y, 0xAAAAAAAAu);
#else
    // Portable: widen each 16-bit coordinate to 32 bits by interleaving zeros.
    auto spread16 = [](uint32_t v) noexcept -> uint32_t {
        v &= 0x0000'ffffu;
        v = (v | (v << 8u))  & 0x00ff'00ffu;
        v = (v | (v << 4u))  & 0x0f0f'0f0fu;
        v = (v | (v << 2u))  & 0x3333'3333u;
        v = (v | (v << 1u))  & 0x5555'5555u;
        return v;
    };
    return spread16(x) | (spread16(y) << 1u);
#endif
}

/**
 * @brief Extract x (even bits) and y (odd bits) from a 2D Morton code.
 *
 * On BMI2: uses PEXT.  Portable fallback otherwise.
 *
 * @param m Morton code.
 * @param x Out: x coordinate.
 * @param y Out: y coordinate.
 */
inline void morton2d_decode(uint32_t m, uint32_t& x, uint32_t& y) noexcept {
#if QBUEM_HAS_BMI2
    x = _pext_u32(m, 0x55555555u);
    y = _pext_u32(m, 0xAAAAAAAAu);
#else
    auto compact = [](uint32_t v) noexcept -> uint32_t {
        v &= 0x5555'5555u;
        v = (v | (v >> 1u))  & 0x3333'3333u;
        v = (v | (v >> 2u))  & 0x0f0f'0f0fu;
        v = (v | (v >> 4u))  & 0x00ff'00ffu;
        v = (v | (v >> 8u))  & 0x0000'ffffu;
        return v;
    };
    x = compact(m);
    y = compact(m >> 1u);
#endif
}

/** @brief Build a contiguous bitmask covering bits [from, to] inclusive. */
[[nodiscard]] constexpr uint64_t layer_range_mask(uint32_t from, uint32_t to) noexcept {
    assert(from <= to && to < 64u);
    if (to >= 63u) return ~uint64_t{0} << from;
    return ((uint64_t{1} << (to - from + 1u)) - 1u) << from;
}

// ── SIMD row-scan helpers ──────────────────────────────────────────────────

/**
 * @brief Scan `len` contiguous `atomic<uint64_t>` cells; return true on first
 *        cell where `(value & mask) != 0`.
 *
 * This is the hot inner loop shared by `any_in_box`, `any_in_radius`, and
 * `ChunkedWorld` cross-chunk scans.  SIMD paths: AVX-512 (8 cells/load),
 * AVX2 (4 cells/load), NEON (2 cells/load), or scalar fallback.
 */
[[nodiscard]] inline bool scan_row_any(
        const std::atomic<uint64_t>* row,
        uint32_t len, uint64_t mask) noexcept {
#if defined(QBUEM_GRID_SIMD_AVX512)
    const __m512i vmask = _mm512_set1_epi64(static_cast<long long>(mask));
    uint32_t i = 0u;
    for (; i + 8u <= len; i += 8u) {
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const __m512i*>(row + i));
        if (_mm512_test_epi64_mask(v, vmask)) return true;
    }
    for (; i < len; ++i)
        if (row[i].load(std::memory_order_relaxed) & mask) return true;
#elif defined(QBUEM_GRID_SIMD_AVX2)
    const __m256i vmask = _mm256_set1_epi64x(static_cast<long long>(mask));
    const auto load = [row](uint32_t k) { return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + k)); };
    uint32_t i = 0u;
    for (; i + 16u <= len; i += 16u) {
        const __m256i v = _mm256_or_si256(_mm256_or_si256(load(i), load(i + 4u)), _mm256_or_si256(load(i + 8u), load(i + 12u)));
        if (!_mm256_testz_si256(v, vmask)) return true;
    }
    for (; i + 4u <= len; i += 4u)
        if (!_mm256_testz_si256(load(i), vmask)) return true;
    for (; i < len; ++i)
        if (row[i].load(std::memory_order_relaxed) & mask) return true;
#elif defined(QBUEM_GRID_SIMD_NEON)
    const uint64x2_t vmask = vdupq_n_u64(mask);
    const auto load = [row](uint32_t k) { return vld1q_u64(reinterpret_cast<const uint64_t*>(row + k)); };
    const auto hits = [&vmask](uint64x2_t v) { return vmaxvq_u32(vreinterpretq_u32_u64(vandq_u64(v, vmask))) != 0u; };
    uint32_t i = 0u;
    for (; i + 8u <= len; i += 8u) // to look at the result takes longer than to load
        if (hits(vorrq_u64(vorrq_u64(load(i), load(i + 2u)), vorrq_u64(load(i + 4u), load(i + 6u))))) return true;
    for (; i + 2u <= len; i += 2u)
        if (hits(load(i))) return true;
    for (; i < len; ++i)
        if (row[i].load(std::memory_order_relaxed) & mask) return true;
#elif defined(QBUEM_GRID_SIMD_SSE2)
    const __m128i vmask = _mm_set1_epi64x(static_cast<long long>(mask));
    const auto load = [row](uint32_t k) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + k)); };
    const auto hits = [&vmask](__m128i v) {
        return _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_and_si128(v, vmask), _mm_setzero_si128())) != 0xFFFF;
    };
    uint32_t i = 0u;
    for (; i + 8u <= len; i += 8u)
        if (hits(_mm_or_si128(_mm_or_si128(load(i), load(i + 2u)), _mm_or_si128(load(i + 4u), load(i + 6u))))) return true;
    for (; i + 2u <= len; i += 2u)
        if (hits(load(i))) return true;
    for (; i < len; ++i)
        if (row[i].load(std::memory_order_relaxed) & mask) return true;
#else
    for (uint32_t i = 0u; i < len; ++i)
        if (row[i].load(std::memory_order_relaxed) & mask) return true;
#endif
    return false;
}

/**
 * @brief Scan `len` contiguous `atomic<uint64_t>` cells; return count of cells
 *        where `(value & mask) != 0`.
 *
 * SIMD paths: AVX-512 (VPTEST + POPCNT on `__mmask8`), AVX2 (cmpeq + movemask),
 * NEON (lane-extract), or scalar fallback.
 */
[[nodiscard]] inline uint32_t scan_row_count(
        const std::atomic<uint64_t>* row,
        uint32_t len, uint64_t mask) noexcept {
    uint32_t count = 0u;
#if defined(QBUEM_GRID_SIMD_AVX512)
    const __m512i vmask = _mm512_set1_epi64(static_cast<long long>(mask));
    uint32_t i = 0u;
    for (; i + 8u <= len; i += 8u) {
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const __m512i*>(row + i));
        count += static_cast<uint32_t>(
            __builtin_popcount(_mm512_test_epi64_mask(v, vmask)));
    }
    for (; i < len; ++i)
        if (row[i].load(std::memory_order_relaxed) & mask) ++count;
#elif defined(QBUEM_GRID_SIMD_AVX2)
    const __m256i vmask = _mm256_set1_epi64x(static_cast<long long>(mask));
    const __m256i vzero = _mm256_setzero_si256();
    uint32_t i = 0u;
    for (; i + 4u <= len; i += 4u) {
        __m256i v  = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + i));
        __m256i r  = _mm256_and_si256(v, vmask);
        __m256i eq = _mm256_cmpeq_epi64(r, vzero);
        int zmask  = _mm256_movemask_epi8(eq);
        count += static_cast<uint32_t>(
            __builtin_popcount(static_cast<uint32_t>(~zmask))) >> 3u;
    }
    for (; i < len; ++i)
        if (row[i].load(std::memory_order_relaxed) & mask) ++count;
#elif defined(QBUEM_GRID_SIMD_NEON)
    const uint64x2_t vmask = vdupq_n_u64(mask);
    // vtstq gives all ones, which is -1, for each cell that has one of the bits.
    const auto hits = [row, &vmask](uint32_t k) { return vtstq_u64(vld1q_u64(reinterpret_cast<const uint64_t*>(row + k)), vmask); };
    uint64x2_t a = vdupq_n_u64(0u);
    uint64x2_t b = vdupq_n_u64(0u);
    uint32_t i = 0u;
    for (; i + 4u <= len; i += 4u) {
        a = vsubq_u64(a, hits(i));
        b = vsubq_u64(b, hits(i + 2u));
    }
    for (; i + 2u <= len; i += 2u) a = vsubq_u64(a, hits(i));
    count = static_cast<uint32_t>(vaddvq_u64(vaddq_u64(a, b)));
    for (; i < len; ++i)
        if (row[i].load(std::memory_order_relaxed) & mask) ++count;
#else
    for (uint32_t i = 0u; i < len; ++i)
        if (row[i].load(std::memory_order_relaxed) & mask) ++count;
#endif
    return count;
}

/// The cells of row `dy` of a circle around `c`, clipped to [0, size).
[[nodiscard]] inline std::pair<uint32_t, uint32_t> circle_row(uint32_t c, uint64_t r, uint64_t dy, uint32_t size) noexcept {
    const auto half = static_cast<uint64_t>(std::sqrt(static_cast<double>(r * r - dy * dy)));
    return {static_cast<uint32_t>(half > c ? 0 : c - half),
            static_cast<uint32_t>(std::min<uint64_t>(uint64_t{c} + half, size - 1U))};
}

} // namespace detail

// ── GridBitset — 2.5D spatial bitset (primary implementation) ─────────────────

/**
 * @brief Wait-free spatial bitset for 2.5D grids.
 *
 * Each (x, y) cell stores up to D vertical layers (D ≤ 64) in a single
 * `std::atomic<uint64_t>`, enabling ~1 ns layer-range queries via a
 * single bitwise-AND.
 *
 * Template requirements:
 * - `W > 0`, `H > 0`, `D` in [1, 64].
 * - Total cells (W × H) must fit in `size_t`.
 *
 * @tparam W  Grid width (x dimension, columns).
 * @tparam H  Grid height (y dimension, rows).
 * @tparam D  Number of vertical layers (≤ 64). Default: 64.
 */
template <uint32_t W, uint32_t H, uint32_t D = 64u>
class GridBitset {
    static_assert(W > 0u, "Grid width must be positive");
    static_assert(H > 0u, "Grid height must be positive");
    static_assert(D >= 1u && D <= 64u, "Layer count D must be in [1, 64]");

    // Effective bit mask for the D active layers (prevents stray bit writes).
    // A circle this large covers the grid from anywhere in it.
    static constexpr uint64_t kFarthest = uint64_t{W} + H;
    static constexpr uint64_t kLayerMask =
        (D == 64u) ? ~uint64_t{0} : ((uint64_t{1} << D) - 1u);

public:
    /// Cells from left to right.
    static constexpr uint32_t kWidth  = W;
    /// Cells from top to bottom.
    static constexpr uint32_t kHeight = H;
    /// Layers above each other, a bit each.
    static constexpr uint32_t kLayers = D;
    /// Cells of a layer.
    static constexpr size_t   kCells  = static_cast<size_t>(W) * H;

    // ── Construction ─────────────────────────────────────────────────────────

    /** @brief Zero-initialize all cells (all layers unoccupied). */
    GridBitset() noexcept {
        for (auto& c : cells_)
            c.store(uint64_t{0}, std::memory_order_relaxed);
    }

    GridBitset(const GridBitset&)            = delete;
    GridBitset& operator=(const GridBitset&) = delete;

    // ── Write operations ─────────────────────────────────────────────────────

    /**
     * @brief Mark a single layer as occupied.
     * @param x     Column index [0, W).
     * @param y     Row index    [0, H).
     * @param layer Vertical layer [0, D).
     */
    void set(uint32_t x, uint32_t y, uint32_t layer) noexcept {
        assert(x < W && y < H && layer < D);
        cells_[flat(x, y)].fetch_or(uint64_t{1} << layer,
                                    std::memory_order_release);
    }

    /**
     * @brief Clear a single layer (mark as unoccupied).
     * @param x     Column index [0, W).
     * @param y     Row index    [0, H).
     * @param layer Vertical layer [0, D).
     */
    void clear(uint32_t x, uint32_t y, uint32_t layer) noexcept {
        assert(x < W && y < H && layer < D);
        cells_[flat(x, y)].fetch_and(~(uint64_t{1} << layer),
                                     std::memory_order_release);
    }

    /**
     * @brief OR a precomputed layer bitmask into a cell.
     *
     * Useful for batch-setting multiple layers at once.
     * @param x    Column index [0, W).
     * @param y    Row index    [0, H).
     * @param mask Bitmask; bits beyond kLayers are silently ignored.
     */
    void set_column(uint32_t x, uint32_t y, uint64_t mask) noexcept {
        assert(x < W && y < H);
        cells_[flat(x, y)].fetch_or(mask & kLayerMask,
                                    std::memory_order_release);
    }

    /**
     * @brief Atomically replace the entire layer column for a cell.
     * @param x    Column index [0, W).
     * @param y    Row index    [0, H).
     * @param mask New bitmask; bits beyond kLayers are silently cleared.
     */
    void store_column(uint32_t x, uint32_t y, uint64_t mask) noexcept {
        assert(x < W && y < H);
        cells_[flat(x, y)].store(mask & kLayerMask,
                                 std::memory_order_release);
    }

    /** @brief Clear all layers for a cell in one atomic write. */
    void clear_all(uint32_t x, uint32_t y) noexcept {
        assert(x < W && y < H);
        cells_[flat(x, y)].store(uint64_t{0}, std::memory_order_release);
    }

    /** @brief Reset the entire grid to zero. Not atomic w.r.t. concurrent reads. */
    void reset() noexcept {
        for (auto& c : cells_)
            c.store(uint64_t{0}, std::memory_order_relaxed);
    }

    // ── Read operations (wait-free) ───────────────────────────────────────────

    /**
     * @brief Test whether a single layer is occupied. ~2 ns.
     * @returns true if the bit at (x, y, layer) is set.
     */
    [[nodiscard]] bool test(uint32_t x, uint32_t y, uint32_t layer) const noexcept {
        assert(x < W && y < H && layer < D);
        return (cells_[flat(x, y)].load(std::memory_order_acquire) >> layer) & 1u;
    }

    /**
     * @brief Query whether any layer in [from, to] is occupied. ~1 ns.
     *
     * Equivalent to the "SIMD Verticality" query from the design document:
     * `(bitmap[idx] & mask_from_to) != 0`
     *
     * @param x    Column index [0, W).
     * @param y    Row index    [0, H).
     * @param from First layer (inclusive).
     * @param to   Last  layer (inclusive, ≤ D-1).
     * @returns true if any bit in the range is set.
     */
    [[nodiscard]] bool any_in_range(uint32_t x, uint32_t y,
                                    uint32_t from, uint32_t to) const noexcept {
        assert(x < W && y < H && from <= to && to < D);
        const uint64_t mask = detail::layer_range_mask(from, to);
        return (cells_[flat(x, y)].load(std::memory_order_acquire) & mask) != 0u;
    }

    /**
     * @brief Read the full 64-bit layer bitmap for one cell (wait-free snapshot).
     * @returns Bitmask where bit k is set iff layer k is occupied.
     */
    [[nodiscard]] uint64_t snapshot(uint32_t x, uint32_t y) const noexcept {
        assert(x < W && y < H);
        return cells_[flat(x, y)].load(std::memory_order_acquire);
    }

    /**
     * @brief Raw pointer to the first cell of row `y` (for ChunkedWorld & SIMD).
     *
     * Returns a pointer into the internal flat array.  Valid for the lifetime
     * of this GridBitset.  Gives access to W consecutive `atomic<uint64_t>` cells.
     */
    [[nodiscard]] const std::atomic<uint64_t>* row_ptr(uint32_t y) const noexcept {
        assert(y < H);
        return cells_ + static_cast<size_t>(y) * W;
    }

    /**
     * @brief Check whether any cell in an axis-aligned bounding box is occupied
     *        in the given layer range.
     *
     * Delegates to `detail::scan_row_any` — AVX-512 / AVX2 / NEON / scalar.
     *
     * @param x1,y1  Top-left  corner (inclusive).
     * @param x2,y2  Bottom-right corner (inclusive).
     * @param from   First layer (inclusive).
     * @param to     Last  layer (inclusive).
     * @returns true if any occupied cell exists in the box.
     */
    [[nodiscard]] bool any_in_box(uint32_t x1, uint32_t y1,
                                  uint32_t x2, uint32_t y2,
                                  uint32_t from, uint32_t to) const noexcept {
        assert(x1 <= x2 && x2 < W && y1 <= y2 && y2 < H);
        assert(from <= to && to < D);
        const uint64_t mask = detail::layer_range_mask(from, to);
        for (uint32_t ry = y1; ry <= y2; ++ry) {
            if (detail::scan_row_any(
                    cells_ + static_cast<size_t>(ry) * W + x1,
                    x2 - x1 + 1u, mask)) return true;
        }
        return false;
    }

    /**
     * @brief Count occupied cells in a box for a given layer range.
     *
     * Delegates to `detail::scan_row_count` — AVX-512 (VPTEST + POPCNT) /
     * AVX2 / NEON / scalar.
     *
     * @returns Number of cells in [x1..x2]×[y1..y2] where any bit in
     *          layer range [from, to] is set.
     */
    [[nodiscard]] uint32_t count_in_box(uint32_t x1, uint32_t y1,
                                        uint32_t x2, uint32_t y2,
                                        uint32_t from, uint32_t to) const noexcept {
        assert(x1 <= x2 && x2 < W && y1 <= y2 && y2 < H);
        assert(from <= to && to < D);
        const uint64_t mask = detail::layer_range_mask(from, to);
        uint32_t count = 0u;
        for (uint32_t ry = y1; ry <= y2; ++ry)
            count += detail::scan_row_count(
                cells_ + static_cast<size_t>(ry) * W + x1,
                x2 - x1 + 1u, mask);
        return count;
    }

    // ── Radius / circle queries ───────────────────────────────────────────────

    /**
     * @brief Check whether any cell within Chebyshev circle of radius `r`
     *        centered at (cx, cy) is occupied in layer range [from, to].
     *
     * For each row in the bounding box, the exact horizontal extent is computed
     * via a single `sqrt` call (not per cell), then `detail::scan_row_any` is
     * used for the SIMD row scan.  O(r²) cells checked, no per-cell sqrt.
     *
     * @param cx, cy  Circle center [0, W) × [0, H).
     * @param r       Radius in cells (Euclidean; circle is clipped to grid bounds).
     * @param from    First layer (inclusive).
     * @param to      Last  layer (inclusive).
     * @returns true if any occupied cell exists within the circle.
     */
    [[nodiscard]] bool any_in_radius(uint32_t cx, uint32_t cy, uint32_t r,
                                     uint32_t from, uint32_t to) const noexcept {
        assert(cx < W && cy < H && from <= to && to < D);
        const uint64_t mask = detail::layer_range_mask(from, to);
        const uint64_t far  = std::min<uint64_t>(r, kFarthest);
        for (uint32_t y = far > cy ? 0U : cy - static_cast<uint32_t>(far); y < H && y <= cy + far; ++y) {
            const auto [x_lo, x_hi] = detail::circle_row(cx, far, y > cy ? y - cy : cy - y, W);
            if (detail::scan_row_any(row_ptr(y) + x_lo, x_hi - x_lo + 1u, mask)) return true;
        }
        return false;
    }

    /**
     * @brief Count occupied cells within Euclidean radius `r` of (cx, cy)
     *        in layer range [from, to].
     *
     * Same row-extent approach as `any_in_radius`; uses SIMD `scan_row_count`.
     *
     * @returns Number of occupied cells within the circle.
     */
    [[nodiscard]] uint32_t count_in_radius(uint32_t cx, uint32_t cy, uint32_t r,
                                           uint32_t from, uint32_t to) const noexcept {
        assert(cx < W && cy < H && from <= to && to < D);
        const uint64_t mask = detail::layer_range_mask(from, to);
        const uint64_t far  = std::min<uint64_t>(r, kFarthest);
        uint32_t count = 0u;
        for (uint32_t y = far > cy ? 0U : cy - static_cast<uint32_t>(far); y < H && y <= cy + far; ++y) {
            const auto [x_lo, x_hi] = detail::circle_row(cx, far, y > cy ? y - cy : cy - y, W);
            count += detail::scan_row_count(row_ptr(y) + x_lo, x_hi - x_lo + 1u, mask);
        }
        return count;
    }

    /**
     * @brief Invoke `fn(x, y, layer_mask)` for every non-empty cell within
     *        Euclidean radius `r` of (cx, cy) in layer range [from, to].
     *
     * `layer_mask` is the cell's full bitmap ANDed with the layer-range mask.
     *
     * @tparam Fn Callable matching `void(uint32_t x, uint32_t y, uint64_t mask)`.
     */
    template <typename Fn>
    void for_each_set_in_radius(uint32_t cx, uint32_t cy, uint32_t r,
                                uint32_t from, uint32_t to,
                                Fn&& fn) const noexcept(noexcept(fn(0u, 0u, 0ull))) {
        assert(cx < W && cy < H && from <= to && to < D);
        const uint64_t mask = detail::layer_range_mask(from, to);
        const uint64_t far  = std::min<uint64_t>(r, kFarthest);
        for (uint32_t y = far > cy ? 0U : cy - static_cast<uint32_t>(far); y < H && y <= cy + far; ++y) {
            const auto [x_lo, x_hi] = detail::circle_row(cx, far, y > cy ? y - cy : cy - y, W);
            for (uint32_t x = x_lo; x <= x_hi; ++x)
                if (const uint64_t snap = cells_[flat(x, y)].load(std::memory_order_relaxed) & mask) fn(x, y, snap);
        }
    }

    // ── Atomic bit flip ───────────────────────────────────────────────────────

    /**
     * @brief Atomically toggle a single layer bit (XOR).
     *
     * Useful for toggling doors, switches, destructible terrain, etc.
     * @param x     Column index [0, W).
     * @param y     Row index    [0, H).
     * @param layer Vertical layer [0, D).
     * @returns true if the bit is now set (after the toggle).
     */
    bool toggle(uint32_t x, uint32_t y, uint32_t layer) noexcept {
        assert(x < W && y < H && layer < D);
        const uint64_t bit  = uint64_t{1} << layer;
        const uint64_t prev = cells_[flat(x, y)].fetch_xor(bit,
                                                            std::memory_order_acq_rel);
        return (prev & bit) == 0u; // true = bit is now SET
    }

    // ── Column-level queries ──────────────────────────────────────────────────

    /**
     * @brief Test whether any layer is occupied at (x, y). ~1 ns.
     *
     * Equivalent to `snapshot(x, y) != 0`. Useful for broad-phase checks
     * before a more specific `any_in_range`.
     */
    [[nodiscard]] bool any_in_column(uint32_t x, uint32_t y) const noexcept {
        assert(x < W && y < H);
        return cells_[flat(x, y)].load(std::memory_order_acquire) != 0u;
    }

    /**
     * @brief Return the index of the lowest (ground-nearest) occupied layer.
     *
     * Returns D if no layer is set (no floor detected).
     * Uses `std::countr_zero` — single BSF/TZCNT instruction on x86/AArch64.
     *
     * @param x Column [0, W). @param y Row [0, H).
     * @returns Layer index in [0, D), or D if the column is empty.
     */
    [[nodiscard]] uint32_t lowest_layer(uint32_t x, uint32_t y) const noexcept {
        assert(x < W && y < H);
        const uint64_t snap = cells_[flat(x, y)].load(std::memory_order_acquire)
                              & kLayerMask;
        return snap ? static_cast<uint32_t>(std::countr_zero(snap)) : D;
    }

    /**
     * @brief Return the index of the highest (ceiling-nearest) occupied layer.
     *
     * Returns D if no layer is set.
     * Uses `std::countl_zero` — single BSR/CLZ instruction.
     *
     * @param x Column [0, W). @param y Row [0, H).
     * @returns Layer index in [0, D), or D if the column is empty.
     */
    [[nodiscard]] uint32_t highest_layer(uint32_t x, uint32_t y) const noexcept {
        assert(x < W && y < H);
        const uint64_t snap = cells_[flat(x, y)].load(std::memory_order_acquire)
                              & kLayerMask;
        return snap ? static_cast<uint32_t>(63u - std::countl_zero(snap)) : D;
    }

    /**
     * @brief Count the number of occupied layers in a single column. ~1 ns.
     *
     * Uses POPCNT — one instruction on modern CPUs.
     *
     * @param x Column [0, W). @param y Row [0, H).
     */
    [[nodiscard]] uint32_t count_layers(uint32_t x, uint32_t y) const noexcept {
        assert(x < W && y < H);
        return static_cast<uint32_t>(
            std::popcount(cells_[flat(x, y)].load(std::memory_order_acquire)
                          & kLayerMask));
    }

    // ── Grid-wide aggregates ──────────────────────────────────────────────────

    /**
     * @brief Total occupied layer-slots across the entire grid.
     *
     * Sums `popcount` over all W×H cells.  O(W×H).
     */
    [[nodiscard]] uint32_t count_total() const noexcept {
        uint32_t total = 0u;
        for (const auto& c : cells_)
            total += static_cast<uint32_t>(
                std::popcount(c.load(std::memory_order_relaxed) & kLayerMask));
        return total;
    }

    // ── Bulk-clear ────────────────────────────────────────────────────────────

    /**
     * @brief Clear all layers in [from, to] for every cell in a box.
     *
     * Useful for clearing explosion zones, opening passages, resetting rooms.
     *
     * @param x1,y1 Top-left corner (inclusive).
     * @param x2,y2 Bottom-right corner (inclusive).
     * @param from  First layer (inclusive).
     * @param to    Last  layer (inclusive).
     */
    void clear_box(uint32_t x1, uint32_t y1,
                   uint32_t x2, uint32_t y2,
                   uint32_t from, uint32_t to) noexcept {
        assert(x1 <= x2 && x2 < W && y1 <= y2 && y2 < H);
        assert(from <= to && to < D);
        const uint64_t mask = ~detail::layer_range_mask(from, to);
        for (uint32_t ry = y1; ry <= y2; ++ry)
            for (uint32_t rx = x1; rx <= x2; ++rx)
                cells_[flat(rx, ry)].fetch_and(mask, std::memory_order_release);
    }

    // ── Iteration ─────────────────────────────────────────────────────────────

    /**
     * @brief Invoke `fn(x, y, layer_mask)` for every non-empty cell.
     *
     * `layer_mask` is the full 64-bit layer bitmap for that cell.
     * Iteration order: row-major (y then x).
     *
     * Callback signature: `void fn(uint32_t x, uint32_t y, uint64_t mask)`.
     *
     * @tparam Fn Callable matching `void(uint32_t, uint32_t, uint64_t)`.
     */
    template <typename Fn>
    void for_each_set(Fn&& fn) const noexcept(noexcept(fn(0u, 0u, 0ull))) {
        for (uint32_t ry = 0u; ry < H; ++ry) {
            for (uint32_t rx = 0u; rx < W; ++rx) {
                const uint64_t snap =
                    cells_[flat(rx, ry)].load(std::memory_order_relaxed) & kLayerMask;
                if (snap) fn(rx, ry, snap);
            }
        }
    }

    /**
     * @brief Invoke `fn(x, y, layer_mask)` for every non-empty cell in a box
     *        with layers intersecting [from, to].
     *
     * `layer_mask` is the full bitmap ANDed with the layer-range mask.
     *
     * @tparam Fn Callable matching `void(uint32_t, uint32_t, uint64_t)`.
     */
    template <typename Fn>
    void for_each_set_in_box(uint32_t x1, uint32_t y1,
                              uint32_t x2, uint32_t y2,
                              uint32_t from, uint32_t to,
                              Fn&& fn) const noexcept(noexcept(fn(0u, 0u, 0ull))) {
        assert(x1 <= x2 && x2 < W && y1 <= y2 && y2 < H);
        assert(from <= to && to < D);
        const uint64_t range_mask = detail::layer_range_mask(from, to);
        for (uint32_t ry = y1; ry <= y2; ++ry) {
            for (uint32_t rx = x1; rx <= x2; ++rx) {
                const uint64_t snap =
                    cells_[flat(rx, ry)].load(std::memory_order_relaxed) & range_mask;
                if (snap) fn(rx, ry, snap);
            }
        }
    }

    // ── Grid-level bitwise operations ─────────────────────────────────────────

    /**
     * @brief OR `other` into this grid (union of occupied cells).
     *
     * Use case: merge spawned entities into the main obstacle grid.
     * @param other Must have identical W, H, D template parameters.
     */
    void merge_from(const GridBitset& other) noexcept {
        for (size_t i = 0u; i < kCells; ++i)
            cells_[i].fetch_or(
                other.cells_[i].load(std::memory_order_relaxed) & kLayerMask,
                std::memory_order_release);
    }

    /**
     * @brief AND this grid with `other` (keep only cells set in both).
     *
     * Use case: compute overlap between two visibility sets.
     * @param other Must have identical W, H, D template parameters.
     */
    void intersect_with(const GridBitset& other) noexcept {
        for (size_t i = 0u; i < kCells; ++i) {
            const uint64_t keep =
                other.cells_[i].load(std::memory_order_relaxed) & kLayerMask;
            cells_[i].fetch_and(keep, std::memory_order_release);
        }
    }

    /**
     * @brief AND-NOT `other` from this grid (remove cells set in `other`).
     *
     * Use case: remove obstacles that were destroyed in a physics event.
     * @param other Must have identical W, H, D template parameters.
     */
    void diff_from(const GridBitset& other) noexcept {
        for (size_t i = 0u; i < kCells; ++i) {
            const uint64_t remove =
                other.cells_[i].load(std::memory_order_relaxed) & kLayerMask;
            cells_[i].fetch_and(~remove, std::memory_order_release);
        }
    }

    // ── Raycasting (DDA) ─────────────────────────────────────────────────────

    /**
     * @brief Ray-cast result returned by `raycast()`.
     */
    struct RayHit {
        uint32_t x;          ///< Hit cell column.
        uint32_t y;          ///< Hit cell row.
        uint64_t layer_mask; ///< Full layer bitmap of the hit cell (ANDed with range).
        uint32_t steps;      ///< Number of grid steps taken until the hit.
    };

    /**
     * @brief Walk a DDA ray from (x0, y0) in direction (dx, dy) and return
     *        the first cell that has any layer set in [from, to].
     *
     * Uses the integer DDA (Digital Differential Analyzer) algorithm —
     * no floating-point divisions after setup.
     *
     * @param x0, y0   Ray origin (must be inside the grid).
     * @param dx, dy   Direction components (integers; at least one non-zero).
     * @param from, to Layer range to test against.
     * @param max_steps Maximum grid cells to traverse before giving up.
     * @returns `RayHit` on first occupied cell, or `std::nullopt` if nothing
     *          was hit within `max_steps` steps.
     */
    [[nodiscard]] std::optional<RayHit>
    raycast(int32_t x0, int32_t y0,
            int32_t dx, int32_t dy,
            uint32_t from, uint32_t to,
            uint32_t max_steps) const noexcept {
        assert(dx != 0 || dy != 0);
        assert(from <= to && to < D);
        assert(x0 >= 0 && static_cast<uint32_t>(x0) < W);
        assert(y0 >= 0 && static_cast<uint32_t>(y0) < H);

        const uint64_t range_mask = detail::layer_range_mask(from, to);

        // DDA: step sign and absolute deltas.
        const int32_t sx = (dx > 0) ? 1 : (dx < 0 ? -1 : 0);
        const int32_t sy = (dy > 0) ? 1 : (dy < 0 ? -1 : 0);
        // 64 bits: a direction may be as long as int32_t allows.
        const int64_t adx = std::abs(static_cast<int64_t>(dx));
        const int64_t ady = std::abs(static_cast<int64_t>(dy));

        int32_t cx = x0, cy = y0;
        int64_t err = adx - ady; // Bresenham error accumulator

        for (uint32_t step = 0u; step < max_steps; ++step) {
            // Bounds check — stop if ray leaves the grid.
            if (cx < 0 || cy < 0 ||
                static_cast<uint32_t>(cx) >= W ||
                static_cast<uint32_t>(cy) >= H)
                return std::nullopt;

            const uint64_t snap =
                cells_[flat(static_cast<uint32_t>(cx),
                            static_cast<uint32_t>(cy))]
                    .load(std::memory_order_relaxed) & range_mask;
            if (snap)
                return RayHit{static_cast<uint32_t>(cx),
                              static_cast<uint32_t>(cy),
                              snap, step};

            // Advance DDA.
            const int64_t e2 = 2 * err;
            if (e2 > -ady) { err -= ady; cx += sx; }
            if (e2 <  adx) { err += adx; cy += sy; }
        }
        return std::nullopt;
    }

    // ── Metadata ─────────────────────────────────────────────────────────────

    /** @brief Total number of cells (W × H). */
    [[nodiscard]] static constexpr size_t cell_count() noexcept { return kCells; }

private:
    /** @brief Flat row-major index. */
    [[nodiscard]] static constexpr size_t flat(uint32_t x, uint32_t y) noexcept {
        return static_cast<size_t>(y) * W + x;
    }

    // 64-byte alignment ensures each row of 8 cells shares a cache line boundary.
    alignas(64) std::atomic<uint64_t> cells_[kCells];
};

// ── GridBitset2D — pure 2D bitset with Morton-code Super-Blocks ───────────────

/**
 * @brief Wait-free 2D bitset with Morton-order cache-line blocking.
 *
 * Bits are packed into `uint64_t` "Super-Blocks" of 8×8 = 64 cells.
 * Within each Super-Block, cells are stored in Morton (Z-curve) order,
 * guaranteeing that spatially close cells are also close in memory.
 *
 * Super-Block layout:
 * - W and H are rounded up to the next multiple of 8 internally.
 * - Total storage = `((W+7)/8) * ((H+7)/8)` words of `uint64_t`.
 *
 * Read operations are wait-free (single atomic load).
 * Write operations use `fetch_or`/`fetch_and` (lock-free).
 *
 * @tparam W Grid width  (cells). Need not be a multiple of 8.
 * @tparam H Grid height (cells). Need not be a multiple of 8.
 */
template <uint32_t W, uint32_t H>
class GridBitset2D {
    static_assert(W > 0u, "Grid width must be positive");
    static_assert(H > 0u, "Grid height must be positive");

    // Super-Block dimensions: 8×8 = 64 bits per uint64_t word.
    static constexpr uint32_t kSBSize = 8u;
    // Number of Super-Blocks in each axis.
    static constexpr uint32_t kSBW = (W + kSBSize - 1u) / kSBSize;
    static constexpr uint32_t kSBH = (H + kSBSize - 1u) / kSBSize;
    // Total super-block count.
    static constexpr size_t kSBCount = static_cast<size_t>(kSBW) * kSBH;

public:
    /// Cells from left to right.
    static constexpr uint32_t kWidth  = W;
    /// Cells from top to bottom.
    static constexpr uint32_t kHeight = H;

    // ── Construction ─────────────────────────────────────────────────────────

    /** @brief Zero-initialize (all cells unoccupied). */
    GridBitset2D() noexcept {
        for (auto& w : words_)
            w.store(uint64_t{0}, std::memory_order_relaxed);
    }

    GridBitset2D(const GridBitset2D&)            = delete;
    GridBitset2D& operator=(const GridBitset2D&) = delete;

    // ── Write operations ─────────────────────────────────────────────────────

    /**
     * @brief Set (occupy) cell (x, y).
     * @param x Column [0, W). @param y Row [0, H).
     */
    void set(uint32_t x, uint32_t y) noexcept {
        assert(x < W && y < H);
        auto [word_idx, bit_idx] = locate(x, y);
        words_[word_idx].fetch_or(uint64_t{1} << bit_idx,
                                  std::memory_order_release);
    }

    /**
     * @brief Clear (vacate) cell (x, y).
     * @param x Column [0, W). @param y Row [0, H).
     */
    void clear(uint32_t x, uint32_t y) noexcept {
        assert(x < W && y < H);
        auto [word_idx, bit_idx] = locate(x, y);
        words_[word_idx].fetch_and(~(uint64_t{1} << bit_idx),
                                   std::memory_order_release);
    }

    /** @brief Reset all cells to zero. */
    void reset() noexcept {
        for (auto& w : words_)
            w.store(uint64_t{0}, std::memory_order_relaxed);
    }

    // ── Read operations (wait-free) ───────────────────────────────────────────

    /**
     * @brief Test whether cell (x, y) is occupied. ~2 ns.
     */
    [[nodiscard]] bool test(uint32_t x, uint32_t y) const noexcept {
        assert(x < W && y < H);
        auto [word_idx, bit_idx] = locate(x, y);
        return (words_[word_idx].load(std::memory_order_acquire) >> bit_idx) & 1u;
    }

    /**
     * @brief Check whether any cell in a box is occupied.
     *
     * Iterates at Super-Block granularity: if an entire SB word is zero
     * the block is skipped in O(1), otherwise individual bits are tested.
     *
     * @returns true on first occupied cell found.
     */
    [[nodiscard]] bool any_in_box(uint32_t x1, uint32_t y1,
                                  uint32_t x2, uint32_t y2) const noexcept {
        return !words_in_box(x1, y1, x2, y2, [this](size_t i, uint64_t mask) {
            return (words_[i].load(std::memory_order_relaxed) & mask) == 0;
        });
    }

    /**
     * @brief Return the raw 64-bit Super-Block containing (x, y).
     *
     * The Super-Block's bit layout is Morton-ordered within an 8×8 region.
     * Use `detail::morton2d_decode()` to interpret individual bits.
     */
    [[nodiscard]] uint64_t super_block_snapshot(uint32_t x, uint32_t y) const noexcept {
        assert(x < W && y < H);
        const size_t sb_idx = super_block_index(x, y);
        return words_[sb_idx].load(std::memory_order_acquire);
    }

    // ── Bit flip ─────────────────────────────────────────────────────────────

    /**
     * @brief Atomically toggle cell (x, y) — XOR 1 bit.
     *
     * Useful for toggling gates, destructible tiles, switches.
     * @returns true if the bit is now set (after the toggle).
     */
    bool toggle(uint32_t x, uint32_t y) noexcept {
        assert(x < W && y < H);
        auto [word_idx, bit_idx] = locate(x, y);
        const uint64_t bit  = uint64_t{1} << bit_idx;
        const uint64_t prev = words_[word_idx].fetch_xor(bit,
                                                         std::memory_order_acq_rel);
        return (prev & bit) == 0u;
    }

    // ── Bulk operations ───────────────────────────────────────────────────────

    /**
     * @brief Clear all cells in the axis-aligned box [x1,x2]×[y1,y2].
     *
     * Useful for room resets, explosion clearing, door openings.
     */
    void clear_box(uint32_t x1, uint32_t y1,
                   uint32_t x2, uint32_t y2) noexcept {
        words_in_box(x1, y1, x2, y2, [this](size_t i, uint64_t mask) {
            words_[i].fetch_and(~mask, std::memory_order_release);
            return true;
        });
    }

    // ── Aggregates ────────────────────────────────────────────────────────────

    /**
     * @brief Count all occupied cells in the grid.
     *
     * Sums POPCNT over all Super-Block words.  O(W×H / 64).
     */
    [[nodiscard]] uint32_t count_all() const noexcept {
        uint32_t total = 0u;
        for (const auto& w : words_)
            total += static_cast<uint32_t>(
                std::popcount(w.load(std::memory_order_relaxed)));
        return total;
    }

    /**
     * @brief Count occupied cells in a box.
     */
    [[nodiscard]] uint32_t count_in_box(uint32_t x1, uint32_t y1,
                                        uint32_t x2, uint32_t y2) const noexcept {
        uint32_t n = 0u;
        words_in_box(x1, y1, x2, y2, [&](size_t i, uint64_t mask) {
            n += static_cast<uint32_t>(std::popcount(words_[i].load(std::memory_order_relaxed) & mask));
            return true;
        });
        return n;
    }

    // ── Iteration ─────────────────────────────────────────────────────────────

    /**
     * @brief Invoke `fn(x, y)` for every occupied cell in the grid.
     *
     * Super-Block words that are zero are skipped in O(1), so sparse grids
     * are traversed efficiently.
     *
     * @tparam Fn Callable matching `void(uint32_t x, uint32_t y)`.
     */
    template <typename Fn>
    void for_each_set(Fn&& fn) const noexcept(noexcept(fn(0u, 0u))) {
        for_each_set_in_box(0u, 0u, W - 1u, H - 1u, fn);
    }

    /**
     * @brief Invoke `fn(x, y)` for every occupied cell in a box.
     *
     * @tparam Fn Callable matching `void(uint32_t x, uint32_t y)`.
     */
    template <typename Fn>
    void for_each_set_in_box(uint32_t x1, uint32_t y1,
                              uint32_t x2, uint32_t y2,
                              Fn&& fn) const noexcept(noexcept(fn(0u, 0u))) {
        words_in_box(x1, y1, x2, y2, [&](size_t i, uint64_t mask) {
            for (uint64_t word = words_[i].load(std::memory_order_relaxed) & mask; word != 0; word &= word - 1u) {
                uint32_t lx{}, ly{};
                detail::morton2d_decode(static_cast<uint32_t>(std::countr_zero(word)), lx, ly);
                fn(static_cast<uint32_t>(i % kSBW) * kSBSize + lx, static_cast<uint32_t>(i / kSBW) * kSBSize + ly);
            }
            return true;
        });
    }

    // ── Grid-level bitwise operations ─────────────────────────────────────────

    /**
     * @brief OR `other` into this grid (union).
     *
     * Use case: merge an entity's footprint into the collision map.
     */
    void merge_from(const GridBitset2D& other) noexcept {
        for (size_t i = 0u; i < kSBCount; ++i)
            words_[i].fetch_or(other.words_[i].load(std::memory_order_relaxed),
                               std::memory_order_release);
    }

    /**
     * @brief AND this grid with `other` (intersection).
     *
     * Use case: retain only cells visible to both player and enemy.
     */
    void intersect_with(const GridBitset2D& other) noexcept {
        for (size_t i = 0u; i < kSBCount; ++i)
            words_[i].fetch_and(other.words_[i].load(std::memory_order_relaxed),
                                std::memory_order_release);
    }

    /**
     * @brief AND-NOT `other` from this grid (remove cells in `other`).
     *
     * Use case: remove destroyed obstacles from the collision map.
     */
    void diff_from(const GridBitset2D& other) noexcept {
        for (size_t i = 0u; i < kSBCount; ++i) {
            const uint64_t remove = other.words_[i].load(std::memory_order_relaxed);
            words_[i].fetch_and(~remove, std::memory_order_release);
        }
    }

    // ── Raycasting (Bresenham DDA) ────────────────────────────────────────────

    /**
     * @brief Result returned by `raycast_2d()`.
     */
    struct RayHit {
        uint32_t x;      ///< Hit cell column.
        uint32_t y;      ///< Hit cell row.
        uint32_t steps;  ///< Steps taken until the hit.
    };

    /**
     * @brief Walk a Bresenham ray from (x0,y0) toward (x1,y1) and return
     *        the first occupied cell along the path.
     *
     * Terminates at the target cell or grid boundary.
     * Useful for line-of-sight, bullet traces, and corridor detection.
     *
     * @returns `RayHit` on first hit, or `std::nullopt` if the path is clear.
     */
    [[nodiscard]] std::optional<RayHit>
    raycast_2d(uint32_t x0, uint32_t y0,
               uint32_t x1, uint32_t y1) const noexcept {
        assert(x0 < W && y0 < H && x1 < W && y1 < H);

        const int32_t dx  = (int32_t)x1 - (int32_t)x0;
        const int32_t dy  = (int32_t)y1 - (int32_t)y0;
        const int32_t sx  = (dx > 0) ? 1 : -1;
        const int32_t sy  = (dy > 0) ? 1 : -1;
        int32_t adx = (dx < 0 ? -dx : dx);
        int32_t ady = (dy < 0 ? -dy : dy);
        int32_t err = adx - ady;
        int32_t cx  = (int32_t)x0;
        int32_t cy  = (int32_t)y0;

        const uint32_t max_steps = static_cast<uint32_t>(adx + ady + 1u);
        for (uint32_t s = 0u; s < max_steps; ++s) {
            if (test(static_cast<uint32_t>(cx), static_cast<uint32_t>(cy)))
                return RayHit{static_cast<uint32_t>(cx),
                              static_cast<uint32_t>(cy), s};
            if (cx == (int32_t)x1 && cy == (int32_t)y1) break;
            const int32_t e2 = 2 * err;
            if (e2 > -ady) { err -= ady; cx += sx; }
            if (e2 <  adx) { err += adx; cy += sy; }
        }
        return std::nullopt;
    }

    /** @brief Total cells (W × H). */
    [[nodiscard]] static constexpr size_t cell_count() noexcept {
        return static_cast<size_t>(W) * H;
    }

private:
    struct Location { size_t word_idx; uint32_t bit_idx; };

    /// The bits of a word with first <= x <= last (Axis 0), or the same for y (Axis 1).
    template <uint32_t Axis>
    [[nodiscard]] static constexpr uint64_t lines(uint32_t first, uint32_t last) noexcept {
        constexpr std::array<uint64_t, 8> kLine = [] {
            std::array<uint64_t, 8> t{};
            for (uint32_t i = 0; i < 64; ++i) {
                const uint32_t v = i >> Axis; // the coordinate is in bits 0, 2 and 4 of this
                t[(v & 1u) | ((v >> 1u) & 2u) | ((v >> 2u) & 4u)] |= uint64_t{1} << i;
            }
            return t;
        }();
        uint64_t m = 0;
        for (uint32_t k = first; k <= last; ++k) m |= kLine[k];
        return m;
    }

    /// Call `f(word, bits in the box)` until it returns false. True if it never did.
    template <typename F>
    static bool words_in_box(uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2, F&& f) {
        assert(x1 <= x2 && x2 < W && y1 <= y2 && y2 < H);
        for (uint32_t by = y1 / kSBSize; by <= y2 / kSBSize; ++by) {
            const uint64_t rows = lines<1>(by == y1 / kSBSize ? y1 % kSBSize : 0u, by == y2 / kSBSize ? y2 % kSBSize : 7u);
            for (uint32_t bx = x1 / kSBSize; bx <= x2 / kSBSize; ++bx) {
                const uint64_t cols = lines<0>(bx == x1 / kSBSize ? x1 % kSBSize : 0u, bx == x2 / kSBSize ? x2 % kSBSize : 7u);
                if (!f(static_cast<size_t>(by) * kSBW + bx, rows & cols)) return false;
            }
        }
        return true;
    }

    /**
     * @brief Compute the Super-Block word index and bit position for (x, y).
     *
     * Within each 8×8 Super-Block, cells are indexed by their 2D Morton code
     * so spatially adjacent cells share cache lines.
     */
    [[nodiscard]] static Location locate(uint32_t x, uint32_t y) noexcept {
        // Super-Block coordinates
        const uint32_t sbx = x / kSBSize;
        const uint32_t sby = y / kSBSize;
        // Local coordinates within the Super-Block [0, 7]
        const uint32_t lx  = x % kSBSize;
        const uint32_t ly  = y % kSBSize;
        // Morton code within the Super-Block (6 bits for 8×8)
        const uint32_t morton = detail::morton2d(lx, ly);
        // Flat Super-Block index (row-major over super-blocks)
        const size_t sb_idx = static_cast<size_t>(sby) * kSBW + sbx;
        return {sb_idx, morton & 63u};
    }

    [[nodiscard]] static size_t super_block_index(uint32_t x, uint32_t y) noexcept {
        return static_cast<size_t>(y / kSBSize) * kSBW + (x / kSBSize);
    }

    alignas(64) std::atomic<uint64_t> words_[kSBCount];
};

} // namespace qbuem
