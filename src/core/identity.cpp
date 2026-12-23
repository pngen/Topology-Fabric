
#include "topology_fabric/identity.hpp"
#include <cstdio>

namespace topology_fabric {

std::string NativeIdentity::pci_bdf_string() const {
  // Only report a BDF when all components are actually known. Never fabricate one.
  if (!pci_bus || !pci_device || !pci_function) return std::string("unknown");
  char bdf[32];
  std::snprintf(bdf, sizeof(bdf), "%04x:%02x:%02x.%x", static_cast<unsigned>(pci_domain.value_or(0)),
                static_cast<unsigned>(*pci_bus), static_cast<unsigned>(*pci_device),
                static_cast<unsigned>(*pci_function));
  return bdf;
}

std::string NativeIdentity::canonical_key() const {
  // Prefer the most stable, cross-provider native identity.
  if (has_pci()) {
    return std::string("pci:") + pci_bdf_string();
  }
  if (!storage_id.empty()) return std::string("storage:") + storage_id;
  if (!storage_device_path.empty()) return std::string("storage:") + storage_device_path;
  if (!network_hardware_id.empty()) return std::string("net:") + network_hardware_id;
  if (!network_interface_name.empty()) return std::string("net:") + network_interface_name;
  if (!cuda_uuid.empty()) return std::string("cuda:") + cuda_uuid;
  if (cuda_ordinal) return std::string("cuda-ord:") + std::to_string(*cuda_ordinal);
  if (!machine_name.empty()) return std::string("machine:") + machine_name;
  return std::string{};
}

}  // namespace topology_fabric