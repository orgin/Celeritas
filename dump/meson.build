# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-12-20); see TRIM.log.
system_ss.add([files('dump.c'), snappy, lzo])
if have_hmp
  system_ss.add(files('dump-hmp-cmds.c'))
endif
system_ss.add(when: 'CONFIG_WINDUMP', if_false: files('win_dump-stubs.c'))
