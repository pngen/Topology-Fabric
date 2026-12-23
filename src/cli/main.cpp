#include "topology_fabric/runtime.hpp"
#include "topology_fabric/serialization.hpp"
#include "topology_fabric/result.hpp"
#include "topology_fabric/json.hpp"
#include "topology_fabric/version.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstring>
#include <iostream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

using namespace topology_fabric;

namespace {

// Exit codes: the command worked; it failed or found nothing; the command line
// is wrong; the snapshot is not valid (validate only).
constexpr int kOk = 0;
constexpr int kFailed = 1;
constexpr int kUsage = 2;
constexpr int kInvalid = 3;

struct UsageError { std::string message; };

// The options each command takes, besides --json.
const std::map<std::string, std::vector<std::string>>& commands() {
  static const std::map<std::string, std::vector<std::string>> all{
      {"info", {}}, {"discover", {}}, {"nodes", {}}, {"edges", {}}, {"devices", {}}, {"cpus", {}},
      {"numa", {}}, {"pci", {}}, {"accelerators", {}}, {"storage", {}}, {"network", {}},
      {"path", {"--from", "--to"}}, {"distance", {"--from", "--to"}}, {"explain", {"--from", "--to"}},
      {"rank", {"--source", "--type", "--max"}},
      {"snapshot", {}}, {"diff", {}}, {"validate", {}}, {"measure", {}}, {"stats", {}},
      {"selftest", {}}, {"benchmark", {}}};
  return all;
}

struct Options {
  bool json = false;
  std::map<std::string, std::string> values;

  const std::string* find(const std::string& name) const {
    auto it = values.find(name);
    return it == values.end() ? nullptr : &it->second;
  }
};

Options parse_options(const std::string& cmd, const std::vector<std::string>& args) {
  const auto& allowed = commands().at(cmd);
  Options o;
  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    if (a == "--json") { o.json = true; continue; }
    if (std::find(allowed.begin(), allowed.end(), a) == allowed.end())
      throw UsageError{"unknown argument '" + a + "' for " + cmd};
    if (i + 1 == args.size() || args[i + 1].empty() || args[i + 1].rfind("--", 0) == 0)
      throw UsageError{a + " needs a value"};
    if (!o.values.emplace(a, args[i + 1]).second) throw UsageError{a + " is given twice"};
    ++i;
  }
  return o;
}

std::string label(const TopologySnapshot& snap, TopologyNodeId id) {
  const auto* n = snap.find_node(id);
  return id.to_hex() + (n ? "  " + std::string(to_string(n->type)) + "  " + n->name : std::string());
}

// Finds the one node an option names: by its id, by its whole name, or by a
// part of its name. A name that fits several nodes is no answer.
TopologyNodeId node_option(const TopologySnapshot& snap, const Options& o, const std::string& option) {
  const std::string* token = o.find(option);
  if (!token) throw UsageError{option + " <id|name> is missing"};
  TopologyNodeId id;
  if (TopologyNodeId::try_from_hex(*token, id) && snap.find_node(id)) return id;
  std::vector<TopologyNodeId> whole, part;
  for (const auto& [nid, n] : snap.nodes()) {
    if (n.name == *token || n.display_name == *token) whole.push_back(nid);
    else if (n.name.find(*token) != std::string::npos) part.push_back(nid);
  }
  auto& found = whole.empty() ? part : whole;
  if (found.size() == 1) return found.front();
  if (found.empty()) throw TopologyError(ErrorCode::NOT_FOUND, option + ": no node has the id or name '" + *token + "'");
  std::sort(found.begin(), found.end());
  std::string message = option + ": '" + *token + "' fits " + std::to_string(found.size()) + " nodes; use the id of one:";
  for (size_t i = 0; i < found.size() && i < 10; ++i) message += "\n  " + label(snap, found[i]);
  if (found.size() > 10) message += "\n  ...";
  throw TopologyError(ErrorCode::INVALID_ARGUMENT, message);
}

