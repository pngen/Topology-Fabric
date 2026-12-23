// Cases for defects that were found by an audit. Each one fails without its fix.
#include "test_harness.hpp"
#include "tf_test_util.hpp"
#include "topology_fabric/diff.hpp"
#include "topology_fabric/json.hpp"
#include "topology_fabric/result.hpp"
#include <algorithm>
#include <chrono>
#include <clocale>
#include <limits>
#include <locale>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#include <cfgmgr32.h>
#endif

using namespace topology_fabric;

namespace {

using tf_test_util::build_snapshot;
using tf_test_util::edge;

TopologyNodeId id_of(const TopologySnapshot& s, const std::string& name) {
  for (const auto& [id, n] : s.nodes()) if (n.name == name) return id;
  return kNullNodeId;
}

TopologyNode node(const std::string& name, NodeType type) {
  TopologyNode n;
  n.id = derive_node_id("t", "n", name);
  n.type = type;
  n.name = name;
  return n;
}

TopologyEdge link(const TopologyNode& a, const TopologyNode& b, EdgeType type, Confidence confidence = Confidence::HIGH) {
  TopologyEdge e;
  e.source = a.id;
  e.target = b.id;
  e.type = type;
  e.confidence = confidence;
  return e;
}

ContributedNode part(const std::string& ref, NodeType type, const std::string& name, Confidence confidence = Confidence::HIGH) {
  ContributedNode n;
  n.ref = ref;
  n.type = type;
  n.name = name;
  n.provenance = Provenance::user_supplied(confidence, "test");
  return n;
}

ErrorCode import_error(const std::string& json, const Bounds& b = {}) {
  try { deserialize_snapshot_json(json, b); }
  catch (const TopologyError& e) { return e.code(); }
  return ErrorCode::OK;
}

std::string document(const std::string& nodes, const std::string& edges = "", const std::string& more = "") {
  return "{\"schema\":\"1.0.0\",\"format\":\"topology_fabric_snapshot\"" + more + ",\"nodes\":[" + nodes +
         "],\"edges\":[" + edges + "]}";
}
const std::string kIdA = "00000000000000000000000000000001";
const std::string kIdB = "00000000000000000000000000000002";
std::string node_json(const std::string& id, const std::string& more = "") {
  return "{\"id\":\"" + id + "\",\"type\":\"accelerator\",\"name\":\"n\"" + more + "}";
}
std::string edge_json(const std::string& more) {
  return "{\"source\":\"" + kIdA + "\",\"target\":\"" + kIdB + "\",\"type\":\"connected_to\"" + more + "}";
}

double seconds_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

// A provider that contributes what it is given.
class FakeProvider : public TopologyProvider {
 public:
  FakeProvider(std::string name, Contribution c, int delay_ms = 0)
      : name_(std::move(name)), contribution_(std::move(c)), delay_ms_(delay_ms) {}
  std::string name() const override { return name_; }
  std::string version() const override { return "7.0"; }
  Contribution discover(const DiscoveryContext&) override {
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
    Contribution c = contribution_;
    c.provider = name_;
    c.version = version();
    c.success = true;
    return c;
  }
  void set(Contribution c) { contribution_ = std::move(c); }
 private:
  std::string name_;
  Contribution contribution_;
  int delay_ms_;
};

class ThrowingProvider : public TopologyProvider {
 public:
  std::string name() const override { return "broken"; }
  std::string version() const override { return "2.5"; }
  Contribution discover(const DiscoveryContext&) override { throw 42; }
};

// A provider that cannot say its version either, such as one without its driver.
class NoVersionProvider : public TopologyProvider {
 public:
  std::string name() const override { return "driverless"; }
  std::string version() const override { throw std::runtime_error("no driver"); }
  Contribution discover(const DiscoveryContext&) override { throw std::runtime_error("no driver"); }
};

// Digit groups and a decimal comma, as in many locales.
struct Grouping : std::numpunct<char> {
  char do_thousands_sep() const override { return '.'; }
  char do_decimal_point() const override { return ','; }
  std::string do_grouping() const override { return "\2"; }
};
struct ForeignLocale {
  std::locale old = std::locale::global(std::locale(std::locale::classic(), new Grouping));
  std::string old_numeric = std::setlocale(LC_NUMERIC, nullptr);
  ForeignLocale() {
    for (const char* name : {"de-DE", "de_DE.UTF-8", "de_DE", "German"}) if (std::setlocale(LC_NUMERIC, name)) break;
  }
  ~ForeignLocale() { std::locale::global(old); std::setlocale(LC_NUMERIC, old_numeric.c_str()); }
};

}  // namespace

// ---- JSON ------------------------------------------------------------------

TF_TEST(json_reads_surrogate_pairs) {
  const auto r = json::parse("\"\\ud83d\\ude00\"");
  ASSERT(r.ok());
  if (r.ok()) ASSERT_EQ(r.value.as_string(), std::string("\xF0\x9F\x98\x80"));
  for (const char* half : {"\"\\ud83d\"", "\"\\ude00\"", "\"\\ud83dx\"", "\"\\ud83d\\u0041\""}) ASSERT(!json::parse(half).ok());
}

