#!/usr/bin/env python3
"""Opt-in real OpenSSH + rootless Podman dev-shell acceptance.

This does not assert GPU computation. Use the project's ROCm/CUDA workload tests for
that separate requirement. The configured device is genuinely allocated to these
containers; a digest-pinned image and an unprivileged local sshd are required.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import pty
import re
import select
import shutil
import signal
import socket
import subprocess
import tempfile
import time
import urllib.error
import urllib.request


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def redact(text, secrets):
    for secret in secrets:
        if secret:
            text = text.replace(secret, "<redacted>")
    return text


def request(url, token=None, method="GET", body=None):
    data = json.dumps(body).encode() if body is not None else None
    headers = {"Content-Type": "application/json"} if data else {}
    if token:
        headers["Authorization"] = "Bearer " + token
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=8) as response:
            return response.status, json.load(response)
    except urllib.error.HTTPError as error:
        return error.code, json.loads(error.read())


def wait_http(url, process):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"service exited early with {process.returncode}")
        try:
            with urllib.request.urlopen(url + "/healthz", timeout=0.5) as response:
                if response.status == 200:
                    return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError("service did not become ready")


def interactive(binary, environment, arguments, commands, timeout=60, send_after=10):
    pid, descriptor = pty.fork()
    if pid == 0:
        os.execve(binary, [binary] + arguments, environment)
    output = bytearray()
    sent = False
    started = time.monotonic()
    try:
        while time.monotonic() - started < timeout:
            ready, _, _ = select.select([descriptor], [], [], 0.1)
            if ready:
                try:
                    data = os.read(descriptor, 65536)
                except OSError:
                    _, status = os.waitpid(pid, 0)
                    return os.waitstatus_to_exitcode(status), output.decode(errors="replace")
                if not data:
                    _, status = os.waitpid(pid, 0)
                    return os.waitstatus_to_exitcode(status), output.decode(errors="replace")
                output.extend(data)
            if not sent and (b"job=" in output or time.monotonic() - started > send_after):
                os.write(descriptor, commands.encode())
                sent = True
            waited, status = os.waitpid(pid, os.WNOHANG)
            if waited == pid:
                while True:
                    try:
                        ready, _, _ = select.select([descriptor], [], [], 0)
                        if not ready:
                            break
                        data = os.read(descriptor, 65536)
                        if not data:
                            break
                        output.extend(data)
                    except OSError:
                        break
                return os.waitstatus_to_exitcode(status), output.decode(errors="replace")
        raise TimeoutError("interactive dev-shell did not exit")
    finally:
        os.close(descriptor)
        try:
            waited, _ = os.waitpid(pid, os.WNOHANG)
            if waited == 0:
                os.kill(pid, signal.SIGKILL)
                os.waitpid(pid, 0)
        except ChildProcessError:
            pass


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", default="build")
    parser.add_argument("--temp-root", help="operator-controlled parent for the private test directory")
    parser.add_argument("--image", required=True, help="full digest-pinned image with /bin/bash")
    parser.add_argument("--vendor", choices=["AMD", "NVIDIA"], required=True)
    parser.add_argument("--device-id", required=True)
    parser.add_argument("--gpu-model", default="acceptance-device")
    parser.add_argument("--memory-mb", type=int, default=0)
    parser.add_argument("--render-node")
    args = parser.parse_args()
    if "@sha256:" not in args.image:
        raise SystemExit("--image must include a full digest")
    if args.vendor == "AMD" and not args.render_node:
        raise SystemExit("AMD acceptance requires --render-node")
    build = Path(args.build_dir).resolve()
    manager_binary = build / "bgfm-manager"
    node_binary = build / "bgfm-node-agent"
    client_binary = build / "bgfm"
    for binary in (manager_binary, node_binary, client_binary):
        if not binary.is_file():
            raise SystemExit(f"missing binary: {binary}")
    for tool in ("ssh", "ssh-keygen", "sshd", "podman"):
        if not subprocess.run(["/bin/sh", "-c", f"command -v {tool} >/dev/null"], check=False).returncode == 0:
            raise SystemExit(f"missing required executable: {tool}")

    processes = []
    # Unprivileged sshd StrictModes checks every ancestor. A sticky system /tmp
    # is unsuitable on some OpenSSH builds, so keep the real keys below the
    # caller's owned home by default; --temp-root can select another safe tree.
    temp_root = args.temp_root or str(Path.home())
    with tempfile.TemporaryDirectory(prefix="bgfm-dev-shell-real-", dir=temp_root) as temporary:
        root = Path(temporary)
        os.chmod(root, 0o700)
        manager_port = free_port()
        ssh_port = free_port()
        manager_url = f"http://127.0.0.1:{manager_port}"
        token = hashlib.sha256(os.urandom(32)).hexdigest()
        join = hashlib.sha256(os.urandom(32)).hexdigest()
        other_token = hashlib.sha256(os.urandom(32)).hexdigest()
        secrets = (token, join, other_token)
        manager_config = root / "manager.json"
        node_config = root / "node.json"
        manager_config.write_text(json.dumps({
            "bind_host": "127.0.0.1", "bind_port": manager_port,
            "state_directory": str(root / "manager"), "join_token": join,
            "users": [{"id": "alice", "token": token, "roles": ["user"]},
                      {"id": "other", "token": other_token, "roles": ["user"]}],
            "poll_interval_ms": 25,
        }))
        host_key = root / "ssh_host_ed25519_key"
        subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(host_key)], check=True)
        host_public = host_key.with_suffix(".pub").read_text().split()
        host_public = host_public[0] + " " + host_public[1]
        authorized = root / "ssh-home" / ".ssh" / "authorized_keys"
        authorized.parent.mkdir(parents=True, mode=0o700)
        authorized.parent.chmod(0o700)
        authorized.touch(mode=0o600)
        authorized.chmod(0o600)
        node_config.write_text(json.dumps({
            "manager_url": manager_url, "bind_host": "127.0.0.1", "bind_port": 0,
            "state_directory": str(root / "node"), "node_name": "real-dev-shell-node",
            "owner_id": "alice", "join_token": join,
            "devices": [{"id": args.device_id, "vendor": args.vendor, "model": args.gpu_model,
                         "memory_mb": args.memory_mb, "render_node": args.render_node or ""}],
            "runner": {"backend": "podman", "podman_binary": shutil.which("podman"),
                       "require_rootless": True, "require_image_digest": True,
                       "allowed_image_prefixes": [args.image.split("@", 1)[0]]},
            "dev_shell": {"enabled": True, "ssh_host": "127.0.0.1", "ssh_port": ssh_port,
                          "ssh_user": os.environ["USER"],
                          "ssh_host_public_key": host_public,
                          "authorized_keys_file": str(authorized),
                          "agent_binary": str(node_binary), "config_path": str(node_config),
                          "shell_path": "/bin/bash", "max_session_seconds": 600,
                          "grant_seconds": 5},
            "initial_price_micros_per_hour": 3600000,
        }))
        for config in (manager_config, node_config):
            os.chmod(config, 0o600)
        sshd_config = root / "sshd_config"
        sshd_config.write_text(f"""Port {ssh_port}