void print(const json::Value& v) { std::cout << json::dump(v, json::WriteMode::Pretty) << "\n"; }
json::Value text(std::string_view s) { return json::Value(std::string(s)); }

json::Array strings(const std::vector<std::string>& list) {
  json::Array a;
  for (const auto& s : list) a.push_back(json::Value(s));
  return a;
}

json::Value path_to_json(const TopologyPath& p) {
  json::Value o = json::Value::object();
  o.set("found", json::Value(p.found));
  o.set("source", json::Value(p.source.to_hex()));
  o.set("destination", json::Value(p.destination.to_hex()));
  o.set("hop_count", json::Value(p.hop_count));
  o.set("path_class", text(to_string(p.path_class)));
  o.set("locality", text(to_string(p.locality)));
  o.set("confidence", text(to_string(p.confidence)));
  o.set("total_cost", json::Value(p.total_cost));
  o.set("estimated_bandwidth_bps", json::Value(p.estimated_bandwidth_bps));
  o.set("estimated_latency_ns", json::Value(p.estimated_latency_ns));
  json::Array segs;
  for (auto& s : p.segments) {
    json::Value sj = json::Value::object();
    sj.set("from", json::Value(s.from.to_hex()));
    sj.set("to", json::Value(s.to.to_hex()));
    sj.set("type", text(to_string(s.edge_type)));
    sj.set("cost", json::Value(s.edge_cost));
    segs.push_back(std::move(sj));
  }
  o.set("segments", std::move(segs));
  o.set("reasons", strings(p.reasons));
  return o;
}

json::Value distance_to_json(const DistanceBreakdown& d) {
  json::Value o = json::Value::object();
  o.set("hops", json::Value(d.graph_hops));
  o.set("pci_depth", json::Value(d.pci_depth));
  o.set("root_crossings", json::Value(d.root_crossings));
  o.set("device_class_transitions", json::Value(d.device_class_transitions));
  auto optional = [&](const char* key, const std::optional<double>& v) {
    o.set(key, v ? json::Value(*v) : json::Value(nullptr));
  };
  optional("numa_distance", d.numa_distance);
  optional("measured_latency_ns", d.measured_latency_ns);
  optional("measured_bandwidth_bps", d.measured_bandwidth_bps);
  o.set("uncertainty", json::Value(d.uncertainty));
  o.set("normalized_score", json::Value(d.normalized_score));
  return o;
}

json::Value rank_to_json(const RankResult& rr, const TopologySnapshot& snap) {
  json::Value o = json::Value::object();
  o.set("source", json::Value(rr.source.to_hex()));
  json::Array arr;
  for (auto& e : rr.ranked) {
    json::Value rj = json::Value::object();
    const auto* n = snap.find_node(e.id);
    rj.set("id", json::Value(e.id.to_hex()));
    rj.set("name", json::Value(n ? n->name : std::string()));
    rj.set("cost", json::Value(e.cost));
    rj.set("path_class", text(to_string(e.path_class)));
    rj.set("locality", text(to_string(e.locality)));
    rj.set("reasons", strings(e.reasons));
    arr.push_back(std::move(rj));
  }
  o.set("ranked", std::move(arr));
  return o;
}

json::Value explanation_to_json(const Explanation& ex) {
  json::Value o = json::Value::object();
  o.set("found", json::Value(ex.found));
  o.set("source", json::Value(ex.source.to_hex()));
  o.set("destination", json::Value(ex.destination.to_hex()));
  o.set("summary", json::Value(ex.summary));
  json::Array arr;
  for (const auto& f : ex.factors) {
    json::Value fj = json::Value::object();
    fj.set("name", json::Value(f.name));
    fj.set("value", json::Value(f.value));
    fj.set("note", json::Value(f.note));
    arr.push_back(std::move(fj));
  }
  o.set("factors", std::move(arr));
  return o;
}

