# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.
smbios_ss = ss.source_set()
stub_ss.add(files('smbios_type_38-stub.c'))

stub_ss.add(files('smbios_legacy_stub.c'))

system_ss.add_all(when: 'CONFIG_SMBIOS', if_true: smbios_ss)
stub_ss.add(files('smbios-stub.c'))
