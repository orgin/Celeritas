# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-12-20); see TRIM.log.
common_ss.add(when: capstone, if_true: [files('capstone.c'), capstone])
common_ss.add(when: 'CONFIG_TCG', if_true: files(
    'disas-host.c',
    'disas-target.c',
    'objdump.c'
))
common_ss.add(files('disas-common.c'))
if have_hmp
  system_ss.add(files('disas-mon.c'))
endif
specific_ss.add(capstone)
