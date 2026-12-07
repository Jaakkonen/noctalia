#include "dbus/bluetooth/bluetooth_agent.h"

#include "core/log.h"
#include "dbus/system_bus.h"

#include <optional>
#include <sdbus-c++/IConnection.h>
#include <sdbus-c++/IObject.h>
#include <sdbus-c++/IProxy.h>
#include <sdbus-c++/MethodResult.h>
#include <sdbus-c++/Types.h>
#include <sdbus-c++/VTableItems.h>
#include <string>
#include <utility>

namespace {

  constexpr Logger kLog("bluetooth");

  const sdbus::ServiceName kBluezBusName{"org.bluez"};
  const sdbus::ObjectPath kBluezRoot{"/org/bluez"};
  const sdbus::ObjectPath kAgentObjectPath{"/org/noctalia/BluetoothAgent"};
  constexpr auto kAgentInterface = "org.bluez.Agent1";
  constexpr auto kAgentManagerInterface = "org.bluez.AgentManager1";
  constexpr auto kCapability = "KeyboardDisplay";

  const sdbus::Error::Name kErrRejected{"org.bluez.Error.Rejected"};
  const sdbus::Error::Name kErrCanceled{"org.bluez.Error.Canceled"};

} // namespace

struct BluetoothAgent::Impl {
  SystemBus& bus;
  std::unique_ptr<sdbus::IObject> object;
  BluetoothAgent::RequestCallback requestCallback;

  BluetoothPairingRequest pending;
  std::optional<sdbus::Result<std::string>> pendingString;
  std::optional<sdbus::Result<std::uint32_t>> pendingUint;
  std::optional<sdbus::Result<>> pendingVoid;

  sdbus::Slot bluezOwnerWatch;
  // Unique name of the BlueZ instance the agent registers with. Calls go to it rather than to
  // org.bluez so that they never start BlueZ through D-Bus activation and never reach a later instance.
  std::string bluezOwner;
  // That instance accepted RegisterAgent.
  bool registered = false;
  // Bound to bluezOwner. Last, so that replies still pending are dropped before the state they touch.
  std::unique_ptr<sdbus::IProxy> agentManager;

  explicit Impl(SystemBus& b) : bus(b) {}

  // BlueZ forgets its agents when it stops, so the agent registers again with every new instance.
  void followBluez(const std::string& owner) {
    if (owner == bluezOwner) {
      return;
    }
    // Requests from the previous instance can no longer be answered.
    cancelPending();
    registered = false;
    agentManager.reset();
    bluezOwner = owner;
    if (!bluezOwner.empty()) {
      registerAgent();
    }
  }

  // Asynchronous, so that a BlueZ that is slow to answer does not hold up the caller.
  void registerAgent() {
    try {
      agentManager = sdbus::createProxy(bus.connection(), sdbus::ServiceName{bluezOwner}, kBluezRoot);
      agentManager->callMethodAsync("RegisterAgent")
          .onInterface(kAgentManagerInterface)
          .withArguments(kAgentObjectPath, std::string(kCapability))
          .uponReplyInvoke([this](std::optional<sdbus::Error> error) { // NOLINT(performance-unnecessary-value-param)
            if (error) {
              kLog.warn("BlueZ agent registration failed: {}", error->what());
              return;
            }
            registered = true;
            requestDefaultAgent();
          });
    } catch (const sdbus::Error& e) {
      kLog.warn("BlueZ agent registration failed: {}", e.what());
    }
  }

  void requestDefaultAgent() {
    try {
      agentManager->callMethodAsync("RequestDefaultAgent")
          .onInterface(kAgentManagerInterface)
          .withArguments(kAgentObjectPath)
          .uponReplyInvoke([](std::optional<sdbus::Error> error) { // NOLINT(performance-unnecessary-value-param)
            if (error) {
              kLog.warn("BlueZ default agent request failed: {}", error->what());
              return;
            }
            kLog.info("registered BlueZ agent at {}", std::string(kAgentObjectPath));
          });
    } catch (const sdbus::Error& e) {
      kLog.warn("BlueZ default agent request failed: {}", e.what());
    }
  }

  bool hasPending() const noexcept { return pending.kind != BluetoothPairingKind::None; }

  void rejectIfBusy(auto& result, const char* what) {
    kLog.debug("{} while another request pending -> rejected", what);
    result.returnError(sdbus::Error{kErrRejected, "another pairing request is already pending"});
  }

  void clearPending() {
    pending = BluetoothPairingRequest{};
    pendingString.reset();
    pendingUint.reset();
    pendingVoid.reset();
  }

