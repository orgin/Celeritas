# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-12-20); see TRIM.log.
i386_ss = ss.source_set()

if have_hmp
  stub_ss.add(files('sgx-hmp-stub.c'))
endif


subdir('kvm')


hw_arch += {'i386': i386_ss}