int usage(std::ostream& out) {
  out << "Topology Fabric " << kVersionString << "\n"
      << "A vendor-neutral runtime for hardware/interconnect topology discovery, modeling,\n"
      << "measuring, validating, scoring, and exposure.\n\n"
      << "Usage: topology-fabric <command> [options] [--json]\n\nCommands:\n"
      << "  info | discover | nodes | edges | devices | cpus | numa | pci | accelerators\n"
      << "  storage | network | path | distance | rank | explain | snapshot | diff\n"
      << "  validate | measure | stats | selftest | benchmark\n\nOptions:\n"
      << "  --from <id|name>  --to <id|name>             path, distance, explain\n"
      << "  --source <id|name>  --type <nodetype>  --max <n>   rank\n"
      << "  --json                                       every command\n\n"
      << "Exit codes: 0 done, 1 failed or no path, 2 wrong command line, 3 snapshot not valid\n";
  return kOk;
}

int info(const std::string& cmd, const Options& o, const TopologySnapshot& sn) {
  if (o.json) { std::cout << serialize_snapshot_json(sn, true) << "\n"; return kOk; }
  if (cmd == "discover") std::cout << "Discovery run:\n";
  std::cout << "  product:      " << kProductName << " " << kVersionString << "\n";
  std::cout << "  snapshot:     " << sn.metadata().snapshot_id << "\n";
  std::cout << "  generation:   " << sn.metadata().generation << "\n";
  std::cout << "  machine:      " << sn.metadata().machine_identity << "\n";
  std::cout << "  nodes:        " << sn.node_count() << "\n";
  std::cout << "  edges:        " << sn.edge_count() << "\n";
  std::cout << "  partial:      " << (sn.metadata().partial_discovery ? "yes" : "no") << "\n";
  std::cout << "  valid:        " << (sn.validation().ok ? "yes" : "no") << "\n";
  std::cout << "  providers:    " << sn.metadata().provider_versions << "\n";
  for (const auto& w : sn.metadata().warnings) std::cout << "  warning:      " << w << "\n";
  return kOk;
}

bool listed(const std::string& cmd, const TopologyNode& n) {
  if (cmd == "nodes") return true;
  if (cmd == "devices")   // any node with PCI identity or accelerator/storage/network
    return n.native.has_pci() || n.type == NodeType::ACCELERATOR ||
           n.type == NodeType::STORAGE_DEVICE || n.type == NodeType::NETWORK_INTERFACE;
  // A device that another provider knows better than the PCI provider, such as
  // an accelerator, still sits on the PCI bus.
  if (cmd == "pci")
    return n.type == NodeType::PCI_ROOT || n.type == NodeType::PCI_BRIDGE || n.type == NodeType::PCI_DEVICE ||
           n.native.has_pci();
  if (cmd == "cpus") return n.type == NodeType::CPU_THREAD;
  if (cmd == "numa") return n.type == NodeType::NUMA_NODE;
  if (cmd == "accelerators") return n.type == NodeType::ACCELERATOR;
  if (cmd == "storage") return n.type == NodeType::STORAGE_DEVICE;
  return n.type == NodeType::NETWORK_INTERFACE;
}

int list_nodes(const std::string& cmd, const Options& o, const TopologySnapshot& sn) {
  std::vector<const TopologyNode*> nodes;
  for (const auto& [id, n] : sn.nodes()) if (listed(cmd, n)) nodes.push_back(&n);
  std::sort(nodes.begin(), nodes.end(), [](const TopologyNode* a, const TopologyNode* b) {
    if (a->type != b->type) return a->type < b->type;
    if (a->name != b->name) return a->name < b->name;
    return a->id < b->id;
  });
  if (!o.json) {
    for (const auto* n : nodes) {
      std::cout << label(sn, n->id);
      if (n->native.has_pci()) std::cout << "  [" << n->native.pci_bdf_string() << "]";
      std::cout << "\n";
    }
    return kOk;
  }
  json::Array arr;
  for (const auto* n : nodes) {
    json::Value j = json::Value::object();
    j.set("id", json::Value(n->id.to_hex()));
    j.set("type", text(to_string(n->type)));
    j.set("name", json::Value(n->name));
    if (n->native.has_pci()) j.set("bdf", json::Value(n->native.pci_bdf_string()));
    arr.push_back(std::move(j));
  }
  print(json::Value(std::move(arr)));
  return kOk;
}

