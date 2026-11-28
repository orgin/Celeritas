# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.
system_ss.add(files('hardware-info.c', 'ovmf-log.c'))

uefi_vars_ss = ss.source_set()
if (config_all_devices.has_key('CONFIG_UEFI_VARS'))
endif

modules += { 'hw-uefi' : {
    'vars'     : uefi_vars_ss,
}}
