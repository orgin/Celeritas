# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.

xen_common_ss = ss.source_set()

if have_xen_pci_passthrough
else
endif

system_ss.add_all(when: ['CONFIG_XEN', xen], if_true: xen_common_ss)
system_ss.add(when: ['CONFIG_XEN', xen], if_false: files('xen_stubs.c'))
