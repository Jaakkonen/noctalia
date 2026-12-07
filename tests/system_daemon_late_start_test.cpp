#include "dbus/bluetooth/bluetooth_agent.h"
#include "dbus/bluetooth/bluetooth_service.h"
#include "dbus/network/iwd_secret_agent.h"
#include "dbus/power/power_profiles_service.h"
#include "dbus/system_bus.h"
#include "dbus/upower/upower_service.h"
#include "tests/test_check.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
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

  std::unique_ptr<FakeDaemon> startBluez() {
    auto bluez = std::make_unique<FakeDaemon>();
    bluez->object("/").addObjectManager();
    bluez->object("/org/bluez/hci0")
        .addVTable(
            sdbus::registerProperty("Powered").withGetter([] { return false; }),
            sdbus::registerProperty("Discoverable").withGetter([] { return false; }),
            sdbus::registerProperty("Pairable").withGetter([] { return true; })
        )
        .forInterface("org.bluez.Adapter1");
    bluez->object("/org/bluez/hci0/dev_00_11_22_33_44_55")
        .addVTable(sdbus::registerProperty("Address").withGetter([] { return std::string{"00:11:22:33:44:55"}; }))
        .forInterface("org.bluez.Device1");
    bluez->start("org.bluez");
    return bluez;
  }

  void bluetoothServiceFollowsBluez() {
    SystemBus bus;
    BluetoothService service(bus, nullptr);
    settle(bus);
    TEST_CHECK(!service.state().adapterPresent);

    auto bluez = startBluez();
    waitFor(bus, [&] { return service.state().adapterPresent && service.devices().size() == 1; });

    // A killed bluetoothd sends no InterfacesRemoved.
    bluez.reset();
    waitFor(bus, [&] { return !service.state().adapterPresent && service.devices().empty(); });

    bluez = startBluez();
    waitFor(bus, [&] { return service.state().adapterPresent && service.devices().size() == 1; });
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

  std::unique_ptr<FakeDaemon> startUpower(const std::string& batteryModel) {
    const sdbus::ObjectPath batteryPath{"/org/freedesktop/UPower/devices/battery_BAT0"};
    auto upower = std::make_unique<FakeDaemon>();
    upower->object("/org/freedesktop/UPower")
        .addVTable(
            sdbus::registerMethod("EnumerateDevices").implementedAs([batteryPath] {
              return std::vector<sdbus::ObjectPath>{batteryPath};
            }),
            sdbus::registerMethod("GetDisplayDevice").implementedAs([] { return sdbus::ObjectPath{"/"}; }),
            sdbus::registerProperty("OnBattery").withGetter([] { return true; })
        )
        .forInterface("org.freedesktop.UPower");
    upower->object(batteryPath)
        .addVTable(
            sdbus::registerProperty("Model").withGetter([batteryModel] { return batteryModel; }),
            sdbus::registerProperty("Type").withGetter([] { return std::uint32_t{2}; }),
            sdbus::registerProperty("PowerSupply").withGetter([] { return true; }),
            sdbus::registerProperty("IsPresent").withGetter([] { return true; }),
            sdbus::registerProperty("Percentage").withGetter([] { return 60.0; })
        )
        .forInterface("org.freedesktop.UPower.Device");
    upower->start("org.freedesktop.UPower");
    return upower;
  }

  void upowerFollowsDaemon() {
    SystemBus bus;
    UPowerService service(bus);
    TEST_CHECK(service.batteryDevices().empty());

    auto modelIs = [&](const std::string& model) {
      const auto devices = service.batteryDevices();
      return devices.size() == 1 && devices.front().model == model;
    };
    auto upower = startUpower("first");
    waitFor(bus, [&] { return modelIs("first"); });

    upower.reset();
    upower = startUpower("second");
    waitFor(bus, [&] { return modelIs("second"); });
  }

  void iwdSecretAgentFollowsIwd() {
    SystemBus bus;
    std::atomic<int> registrations = 0;
    auto startIwd = [&] {
      auto iwd = std::make_unique<FakeDaemon>();
      iwd->object("/net/connman/iwd")
          .addVTable(
              sdbus::registerMethod("RegisterAgent").implementedAs([&](const sdbus::ObjectPath&) { ++registrations; }),
              sdbus::registerMethod("UnregisterAgent").implementedAs([](const sdbus::ObjectPath&) {})
          )
          .forInterface("net.connman.iwd.AgentManager");
      iwd->start("net.connman.iwd");
      return iwd;
    };

    IwdSecretAgent agent(bus);
    settle(bus);
    auto iwd = startIwd();
    waitFor(bus, [&] { return registrations == 1; });

    // iwd forgets its agent when it stops; the next iwd gets it again.
    iwd.reset();
    iwd = startIwd();
    waitFor(bus, [&] { return registrations == 2; });
  }

} // namespace

int main() {
  watchNameOwnerFollowsOneName();
  bluetoothAgentFollowsBluez();
  bluetoothServiceFollowsBluez();
  powerProfilesFollowDaemon();
  upowerFollowsDaemon();
  iwdSecretAgentFollowsIwd();
  return 0;
}