int list_edges(const Options& o, const TopologySnapshot& sn) {
  std::vector<const TopologyEdge*> edges;
  for (const auto& e : sn.edges()) edges.push_back(&e);
  std::stable_sort(edges.begin(), edges.end(), [](const TopologyEdge* a, const TopologyEdge* b) {
    if (a->source != b->source) return a->source < b->source;
    if (a->target != b->target) return a->target < b->target;
    return a->type < b->type;
  });
  json::Array arr;
  for (const auto* e : edges) {
    if (!o.json) {
      std::cout << e->source.to_hex() << " --" << to_string(e->type) << "--> " << e->target.to_hex() << "\n";
      continue;
    }
    json::Value j = json::Value::object();
    j.set("source", json::Value(e->source.to_hex()));
    j.set("target", json::Value(e->target.to_hex()));
    j.set("type", text(to_string(e->type)));
    j.set("direction", text(to_string(e->direction)));
    arr.push_back(std::move(j));
  }
  if (o.json) print(json::Value(std::move(arr)));
  return kOk;
}

int path(const Options& o, const TopologyRuntime& rt, const TopologySnapshot& sn) {
  const auto f = node_option(sn, o, "--from");
  const auto t = node_option(sn, o, "--to");
  const auto p = rt.path(sn, f, t, rt.default_cost_weights());
  if (o.json) print(path_to_json(p));
  else if (!p.found) std::cout << p.reasons.front() << "\n";
  else {
    std::cout << "source: " << label(sn, f) << "\ndestination: " << label(sn, t) << "\n";
    std::cout << "class: " << to_string(p.path_class) << "\n";
    std::cout << "locality: " << to_string(p.locality) << "\n";
    std::cout << "confidence: " << to_string(p.confidence) << "\n";
    std::cout << "hops: " << p.hop_count << "\n";
    std::cout << "cost: " << p.total_cost << "\n";
    if (!p.segments.empty()) {
      std::cout << "bandwidth (estimate): " << p.estimated_bandwidth_bps << " B/s\n";
      std::cout << "latency (estimate): " << p.estimated_latency_ns << " ns\n";
    }
    for (auto& seg : p.segments) std::cout << "  " << seg.from.to_hex() << " --" << to_string(seg.edge_type) << "--> " << seg.to.to_hex() << "\n";
  }
  return p.found ? kOk : kFailed;
}

int distance(const Options& o, const TopologyRuntime& rt, const TopologySnapshot& sn) {
  const auto f = node_option(sn, o, "--from");
  const auto t = node_option(sn, o, "--to");
  const auto d = distance_between(sn, f, t, rt.default_cost_weights());
  if (o.json) print(distance_to_json(d));
  else if (d.graph_hops < 0) std::cout << "no connected topology path between endpoints\n";
  else std::cout << "hops=" << d.graph_hops << " pci_depth=" << d.pci_depth << " root_crossings=" << d.root_crossings
                 << " transitions=" << d.device_class_transitions << " normalized=" << d.normalized_score << "\n";
  return d.graph_hops < 0 ? kFailed : kOk;
}

