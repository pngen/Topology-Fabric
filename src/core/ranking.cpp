#include "topology_fabric/query.hpp"
#include "internal.hpp"
#include <algorithm>

namespace topology_fabric {
namespace {

std::vector<std::string> build_reasons(const TopologyPath& p, const DistanceBreakdown& d) {
  std::vector<std::string> reasons;
  switch (p.locality) {
    case LocalityClass::SAME_NUMA: reasons.push_back("same_numa"); break;
    case LocalityClass::SAME_PACKAGE: reasons.push_back("same_package"); break;
    case LocalityClass::SAME_CORE: reasons.push_back("same_core"); break;
    case LocalityClass::SAME_ROOT_COMPLEX: reasons.push_back("same_root_complex"); break;
    case LocalityClass::REMOTE: reasons.push_back("remote"); break;
    case LocalityClass::UNKNOWN: reasons.push_back("locality_unknown"); break;
    default: break;
  }
  switch (p.path_class) {
    case PathClass::HOST_TO_ACCELERATOR: reasons.push_back("host_to_accelerator"); break;
    case PathClass::ACCELERATOR_TO_ACCELERATOR: reasons.push_back("accelerator_to_accelerator"); break;
    case PathClass::CROSS_NUMA: reasons.push_back("cross_numa"); break;
    case PathClass::SAME_PCI_BRIDGE: reasons.push_back("same_pci_bridge"); break;
    case PathClass::SAME_PCI_DEVICE: reasons.push_back("same_pci_device"); break;
    default: break;
  }
  if (d.root_crossings > 0) reasons.push_back("crosses_pci_root");
  if (d.pci_depth == 0 && p.locality != LocalityClass::UNKNOWN) reasons.push_back("direct_connectivity");
  // Of the ranked path; the distance is along the one with the fewest hops.
  if (p.confidence == Confidence::LOW || p.confidence == Confidence::UNKNOWN) reasons.push_back("uncertain_path");
  std::sort(reasons.begin(), reasons.end());
  return reasons;
}

// One search from the source covers every candidate.
RankResult rank(const TopologySnapshot& snap, TopologyNodeId source, const std::vector<TopologyNodeId>& candidates,
                const CostWeights& weights) {
  RankResult rr;
  rr.source = source;
  rr.cost_policy_version = weights.version;
  if (!snap.find_node(source) || candidates.empty()) return rr;
  const auto cheapest = detail::lowest_cost(snap, source, nullptr, weights);
  const auto nearest = detail::fewest_hops(snap, source, nullptr, false);
  for (auto id : candidates) {
    if (id == source || !cheapest.count(id)) continue;
    const auto p = detail::trace(snap, cheapest, source, id, weights);
    if (!p.found) continue;
    RankEntry e;
    e.id = id;
    e.cost = p.total_cost;
    e.breakdown = cost_breakdown(snap, p, weights);
    e.distance = detail::distance_along(snap, detail::trace(snap, nearest, source, id, weights), weights);
    e.path_class = p.path_class;
    e.locality = p.locality;
    e.reasons = build_reasons(p, e.distance);
    rr.ranked.push_back(std::move(e));
  }
  std::sort(rr.ranked.begin(), rr.ranked.end(),
            [](const RankEntry& a, const RankEntry& b) {
              if (a.cost != b.cost) return a.cost < b.cost;
              return a.id < b.id;   // deterministic tie-break
            });
  rr.found = !rr.ranked.empty();
  return rr;
}

}  // namespace

RankResult rank_candidates(const TopologySnapshot& snap, TopologyNodeId source,
                           NodeType type, size_t max_candidates, const CostWeights& weights) {
  std::vector<TopologyNodeId> candidates;
  for (const auto& [id, n] : snap.nodes()) if (n.type == type) candidates.push_back(id);
  RankResult rr = rank(snap, source, candidates, weights);
  if (max_candidates > 0 && rr.ranked.size() > max_candidates)
    rr.ranked.resize(max_candidates);
  return rr;
}

RankResult rank_candidates(const TopologySnapshot& snap, TopologyNodeId source,
                           const std::vector<TopologyNodeId>& candidates,
                           const CostWeights& weights) {
  return rank(snap, source, candidates, weights);
}

Explanation explain(const TopologySnapshot& snap, TopologyNodeId source,
                    TopologyNodeId destination, const CostWeights& weights) {
  Explanation ex;
  ex.source = source;
  ex.destination = destination;
  const auto p = lowest_cost_path(snap, source, destination, weights);
  ex.found = p.found;
  if (!p.found) {
    // Nothing connects the two, so there is no cost to take apart.
    ex.summary = p.reasons.front();
    if (snap.find_node(source) && snap.find_node(destination)) {
      ex.path_class = classify_path(snap, source, destination);
      ex.locality = locality_between(snap, source, destination);
    }
    return ex;
  }
  ex.path_class = p.path_class;
  ex.locality = p.locality;
  ex.cost = cost_breakdown(snap, p, weights);
  // Factors in deterministic order. The cost factors add up to total_cost.
  auto add = [&](std::string name, std::string value, std::string note, double weight) {
    ex.factors.push_back(ExplanationFactor{std::move(name), std::move(value), std::move(note), weight});
  };
  auto cost = [&](const char* name, double value, const char* note) { add(name, std::to_string(value), note, value); };
  add("locality", std::string(to_string(p.locality)), "policy locality classification", 0);
  add("path_class", std::string(to_string(p.path_class)), "path categorization", 0);
  add("hop_count", std::to_string(p.hop_count), "edge count along path", p.hop_count);
  cost("hop_penalty", ex.cost.hop_penalty, "base cost of the edges");
  cost("numa_penalty", ex.cost.numa_penalty, "same/different NUMA cost");
  cost("pci_bridge_penalty", ex.cost.pci_bridge_penalty, "bridges crossed");
  cost("root_crossing_penalty", ex.cost.root_crossing_penalty, "PCI root complexes crossed");
  cost("node_transition_penalty", ex.cost.node_transition_penalty, "changes of the device class");
  cost("latency_term", ex.cost.latency_term, "latency weight");
  cost("inverse_bandwidth_term", ex.cost.inverse_bandwidth_term, "inverse bandwidth weight");
  cost("uncertainty_penalty", ex.cost.uncertainty_penalty, "low-confidence edges");
  cost("policy_penalty", ex.cost.policy_penalty, "configured policy penalty");
  cost("total_cost", p.total_cost, "sum of all penalties/weights");
  ex.summary = "path class " + std::string(to_string(p.path_class)) +
               ", locality " + std::string(to_string(p.locality)) +
               ", cost " + std::to_string(p.total_cost);
  return ex;
}

}  // namespace topology_fabric