TF_TEST(json_refuses_malformed_numbers) {
  for (const char* bad : {"01", "-01", "1.", "-", "1e", "1e+", ".5", "+1", "-x"}) ASSERT(!json::parse(bad).ok());
  for (const char* good : {"0", "-0", "0.5", "1e5", "1E-5", "-1.25e+3", "18446744073709551615", "-9223372036854775808"})
    ASSERT(json::parse(good).ok());
  ASSERT(json::parse("1e-400").value.as_double() == 0.0);
}

TF_TEST(json_says_what_is_wrong) {
  for (const char* bad : {"{not json", "[1,", "\"abc", "nul", "01", ""}) {
    const auto r = json::parse(bad);
    ASSERT(!r.ok());
    ASSERT(!r.message.empty());
  }
}

TF_TEST(json_output_is_valid_utf8) {
  for (const char* text : {"a\xFFz", "\xC3", "\xED\xA0\x80", "\xF0\x9F\x98"}) {
    const auto r = json::parse(json::dump(json::Value(std::string(text)), json::WriteMode::Compact));
    ASSERT(r.ok());
  }
  const std::string fine = "\xC3\xB6 \xE4\xBF\x9D \xF0\x9F\x98\x80";
  ASSERT_EQ(json::parse(json::dump(json::Value(fine), json::WriteMode::Compact)).value.as_string(), fine);
}

TF_TEST(text_ignores_the_locale) {
  const TopologyNodeId id(0x123456789abcdef0ull, 0x0fedcba987654321ull);
  NativeIdentity n;
  n.pci_domain = 0x1234; n.pci_bus = 0xab; n.pci_device = 0x1c; n.pci_function = 3;
  const ForeignLocale foreign;
  ASSERT(id.to_hex() == "123456789abcdef00fedcba987654321");
  ASSERT(n.pci_bdf_string() == "1234:ab:1c.3");
  ASSERT(json::dump(json::Value(1234.5), json::WriteMode::Compact) == "1234.5");
  ASSERT(json::parse("1234.5").ok() && json::parse("1234.5").value.as_double() == 1234.5);
}

// ---- Snapshots and their documents -------------------------------------------

TF_TEST(properties_survive_a_round_trip) {
  SnapshotBuilder b;
  TopologyNode n = node("n", NodeType::MACHINE);
  n.properties.emplace("int", PropertyValue(static_cast<int64_t>(5)));
  n.properties.emplace("negative", PropertyValue(static_cast<int64_t>(-5)));
  n.properties.emplace("large", PropertyValue((std::numeric_limits<uint64_t>::max)()));
  n.properties.emplace("tiny", PropertyValue(5e-324));
  n.properties.emplace("none", PropertyValue::make_string_array({}));
  n.properties.emplace("text", PropertyValue("\xF0\x9F\x98\x80"));
  b.add_node(n);
  const auto snap = b.take();
  const auto back = deserialize_snapshot_json(serialize_snapshot_json(*snap));
  ASSERT(compare_snapshots(*snap, *back).events.empty());
  const auto& props = back->node(n.id).properties;
  ASSERT(props.at("int").as_int() == 5);
  ASSERT(props.at("int").as_uint() == 5u);
  ASSERT(!(props.at("negative") == PropertyValue((std::numeric_limits<uint64_t>::max)() - 4)));
}

TF_TEST(import_checks_integer_ranges) {
  const std::string nodes = node_json(kIdA) + "," + node_json(kIdB);
  for (const char* bad : {",\"width\":4294967312", ",\"width\":1.5", ",\"pcie_generation\":-4294967291",
                          ",\"hop_count\":9999999999", ",\"policy_version\":4294967296", ",\"policy_version\":-1",
                          ",\"peer_capability\":-1"})
    ASSERT(import_error(document(nodes, edge_json(bad))) == ErrorCode::MALFORMED_DATA);
  ASSERT(import_error(document(nodes, "", ",\"generation\":-1")) == ErrorCode::MALFORMED_DATA);
  const auto snap = deserialize_snapshot_json(
      document(nodes, edge_json(",\"peer_capability\":18446744073709551615,\"width\":16"), ",\"generation\":18446744073709551615"));
  ASSERT(snap->metadata().generation == (std::numeric_limits<uint64_t>::max)());
  ASSERT(snap->edge(0).peer_capability == (std::numeric_limits<uint64_t>::max)());
  ASSERT(snap->edge(0).width == 16);
}

TF_TEST(import_turns_mixed_arrays_into_null) {
  for (const char* mixed : {"[\"a\",1]", "[1,\"a\"]", "[1.5]", "[{}]", "[[1]]", "[18446744073709551615]"}) {
    const auto snap = deserialize_snapshot_json(document(node_json(kIdA, std::string(",\"properties\":{\"p\":") + mixed + "}")));
    TopologyNodeId id;
    ASSERT(TopologyNodeId::try_from_hex(kIdA, id));
    ASSERT(snap->node(id).properties.at("p").is_null());
  }
}

TF_TEST(import_refuses_another_major_schema) {
  auto with = [](const std::string& schema) {
    return "{\"schema\":" + schema + ",\"format\":\"topology_fabric_snapshot\",\"nodes\":[],\"edges\":[]}";
  };
  ASSERT(import_error(with("\"2.0.0\"")) == ErrorCode::UNSUPPORTED);
  ASSERT(import_error(with("3")) == ErrorCode::UNSUPPORTED);
  ASSERT(import_error(with("\"1.7.0\"")) == ErrorCode::OK);
  ASSERT(import_error(with("\"1.0\"")) == ErrorCode::OK);
}

