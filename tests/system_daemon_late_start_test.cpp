#include "dbus/bluetooth/bluetooth_agent.h"
#include "dbus/power/power_profiles_service.h"
#include "dbus/system_bus.h"
#include "tests/test_check.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <sdbus-c++/sdbus-c++.h>
#include <semaphore>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

// System daemons can start after the shell, stop, and restart under it. Each case starts the
// shell-side object first and only then brings its daemon onto the bus.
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
    std::atomic<int> attempts = 0;
    std::atomic<int> registrations = 0;
    std::atomic<int> defaultRequests = 0;
    std::atomic<int> unregistrations = 0;
    std::atomic<bool> rejectRegistration = false;
    std::counting_semaphore<> registerReplies{1000};

    std::unique_ptr<FakeDaemon> start() {
      auto bluez = std::make_unique<FakeDaemon>();
      bluez->object("/org/bluez")
          .addVTable(
              sdbus::registerMethod("RegisterAgent")
                  .implementedAs([this](const sdbus::ObjectPath&, const std::string&) {
                    // Timing out here means the shell waited for this reply.
                    TEST_CHECK(registerReplies.try_acquire_for(10s));
                    ++attempts;
                    if (rejectRegistration) {
                      throw sdbus::Error(sdbus::Error::Name{"org.bluez.Error.AlreadyExists"}, "already exists");
                    }
                    ++registrations;
                  }),
              sdbus::registerMethod("RequestDefaultAgent").implementedAs([this](const sdbus::ObjectPath&) {
                ++defaultRequests;
              }),
              sdbus::registerMethod("UnregisterAgent").implementedAs([this](const sdbus::ObjectPath&) {
                ++unregistrations;
              })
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
    auto agent = std::make_unique<BluetoothAgent>(bus);
    manager.registerReplies.release(1000);
    waitFor(bus, [&] { return manager.defaultRequests == 1; });

    // BlueZ forgets its agents when it stops; the next BlueZ gets the agent again.
    bluez.reset();
    bluez = manager.start();
    waitFor(bus, [&] { return manager.defaultRequests == 2; });
    TEST_CHECK(manager.registrations == 2);

    // Shutting down before the shell has seen BlueZ restart: UnregisterAgent goes to the BlueZ that
    // accepted the agent, which is gone, and neither starts nor reaches the new one.
    bluez.reset();
    bluez = manager.start();
    agent.reset();
    TEST_CHECK(manager.unregistrations == 0);

    // BlueZ starting after the shell.
    bluez.reset();
    agent = std::make_unique<BluetoothAgent>(bus);
    settle(bus);
    bluez = manager.start();
    waitFor(bus, [&] { return manager.defaultRequests == 3; });
    TEST_CHECK(manager.registrations == 3);
    agent.reset();
    TEST_CHECK(manager.unregistrations == 1);

    // An agent BlueZ did not accept is not unregistered: wait for the rejection to reach the agent.
    manager.rejectRegistration = true;
    const int attemptsBefore = manager.attempts;
    agent = std::make_unique<BluetoothAgent>(bus);
    waitFor(bus, [&] { return manager.attempts == attemptsBefore + 1; });
    settle(bus);
    agent.reset();
    TEST_CHECK(manager.registrations == 3);
    TEST_CHECK(manager.unregistrations == 1);
  }

  std::unique_ptr<FakeDaemon> startPowerProfiles(const std::string& activeProfile) {
    using Profile = std::map<std::string, sdbus::Variant>;
    auto daemon = std::make_unique<FakeDaemon>();
    daemon->object("/org/freedesktop/UPower/PowerProfiles")
        .addVTable(
            sdbus::registerProperty("ActiveProfile").withGetter([activeProfile] { return activeProfile; }),
            sdbus::registerProperty("PerformanceInhibited").withGetter([] { return std::string{}; }),
            sdbus::registerProperty("Profiles").withGetter([] {
              return std::vector<Profile>{
                  Profile{{"Profile", sdbus::Variant{std::string{"power-saver"}}}},
                  Profile{{"Profile", sdbus::Variant{std::string{"balanced"}}}},
              };
            })
        )
        .forInterface("org.freedesktop.UPower.PowerProfiles");
    daemon->start("org.freedesktop.UPower.PowerProfiles");
    return daemon;
  }

  void powerProfilesFollowDaemon() {
    SystemBus bus;
    PowerProfilesService service(bus);
    settle(bus);
    TEST_CHECK(!service.hasStateSnapshot());

    auto daemon = startPowerProfiles("balanced");
    waitFor(bus, [&] { return service.activeProfile() == "balanced"; });
    TEST_CHECK(service.profiles().size() == 2);

    daemon.reset();
    daemon = startPowerProfiles("power-saver");
    waitFor(bus, [&] { return service.activeProfile() == "power-saver"; });
  }

} // namespace

int main() {
  bluetoothAgentFollowsBluez();
  powerProfilesFollowDaemon();
  return 0;
}
