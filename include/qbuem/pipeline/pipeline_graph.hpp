#pragma once

/**
 * @file qbuem/pipeline/pipeline_graph.hpp
 * @brief Stages connected in any way that has no cycle: branches, conditions, joins.
 * @defgroup qbuem_pipeline_graph PipelineGraph
 * @ingroup qbuem_pipeline
 *
 * @code
 * PipelineGraph<Order> g;
 * g.node("parse", parse).node("small", small).node("large", large, 4)
 *     .edge_if("parse", "large", [](const Order &o) { return o.qty > 1000; })
 *     .edge_if("parse", "small", [](const Order &o) { return o.qty <= 1000; })
 *     .source("parse").sink("small").sink("large");
 * if (!g.start(dispatcher)) { ... } // a cycle, or a name that does not exist
 * @endcode
 *
 * A node's result goes to every successor whose condition holds, as a copy, and to output() if
 * the node is a sink. A node with several predecessors gets the items of all of them; its input
 * ends when all of them have ended. A result that no edge takes is dropped. To make one item of what the branches have made
 * of the same one see Gather in join.hpp.
 *
 * Declare the dispatcher before the graph. If it is destroyed first, it stops the graph.
 * @{
 */

#include <qbuem/pipeline/concepts.hpp>
#include <qbuem/pipeline/context.hpp>
#include <qbuem/pipeline/stage.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qbuem {

/// Stages for one type of item with any connections between them that do not go round in a circle.
template <typename T>
class PipelineGraph {
  using Channel = AsyncChannel<ContextualItem<T>>;

public:
  /**
   * @param default_chan_cap Capacity of the nodes' inputs and of the output.
   * @param registry What `ActionEnv::registry` is. Null: global_registry().
   */
  explicit PipelineGraph(size_t default_chan_cap = 256, ServiceRegistry *registry = nullptr)
      : shared_(std::make_shared<Shared>()), default_chan_cap_(default_chan_cap) {
    shared_->registry = registry != nullptr ? registry : &global_registry();
    shared_->output = std::make_shared<Channel>(default_chan_cap);
  }
  PipelineGraph(const PipelineGraph &) = delete;
  PipelineGraph &operator=(const PipelineGraph &) = delete;
  PipelineGraph(PipelineGraph &&) noexcept = default;
  PipelineGraph &operator=(PipelineGraph &&o) noexcept {
    if (this != &o) {
      stop();
      shared_ = std::move(o.shared_);
      edges_ = std::move(o.edges_);
      sources_ = std::move(o.sources_);
      sinks_ = std::move(o.sinks_);
      default_chan_cap_ = o.default_chan_cap_;
      started_ = o.started_;
    }
    return *this;
  }
  /// Stops it. Call drain() before if what it has received shall be finished.
  ~PipelineGraph() { stop(); }

  // ─── Building, before start() and in any order ────────────────────────────

  /// A name that is used again replaces the node.
  template <typename FnT>
    requires ActionFn<FnT, T, T>
  PipelineGraph &node(std::string name, FnT fn, size_t workers = 1, size_t chan_cap = 0) {
    auto n = std::make_shared<Node>();
    n->name = name;
    n->workers = std::max<size_t>(workers, 1);
    n->fn = std::move(fn);
    n->in = std::make_shared<Channel>(chan_cap != 0 ? chan_cap : default_chan_cap_);
    shared_->nodes[std::move(name)] = std::move(n);
    return *this;
  }

  /// From one stage to another, for all items. Several from one stage give each a copy.
  PipelineGraph &edge(std::string from, std::string to) { return edge_if(std::move(from), std::move(to), nullptr); }

  /// Only for results for which `predicate` is true. The workers of `from` call it at the same time.
  PipelineGraph &edge_if(std::string from, std::string to, std::function<bool(const T &)> predicate) {
    edges_.push_back({std::move(from), std::move(to), std::move(predicate)});
    return *this;
  }

