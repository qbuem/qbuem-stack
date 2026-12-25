#pragma once

/**
 * @file qbuem/entity/entity_router.hpp
 * @brief Messages of many types in one stream: written with the name of their type, given to the handler of it.
 * @ingroup qbuem_entity
 *
 * The types are plain structs, without a base class. How one becomes bytes is up to the `Format`, because this library has no
 * JSON or other format of its own for your types:
 *
 * @code
 * struct Weapon  { std::string name; int damage; };
 * struct Monster { std::string id; std::vector<std::string> drops; };
 *
 * struct Json { // with qbuem-json, or anything else
 *   template <typename T> static void write(std::string &out, const T &v) { out += qbuem::write(v); }
 *   template <typename T> static bool read(std::string_view bytes, T &v);   // false if they are damaged
 * };
 *
 * qbuem::entity::EntityRouter<Json> r;
 * r.on<Weapon>("weapon",   [](const Weapon &w)  { equip(w); });
 * r.on<Monster>("monster", [](const Monster &m) { spawn(m); });
 *
 * std::string wire = r.encode(Weapon{"Excalibur", 120}); // for a socket, an SHMByteChannel, a file
 * r.dispatch(wire);                                      // calls equip()
 * @endcode
 */

#include <cstddef>
#include <cstdint>
#include <functional>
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
 * @tparam Format Has `write(std::string &out, const T &)`, which appends, and `bool read(std::string_view, T &)`, both static.
 */
template <typename Format>
class EntityRouter {
public:
  /**
   * @brief Register @p T under a name, with the handler for what arrives under it.
   *
   * A name belongs to one type and a type is written under one name: the last registration of
   * either counts. What arrives under an earlier name of the type still finds its handler.
   * @tparam T A type that the format knows, and that can be made without arguments.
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
      if (!Format::read(payload, entity)) return false;
      h(entity);
      return true;
    });
  }

  /** @brief @p e as `[u16 name_len][name][what the format writes]`. Empty if its type is not registered. */
  template <typename T>
  [[nodiscard]] std::string encode(const T &e) const {
    const std::string_view name = type_name<T>();
    std::string out;
    if (name.empty() && !names_.contains(std::type_index(typeid(T)))) return out;
    out.reserve(64 + name.size());
    out.push_back(static_cast<char>(name.size() >> 8));
    out.push_back(static_cast<char>(name.size() & 0xFF));
    out.append(name);
    Format::write(out, e);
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
