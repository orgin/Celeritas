# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-12-20); see TRIM.log.
# Files needed by unit tests
migration_files = files(
  'migration-stats.c',
  'page_cache.c',
  'xbzrle.c',
  'vmstate-types.c',
  'vmstate.c',
  'qemu-file.c',
  'yank_functions.c',
)

system_ss.add(files(
  'block-dirty-bitmap.c',
  'block-active.c',
  'channel.c',
  'channel-block.c',
  'cpr.c',
  'cpr-transfer.c',
  'cpr-exec.c',
  'cpu-throttle.c',
  'dirtyrate.c',
  'exec.c',
  'fd.c',
  'file.c',
  'global_state.c',
  'migration.c',
  'multifd.c',
  'multifd-device-state.c',
  'multifd-nocomp.c',
  'multifd-zlib.c',
  'multifd-zero-page.c',
  'options.c',
  'postcopy-ram.c',
  'ram.c',
  'savevm.c',
  'socket.c',
  'tls.c',
), gnutls, zlib)
if have_hmp
  system_ss.add([spice_headers, files('migration-hmp-cmds.c'), spice])
endif

if get_option('replication').allowed()
  system_ss.add(files('colo-failover.c', 'colo.c', 'multifd-colo.c'))
else
endif

system_ss.add(when: zstd, if_true: files('multifd-zstd.c'))
stub_ss.add(files('vfio-stub.c'))
