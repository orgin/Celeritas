# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-12-20); see TRIM.log.
# SPDX-License-Identifier: GPL-2.0-or-later

vfio_ss = ss.source_set()
vfio_ss.add(when: 'CONFIG_KVM', if_true: files('kvm-helpers.c'))
stub_ss.add(files('kvm-stubs.c'))
stub_ss.add(files('igd-stubs.c'))

system_ss.add_all(when: 'CONFIG_VFIO', if_true: vfio_ss)

stub_ss.add(files('iommufd-stubs.c'))
