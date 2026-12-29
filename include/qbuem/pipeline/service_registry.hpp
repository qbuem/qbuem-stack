#pragma once

/**
 * @file qbuem/pipeline/service_registry.hpp
 * @brief Finds shared objects by their type: what the functions of a pipeline need to do their work.
 * @defgroup qbuem_service_registry ServiceRegistry
 * @ingroup qbuem_pipeline
 *
 * A registry may have a parent, which is asked for what it does not know itself. All functions
 * can be called by any thread. A lookup takes about 40 ns; with several threads at the same time `get()` takes
 * 400, because all of them count the owners of the object, and `get_or_create()`, which gives a reference,
 * still 40. Look up what a hot loop needs beforehand.
 * @{
 */

#include <qbuem/core/striped.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <typeindex>
#include <typeinfo>
#include <unordered_map>
#include <utility>

namespace qbuem {

/// Objects that stages share, one for each type. From any thread.
class ServiceRegistry {
public:
  /// @param parent Asked for what is not here. Must live longer.
  explicit ServiceRegistry(ServiceRegistry *parent = nullptr) : parent_(parent) {}
  ServiceRegistry(const ServiceRegistry &) = delete;
  ServiceRegistry &operator=(const ServiceRegistry &) = delete;

  /// Replaces what was registered for the type.
  template <typename T>
  void register_singleton(std::shared_ptr<T> instance) {
    set(typeid(T), std::make_shared<Service>(std::move(instance)));
  }

  /// `factory` is called at the first use, once. It may use the registry, but not ask for `T`.
  template <typename T>
  void register_factory(std::function<std::shared_ptr<T>()> factory) {
    set(typeid(T), std::make_shared<Service>([f = std::move(factory)]() -> std::shared_ptr<void> { return f(); }));
  }

  /// Null if there is none.
  template <typename T>
  [[nodiscard]] std::shared_ptr<T> get() const {
    return std::static_pointer_cast<T>(lookup(typeid(T)));
  }

  /// @throws std::out_of_range if there is none
  template <typename T>
  [[nodiscard]] std::shared_ptr<T> require() const {
    auto p = get<T>();
    if (!p) throw std::out_of_range(std::string("ServiceRegistry: no ") + typeid(T).name());
    return p;
  }

  /// Creates a `T()` here if neither this registry nor a parent has one.
  template <typename T>
  [[nodiscard]] T &get_or_create() {
    if (void *p = peek(typeid(T)); p != nullptr) return *static_cast<T *>(p);
    if (auto p = get<T>()) return *p;
    // Before it is entered: without memory for it there would be an entry with nothing in it.
    auto service = std::make_shared<Service>([]() -> std::shared_ptr<void> { return std::make_shared<T>(); });
    {
      const std::lock_guard lock(mu_);
      auto &place = services_.try_emplace(typeid(T), service).first->second;
      const auto *made = place->made();
      if (made != nullptr && *made == nullptr) place = service;
      else service = place;
    }
    return *std::static_pointer_cast<T>(service->get());
  }

  /// Null if there is none.
  [[nodiscard]] ServiceRegistry *parent() const noexcept { return parent_; }

private:
  class Service {
  public:
    explicit Service(std::shared_ptr<void> instance) : instance_(std::move(instance)), is_made_(true) {}
    explicit Service(std::function<std::shared_ptr<void>()> factory) : factory_(std::move(factory)) {}
    const std::shared_ptr<void> &get() {
      if (is_made_.load(std::memory_order_acquire)) return instance_;
      // No std::call_once: if the factory throws the next one shall try again, and not all of those can do that.
      const std::lock_guard lock(making_);
      if (!is_made_.load(std::memory_order_relaxed)) {
        if (factory_) instance_ = factory_();
        is_made_.store(true, std::memory_order_release);
      }
      return instance_;
    }
    /// Null if the factory has not run yet.
    [[nodiscard]] const std::shared_ptr<void> *made() const noexcept {
      return is_made_.load(std::memory_order_acquire) ? &instance_ : nullptr;
    }

  private:
    std::mutex making_;
    std::function<std::shared_ptr<void>()> factory_;
    std::shared_ptr<void> instance_;
    std::atomic<bool> is_made_{false};
  };

  void set(std::type_index type, std::shared_ptr<Service> service) {
    const std::lock_guard lock(mu_);
    services_[type].swap(service); // if there is no memory for the entry it has not been made
  }

  [[nodiscard]] std::shared_ptr<void> lookup(std::type_index type) const {
    std::shared_ptr<Service> service;
    {
      const std::lock_guard lock(mu_.for_reading());
      if (const auto it = services_.find(type); it != services_.end()) {
        if (const auto *made = it->second->made()) return *made;
        service = it->second;
      }
    }
    if (service) return service->get(); // a factory runs without the lock
    return parent_ != nullptr ? parent_->lookup(type) : nullptr;
  }

  /// The instance, if there is one already, without counting that somebody uses it.
  [[nodiscard]] void *peek(std::type_index type) const {
    {
      const std::lock_guard lock(mu_.for_reading());
      if (const auto it = services_.find(type); it != services_.end()) {
        const auto *made = it->second->made();
        return made != nullptr ? made->get() : nullptr;
      }
    }
    return parent_ != nullptr ? parent_->peek(type) : nullptr;
  }

  mutable detail::StripedMutex mu_;
  std::unordered_map<std::type_index, std::shared_ptr<Service>> services_;
  ServiceRegistry *parent_;
};

/// The one of the program.
inline ServiceRegistry &global_registry() {
  static ServiceRegistry instance;
  return instance;
}

} // namespace qbuem

/** @} */
