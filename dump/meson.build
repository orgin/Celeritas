# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.
system_ss.add([files('dump.c', 'dump-hmp-cmds.c'), snappy, lzo])
system_ss.add(when: 'CONFIG_WINDUMP', if_false: files('win_dump-stubs.c'))
