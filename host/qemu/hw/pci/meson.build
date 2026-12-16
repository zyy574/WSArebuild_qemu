pci_ss = ss.source_set()
pci_ss.add(files(
  'msi.c',
  'msix.c',
  'pci.c',
  'pci_bridge.c',
  'pci_host.c',
  'pci-qmp-cmds.c',
  'pcie_sriov.c',
  'shpc.c',
  'slotid_cap.c'
))
if have_hmp
  pci_ss.add(files('pci-hmp-cmds.c'))
endif
# The functions in these modules can be used by devices too.  Since we
# allow plugging PCIe devices into PCI buses, include them even if
# CONFIG_PCI_EXPRESS=n.
pci_ss.add(files('pcie.c', 'pcie_aer.c'))
pci_ss.add(files('pcie_doe.c'))
system_ss.add(when: 'CONFIG_PCI_EXPRESS', if_true: files('pcie_port.c', 'pcie_host.c'))
system_ss.add_all(when: 'CONFIG_PCI', if_true: pci_ss)

stub_ss.add(files('pci-stub.c'))
# P0 local: calls qemu_get_address_space_device_control_ops() from
# p0_address_space_glue.cpp. ARM64 port (M3): enabled on aarch64 with the
# arm64 aemu/gfxstream builds (see hw/misc P0 block).
if host_machine.cpu_family() in ['x86_64', 'aarch64']
  system_ss.add(files('goldfish_address_space.c'))
endif
