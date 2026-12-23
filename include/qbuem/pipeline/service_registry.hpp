#pragma once

/**
 * @file qbuem/pipeline/service_registry.hpp
 * @brief Finds shared objects by their type: what the functions of a pipeline need to do their work.
 * @defgroup qbuem_service_registry ServiceRegistry
 * @ingroup qbuem_pipeline
 *
 * A registry may have a parent, which is asked for what it does not know itself. All functions
 * can be called by any thread. A lookup takes a lock: look up what a hot loop needs beforehand.
 * @{
 */

#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <typeindex>
#include <typeinfo>
#include <unordered_map>
#include <utility>

namespace qbuem {

class ServiceRegistry {
public:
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
    if (auto p = get<T>()) return *p;
    std::shared_ptr<Service> service;
    {
      const std::lock_guard lock(mu_);
      auto &place = services_[typeid(T)];
      if (!place) place = std::make_shared<Service>([]() -> std::shared_ptr<void> { return std::make_shared<T>(); });
      service = place;
    }
    return *std::static_pointer_cast<T>(service->get());
  }

  [[nodiscard]] ServiceRegistry *parent() const noexcept { return parent_; }

private:
  class Service {
  public:
    explicit Service(std::shared_ptr<void> instance) : instance_(std::move(instance)) {}
    explicit Service(std::function<std::shared_ptr<void>()> factory) : factory_(std::move(factory)) {}
    const std::shared_ptr<void> &get() {
      std::call_once(once_, [this] {
        if (factory_) instance_ = factory_();
      });
      return instance_;
    }

  private:
    std::once_flag once_;
    std::function<std::shared_ptr<void>()> factory_;
    std::shared_ptr<void> instance_;
  };

  void set(std::type_index type, std::shared_ptr<Service> service) {
    const std::lock_guard lock(mu_);
    services_[type].swap(service);
  }

  [[nodiscard]] std::shared_ptr<void> lookup(std::type_index type) const {
    std::shared_ptr<Service> service;
    {
      const std::shared_lock lock(mu_);
      if (const auto it = services_.find(type); it != services_.end()) service = it->second;
    }
    if (service) return service->get(); // a factory runs without the lock
    return parent_ != nullptr ? parent_->lookup(type) : nullptr;
  }

  mutable std::shared_mutex mu_;
  std::unordered_map<std::type_index, std::shared_ptr<Service>> services_;
  ServiceRegistry *parent_;
};

inline ServiceRegistry &global_registry() {
  static ServiceRegistry instance;
  return instance;
}

} // namespace qbuem

/** @} */
