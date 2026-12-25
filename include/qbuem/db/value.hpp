#pragma once

/**
 * @file qbuem/db/value.hpp
 * @brief db::Value — a parameter or a column of a result, without owning text.
 * @defgroup qbuem_db_value db::Value
 * @ingroup qbuem_db
 *
 * NULL, an integer (`int64_t`), a number (`double`), a `bool`, a text (`std::string_view`) or
 * bytes (`BufferView`). Text and bytes are references: what they refer to has to live until the
 * query has been answered, or for as long as the row they came from.
 *
 * @code
 * db::Value v1 = db::null;
 * db::Value v2 = int64_t{42};
 * db::Value v3 = 3.14;
 * db::Value v4 = std::string_view{"hello"};
 *
 * db::Value v5 = "hello";
 *
 * if (v2.is<int64_t>()) {
 *     int64_t n = v2.get<int64_t>();
 * }
 * @endcode
 * @{
 */

#include <qbuem/common.hpp>

#include <algorithm>
#include <array>
#include <concepts>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace qbuem::db {

// ─── Null sentinel ────────────────────────────────────────────────────────────

/** @brief Tag type representing SQL NULL. */
struct Null {
    constexpr bool operator==(Null) const noexcept { return true; }
};

/** @brief SQL NULL singleton. */
inline constexpr Null null{};

// ─── Value ────────────────────────────────────────────────────────────────────

/** @brief See the top of this file. */
class Value {
public:
    /** @brief List of supported types. */
    enum class Type : uint8_t {
        Null    = 0,
        Int64   = 1,
        Float64 = 2,
        Bool    = 3,
        Text    = 4,  ///< UTF-8 string (zero-copy view)
        Blob    = 5,  ///< Binary data (zero-copy view)
    };

    // ── Constructors ────────────────────────────────────────────────────────

    /** @brief Default initialization to NULL. */
    constexpr Value() noexcept : type_(Type::Null), i64_(0) {}

    /** @brief Initializes to NULL. */
    constexpr Value(Null) noexcept : type_(Type::Null), i64_(0) {} // NOLINT

    /**
     * @brief Any integer that fits into `int64_t`, whatever its type. For `uint64_t` and `size_t`
     *        say what you want: `Value(static_cast<int64_t>(n))`.
     */
    template <std::integral T>
        requires (!std::same_as<T, bool> && (std::is_signed_v<T> || sizeof(T) < sizeof(int64_t)))
    constexpr Value(T v) noexcept : type_(Type::Int64), i64_(static_cast<int64_t>(v)) {} // NOLINT

    /** @brief A number. */
    constexpr Value(double v) noexcept : type_(Type::Float64), f64_(v) {} // NOLINT
    /// The same with less precision.
    constexpr Value(float v) noexcept : type_(Type::Float64), f64_(v) {} // NOLINT

    /** @brief A boolean, and nothing that merely converts to one, such as a pointer. */
    template <std::same_as<bool> T>
    constexpr Value(T v) noexcept : type_(Type::Bool), i64_(v ? 1 : 0) {} // NOLINT

    /** @brief A text. Not copied. */
    constexpr Value(std::string_view sv) noexcept // NOLINT
        : type_(Type::Text), text_(sv) {}
    /// The same for a string that ends with a 0.
    constexpr Value(const char *s) noexcept // NOLINT
        : type_(Type::Text), text_(s) {}
    /// The same for a string, which must stay as long as this.
    Value(const std::string &s) noexcept // NOLINT
        : type_(Type::Text), text_(s) {}

    /** @brief Bytes. Not copied. */
    constexpr Value(BufferView bv) noexcept // NOLINT
        : type_(Type::Blob), blob_(bv) {}

    // ── Type checks ─────────────────────────────────────────────────────────

    /** @brief Returns the currently stored type. */
    [[nodiscard]] constexpr Type type() const noexcept { return type_; }

    /** @brief Checks whether the value is NULL. */
    [[nodiscard]] constexpr bool is_null() const noexcept {
        return type_ == Type::Null;
    }

    /**
     * @brief Checks whether the value holds a specific type.
     * @tparam T Type to check (int64_t, double, bool, std::string_view, BufferView, Null).
     */
    template <typename T>
    [[nodiscard]] constexpr bool is() const noexcept {
        if constexpr (std::is_same_v<T, Null>)
            return type_ == Type::Null;
        else if constexpr (std::is_same_v<T, int64_t>)
            return type_ == Type::Int64;
        else if constexpr (std::is_same_v<T, double>)
            return type_ == Type::Float64;
        else if constexpr (std::is_same_v<T, bool>)
            return type_ == Type::Bool;
        else if constexpr (std::is_same_v<T, std::string_view>)
            return type_ == Type::Text;
        else if constexpr (std::is_same_v<T, BufferView>)
            return type_ == Type::Blob;
        else
            return false;
    }

    // ── Value extraction ────────────────────────────────────────────────────

    /**
     * @brief The value, if it is of this type. Of another type, also of NULL: 0, false or empty.
     *
     * Nothing is converted. `is<T>()` and `is_null()` tell what it is.
     */
    template <typename T>
    [[nodiscard]] constexpr T get() const noexcept {
        if constexpr (std::is_same_v<T, int64_t>) return is<T>() ? i64_ : 0;
        else if constexpr (std::is_same_v<T, double>) return is<T>() ? f64_ : 0.0;
        else if constexpr (std::is_same_v<T, bool>) return is<T>() && i64_ != 0;
        else if constexpr (std::is_same_v<T, std::string_view>) return is<T>() ? text_ : std::string_view{};
        else if constexpr (std::is_same_v<T, BufferView>) return is<T>() ? blob_ : BufferView{};
        else static_assert(sizeof(T) == 0, "int64_t, double, bool, std::string_view or BufferView");
    }

    // ── Comparison operators ────────────────────────────────────────────────

    [[nodiscard]] bool operator==(const Value& o) const noexcept {
        if (type_ != o.type_) return false;
        switch (type_) {
            case Type::Null:    return true;
            case Type::Int64:   return i64_  == o.i64_;
            case Type::Float64: return f64_  == o.f64_;
            case Type::Bool:    return i64_  == o.i64_;
            case Type::Text:    return text_  == o.text_;
            case Type::Blob:    return std::ranges::equal(blob_, o.blob_);
        }
        return false;
    }

    /// Do they differ?
    [[nodiscard]] bool operator!=(const Value& o) const noexcept {
        return !(*this == o);
    }

private:
    Type type_;

    union {
        int64_t      i64_;
        double       f64_;
        std::string_view text_;
        BufferView   blob_;
    };
};

static_assert(sizeof(Value) == 24);

// ─── Params ───────────────────────────────────────────────────────────────────

/** @brief Up to N parameters. A plain array of `Value` does the same. */
template <size_t N = 8>
struct BoundParams {
    /// The first `count` of them are parameters.
    std::array<Value, N> values{};
    /// How many there are.
    size_t count{0};

    /** @returns false if there are N already: the query must not be sent then. */
    [[nodiscard]] bool bind(Value v) noexcept {
        if (count == N) return false;
        values[count++] = v;
        return true;
    }

    /// All of them, for a query.
    [[nodiscard]] std::span<const Value> span() const noexcept {
        return {values.data(), count};
    }
};

} // namespace qbuem::db

/** @} */
