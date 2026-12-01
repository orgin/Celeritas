# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.

# ARM devices


# Mac devices

# virt devices

# RISC-V devices


# Celeritas socket device
system_ss.add(when: 'CONFIG_CELERITAS_NET', if_true: files('celeritas_net.c'))
system_ss.add(when: 'CONFIG_CELERITAS_ACCEL', if_true: files('celeritas_accel.c', 'celeritas_2d.c'))

# ivshmem devices
system_ss.add(when: 'CONFIG_IVSHMEM_FLAT_DEVICE', if_true: files('ivshmem-flat.c'))












# HPPA devices
system_ss.add(when: 'CONFIG_CELERITAS_FS', if_true: files('celeritas_fs.c', 'celeritas_ffs.c'))