TF_TEST(import_function_marks_synthetic) {
  const auto snap = import_synthetic_json(document(node_json(kIdA)));
  ASSERT(snap->metadata().synthetic);
  ASSERT(!deserialize_snapshot_json(document(node_json(kIdA)))->metadata().synthetic);
}

TF_TEST(written_snapshots_can_be_read) {
  // More values than any fixed limit of the reader, but within the bounds.
  SnapshotBuilder b;
  TopologyNode n = node("n", NodeType::MACHINE);
  for (int i = 0; i < 66; ++i)
    n.properties.emplace("p" + std::to_string(i), PropertyValue::make_int_array(std::vector<int64_t>(PropertyValue::kMaxVectorItems, 7)));
  b.add_node(std::move(n));
  const auto snap = b.take();
  ASSERT(deserialize_snapshot_json(serialize_snapshot_json(*snap))->node_count() == 1);
}

TF_TEST(bounds_hold_when_a_snapshot_is_built) {
  Bounds small;
  small.max_string_bytes = 200;
  SnapshotBuilder b(small);
  TopologyNode big = node("big", NodeType::MACHINE);
  big.category = std::string(201, 'x');
  ASSERT(!b.add_node(big));
  TopologyNode array = node("array", NodeType::MACHINE);
  array.properties.emplace("p", PropertyValue::make_int_array(std::vector<int64_t>(PropertyValue::kMaxVectorItems + 1, 1)));
  ASSERT(!b.add_node(array));
  ASSERT(b.add_node(node("fits", NodeType::MACHINE)));
  SnapshotMetadata meta;
  for (int i = 0; i < 100; ++i) meta.provider_versions += "\xC3\xB6=1;";   // the bound falls into a character
  meta.warnings.push_back(std::string(500, 'w'));
  b.set_metadata(meta);
  const auto snap = b.take();
  ASSERT(import_error(serialize_snapshot_json(*snap), small) == ErrorCode::OK);

  small.max_snapshot_bytes = 100;
  SnapshotBuilder c(small);
  c.add_node(node("n", NodeType::MACHINE));
  const auto large = c.take();
  ASSERT_THROWS(serialize_snapshot_json(*large));
}

TF_TEST(text_that_grows_when_written_keeps_to_the_bound) {
  // A byte that is no UTF-8 takes three bytes in the document.
  const std::string grows(100, '\xFF');
  Bounds small;
  small.max_string_bytes = 200;
  SnapshotBuilder b(small);
  TopologyNode named = node("n", NodeType::MACHINE), property = node("p", NodeType::MACHINE);
  named.name = grows;
  property.properties.emplace("p", PropertyValue(grows));
  ASSERT(!b.add_node(named));
  ASSERT(!b.add_node(property));
  ASSERT(b.add_node(node("fits", NodeType::MACHINE)));
  SnapshotMetadata meta;
  meta.warnings.push_back(grows);
  b.set_metadata(meta);
  ASSERT(import_error(serialize_snapshot_json(*b.take()), small) == ErrorCode::OK);
}

TF_TEST(validation_survives_a_round_trip) {
  Bounds two;
  two.max_nodes = 2;
  SnapshotBuilder b(two);
  ValidationResult own;
  own.add_error("refused by the caller");
  b.set_validation(own);
  TopologyNode g0 = node("g0", NodeType::ACCELERATOR), g1 = node("g1", NodeType::ACCELERATOR);
  g0.native.cuda_uuid = g1.native.cuda_uuid = "same";
  b.add_node(g0);
  b.add_node(g1);
  ASSERT(!b.add_node(node("dropped", NodeType::MACHINE)));
  const auto snap = b.take();
  const auto back = deserialize_snapshot_json(serialize_snapshot_json(*snap), two);
  ASSERT(snap->validation().errors.size() == 2);
  ASSERT(back->validation().errors == snap->validation().errors);
  ASSERT(back->validation().warnings == snap->validation().warnings);

  // Without an error that validate() finds again, the snapshot is still not valid.
  SnapshotBuilder c;
  c.set_validation(own);
  c.add_node(g0);
  ASSERT(!deserialize_snapshot_json(serialize_snapshot_json(*c.take()))->validation().ok);
}

TF_TEST(accelerator_and_its_memory_are_two_nodes) {
  // Without a PCI address and a UUID both are known by the CUDA ordinal only.
  Contribution c;
  c.nodes.push_back(part("gpu", NodeType::ACCELERATOR, "gpu"));
  c.nodes.push_back(part("gpu:mem", NodeType::ACCELERATOR_MEMORY_DOMAIN, "memory"));
  for (auto& n : c.nodes) n.native.cuda_ordinal = 0;
  c.edges.push_back(edge("gpu", "gpu:mem", EdgeType::CONTAINS));
  const auto mg = merge_contributions({c}, {});
  ASSERT(mg.nodes.size() == 2);
  SnapshotBuilder b;
  for (const auto& [id, n] : mg.nodes) b.add_node(n);
  for (const auto& e : mg.edges) b.add_edge(e);
  ASSERT(b.take()->validation().ok);
}

// ---- Merge and diff -------------------------------------------------------------