  /// push() gives every item to all sources.
  PipelineGraph &source(std::string node_name) { return add(sources_, std::move(node_name)); }
  /// The results of this node are in output().
  PipelineGraph &sink(std::string node_name) { return add(sinks_, std::move(node_name)); }

  /// Called when a node's function fails; the item is lost.
  PipelineGraph &on_error(ItemErrorFn f) {
    shared_->on_error = std::move(f);
    return *this;
  }

  /// Every edge, source and sink names a node, there are a source and a sink, and no cycle.
  [[nodiscard]] bool validate() const {
    const auto known = [&](const std::string &name) { return shared_->nodes.contains(name); };
    return !sources_.empty() && !sinks_.empty() && std::ranges::all_of(sources_, known) &&
           std::ranges::all_of(sinks_, known) &&
           std::ranges::all_of(edges_, [&](const Edge &e) { return known(e.from) && known(e.to); }) && !has_cycle();
  }

  // ─── Running ──────────────────────────────────────────────────────────────

  /// False, and nothing runs, unless every edge, source and sink names a node and there is no cycle.
  [[nodiscard("nothing runs if this is false")]] bool start(Dispatcher &dispatcher) {
    auto &nodes = shared_->nodes;
    const auto known = [&](const std::string &name) { return nodes.contains(name); };
    if (started_ || nodes.empty() || !std::ranges::all_of(sources_, known) || !std::ranges::all_of(sinks_, known) ||
        !std::ranges::all_of(edges_, [&](const Edge &e) { return known(e.from) && known(e.to); }) || has_cycle())
      return false;
    started_ = true;
    size_t missing = 0; // workers that are counted and do not run
    try {
      launch(dispatcher, missing);
    } catch (...) { // no memory: those that run end, and nobody waits for the others
      stop();
      for (; missing > 0; --missing) shared_->workers.leave();
      throw;
    }
    return true;
  }

private:
  void launch(Dispatcher &dispatcher, size_t &missing) {
    auto &nodes = shared_->nodes;
    dispatcher.stop_at_end(shared_, [](void *shared) { stop(*static_cast<Shared *>(shared)); });
    // The input of a node is closed when all who send to it have ended; push() is one of them.
    for (const Edge &e : edges_) {
      const auto &to = nodes.at(e.to);
      nodes.at(e.from)->next.push_back({to, e.when});
      to->senders.fetch_add(1, std::memory_order_relaxed);
    }
    for (const auto &name : sources_) {
      nodes.at(name)->senders.fetch_add(1, std::memory_order_relaxed);
      shared_->sources.push_back(nodes.at(name));
    }
    for (const auto &name : sinks_) {
      nodes.at(name)->is_sink = true;
      shared_->senders.fetch_add(1, std::memory_order_relaxed);
    }
    for (auto &[name, n] : nodes) {
      if (n->senders.load(std::memory_order_relaxed) == 0) n->in->close(); // can never get anything
      n->running.store(n->workers, std::memory_order_relaxed);
      shared_->workers.enter(n->workers);
      missing += n->workers;
    }
    for (auto &[name, n] : nodes)
      for (size_t i = 0; i < n->workers; ++i, --missing) dispatcher.spawn(worker(shared_, n, i));
  }

public:

  /// Waits while a source's input is full. An error before start() and after drain() or stop().
  StageStep<void> push(T item, Context ctx = {}) {
    const auto &sources = shared_->sources;
    if (sources.empty()) return unexpected(std::make_error_code(std::errc::not_connected));
    ContextualItem<T> it{std::move(item), std::move(ctx)};
    for (size_t i = 0; i < sources.size(); ++i) {
      const bool last = i + 1 == sources.size();
      if (last) {
        if (sources[i]->in->send_batch({&it, 1}) == 1) break;
      } else if (sources[i]->in->try_send(it)) {
        continue;
      }
      return push(shared_, std::move(it), i);
    }
    return Result<void>{};
  }
  /// False if a source did not take it; others may have.
  bool try_push(T item, Context ctx = {}) {
    bool all = !shared_->sources.empty();
    for (const auto &s : shared_->sources) all &= s->in->try_send(ContextualItem<T>{item, ctx});
    return all;
  }

