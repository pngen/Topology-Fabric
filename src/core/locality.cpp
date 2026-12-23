#include "topology_fabric/query.hpp"
#include "internal.hpp"
#include <algorithm>

namespace topology_fabric {
namespace {
bool is_host(NodeType t) noexcept {
  return t == NodeType::CPU_PACKAGE || t == NodeType::CPU_CORE ||
         t == NodeType::CPU_THREAD || t == NodeType::NUMA_NODE ||
         t == NodeType::HOST_MEMORY_DOMAIN || t == NodeType::MACHINE;
}
bool is_cpu(NodeType t) noexcept {
  return t == NodeType::CPU_PACKAGE || t == NodeType::CPU_CORE || t == NodeType::CPU_THREAD;
}
bool is_pci_endpoint(const TopologyNode& n) noexcept {
  return n.type == NodeType::PCI_DEVICE || n.type == NodeType::ACCELERATOR;
}
template <typename T>
bool same(const std::optional<T>& a, const std::optional<T>& b) noexcept { return a && b && *a == *b; }

bool same_ancestor(const TopologySnapshot& snap, TopologyNodeId a, TopologyNodeId b, NodeType type) {
  const TopologyNodeId ra = root_ancestor(snap, a, type);
  return !ra.is_null() && ra == root_ancestor(snap, b, type);
}

// Whether both nodes belong to machines that are known, and not the same one.
// Every machine counts its packages, NUMA nodes and PCI buses from zero, so
// equal numbers mean nothing between two of them.
bool on_different_machines(const TopologySnapshot& snap, TopologyNodeId a, TopologyNodeId b) {
  const TopologyNodeId ma = root_ancestor(snap, a, NodeType::MACHINE);
  const TopologyNodeId mb = root_ancestor(snap, b, NodeType::MACHINE);
  return !ma.is_null() && !mb.is_null() && ma != mb;
}
}  // namespace

LocalityClass locality_between(const TopologySnapshot& snap, TopologyNodeId a, TopologyNodeId b) {
  if (a == b) return LocalityClass::EXACT;
  const TopologyNode& na = snap.node(a);
  const TopologyNode& nb = snap.node(b);
  if (on_different_machines(snap, a, b)) return LocalityClass::REMOTE;
  const bool same_package = is_cpu(na.type) && is_cpu(nb.type) && same(na.native.cpu_package, nb.native.cpu_package);
  if (same_package && na.type == NodeType::CPU_THREAD && nb.type == NodeType::CPU_THREAD &&
      same(na.native.core_id, nb.native.core_id))
    return LocalityClass::SAME_CORE;
  if (same_package) return LocalityClass::SAME_PACKAGE;
  if (same(na.native.numa_node, nb.native.numa_node)) return LocalityClass::SAME_NUMA;
  if (same_ancestor(snap, a, b, NodeType::PCI_ROOT)) return LocalityClass::SAME_ROOT_COMPLEX;
  const TopologyNodeId ha = root_ancestor(snap, a, NodeType::MACHINE);
  const TopologyNodeId hb = root_ancestor(snap, b, NodeType::MACHINE);
  if (ha.is_null() && hb.is_null()) return LocalityClass::UNKNOWN;
  return ha == hb ? LocalityClass::SAME_HOST : LocalityClass::REMOTE;
}

PathClass classify_path(const TopologySnapshot& snap, TopologyNodeId from, TopologyNodeId to) {
  if (from == to) return PathClass::SAME_OBJECT;
  const TopologyNode& na = snap.node(from);
  const TopologyNode& nb = snap.node(to);
  bool acc_a = na.type == NodeType::ACCELERATOR;
  bool acc_b = nb.type == NodeType::ACCELERATOR;
  bool host_a = is_host(na.type);
  bool host_b = is_host(nb.type);

  if (acc_a && acc_b) return PathClass::ACCELERATOR_TO_ACCELERATOR;
  if ((acc_a && host_b) || (host_a && acc_b)) return PathClass::HOST_TO_ACCELERATOR;
  if ((host_a && nb.type == NodeType::STORAGE_DEVICE) ||
      (host_b && na.type == NodeType::STORAGE_DEVICE)) return PathClass::HOST_TO_STORAGE;
  if ((host_a && nb.type == NodeType::NETWORK_INTERFACE) ||
      (host_b && na.type == NodeType::NETWORK_INTERFACE)) return PathClass::HOST_TO_NETWORK;
  if (on_different_machines(snap, from, to)) return PathClass::REMOTE;

  // Two CPUs are parts of one processor unless their packages are known to differ.
  if (is_cpu(na.type) && is_cpu(nb.type)) {
    const auto& pa = na.native.cpu_package;
    const auto& pb = nb.native.cpu_package;
    if (!pa || !pb || *pa == *pb) return PathClass::SAME_PROCESSOR;
  }

  if (is_pci_endpoint(na) && is_pci_endpoint(nb)) {
    // Functions of one device share everything but the function number.
    if (na.native.has_pci() && nb.native.has_pci() &&
        na.native.pci_domain.value_or(0) == nb.native.pci_domain.value_or(0) &&
        same(na.native.pci_bus, nb.native.pci_bus) && same(na.native.pci_device, nb.native.pci_device))
      return PathClass::SAME_PCI_DEVICE;
    // Same PCI bridge: both endpoints under a common PCI bridge.
    const auto pa = parents(snap, from, EdgeType::CONTAINS);
    const auto pb = parents(snap, to, EdgeType::CONTAINS);
    for (auto x : pa) {
      const TopologyNode* p = snap.find_node(x);   // an edge of an invalid snapshot can dangle
      if (p && p->type == NodeType::PCI_BRIDGE && std::find(pb.begin(), pb.end(), x) != pb.end())
        return PathClass::SAME_PCI_BRIDGE;
    }
    if (same_ancestor(snap, from, to, NodeType::PCI_ROOT)) return PathClass::SAME_ROOT_COMPLEX;
  }

  // NUMA relationship.
  if (na.native.numa_node && nb.native.numa_node)
    return *na.native.numa_node == *nb.native.numa_node ? PathClass::SAME_NUMA : PathClass::CROSS_NUMA;
  return PathClass::UNKNOWN;
}

namespace detail {

DistanceBreakdown distance_along(const TopologySnapshot& snap, const TopologyPath& hops, const CostWeights& weights) {
  DistanceBreakdown d;
  if (!hops.found) {
    d.graph_hops = -1;
    d.normalized_score = 1.0;
    d.uncertainty = 1.0;
    return d;
  }
  if (hops.source == hops.destination) return d;
  d.graph_hops = hops.hop_count;
  // Latency and bandwidth count as measured only when every edge of the path
  // carries the value. The class defaults are estimates; the path has those.
  std::optional<double> latency = 0.0;
  std::optional<double> bandwidth = hops.estimated_bandwidth_bps;
  for (const auto& seg : hops.segments) {
    const TopologyNode& u = snap.node(seg.from);
    const TopologyNode& v = snap.node(seg.to);
    const TopologyEdge& e = snap.edge(seg.edge_index);
    if (v.type == NodeType::PCI_BRIDGE || v.type == NodeType::PCI_ROOT) ++d.pci_depth;
    if (hardware_class(u.type) != hardware_class(v.type)) ++d.device_class_transitions;
    if (e.confidence == Confidence::LOW || e.confidence == Confidence::UNKNOWN) d.uncertainty += 1.0;
    if (!e.latency_ns) latency.reset();
    if (latency) *latency += *e.latency_ns;
    if (!e.bandwidth_bytes_per_sec) bandwidth.reset();
  }
  d.measured_latency_ns = latency;
  d.measured_bandwidth_bps = bandwidth;
  const TopologyNodeId ra = root_ancestor(snap, hops.source, NodeType::PCI_ROOT);
  const TopologyNodeId rb = root_ancestor(snap, hops.destination, NodeType::PCI_ROOT);
  if (!ra.is_null() && !rb.is_null() && ra != rb) ++d.root_crossings;
  const auto& na = snap.node(hops.source).native.numa_node;
  const auto& nb = snap.node(hops.destination).native.numa_node;
  if (na && nb) d.numa_distance = *na == *nb ? 0.0 : 1.0;
  const auto cb = path_cost(snap, hops, weights);
  d.configured_penalty = cb.policy_penalty;
  // Monotonic into [0,1); lower is closer. Negative weights cannot get below 0.
  const double total = (std::max)(cb.total, 0.0);
  d.normalized_score = total / (total + 1.0);
  return d;
}

}  // namespace detail

DistanceBreakdown distance_between(const TopologySnapshot& snap, TopologyNodeId from,
                                   TopologyNodeId to, const CostWeights& weights) {
  return detail::distance_along(snap, shortest_path(snap, from, to, false), weights);
}

}  // namespace topology_fabric