  void fireCallback() {
    if (requestCallback) {
      requestCallback(pending);
    } else {
      kLog.debug("pairing request with no UI handler -> rejecting");
      cancelPending();
    }
  }

  void cancelPending() {
    if (pendingString) {
      pendingString->returnError(sdbus::Error{kErrCanceled, "user canceled"});
    }
    if (pendingUint) {
      pendingUint->returnError(sdbus::Error{kErrCanceled, "user canceled"});
    }
    if (pendingVoid) {
      pendingVoid->returnError(sdbus::Error{kErrRejected, "user canceled"});
    }
    clearPending();
  }

  void onRequestPinCode(sdbus::Result<std::string>&& result, sdbus::ObjectPath device) {
    if (hasPending()) {
      rejectIfBusy(result, "RequestPinCode");
      return;
    }
    pending.kind = BluetoothPairingKind::PinCode;
    pending.devicePath = std::move(device);
    pendingString = std::move(result);
    fireCallback();
  }

  void onDisplayPinCode(sdbus::Result<>&& result, sdbus::ObjectPath device, std::string pincode) {
    if (hasPending()) {
      rejectIfBusy(result, "DisplayPinCode");
      return;
    }
    pending.kind = BluetoothPairingKind::DisplayPinCode;
    pending.devicePath = std::move(device);
    pending.pin = std::move(pincode);
    pendingVoid = std::move(result);
    fireCallback();
  }

  void onRequestPasskey(sdbus::Result<std::uint32_t>&& result, sdbus::ObjectPath device) {
    if (hasPending()) {
      rejectIfBusy(result, "RequestPasskey");
      return;
    }
    pending.kind = BluetoothPairingKind::Passkey;
    pending.devicePath = std::move(device);
    pendingUint = std::move(result);
    fireCallback();
  }

  void onDisplayPasskey(const sdbus::ObjectPath& device, std::uint32_t passkey, std::uint16_t entered) {
    // DisplayPasskey is fire-and-forget per the Agent1 spec. Show it, replace
    // any pending display state, but do not hold a reply context.
    if (pending.kind == BluetoothPairingKind::DisplayPasskey && pending.devicePath == std::string(device)) {
      pending.passkey = passkey;
      pending.entered = entered;
      if (requestCallback) {
        requestCallback(pending);
      }
      return;
    }
    if (hasPending()) {
      return;
    }
    pending.kind = BluetoothPairingKind::DisplayPasskey;
    pending.devicePath = device;
    pending.passkey = passkey;
    pending.entered = entered;
    if (requestCallback) {
      requestCallback(pending);
    }
  }

  void onRequestConfirmation(sdbus::Result<>&& result, sdbus::ObjectPath device, std::uint32_t passkey) {
    if (hasPending()) {
      rejectIfBusy(result, "RequestConfirmation");
      return;
    }
    pending.kind = BluetoothPairingKind::Confirm;
    pending.devicePath = std::move(device);
    pending.passkey = passkey;
    pendingVoid = std::move(result);
    fireCallback();
  }

  void onRequestAuthorization(sdbus::Result<>&& result, sdbus::ObjectPath device) {
    if (hasPending()) {
      rejectIfBusy(result, "RequestAuthorization");
      return;
    }
    pending.kind = BluetoothPairingKind::Authorize;
    pending.devicePath = std::move(device);
    pendingVoid = std::move(result);
    fireCallback();
  }

  void onAuthorizeService(sdbus::Result<>&& result, sdbus::ObjectPath device, std::string uuid) {
    if (hasPending()) {
      rejectIfBusy(result, "AuthorizeService");
      return;
    }
    pending.kind = BluetoothPairingKind::AuthorizeService;
    pending.devicePath = std::move(device);
    pending.uuid = std::move(uuid);
    pendingVoid = std::move(result);
    fireCallback();
  }

  void onCancel() {
    if (!hasPending()) {
      return;
    }
    kLog.debug("BlueZ canceled pending pairing");
    cancelPending();
  }
};

