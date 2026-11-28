# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.
common_ss.add(files('accel-common.c'))
specific_ss.add(files('accel-target.c'))
system_ss.add(files('accel-system.c', 'accel-blocker.c', 'accel-qmp.c', 'accel-irq.c'))

subdir('tcg')
if have_system
  subdir('qtest')
  subdir('stubs')
endif

# qtest
system_ss.add(files('dummy-cpus.c'))
