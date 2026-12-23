#include "topology_fabric/query.hpp"
#include "internal.hpp"

namespace topology_fabric {

CostBreakdown cost_breakdown(const TopologySnapshot& snap, const TopologyPath& path,
                             const CostWeights& weights) {
  CostBreakdown cb;
  cb.policy_version = weights.version;
  if (!path.found) return cb;
  for (const auto& seg : path.segments)
    cb.total += detail::add_edge_terms(snap.node(seg.from), snap.node(seg.to), snap.edge(seg.edge_index), weights, cb);
  cb.numa_penalty = detail::numa_cost(snap.node(path.source), snap.node(path.destination), weights);
  cb.total += cb.numa_penalty;
  return cb;
}

CostBreakdown path_cost(const TopologySnapshot& snap, const TopologyPath& path,
                        const CostWeights& weights) {
  return cost_breakdown(snap, path, weights);
}

}  // namespace topology_fabric
