#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Disposable certificates for the platform trust policy. Never modify a keychain."""
from pathlib import Path
import subprocess
import sys
import tempfile


def issue(folder, subject, serial, issuer=None, purpose=None):
    config = folder / (subject + ".cnf")
    extensions = (
        "basicConstraints=critical,CA:TRUE\nkeyUsage=critical,keyCertSign,cRLSign\n"
        if not purpose else
        "basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\n"
        f"extendedKeyUsage={purpose}\nsubjectAltName=DNS:media.example.test,IP:127.0.0.1\n"
    )
    config.write_text("[req]\nprompt=no\ndistinguished_name=name\n[name]\n"
                      f"CN=Fixture {subject}\n[usage]\nsubjectKeyIdentifier=hash\n" + extensions)
    req = ["openssl", "req", "-config", config.name, "-new", "-nodes", "-sha256",
           "-newkey", "rsa:2048", "-keyout", subject + ".key"]
    options = ["-set_serial", str(serial), "-days", "2", "-extensions", "usage", "-out", subject + ".pem"]
    if issuer is None:
        subprocess.run([*req, "-x509", *options], cwd=folder, check=True)
    else:
        subprocess.run([*req, "-out", subject + ".csr"], cwd=folder, check=True)
        subprocess.run(["openssl", "x509", "-req", "-in", subject + ".csr", "-sha256",
                        "-CA", issuer + ".pem", "-CAkey", issuer + ".key",
                        "-extfile", config.name, *options], cwd=folder, check=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        folder = Path(work)
        issue(folder, "root", 1)
        issue(folder, "issuer", 2, "root")
        issue(folder, "server", 3, "issuer", "serverAuth")
        issue(folder, "client", 4, "issuer", "clientAuth")
        subprocess.run([str(Path(sys.argv[1]).resolve())], cwd=folder, check=True)