ListenAddress 127.0.0.1
HostKey {host_key}
AuthorizedKeysFile {authorized}
PidFile {root / 'sshd.pid'}
StrictModes yes
UsePAM no
PasswordAuthentication no
KbdInteractiveAuthentication no
PubkeyAuthentication yes
PermitRootLogin no
AllowTcpForwarding no
AllowAgentForwarding no
X11Forwarding no
PermitTunnel no
PermitUserEnvironment no
PerSourcePenalties no
LogLevel VERBOSE
""")
        try:
            subprocess.run([shutil.which("sshd"), "-t", "-f", str(sshd_config)], check=True)
            processes.append(subprocess.Popen([shutil.which("sshd"), "-D", "-e", "-f", str(sshd_config)],
                stdout=subprocess.DEVNULL, stderr=(root / "sshd.stderr").open("w")))
            processes.append(subprocess.Popen([str(manager_binary), "--config", str(manager_config)],
                stdout=subprocess.DEVNULL, stderr=(root / "manager.stderr").open("w")))
            wait_http(manager_url, processes[-1])
            processes.append(subprocess.Popen([str(node_binary), "--config", str(node_config)],
                stdout=subprocess.DEVNULL, stderr=(root / "node.stderr").open("w")))
            deadline = time.monotonic() + 15
            while True:
                status, listed = request(manager_url + "/v1/nodes", token)
                if status == 200 and listed["nodes"]:
                    break
                if processes[-1].poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError("node did not register: " + redact((root / "node.stderr").read_text(), secrets))
                time.sleep(0.05)
            environment = os.environ.copy()
            environment["BGFM_MANAGER_URL"] = manager_url
            environment["BGFM_TOKEN"] = token
            rc, output = interactive(str(client_binary), environment,
                ["dev-shell", "--image", args.image, "--timeout", "120", "--max-price", "3600000"],
                "printf 'BGFM_DEV_SHELL_INTERACTIVE_PASS\\n'; test -f /work/job.sh && printf 'BGFM_WORK_MOUNT_PASS\\n'; exit\n")
            if rc != 0 or "BGFM_DEV_SHELL_INTERACTIVE_PASS" not in output or "BGFM_WORK_MOUNT_PASS" not in output:
                raise AssertionError(redact(
                    f"first interactive session failed rc={rc}\n{output}\n{(root / 'sshd.stderr').read_text()}",
                    secrets))
            job_id = re.search(r"job=(job_[a-f0-9]{32})", output).group(1)
            if token in output:
                raise AssertionError("user token leaked to terminal")
            status, running = request(manager_url + "/v1/jobs/" + job_id, token)
            assert status == 200 and running["status"] == "RUNNING" and running["dev_shell"]

            status, extended = request(manager_url + f"/v1/jobs/{job_id}/dev-shell/lease", token,
                "PATCH", {"seconds": 180})
            assert status == 200 and extended["deadline_at_ms"] > running["deadline_at_ms"]
            status, billing = request(manager_url + f"/v1/jobs/{job_id}/billing", token)
            assert status == 200 and billing["record_type"] == "live_estimate"
            assert billing["formula"].startswith("ceil(") and len(billing["lease_changes"]) >= 2
            status, _ = request(manager_url + f"/v1/jobs/{job_id}/dev-shell/grants", other_token,
                "POST", {"public_key": host_public})
            assert status == 404

            rc, output = interactive(str(client_binary), environment, ["dev-shell", job_id],
                "printf 'BGFM_DEV_SHELL_REATTACH_PASS\\n'; exit\n")
            if rc != 0 or "BGFM_DEV_SHELL_REATTACH_PASS" not in output:
                raise AssertionError(redact(f"reattachment failed rc={rc}\n{output}", secrets))
            assert "BGFM_DEV_SHELL_INTERACTIVE_PASS" not in output

            # Drive OpenSSH directly so a replay uses exactly the same key and grant,
            # rather than the CLI's intentional fresh-key reconnection behavior.
            direct_key = root / "client_ed25519"
            subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(direct_key)], check=True)
            direct_public = " ".join(direct_key.with_suffix(".pub").read_text().split()[:2])
            known_hosts = root / "known_hosts"
            known_hosts.write_text(f"[127.0.0.1]:{ssh_port} {host_public}\n")
            os.chmod(known_hosts, 0o600)
            ssh_environment = os.environ.copy()
            ssh_environment.pop("BGFM_TOKEN", None)
            ssh_environment.pop("BGFM_MANAGER_URL", None)

            def direct_arguments(grant_id):
                return ["-tt", "-i", str(direct_key),
                        "-o", "IdentitiesOnly=yes", "-o", "BatchMode=yes",
                        "-o", "StrictHostKeyChecking=yes",
                        "-o", "UserKnownHostsFile=" + str(known_hosts),
                        "-o", "GlobalKnownHostsFile=/dev/null",
                        "-o", "PasswordAuthentication=no", "-o", "KbdInteractiveAuthentication=no",
                        "-o", "PubkeyAuthentication=yes", "-o", "ClearAllForwardings=yes",
                        "-o", "PermitLocalCommand=no", "-p", str(ssh_port),
                        "-l", os.environ["USER"], "127.0.0.1", "bgfm-dev-shell " + grant_id]

            status, direct = request(manager_url + f"/v1/jobs/{job_id}/dev-shell/grants", token,
                "POST", {"public_key": direct_public})
            assert status == 201 and direct["endpoint"]["ssh_host_public_key"] == host_public
            direct_grant = direct["grant_id"]
            rc, output = interactive(shutil.which("ssh"), ssh_environment,
                direct_arguments(direct_grant),
                "printf 'BGFM_DIRECT_GRANT_PASS\\n'; exit\n", send_after=1)
            assert rc == 0 and "BGFM_DIRECT_GRANT_PASS" in output, redact(output, secrets)
            assert not (root / "node" / "dev-shell-grants" / f"{direct_grant}.json").exists()
            rc, output = interactive(shutil.which("ssh"), ssh_environment,
                direct_arguments(direct_grant), "exit\n", timeout=20, send_after=1)
            assert rc != 0, "a consumed grant/key pair authenticated again"

            status, expired = request(manager_url + f"/v1/jobs/{job_id}/dev-shell/grants", token,
                "POST", {"public_key": direct_public})
            assert status == 201
            time.sleep(max(0, expired["expires_at_ms"] / 1000 - time.time() + 0.4))
            rc, output = interactive(shutil.which("ssh"), ssh_environment,
                direct_arguments(expired["grant_id"]), "exit\n", timeout=20, send_after=1)
            assert rc != 0, "an expired SSH grant authenticated"

            status, _ = request(manager_url + f"/v1/jobs/{job_id}/cancel", token, "POST", {})
            assert status == 202
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline:
                status, final = request(manager_url + "/v1/jobs/" + job_id, token)
                if final["status"] == "CANCELED":
                    break
                time.sleep(0.05)
            assert final["status"] == "CANCELED", final
            status, ledger = request(manager_url + f"/v1/jobs/{job_id}/billing", token)
            assert status == 200 and ledger["record_type"] == "terminal_ledger"
            expected_cost = ((ledger["billable_runtime_ms"] * ledger["unit_price_micros_per_hour"] + 3_599_999)
                // 3_600_000)
            assert ledger["estimated_cost_micros"] == expected_cost
            assert 0 <= ledger["billable_runtime_ms"] <= ledger["finished_at_ms"] - ledger["started_at_ms"]
            assert not authorized.exists() or "bgfm-dev-shell:" not in authorized.read_text()
            rc, output = interactive(str(client_binary), environment, ["dev-shell", job_id], "exit\n", timeout=15)
            assert rc != 0 and "RUNNING" in output
            for name in ("sshd.stderr", "manager.stderr", "node.stderr"):
                content = (root / name).read_text()
                assert not any(secret in content for secret in secrets), f"credential leaked into {name}"
            print("BGFM_REAL_DEV_SHELL_ACCEPTANCE_PASS")
            print(json.dumps({"interactive": True, "reattach": True, "ownership_404": True,
                              "one_time_replay_rejected": True, "expired_grant_rejected": True,
                              "lease_extended": True, "terminal_grant_cleanup": True,
                              "billing_recomputed": ledger["estimated_cost_micros"] == expected_cost,
                              "service_logs_without_credentials": True,
                              "billing_record": ledger["record_type"], "job_id": job_id}, indent=2))
        except Exception:
            for name in ("sshd.stderr", "manager.stderr", "node.stderr"):
                path = root / name
                if path.exists():
                    print(f"--- {name} ---\n{redact(path.read_text(), secrets)}")
            raise
        finally:
            for process in reversed(processes):
                if process.poll() is None:
                    process.terminate()
            for process in reversed(processes):
                try:
                    process.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


if __name__ == "__main__":
    main()
