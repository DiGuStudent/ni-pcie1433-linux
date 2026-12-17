#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Bind NI PCIe-1433 (PCI 1093:c4c4, subsystem 1093:74b6) to vfio-pci for
# Linux userspace DMA access.
#
# Usage: sudo ./scripts/bind_vfio.sh

set -euo pipefail

if [[ $EUID -ne 0 ]]; then
    echo "Please run as root: sudo $0" >&2
    exit 1
fi

modprobe vfio-pci

# Keep the PCIe interface in D0 across VFIO sessions when supported
if [[ -w /sys/module/vfio_pci/parameters/disable_idle_d3 ]]; then
    echo 1 > /sys/module/vfio_pci/parameters/disable_idle_d3 || true
fi

BDF=""
for d in /sys/bus/pci/devices/*; do
    [[ -f "$d/vendor" ]] || continue
    ven=$(cat "$d/vendor")
    dev=$(cat "$d/device")
    sven=$(cat "$d/subsystem_vendor")
    sdev=$(cat "$d/subsystem_device")
    if [[ "$ven" == "0x1093" && "$dev" == "0xc4c4" && "$sven" == "0x1093" && "$sdev" == "0x74b6" ]]; then
        BDF=$(basename "$d")
        break
    fi
done

if [[ -z "$BDF" ]]; then
    echo "NI PCIe-1433 (1093:c4c4 subsys 1093:74b6) not found on PCIe bus!" >&2
    exit 1
fi

if [[ ! -L "/sys/bus/pci/devices/$BDF/iommu_group" ]]; then
    echo "No IOMMU group found for $BDF. Enable intel_iommu=on or amd_iommu=on in kernel parameters." >&2
    exit 1
fi

IOMMU_GROUP=$(basename "$(readlink -f "/sys/bus/pci/devices/$BDF/iommu_group")")
echo "Found NI PCIe-1433 at $BDF (IOMMU group $IOMMU_GROUP)"

# Register PCI ID with vfio-pci so re-enumeration stays bound cleanly
echo "1093 c4c4 1093 74b6" > /sys/bus/pci/drivers/vfio-pci/new_id 2>/dev/null || true

# Disable Secondary Bus Reset on hotplug/Thunderbolt slots so VFIO close never triggers pciehp Link Down/Up
if [[ -w "/sys/bus/pci/devices/$BDF/reset_method" ]]; then
    echo "" > "/sys/bus/pci/devices/$BDF/reset_method" || true
    echo "Disabled PCIe bus reset_method on $BDF (prevents hotplug Link Down/Up)"
fi

# Unbind existing driver if not already vfio-pci
CUR_DRV=""
if [[ -L "/sys/bus/pci/devices/$BDF/driver" ]]; then
    CUR_DRV=$(basename "$(readlink -f "/sys/bus/pci/devices/$BDF/driver")")
fi

if [[ "$CUR_DRV" != "vfio-pci" ]]; then
    if [[ -n "$CUR_DRV" ]]; then
        echo "$BDF" > "/sys/bus/pci/devices/$BDF/driver/unbind"
    fi
    echo "vfio-pci" > "/sys/bus/pci/devices/$BDF/driver_override"
    echo "$BDF" > /sys/bus/pci/drivers/vfio-pci/bind
fi

# Grant userspace rw access to the VFIO group and container
chmod 0666 "/dev/vfio/$IOMMU_GROUP"
chmod 0666 /dev/vfio/vfio

echo "Bound $BDF to vfio-pci and granted rw access to /dev/vfio/$IOMMU_GROUP"
ls -l "/dev/vfio/$IOMMU_GROUP" "/sys/bus/pci/devices/$BDF/driver"