  /**
   * @brief No more input. Waits until everything received has gone through; then the output is closed.
   *
   * Somebody has to empty output() meanwhile, if there is more than fits.
   */
  Task<void> drain() { return drain(shared_); }

  /// No more input, and what has not been started is thrown away. Does not wait.
  void stop() noexcept {
    if (shared_) stop(*shared_);
  }

  /// The results of the nodes that sink() has named.
  [[nodiscard]] std::shared_ptr<Channel> output() const { return shared_->output; }

  // ─── Description ──────────────────────────────────────────────────────────

  /// Call `f(name, is_source, is_sink)` for every node.
  template <typename F>
  void for_each_node(F &&f) const {
    for (const auto &[name, n] : shared_->nodes) f(name, contains(sources_, name), contains(sinks_, name));
  }
  /// Call `f(from, to, is_conditional)` for every edge.
  template <typename F>
  void for_each_edge(F &&f) const {
    for (const Edge &e : edges_) f(e.from, e.to, e.when != nullptr);
  }

  /// For Graphviz.
  [[nodiscard]] std::string to_dot() const {
    std::string out = "digraph PipelineGraph {\n  rankdir=LR;\n";
    for_each_node([&](const std::string &name, bool is_source, bool is_sink) {
      out += "  " + quoted(name) + " [shape=" + (is_source ? "ellipse" : is_sink ? "doublecircle" : "box") + "];\n";
    });
    for_each_edge([&](const std::string &from, const std::string &to, bool conditional) {
      out += "  " + quoted(from) + " -> " + quoted(to) + (conditional ? " [style=dashed, label=\"cond\"];\n" : ";\n");
    });
    return out + "}\n";
  }

  /// For Mermaid. Names should be plain words.
  [[nodiscard]] std::string to_mermaid() const {
    std::string out = "graph LR\n";
    for_each_edge([&](const std::string &from, const std::string &to, bool conditional) {
      out += "  " + from + (conditional ? " -->|cond| " : " --> ") + to + "\n";
    });
    return out;
  }

private:
  struct Edge {
    std::string from;
    std::string to;
    std::function<bool(const T &)> when;
  };

  struct Node {
    /// An edge.
    struct Next {
      /// Where to.
      std::shared_ptr<Node> node;
      /// Null: always.
      std::function<bool(const T &)> when;
    };
    std::string name;
    size_t workers = 1;
    StageFn<T, T> fn;
    std::shared_ptr<Channel> in;
    std::vector<Next> next;
    bool is_sink = false;
    std::atomic<size_t> senders{0};
    std::atomic<size_t> running{0};

    void sender_gone() {
      if (senders.fetch_sub(1, std::memory_order_acq_rel) == 1) in->close();
    }
  };

  struct Shared {
    std::map<std::string, std::shared_ptr<Node>, std::less<>> nodes;
    std::vector<std::shared_ptr<Node>> sources;
    std::shared_ptr<Channel> output;
    std::atomic<size_t> senders{0}; ///< Sinks that have not ended.
    std::atomic<bool> draining{false};
    std::stop_source stop;
    detail::WorkerCount workers;
    ServiceRegistry *registry = nullptr;
    ItemErrorFn on_error;
  };
  static void stop(Shared &sh) noexcept {
    sh.stop.request_stop();
    for (auto &[name, n] : sh.nodes) n->in->close();
    sh.output->close();
  }

  /// From a source on that has no room.
  static Task<Result<void>> push(std::shared_ptr<Shared> sh, ContextualItem<T> item, size_t i) {
    for (; i + 1 < sh->sources.size(); ++i)
      if (auto r = co_await sh->sources[i]->in->send(item); !r) co_return r;
    co_return co_await sh->sources.back()->in->send(std::move(item));
  }

