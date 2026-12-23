#include "topology_fabric/provider.hpp"
#include "topology_fabric/provenance.hpp"
#include "provider_factories.hpp"
#include "windows_util.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define INITGUID
#include <windows.h>
#include <cfgmgr32.h>
#include <devpkey.h>
#include <vector>
#include <string>
#include <map>
#include <tuple>
#include <unordered_map>
#endif

namespace topology_fabric {
namespace {

#ifdef _WIN32

static bool parse_hex16(const std::string& s, uint16_t& out) {
  if (s.empty()) return false;
  uint32_t v = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i]; uint32_t d;
    if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
    else if (c >= 'a' && c <= 'f') d = static_cast<uint32_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') d = static_cast<uint32_t>(c - 'A' + 10);
    else return false;
    v = v * 16 + d;
  }
  if (v > 0xFFFF) return false;
  out = static_cast<uint16_t>(v);
  return true;
}

static std::optional<uint32_t> get_number(DEVINST dev, const DEVPROPKEY& key) {
  DEVPROPTYPE type = 0;
  UINT32 value = 0;
  ULONG size = sizeof(value);
  if (CM_Get_DevNode_PropertyW(dev, &key, &type, reinterpret_cast<PBYTE>(&value), &size, 0) != CR_SUCCESS ||
      type != DEVPROP_TYPE_UINT32) return std::nullopt;
  return value;
}

// Domain, bus, device and function. The bus driver reports them as numbers:
// the bus number has the segment (the PCI domain) above its low eight bits,
// and the address has the device in its high and the function in its low half.
// The location text says the same in the language of the system.
using PciAddress = std::tuple<uint16_t, uint16_t, uint16_t, uint16_t>;
static std::optional<PciAddress> get_address(DEVINST dev) {
  const auto bus = get_number(dev, DEVPKEY_Device_BusNumber);
  const auto addr = get_number(dev, DEVPKEY_Device_Address);
  if (!bus || !addr || (*bus >> 8) > 0xFFFFu || (*addr >> 16) > 0x1Fu || (*addr & 0xFFFFu) > 7u) return std::nullopt;
  return PciAddress{static_cast<uint16_t>(*bus >> 8), static_cast<uint16_t>(*bus & 0xFFu),
                    static_cast<uint16_t>(*addr >> 16), static_cast<uint16_t>(*addr & 0xFFFFu)};
}

