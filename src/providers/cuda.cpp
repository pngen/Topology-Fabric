#include "topology_fabric/provider.hpp"
#include "topology_fabric/provenance.hpp"
#include <map>
#include <string>
#include <utility>
#include <vector>
#include <cstdint>
#include <cstdio>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace topology_fabric {
namespace {

// CUDA driver-API attribute ids (ABI-stable constants of cuda.h).
enum CudaAttr {
  kCanMapHostMemory = 19,
  kConcurrentKernels = 31,
  kPciBusId = 33,
  kPciDeviceId = 34,
  kAsyncEngineCount = 40,
  kUnifiedAddressing = 41,
  kPciDomainId = 50,
  kComputeCapabilityMajor = 75,
  kComputeCapabilityMinor = 76,
  kManagedMemory = 83,
  kPageableMemoryAccess = 88,
  kConcurrentManagedAccess = 89,
};

#ifdef _WIN32
struct CuUuid { unsigned char x[16]; };
typedef int CUdevice;
typedef int CUresult;
#define TF_OK 0

// Dynamically loads nvcuda.dll and resolves only the functions we need.
class CudaDriver {
 public:
  CudaDriver() {
    // The driver is a part of the system. Nothing else by its name is loaded.
    HMODULE h = LoadLibraryExW(L"nvcuda.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h) return;
    hm_ = h;
    loaded_ = true;
    cuInit = (CuInitFn)resolve("cuInit");
    cuDeviceGetCount = (CntFn)resolve("cuDeviceGetCount");
    cuDeviceGet = (DevFn)resolve("cuDeviceGet");
    cuDeviceGetName = (NameFn)resolve("cuDeviceGetName");
    cuDeviceGetAttribute = (AttrFn)resolve("cuDeviceGetAttribute");
    // The unsuffixed export is the legacy call that reports a 32-bit byte
    // count; the 64-bit one is cuDeviceTotalMem_v2. The legacy call is kept
    // for drivers that only have that.
    cuDeviceTotalMem = (MemFn)resolve("cuDeviceTotalMem_v2");
    if (!cuDeviceTotalMem) cuDeviceTotalMem32 = (Mem32Fn)resolve("cuDeviceTotalMem");
    cuDeviceCanAccessPeer = (PeerFn)resolve("cuDeviceCanAccessPeer");
    cuDeviceGetUuid = (UuidFn)resolve("cuDeviceGetUuid");
    // Initialize the driver.
    if (cuInit && cuInit(0) != TF_OK) { initialized_ = false; }
    else if (cuInit) { initialized_ = true; }
  }
  ~CudaDriver() { if (hm_) FreeLibrary(hm_); }

  bool ok() const { return loaded_ && initialized_ && cuDeviceGetCount && cuDeviceGet; }

  typedef CUresult (*CuInitFn)(unsigned int);
  typedef CUresult (*CntFn)(int*);
  typedef CUresult (*DevFn)(CUdevice*, int);
  typedef CUresult (*NameFn)(char*, int, CUdevice);
  typedef CUresult (*AttrFn)(int*, int, CUdevice);
  typedef CUresult (*MemFn)(size_t*, CUdevice);
  typedef CUresult (*Mem32Fn)(unsigned int*, CUdevice);
  typedef CUresult (*PeerFn)(int*, CUdevice, CUdevice);
  typedef CUresult (*UuidFn)(CuUuid*, CUdevice);

  CuInitFn cuInit = nullptr;
  CntFn cuDeviceGetCount = nullptr;
  DevFn cuDeviceGet = nullptr;
  NameFn cuDeviceGetName = nullptr;
  AttrFn cuDeviceGetAttribute = nullptr;
  MemFn cuDeviceTotalMem = nullptr;
  Mem32Fn cuDeviceTotalMem32 = nullptr;
  PeerFn cuDeviceCanAccessPeer = nullptr;
  UuidFn cuDeviceGetUuid = nullptr;

 private:
  HMODULE hm_ = nullptr;
  bool loaded_ = false;
  bool initialized_ = false;
  void* resolve(const char* name) { return (void*)GetProcAddress(hm_, name); }
};

bool get_attr(const CudaDriver& d, CUdevice dev, int attrib, int& out) {
  if (!d.cuDeviceGetAttribute) return false;
  return d.cuDeviceGetAttribute(&out, attrib, dev) == TF_OK;
}

class CudaProvider : public TopologyProvider {
 public:
  std::string name() const override { return "cuda"; }
  std::string version() const override { return "1.0.0"; }
  Contribution discover(const DiscoveryContext&) override {
    Contribution c;
    c.provider = name(); c.version = version();
    CudaDriver d;
    if (!d.ok()) {
      c.warnings.push_back("CUDA driver API (nvcuda.dll) not available; CUDA discovery skipped");
      c.partial = true; c.success = false;
      mark_available(false);
      return c;
    }
    mark_available(true);
    int count = 0;
    if (d.cuDeviceGetCount(&count) != TF_OK || count <= 0) {
      c.warnings.push_back("no CUDA devices reported");
      c.partial = true; c.success = true;
      return c;
    }
    auto prov = Provenance::discovered("cuda", "cuDeviceGetCount/cuDeviceGetAttribute", Confidence::AUTHORITATIVE, "driver");
    auto infer = Provenance::inferred("cuda", "cuDeviceGetAttribute", Confidence::MEDIUM, "accelerator memory domain");

    // Peer capability matrix (shape count x count). Observational by default.
    std::map<std::pair<int, int>, bool> peer;
    if (d.cuDeviceCanAccessPeer) {
      for (int i = 0; i < count; ++i) {
        CUdevice a = 0; if (d.cuDeviceGet(&a, i) != TF_OK) continue;
        for (int j = 0; j < count; ++j) {
          CUdevice b = 0; if (d.cuDeviceGet(&b, j) != TF_OK) continue;
          int acc = 0;
          if (d.cuDeviceCanAccessPeer(&acc, a, b) == TF_OK) peer[{i, j}] = (acc != 0);
        }
      }
    }

    std::vector<std::string> devRefs(static_cast<size_t>(count));   // by ordinal; empty for a device without a node
    for (int ord = 0; ord < count; ++ord) {
      CUdevice dev = 0;
      if (d.cuDeviceGet(&dev, ord) != TF_OK) {
        c.warnings.push_back("CUDA device " + std::to_string(ord) + " cannot be opened");
        c.partial = true;
        continue;
      }
      char name[256] = {0};
      if (d.cuDeviceGetName && d.cuDeviceGetName(name, sizeof(name) - 1, dev) != TF_OK) name[0] = 0;
      const std::string devName = name[0] ? std::string(name) : "CUDA device " + std::to_string(ord);
      CuUuid uuid{};
      bool haveUuid = d.cuDeviceGetUuid && d.cuDeviceGetUuid(&uuid, dev) == TF_OK;

      int pciBus = 0, pciDev = 0, pciDom = 0;
      // The PCI address is only claimed when the driver reported one. A default
      // of 0000:00:00.0 would merge the device with whatever sits there.
      const bool havePci = get_attr(d, dev, kPciBusId, pciBus) && get_attr(d, dev, kPciDeviceId, pciDev) &&
                           pciBus >= 0 && pciBus <= 0xFF && pciDev >= 0 && pciDev <= 0x1F;
      const bool havePciDomain = get_attr(d, dev, kPciDomainId, pciDom) && pciDom >= 0 && pciDom <= 0xFFFF;
      // The legacy call reports 32 bits, which 4 GiB and more do not fit into.
      size_t memBytes = 0;
      if (d.cuDeviceTotalMem) { if (d.cuDeviceTotalMem(&memBytes, dev) != TF_OK) memBytes = 0; }
      else if (d.cuDeviceTotalMem32) { unsigned int m32 = 0; if (d.cuDeviceTotalMem32(&m32, dev) == TF_OK) memBytes = m32; }
      const bool memSane = memBytes != 0 && d.cuDeviceTotalMem;

      std::string uuidStr;
      if (haveUuid) {
        char h[33]; for (int i = 0; i < 16; ++i) std::snprintf(h + 2 * i, 3, "%02x", uuid.x[i]);
        h[32] = '\0'; uuidStr = h;
      }
      std::string ref = haveUuid ? ("cuda:uuid:" + uuidStr) : ("cuda:ord:" + std::to_string(ord));

      ContributedNode n;
      n.ref = ref;
      devRefs[static_cast<size_t>(ord)] = ref;
      n.type = NodeType::ACCELERATOR;
      n.name = devName;
      n.native.name = devName;
      n.native.cuda_ordinal = static_cast<uint32_t>(ord);
      n.native.cuda_uuid = uuidStr;
      if (havePci) {
        if (havePciDomain) n.native.pci_domain = static_cast<uint16_t>(pciDom);
        n.native.pci_bus = static_cast<uint16_t>(pciBus);
        n.native.pci_device = static_cast<uint16_t>(pciDev);
        n.native.pci_function = uint16_t{0};
      }
      n.provenance = prov;
      Capability caps = Capability::DEVICE_ADDRESSABLE | Capability::DMA_CAPABLE;
      // An attribute the driver does not report is left out, not reported as 0.
      auto number = [&](const char* key, int attribute) {
        int v = 0;
        if (get_attr(d, dev, attribute, v)) n.properties.emplace(key, PropertyValue(static_cast<int64_t>(v)));
      };
      auto flag = [&](const char* key, int attribute, Capability implied) {
        int v = 0;
        if (!get_attr(d, dev, attribute, v)) return;
        n.properties.emplace(key, PropertyValue(v != 0));
        if (v != 0) caps = caps | implied;
      };
      number("cuda.compute_capability_major", kComputeCapabilityMajor);
      number("cuda.compute_capability_minor", kComputeCapabilityMinor);
      number("cuda.async_engine_count", kAsyncEngineCount);
      flag("cuda.unified_addressing", kUnifiedAddressing, Capability::CPU_ADDRESSABLE);
      flag("cuda.can_map_host_memory", kCanMapHostMemory, Capability::STAGED_TRANSFER | Capability::DIRECT_TRANSFER);
      flag("cuda.managed_memory", kManagedMemory, Capability::SHARED_MEMORY);
      // Managed memory alone is not coherent: where the processor and the
      // device cannot use it at the same time, the driver moves the pages.
      flag("cuda.concurrent_managed_access", kConcurrentManagedAccess, Capability::COHERENT);
      flag("cuda.concurrent_kernels", kConcurrentKernels, Capability::NONE);
      flag("cuda.pageable_memory_access", kPageableMemoryAccess, Capability::NONE);
      bool anyPeer = false;
      for (int j = 0; j < count; ++j) if (peer[{ord, j}]) anyPeer = true;
      if (anyPeer) caps = caps | Capability::PEER_ACCESS;
      n.capabilities = caps;
      n.properties.emplace("cuda.ordinal", PropertyValue(static_cast<int64_t>(ord)));
      if (memSane) { n.properties.emplace("cuda.total_memory", PropertyValue(static_cast<uint64_t>(memBytes))); }
      else { n.properties.emplace("cuda.total_memory_reported", PropertyValue(static_cast<uint64_t>(memBytes))); n.properties.emplace("cuda.total_memory_unreliable", PropertyValue(true)); }
      if (haveUuid) n.properties.emplace("cuda.uuid", PropertyValue(uuidStr));
      c.nodes.push_back(std::move(n));

      // Accelerator memory (VRAM) domain.
      std::string memRef = ref + ":mem";
      ContributedNode m;
      m.ref = memRef;
      m.type = NodeType::ACCELERATOR_MEMORY_DOMAIN;
      m.name = devName + " VRAM";
      m.native.cuda_ordinal = static_cast<uint32_t>(ord);
      m.provenance = infer;
      m.capabilities = Capability::DEVICE_ADDRESSABLE;
      if (memSane) m.properties.emplace("cuda.total_memory", PropertyValue(static_cast<uint64_t>(memBytes)));
      c.nodes.push_back(std::move(m));
      ContributedEdge e;
      e.from_ref = ref; e.to_ref = memRef; e.type = EdgeType::CONTAINS;
      e.direction = EdgeDirection::DIRECTED;
      e.provenance = prov; e.confidence = Confidence::AUTHORITATIVE;
      c.edges.push_back(std::move(e));
    }

    // Peer edges (undirected) when a peer pair is accessible.
    for (int i = 0; i < count; ++i) {
      for (int j = i + 1; j < count; ++j) {
        if (peer[{i, j}] && !devRefs[static_cast<size_t>(i)].empty() && !devRefs[static_cast<size_t>(j)].empty()) {
          ContributedEdge e;
          e.from_ref = devRefs[static_cast<size_t>(i)];
          e.to_ref = devRefs[static_cast<size_t>(j)];
          e.type = EdgeType::PEER_TO;
          e.direction = EdgeDirection::UNDIRECTED;
          e.provenance = Provenance::discovered("cuda", "cuDeviceCanAccessPeer", Confidence::AUTHORITATIVE, "driver");
          e.confidence = Confidence::AUTHORITATIVE;
          e.peer_capability = 1;
          c.edges.push_back(std::move(e));
        }
      }
    }
    c.success = true;
    return c;
  }
};

#else

class CudaProvider : public TopologyProvider {
 public:
  std::string name() const override { return "cuda"; }
  std::string version() const override { return "1.0.0"; }
  Contribution discover(const DiscoveryContext&) override {
    Contribution c; c.provider = name(); c.version = version();
    c.warnings.push_back("CUDA provider only supported on Windows");
    c.partial = true; c.success = false; return c;
  }
};

#endif

}  // namespace

std::shared_ptr<TopologyProvider> create_cuda_provider() {
  return std::make_shared<CudaProvider>();
}

}  // namespace topology_fabric