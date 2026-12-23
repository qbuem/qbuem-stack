/**
 * @file dynamic_router_example.cpp
 * @brief DynamicRouter: the three ways to choose channels for an item.
 */

#include <qbuem/compat/print.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/pipeline/async_channel.hpp>
#include <qbuem/pipeline/dynamic_router.hpp>

#include <string>
#include <string_view>

using namespace qbuem;
using std::println;

namespace {

struct Order {
  std::string symbol;
  int priority; // 1 to 10
  bool buy;
};

const Order kOrders[] = {{"AAPL", 9, true}, {"GOOG", 3, false}, {"MSFT", 5, true}, {"TSLA", 10, false}, {"AMZN", 2, true}};

void show(std::string_view name, AsyncChannel<Order> &channel) {
  std::string all;
  while (auto o = channel.try_recv()) all += " " + o->symbol;
  println("  {}:{}", name, all);
}

Task<void> first_match() {
  println("── FirstMatch: to the first route whose condition holds");
  AsyncChannel<Order> urgent(16);
  AsyncChannel<Order> normal(16);
  AsyncChannel<Order> rest(16);
  DynamicRouter<Order> router(RoutingMode::FirstMatch);
  router.add_route("urgent", urgent, [](const Order &o) { return o.priority >= 8; });
  router.add_route("normal", normal, [](const Order &o) { return o.priority >= 4; });
  router.set_default(rest);
  for (const Order &o : kOrders) (void)co_await router.route(o);
  show("urgent", urgent);
  show("normal", normal);
  show("rest", rest);
}

Task<void> all_match() {
  println("── AllMatch: a copy to every one. A route may drop what does not fit");
  AsyncChannel<Order> urgent(2);
  AsyncChannel<Order> buys(2);
  DynamicRouter<Order> router(RoutingMode::AllMatch);
  router.add_route("urgent", urgent, [](const Order &o) { return o.priority >= 8; }, /*blocking=*/false);
  router.add_route("buys", buys, [](const Order &o) { return o.buy; }, /*blocking=*/false);
  for (const Order &o : kOrders) (void)co_await router.route(o);
  show("urgent", urgent);
  show("buys", buys);
  for (const std::string_view name : {"urgent", "buys"}) {
    const auto [taken, dropped] = router.stats(name);
    println("  {}: {} taken, {} dropped", name, taken, dropped);
  }
}

Task<void> load_balance() {
  println("── LoadBalance: one after the other");
  AsyncChannel<Order> a(16);
  AsyncChannel<Order> b(16);
  DynamicRouter<Order> router(RoutingMode::LoadBalance);
  router.add_route("a", a);
  router.add_route("b", b);
  for (const Order &o : kOrders) (void)co_await router.route(o);
  show("a", a);
  show("b", b);
}

Task<void> all(Dispatcher &dispatcher) {
  co_await first_match();
  co_await all_match();
  co_await load_balance();
  dispatcher.stop();
}

} // namespace

int main() {
  Dispatcher dispatcher(1);
  dispatcher.spawn(all(dispatcher));
  dispatcher.run();
}
