#include "topology_fabric/query.hpp"
#include "topology_fabric/confidence.hpp"
#include "internal.hpp"
#include <algorithm>
#include <functional>
#include <limits>
#include <queue>
#include <unordered_map>
#include <utility>
#include <vector>

namespace topology_fabric {
namespace {

bool traverse_edge(const TopologyEdge& e, bool in_collocation) {
  // An edge recorded as not accessible is a known relationship, not a route.
  return e.accessible && (in_collocation || !detail::collocation_edge(e.type));
}

TopologyPath no_path(TopologyNodeId from, TopologyNodeId to, const CostWeights& w, const char* reason) {
  TopologyPath p;
  p.source = from;
  p.destination = to;
  p.cost_policy_version = w.version;
  p.reasons.push_back(reason);
  return p;
}

}  // namespace

namespace detail {

Routes fewest_hops(const TopologySnapshot& snap, TopologyNodeId from, const TopologyNodeId* until,
                   bool in_collocation) {
  Routes routes{{from, Step{from, 0}}};
  std::queue<TopologyNodeId> q;
  q.push(from);
  while (!q.empty()) {
    const TopologyNodeId cur = q.front();
    q.pop();
    if (until && cur == *until) break;
    for (const auto& ref : snap.adjacency(cur)) {
      if (!traverse_edge(snap.edge(ref.edge_index), in_collocation) || !snap.find_node(ref.neighbor)) continue;
      if (routes.emplace(ref.neighbor, Step{cur, ref.edge_index}).second) q.push(ref.neighbor);
    }
  }
  return routes;
}

Routes lowest_cost(const TopologySnapshot& snap, TopologyNodeId from, const TopologyNodeId* until,
                   const CostWeights& w) {
  using Entry = std::pair<double, TopologyNodeId>;
  Routes routes{{from, Step{from, 0}}};
  std::unordered_map<TopologyNodeId, double> dist{{from, 0.0}};
  std::priority_queue<Entry, std::vector<Entry>, std::greater<>> pq;
  pq.emplace(0.0, from);
  while (!pq.empty()) {
    const auto [d, u] = pq.top();
    pq.pop();
    if (until && u == *until) break;
    if (d > dist[u]) continue;
    const TopologyNode& un = snap.node(u);
    for (const auto& ref : snap.adjacency(u)) {
      const TopologyEdge& e = snap.edge(ref.edge_index);
      const TopologyNode* vn = snap.find_node(ref.neighbor);
      if (!traverse_edge(e, false) || !vn) continue;
      CostBreakdown terms;
      const double nd = d + add_edge_terms(un, *vn, e, w, terms);
      const auto [it, first] = dist.try_emplace(ref.neighbor, nd);
      if (!first && !(nd < it->second)) continue;
      it->second = nd;
      routes[ref.neighbor] = Step{u, ref.edge_index};
      pq.emplace(nd, ref.neighbor);
    }
  }
  return routes;
}

TopologyPath trace(const TopologySnapshot& snap, const Routes& routes, TopologyNodeId from, TopologyNodeId to,
                   const CostWeights& w) {
  if (!snap.find_node(from) || !snap.find_node(to))
    return no_path(from, to, w, "endpoint node not present in snapshot");
  auto step = routes.find(to);
  if (step == routes.end()) return no_path(from, to, w, "no connected topology path between endpoints");

  TopologyPath p;
  p.found = true;
  p.source = from;
  p.destination = to;
  p.cost_policy_version = w.version;
  p.locality = locality_between(snap, from, to);
  p.path_class = classify_path(snap, from, to);
  if (from == to) return p;

  // A path is as certain as its least certain edge, and a fact of one kind
  // only when all of its edges are.
  p.estimated_bandwidth_bps = (std::numeric_limits<double>::max)();
  p.confidence = Confidence::AUTHORITATIVE;
  p.provenance = snap.edge(step->second.edge).provenance.kind;
  for (TopologyNodeId cur = to; cur != from; step = routes.find(cur)) {
    if (p.segments.size() == snap.bounds().max_path_length)
      return no_path(from, to, w, "the path is longer than max_path_length");
    const TopologyNodeId prev = step->second.prev;
    const size_t index = step->second.edge;
    const TopologyEdge& e = snap.edge(index);
    const TopologyNode& un = snap.node(prev);
    const TopologyNode& vn = snap.node(cur);
    CostBreakdown terms;
    const double cost = add_edge_terms(un, vn, e, w, terms);
    p.segments.push_back(PathSegment{prev, cur, index, e.type, cost});
    p.total_cost += cost;
    double bw = e.bandwidth_bytes_per_sec.value_or(default_bandwidth_bps(un, vn));
    if (bw <= 0.0) bw = w.bandwidth_ref_bps;
    p.estimated_bandwidth_bps = (std::min)(p.estimated_bandwidth_bps, bw);
    p.estimated_latency_ns += e.latency_ns.value_or(default_latency_ns(un, vn));
    p.confidence = ConfidenceRanking::minimum(p.confidence, e.confidence);
    if (e.provenance.kind != p.provenance)
      p.provenance = e.provenance.kind == ProvenanceKind::UNKNOWN || p.provenance == ProvenanceKind::UNKNOWN
                         ? ProvenanceKind::UNKNOWN : ProvenanceKind::INFERRED;
    cur = prev;
  }
  std::reverse(p.segments.begin(), p.segments.end());
  p.hop_count = static_cast<int>(p.segments.size());
  p.total_cost += numa_cost(snap.node(from), snap.node(to), w);
  return p;
}

}  // namespace detail

TopologyPath shortest_path(const TopologySnapshot& snap, TopologyNodeId from,
                           TopologyNodeId to, bool in_collocation) {
  return detail::trace(snap, detail::fewest_hops(snap, from, &to, in_collocation), from, to, CostWeights{});
}

TopologyPath lowest_cost_path(const TopologySnapshot& snap, TopologyNodeId from,
                              TopologyNodeId to, const CostWeights& weights) {
  if (!snap.find_node(from)) return detail::trace(snap, {}, from, to, weights);
  return detail::trace(snap, detail::lowest_cost(snap, from, &to, weights), from, to, weights);
}

}  // namespace topology_fabric
