#include <qbuem/http/router.hpp>

#include <algorithm>
#include <stdexcept>

namespace qbuem {

// ─── RadixTree ───────────────────────────────────────────────────────────────

void RadixTree::insert(std::string_view path, HandlerVariant handler) {
  std::vector<std::string> names;
  Node *node = &root_;
  while (!path.empty()) {
    if (path.front() == ':') {
      const size_t end = std::min(path.find('/'), path.size());
      names.emplace_back(path.substr(1, end - 1));
      if (names.size() > RouteParams::kMax)
        throw std::invalid_argument("qbuem: a route has more than 16 parameters");
      path.remove_prefix(end);
      if (!node->param) node->param = std::make_unique<Node>();
      node = node->param.get();
      continue;
    }
    std::string_view text = path.substr(0, path.find(':'));
    const auto pos = std::ranges::lower_bound(node->first, text.front());
    const auto child = node->children.begin() + (pos - node->first.begin());
    if (pos == node->first.end() || *pos != text.front()) {
      auto fresh = std::make_unique<Node>();
      fresh->text = text;
      Node *next = fresh.get();
      node->first.insert(pos, text.front());
      node->children.insert(child, std::move(fresh));
      node = next;
      path.remove_prefix(text.size());
      continue;
    }
    std::unique_ptr<Node> &old = *child;
    const size_t common =
        static_cast<size_t>(std::ranges::mismatch(old->text, text).in1 - old->text.begin());
    if (common < old->text.size()) { // split: the common part becomes a node of its own
      auto upper = std::make_unique<Node>();
      upper->text = old->text.substr(0, common);
      upper->first = old->text[common];
      old->text.erase(0, common);
      upper->children.push_back(std::move(old));
      old = std::move(upper);
    }
    node = old.get();
    path.remove_prefix(common);
  }
  node->handler = std::move(handler);
  node->names = std::move(names);
}

const RadixTree::Node *RadixTree::find(const Node &node, std::string_view path, size_t at,
                                       RouteParams &params) noexcept {
  if (path.empty()) return std::holds_alternative<std::monostate>(node.handler) ? nullptr : &node;

  if (const size_t i = node.first.find(path.front()); i != std::string::npos) {
    const Node &child = *node.children[i];
    if (path.starts_with(child.text))
      if (const Node *found = find(child, path.substr(child.text.size()), at, params)) return found;
  }
  if (node.param && path.front() != '/') {
    const size_t end = std::min(path.find('/'), path.size());
    if (const Node *found = find(*node.param, path.substr(end), at + 1, params)) {
      params.items[at] = {found->names[at], path.substr(0, end)};
      return found;
    }
  }
  return nullptr;
}

const HandlerVariant *RadixTree::find(std::string_view path, RouteParams &params) const noexcept {
  const Node *found = find(root_, path, 0, params);
  params.count = found != nullptr ? found->names.size() : 0;
  return found != nullptr ? &found->handler : nullptr;
}

HandlerVariant RadixTree::search(std::string_view path,
                                 std::unordered_map<std::string, std::string> &params) const {
  RouteParams found;
  const HandlerVariant *handler = find(path, found);
  if (handler == nullptr) return std::monostate{};
  for (const auto &[name, value] : found) params[std::string(name)] = value;
  return *handler;
}

// ─── Router ──────────────────────────────────────────────────────────────────

void Router::add_route(Method method, std::string_view path, HandlerVariant handler) {
  has_stream_handlers_ |= std::holds_alternative<StreamHandler>(handler);
  routes_[static_cast<size_t>(method)].insert(path, std::move(handler));
}

void Router::use(Middleware mw) { middlewares_.emplace_back(std::move(mw)); }

void Router::use_async(AsyncMiddleware mw) {
  middlewares_.emplace_back(std::move(mw));
  has_async_mw_ = true;
}

void Router::add_prefix_route(Method method, std::string_view prefix, HandlerVariant handler) {
  const auto at = std::ranges::find_if(
      prefix_routes_, [&](const PrefixRoute &r) { return r.prefix.size() < prefix.size(); });
  prefix_routes_.insert(at, {method, std::string(prefix), std::move(handler)});
}

namespace {
// "/static" is a prefix of "/static/a" and "/static", not of "/statics".
bool is_below(std::string_view path, std::string_view prefix) noexcept {
  return path.starts_with(prefix) &&
         (path.size() == prefix.size() || prefix.empty() || prefix.back() == '/' || path[prefix.size()] == '/');
}
} // namespace

const HandlerVariant *Router::find(Method method, std::string_view path, RouteParams &params) const noexcept {
  if (const HandlerVariant *h = routes_[static_cast<size_t>(method)].find(path, params)) return h;
  for (const PrefixRoute &r : prefix_routes_) {
    if (r.method != method || !is_below(path, r.prefix)) continue;
    params.items[0] = {"**", path.substr(r.prefix.size())};
    params.count = 1;
    return &r.handler;
  }
  return nullptr;
}

HandlerVariant Router::match(Method method, std::string_view path,
                             std::unordered_map<std::string, std::string> &params) const {
  RouteParams found;
  const HandlerVariant *handler = find(method, path, found);
  if (handler == nullptr) return std::monostate{};
  for (const auto &[name, value] : found) params[std::string(name)] = value;
  return *handler;
}

std::string Router::allowed_methods(std::string_view path) const {
  static constexpr std::array<std::string_view, 7> kNames{"GET",   "POST",    "PUT", "DELETE",
                                                          "PATCH", "OPTIONS", "HEAD"};
  std::string out;
  RouteParams params;
  for (size_t i = 0; i < kNames.size(); ++i) {
    if (find(static_cast<Method>(i), path, params) == nullptr) continue;
    if (!out.empty()) out += ", ";
    out += kNames[i];
  }
  return out;
}

bool Router::path_exists(std::string_view path) const {
  RouteParams params;
  for (size_t i = 0; i < kMethodCount; ++i)
    if (find(static_cast<Method>(i), path, params) != nullptr) return true;
  return false;
}

} // namespace qbuem
