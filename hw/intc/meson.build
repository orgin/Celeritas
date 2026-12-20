# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-12-20); see TRIM.log.
system_ss.add(files('intc.c'))
system_ss.add(when: 'CONFIG_I8259', if_true: files('i8259_common.c', 'i8259.c'))
system_ss.add(when: 'CONFIG_IOAPIC', if_true: files(), if_false: files('ioapic-stub.c'))

if config_all_devices.has_key('CONFIG_APIC') or \
   config_all_devices.has_key('CONFIG_I8259') or \
   config_all_devices.has_key('CONFIG_MC146818RTC')
    system_ss.add(files('kvm_irqcount.c'))
endif

specific_ss.add(when: 'CONFIG_PPC_UIC', if_true: files('ppc-uic.c'))

