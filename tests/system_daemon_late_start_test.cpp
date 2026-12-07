#include "dbus/system_bus.h"
#include "tests/test_check.h"

#include <chrono>
#include <functional>
#include <sdbus-c++/sdbus-c++.h>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

// System daemons can start after the shell, stop, and restart under it. Each case starts the
// shell-side service first and only then brings its daemon onto the bus.
namespace {

  void waitFor(SystemBus& bus, const std::function<bool()>& ready) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!ready() && std::chrono::steady_clock::now() < deadline) {
      bus.processPendingEvents();
      std::this_thread::sleep_for(1ms);
    }
    TEST_CHECK(ready());
  }

  void settle(SystemBus& bus) {
    const auto until = std::chrono::steady_clock::now() + 100ms;
    while (std::chrono::steady_clock::now() < until) {
      bus.processPendingEvents();
      std::this_thread::sleep_for(1ms);
    }
  }

  void watchNameOwnerFollowsOneName() {
    SystemBus bus;
    std::vector<std::pair<std::string, std::string>> changes;
    auto watch =
        bus.watchNameOwner("org.example.Watched", [&](const std::string& oldOwner, const std::string& newOwner) {
          changes.emplace_back(oldOwner, newOwner);
        });

    auto other = sdbus::createSystemBusConnection(sdbus::ServiceName{"org.example.Other"});
    auto daemon = sdbus::createSystemBusConnection(sdbus::ServiceName{"org.example.Watched"});
    waitFor(bus, [&] { return changes.size() == 1; });
    TEST_CHECK(changes[0].first.empty());
    TEST_CHECK(changes[0].second == daemon->getUniqueName());

    daemon.reset();
    waitFor(bus, [&] { return changes.size() == 2; });
    TEST_CHECK(!changes[1].first.empty());
    TEST_CHECK(changes[1].second.empty());

    // Dropping the slot ends the watch.
    watch.reset();
    daemon = sdbus::createSystemBusConnection(sdbus::ServiceName{"org.example.Watched"});
    settle(bus);
    TEST_CHECK(changes.size() == 2);
  }

} // namespace

int main() {
  watchNameOwnerFollowsOneName();
  return 0;
}
