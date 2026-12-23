
// Internal (non-installed) shared helpers for path/cost/ranking computation.
#pragma once
#include "topology_fabric/snapshot.hpp"
#include "topology_fabric/query.hpp"
#include "topology_fabric/json.hpp"
#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <unordered_map>

namespace topology_fabric {
namespace detail {

// How much of a text keeps to a bound once it is written: a byte that is no
// UTF-8 is written as the three bytes of U+FFFD. Never ends within a character.
inline size_t fitting(const std::string& s, size_t max) noexcept {
  if (s.size() <= max / 3) return s.size();
  size_t at = 0;
  for (size_t written = 0; at < s.size();) {
    const size_t n = json::detail::utf8_sequence(s.data(), s.size(), at);
    written += n ? n : 3;
    if (written > max) break;
    at += n ? n : 1;
  }
  return at;
}
// Whether a text or a property value keeps to the bounds of a snapshot. What
// does not is never put into one: it could be written but not read back.
inline bool text_fits(std::initializer_list<const std::string*> texts, const Bounds& b) noexcept {
  return std::all_of(texts.begin(), texts.end(), [&](const std::string* s) { return fitting(*s, b.max_string_bytes) == s->size(); });
}
inline void clip(std::string& s, size_t max) { s.resize(fitting(s, max)); }
inline bool native_fits(const NativeIdentity& n, const Bounds& b) noexcept {
  return text_fits({&n.cuda_uuid, &n.name, &n.network_interface_name, &n.network_hardware_id, &n.storage_id,
                    &n.storage_device_path, &n.machine_name, &n.os_version}, b);
}
inline bool provenance_fits(const Provenance& p, const Bounds& b) noexcept {
  return text_fits({&p.provider, &p.api, &p.detail, &p.schema_version, &p.provider_version}, b);
}
inline bool property_fits(const std::string& key, const PropertyValue& v, const Bounds& b) noexcept {
  const size_t max_text = (std::min)(b.max_string_bytes, PropertyValue::kMaxStringBytes);
  auto fits = [&](const std::string& s) { return fitting(s, max_text) == s.size(); };
  if (!fits(key)) return false;
  if (v.is_string()) return fits(v.as_string());
  if (v.is_int_array()) return v.as_int_array().size() <= PropertyValue::kMaxVectorItems;
  if (v.is_string_array()) {
    const auto& a = v.as_string_array();
    return a.size() <= PropertyValue::kMaxVectorItems && std::all_of(a.begin(), a.end(), fits);
  }
  return true;
}
inline bool properties_fit(const PropertyMap& m, const Bounds& b) noexcept {
  return std::all_of(m.begin(), m.end(), [&](const auto& kv) { return property_fits(kv.first, kv.second, b); });
}
inline bool node_fits(const TopologyNode& n, const Bounds& b) noexcept {
  return text_fits({&n.category, &n.name, &n.display_name}, b) && native_fits(n.native, b) &&
         provenance_fits(n.provenance, b) && properties_fit(n.properties, b);
}
inline bool edge_fits(const TopologyEdge& e, const Bounds& b) noexcept {
  return provenance_fits(e.provenance, b) && properties_fit(e.properties, b);
}

// An accelerator and its memory can carry the same native identity (the CUDA
// ordinal, when the driver reports nothing better). They are two resources.
inline std::string identity_key(NodeType t, const NativeIdentity& n) {
  std::string k = n.canonical_key();
  if (t != NodeType::ACCELERATOR_MEMORY_DOMAIN && k.rfind("cuda-ord:", 0) == 0) k = "device:" + k;
  return k;
}

enum class HardwareClass { CPU, ACCELERATOR, PCI, MEMORY, STORAGE, NETWORK, MACHINE, OTHER };

inline HardwareClass hardware_class(NodeType t) noexcept {
  switch (t) {
    case NodeType::CPU_PACKAGE:
    case NodeType::CPU_CORE:
    case NodeType::CPU_THREAD:
      return HardwareClass::CPU;
    case NodeType::ACCELERATOR:
    case NodeType::ACCELERATOR_MEMORY_DOMAIN:
      return HardwareClass::ACCELERATOR;
    case NodeType::PCI_ROOT:
    case NodeType::PCI_BRIDGE:
    case NodeType::PCI_DEVICE:
      return HardwareClass::PCI;
    case NodeType::NUMA_NODE:
    case NodeType::HOST_MEMORY_DOMAIN:
    case NodeType::SHARED_MEMORY_DOMAIN:
      return HardwareClass::MEMORY;
    case NodeType::STORAGE_DEVICE:
      return HardwareClass::STORAGE;
    case NodeType::NETWORK_INTERFACE:
      return HardwareClass::NETWORK;
    case NodeType::MACHINE:
      return HardwareClass::MACHINE;
    case NodeType::UNKNOWN:
    case NodeType::EXTENSION:
      return HardwareClass::OTHER;
  }
  return HardwareClass::OTHER;
}

inline double default_latency_ns(const TopologyNode& /*u*/, const TopologyNode& v) noexcept {
  // Conservative defaults by device class; never presented as factual.
  switch (v.type) {
    case NodeType::ACCELERATOR: return 300.0;
    case NodeType::CPU_THREAD:  return 60.0;
    case NodeType::PCI_BRIDGE:  return 120.0;
    case NodeType::PCI_ROOT:    return 250.0;
    case NodeType::STORAGE_DEVICE: return 80.0;
    case NodeType::NETWORK_INTERFACE: return 500.0;
    default: return 100.0;
  }
}

inline double default_bandwidth_bps(const TopologyNode&, const TopologyNode& v) noexcept {
  switch (v.type) {
    case NodeType::ACCELERATOR: return 32e9;
    case NodeType::CPU_THREAD:  return 32e9;
    case NodeType::PCI_BRIDGE:  return 16e9;
    case NodeType::PCI_ROOT:    return 16e9;
    case NodeType::STORAGE_DEVICE: return 3e9;
    case NodeType::NETWORK_INTERFACE: return 10e9;
    default: return 8e9;
  }
}

// Adds the cost terms of crossing an edge from u to v to a breakdown and
// returns what the crossing costs. The search and the breakdown of a path both
// use it, so they always agree.
inline double add_edge_terms(const TopologyNode& u, const TopologyNode& v, const TopologyEdge& e,
                             const CostWeights& w, CostBreakdown& cb) noexcept {
  double cost = 0.0;
  auto term = [&cost](double& sum, double value) { sum += value; cost += value; };

  term(cb.hop_penalty, w.hop_penalty);
  term(cb.latency_term, w.latency_ns_weight * e.latency_ns.value_or(default_latency_ns(u, v)));

  double bw = e.bandwidth_bytes_per_sec.value_or(default_bandwidth_bps(u, v));
  if (bw <= 0.0) bw = w.bandwidth_ref_bps;
  term(cb.inverse_bandwidth_term, w.bandwidth_scale * (w.bandwidth_ref_bps / bw));

  if (v.type == NodeType::PCI_BRIDGE) term(cb.pci_bridge_penalty, w.pci_bridge_penalty);
  if (v.type == NodeType::PCI_ROOT) term(cb.root_crossing_penalty, w.root_crossing_penalty);
  if (hardware_class(u.type) != hardware_class(v.type)) term(cb.node_transition_penalty, w.node_transition_penalty);
  if (e.confidence == Confidence::LOW || e.confidence == Confidence::UNKNOWN)
    term(cb.uncertainty_penalty, w.uncertainty_penalty);
  term(cb.policy_penalty, w.policy_penalty);

  // Guard against NaN/inf from degenerate weights/metrics so the priority queue and
  // cost comparisons remain well-defined. A huge finite penalty is deterministic.
  if (std::isnan(cost) || std::isinf(cost)) cost = 1e15;
  // A traversal never has a negative cost. With one, the lowest-cost search
  // would keep "improving" a route by walking an edge back and forth and
  // would not end when the destination cannot be reached.
  if (cost < 0.0) cost = 0.0;
  return cost;
}

// Crossing between NUMA nodes is a property of the endpoints of a path, not of
// any intermediate node.
inline double numa_cost(const TopologyNode& from, const TopologyNode& to, const CostWeights& w) noexcept {
  const auto& a = from.native.numa_node;
  const auto& b = to.native.numa_node;
  if (!a || !b || *a == *b) return 0.0;
  return std::isfinite(w.numa_penalty) ? w.numa_penalty : 1e15;
}

// How a search reached a node: over which edge, and from where. The source of
// the search is reached from itself.
struct Step {
  TopologyNodeId prev;
  size_t edge = 0;
};
using Routes = std::unordered_map<TopologyNodeId, Step>;

// Searches from a node; with `until`, no further than that node. Without it
// one search answers the question for every destination.
Routes fewest_hops(const TopologySnapshot& snap, TopologyNodeId from, const TopologyNodeId* until,
                   bool in_collocation);
Routes lowest_cost(const TopologySnapshot& snap, TopologyNodeId from, const TopologyNodeId* until,
                   const CostWeights& w);
// The path a search found to a node.
TopologyPath trace(const TopologySnapshot& snap, const Routes& routes, TopologyNodeId from, TopologyNodeId to,
                   const CostWeights& w);
// The distance along the path with the fewest hops.
DistanceBreakdown distance_along(const TopologySnapshot& snap, const TopologyPath& hops, const CostWeights& w);

inline bool collocation_edge(EdgeType t) noexcept {
  return t == EdgeType::SHARES_PARENT || t == EdgeType::SHARES_NUMA;
}

}  // namespace detail
}  // namespace topology_fabric