int rank(const Options& o, const TopologyRuntime& rt, const TopologySnapshot& sn) {
  const std::string* name = o.find("--type");
  const NodeType type = name ? node_type_from_string(*name) : NodeType::ACCELERATOR;
  if (name && type == NodeType::UNKNOWN && *name != to_string(NodeType::UNKNOWN))
    throw UsageError{"--type: '" + *name + "' is no node type (accelerator, cpu_thread, numa_node, pci_device, ...)"};
  size_t max = 0;
  if (const std::string* m = o.find("--max")) {
    const auto r = std::from_chars(m->data(), m->data() + m->size(), max);
    if (r.ec != std::errc{} || r.ptr != m->data() + m->size())
      throw UsageError{"--max: '" + *m + "' is no whole number"};
  }
  const auto src = node_option(sn, o, "--source");
  const auto rr = rt.rank(sn, src, type, max, rt.default_cost_weights());
  if (o.json) print(rank_to_json(rr, sn));
  else {
    if (!rr.found) std::cout << "no reachable candidate of type " << to_string(type) << "\n";
    for (auto& e : rr.ranked) {
      const auto* n = sn.find_node(e.id);
      std::cout << e.id.to_hex() << "  cost=" << e.cost << "  " << to_string(e.locality) << "  " << (n ? n->name : std::string()) << "\n";
    }
  }
  return rr.found ? kOk : kFailed;
}

int explain_path(const Options& o, const TopologyRuntime& rt, const TopologySnapshot& sn) {
  const auto f = node_option(sn, o, "--from");
  const auto t = node_option(sn, o, "--to");
  const auto ex = explain(sn, f, t, rt.default_cost_weights());
  if (o.json) print(explanation_to_json(ex));
  else {
    std::cout << "summary: " << ex.summary << "\n";
    for (auto& factor : ex.factors) std::cout << "  " << factor.name << ": " << factor.value << "  (" << factor.note << ")\n";
  }
  return ex.found ? kOk : kFailed;
}

int diff(const Options& o, TopologyRuntime& rt, const TopologySnapshot& first) {
  const auto second = rt.discover();
  const auto d = compare_snapshots(first, *second);
  if (o.json) {
    json::Value j = json::Value::object();
    j.set("generation_before", json::Value(d.generation_before));
    j.set("generation_after", json::Value(d.generation_after));
    j.set("material", json::Value(d.material_change));
    json::Array arr;
    for (auto& e : d.events) {
      json::Value ej = json::Value::object();
      ej.set("kind", text(to_string(e.kind)));
      ej.set("node", json::Value(e.node.to_hex()));
      if (e.on_edge) ej.set("node2", json::Value(e.node2.to_hex()));
      ej.set("key", json::Value(e.key));
      ej.set("before", json::Value(e.before));
      ej.set("after", json::Value(e.after));
      arr.push_back(std::move(ej));
    }
    j.set("events", std::move(arr));
    print(j);
    return kOk;
  }
  std::cout << "generation " << d.generation_before << " -> " << d.generation_after
            << " material=" << (d.material_change ? "yes" : "no") << " events=" << d.events.size() << "\n";
  for (auto& e : d.events) {
    std::cout << "  " << to_string(e.kind) << " " << e.node.to_hex();
    if (e.on_edge) std::cout << " -> " << e.node2.to_hex();
    if (!e.key.empty()) std::cout << " " << e.key;
    if (!e.before.empty() || !e.after.empty()) std::cout << ": " << e.before << " -> " << e.after;
    std::cout << "\n";
  }
  return kOk;
}

int validate(const Options& o, const TopologySnapshot& sn) {
  const auto& v = sn.validation();
  if (o.json) {
    json::Value j = json::Value::object();
    j.set("ok", json::Value(v.ok));
    j.set("errors", strings(v.errors));
    j.set("warnings", strings(v.warnings));
    print(j);
  } else {
    std::cout << "valid: " << (v.ok ? "yes" : "no") << "\n";
    for (auto& e : v.errors) std::cout << "  error: " << e << "\n";
    for (auto& w : v.warnings) std::cout << "  warning: " << w << "\n";
  }
  return v.ok ? kOk : kInvalid;
}

