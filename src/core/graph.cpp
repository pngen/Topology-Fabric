
#include "topology_fabric/query.hpp"
#include <unordered_set>
#include <deque>
#include <algorithm>

namespace topology_fabric {

namespace {

// The far ends of the edges of a type that lead to (up) or from (down) a node.
// The adjacency of a node lists its edges in snapshot order; an edge of a node
// to itself is listed twice in a row and counts once.
std::vector<TopologyNodeId> ends(const TopologySnapshot& snap, TopologyNodeId id, EdgeType type, bool up) {
  std::vector<TopologyNodeId> out;
  const size_t none = snap.edge_count();
  size_t last = none;
  for (const auto& ref : snap.adjacency(id)) {
    if (ref.edge_index == last) continue;
    last = ref.edge_index;
    const auto& e = snap.edge(ref.edge_index);
    if (e.type != type) continue;
    if (up ? e.target == id : e.source == id) out.push_back(up ? e.source : e.target);
  }
  return out;
}

}  // namespace

std::vector<TopologyNodeId> parents(const TopologySnapshot& snap, TopologyNodeId id, EdgeType type) {
  return ends(snap, id, type, true);
}

std::vector<TopologyNodeId> children(const TopologySnapshot& snap, TopologyNodeId id, EdgeType type) {
  return ends(snap, id, type, false);
}

std::vector<TopologyNodeId> ancestors(const TopologySnapshot& snap, TopologyNodeId id, EdgeType type) {
  std::vector<TopologyNodeId> out;
  std::unordered_set<TopologyNodeId> visited;
  std::deque<TopologyNodeId> queue{id};
  while (!queue.empty()) {
    auto cur = queue.front(); queue.pop_front();
    for (auto p : parents(snap, cur, type)) {
      if (visited.insert(p).second) { out.push_back(p); queue.push_back(p); }
    }
  }
  return out;
}

std::vector<TopologyNodeId> descendants(const TopologySnapshot& snap, TopologyNodeId id, EdgeType type) {
  std::vector<TopologyNodeId> out;
  std::unordered_set<TopologyNodeId> visited;
  std::deque<TopologyNodeId> queue{id};
  while (!queue.empty()) {
    auto cur = queue.front(); queue.pop_front();
    for (auto c : children(snap, cur, type)) {
      if (visited.insert(c).second) { out.push_back(c); queue.push_back(c); }
    }
  }
  return out;
}

std::vector<TopologyNodeId> siblings(const TopologySnapshot& snap, TopologyNodeId id, EdgeType type) {
  std::vector<TopologyNodeId> out;
  std::unordered_set<TopologyNodeId> seen;
  for (auto p : parents(snap, id, type)) {
    for (auto c : children(snap, p, type)) {
      if (c != id && seen.insert(c).second) out.push_back(c);
    }
  }
  return out;
}

std::vector<TopologyNodeId> neighbors(const TopologySnapshot& snap, TopologyNodeId id) {
  std::vector<TopologyNodeId> out;
  for (const auto& ref : snap.adjacency(id)) out.push_back(ref.neighbor);
  return out;
}

TopologyNodeId root_ancestor(const TopologySnapshot& snap, TopologyNodeId id, NodeType root_type) {
  // Containment is a graph, not a tree: a node can have several parents, and
  // any of them can lead to the root. The nearest one wins.
  std::unordered_set<TopologyNodeId> seen{id};
  std::deque<TopologyNodeId> queue{id};
  while (!queue.empty()) {
    const TopologyNodeId cur = queue.front();
    queue.pop_front();
    const TopologyNode* n = snap.find_node(cur);
    if (!n) continue;
    if (n->type == root_type) return cur;
    for (auto p : parents(snap, cur, EdgeType::CONTAINS))
      if (seen.insert(p).second) queue.push_back(p);
  }
  return kNullNodeId;
}

}  // namespace topology_fabric