class PciProvider : public TopologyProvider {
 public:
  std::string name() const override { return "pci"; }
  std::string version() const override { return "1.0.0"; }
  Contribution discover(const DiscoveryContext&) override {
    Contribution c;
    c.provider = name(); c.version = version();
    mark_available(true);

    // The list may grow between asking for its size and reading it.
    std::vector<wchar_t> ids;
    CONFIGRET cr = CR_BUFFER_SMALL;
    for (int attempt = 0; attempt < 8 && cr == CR_BUFFER_SMALL; ++attempt) {
      ULONG listSize = 0;
      cr = CM_Get_Device_ID_List_SizeW(&listSize, nullptr, CM_GETIDLIST_FILTER_PRESENT);
      if (cr != CR_SUCCESS) break;
      ids.assign(static_cast<size_t>(listSize) + 256, L'\0');
      cr = CM_Get_Device_ID_ListW(nullptr, ids.data(), static_cast<ULONG>(ids.size()), CM_GETIDLIST_FILTER_PRESENT);
    }
    if (cr != CR_SUCCESS) {
      c.warnings.push_back("listing the present devices failed (CONFIGRET " + std::to_string(cr) + ")");
      c.partial = true; return c;
    }

    // Parents are matched by their handle: Windows does not always write the id
    // of a device in the same letter case.
    std::unordered_map<DEVINST, std::string> idOf;
    std::unordered_map<std::string, DEVINST> parentOf;
    std::vector<std::string> pciIds;
    std::unordered_map<std::string, uint16_t> vendor, device, sub, subVendor;
    std::unordered_map<std::string, PciAddress> addressOf;
    std::map<PciAddress, int> devicesAt;

    for (const wchar_t* p = ids.data(); *p; ) {
      std::string id = winutil::widen_to_utf8(p);
      while (*p) ++p;
      ++p;
      if (id.empty()) continue;
      if (id.rfind("PCI\\", 0) != 0) continue;

      DEVINST dev = 0;
      std::wstring wid = winutil::utf8_to_widen(id);
      if (CM_Locate_DevNodeW(&dev, wid.data(), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) continue;
      idOf[dev] = id;
      pciIds.push_back(id);

      std::size_t pos = std::string::npos;
      if ((pos = id.find("VEN_")) != std::string::npos) { uint16_t v = 0; if (pos + 8 <= id.size() && parse_hex16(id.substr(pos + 4, 4), v)) vendor[id] = v; }
      if ((pos = id.find("DEV_")) != std::string::npos) { uint16_t v = 0; if (pos + 8 <= id.size() && parse_hex16(id.substr(pos + 4, 4), v)) device[id] = v; }
      if ((pos = id.find("SUBSYS_")) != std::string::npos) { uint16_t v = 0; if (pos + 11 <= id.size() && parse_hex16(id.substr(pos + 7, 4), v)) sub[id] = v;
        if (pos + 15 <= id.size() && parse_hex16(id.substr(pos + 11, 4), v)) subVendor[id] = v; }

      DEVINST parent = 0;
      if (CM_Get_Parent(&parent, dev, 0) == CR_SUCCESS && parent) parentOf[id] = parent;
      if (auto at = get_address(dev)) { addressOf.emplace(id, *at); ++devicesAt[*at]; }
    }

    std::string machineRef = "machine:" + winutil::machine_name();
    auto prov = Provenance::discovered("windows.pci", "CM_Get_Device_ID_List/CM_Get_Parent", Confidence::HIGH, "10.0");

    auto add_contains = [&](const std::string& fr, const std::string& tr) {
      ContributedEdge e; e.from_ref = fr; e.to_ref = tr; e.type = EdgeType::CONTAINS; e.direction = EdgeDirection::DIRECTED;
      e.provenance = prov; e.confidence = Confidence::HIGH; c.edges.push_back(std::move(e));
    };

    // The PCI device above a device, if there is one.
    auto pciParent = [&](const std::string& id) -> const std::string* {
      auto up = parentOf.find(id);
      auto it = up == parentOf.end() ? idOf.end() : idOf.find(up->second);
      return it == idOf.end() ? nullptr : &it->second;
    };
    std::unordered_map<std::string, bool> isParent;
    for (auto& id : pciIds) if (const auto* up = pciParent(id)) isParent[*up] = true;

    for (auto& id : pciIds) {
      bool hasPciParent = pciParent(id) != nullptr;
      bool isParentNode = isParent[id];
      ContributedNode n;
      n.ref = "pci:" + id;
      // Root = topmost PCI entity (has downstream PCI children, but its parent is not a PCI device).
      // Bridge = PCI entity that is itself under a PCI device and has PCI children.
      // Endpoint = leaf PCI function (no PCI children).
      if (isParentNode && !hasPciParent) n.type = NodeType::PCI_ROOT;
      else if (isParentNode) n.type = NodeType::PCI_BRIDGE;
      else n.type = NodeType::PCI_DEVICE;
      n.name = "PCI " + id;
      if (vendor.count(id)) n.native.vendor_id = vendor[id];
      if (device.count(id)) n.native.device_id = device[id];
      if (sub.count(id)) n.native.subsystem_id = sub[id];
      if (subVendor.count(id)) n.native.subsystem_vendor_id = subVendor[id];
      // The address is the identity other providers merge by. Two devices that
      // claim the same one (behind different virtual buses) both go without.
      if (auto at = addressOf.find(id); at != addressOf.end() && devicesAt[at->second] == 1) {
        std::tie(n.native.pci_domain, n.native.pci_bus, n.native.pci_device, n.native.pci_function) = at->second;
      }
      n.provenance = prov;
      n.capabilities = Capability::PCI_CONNECTED | Capability::DMA_CAPABLE;
      c.nodes.push_back(std::move(n));
    }
    for (auto& id : pciIds) {
      const auto* up = pciParent(id);
      add_contains(up ? "pci:" + *up : machineRef, "pci:" + id);
    }
    c.partial = true;
    c.success = true;
    return c;
  }
};
#endif

#ifndef _WIN32
class PciProvider : public TopologyProvider {
 public:
  std::string name() const override { return "pci"; }
  std::string version() const override { return "1.0.0"; }
  Contribution discover(const DiscoveryContext&) override {
    Contribution c; c.provider = name(); c.version = version();
    c.warnings.push_back("pci provider only implemented on Windows");
    c.partial = true; c.success = false; return c;
  }
};
#endif

}  // namespace

std::shared_ptr<TopologyProvider> create_pci_provider() {
  return std::make_shared<PciProvider>();
}

}  // namespace topology_fabric