int measure(const Options& o) {
  // Safe bounded local memcpy microbenchmark (observational; no graph mutation).
  constexpr size_t mib = 32;
  constexpr int rounds = 40;
  constexpr size_t bytes = mib * 1024 * 1024;
  std::vector<unsigned char> a(bytes), b(bytes);
  for (size_t i = 0; i < bytes; ++i) a[i] = static_cast<unsigned char>(i);
  volatile unsigned char seen = 0;   // the copies have a reader, so none is left out
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < rounds; ++i) {
    std::memcpy(b.data(), a.data(), bytes);
    seen = b[static_cast<size_t>(i)];
  }
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  (void)seen;
  const double gibps = static_cast<double>(bytes) * rounds * 2 / secs / (1024.0 * 1024.0 * 1024.0);
  if (o.json) {
    json::Value j = json::Value::object();
    j.set("name", json::Value("host_memcpy"));
    j.set("buffer_bytes", json::Value(static_cast<uint64_t>(bytes)));
    j.set("rounds", json::Value(rounds));
    j.set("read_write_gib_per_sec", json::Value(gibps));
    print(j);
  } else std::cout << "host_memcpy: " << mib << " MiB x" << rounds << " (r+w) -> " << gibps << " GiB/s\n";
  return kOk;
}

int stats(const Options& o, const TopologyRuntime& rt) {
  const auto ts = rt.telemetry().snapshot();
  if (o.json) {
    json::Value j = json::Value::object();
    j.set("discovery_runs", json::Value(ts.discovery_runs));
    j.set("nodes_total", json::Value(ts.nodes_total));
    j.set("edges_total", json::Value(ts.edges_total));
    j.set("provider_successes", json::Value(ts.provider_successes));
    j.set("provider_failures", json::Value(ts.provider_failures));
    j.set("partial_discoveries", json::Value(ts.partial_discoveries));
    j.set("merge_conflicts", json::Value(ts.merge_conflicts));
    j.set("snapshots_created", json::Value(ts.snapshots_created));
    j.set("generation_changes", json::Value(ts.generation_changes));
    j.set("discovery_total_ms", json::Value(ts.discovery_total_ms));
    j.set("provider_total_ms", json::Value(ts.provider_total_ms));
    print(j);
  } else {
    std::cout << "discovery_runs=" << ts.discovery_runs << " nodes=" << ts.nodes_total << " edges=" << ts.edges_total << "\n";
    std::cout << "providers: success=" << ts.provider_successes << " fail=" << ts.provider_failures << " partial=" << ts.partial_discoveries << "\n";
    std::cout << "merge_conflicts=" << ts.merge_conflicts << " snapshots=" << ts.snapshots_created << " gen_changes=" << ts.generation_changes << "\n";
  }
  return kOk;
}

int selftest(const Options& o) {
  // Minimal in-process self-check: build a tiny graph, run a path, and read
  // back what was written.
  std::vector<std::string> failures;
  try {
    SnapshotBuilder b;
    TopologyNode n1, n2;
    n1.type = NodeType::CPU_THREAD; n1.name = "t0"; n1.id = derive_node_id("tf", "node", "x0");
    n2.type = NodeType::ACCELERATOR; n2.name = "g0"; n2.id = derive_node_id("tf", "node", "x1");
    b.add_node(n1); b.add_node(n2);
    TopologyEdge e; e.source = n1.id; e.target = n2.id; e.type = EdgeType::CONNECTED_TO; e.direction = EdgeDirection::UNDIRECTED;
    b.add_edge(e);
    const auto mini = b.take();
    if (!shortest_path(*mini, n1.id, n2.id).found) failures.push_back("path not found");
    const auto back = deserialize_snapshot_json(serialize_snapshot_json(*mini));
    if (back->node_count() != 2 || !compare_snapshots(*mini, *back).events.empty()) failures.push_back("roundtrip mismatch");
  } catch (const std::exception& ex) { failures.push_back(ex.what()); }
  if (o.json) {
    json::Value j = json::Value::object();
    j.set("ok", json::Value(failures.empty()));
    j.set("failures", strings(failures));
    print(j);
  } else if (failures.empty()) std::cout << "selftest: OK\n";
  for (const auto& f : failures) std::cerr << "selftest: " << f << "\n";
  return failures.empty() ? kOk : kFailed;
}

