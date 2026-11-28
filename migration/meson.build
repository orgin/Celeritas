# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.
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
  'migration-hmp-cmds.c',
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

if get_option('replication').allowed()
  system_ss.add(files('colo-failover.c', 'colo.c', 'multifd-colo.c'))
else
endif

system_ss.add(when: zstd, if_true: files('multifd-zstd.c'))
system_ss.add(when: 'CONFIG_VFIO',
              if_true: files(),
              if_false: files('vfio-stub.c'))
