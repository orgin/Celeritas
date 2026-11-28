# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.
s390x_ss = ss.source_set()
stub_ss.add(files('s390-pci-vfio-stubs.c'))

virtio_ss = ss.source_set()
if have_virtfs
endif
s390x_ss.add_all(when: 'CONFIG_VIRTIO_CCW', if_true: virtio_ss)


hw_arch += {'s390x': s390x_ss}

hw_s390x_modules = {}
virtio_gpu_ccw_ss = ss.source_set()
hw_s390x_modules += {'virtio-gpu-ccw': virtio_gpu_ccw_ss}
modules += {'hw-s390x': hw_s390x_modules}
