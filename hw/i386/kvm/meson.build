# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.
i386_kvm_ss = ss.source_set()

i386_ss.add_all(when: 'CONFIG_KVM', if_true: i386_kvm_ss)

stub_ss.add(files(
  'xen-stubs.c',
))
