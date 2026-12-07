#pragma once

#include <functional>
#include <memory>
#include <sdbus-c++/sdbus-c++.h>
#include <string>
#include <string_view>

class SystemBus {
public:
  using NameOwnerCallback = std::function<void(const std::string& oldOwner, const std::string& newOwner)>;

  SystemBus();

  sdbus::IConnection& connection() noexcept { return *m_connection; }
  sdbus::IConnection::PollData getPollData() const;
  bool hasPendingEvents() const noexcept { return m_hasPendingEvents; }
  bool nameHasOwner(std::string_view name) const;
  // Whether systemd starts the unit at boot. False when systemd or the unit is missing.
  bool systemdUnitEnabled(std::string_view unit) const;
  bool isNameOwner(std::string_view name, std::string_view sender) const;
  // Calls `callback` whenever `name` changes owner; an empty new owner means the name left the bus.
  // System daemons can start after the shell or restart under it. The watch lasts as long as the slot.
  [[nodiscard]] sdbus::Slot watchNameOwner(std::string_view name, NameOwnerCallback callback);
  void processPendingEvents();

private:
  std::unique_ptr<sdbus::IConnection> m_connection;
  bool m_hasPendingEvents = false;
};