TF_TEST(merge_refs_are_local_to_a_provider) {
  // Every provider calls its nodes dev0 and dev1; each edge joins its own.
  std::vector<Contribution> cs;
  for (int p = 0; p < 12; ++p) {
    const std::string name = "p" + std::to_string(p);
    Contribution c;
    c.provider = name;
    c.nodes.push_back(part("dev0", NodeType::MACHINE, name + "-a"));
    c.nodes.push_back(part("dev1", NodeType::ACCELERATOR, name + "-b"));
    c.edges.push_back(edge("dev0", "dev1", EdgeType::CONTAINS));
    cs.push_back(std::move(c));
  }
  const auto mg = merge_contributions(cs, {});
  ASSERT(mg.edges.size() == 12);
  for (const auto& e : mg.edges) {
    const std::string from = mg.nodes.at(e.source).name, to = mg.nodes.at(e.target).name;
    ASSERT(from.substr(0, from.size() - 1) == to.substr(0, to.size() - 1));
  }
}

TF_TEST(merge_combines_reports_of_an_edge) {
  Contribution a, b;
  a.nodes = {part("m", NodeType::MACHINE, "m"), part("g", NodeType::ACCELERATOR, "g")};
  b.nodes = a.nodes;
  a.edges.push_back(edge("m", "g", EdgeType::CONNECTED_TO, EdgeDirection::DIRECTED, 8e9));
  a.edges[0].confidence = Confidence::LOW;
  a.edges[0].latency_ns = 900.0;
  b.edges.push_back(edge("m", "g", EdgeType::CONNECTED_TO, EdgeDirection::DIRECTED, 64e9));
  b.edges[0].width = 16;
  const auto mg = merge_contributions({a, b}, {});
  ASSERT(mg.edges.size() == 1);
  ASSERT(mg.edges[0].bandwidth_bytes_per_sec == 64e9);   // the more certain report
  ASSERT(mg.edges[0].confidence == Confidence::HIGH);
  ASSERT(mg.edges[0].width == 16);
  ASSERT(mg.edges[0].latency_ns == 900.0);               // only the other one knows it
}

TF_TEST(merge_bound_still_takes_known_nodes) {
  Contribution a, b;
  a.nodes = {part("m", NodeType::MACHINE, "m")};
  b.nodes = {part("x", NodeType::ACCELERATOR, "x"), part("m", NodeType::MACHINE, "m")};
  b.nodes[1].properties.emplace("os", PropertyValue("known"));
  Bounds one;
  one.max_nodes = 1;
  const auto mg = merge_contributions({a, b}, one);
  ASSERT(mg.nodes.size() == 1);
  ASSERT(mg.nodes.begin()->second.name == "m");
  ASSERT(mg.nodes.begin()->second.properties.count("os") == 1);
}

TF_TEST(diff_reports_every_change) {
  auto make = [](bool after) {
    SnapshotBuilder b;
    TopologyNode a = node("a", after ? NodeType::ACCELERATOR : NodeType::PCI_DEVICE), m = node("m", NodeType::MACHINE);
    a.name = after ? "GPU" : "PCI device";
    a.native.numa_node = after ? 1u : 0u;
    m.properties.emplace("kept", PropertyValue(1));
    m.properties.emplace("changed", PropertyValue(after ? 3 : 2));
    if (!after) m.properties.emplace("removed", PropertyValue("x"));
    b.add_node(a);
    b.add_node(m);
    TopologyEdge e = link(m, a, EdgeType::CONNECTED_TO);
    e.direction = after ? EdgeDirection::UNDIRECTED : EdgeDirection::DIRECTED;
    if (m.id > a.id) std::swap(e.source, e.target);
    e.peer_capability = after ? 3u : 1u;
    b.add_edge(e);
    return b.take();
  };
  const auto d = compare_snapshots(*make(false), *make(true));
  auto find = [&](const std::string& key) -> const DiffEvent* {
    for (const auto& e : d.events) if (e.key == key) return &e;
    return nullptr;
  };
  ASSERT(find("node.type") && is_material_event(*find("node.type")));
  ASSERT(find("node.name") && find("node.name")->after == "GPU");
  ASSERT(find("changed") && find("changed")->before == "2" && find("changed")->after == "3");
  ASSERT(find("removed") && find("removed")->before == "\"x\"" && find("removed")->after.empty());
  ASSERT(find("edge.link") && find("edge.link")->before != find("edge.link")->after);
  ASSERT(!find("kept"));
  for (const auto& e : d.events) if (e.kind == DiffEventKind::LOCALITY_CHANGED) ASSERT(e.before != e.after);
}

TF_TEST(diff_of_a_snapshot_with_itself_is_empty) {
  // Two links between the same nodes differ from each other, not from themselves.
  SnapshotBuilder b;
  const TopologyNode m = node("m", NodeType::MACHINE), g = node("g", NodeType::ACCELERATOR);
  b.add_node(m);
  b.add_node(g);
  for (double bw : {1e9, 2e9}) { TopologyEdge e = link(m, g, EdgeType::CONNECTED_TO); e.bandwidth_bytes_per_sec = bw; b.add_edge(e); }
  const auto snap = b.take();
  ASSERT(compare_snapshots(*snap, *snap).events.empty());
}

