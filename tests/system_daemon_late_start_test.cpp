#include "dbus/bluetooth/bluetooth_agent.h"
#include "dbus/system_bus.h"
#include "tests/test_check.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <sdbus-c++/sdbus-c++.h>
#include <semaphore>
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

  // A daemon on its own connection, so that dropping it is what the bus sees when the daemon exits.
  struct FakeDaemon {
    std::unique_ptr<sdbus::IConnection> connection = sdbus::createSystemBusConnection();
    std::vector<std::unique_ptr<sdbus::IObject>> objects;

    sdbus::IObject& object(const std::string& path) {
      return *objects.emplace_back(sdbus::createObject(*connection, sdbus::ObjectPath{path}));
    }

    void start(const std::string& name) {
      connection->enterEventLoopAsync();
      connection->requestName(sdbus::ServiceName{name});
    }

    ~FakeDaemon() {
      connection->leaveEventLoop();
      objects.clear();
    }
  };

  struct FakeBluezAgentManager {
    std::atomic<int> registrations = 0;
    std::atomic<int> defaultRequests = 0;
    std::counting_semaphore<> registerReplies{1000};

    std::unique_ptr<FakeDaemon> start() {
      auto bluez = std::make_unique<FakeDaemon>();
      bluez->object("/org/bluez")
          .addVTable(
              sdbus::registerMethod("RegisterAgent")
                  .implementedAs([this](const sdbus::ObjectPath&, const std::string&) {
                    // Timing out here means the shell waited for this reply.
                    TEST_CHECK(registerReplies.try_acquire_for(10s));
                    ++registrations;
                  }),
              sdbus::registerMethod("RequestDefaultAgent").implementedAs([this](const sdbus::ObjectPath&) {
                ++defaultRequests;
              }),
              sdbus::registerMethod("UnregisterAgent").implementedAs([](const sdbus::ObjectPath&) {})
          )
          .forInterface("org.bluez.AgentManager1");
      bluez->start("org.bluez");
      return bluez;
    }
  };

  void bluetoothAgentFollowsBluez() {
    SystemBus bus;
    FakeBluezAgentManager manager;

    // A BlueZ that is slow to answer must not hold up startup.
    while (manager.registerReplies.try_acquire()) {
    }
    auto bluez = manager.start();
    const auto constructed = std::chrono::steady_clock::now();
    auto agent = std::make_unique<BluetoothAgent>(bus);
    TEST_CHECK(std::chrono::steady_clock::now() - constructed < 1s);
    manager.registerReplies.release(1000);
    waitFor(bus, [&] { return manager.defaultRequests == 1; });

    // BlueZ forgets its agents when it stops; the next BlueZ gets the agent again.
    bluez.reset();
    bluez = manager.start();
    waitFor(bus, [&] { return manager.defaultRequests == 2; });
    TEST_CHECK(manager.registrations == 2);

    // BlueZ starting after the shell.
    bluez.reset();
    agent.reset();
    agent = std::make_unique<BluetoothAgent>(bus);
    settle(bus);
    bluez = manager.start();
    waitFor(bus, [&] { return manager.defaultRequests == 3; });
    TEST_CHECK(manager.registrations == 3);
  }

} // namespace

int main() {
  watchNameOwnerFollowsOneName();
  bluetoothAgentFollowsBluez();
  return 0;
}
