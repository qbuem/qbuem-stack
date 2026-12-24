#pragma once

/**
 * @file qbuem/entity/entity_router.hpp
 * @brief Reusable, extensible entity framework — type-tagged serialization +
 *        dispatch for game / web-server entities, built on qbuem-json.
 * @ingroup qbuem_entity
 *
 * An **entity** here is just any plain struct registered with
 * `QBUEM_JSON_FIELDS(T, ...)` (so it already gets JSON via `qbuem::read/write`
 * and binary CBOR via `qbuem::cbor::encode/decode`). There is **no base class
 * and no vtable** — a game's `Weapon`/`Monster` or a web `User`/`Order` stays a
 * cache-friendly POD-ish struct. qbuem-json owns serialization; this header adds
 * only the cross-project **reuse layer** that both games and web servers want:
 *
 *  - **Extensible registry:** each project registers its own entity types by
 *    name with `on<T>(name, handler)` — adding a new entity type never touches a
 *    central enum/variant.
 *  - **Self-describing envelope:** `encode<T>()` wraps an entity as
 *    `[u16 name_len][name][CBOR payload]` — a heterogeneous, transport-friendly
 *    byte string you can put on a socket, an `SHMChannel` (as bytes), a save
 *    file, or a DB blob.
 *  - **Typed dispatch:** `dispatch(bytes)` reads the tag and routes to the
 *    correct typed handler.
 *
 * For human-readable / single-type I/O use qbuem-json directly
 * (`qbuem::write(e)` / `qbuem::read<T>(json)`); this layer is for tagged,
 * polymorphic entity *streams*.
 *
 * The header is empty if qbuem-json cannot be included.
 *
 * @code
 * struct Weapon  { std::string name; int damage; float range; };
 * struct Monster { std::string id; int hp; std::vector<std::string> drops; };
 * QBUEM_JSON_FIELDS(Weapon,  name, damage, range)
 * QBUEM_JSON_FIELDS(Monster, id, hp, drops)
 *
 * qbuem::entity::EntityRouter r;
 * r.on<Weapon>("weapon",  [](const Weapon& w)  { equip(w); });
 * r.on<Monster>("monster",[](const Monster& m) { spawn(m); });
 *
 * std::string wire = r.encode(Weapon{"Excalibur", 120, 2.5f}); // send over socket/SHM
 * r.dispatch(wire);                                            // → calls equip(w)
 * @endcode
 */

#if __has_include(<qbuem_json/qbuem_json.hpp>)

#include <qbuem_json/qbuem_json.hpp>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <typeindex>
#include <unordered_map>

namespace qbuem::entity {

/**
 * @brief A number that identifies an entity. Entities may as well use a `std::string id` field.
 */
enum class EntityId : std::uint64_t {};

/**
 * @brief Writes entities together with the name of their type and gives them to the handler of it.
 *
 * Register all types first. After that any number of threads may encode and dispatch.
 */
class EntityRouter {
public:
  /**
   * @brief Register @p T under a name, with the handler for what arrives under it.
   *
   * A name belongs to one type and a type is written under one name: the last registration of
   * either counts. What arrives under an earlier name of the type still finds its handler.
   * @tparam T A type with `QBUEM_JSON_FIELDS(T, ...)`.
   * @throws std::length_error if the name is longer than 65535 bytes.
   */
  template <typename T>
  void on(std::string type_name, std::function<void(const T &)> handler) {
    if (type_name.size() > UINT16_MAX) throw std::length_error("EntityRouter: the name is too long");
    // Otherwise encode() would write another type under this name.
    std::erase_if(names_, [&](const auto &known) { return known.second == type_name; });
    names_.insert_or_assign(std::type_index(typeid(T)), type_name);
    handlers_.insert_or_assign(std::move(type_name), [h = std::move(handler)](std::string_view payload) {
      T entity{};
      try {
        qbuem::cbor::decode_into(payload, entity);
      } catch (const std::bad_alloc &) {
        throw;
      } catch (const std::exception &) {
        return false;
      }
      h(entity);
      return true;
    });
  }

  /** @brief @p e as `[u16 name_len][name][CBOR]`. Empty if its type is not registered. */
  template <typename T>
  [[nodiscard]] std::string encode(const T &e) const {
    const std::string_view name = type_name<T>();
    std::string out;
    if (name.empty() && !names_.contains(std::type_index(typeid(T)))) return out;
    out.reserve(64 + name.size());
    out.push_back(static_cast<char>(name.size() >> 8));
    out.push_back(static_cast<char>(name.size() & 0xFF));
    out.append(name);
    qbuem::cbor::encode_to(out, e);
    return out;
  }

  /**
   * @brief Decode what `encode()` made and call the handler of its type.
   *
   * The bytes may come from anywhere. What the handler throws gets through to the caller.
   * @returns true if the handler was called, false if the bytes are damaged or the type is unknown.
   */
  bool dispatch(std::string_view envelope) const {
    if (envelope.size() < 2) return false;
    const std::size_t length = static_cast<std::size_t>(static_cast<unsigned char>(envelope[0])) << 8 |
                               static_cast<unsigned char>(envelope[1]);
    envelope.remove_prefix(2);
    if (envelope.size() < length) return false;
    const auto it = handlers_.find(envelope.substr(0, length));
    return it != handlers_.end() && it->second(envelope.substr(length));
  }

  /** @brief The name under which @p T is written, empty if it has none. */
  template <typename T>
  [[nodiscard]] std::string_view type_name() const {
    const auto it = names_.find(std::type_index(typeid(T)));
    return it == names_.end() ? std::string_view{} : std::string_view{it->second};
  }

  /** @brief Number of names that have a handler. */
  [[nodiscard]] std::size_t registered_count() const noexcept { return handlers_.size(); }

private:
  struct Hash {
    using is_transparent = void;
    std::size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
  };

  std::unordered_map<std::type_index, std::string> names_;
  std::unordered_map<std::string, std::function<bool(std::string_view)>, Hash, std::equal_to<>> handlers_;
};

} // namespace qbuem::entity

#endif // __has_include(<qbuem_json/qbuem_json.hpp>)
