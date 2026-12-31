#!/usr/bin/env python3
"""Start throwaway FTP and SSH servers and run "remmina-tests transfer" on them.

Everything listens on 127.0.0.1 only, uses free ports and lives in a temporary
folder that is removed afterwards. No root needed. Exits with 77 (skipped) if
the Python packages in requirements.txt or sshd are missing.
"""
import getpass
import logging
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

SKIPPED = 77
SSHD = next((p for p in ("/usr/sbin/sshd", "/usr/local/sbin/sshd", "/opt/homebrew/sbin/sshd") if os.path.exists(p)), None)

try:
    from pyftpdlib.authorizers import DummyAuthorizer
    from pyftpdlib.handlers import FTPHandler, TLS_FTPHandler
    from pyftpdlib.servers import FTPServer
except ImportError as e:
    print(f"skipped: {e}. Run: pip install -r tests/requirements.txt")
    sys.exit(SKIPPED)
if not SSHD:
    print("skipped: sshd not found")
    sys.exit(SKIPPED)


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def make_files(root):
    t = os.path.join(root, "t")
    os.makedirs(os.path.join(t, "sub dir", "deep"))
    files = {"big.bin": os.urandom(5_000_000), "it's a $file;x.txt": b"abc", "ünï côde.txt": b"ab",
             "-dash": b"dash\n", "empty": b"", ".hidden": b"h", "sub dir/deep/d.txt": b"deep\n"}
    for name, data in files.items():
        with open(os.path.join(t, name), "wb") as f:
            f.write(data)
    os.symlink("big.bin", os.path.join(t, "lnk"))
    os.mkdir(os.path.join(root, "loop"))
    os.symlink("..", os.path.join(root, "loop", "back"))


def ftp_servers(root, cert):
    authorizer = DummyAuthorizer()
    authorizer.add_user("tester", "pw secret", "/", perm="elradfmwMT")
    authorizer.add_anonymous(os.path.join(root, "t"))

    class Plain(FTPHandler):
        pass

    class OnlyList(FTPHandler):
        """An old server without MLSD"""
        proto_cmds = {k: v for k, v in FTPHandler.proto_cmds.items() if k not in ("MLSD", "MLST")}

    class Explicit(TLS_FTPHandler):
        certfile = cert
        tls_control_required = True
        tls_data_required = True

    class Implicit(Explicit):
        """TLS from the first byte, before the greeting"""
        def handle(self):
            self.secure_connection(self.ssl_context)

        def handle_ssl_established(self):
            super().handle()

        def ftp_AUTH(self, line):
            self.respond("550 Already encrypted.")

    ports = {}
    server = None
    for name, handler in (("FTP_PORT", Plain), ("FTP_LIST_PORT", OnlyList), ("FTPES_PORT", Explicit), ("FTPS_PORT", Implicit)):
        handler.authorizer = authorizer
        server = FTPServer(("127.0.0.1", 0), handler)
        ports[name] = str(server.address[1])
    # They share one loop, so running the last one runs them all
    threading.Thread(target=server.serve_forever, kwargs={"handle_exit": False}, daemon=True).start()
    return ports


def ssh_server(folder):
    """An SSH server without SFTP, which accepts only a key made for this run"""
    key, host_key = os.path.join(folder, "key"), os.path.join(folder, "host_key")
    for k in (key, host_key):
        subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", k], check=True)
    port = free_port()
    config = os.path.join(folder, "sshd_config")
    with open(config, "w") as f:
        f.write(f"ListenAddress 127.0.0.1\nPort {port}\nHostKey {host_key}\nAuthorizedKeysFile {key}.pub\n"
                f"AllowUsers {getpass.getuser()}\nPermitRootLogin prohibit-password\nPasswordAuthentication no\n"
                "KbdInteractiveAuthentication no\nStrictModes no\nUsePAM no\nPidFile none\n")
    with open(os.path.join(folder, "sshd.log"), "w") as log:
        process = subprocess.Popen([SSHD, "-D", "-e", "-f", config], stderr=log)
    for _ in range(50):
        with socket.socket() as s:
            if s.connect_ex(("127.0.0.1", port)) == 0:
                return process, {"SSH_PORT": str(port), "SSH_KEY": key}
        if process.poll() is not None:
            break
        time.sleep(0.1)
    with open(os.path.join(folder, "sshd.log")) as log:
        sys.exit("sshd did not start:\n" + log.read())


def main():
    logging.basicConfig(level=logging.WARNING)
    if len(sys.argv) != 2:
        sys.exit(f"usage: {sys.argv[0]} path/to/remmina-tests")
    # realpath, because /tmp is a link on macOS
    folder = os.path.realpath(tempfile.mkdtemp(prefix="remmina-tests-"))
    root, private = os.path.join(folder, "root"), os.path.join(folder, "private")
    sshd = None
    try:
        os.mkdir(root)
        os.mkdir(private, 0o700)
        make_files(root)
        cert = os.path.join(private, "cert.pem")
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=remmina-test",
                        "-keyout", cert, "-out", cert + ".crt"], check=True, stderr=subprocess.DEVNULL)
        with open(cert, "a") as out, open(cert + ".crt") as crt:
            out.write(crt.read())
        env = dict(os.environ, TEST_ROOT=root, **ftp_servers(root, cert))
        sshd, ssh_env = ssh_server(private)
        env.update(ssh_env)
        return subprocess.run([sys.argv[1], "transfer"], env=env, timeout=300).returncode
    except subprocess.TimeoutExpired:
        print("FAIL: no result after 5 minutes")
        return 1
    finally:
        if sshd:
            sshd.terminate()
        shutil.rmtree(folder, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
