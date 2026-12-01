"""Run inside the private keyring created by scripts/test_fcitx_sync_credentials.sh."""
import os
from pathlib import Path
import secrets
import subprocess
import sys
import tempfile

tool = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as root:
    env = {**os.environ, "XDG_DATA_HOME": root}
    conf = Path(root, "fcitx5/chengyin/sync.conf")
    conf.parent.mkdir(parents=True)

    def configure(server, directory, account="fixture"):
        conf.write_text(f"Version=1\nEnabled=0\nServer=https://{server}\nDirectory={directory}\nAccount={account}\n")

    def command(action, *args, stored=True):
        secret = secrets.token_urlsafe() if action == "password" else ""
        result = subprocess.run([tool, action, *args], env=env, input=secret + "\n",
                                text=True, capture_output=True, timeout=10)
        if secret:
            assert secret not in result.stdout + result.stderr
        assert result.returncode == (1 if action == "status" and not stored else 0), action
        if action == "state":
            assert ("凭据已保存" if stored else "尚未保存凭据") in result.stdout

    configure("first.invalid", "a")
    command("password")
    command("password")  # update
    command("status")
    command("state")
    for server, directory in [("first.invalid", "b"), ("second.invalid", "a")]:
        configure(server, directory)
        command("status", stored=False)
        command("state", stored=False)
        command("password", "--account=other")
        command("status", "--account", "other")
        configure(server, directory, "other")
        command("state")
        command("forget")
        command("state", stored=False)
    configure("first.invalid", "a")
    command("state")
    command("forget")
    command("status", stored=False)
    command("state", stored=False)
print("PASS public password, update, status, state and forget across directory/server/account")
