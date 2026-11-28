# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.
system_ss.add(files('fw_cfg-interface.c'))
system_ss.add(files('fw_cfg.c'))

system_ss.add(when: 'CONFIG_ACPI', if_true: files('fw_cfg-acpi.c'))

