# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.
acpi_ss = ss.source_set()
acpi_ss.add(files(
  'aml-build.c',
  'bios-linker-loader.c',
  'core.c',
  'utils.c',
))
stub_ss.add(files('acpi-cpu-hotplug-stub.c'))
stub_ss.add(files('acpi-mem-hotplug-stub.c'))
stub_ss.add(files('acpi-nvdimm-stub.c'))
stub_ss.add(files('cxl-stub.c'))
stub_ss.add(files('ghes-stub.c'))
stub_ss.add(files('acpi-pci-hotplug-stub.c'))
stub_ss.add(files('ipmi-stub.c'))
stub_ss.add(files('acpi-x86-stub.c'))
if have_tpm
  acpi_ss.add(files('tpm.c'))
endif
stub_ss.add(files('acpi-stub.c', 'aml-build-stub.c', 'ghes-stub.c'))
stub_ss.add(files('pci-bridge-stub.c'))
system_ss.add_all(when: 'CONFIG_ACPI', if_true: acpi_ss)
stub_ss.add(files('ghes_cper_stub.c'))
system_ss.add(files('acpi-qmp-cmds.c', 'acpi_interface.c'))
