#include "topology_fabric/diff.hpp"
#include "topology_fabric/edge.hpp"
#include "topology_fabric/serialization.hpp"
#include <algorithm>
#include <unordered_map>

namespace topology_fabric {
namespace {

constexpr const char* kNodeType = "node.type";
constexpr const char* kNodeName = "node.name";

std::string text(const PropertyValue& v) { return json::dump(detail::property_to_json(v), json::WriteMode::Compact); }

std::string locality_text(const NativeIdentity& n) {
  json::Value o = json::Value::object();
  if (n.numa_node) o.set("numa_node", json::Value(static_cast<uint64_t>(*n.numa_node)));
  if (n.cpu_package) o.set("cpu_package", json::Value(static_cast<uint64_t>(*n.cpu_package)));
  if (n.core_id) o.set("core_id", json::Value(static_cast<uint64_t>(*n.core_id)));
  return json::dump(o, json::WriteMode::Compact);
}

// The link facts of an edge as text; two edges are the same link when it is equal.
std::string link_text(const TopologyEdge& e) {
  json::Value o = json::Value::object();
  o.set("direction", json::Value(std::string(to_string(e.direction))));
  o.set("accessible", json::Value(e.accessible));
  if (e.width) o.set("width", json::Value(static_cast<int64_t>(*e.width)));
  if (e.pcie_generation) o.set("pcie_generation", json::Value(static_cast<int64_t>(*e.pcie_generation)));
  if (e.bandwidth_bytes_per_sec) o.set("bandwidth_bps", json::Value(*e.bandwidth_bytes_per_sec));
  if (e.latency_ns) o.set("latency_ns", json::Value(*e.latency_ns));
  if (e.hop_count) o.set("hop_count", json::Value(static_cast<int64_t>(e.hop_count)));
  if (e.locality_score) o.set("locality_score", json::Value(*e.locality_score));
  if (e.peer_capability) o.set("peer_capability", json::Value(*e.peer_capability));
  if (!e.properties.empty()) {
    json::Value props = json::Value::object();
    for (const auto& [k, v] : e.properties) props.set(k, detail::property_to_json(v));
    o.set("properties", std::move(props));
  }
  return json::dump(o, json::WriteMode::Compact);
}

}  // namespace

bool is_material_event(const DiffEvent& e) {
  switch (e.kind) {
    case DiffEventKind::NODE_ADDED:
    case DiffEventKind::NODE_REMOVED:
    case DiffEventKind::EDGE_ADDED:
    case DiffEventKind::EDGE_REMOVED:
    case DiffEventKind::CAPABILITY_CHANGED:
    case DiffEventKind::LOCALITY_CHANGED:
    case DiffEventKind::PROVIDER_CHANGED:
      return true;
    case DiffEventKind::PROPERTY_CHANGED:
      // Edge property changes reflect link-structure facts (material), and so
      // does a node that is something else now. Other node property changes
      // are generally telemetry (non-material).
      return e.on_edge || e.key == kNodeType;
  }
  return false;
}

bool is_material_change(const TopologyDiff& diff) { return diff.material_change; }

TopologyDiff compare_snapshots(const TopologySnapshot& before, const TopologySnapshot& after) {
  TopologyDiff d;
  d.generation_before = before.metadata().generation;
  d.generation_after = after.metadata().generation;

  auto& A = before.nodes();
  auto& B = after.nodes();

  // Node additions/removals.
  for (const auto& [id, n] : B) {
    auto it = A.find(id);
    if (it == A.end()) {
      DiffEvent e; e.kind = DiffEventKind::NODE_ADDED; e.node = id;
      e.after = std::string(to_string(n.type));
      d.events.push_back(std::move(e));
    }
  }
  for (const auto& [id, n] : A) {
    if (!B.count(id)) {
      DiffEvent e; e.kind = DiffEventKind::NODE_REMOVED; e.node = id;
      e.before = std::string(to_string(n.type));
      d.events.push_back(std::move(e));
    }
  }

  // Common-node property/capability/locality/provider changes.
  for (const auto& [id, nb] : B) {
    auto it = A.find(id);
    if (it == A.end()) continue;
    const auto& na = it->second;
    if (to_uint(na.capabilities) != to_uint(nb.capabilities)) {
      DiffEvent e; e.kind = DiffEventKind::CAPABILITY_CHANGED; e.node = id;
      e.before = std::to_string(to_uint(na.capabilities)); e.after = std::to_string(to_uint(nb.capabilities));
      d.events.push_back(std::move(e));
    }
    bool localityChanged = na.native.numa_node != nb.native.numa_node ||
                           na.native.cpu_package != nb.native.cpu_package ||
                           na.native.core_id != nb.native.core_id;
    if (localityChanged) {
      DiffEvent e; e.kind = DiffEventKind::LOCALITY_CHANGED; e.node = id;
      e.before = locality_text(na.native); e.after = locality_text(nb.native);
      d.events.push_back(std::move(e));
    }
    if (na.provenance.provider != nb.provenance.provider) {
      DiffEvent e; e.kind = DiffEventKind::PROVIDER_CHANGED; e.node = id;
      e.before = na.provenance.provider; e.after = nb.provenance.provider;
      d.events.push_back(std::move(e));
    }
    // Property changes; a side without the property has no text.
    auto changed = [&](const std::string& key, std::string was, std::string is) {
      DiffEvent e; e.kind = DiffEventKind::PROPERTY_CHANGED; e.node = id; e.key = key;
      e.before = std::move(was); e.after = std::move(is);
      d.events.push_back(std::move(e));
    };
    if (na.type != nb.type) changed(kNodeType, std::string(to_string(na.type)), std::string(to_string(nb.type)));
    if (na.name != nb.name) changed(kNodeName, na.name, nb.name);
    for (const auto& [k, vb] : nb.properties) {
      auto pit = na.properties.find(k);
      if (pit == na.properties.end()) changed(k, {}, text(vb));
      else if (!(pit->second == vb)) changed(k, text(pit->second), text(vb));
    }
    for (const auto& [k, va] : na.properties)
      if (!nb.properties.count(k)) changed(k, text(va), {});
  }

  // Edge diff. Edges are matched by their canonical key; when a snapshot has
  // several with the same key, the first belongs to the first, and so on.
  std::unordered_map<TopologyEdge::Key, std::vector<const TopologyEdge*>> old;
  for (const auto& e : before.edges()) old[e.key()].push_back(&e);
  auto edge_event = [&](DiffEventKind kind, const TopologyEdge& e, std::string key, std::string was, std::string is) {
    DiffEvent ev; ev.kind = kind; ev.node = e.source; ev.node2 = e.target; ev.key = std::move(key);
    ev.before = std::move(was); ev.after = std::move(is); ev.on_edge = true;
    d.events.push_back(std::move(ev));
  };
  std::unordered_map<TopologyEdge::Key, size_t> matched;
  for (const auto& e : after.edges()) {
    const auto it = old.find(e.key());
    size_t& used = matched[e.key()];
    if (it == old.end() || used == it->second.size()) {
      edge_event(DiffEventKind::EDGE_ADDED, e, std::string(to_string(e.type)), {}, link_text(e));
      continue;
    }
    std::string was = link_text(*it->second[used++]);
    std::string is = link_text(e);
    if (was != is) edge_event(DiffEventKind::PROPERTY_CHANGED, e, "edge.link", std::move(was), std::move(is));
  }
  for (const auto& e : before.edges()) {
    auto& edges = old[e.key()];
    const auto it = matched.find(e.key());
    const size_t used = it == matched.end() ? 0 : it->second;
    if (static_cast<size_t>(std::find(edges.begin(), edges.end(), &e) - edges.begin()) >= used)
      edge_event(DiffEventKind::EDGE_REMOVED, e, std::string(to_string(e.type)), link_text(e), {});
  }

  // Deterministic ordering of events.
  std::sort(d.events.begin(), d.events.end(), [](const DiffEvent& a, const DiffEvent& b) {
    if (a.kind != b.kind) return static_cast<int>(a.kind) < static_cast<int>(b.kind);
    if (a.node != b.node) return a.node < b.node;
    if (a.node2 != b.node2) return a.node2 < b.node2;
    if (a.key != b.key) return a.key < b.key;
    if (a.before != b.before) return a.before < b.before;
    return a.after < b.after;
  });
  d.material_change = false;
  for (auto& e : d.events) if (is_material_event(e)) { d.material_change = true; break; }
  return d;
}

}  // namespace topology_fabric