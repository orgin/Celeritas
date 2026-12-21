/*
 * Virtio GPU PCI Device
 *
 * Copyright Red Hat, Inc. 2013-2014
 *
 * Authors:
 *     Dave Airlie <airlied@redhat.com>
 *     Gerd Hoffmann <kraxel@redhat.com>
 *
 * This work is licensed under the terms of the GNU GPL, version 2.
 * See the COPYING file in the top-level directory.
 */

#ifndef HW_VIRTIO_GPU_PCI_H
#define HW_VIRTIO_GPU_PCI_H

#include "hw/virtio/virtio-pci.h"
#include "hw/virtio/virtio-gpu.h"
#include "qom/object.h"


/*
 * virtio-gpu-pci-base: This extends VirtioPCIProxy.
 */
#define TYPE_VIRTIO_GPU_PCI_BASE "virtio-gpu-pci-base"
OBJECT_DECLARE_SIMPLE_TYPE(VirtIOGPUPCIBase, VIRTIO_GPU_PCI_BASE)

struct VirtIOGPUPCIBase {
    VirtIOPCIProxy parent_obj;
    VirtIOGPUBase *vgpu;
};

/*
 * to share between PCI and VGA
 * Celeritas: ioeventfd off by default, as upstream. With it on (Celeritas's
 * default until 12-21, for the lockless notify in virtio-pci.c,
 * cel_fast_notify) a queue notify no longer waited for the main thread, and
 * under TCG the Vividus 2D/GL present path lost ~20%: Deuteros's 2D screens
 * ran at 28-29 pictures/s against stock QEMU's 35-37, with half of each frame
 * in SDL_GL_SwapWindow. With it off (measured 12-21 on the test host): 39-40
 * pictures/s, 3-13% faster than stock. ioeventfd=on gives the old behaviour.
 */
#define DEFINE_VIRTIO_GPU_PCI_PROPERTIES(_state)                \
    DEFINE_PROP_BIT("ioeventfd", _state, flags,                 \
                    VIRTIO_PCI_FLAG_USE_IOEVENTFD_BIT, false),  \
        DEFINE_PROP_UINT32("vectors", _state, nvectors, 3)

#endif /* HW_VIRTIO_GPU_PCI_H */
