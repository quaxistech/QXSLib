#!/usr/bin/env python3
"""Offline certificates and group-mode directory for actual C++ transport test."""
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    exe, openssl = sys.argv[1:]
    with tempfile.TemporaryDirectory(prefix='qxs-v2-') as name:
        root = Path(name)
        def ssl(*args):
            subprocess.run([openssl, *map(str, args)], check=True,
                           stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=15)
        ca = root / 'ca.pem'
        ca_key = root / 'ca.key'
        ssl('req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2',
            '-subj', '/CN=QXS Test CA', '-keyout', ca_key, '-out', ca,
            '-addext', 'basicConstraints=critical,CA:TRUE', '-addext', 'keyUsage=critical,keyCertSign,cRLSign')
        ca_key.chmod(0o600)
        def issue(label, ext):
            key, csr, cert = (root / f'{label}.{suffix}' for suffix in ('key', 'csr', 'pem'))
            cfg = root / f'{label}.ext'
            cfg.write_text('basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\n' + ext + '\n')
            ssl('req', '-newkey', 'rsa:2048', '-nodes', '-subj', f'/CN={label}', '-keyout', key, '-out', csr)
            ssl('x509', '-req', '-in', csr, '-CA', ca, '-CAkey', ca_key, '-CAcreateserial', '-days', '2', '-extfile', cfg, '-out', cert)
            key.chmod(0o600)
            return cert, key
        server = issue('server', 'subjectAltName=IP:127.0.0.1\nextendedKeyUsage=serverAuth')
        client = issue('client', 'extendedKeyUsage=clientAuth')
        directory = root / 'group'
        directory.mkdir(mode=0o750)
        directory.chmod(0o750)
        subprocess.run([exe, str(directory), *map(str, server), str(ca), *map(str, client)], check=True, timeout=60)


if __name__ == '__main__':
    main()
