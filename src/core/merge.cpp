
#include "topology_fabric/merge.hpp"
#include "topology_fabric/node_id.hpp"
#include "topology_fabric/confidence.hpp"
#include "internal.hpp"
#include <algorithm>
#include <map>
#include <unordered_map>

namespace topology_fabric {
namespace {

int type_rank(NodeType t) noexcept {
  switch (t) {
    case NodeType::ACCELERATOR_MEMORY_DOMAIN: return 9;
    case NodeType::ACCELERATOR: return 8;
    case NodeType::NETWORK_INTERFACE: return 7;
    case NodeType::STORAGE_DEVICE: return 6;
    case NodeType::SHARED_MEMORY_DOMAIN: return 6;
    case NodeType::PCI_DEVICE: return 5;
    case NodeType::PCI_BRIDGE: return 4;
    case NodeType::PCI_ROOT: return 3;
    case NodeType::CPU_PACKAGE: return 2;
    case NodeType::CPU_CORE: return 2;
    case NodeType::CPU_THREAD: return 2;
    case NodeType::NUMA_NODE: return 1;
    case NodeType::HOST_MEMORY_DOMAIN: return 1;
    case NodeType::MACHINE: return 1;
    case NodeType::UNKNOWN: return 0;
    case NodeType::EXTENSION: return 0;
  }
  return 0;
}

std::string group_key(const ContributedNode& n) {
  std::string k = detail::identity_key(n.type, n.native);
  if (k.empty()) k = std::string("type:") + std::string(to_string(n.type)) + ":" + n.name;
  return k;
}

struct Member {
  const ContributedNode* node;
  size_t ci;
  size_t idx;
};

bool better_type(NodeType a, NodeType b) noexcept { return type_rank(a) > type_rank(b); }

// Takes over the facts of another report about the same edge: what this one
// does not say, and everything where the other one is more certain.
void combine(TopologyEdge& kept, TopologyEdge&& other) {
  if (ConfidenceRanking::rank(other.confidence) > ConfidenceRanking::rank(kept.confidence)) std::swap(kept, other);
  if (!kept.width) kept.width = other.width;
  if (!kept.pcie_generation) kept.pcie_generation = other.pcie_generation;
  if (!kept.bandwidth_bytes_per_sec) kept.bandwidth_bytes_per_sec = other.bandwidth_bytes_per_sec;
  if (!kept.latency_ns) kept.latency_ns = other.latency_ns;
  if (!kept.peer_capability) kept.peer_capability = other.peer_capability;
  if (kept.hop_count == 0) kept.hop_count = other.hop_count;
  kept.properties.merge(other.properties);
}

// Merge NativeIdentity fields, favoring higher-confidence members (members pre-sorted
// best-first); first non-null wins.
NativeIdentity merge_native(const std::vector<Member>& members) {
  NativeIdentity out;
  for (auto& m : members) {
    const auto& n = m.node->native;
    if (!out.pci_domain) out.pci_domain = n.pci_domain;
    if (!out.pci_bus) out.pci_bus = n.pci_bus;
    if (!out.pci_device) out.pci_device = n.pci_device;
    if (!out.pci_function) out.pci_function = n.pci_function;
    if (!out.vendor_id) out.vendor_id = n.vendor_id;
    if (!out.device_id) out.device_id = n.device_id;
    if (!out.subsystem_id) out.subsystem_id = n.subsystem_id;
    if (!out.subsystem_vendor_id) out.subsystem_vendor_id = n.subsystem_vendor_id;
    if (!out.numa_node) out.numa_node = n.numa_node;
    if (!out.cpu_package) out.cpu_package = n.cpu_package;
    if (!out.core_id) out.core_id = n.core_id;
    if (!out.processor_group) out.processor_group = n.processor_group;
    if (!out.logical_processor_index) out.logical_processor_index = n.logical_processor_index;
    if (!out.cuda_ordinal) out.cuda_ordinal = n.cuda_ordinal;
    if (out.cuda_uuid.empty()) out.cuda_uuid = n.cuda_uuid;
    if (out.name.empty()) out.name = n.name;
    if (out.network_interface_name.empty()) out.network_interface_name = n.network_interface_name;
    if (out.network_hardware_id.empty()) out.network_hardware_id = n.network_hardware_id;
    if (out.storage_id.empty()) out.storage_id = n.storage_id;
    if (out.storage_device_path.empty()) out.storage_device_path = n.storage_device_path;
    if (out.machine_name.empty()) out.machine_name = n.machine_name;
    if (out.os_version.empty()) out.os_version = n.os_version;
  }
  return out;
}

}  // namespace

MergedGraph merge_contributions(const std::vector<Contribution>& contributions,
                                const Bounds& bounds) {
  MergedGraph mg;
  size_t totalInputNodes = 0;
  for (const auto& c : contributions) totalInputNodes += c.nodes.size();
  mg.merged_count = totalInputNodes;

  // 1. Group contributed nodes by canonical merge key.
  struct GroupData {
    std::vector<Member> members;
  };
  std::map<std::string, GroupData> groups;
  // The refs of each provider, and for a ref of another provider the first
  // declaration in the order of the contributions.
  std::vector<std::unordered_map<std::string, std::string>> ownRefs(contributions.size());
  std::unordered_map<std::string, std::string> anyRef;
  std::string machineKey;
  size_t dropped = 0;

  for (size_t ci = 0; ci < contributions.size(); ++ci) {
    const auto& c = contributions[ci];
    for (size_t i = 0; i < c.nodes.size(); ++i) {
      const auto& cn = c.nodes[i];
      std::string key = group_key(cn);
      ownRefs[ci].try_emplace(cn.ref, key);
      anyRef.try_emplace(cn.ref, key);
      // A node beyond the bound resolves nothing: an edge to it is dangling and
      // is dropped below. Its ref stays known, so that the edge does not go to
      // the node of another provider. More about a node that is already in is welcome.
      if (groups.size() >= bounds.max_nodes && !groups.count(key)) { ++dropped; continue; }
      groups[key].members.push_back(Member{&cn, ci, i});
      if (machineKey.empty() && cn.type == NodeType::MACHINE) machineKey = key;
    }
  }
  if (dropped) mg.warnings.push_back("max_nodes exceeded; dropped " + std::to_string(dropped) + " contributed node(s)");

  // 2. Resolve resolved type per group, order members best-first (confidence).
  std::unordered_map<std::string, TopologyNodeId> groupNodeId;
  for (auto& [key, gd] : groups) {
    auto& members = gd.members;
    std::stable_sort(members.begin(), members.end(), [](const Member& a, const Member& b) {
      int ca = ConfidenceRanking::rank(a.node->provenance.confidence);
      int cb = ConfidenceRanking::rank(b.node->provenance.confidence);
      if (ca != cb) return ca > cb;
      if (a.ci != b.ci) return a.ci < b.ci;
      return a.idx < b.idx;
    });
    // Resolved type = best type among members.
    NodeType best = members.front().node->type;
    for (auto& m : members) if (better_type(m.node->type, best)) best = m.node->type;

    TopologyNode node;
    node.id = derive_node_id("touchstone", "node", key);
    node.type = best;
    node.category = "merged";
    // Name: prefer the best-type member's name, else longest non-empty.
    std::string bestName;
    { const ContributedNode* p = nullptr;
      for (auto& m : members) if (m.node->type == best) { p = m.node; break; }
      if (p) bestName = p->name;
      if (bestName.empty()) for (auto& m : members) if (m.node->name.size() > bestName.size()) bestName = m.node->name; }
    node.name = bestName;
    node.display_name = bestName.empty() ? node.id.to_hex() : bestName;
    node.native = merge_native(members);
    Capability caps = Capability::NONE;
    Confidence conf = Confidence::UNKNOWN;
    bool synthetic = false;
    for (auto& m : members) {
      caps = caps | m.node->capabilities;
      conf = ConfidenceRanking::maximum(conf, m.node->provenance.confidence);
      if (m.node->synthetic) synthetic = true;
    }
    node.capabilities = caps;
    node.confidence = conf;
    node.provenance = members.front().node->provenance;
    node.synthetic = synthetic;
    // Properties: best-confidence first already; keep first value per key and record conflicts.
    std::vector<std::string> providers;
    for (auto& m : members) {
      providers.push_back(m.node->provenance.provider + ":" + m.node->ref);
      for (const auto& [k, v] : m.node->properties) {
        auto it = node.properties.find(k);
        if (it == node.properties.end()) {
          node.properties.emplace(k, v);
        } else if (!(it->second == v)) {
          // Only a member that disagrees is a conflict; providers that report
          // the same value corroborate each other.
          mg.conflicts.push_back(std::string("property '") + k + "' conflict on group '" + key +
                                 "'; keeping higher-confidence value");
        }
      }
    }
    if (providers.size() > PropertyValue::kMaxVectorItems) providers.resize(PropertyValue::kMaxVectorItems);
    node.properties.emplace("tf.merged_providers",
                            PropertyValue::make_string_array(std::move(providers)));
    node.properties.emplace("tf.merged_members", PropertyValue(static_cast<int64_t>(members.size())));
    // No snapshot takes such a node, and an edge to it would be left dangling.
    if (!detail::node_fits(node, bounds)) {
      mg.warnings.push_back("node " + node.id.to_hex() + " exceeds a string or array bound; node dropped");
      groupNodeId[key] = kNullNodeId;
      continue;
    }
    groupNodeId[key] = node.id;
    mg.nodes.emplace(node.id, std::move(node));
  }

  if (!machineKey.empty()) mg.machine = groupNodeId[machineKey];

  // 3. Resolve edges. A ref is local to its provider, so the provider's own
  // node comes first, then the node with that canonical key, then the node of
  // another provider that uses the same ref.
  auto resolve = [&](size_t ci, const std::string& ref) -> TopologyNodeId {
    if (auto own = ownRefs[ci].find(ref); own != ownRefs[ci].end()) return groupNodeId[own->second];
    if (auto key = groupNodeId.find(ref); key != groupNodeId.end()) return key->second;
    if (auto any = anyRef.find(ref); any != anyRef.end()) return groupNodeId[any->second];
    return kNullNodeId;
  };

  std::unordered_map<TopologyEdge::Key, size_t> known;   // where each edge is
  size_t droppedEdges = 0;
  for (size_t ci = 0; ci < contributions.size(); ++ci) {
    const auto& c = contributions[ci];
    for (const auto& ce : c.edges) {
      TopologyEdge e;
      e.source = resolve(ci, ce.from_ref);
      e.target = resolve(ci, ce.to_ref);
      if (e.source.is_null() || e.target.is_null()) {
        mg.warnings.push_back("dangling edge dropped: '" + ce.from_ref + "' -> '" +
                              ce.to_ref + "' (unresolvable endpoint)");
        continue;
      }
      e.type = ce.type;
      e.direction = ce.direction;
      e.provenance = ce.provenance;
      e.confidence = ce.confidence;
      e.width = ce.width;
      e.pcie_generation = ce.pcie_generation;
      e.bandwidth_bytes_per_sec = ce.bandwidth_bytes_per_sec;
      e.latency_ns = ce.latency_ns;
      e.hop_count = ce.hop_count;
      e.peer_capability = ce.peer_capability;
      e.properties = ce.properties;
      if (!detail::edge_fits(e, bounds)) {
        mg.warnings.push_back("edge " + e.source.to_hex() + " -> " + e.target.to_hex() +
                              " exceeds a string or array bound; edge dropped");
        continue;
      }
      const auto at = known.find(e.key());
      if (at != known.end()) { combine(mg.edges[at->second], std::move(e)); continue; }
      if (mg.edges.size() >= bounds.max_edges) { ++droppedEdges; continue; }
      known.emplace(e.key(), mg.edges.size());
      mg.edges.push_back(std::move(e));
    }
  }
  if (droppedEdges) mg.warnings.push_back("max_edges exceeded; dropped " + std::to_string(droppedEdges) + " edge(s)");
  return mg;
}

}  // namespace topology_fabric