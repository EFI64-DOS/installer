"""Extract public GitHub trust anchors from the host Mozilla CA bundle."""
import hashlib, ssl, sys
from pathlib import Path
context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
context.load_verify_locations(sys.argv[1])
roots = {'96bcec06264976f37460779acf28c5a7cfe8a3c0aae11a8ffcee05c0bddf08c6': 'isrg_x1',
         '69729b8e15a86efc177a57afb7171dfc64add28c2fca8cf1507e34453ccb1470': 'isrg_x2'}
data = []
for cert in context.get_ca_certs(binary_form=True):
    name = roots.pop(hashlib.sha256(cert).hexdigest(), None)
    if name:
        data.append('static const unsigned char ' + name + '[] = {' + ','.join(map(str, cert)) + '};')
if roots:
    sys.exit('Missing root CA: ' + str(roots))
Path(sys.argv[2]).write_text('\n'.join(data) + '\n')
