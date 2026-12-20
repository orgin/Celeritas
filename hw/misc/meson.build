# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.


# ARM devices


# Mac devices
stub_ss.add(files('mos6522-stub.c'))

# virt devices

# RISC-V devices


# Celeritas socket device
# the host's DNS servers come from iphlpapi (GetNetworkParams) on Windows
celeritas_net_deps = []
if host_os == 'windows'
  celeritas_net_deps += cc.find_library('iphlpapi', required: true)
endif
system_ss.add(when: 'CONFIG_CELERITAS_NET', if_true: [files('celeritas_net.c'), celeritas_net_deps])
system_ss.add(when: 'CONFIG_CELERITAS_FS', if_true: files('celeritas_fs.c', 'celeritas_ffs.c'))
system_ss.add(when: 'CONFIG_CELERITAS_ACCEL', if_true: [files('celeritas_accel.c', 'celeritas_2d.c', 'celeritas_clip.c', 'celeritas_crypto.c', 'celeritas_image.c', 'celeritas_xad.c'), zlib])
# host crypto (celeritas-accel version 3) needs the host's libcrypto; without
# it the device works as before and reports no crypto
celeritas_libcrypto = dependency('libcrypto', required: false, method: 'pkg-config')
if celeritas_libcrypto.found()
  system_ss.add(when: 'CONFIG_CELERITAS_ACCEL', if_true: declare_dependency(dependencies: celeritas_libcrypto,
                compile_args: '-DCELERITAS_HAVE_LIBCRYPTO'))
endif

# host datatypes (celeritas-accel version 6) need the host's libjpeg and
# libpng; without them the device reports no image decoding
celeritas_libjpeg = dependency('libjpeg', required: false, method: 'pkg-config')
celeritas_libpng = dependency('libpng', required: false, method: 'pkg-config')
if celeritas_libjpeg.found() and celeritas_libpng.found()
  system_ss.add(when: 'CONFIG_CELERITAS_ACCEL', if_true: declare_dependency(
                dependencies: [celeritas_libjpeg, celeritas_libpng],
                compile_args: ['-DCELERITAS_HAVE_LIBJPEG', '-DCELERITAS_HAVE_LIBPNG']))
endif

# what configure found, in its summary: a missing library only switches a
# feature off, so say so (Homebrew's openssl@3 and jpeg-turbo are keg-only)
if config_all_devices.has_key('CONFIG_CELERITAS_ACCEL')
  summary({'host crypto (libcrypto)': celeritas_libcrypto.found(),
           'host image decoding (libjpeg, libpng)': celeritas_libjpeg.found() and celeritas_libpng.found()},
          section: 'Celeritas', bool_yn: true)
endif

# ivshmem devices
system_ss.add(when: 'CONFIG_IVSHMEM_FLAT_DEVICE', if_true: files('ivshmem-flat.c'))










if igvm.found()
endif


# HPPA devices


# Qualcomm Hexagon DSP subsystems
