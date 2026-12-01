# AmiSSL with Celeritas host crypto

Not needed any more for speed: Celeritas recognises OpenSSL's AES and GCM
routines in the official AmiSSL 5 and 6 libraries and does them on the host
(`target/ppc/celeritas_funcs.c`, same results). This patch stays as the
way for a library to ask the device directly.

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
