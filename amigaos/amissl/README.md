# AmiSSL with Celeritas host crypto

Not needed any more for speed: Celeritas recognises OpenSSL's AES and GCM
routines in the official AmiSSL 5 and 6 libraries and does them on the host
(`target/ppc/celeritas_funcs.c`, same results). This patch stays as the
way for a library to ask the device directly.

## AmiSSL versions checked

A new AmiSSL build can move or change these routines. Check a new release
before relying on the speed-up:

    python3 -I tests/celeritas-crypto/funcscan.py LIBS/AmiSSL/amissl_v41x.library

It lists where each recognised routine is (or NOT FOUND). Then run
`cryptotest` (and `cryptotest6` for AmiSSL 6) in the guest: ALL PASSED, and
MB/s far above the ~18 MB/s of the guest's own code.

| AmiSSL | Library | Routines found | Guest check |
| --- | --- | --- | --- |
| 5.25 | amissl_v360 | all 5 | – |
| 5.27 | amissl_v362 | all 5 | cryptotest, HTTPS (2026-12-01, 2026-12-03) |
| 6.1 | amissl_v41x | all 5 | cryptotest6 (2026-12-01) |
| 6.2 (OpenSSL 4.1.1) | amissl_v41x | all 5 | cryptotest6, cryptotest via amisslmaster 6.2, HTTPS, SFTP (2026-12-03) |

AmiSSL 6.2 on the Celeritas test system (G3, 32 MB from local servers),
recognition off / on, against the native host (OpenSSL 3.5.5, wget):

| | Off | On | Native (host) |
| --- | --- | --- | --- |
| AES-256-GCM, v41x 6.2 (cryptotest6) | 17.3 MB/s | 1162-1173 MB/s | 4277 MB/s |
| AES-256-GCM, v362 via amisslmaster 6.2 (cryptotest) | 18.4 MB/s | 1128-1161 MB/s | 4277 MB/s |
| wget HTTPS (2 runs after the first) | 2.48-2.51 s | 0.48-0.51 s | 0.09-0.14 s |

`0001-celeritas-host-crypto.patch` adds a Celeritas path to AmiSSL's OpenSSL
(AmiSSL 5.27, `amissl_v362.library`). With QEMU's `celeritas-accel` device
(version 3, built with the host's libcrypto) AES-GCM and AES-CTR run on the
host CPU; on stock QEMU and real hardware the library behaves exactly as the
official one (the device is looked for once; every refused request is done
by OpenSSL's own code).

Where it hooks in: OpenSSL already picks per-CPU implementations in
`providers/implementations/ciphers/cipher_aes_gcm_hw.c` and
`cipher_aes_hw.c`; the patch adds one more choice there
(`cipher_aes_celeritas.inc`). TLS's own record encryption goes through these
tables, so every AmiSSL program gains without a change: wget, browsers,
mail clients, the WebDAV and SFTP handlers (AES ciphers).

Measured on the Celeritas test system (G3, 32 MB downloads from local
servers, 2026-12-01):

| | Official AmiSSL | Celeritas AmiSSL | Native (host) |
| --- | --- | --- | --- |
| AES-256-GCM, 16 KB updates | 18.6 MB/s | 1028 MB/s | 4332 MB/s |
| AES-128-CTR, 16 KB updates | 35.1 MB/s | 2724 MB/s | 6579 MB/s |
| wget HTTPS (TLS 1.3, AES-256-GCM) | 2.7 s | 0.56 s | 0.084 s |
| SFTP download, aes256-gcm | 2.17 s | 0.36 s | 0.20 s |

## Building

AmiSSL needs the adtools GCC 4.0.4 (base-relative data), as in AmiSSL's CI:

    git clone https://github.com/jens-maus/amissl && cd amissl
    git checkout 5.27 && git apply ../0001-celeritas-host-crypto.patch
    make OS=os4 DEBUG=        # with /usr/local/amiga/bin (adtools) in PATH

The result is `build_os4/amissl_v362.library`. Install it in
`LIBS:AmiSSL/` in place of the official one (keep that one), then reboot:
AmiSSL is never expunged from memory.

Check with `cryptotest` (`../guest/cryptotest.c`): ALL PASSED on both QEMUs,
and its MB/s show whether the host does the work.

## Differences from the in-tree guest code

The patch is out of tree and kept small, so it repeats a few things the
guest libraries share: the minimum sizes (`CEL_MIN`, the values of
`celeritas_accel.h`) and the device lookup (`cel_available()`). That lookup
maps the BAR once, without the PCI lock and the `Physical` check celaccel
makes; two tasks that call it at the same time both map it, which is
harmless. Keep `CEL_MIN` in step with `celeritas_accel.h` when it changes.
