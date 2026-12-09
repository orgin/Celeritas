# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.
system_ss.add(files(
  'announce.c',
  'checksum.c',
  'dgram.c',
  'dump.c',
  'eth.c',
  'filter-buffer.c',
  'filter-mirror.c',
  'filter.c',
  'hub.c',
  'net-hmp-cmds.c',
  'net.c',
  'queue.c',
  'socket.c',
  'stream.c',
  'stream_data.c',
  'util.c',
))

if get_option('replication').allowed() or \
    get_option('colo_proxy').allowed()
  system_ss.add(files('colo-compare.c'))
  system_ss.add(files('colo.c'))
else
endif

if get_option('colo_proxy').allowed()
  system_ss.add(files('filter-rewriter.c'))
endif

system_ss.add(when: 'CONFIG_TCG', if_true: files('filter-replay.c'))

if have_l2tpv3
  system_ss.add(files('l2tpv3.c'))
endif
if enable_passt
  system_ss.add(files('passt.c'))
endif
system_ss.add(when: slirp, if_true: files('slirp.c'))
if have_netmap
endif


if have_vhost_net_user
  system_ss.add(when: 'CONFIG_VIRTIO_NET', if_true: files(), if_false: files('vhost-user-stub.c'))
endif

if host_os == 'windows'
  system_ss.add(files('tap-win32.c'))
elif host_os == 'linux'
  system_ss.add(files('tap.c', 'tap-linux.c'))
elif host_os == 'darwin'
  system_ss.add(files('tap.c', 'tap-bsd.c'))
elif host_os in bsd_oses
  system_ss.add(files('tap.c'))
elif host_os == 'sunos'
  system_ss.add(files('tap.c'))
else
  system_ss.add(files('tap.c'))
endif
if have_vhost_net_vdpa
  system_ss.add(when: 'CONFIG_VIRTIO_NET', if_true: files(), if_false: files('vhost-vdpa-stub.c'))
endif

vmnet_files = files(
)
system_ss.add(when: vmnet, if_true: vmnet_files)
