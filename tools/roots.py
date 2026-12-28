"""Generate a deterministic DER trust store from the configured Mozilla CA bundle."""
import hashlib
import ssl
import sys
from pathlib import Path

context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
context.load_verify_locations(sys.argv[1])
certificates = sorted(context.get_ca_certs(binary_form=True))
required = {'96bcec06264976f37460779acf28c5a7cfe8a3c0aae11a8ffcee05c0bddf08c6',
            '69729b8e15a86efc177a57afb7171dfc64add28c2fca8cf1507e34453ccb1470'}
if required.difference(hashlib.sha256(c).hexdigest() for c in certificates):
    sys.exit('Missing ISRG roots in TLS_ROOTS')

lines = ['static const unsigned char trust_der[] = {']
for cert in certificates:
    lines.append(','.join(map(str, cert)) + ',')
lines.extend(['};', 'static const unsigned trust_lengths[] = {',
              ','.join(str(len(c)) for c in certificates), '};',
              '#define TRUST_COUNT (sizeof trust_lengths / sizeof trust_lengths[0])'])
Path(sys.argv[2]).write_text('\n'.join(lines)+'\n')
