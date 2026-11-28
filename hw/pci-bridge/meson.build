# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.
pci_ss = ss.source_set()
pci_ss.add(when: 'CONFIG_PXB', if_true: files(),
                               if_false: files('pci_expander_bridge_stubs.c'))

# Sun4u

system_ss.add_all(when: 'CONFIG_PCI', if_true: pci_ss)
