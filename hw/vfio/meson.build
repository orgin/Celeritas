# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.
# SPDX-License-Identifier: GPL-2.0-or-later

vfio_ss = ss.source_set()

specific_ss.add_all(when: 'CONFIG_VFIO', if_true: vfio_ss)

system_ss.add(when: 'CONFIG_IOMMUFD', if_false: files('iommufd-stubs.c'))