  static Task<void> worker(std::shared_ptr<Shared> sh, std::shared_ptr<Node> n, size_t number) {
    {
      const detail::OwnStop stop(sh->stop.get_token());
      ActionEnv env{.ctx = {}, .stop = stop.token(), .worker_idx = number, .registry = sh->registry};
      while (auto item = co_await n->in->recv()) {
        if (sh->stop.stop_requested()) break;
        env.ctx = std::move(item->ctx);
        std::optional<Result<T>> result;
        try {
          result.emplace(co_await n->fn(std::move(item->value), env));
        } catch (...) {
          result.emplace(unexpected(detail::error_of(std::current_exception())));
        }
        if (!*result) {
          detail::tell(sh->on_error, result->error(), env.ctx);
          continue;
        }
        T &value = **result;
        const auto wants = [&](const typename Node::Next &next) {
          try {
            return !next.when || next.when(value);
          } catch (...) { // it does not go that way
            detail::tell(sh->on_error, detail::error_of(std::current_exception()), env.ctx);
            return false;
          }
        };
        const auto copy = [&]() -> std::optional<ContextualItem<T>> {
          try {
            return ContextualItem<T>{value, env.ctx};
          } catch (...) {
            detail::tell(sh->on_error, detail::error_of(std::current_exception()), env.ctx);
            return std::nullopt;
          }
        };
        // The last one that takes it gets the value itself, the others a copy.
        Channel *last = n->is_sink ? sh->output.get() : nullptr;
        for (const auto &next : n->next) {
          if (!wants(next)) continue;
          if (last != nullptr)
            if (auto c = copy()) (void)co_await last->send(std::move(*c));
          last = next.node->in.get();
        }
        if (last != nullptr) (void)co_await last->send(ContextualItem<T>{std::move(value), std::move(env.ctx)});
      }
    }
    if (n->running.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      for (const auto &next : n->next) next.node->sender_gone();
      if (n->is_sink && sh->senders.fetch_sub(1, std::memory_order_acq_rel) == 1) sh->output->close();
    }
    sh->workers.leave();
  }

  static Task<void> drain(std::shared_ptr<Shared> sh) {
    if (!sh->draining.exchange(true))
      for (const auto &s : sh->sources) s->sender_gone();
    co_await sh->workers.idle();
    sh->output->close();
  }

  static bool contains(const std::vector<std::string> &list, const std::string &name) {
    return std::ranges::find(list, name) != list.end();
  }
  PipelineGraph &add(std::vector<std::string> &list, std::string name) {
    if (!contains(list, name)) list.push_back(std::move(name));
    return *this;
  }

  /// Take away nodes without predecessors until none is left, or only cycles are.
  [[nodiscard]] bool has_cycle() const {
    std::map<std::string_view, size_t> before;
    for (const auto &[name, n] : shared_->nodes) before[name] = 0;
    for (const Edge &e : edges_) ++before[e.to];
    std::vector<std::string_view> ready;
    for (const auto &[name, count] : before)
      if (count == 0) ready.push_back(name);
    size_t done = 0;
    while (!ready.empty()) {
      const auto name = ready.back();
      ready.pop_back();
      ++done;
      for (const Edge &e : edges_)
        if (e.from == name && --before[e.to] == 0) ready.push_back(e.to);
    }
    return done != before.size();
  }

  static std::string quoted(std::string_view name) {
    std::string out = "\"";
    for (const char c : name) {
      if (c == '"' || c == '\\') out += '\\';
      out += c;
    }
    return out + '"';
  }

  std::shared_ptr<Shared> shared_;
  std::vector<Edge> edges_;
  std::vector<std::string> sources_;
  std::vector<std::string> sinks_;
  size_t default_chan_cap_;
  bool started_ = false;
};

} // namespace qbuem

/** @} */
