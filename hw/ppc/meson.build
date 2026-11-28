# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.
ppc_ss = ss.source_set()
ppc_ss.add(files(
  'ppc.c',
  'ppc_booke.c',
))
ppc_ss.add(when: 'CONFIG_FDT_PPC', if_true: files('fdt.c'))

# IBM pSeries (sPAPR)
if host_os == 'linux'
endif

# IBM PowerNV
# PowerPC 4xx boards
ppc_ss.add(when: 'CONFIG_PPC440', if_true: files(
  'ppc440_bamboo.c',
  'ppc440_uc.c'))
ppc_ss.add(when: 'CONFIG_PPC4XX', if_true: files(
  'ppc4xx_devs.c',
  'ppc4xx_sdram.c'))
ppc_ss.add(when: 'CONFIG_SAM460EX', if_true: files('sam460ex.c'))
# PReP
# OldWorld PowerMac
# NewWorld PowerMac
# e500
# PowerPC 440 Xilinx ML507 reference board.
# AmigaOne
ppc_ss.add(when: 'CONFIG_AMIGAONE', if_true: files('amigaone.c'))
# Pegasos
ppc_ss.add(when: 'CONFIG_PEGASOS', if_true: files('pegasos.c'))

ppc_ss.add(when: 'CONFIG_VOF', if_true: files('vof.c'))

hw_arch += {'ppc': ppc_ss}
