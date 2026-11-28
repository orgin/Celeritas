# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.
system_ss.add(files('model.c'))
system_ss.add(when: 'CONFIG_ES1370', if_true: files('es1370.c'))
system_ss.add(when: 'CONFIG_PCSPK', if_true: files('pcspk.c'))
system_ss.add(when: 'CONFIG_VT82C686', if_true: files('via-ac97.c'))
