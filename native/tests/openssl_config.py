# SPDX-License-Identifier: MPL-2.0
"""Check ordinary TLS startup and a positive control in separate processes."""
import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import subprocess
import tempfile

CONFIG = """openssl_conf = init
[init]
ssl_conf = ssl
[ssl]
system_default = defaults
[defaults]
MinProtocol = TLSv1.3
"""


def check(program, env):
    subprocess.run([program, "--control"], env=env, check=True)
    subprocess.run([program], env=env, check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("program", type=Path)
    parser.add_argument("--compiled-path", action="store_true",
                        help="use only on a disposable runner with no DesktopArc installation")
    args = parser.parse_args()
    env = os.environ.copy()
    if args.compiled_path:
        env.pop("OPENSSL_CONF", None)
        # Refuse any existing installation. Remove only our own fixture.
        root = Path("C:/Program Files/DesktopArc")
        with ExitStack() as cleanup:
            root.mkdir()
            cleanup.callback(root.rmdir)
            directory = root / "ssl"
            directory.mkdir()
            cleanup.callback(directory.rmdir)
            config = directory / "openssl.cnf"
            with config.open("x", encoding="ascii") as output:
                cleanup.callback(config.unlink)
                output.write(CONFIG)
            check(args.program, env)
    else:
        with tempfile.TemporaryDirectory() as scratch:
            config = Path(scratch) / "openssl.cnf"
            config.write_text(CONFIG, encoding="ascii")
            env["OPENSSL_CONF"] = str(config)
            check(args.program, env)
