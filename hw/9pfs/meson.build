# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.
fs_ss = ss.source_set()
fs_ss.add(files(
  '9p-local.c',
  '9p-posix-acl.c',
  '9p-synth.c',
  '9p-util-generic.c',
  '9p-xattr-user.c',
  '9p-xattr.c',
  '9p.c',
  'codir.c',
  'cofile.c',
  'cofs.c',
  'coth.c',
  'coxattr.c',
))
if host_os == 'darwin'
  fs_ss.add(files('9p-util-darwin.c'))
elif host_os == 'freebsd'
elif host_os == 'linux'
  fs_ss.add(files('9p-util-linux.c'))
endif
system_ss.add_all(when: 'CONFIG_FSDEV_9P', if_true: fs_ss)

system_ss.add(when: 'CONFIG_VIRTIO_9P', if_true: files('virtio-9p-device.c'))