BluetoothAgent::BluetoothAgent(SystemBus& bus) : m_impl(std::make_unique<Impl>(bus)) {
  m_impl->object = sdbus::createObject(bus.connection(), kAgentObjectPath);

  m_impl->object
      ->addVTable(
          sdbus::registerMethod("Release").implementedAs([] {}),
          sdbus::registerMethod("RequestPinCode")
              .withInputParamNames("device")
              .withOutputParamNames("pincode")
              .implementedAs([this](sdbus::Result<std::string>&& result, sdbus::ObjectPath device) {
                m_impl->onRequestPinCode(std::move(result), std::move(device));
              }),
          sdbus::registerMethod("DisplayPinCode")
              .withInputParamNames("device", "pincode")
              .implementedAs([this](sdbus::Result<>&& result, sdbus::ObjectPath device, std::string pincode) {
                m_impl->onDisplayPinCode(std::move(result), std::move(device), std::move(pincode));
              }),
          sdbus::registerMethod("RequestPasskey")
              .withInputParamNames("device")
              .withOutputParamNames("passkey")
              .implementedAs([this](sdbus::Result<std::uint32_t>&& result, sdbus::ObjectPath device) {
                m_impl->onRequestPasskey(std::move(result), std::move(device));
              }),
          sdbus::registerMethod("DisplayPasskey")
              .withInputParamNames("device", "passkey", "entered")
              .implementedAs([this](const sdbus::ObjectPath& device, std::uint32_t passkey, std::uint16_t entered) {
                m_impl->onDisplayPasskey(device, passkey, entered);
              }),
          sdbus::registerMethod("RequestConfirmation")
              .withInputParamNames("device", "passkey")
              .implementedAs([this](sdbus::Result<>&& result, sdbus::ObjectPath device, std::uint32_t passkey) {
                m_impl->onRequestConfirmation(std::move(result), std::move(device), passkey);
              }),
          sdbus::registerMethod("RequestAuthorization")
              .withInputParamNames("device")
              .implementedAs([this](sdbus::Result<>&& result, sdbus::ObjectPath device) {
                m_impl->onRequestAuthorization(std::move(result), std::move(device));
              }),
          sdbus::registerMethod("AuthorizeService")
              .withInputParamNames("device", "uuid")
              .implementedAs([this](sdbus::Result<>&& result, sdbus::ObjectPath device, std::string uuid) {
                m_impl->onAuthorizeService(std::move(result), std::move(device), std::move(uuid));
              }),
          sdbus::registerMethod("Cancel").implementedAs([this] { m_impl->onCancel(); })
      )
      .forInterface(kAgentInterface);

  // Calls go to BlueZ's unique name only: a call to org.bluez can wait out D-Bus activation.
  m_impl->bluezOwnerWatch =
      bus.watchNameOwner(kBluezBusName, [this](const std::string& oldOwner, const std::string& newOwner) {
        // Only changes from the owner the agent follows count, so a change queued before the nameOwner() read
        // below cannot replace a newer owner.
        if (oldOwner == m_impl->bluezOwner) {
          m_impl->followBluez(newOwner);
        }
      });
  const std::string owner = bus.nameOwner(kBluezBusName);
  if (owner.empty()) {
    kLog.debug("BlueZ not on the bus; registering the agent when it appears");
  }
  m_impl->followBluez(owner);
}

BluetoothAgent::~BluetoothAgent() {
  if (m_impl == nullptr) {
    return;
  }
  m_impl->bluezOwnerWatch.reset();
  m_impl->cancelPending();
  if (!m_impl->registered) {
    return;
  }
  try {
    m_impl->agentManager->callMethod("UnregisterAgent")
        .onInterface(kAgentManagerInterface)
        .withArguments(kAgentObjectPath);
  } catch (const sdbus::Error& e) {
    kLog.debug("BlueZ agent unregister failed: {}", e.what());
  }
}

void BluetoothAgent::setRequestCallback(RequestCallback callback) {
  if (m_impl != nullptr) {
    m_impl->requestCallback = std::move(callback);
  }
}

void BluetoothAgent::acceptConfirm() {
  if (m_impl == nullptr || !m_impl->pendingVoid) {
    m_impl->clearPending();
    return;
  }
  m_impl->pendingVoid->returnResults();
  m_impl->clearPending();
}

void BluetoothAgent::rejectConfirm() {
  if (m_impl == nullptr) {
    return;
  }
  m_impl->cancelPending();
}

void BluetoothAgent::submitPin(const std::string& pin) {
  if (m_impl == nullptr || !m_impl->pendingString) {
    return;
  }
  m_impl->pendingString->returnResults(pin);
  m_impl->clearPending();
}

void BluetoothAgent::submitPasskey(std::uint32_t passkey) {
  if (m_impl == nullptr || !m_impl->pendingUint) {
    return;
  }
  m_impl->pendingUint->returnResults(passkey);
  m_impl->clearPending();
}

void BluetoothAgent::cancelPending() {
  if (m_impl != nullptr) {
    m_impl->cancelPending();
  }
}

bool BluetoothAgent::hasPendingRequest() const noexcept { return m_impl != nullptr && m_impl->hasPending(); }

BluetoothPairingRequest BluetoothAgent::pendingRequest() const {
  return m_impl != nullptr ? m_impl->pending : BluetoothPairingRequest{};
}