int benchmark(const Options& o, const TopologyRuntime& rt, const TopologySnapshot& sn) {
  // Small in-process benchmark: repeated path queries over the current snapshot.
  std::vector<TopologyNodeId> ids;
  for (auto& [id, n] : sn.nodes()) ids.push_back(id);
  std::sort(ids.begin(), ids.end());
  if (ids.empty()) throw TopologyError(ErrorCode::NOT_FOUND, "the snapshot has no nodes to query");
  constexpr size_t queries = 2000;
  const auto t0 = std::chrono::steady_clock::now();
  for (size_t i = 0; i < queries; ++i)
    (void)rt.path(sn, ids[i % ids.size()], ids[(i + 1) % ids.size()], rt.default_cost_weights());
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  if (o.json) {
    json::Value j = json::Value::object();
    j.set("path_queries", json::Value(static_cast<uint64_t>(queries)));
    j.set("total_ms", json::Value(ms));
    j.set("avg_us", json::Value(ms * 1000.0 / static_cast<double>(queries)));
    print(j);
  } else std::cout << "path_queries=" << queries << " total_ms=" << ms << " avg_us=" << (ms * 1000.0 / static_cast<double>(queries)) << "\n";
  return kOk;
}

int run(const std::string& cmd, const Options& o) {
  if (cmd == "selftest") return selftest(o);
  if (cmd == "measure") return measure(o);

  TopologyRuntime rt;
  rt.register_builtin_providers();
  const auto snap = rt.discover();
  const TopologySnapshot& sn = *snap;
  if (cmd == "info" || cmd == "discover") return info(cmd, o, sn);
  if (cmd == "edges") return list_edges(o, sn);
  if (cmd == "path") return path(o, rt, sn);
  if (cmd == "distance") return distance(o, rt, sn);
  if (cmd == "rank") return rank(o, rt, sn);
  if (cmd == "explain") return explain_path(o, rt, sn);
  if (cmd == "diff") return diff(o, rt, sn);
  if (cmd == "validate") return validate(o, sn);
  if (cmd == "stats") return stats(o, rt);
  if (cmd == "benchmark") return benchmark(o, rt, sn);
  if (cmd == "snapshot") {
    if (o.json) std::cout << rt.serialize(sn, true) << "\n";
    else std::cout << "id=" << sn.metadata().snapshot_id << " generation=" << sn.metadata().generation
                   << " nodes=" << sn.node_count() << " edges=" << sn.edge_count() << "\n";
    return kOk;
  }
  return list_nodes(cmd, o, sn);
}

}  // namespace

int main(int argc, char** argv) {
  const std::vector<std::string> args(argv + (argc > 0 ? 1 : 0), argv + argc);
  if (args.empty() || args[0] == "help" || args[0] == "--help" || args[0] == "-h") return usage(std::cout);
  try {
    if (!commands().count(args[0])) throw UsageError{"unknown command '" + args[0] + "'"};
    const int rc = run(args[0], parse_options(args[0], {args.begin() + 1, args.end()}));
    // Output that did not arrive (a full disk, a closed pipe) is no success.
    std::cout.flush();
    if (!std::cout) { std::cerr << "error: the output could not be written\n"; return kFailed; }
    return rc;
  } catch (const UsageError& e) {
    std::cerr << "error: " << e.message << "\nRun 'topology-fabric help' for the commands and options.\n";
    return kUsage;
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return kFailed;
  }
}