TF_TEST(large_graphs_are_compared_and_ranked_quickly) {
  SnapshotBuilder b;
  const TopologyNode m = node("m", NodeType::MACHINE);
  b.add_node(m);
  for (int i = 0; i < 20000; ++i) {
    const TopologyNode g = node("g" + std::to_string(i), NodeType::ACCELERATOR);
    b.add_node(g);
    b.add_edge(link(m, g, EdgeType::CONTAINS));
  }
  const auto snap = b.take();
  auto t0 = std::chrono::steady_clock::now();
  ASSERT(compare_snapshots(*snap, *snap).events.empty());
  ASSERT(seconds_since(t0) < 5.0);
  t0 = std::chrono::steady_clock::now();
  const std::vector<TopologyNodeId> some = [&] {
    std::vector<TopologyNodeId> v;
    for (int i = 0; i < 400; ++i) v.push_back(derive_node_id("t", "n", "g" + std::to_string(i * 50)));
    return v;
  }();
  ASSERT(rank_candidates(*snap, m.id, some, CostWeights{}).ranked.size() == 400);
  ASSERT(seconds_since(t0) < 3.0);
}

// ---- Queries ----------------------------------------------------------------------

TF_TEST(path_beside_a_missing_parent) {
  // Both devices name a parent that the snapshot does not have.
  const TopologyNode a = node("a", NodeType::PCI_DEVICE), c = node("c", NodeType::PCI_DEVICE);
  const TopologyNode missing = node("missing", NodeType::PCI_BRIDGE);
  SnapshotBuilder b;
  b.add_node(a);
  b.add_node(c);
  b.add_edge(link(missing, a, EdgeType::CONTAINS));
  b.add_edge(link(missing, c, EdgeType::CONTAINS));
  b.add_edge(link(a, c, EdgeType::CONNECTED_TO));
  const auto snap = b.take();
  ASSERT(!snap->validation().ok);
  ASSERT(shortest_path(*snap, a.id, c.id).found);
  ASSERT(rank_candidates(*snap, a.id, NodeType::PCI_DEVICE, 0, CostWeights{}).ranked.size() == 1);
}

TF_TEST(link_without_bandwidth_is_the_bottleneck) {
  const auto snap = build_snapshot({{NodeType::MACHINE, "m", "m"}, {NodeType::PCI_BRIDGE, "b", "b"}, {NodeType::ACCELERATOR, "g", "g"}},
                                   {edge("m", "b", EdgeType::CONTAINS, EdgeDirection::DIRECTED, 5e9),
                                    edge("b", "g", EdgeType::CONTAINS, EdgeDirection::DIRECTED, 0.0)});
  const auto m = id_of(*snap, "m"), g = id_of(*snap, "g");
  ASSERT(shortest_path(*snap, m, g).estimated_bandwidth_bps == 0.0);
  ASSERT(distance_between(*snap, m, g, CostWeights{}).measured_bandwidth_bps == 0.0);
}

TF_TEST(rank_reasons_are_about_the_ranked_path) {
  // The direct link is so slow that the way through x is the cheaper one.
  auto reasons = [](Confidence direct, Confidence detour) {
    auto slow = edge("m", "g", EdgeType::CONNECTED_TO, EdgeDirection::UNDIRECTED, 1e6);
    auto in = edge("m", "x", EdgeType::CONNECTED_TO), out = edge("x", "g", EdgeType::CONNECTED_TO);
    slow.confidence = direct;
    in.confidence = out.confidence = detour;
    const auto snap = build_snapshot({{NodeType::MACHINE, "m", "m"}, {NodeType::PCI_BRIDGE, "x", "x"}, {NodeType::ACCELERATOR, "g", "g"}},
                                     {slow, in, out});
    const auto r = rank_candidates(*snap, id_of(*snap, "m"), NodeType::ACCELERATOR, 0, CostWeights{});
    return r.found ? r.ranked[0].reasons : std::vector<std::string>{"not found"};
  };
  auto uncertain = [](const std::vector<std::string>& r) { return std::count(r.begin(), r.end(), "uncertain_path") == 1; };
  ASSERT(uncertain(reasons(Confidence::HIGH, Confidence::LOW)));
  ASSERT(!uncertain(reasons(Confidence::LOW, Confidence::HIGH)));
}

TF_TEST(root_is_found_through_every_parent) {
  SnapshotBuilder b;
  const TopologyNode other = node("other", NodeType::EXTENSION), m = node("m", NodeType::MACHINE);
  const TopologyNode g = node("g", NodeType::ACCELERATOR);
  for (const auto& n : {other, m, g}) b.add_node(n);
  b.add_edge(link(other, g, EdgeType::CONTAINS));
  b.add_edge(link(m, g, EdgeType::CONTAINS));
  ASSERT(root_ancestor(*b.take(), g.id, NodeType::MACHINE) == m.id);
}

TF_TEST(equal_numbers_on_two_machines_are_not_local) {
  SnapshotBuilder b;
  const TopologyNode m1 = node("m1", NodeType::MACHINE), m2 = node("m2", NodeType::MACHINE);
  TopologyNode t1 = node("t1", NodeType::CPU_THREAD), t2 = node("t2", NodeType::CPU_THREAD);
  for (auto* t : {&t1, &t2}) { t->native.numa_node = 0u; t->native.cpu_package = 0u; t->native.core_id = 0u; }
  for (const auto& n : {m1, m2, t1, t2}) b.add_node(n);
  b.add_edge(link(m1, t1, EdgeType::CONTAINS));
  b.add_edge(link(m2, t2, EdgeType::CONTAINS));
  const auto snap = b.take();
  ASSERT(locality_between(*snap, t1.id, t2.id) == LocalityClass::REMOTE);
  ASSERT(classify_path(*snap, t1.id, t2.id) == PathClass::REMOTE);
}

