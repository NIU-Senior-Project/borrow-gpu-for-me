#!/usr/bin/env python3
"""Executable product acceptance using three real binaries and real HTTP sockets."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import tempfile
import time
import urllib.request


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def wait_http(url, process, timeout=8):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"process exited early: {process.returncode}; {process.stderr.read()}")
        try:
            with urllib.request.urlopen(url + "/healthz", timeout=0.5) as response:
                if response.status == 200:
                    return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError("health endpoint did not become ready")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", default="build")
    args = parser.parse_args()
    build = Path(args.build_dir).resolve()
    binaries = {name: build / name for name in ("bgfm", "bgfm-manager", "bgfm-node-agent")}
    for name, path in binaries.items():
        if not path.is_file():
            raise SystemExit(f"missing {name}: {path}; build the project first")

    manager = None
    node = None
    checks = []
    # Respect TMPDIR on CI and developer machines; never require an
    # agent-specific directory such as /tmp/opencode to exist.
    with tempfile.TemporaryDirectory(prefix="bgfm-acceptance-") as temporary:
        root = Path(temporary)
        manager_port = free_port()
        manager_url = f"http://127.0.0.1:{manager_port}"
        tokens = {
            "alice": "acceptance-alice-token-0123456789",
            "bob": "acceptance-bob-token-0123456789ab",
            "admin": "acceptance-admin-token-0123456789",
        }
        join = "acceptance-only-node-join-token-0123456789"
        manager_config = {
            "bind_host": "127.0.0.1", "bind_port": manager_port,
            "state_directory": str(root / "manager"), "join_token": join,
            "users": [
                {"id": "alice", "token": tokens["alice"], "roles": ["user"]},
                {"id": "bob", "token": tokens["bob"], "roles": ["user"]},
                {"id": "admin", "token": tokens["admin"], "roles": ["admin"]},
            ],
            "heartbeat_lease_ms": 1000, "lost_after_ms": 3000,
            "poll_interval_ms": 25, "retention_seconds": 3600,
        }
        node_config = {
            "manager_url": manager_url, "bind_host": "127.0.0.1", "bind_port": 0,
            "state_directory": str(root / "node"), "node_name": "acceptance-node",
            "owner_id": "alice", "join_token": join,
            "devices": [
                {"id": "fake0", "vendor": "AMD", "model": "Acceptance GPU", "memory_mb": 8192, "render_node": "/dev/null"},
                {"id": "fake1", "vendor": "NVIDIA", "model": "Acceptance GPU", "memory_mb": 8192, "render_node": ""},
            ],
            "runner": {"backend": "fake", "fake_delay_ms": 45},
            "initial_price_micros_per_hour": 100, "currency": "USD",
            "retention_seconds": 3600,
        }
        (root / "manager.json").write_text(json.dumps(manager_config))
        (root / "node.json").write_text(json.dumps(node_config))
        os.chmod(root / "manager.json", 0o600)
        os.chmod(root / "node.json", 0o600)
        manager_out = (root / "manager.stdout").open("w")
        manager_err = (root / "manager.stderr").open("w")
        node_out = (root / "node.stdout").open("w")
        node_err = (root / "node.stderr").open("w")

        def start_manager():
            process = subprocess.Popen([str(binaries["bgfm-manager"]), "--config", str(root / "manager.json")],
                                       stdout=manager_out, stderr=manager_err)
            wait_http(manager_url, process)
            return process

        client_environment = os.environ.copy()
        client_environment["XDG_CONFIG_HOME"] = str(root / "dotfiles")
        client_environment["HOME"] = str(root / "home")
        client_environment.pop("BGFM_MANAGER_URL", None)
        client_environment.pop("BGFM_TOKEN", None)

        def cli(arguments, user=None, expect=0, input_text=None):
            environment = client_environment.copy()
            # Explicit credentials remain supported as temporary overrides. Normal
            # calls intentionally provide neither URL nor token and must use dotfiles.
            if user is not None:
                environment["BGFM_MANAGER_URL"] = manager_url
                environment["BGFM_TOKEN"] = tokens[user]
            result = subprocess.run([str(binaries["bgfm"])] + [str(item) for item in arguments],
                                    env=environment, text=True, input=input_text,
                                    capture_output=True, timeout=15)
            if expect is not None and result.returncode != expect:
                raise AssertionError(f"CLI {arguments} rc={result.returncode}, expected={expect}\nstdout={result.stdout}\nstderr={result.stderr}")
            return result

        def status(job_id):
            return json.loads(cli(["status", job_id]).stdout)

        def wait_job(job_id, wanted=None, timeout=8):
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                current = status(job_id)
                if current["status"] in ("SUCCEEDED", "FAILED", "CANCELED", "TIMED_OUT", "LOST"):
                    if wanted and current["status"] != wanted:
                        raise AssertionError(f"unexpected terminal job: {current}")
                    return current
                time.sleep(0.05)
            raise AssertionError(f"job did not complete: {status(job_id)}")

        try:
            manager = start_manager()
            login = cli(["login", "--manager", manager_url], input_text=tokens["alice"] + "\n")
            config_path = root / "dotfiles" / "bgfm" / "config.json"
            assert cli(["config", "path"]).stdout.strip() == str(config_path)
            assert config_path.is_file()
            assert oct(config_path.stat().st_mode & 0o777) == "0o600"
            assert oct(config_path.parent.stat().st_mode & 0o777) == "0o700"
            shown = json.loads(cli(["config", "show"]).stdout)
            assert shown["manager_url"] == manager_url and shown["token_configured"] is True
            assert tokens["alice"] not in login.stdout + login.stderr
            assert tokens["alice"] not in json.dumps(shown)
            cli(["config", "set", "--manager", manager_url + "/"])
            updated = json.loads(cli(["config", "show"]).stdout)
            assert updated["manager_url"] == manager_url and updated["token_configured"] is True
            checks.append("client-managed XDG dotfiles login, private permissions and redacted config")

            node = subprocess.Popen([str(binaries["bgfm-node-agent"]), "--config", str(root / "node.json")],
                                    stdout=node_out, stderr=node_err)
            # Registration completes before node startup prints; manager listing is authoritative.
            deadline = time.monotonic() + 8
            while True:
                listed = json.loads(cli(["nodes"]).stdout)["nodes"]
                if listed:
                    break
                if node.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f"node did not register: {node_err.read()}")
                time.sleep(0.05)
            node_id = listed[0]["node_id"]
            assert listed[0]["online"] and "node_token" not in listed[0]
            checks.append("authenticated node registration and sanitized capability listing")

            script = root / "hello.sh"
            script.write_text("#!/bin/sh\necho acceptance\n")
            request = ["submit", "--file", script, "--image", "fake:latest", "--max-price", "100",
                       "--timeout", "5", "--idempotency-key", "acceptance-submit-key-0001"]
            submitted = json.loads(cli(request).stdout)
            repeated = json.loads(cli(request).stdout)
            assert repeated["job_id"] == submitted["job_id"]
            job = wait_job(submitted["job_id"], "SUCCEEDED")
            job_id = job["job_id"]
            assert job["gpu_ids"] == ["fake0"]
            logs = cli(["logs", job_id, "--follow", "--json"]).stdout
            assert '"terminal": true' in logs and "fake execution succeeded" in logs
            artifacts = json.loads(cli(["artifacts", job_id]).stdout)["artifacts"]
            assert artifacts[0]["name"] == "result.txt"
            download = root / "downloaded.txt"
            cli(["download", job_id, "result.txt", "--output", download])
            assert hashlib.sha256(download.read_bytes()).hexdigest() == artifacts[0]["sha256"]
            usage = json.loads(cli(["usage", job_id]).stdout)
            assert usage["estimated_cost_micros"] >= 1 and usage["unit_price_micros_per_hour"] == 100
            forbidden = cli(["status", job_id], user="bob", expect=2)
            assert '"JOB_NOT_FOUND"' in forbidden.stderr
            checks.append("idempotent submit, success, incremental logs, artifact hash, usage and ownership")

            fail_script = root / "fail.sh"
            fail_script.write_text("FAIL\n")
            failed = wait_job(json.loads(cli(["submit", "--file", fail_script, "--image", "fake:latest",
                                               "--max-price", "100"]).stdout)["job_id"], "FAILED")
            assert failed["error"]["code"] == "WORKLOAD_FAILED" and "7" in failed["error"]["message"]
            sleep_script = root / "sleep.sh"
            sleep_script.write_text("SLEEP\n")
            timed = json.loads(cli(["submit", "--file", sleep_script, "--image", "fake:latest",
                                    "--max-price", "100", "--timeout", "1"]).stdout)
            assert wait_job(timed["job_id"], "TIMED_OUT")["error"]["code"] == "EXECUTION_TIMEOUT"
            cancel = json.loads(cli(["submit", "--file", sleep_script, "--image", "fake:latest",
                                     "--max-price", "100", "--timeout", "10"]).stdout)
            # Cancellation is idempotent. A transient node-confirmation failure is
            # explicitly retryable, but bound retries and reject every other error.
            for _ in range(20):
                cancel_result = cli(["cancel", cancel["job_id"]], expect=None)
                if cancel_result.returncode == 0:
                    break
                assert "CANCEL_NOT_CONFIRMED" in cancel_result.stderr, cancel_result.stderr
                time.sleep(0.1)
            else:
                raise AssertionError("node did not confirm cancellation after bounded retries")
            wait_job(cancel["job_id"], "CANCELED")
            checks.append("non-zero exit, absolute deadline and idempotent cancellation through CLI")

            cli(["drain", node_id])
            queued = json.loads(cli(["submit", "--file", script, "--image", "fake:latest",
                                     "--max-price", "100", "--queue-timeout", "1"]).stdout)
            drained = wait_job(queued["job_id"], "FAILED")
            assert drained["error"]["code"] == "QUEUE_DEADLINE_EXCEEDED"
            cli(["undrain", node_id])
            follow = cli(["run", "--file", script, "--image", "fake:latest", "--max-price", "100"])
            assert "fake execution succeeded" in follow.stdout and '"SUCCEEDED"' in follow.stderr
            metrics = json.loads(cli(["metrics"], user="admin").stdout)
            assert metrics["nodes_online"] == 1
            checks.append("owner drain, queue rejection, reconnectable run and administrator metrics")

            # Stop both daemons cleanly, restart Manager alone and verify durable history.
            node.send_signal(signal.SIGTERM)
            assert node.wait(timeout=10) == 0
            node = None
            manager.send_signal(signal.SIGTERM)
            assert manager.wait(timeout=10) == 0
            manager = None
            manager = start_manager()
            persisted = wait_job(job_id, "SUCCEEDED")
            assert persisted["artifacts"][0]["sha256"] == artifacts[0]["sha256"]
            assert oct((root / "manager" / "state.json").stat().st_mode & 0o777) == "0o600"
            checks.append("clean process shutdown, restart, durable history and private state permissions")

            cli(["logout"])
            assert not config_path.exists()
            logged_out = json.loads(cli(["config", "show"]).stdout)
            assert logged_out["token_configured"] is False
            persisted = json.loads(cli(["status", job_id], user="alice").stdout)
            assert persisted["status"] == "SUCCEEDED"
            checks.append("client logout removes saved credentials while explicit overrides still work")

            summary = {"status": "PASS", "backend": "fake-control-plane-only", "checks": checks,
                       "job_id": job_id, "artifact_sha256": artifacts[0]["sha256"]}
            print(json.dumps(summary, indent=2))
        finally:
            for process in (node, manager):
                if process is not None and process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait(timeout=3)
            for stream in (manager_out, manager_err, node_out, node_err):
                stream.close()


if __name__ == "__main__":
    main()
