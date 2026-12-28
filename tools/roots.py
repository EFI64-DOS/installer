"""Build the guest PEM file from Debian's Mozilla converter and a current public allow-list."""
import hashlib
from pathlib import Path
import re
import shutil
import ssl
import subprocess
import sys
import tempfile


def certificates(path):
    pem = path.read_text(encoding="ascii")
    blocks = re.findall(r"-----BEGIN CERTIFICATE-----[^-]+-----END CERTIFICATE-----", pem)
    if not blocks or "PRIVATE KEY" in pem:
        raise ValueError(f"Expected public CA certificates in {path}")
    return {ssl.PEM_cert_to_DER_cert(b) for b in blocks}


def generate(source, public, output):
    # Older Debian snapshots include withdrawn roots and omit newer ones.
    # Only exact DER matches in the current Mozilla set may survive.
    current = certificates(public)
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        for name in ("certdata.txt", "blacklist.txt", "certdata2pem.py"):
            shutil.copyfile(source / name, tmp / name)
        subprocess.run([sys.executable, "certdata2pem.py"], cwd=tmp,
                       check=True, stdout=subprocess.DEVNULL)
        converted = set()
        for path in tmp.glob("*.crt"):
            converted.update(certificates(path))
    common = converted & current
    if not common:
        raise ValueError("No Debian CA roots match the current Mozilla store")
    roots = sorted(common) + sorted(current - common)
    required = {'96bcec06264976f37460779acf28c5a7cfe8a3c0aae11a8ffcee05c0bddf08c6',
                '69729b8e15a86efc177a57afb7171dfc64add28c2fca8cf1507e34453ccb1470'}
    if required.difference(hashlib.sha256(c).hexdigest() for c in roots):
        raise ValueError("Missing ISRG roots in TLS_ROOTS")
    pem = ''.join(ssl.DER_cert_to_PEM_cert(c) for c in roots)
    if len(pem) > 512 * 1024:
        raise ValueError("CA bundle exceeds the guest limit")
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.load_verify_locations(cadata=pem)
    if set(context.get_ca_certs(binary_form=True)) != current:
        raise ValueError("TLS_ROOTS must contain only CA certificates")
    output.write_text(pem, encoding="ascii")
    print(f"CA bundle: {len(common)} matching Debian roots, {len(current-common)} newer roots, "
          f"{len(converted-current)} excluded")


if __name__ == "__main__":
    generate(*map(Path, sys.argv[1:]))
