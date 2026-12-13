# Celeritas host tests: `meson test -C build --suite celeritas` (they are
# built only for the tests, not by a plain build). None needs a guest.

celeritas_inc = include_directories('../include')
celeritas_tests = {
  'c2dtest': [files('celeritas-2d/c2dtest.c', '../hw/misc/celeritas_2d.c'), [], []],
  'tbtest': [files('celeritas-timebase/tbtest.c'), [], []],
  'ffserror': [files('celeritas-ffs/ffserror.c', '../hw/misc/celeritas_ffs.c'), [], []],
  'xadbudget': [files('celeritas-xad/xadbudget.c', '../hw/misc/celeritas_xad.c'), [zlib],
                ['-DCXA_STANDALONE']],
}
if celeritas_libcrypto.found()
  celeritas_tests += {
    'cctest': [files('celeritas-crypto/cctest.c', '../hw/misc/celeritas_crypto.c'), [celeritas_libcrypto],
               ['-DCELERITAS_HAVE_LIBCRYPTO']],
  }
endif
if celeritas_libjpeg.found() and celeritas_libpng.found()
  celeritas_tests += {
    'cimleak': [files('celeritas-image/cimleak.c', '../hw/misc/celeritas_image.c'),
                [glib_pc, celeritas_libjpeg, celeritas_libpng],
                ['-DCELERITAS_HAVE_LIBJPEG', '-DCELERITAS_HAVE_LIBPNG', '-I' + meson.current_source_dir() / 'celeritas-image/shim']],
  }
endif
# a 16 GB sparse disk through mmap(MAP_NORESERVE): not on Windows
if host_os != 'windows'
  celeritas_tests += {
    'ffshostile': [files('celeritas-ffs/ffshostile.c', '../hw/misc/celeritas_ffs.c'), [], []],
  }
endif
# virglrenderer's own transfer check (tools/virglrenderer); EGL surfaceless,
# so not on Windows. It skips where no GL context can be made.
if virgl.found() and host_os != 'windows'
  celeritas_tests += {
    'iovbounds': [files('celeritas-virgl/iovbounds.c'), [virgl], []],
  }
endif
# x86-64 hosts: lfs through the host's single-to-double conversion
if cpu == 'x86_64'
  celeritas_tests += {
    'lfscvt': [files('celeritas-fpu/lfscvt.c'), [], ['-mavx']],
  }
endif

foreach name, t : celeritas_tests
  exe = executable('celeritas-' + name, t[0], dependencies: t[1], c_args: t[2],
                   include_directories: celeritas_inc, build_by_default: false, install: false)
  test(name, exe, suite: 'celeritas', timeout: 120)
endforeach

# against the objects of the ppc target (same compiler flags as the helpers)
if 'ppc-softmmu' in target_dirs
  foreach t : [['hftest', 'celeritas-fpu'], ['vfptest', 'celeritas-vmx'], ['vinttest', 'celeritas-vmx']]
    test(t[0], find_program('sh'),
         args: [meson.current_source_dir() / 'celeritas-run.sh', meson.current_source_dir() / t[1] / 'build.sh',
                meson.project_build_root(), meson.current_source_dir() / t[1] / t[0]],
         suite: 'celeritas', timeout: 300, is_parallel: false)
  endforeach
endif
