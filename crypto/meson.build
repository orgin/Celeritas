# Celeritas: entries for files that are not part of Celeritas were
# removed by tools/trim.py (2026-11-28); see TRIM.log.
crypto_ss.add(genh)
crypto_ss.add(files(
  'afsplit.c',
  'akcipher.c',
  'block-luks.c',
  'block-qcow.c',
  'block.c',
  'cipher.c',
  'der.c',
  'hash.c',
  'hmac.c',
  'ivgen-essiv.c',
  'ivgen-plain.c',
  'ivgen-plain64.c',
  'ivgen.c',
  'pbkdf.c',
  'secret_common.c',
  'secret.c',
  'tlscreds.c',
  'tlscredsanon.c',
  'tlscredspsk.c',
  'tlscredsx509.c',
  'tlssession.c',
  'rsakey.c',
))

if gnutls.found()
  crypto_ss.add(files(
    'tlscredsbox.c',
    'x509-utils.c',
  ))
endif

if nettle.found()
  if hogweed.found()
    crypto_ss.add(gmp, hogweed)
  endif
elif gcrypt.found()
elif gnutls.found()
  crypto_ss.add(gnutls, files('hash-gnutls.c', 'hmac-gnutls.c', 'pbkdf-gnutls.c'))
else
endif

if have_keyring
  crypto_ss.add(files('secret_keyring.c'))
endif
if have_afalg
endif

system_ss.add(when: gnutls, if_true: files('tls-cipher-suites.c'))

util_ss.add(files(
  'aes.c',
  'clmul.c',
  'init.c',
  'sm4.c',
))
if gnutls.found()
  util_ss.add(gnutls)
endif

if gcrypt.found()
elif gnutls.found()
  util_ss.add(gnutls, files('random-gnutls.c'))
elif get_option('rng_none')
else
endif

