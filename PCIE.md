# PCIe Hierarchy Discovery

This document describes how Topology Fabric discovers the PCIe hierarchy on Windows, implemented
in src/providers/pci.cpp using the Configuration Manager (cfgmgr32) and DEVPKEY device properties.

## Device enumeration

The provider enumerates present PCI devices:

1. CM_Get_Device_ID_List_SizeW(nullptr, CM_GETIDLIST_FILTER_PRESENT) gives the buffer size for
   the present-device ID list.
2. CM_Get_Device_ID_ListW(nullptr, ids, size, CM_GETIDLIST_FILTER_PRESENT) fills the list.
3. The provider iterates the double-null-terminated list, keeping only device instance IDs that
   begin with "PCI\".
4. For each such ID it calls CM_Locate_DevNodeW (CM_LOCATE_DEVNODE_NORMAL) to get the DEVINST,
   parses vendor/device/subsystem ids (VEN_/DEV_/SUBSYS_ hex in the instance ID), and calls
   CM_Get_Parent to find the parent DEVINST. The parent's instance ID (via CM_Get_Device_IDW)
   is recorded as parentOf[id].

The list can grow between the two calls, so the provider asks again when the buffer turns out too
small. If the list cannot be read, it records a warning with the CONFIGRET value and marks the
contribution partial.

## Classification into root / bridge / endpoint

For each PCI device the provider decides its role:

- PCI_ROOT: a PCI entity that itself has PCI children but whose parent is not a PCI device
  (isParentNode && !hasPciParent).
- PCI_BRIDGE: a PCI entity that is under a PCI device AND has PCI children.
- PCI_DEVICE: a leaf PCI function with no PCI children.

Each node is contributed as ref "pci:<instance-id>", named "PCI <instance-id>", with
native.vendor_id / device_id / subsystem_id / subsystem_vendor_id set where parsed, and capabilities PCI_CONNECTED | DMA_CAPABLE. Provenance is "windows.pci" /
"CM_Get_Device_ID_List/CM_Get_Parent" at Confidence::HIGH.

## PCI address

The bus driver reports the address of a device as two numbers, which the provider reads with
CM_Get_DevNode_PropertyW:

- DEVPKEY_Device_BusNumber: the bus in the low eight bits, and above them the PCI segment, which
  becomes native.pci_domain.
- DEVPKEY_Device_Address: the device in the high and the function in the low 16 bits.

The location text (DEVPKEY_Device_LocationInfo) carries the same address in the language of the
system, so it is not used. A device without these properties, or with values outside the PCI
ranges, has no address: the fields stay unset, NativeIdentity::pci_bdf_string() returns "unknown",
and canonical_key() falls through to the next-best identity. The same holds for devices behind
virtual buses that claim one address twice.

The address is what unifies a device that two providers know. The CUDA provider reports the same
address for a GPU, so the GPU and its PCI device are one node, below its PCI bridge, with the
vendor and device ids of the one and the capabilities of the other.

## Edges

For each PCI device the provider adds a CONTAINS edge:

- if the parent is also a PCI device in the list, parent -> child ("pci:<parent>" ->
  "pci:<child>");
- otherwise, machine -> device ("machine:<name>" -> "pci:<device>").

The machine name is the one the host provider uses (GetComputerNameExW). The same
provenance/confidence as the nodes is used. The provider sets partial=true even on success because
it does not read link width and speed, and a device may have no address.

## What is not yet discovered

The PCI provider does not read PCIe link width/generation from the Configuration Manager; it only
classifies the hierarchy and the vendor/device/subsystem IDs. Consequently the cost model relies
on conservative class-based defaults for link bandwidth/latency (see COST_MODEL.md); the link
facts ("width", "pcie_generation") on edges are left unset unless a later provider supplies them.
This is documented as a limitation: nominal link speed/width are default estimates, not measured.

## Non-Windows behavior

On non-Windows builds the provider returns partial=true, success=false with the warning
"pci provider only implemented on Windows".
