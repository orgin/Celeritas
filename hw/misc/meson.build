# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.

# ARM devices


# Mac devices

# virt devices

# RISC-V devices


# Celeritas socket device
system_ss.add(when: 'CONFIG_CELERITAS_NET', if_true: files('celeritas_net.c'))
system_ss.add(when: 'CONFIG_CELERITAS_ACCEL', if_true: files('celeritas_accel.c', 'celeritas_2d.c', 'celeritas_crypto.c'))
# host crypto (celeritas-accel version 3) needs the host's libcrypto; without
# it the device works as before and reports no crypto
celeritas_libcrypto = dependency('libcrypto', required: false, method: 'pkg-config')
if celeritas_libcrypto.found()
  system_ss.add(when: 'CONFIG_CELERITAS_ACCEL', if_true: declare_dependency(dependencies: celeritas_libcrypto,
                compile_args: '-DCELERITAS_HAVE_LIBCRYPTO'))
endif

# ivshmem devices
system_ss.add(when: 'CONFIG_IVSHMEM_FLAT_DEVICE', if_true: files('ivshmem-flat.c'))












# HPPA devices
system_ss.add(when: 'CONFIG_CELERITAS_FS', if_true: files('celeritas_fs.c', 'celeritas_ffs.c'))
