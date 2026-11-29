# Default configuration for ppc-softmmu
#
# Celeritas: changed on 2026-11-28 to build only the AmigaOS 4 machines
# (AmigaOne, Pegasos I/II, Sam460ex) and the devices listed below.

# No generic PCI device set: only the devices listed below are built.
CONFIG_PCI_DEVICES=n
CONFIG_TEST_DEVICES=n

# AmigaOS 4 machines
CONFIG_AMIGAONE=y
CONFIG_PEGASOS=y
CONFIG_SAM460EX=y

# Other PowerPC machines are not built
CONFIG_E500PLAT=n
CONFIG_MPC8544DS=n
CONFIG_PPC405=n
# (PPC440 stays: the Sam460ex is built on it)
CONFIG_VIRTEX=n
CONFIG_MAC_OLDWORLD=n
CONFIG_MAC_NEWWORLD=n
CONFIG_PREP=n

# Graphics: sm501, ATI Radeon (ati-vga), virtio-gpu (with virgl)
CONFIG_SM501=y
CONFIG_ATI_VGA=y
CONFIG_VIRTIO_PCI=y
CONFIG_VIRTIO_GPU=y

# Network: Intel 82574L (e1000e), RTL8139
CONFIG_PCI_EXPRESS=y
# e1000e needs this; the full upstream ppc build gets it from the Mac/e500 boards
CONFIG_MSI_NONBROKEN=y
CONFIG_E1000E_PCI_EXPRESS=y
CONFIG_RTL8139_PCI=y

# Sound: Ensoniq AudioPCI (es1370)
CONFIG_ES1370=y

# USB (on-board on the Sam460ex; also usable with the others): keyboard,
# mouse, tablet, hub and mass storage only
CONFIG_USB_AUDIO=n
CONFIG_USB_CANOKEY=n
CONFIG_USB_NETWORK=n
CONFIG_USB_SERIAL=n
CONFIG_USB_SMARTCARD=n
CONFIG_USB_STORAGE_MTP=n
CONFIG_USB_STORAGE_UAS=n
CONFIG_USB_TABLET_WACOM=n
CONFIG_USB_U2F=n

# Not used by AmigaOS 4: old ISA cards, other virtio and vhost devices, VFIO
CONFIG_ADLIB=n
CONFIG_CS4231A=n
CONFIG_GUS=n
CONFIG_SB16=n
CONFIG_NE2000_ISA=n
CONFIG_WDT_IB700=n
CONFIG_ACPI_ERST=n
CONFIG_SPDM_SOCKET=n
CONFIG_VFIO=n
CONFIG_VFIO_PCI=n
CONFIG_VFIO_USER=n
CONFIG_VHOST_USER_BLK=n
CONFIG_VHOST_USER_FS=n
CONFIG_VHOST_USER_GPIO=n
CONFIG_VHOST_USER_GPU=n
CONFIG_VHOST_USER_I2C=n
CONFIG_VHOST_USER_INPUT=n
CONFIG_VHOST_USER_RNG=n
CONFIG_VHOST_USER_SCSI=n
CONFIG_VHOST_USER_SND=n
CONFIG_VHOST_USER_SPI=n
CONFIG_VHOST_USER_TEST=n
CONFIG_VHOST_USER_VSOCK=n
CONFIG_VIRTIO_BALLOON=n
CONFIG_VIRTIO_BLK=n
CONFIG_VIRTIO_CRYPTO=n
CONFIG_VIRTIO_INPUT=n
CONFIG_VIRTIO_INPUT_HOST=n
CONFIG_VIRTIO_IOMMU=n
CONFIG_VIRTIO_NET=n
CONFIG_VIRTIO_RNG=n
CONFIG_VIRTIO_SCSI=n
CONFIG_VIRTIO_SERIAL=n
CONFIG_VIRTIO_SND=n

# Celeritas socket device (hw/misc/celeritas_net.c): guest sockets as host
# sockets, for the Celeritas bsdsocket.library
CONFIG_CELERITAS_NET=y
# Celeritas accelerator (hw/misc/celeritas_accel.c): memory copies done by
# the host, for the Celeritas celaccel.library
CONFIG_CELERITAS_ACCEL=y
# Celeritas file system (hw/misc/celeritas_fs.c): AmigaDOS file systems
# done by the host on the same disk image, for the Celeritas celfs handler
CONFIG_CELERITAS_FS=y