TF_TEST(path_classes_name_what_they_say) {
  SnapshotBuilder b;
  const TopologyNode m = node("m", NodeType::MACHINE);
  TopologyNode c0 = node("c0", NodeType::CPU_PACKAGE), c1 = node("c1", NodeType::CPU_PACKAGE);
  c0.native.cpu_package = 0u; c0.native.numa_node = 0u;
  c1.native.cpu_package = 1u; c1.native.numa_node = 1u;
  TopologyNode f0 = node("f0", NodeType::PCI_DEVICE), f1 = node("f1", NodeType::PCI_DEVICE);
  for (auto* f : {&f0, &f1}) { f->native.pci_bus = 1; f->native.pci_device = 0; }
  f0.native.pci_function = 0;
  f1.native.pci_function = 1;
  const TopologyNode s = node("s", NodeType::STORAGE_DEVICE), n = node("n", NodeType::NETWORK_INTERFACE);
  for (const auto& x : {m, c0, c1, f0, f1, s, n}) b.add_node(x);
  for (const auto& x : {c0, c1, f0, f1, s, n}) b.add_edge(link(m, x, EdgeType::CONTAINS));
  const auto snap = b.take();
  ASSERT(classify_path(*snap, c0.id, c1.id) == PathClass::CROSS_NUMA);
  ASSERT(classify_path(*snap, f0.id, f1.id) == PathClass::SAME_PCI_DEVICE);
  ASSERT(classify_path(*snap, s.id, n.id) == PathClass::UNKNOWN);   // one machine, so not remote
}

TF_TEST(measured_distance_needs_known_links) {
  auto distance = [](std::optional<double> bw, std::optional<double> lat) {
    const auto snap = build_snapshot({{NodeType::MACHINE, "m", "m"}, {NodeType::ACCELERATOR, "g", "g"}},
                                     {edge("m", "g", EdgeType::CONNECTED_TO, EdgeDirection::UNDIRECTED, bw, lat)});
    return distance_between(*snap, id_of(*snap, "m"), id_of(*snap, "g"), CostWeights{});
  };
  const auto unknown = distance(std::nullopt, std::nullopt);
  ASSERT(unknown.graph_hops == 1);
  ASSERT(!unknown.measured_latency_ns);
  ASSERT(!unknown.measured_bandwidth_bps);
  const auto known = distance(5e9, 70.0);
  ASSERT(known.measured_latency_ns == 70.0);
  ASSERT(known.measured_bandwidth_bps == 5e9);
}

TF_TEST(path_is_as_certain_as_its_edges) {
  const TopologyNode a = node("a", NodeType::MACHINE), c = node("c", NodeType::PCI_BRIDGE), d = node("d", NodeType::ACCELERATOR);
  auto make = [&](Confidence second, const Bounds& bounds) {
    SnapshotBuilder b(bounds);
    for (const auto& n : {a, c, d}) b.add_node(n);
    TopologyEdge e1 = link(a, c, EdgeType::CONTAINS, Confidence::AUTHORITATIVE), e2 = link(c, d, EdgeType::CONTAINS, second);
    e1.provenance.kind = e2.provenance.kind = ProvenanceKind::DISCOVERED;
    b.add_edge(e1);
    b.add_edge(e2);
    return b.take();
  };
  const auto low = lowest_cost_path(*make(Confidence::LOW, {}), a.id, d.id, CostWeights{});
  ASSERT(low.confidence == Confidence::LOW);
  ASSERT(low.provenance == ProvenanceKind::DISCOVERED);
  ASSERT(shortest_path(*make(Confidence::HIGH, {}), a.id, d.id).confidence == Confidence::HIGH);

  Bounds one;
  one.max_path_length = 1;
  const auto bounded = make(Confidence::HIGH, one);
  ASSERT(!lowest_cost_path(*bounded, a.id, d.id, CostWeights{}).found);
  ASSERT(!shortest_path(*bounded, a.id, d.id).found);
  ASSERT(shortest_path(*bounded, a.id, c.id).found);
}

TF_TEST(cost_breakdown_is_the_cost_of_the_path) {
  const auto snap = build_snapshot({{NodeType::MACHINE, "m", "m", 0}, {NodeType::ACCELERATOR, "g", "g", 1}},
                                   {edge("m", "g", EdgeType::CONTAINS)});
  const double nan = std::numeric_limits<double>::quiet_NaN();
  for (int i = 0; i < 4; ++i) {
    CostWeights w;
    if (i == 1) w.policy_penalty = -500.0;
    if (i == 2) w.latency_ns_weight = nan;
    if (i == 3) w.numa_penalty = nan;
    const auto p = lowest_cost_path(*snap, id_of(*snap, "m"), id_of(*snap, "g"), w);
    ASSERT(p.found);
    ASSERT_NEAR(cost_breakdown(*snap, p, w).total, p.total_cost, 1e-6);
  }
}

