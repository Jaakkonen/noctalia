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
  // Unique name of the connection that owns `name`, or empty when nobody does. Never activates `name`.
  std::string nameOwner(std::string_view name) const;
  // Calls `callback(oldOwner, newOwner)` whenever `name` changes owner; empty means no owner. Lasts as long
  // as the slot. Changes queued before a later `nameOwner()` call can still arrive after it.
  [[nodiscard]] sdbus::Slot watchNameOwner(std::string_view name, NameOwnerCallback callback);
  void processPendingEvents();

private:
  std::unique_ptr<sdbus::IConnection> m_connection;
  bool m_hasPendingEvents = false;
};