TF_TEST(explanation_adds_up) {
  const auto snap = build_snapshot({{NodeType::MACHINE, "m", "m"}, {NodeType::ACCELERATOR, "g", "g"}, {NodeType::ACCELERATOR, "alone", "alone"}},
                                   {edge("m", "g", EdgeType::CONTAINS)});
  const auto ex = explain(*snap, id_of(*snap, "m"), id_of(*snap, "g"), CostWeights{});
  double sum = 0.0, total = -1.0;
  for (const auto& f : ex.factors) {
    if (f.name == "total_cost") total = f.weight;
    else if (f.name != "hop_count") sum += f.weight;
  }
  ASSERT_NEAR(sum, total, 1e-6);
  const auto none = explain(*snap, id_of(*snap, "m"), id_of(*snap, "alone"), CostWeights{});
  ASSERT(none.factors.empty());
  ASSERT(none.summary.find("no connected topology path") != std::string::npos);
}

// ---- Runtime --------------------------------------------------------------------------

TF_TEST(runtime_survives_any_exception) {
  TopologyRuntime rt;
  rt.providers().register_provider(std::make_shared<ThrowingProvider>());
  std::shared_ptr<const TopologySnapshot> snap;
  try { snap = rt.discover(); } catch (...) {}
  ASSERT(snap != nullptr);
  if (!snap) return;
  ASSERT(snap->metadata().provider_versions == "broken=2.5");
  ASSERT(snap->metadata().partial_discovery);
  ASSERT(snap->metadata().warnings.size() == 1);
}

TF_TEST(runtime_drops_an_oversized_node_with_its_edges) {
  Bounds small;
  small.max_string_bytes = 200;
  TopologyRuntime rt(small);
  Contribution c;
  c.nodes = {part("m", NodeType::MACHINE, "m"), part("g", NodeType::ACCELERATOR, std::string(201, 'g'))};
  c.edges.push_back(edge("m", "g", EdgeType::CONTAINS));
  rt.providers().register_provider(std::make_shared<FakeProvider>("a", c));
  const auto snap = rt.discover();
  ASSERT(snap->node_count() == 1);
  ASSERT(snap->edge_count() == 0);
  ASSERT(snap->validation().ok);
  ASSERT(!snap->metadata().warnings.empty());
}

TF_TEST(runtime_survives_a_provider_without_a_version) {
  TopologyRuntime rt;
  Contribution c;
  c.nodes = {part("m", NodeType::MACHINE, "m")};
  rt.providers().register_provider(std::make_shared<NoVersionProvider>());
  rt.providers().register_provider(std::make_shared<FakeProvider>("a", c));
  std::shared_ptr<const TopologySnapshot> snap;
  try { snap = rt.discover(); } catch (...) {}
  ASSERT(snap != nullptr);
  if (!snap) return;
  ASSERT(snap->node_count() == 1);
  ASSERT(snap->metadata().provider_versions == "driverless=unknown;a=7.0");
  ASSERT(snap->metadata().partial_discovery);
}

TF_TEST(runtime_drops_what_is_over_a_bound_with_its_edges) {
  // The bridge is over the bound of a property. The device below it goes to the
  // machine, like one whose own edge is over the bound.
  const PropertyValue large(std::string(PropertyValue::kMaxStringBytes + 1, 'x'));
  TopologyRuntime rt;
  Contribution c;
  c.nodes = {part("m", NodeType::MACHINE, "m"), part("b", NodeType::PCI_BRIDGE, "b"),
             part("d", NodeType::PCI_DEVICE, "d"), part("e", NodeType::PCI_DEVICE, "e")};
  c.nodes[1].properties.emplace("p", large);
  c.edges = {edge("m", "b", EdgeType::CONTAINS), edge("b", "d", EdgeType::CONTAINS), edge("m", "e", EdgeType::CONTAINS)};
  c.edges[2].properties.emplace("p", large);
  rt.providers().register_provider(std::make_shared<FakeProvider>("a", c));
  const auto snap = rt.discover();
  ASSERT(snap->validation().ok);
  ASSERT(snap->node_count() == 3);
  ASSERT(!snap->metadata().warnings.empty());
  for (const char* name : {"d", "e"})
    ASSERT(root_ancestor(*snap, id_of(*snap, name), NodeType::MACHINE) == id_of(*snap, "m"));
}

TF_TEST(merge_bound_keeps_refs_local_to_a_provider) {
  // The second provider's own dev0 is beyond the bound. Its edge is dropped and
  // does not go to the dev0 of the first provider.
  Contribution a, b;
  a.nodes = {part("m", NodeType::MACHINE, "m"), part("dev0", NodeType::STORAGE_DEVICE, "disk")};
  b.nodes = {part("dev0", NodeType::NETWORK_INTERFACE, "nic")};
  b.edges.push_back(edge("m", "dev0", EdgeType::CONTAINS));
  Bounds two;
  two.max_nodes = 2;
  const auto mg = merge_contributions({a, b}, two);
  ASSERT(mg.nodes.size() == 2);
  ASSERT(mg.edges.empty());
  ASSERT(merge_contributions({a, b}, {}).edges.size() == 1);
}

TF_TEST(diff_reports_edge_properties) {
  auto make = [](int lanes) {
    const TopologyNode m = node("m", NodeType::MACHINE), g = node("g", NodeType::ACCELERATOR);
    SnapshotBuilder b;
    b.add_node(m);
    b.add_node(g);
    TopologyEdge e = link(m, g, EdgeType::CONNECTED_TO);
    e.properties.emplace("lanes", PropertyValue(lanes));
    b.add_edge(e);
    return b.take();
  };
  const auto four = make(4);
  const auto d = compare_snapshots(*four, *make(2));
  ASSERT(d.material_change);
  ASSERT(d.events.size() == 1 && d.events[0].key == "edge.link" && d.events[0].on_edge);
  ASSERT(compare_snapshots(*four, *deserialize_snapshot_json(serialize_snapshot_json(*four))).events.empty());
}

TF_TEST(runtime_uses_the_first_machine) {
  TopologyRuntime rt;
  Contribution local, others;
  local.nodes = {part("m", NodeType::MACHINE, "local"), part("g", NodeType::ACCELERATOR, "g")};
  for (int i = 0; i < 40; ++i) others.nodes.push_back(part("m" + std::to_string(i), NodeType::MACHINE, "other" + std::to_string(i)));
  rt.providers().register_provider(std::make_shared<FakeProvider>("a", local));
  rt.providers().register_provider(std::make_shared<FakeProvider>("b", others));
  const auto snap = rt.discover();
  ASSERT(snap->metadata().machine_identity == "local");
  ASSERT(root_ancestor(*snap, id_of(*snap, "g"), NodeType::MACHINE) == id_of(*snap, "local"));
}

TF_TEST(runtime_marks_synthetic_nodes) {
  TopologyRuntime rt;
  Contribution c;
  c.nodes = {part("m", NodeType::MACHINE, "m")};
  auto provider = std::make_shared<FakeProvider>("a", c);
  rt.providers().register_provider(provider);
  ASSERT(!rt.discover()->metadata().synthetic);
  c.nodes[0].synthetic = true;
  provider->set(c);
  ASSERT(rt.discover()->metadata().synthetic);
}

template <typename Runtime>
void count_queries(Runtime& rt, const TopologySnapshot& snap, TopologyNodeId id) {
  if constexpr (requires { rt.path(snap, id, id); }) {
    ASSERT(rt.path(snap, id, id).found);
    ASSERT(!rt.rank(snap, id, NodeType::STORAGE_DEVICE).found);
  }
  ASSERT(rt.telemetry().snapshot().path_queries == 1);
  ASSERT(rt.telemetry().snapshot().ranking_queries == 1);
}

TF_TEST(telemetry_counts_once_and_forgets) {
  TopologyRuntime rt;
  Contribution c;
  c.nodes = {part("m", NodeType::MACHINE, "m"), part("g", NodeType::ACCELERATOR, "g")};
  auto provider = std::make_shared<FakeProvider>("a", c, 50);
  rt.providers().register_provider(provider);
  rt.discover();
  auto t = rt.telemetry().snapshot();
  ASSERT(t.provider_total_ms >= 40.0);
  ASSERT(t.provider_total_ms <= t.discovery_total_ms);
  ASSERT(t.nodes_by_type[NodeType::ACCELERATOR] == 1);
  c.nodes.pop_back();
  provider->set(c);
  const auto snap = rt.discover();
  t = rt.telemetry().snapshot();
  ASSERT(t.nodes_by_type[NodeType::ACCELERATOR] == 0);
  ASSERT(t.nodes_by_type[NodeType::MACHINE] == 1);
  count_queries(rt, *snap, id_of(*snap, "m"));
}

// ---- This machine -----------------------------------------------------------------------

#ifdef _WIN32
TF_TEST(windows_pci_devices_have_address_and_parent) {
  const auto snap = tf_test_util::discover_local();
  size_t devices = 0, with_address = 0;
  for (const auto& [id, n] : snap->nodes()) {
    if (n.type != NodeType::PCI_ROOT && n.type != NodeType::PCI_BRIDGE && n.type != NodeType::PCI_DEVICE) continue;
    ++devices;
    if (n.native.has_pci()) ++with_address;
    // Where Windows names a PCI device above this one, so does the snapshot.
    const std::string instance = n.name.substr(4);
    DEVINST dev = 0, up = 0;
    char above[MAX_DEVICE_ID_LEN + 1] = {0};
    if (CM_Locate_DevNodeA(&dev, const_cast<char*>(instance.c_str()), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS ||
        CM_Get_Parent(&up, dev, 0) != CR_SUCCESS || CM_Get_Device_IDA(up, above, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS)
      continue;
    const auto ps = parents(*snap, id, EdgeType::CONTAINS);
    ASSERT(!ps.empty());
    const bool pci_above = _strnicmp(above, "PCI\\", 4) == 0;
    if (!ps.empty()) ASSERT(pci_above == (snap->node(ps.front()).type != NodeType::MACHINE));
  }
  // A device without an address is possible, a machine full of them is not.
  if (devices) ASSERT(with_address * 2 > devices);
}

TF_TEST(windows_accelerator_is_its_pci_device) {
  const auto snap = tf_test_util::discover_local();
  for (const auto& [id, n] : snap->nodes()) {
    if (n.type != NodeType::ACCELERATOR || n.provenance.provider != "cuda" || !n.native.has_pci()) continue;
    ASSERT(n.native.vendor_id == 0x10DE);   // the PCI provider knows it, the CUDA driver does not say
    ASSERT(root_ancestor(*snap, id, NodeType::PCI_ROOT) != kNullNodeId);
    // Coherent only where the processor and the device can use managed memory together.
    const auto it = n.properties.find("cuda.concurrent_managed_access");
    ASSERT(it != n.properties.end());
    if (it != n.properties.end())
      ASSERT(it->second.as_bool() == ((to_uint(n.capabilities) & to_uint(Capability::COHERENT)) != 0));
  }
}
#endif
