#!/usr/bin/env python3
"""Privileged host-side implementation for deploy_cluster.py.

The controller uploads this file and a 0600 payload before invoking it through
an authenticated administrator channel. Token-bearing payloads are never echoed.
"""
import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import pwd
import grp
import re
import shutil
import socket
import stat
import subprocess
import sys
import tempfile
import time
import urllib.request


ROLES = {
    "manager": {
        "unit": "bgfm-manager.service",
        "config": Path("/etc/bgfm/manager.json"),
        "binary": Path("/usr/local/bin/bgfm-manager"),
        "config_variable": "BGFM_MANAGER_CONFIG",
    },
    "node": {
        "unit": "bgfm-node-agent.service",
        "config": Path("/etc/bgfm/node.json"),
        "binary": Path("/usr/local/bin/bgfm-node-agent"),
        "config_variable": "BGFM_NODE_CONFIG",
    },
}
TERMINAL_STATUSES = {"SUCCEEDED", "FAILED", "CANCELED", "TIMED_OUT", "LOST"}
SAFE_ACCOUNT = re.compile(r"[a-z_][a-z0-9_-]{0,31}")
SAFE_DEPLOYMENT = re.compile(r"[a-z0-9][a-z0-9._-]{0,63}")
_SECRET_VALUES = []


class DeploymentError(RuntimeError):
    pass


def remember_secrets(value):
    if isinstance(value, dict):
        for key, item in value.items():
            if "token" in key.lower() and isinstance(item, str):
                _SECRET_VALUES.append(item)
            remember_secrets(item)
    elif isinstance(value, list):
        for item in value:
            remember_secrets(item)


def redact(text):
    result = str(text)
    for secret in _SECRET_VALUES:
        if secret:
            result = result.replace(secret, "<redacted>")
    return result[:12000]


def read_json(path, maximum=8 * 1024 * 1024):
    path = Path(path)
    if path.is_symlink() or not path.is_file() or path.stat().st_size > maximum:
        raise DeploymentError(f"refusing a non-regular or oversized JSON file: {path}")
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise DeploymentError(f"cannot read protected JSON {path}: {error}") from error


def atomic_text(path, content, mode, owner=0, group=0):
    path = Path(path)
    if path.is_symlink():
        raise DeploymentError(f"refusing to replace a symbolic link: {path}")
    fd, temporary = tempfile.mkstemp(prefix=f".{path.name}.", dir=path.parent)
    temporary_path = Path(temporary)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as stream:
            stream.write(content)
            stream.flush()
            os.fsync(stream.fileno())
        os.chown(temporary_path, owner, group)
        os.chmod(temporary_path, mode)
        os.replace(temporary_path, path)
    finally:
        if temporary_path.exists():
            temporary_path.unlink()


def command(arguments, *, capture=False, timeout=120):
    result = subprocess.run(
        [str(item) for item in arguments],
        text=True,
        capture_output=capture,
        timeout=timeout,
    )
    if result.returncode:
        detail = "command failed"
        if capture:
            detail += ": " + ((result.stderr or result.stdout).strip()[-2000:])
        raise DeploymentError(detail)
    return result.stdout if capture else ""


def directory(path, owner, group, mode):
    path = Path(path)
    if path.is_symlink():
        raise DeploymentError(f"refusing a symbolic-link directory: {path}")
    path.mkdir(parents=True, exist_ok=True)
    if not path.is_dir():
        raise DeploymentError(f"not a directory: {path}")
    os.chown(path, owner, group)
    os.chmod(path, mode)


def account_record_path(role):
    return Path("/etc/bgfm") / (role + "-account.json")


def validate_account_record(record, user, role, deployment):
    """Validate immutable ownership before touching an account or its home."""
    group = grp.getgrgid(user.pw_gid)
    expected_home = str(Path("/home") / user.pw_name)
    required = {"schema_version": 1, "deployment": deployment, "role": role,
                "name": user.pw_name, "group": group.gr_name, "uid": user.pw_uid,
                "gid": user.pw_gid, "home": expected_home}
    if any(record.get(key) != value for key, value in required.items()):
        raise DeploymentError("service account does not match this deployment's ownership record")
    if user.pw_uid == 0 or user.pw_gid == 0 or group.gr_name != user.pw_name:
        raise DeploymentError("service account and its primary group must be dedicated and non-root")
    if record.get("home") != user.pw_dir:
        raise DeploymentError("the service account's registered home directory changed")
    home = Path(user.pw_dir)
    parent_metadata = home.parent.stat()
    metadata = home.stat()
    if home.is_symlink() or home.parent.is_symlink() or home.resolve() != home or \
            parent_metadata.st_uid != 0 or not stat.S_ISDIR(metadata.st_mode) or \
            metadata.st_uid != user.pw_uid:
        raise DeploymentError("service account must have its own non-symlink /home/NAME directory")
    return user, group, home


def account(name, login_shell, role, deployment):
    if not SAFE_ACCOUNT.fullmatch(name) or name == "root":
        raise DeploymentError("invalid service account name")
    directory("/etc/bgfm", 0, 0, 0o755)
    record_path = account_record_path(role)
    try:
        user = pwd.getpwnam(name)
    except KeyError:
        user = None
    if record_path.exists():
        if user is None:
            raise DeploymentError("the registered service account is missing; manual recovery is required")
        user, group, home = validate_account_record(read_json(record_path), user, role, deployment)
    else:
        if user is not None:
            raise DeploymentError(
                "refusing to adopt a pre-existing Unix account; choose a new dedicated account name")
        home = Path("/home") / name
        command(["useradd", "--create-home", "--user-group", "--home-dir", str(home),
                 "--shell", login_shell, "--password", "!", name])
        user = pwd.getpwnam(name)
        group = grp.getgrgid(user.pw_gid)
        if group.gr_name != name:
            raise DeploymentError("useradd did not create the expected dedicated primary group")
        record = {"schema_version": 1, "deployment": deployment, "role": role, "name": name,
                  "group": group.gr_name, "uid": user.pw_uid, "gid": user.pw_gid,
                  "home": user.pw_dir}
        # Persist before locking passwords or changing ownership so a retry can
        # distinguish our account from an unrelated human or system account.
        atomic_text(record_path, json.dumps(record, indent=2) + "\n", 0o600)
        user, group, home = validate_account_record(record, user, role, deployment)
    command(["passwd", "--lock", name], capture=True)
    os.chown(home, user.pw_uid, user.pw_gid)
    os.chmod(home, 0o750)
    return user, group, home


def first_free_subid(rows, size=65536):
    """Return a non-overlapping range from parsed name/start/count rows."""
    if size < 1:
        raise ValueError("range size must be positive")
    candidate = 100000
    for owner, start, count in sorted(rows, key=lambda row: row[1]):
        if start < 0 or count < 1:
            raise ValueError(f"invalid subordinate ID range for {owner}")
        if candidate + size <= start:
            break
        if candidate <= start + count - 1:
            candidate = start + count
    return candidate, candidate + size - 1


def allocate_subordinate_ids(user):
    for filename, option in (("/etc/subuid", "--add-subuids"),
                             ("/etc/subgid", "--add-subgids")):
        path = Path(filename)
        rows = []
        if path.exists():
            for line in path.read_text(encoding="utf-8").splitlines():
                if not line.strip() or line.lstrip().startswith("#"):
                    continue
                fields = line.split(":")
                if len(fields) != 3:
                    raise DeploymentError(f"malformed entry in {filename}")
                try:
                    rows.append((fields[0], int(fields[1]), int(fields[2])))
                except ValueError as error:
                    raise DeploymentError(f"invalid numeric range in {filename}") from error
        if any(name == user.pw_name for name, _, _ in rows):
            continue
        first, last = first_free_subid(rows)
        command(["usermod", option, f"{first}-{last}", user.pw_name])
        print(f"Allocated a private {Path(filename).name} range to {user.pw_name}")


def device_access_succeeds(user, path, groups):
    groups = sorted(set(groups) | {user.pw_gid})
    result = subprocess.run(["setpriv", f"--reuid={user.pw_uid}",
                             f"--regid={user.pw_gid}", "--groups",
                             ",".join(str(group) for group in groups),
                             "test", "-r", str(path), "-a", "-w", str(path)],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=5)
    return result.returncode == 0


def gpu_device_paths(devices):
    paths = set()
    for device in devices:
        if device.get("vendor") == "AMD":
            if not device.get("render_node"):
                raise DeploymentError("each AMD device requires an explicit render_node")
            paths.update(("/dev/kfd", device["render_node"]))
        elif device.get("vendor") == "NVIDIA" and device.get("render_node"):
            # This checks Unix access only; NVIDIA's CDI runtime remains an
            # explicitly documented external prerequisite.
            paths.add(device["render_node"])
    return sorted(paths)


def assert_gpu_access(user, devices, groups=None):
    paths = gpu_device_paths(devices)
    if not paths:
        raise DeploymentError("a Podman deployment requires explicit GPU device access")
    if groups is None:
        groups = set(os.getgrouplist(user.pw_name, user.pw_gid))
    for path in paths:
        device = Path(path)
        if not path.startswith("/dev/") or device.is_symlink() or not device.exists() or \
                not stat.S_ISCHR(device.stat().st_mode):
            raise DeploymentError(f"configured GPU path is not a direct character device: {path}")
        if not device_access_succeeds(user, device, groups):
            raise DeploymentError(
                f"service UID cannot read/write GPU device {path}; inspect its group/ACL policy")
    print(f"Verified GPU device read/write access for service UID {user.pw_uid}")


def provision_gpu_access(user, devices):
    groups = set(os.getgrouplist(user.pw_name, user.pw_gid))
    additions = set()
    for path in gpu_device_paths(devices):
        device = Path(path)
        if not path.startswith("/dev/") or device.is_symlink() or not device.exists() or \
                not stat.S_ISCHR(device.stat().st_mode):
            raise DeploymentError(f"configured GPU path is not a direct character device: {path}")
        if device_access_succeeds(user, device, groups | additions):
            continue
        metadata = device.stat()
        group = grp.getgrgid(metadata.st_gid)
        if metadata.st_gid == 0 or group.gr_name not in ("render", "video"):
            raise DeploymentError(
                f"GPU device {path} lacks service-UID access and is not owned by a safe "
                "render/video group; configure the vendor-supported udev/ACL policy first")
        additions.add(metadata.st_gid)
    if additions:
        names = sorted({grp.getgrgid(group).gr_name for group in additions})
        command(["usermod", "--append", "--groups", ",".join(names), user.pw_name])
        groups |= additions
        print(f"Added only required GPU supplementary groups: {', '.join(names)}")
    assert_gpu_access(user, devices, groups)


def require_supported_podman(user, environment, podman, devices):
    version = command(["runuser", "-u", user.pw_name, "--", *environment,
                       podman, "info", "--format", "{{.Version}}"], capture=True).strip()
    match = re.match(r"(\d+)\.(\d+)(?:\.(\d+))?", version)
    if not match:
        raise DeploymentError("cannot determine the installed Podman version")
    parsed = tuple(int(part or 0) for part in match.groups())
    if any(device.get("vendor") == "AMD" for device in devices) and parsed < (4, 3, 0):
        raise DeploymentError("AMD rootless keep-groups requires Podman 4.3 or newer")


def unfinished_in_node(state_directory):
    jobs = Path(state_directory) / "jobs"
    if not jobs.exists():
        return []
    unfinished = []
    for metadata in jobs.glob("job_*/metadata.json"):
        record = read_json(metadata)
        if record.get("status") not in TERMINAL_STATUSES:
            unfinished.append(record.get("job_id", "unknown"))
    return unfinished


def unfinished_in_manager(state_directory):
    snapshot = Path(state_directory) / "state.json"
    if not snapshot.exists():
        return []
    root = read_json(snapshot, 256 * 1024 * 1024)
    if root.get("schema_version") != 1 or not isinstance(root.get("jobs"), list):
        raise DeploymentError("cannot verify the persisted Manager job schema")
    return [job.get("job_id", "unknown") for job in root["jobs"]
            if job.get("status") not in TERMINAL_STATUSES]


def managed_unit(role, deployment):
    lines = (Path("/etc/systemd/system") / ROLES[role]["unit"]).read_text(
        encoding="utf-8").splitlines()
    values = [line.removeprefix("X-BGFM-Deployment=") for line in lines
              if line.startswith("X-BGFM-Deployment=")]
    return values == [deployment]


def assert_secret_continuity(role, config):
    existing = read_json(ROLES[role]["config"])
    if config.get("join_token") != existing.get("join_token"):
        raise DeploymentError("the join token cannot change without an explicit recovery procedure")
    if role == "manager":
        old_users = {user.get("id"): user.get("token") for user in existing.get("users", [])
                     if isinstance(user, dict)}
        new_users = {user.get("id"): user.get("token") for user in config.get("users", [])
                     if isinstance(user, dict)}
        if old_users != new_users:
            raise DeploymentError(
                "existing users and tokens must match the controller's private deployment state")


def assert_maintenance_safe(role, payload):
    spec = ROLES[role]
    config_path = spec["config"]
    unit_path = Path("/etc/systemd/system") / spec["unit"]
    managed = config_path.exists() or unit_path.exists()
    expected_user = "User=" + payload["service_user"]
    unit_text = unit_path.read_text(encoding="utf-8") if unit_path.exists() else ""
    if managed and (not managed_unit(role, payload["deployment"]) or
                    expected_user not in unit_text.splitlines() or not config_path.exists()):
        raise DeploymentError(
            f"{role} is not a complete deployment with this name; refusing to overwrite it")
    if managed:
        previous = read_json(config_path)
        state_directory = previous.get("state_directory")
        if state_directory != f"/var/lib/bgfm/{role}":
            raise DeploymentError("the managed service has an unexpected state directory")
        assert_secret_continuity(role, payload["config"])
        unfinished = (unfinished_in_manager(state_directory) if role == "manager"
                      else unfinished_in_node(state_directory))
        if unfinished:
            raise DeploymentError(
                f"{len(unfinished)} unfinished jobs remain; refusing to restart the service")
        return True
    # A manually configured service/listener is never implicitly adopted. A
    # partial failed install may leave an empty state directory and is safe to retry.
    config = payload["config"]
    try:
        with socket.create_connection((config["bind_host"], config["bind_port"]), timeout=1):
            raise DeploymentError("the configured service port already has an unmanaged listener")
    except (ConnectionRefusedError, TimeoutError, OSError) as error:
        if isinstance(error, DeploymentError):
            raise
    state = Path(f"/var/lib/bgfm/{role}")
    if state.exists() and any(state.iterdir()):
        raise DeploymentError("existing service state requires an explicit recovery procedure")
    return False


def stop_service(role):
    # Admission is stopped before configuration changes. Other host roles are
    # handled by the controller before the Manager is started again.
    command(["systemctl", "stop", ROLES[role]["unit"]])


def service_unit(role, user, deployment="test-cluster"):
    if not SAFE_DEPLOYMENT.fullmatch(deployment):
        raise DeploymentError("invalid deployment name")
    spec = ROLES[role]
    groups = grp.getgrgid(user.pw_gid).gr_name
    lines = [
        "[Unit]",
        f"Description=borrow-gpu-for-me {role} (managed deployment)",
        f"X-BGFM-Deployment={deployment}",
        "After=network-online.target",
        "Wants=network-online.target",
        "",
        "[Service]",
        "Type=simple",
        f"User={user.pw_name}",
        f"Group={groups}",
        f"Environment={spec['config_variable']}={spec['config']}",
        f"WorkingDirectory=/var/lib/bgfm/{role}",
        f"ExecStart={spec['binary']}",
        "Restart=on-failure",
        "RestartSec=3",
        "UMask=0077",
    ]
    if role == "manager":
        lines += [
            "NoNewPrivileges=true",
            "PrivateTmp=true",
            "ProtectSystem=strict",
            "ProtectHome=true",
            f"ReadWritePaths=/var/lib/bgfm/{role}",
        ]
    else:
        # Do not use %U here: it is not a portable way to express the selected
        # service UID in Environment= assignments of a system unit.
        lines += [
            f"Environment=HOME={user.pw_dir}",
            f"Environment=USER={user.pw_name}",
            f"Environment=LOGNAME={user.pw_name}",
            f"Environment=XDG_RUNTIME_DIR=/run/user/{user.pw_uid}",
            f"Environment=DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/{user.pw_uid}/bus",
        ]
    lines += ["", "[Install]", "WantedBy=multi-user.target", ""]
    return "\n".join(lines)


def validate_binary(path, user):
    if not path.is_file() or path.stat().st_size < 1024:
        raise DeploymentError("uploaded executable is missing or unexpectedly small")
    # With no config argument these product binaries only print usage and exit 2.
    # Do not run via the account's shell: Manager uses nologin on most systems.
    result = subprocess.run(
        ["setpriv", f"--reuid={user.pw_uid}", f"--regid={user.pw_gid}",
         "--clear-groups", str(path)],
        cwd="/", env={"PATH": "/usr/local/bin:/usr/bin:/bin", "HOME": user.pw_dir},
        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, timeout=10,
    )
    if result.returncode != 2 or "usage:" not in (result.stdout + result.stderr):
        raise DeploymentError("uploaded executable failed its dependency/startup preflight")


def install_role(role, payload, uploaded_binary):
    spec = ROLES[role]
    username = payload["service_user"]
    config = payload["config"]
    login_shell = "/bin/bash" if role == "node" and Path("/bin/bash").exists() else "/bin/sh"
    if role == "manager" and not Path("/usr/sbin/nologin").exists():
        login_shell = shutil.which("nologin") or "/bin/false"
    user, group, home = account(username, login_shell, role, payload["deployment"])
    if role == "node":
        provision_gpu_access(user, config["devices"])
        allocate_subordinate_ids(user)
        command(["loginctl", "enable-linger", username])
        command(["systemctl", "start", f"user@{user.pw_uid}.service"])
        runtime = Path(f"/run/user/{user.pw_uid}")
        if not (runtime / "bus").is_socket():
            raise DeploymentError("the dedicated account's user D-Bus socket is unavailable")

    directory("/etc/bgfm", 0, 0, 0o755)
    directory("/var/lib/bgfm", 0, 0, 0o755)
    directory(f"/var/lib/bgfm/{role}", user.pw_uid, user.pw_gid, 0o700)
    validate_binary(Path(uploaded_binary), user)

    config["state_directory"] = f"/var/lib/bgfm/{role}"
    if role == "node":
        podman = shutil.which("podman")
        if not podman or not Path(podman).is_absolute() or any(char.isspace() for char in podman):
            raise DeploymentError("Podman must resolve to a safe absolute executable path")
        config["runner"]["podman_binary"] = podman
        environment = ["env", f"HOME={home}", f"USER={username}", f"LOGNAME={username}",
                       f"XDG_RUNTIME_DIR=/run/user/{user.pw_uid}",
                       f"DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/{user.pw_uid}/bus",
                       "PATH=/usr/local/bin:/usr/bin:/bin"]
        rootless = command(["runuser", "-u", username, "--", *environment,
                            podman, "info", "--format", "{{.Host.Security.Rootless}}"],
                           capture=True).strip()
        if rootless != "true":
            raise DeploymentError("the dedicated Node account is not rootless in Podman")
        require_supported_podman(user, environment, podman, config["devices"])
        for image in payload.get("images", []):
            print(f"Pulling the configured digest-pinned image for {username}")
            command(["runuser", "-u", username, "--", *environment,
                     podman, "pull", image], timeout=3600)
        if payload.get("dev_shell", {}).get("enabled"):
            public_key = read_host_public_key()
            fingerprint = ssh_fingerprint(public_key)
            if fingerprint != payload["dev_shell"]["trusted_host_key_fingerprint"]:
                raise DeploymentError("Node host public key does not match the trusted SSH host identity")
            ssh_config = config["dev_shell"]
            ssh_config["ssh_user"] = username
            ssh_config["ssh_host_public_key"] = public_key
            ssh_config["authorized_keys_file"] = str(home / ".ssh" / "authorized_keys")
            ssh_config["agent_binary"] = str(spec["binary"])
            ssh_config["config_path"] = str(spec["config"])
            if not Path(ssh_config["shell_path"]).is_file() or not os.access(
                    ssh_config["shell_path"], os.X_OK):
                raise DeploymentError("the configured interactive shell is not executable")
            directory(home / ".ssh", user.pw_uid, user.pw_gid, 0o700)
            authorized = home / ".ssh" / "authorized_keys"
            if not authorized.exists():
                atomic_text(authorized, "", 0o600, user.pw_uid, user.pw_gid)
            if authorized.is_symlink() or not authorized.is_file():
                raise DeploymentError("authorized_keys must be a regular file")
            os.chown(authorized, user.pw_uid, user.pw_gid)
            os.chmod(authorized, 0o600)
            configure_sshd(username, authorized)

    remember_secrets(config)
    # Replacement files cannot alter ownership of an administrator-controlled
    # configuration. Service users can read but never modify it.
    atomic_text(spec["config"], json.dumps(config, indent=2) + "\n", 0o640, 0, user.pw_gid)
    installed_binary = Path(str(spec["binary"]) + ".new")
    shutil.copyfile(uploaded_binary, installed_binary)
    os.chown(installed_binary, 0, 0)
    os.chmod(installed_binary, 0o755)
    os.replace(installed_binary, spec["binary"])
    unit_path = Path("/etc/systemd/system") / spec["unit"]
    atomic_text(unit_path, service_unit(role, user, payload["deployment"]), 0o644)
    command(["systemctl", "daemon-reload"])
    command(["systemctl", "enable", spec["unit"]])
    command(["systemctl", "stop", spec["unit"]])
    print(f"{role}: binary, protected configuration and systemd unit installed; service is stopped")


def ssh_fingerprint(public_key):
    fields = public_key.split()
    if len(fields) < 2 or fields[0] != "ssh-ed25519":
        raise DeploymentError("only an SSH ED25519 host public key is accepted")
    try:
        raw = base64.b64decode(fields[1], validate=True)
    except ValueError as error:
        raise DeploymentError("host public key is not valid base64") from error
    digest = base64.b64encode(hashlib.sha256(raw).digest()).decode().rstrip("=")
    return "SHA256:" + digest


def read_host_public_key():
    public_key = Path("/etc/ssh/ssh_host_ed25519_key.pub").read_text(encoding="utf-8").strip()
    fields = public_key.split()
    if len(fields) < 2:
        raise DeploymentError("the host ED25519 public key is malformed")
    return " ".join(fields[:2])


def restore_text(path, original):
    if original is None:
        Path(path).unlink(missing_ok=True)
    else:
        content, mode, owner, group = original
        atomic_text(path, content, mode, owner, group)


def ssh_dropin(username, authorized):
    return f"""# Managed by the selected BGFM deployment; no global SSH policy changes.
Match User {username}
    AuthenticationMethods publickey
    PubkeyAuthentication yes
    PasswordAuthentication no
    KbdInteractiveAuthentication no
    AuthorizedKeysFile {authorized}
    DisableForwarding yes
    X11Forwarding no
    PermitTunnel no
    PermitTTY yes

Match all
"""


def effective_sshd(sshd, username):
    result = subprocess.run([sshd, "-T", "-C",
                             f"user={username},host=localhost,addr=127.0.0.1"],
                            capture_output=True, text=True, timeout=15)
    if result.returncode:
        raise DeploymentError("OpenSSH could not evaluate the dedicated account policy: " +
                              result.stderr.strip()[-2000:])
    values = {}
    for line in result.stdout.splitlines():
        fields = line.split(maxsplit=1)
        if len(fields) == 2 and fields[0] not in values:
            values[fields[0].lower()] = fields[1]
    return values


def verify_ssh_policy(sshd, username, authorized):
    effective = effective_sshd(sshd, username)
    expected = {"authenticationmethods": "publickey", "pubkeyauthentication": "yes",
                "passwordauthentication": "no", "kbdinteractiveauthentication": "no",
                "authorizedkeysfile": str(authorized), "disableforwarding": "yes",
                "x11forwarding": "no", "permittunnel": "no", "permittty": "yes",
                "strictmodes": "yes"}
    for key, value in expected.items():
        if effective.get(key) != value:
            raise DeploymentError(f"OpenSSH effective policy mismatch for the dedicated account: {key}")


def configure_sshd(username, authorized):
    sshd = shutil.which("sshd")
    main = Path("/etc/ssh/sshd_config")
    if not sshd or not main.is_file():
        raise DeploymentError("host OpenSSH server configuration is missing")
    # We never change this global option. A machine-wide administrator override
    # must be reviewed by the administrator rather than silently overridden here.
    if effective_sshd(sshd, username).get("strictmodes") != "yes":
        raise DeploymentError("effective OpenSSH StrictModes must be yes for the dedicated account")
    selected = None
    service_active = False
    socket_unit = None
    for candidate in ("sshd.service", "ssh.service"):
        if subprocess.run(["systemctl", "is-active", "--quiet", candidate],
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                          timeout=10).returncode == 0:
            selected = candidate
            service_active = True
            break
    if selected is None:
        for candidate in ("sshd.socket", "ssh.socket"):
            if subprocess.run(["systemctl", "is-active", "--quiet", candidate],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                              timeout=10).returncode == 0:
                socket_unit = candidate
                break
    installed_service = Path("/usr/lib/systemd/system/sshd.service").exists() or \
        Path("/etc/systemd/system/sshd.service").exists()
    if selected is None and socket_unit is None:
        selected = "sshd.service" if installed_service else "ssh.service"
    was_enabled = False
    if selected is not None and not service_active:
        was_enabled = subprocess.run(["systemctl", "is-enabled", "--quiet", selected],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                     timeout=10).returncode == 0

    include = "Include /etc/ssh/sshd_config.d/*.conf"
    original_main = (main.read_text(encoding="utf-8"), main.stat().st_mode & 0o777,
                     main.stat().st_uid, main.stat().st_gid)
    dropin = Path("/etc/ssh/sshd_config.d/60-bgfm-dev-shell.conf")
    original_dropin = None
    if dropin.exists():
        original_dropin = (dropin.read_text(encoding="utf-8"), dropin.stat().st_mode & 0o777,
                           dropin.stat().st_uid, dropin.stat().st_gid)
    lines = original_main[0].splitlines()
    has_include = any(line.split()[:1] and line.split()[0].lower() == "include"
                      and "/etc/ssh/sshd_config.d/*.conf" in line for line in lines
                      if line.strip() and not line.lstrip().startswith("#"))
    main_text = original_main[0] if has_include else include + "\n" + original_main[0]
    directory(dropin.parent, 0, 0, 0o755)
    activated_new_service = False
    try:
        restore_text(main, (main_text, 0o644, 0, 0) if not has_include else original_main)
        atomic_text(dropin, ssh_dropin(username, authorized), 0o644)
        result = subprocess.run([sshd, "-t"], capture_output=True, text=True, timeout=15)
        if result.returncode:
            raise DeploymentError("OpenSSH rejected the new configuration: " +
                                  result.stderr.strip()[-2000:])
        verify_ssh_policy(sshd, username, authorized)
        if selected is not None:
            if subprocess.run(["systemctl", "is-active", "--quiet", selected],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                              timeout=10).returncode == 0:
                command(["systemctl", "reload", selected])
            else:
                activated_new_service = True
                command(["systemctl", "enable", "--now", selected])
    except Exception as error:
        restore_text(main, original_main)
        restore_text(dropin, original_dropin)
        if selected is not None:
            rollback_commands = [["systemctl", "stop", selected]] if activated_new_service \
                else [["systemctl", "reload", selected]]
            if activated_new_service and not was_enabled:
                rollback_commands.append(["systemctl", "disable", selected])
            rollback_failed = False
            for rollback_command in rollback_commands:
                rollback = subprocess.run(rollback_command, stdout=subprocess.DEVNULL,
                                          stderr=subprocess.DEVNULL, timeout=20)
                rollback_failed |= rollback.returncode != 0
            if rollback_failed:
                raise DeploymentError(
                    "SSH files were restored, but daemon rollback failed; inspect SSH before retrying") from error
        raise DeploymentError("OpenSSH deployment failed; previous configuration was restored") from error
    if socket_unit:
        print("OpenSSH policy validated; new socket-activated connections will use it")
    else:
        print("OpenSSH policy validated and reloaded; only the dedicated account is restricted")


def start_role(role, health_url, deployment):
    spec = ROLES[role]
    config = read_json(spec["config"])
    remember_secrets(config)
    if not managed_unit(role, deployment):
        raise DeploymentError("refusing to start a service not owned by this deployment")
    if role == "node":
        record = read_json(account_record_path(role))
        user = pwd.getpwnam(record.get("name", ""))
        validate_account_record(record, user, role, deployment)
        assert_gpu_access(user, config.get("devices", []))
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    deadline = time.monotonic() + 25
    try:
        command(["systemctl", "start", spec["unit"]], timeout=90)
        while time.monotonic() < deadline:
            try:
                with opener.open(health_url, timeout=1) as response:
                    if response.status == 200:
                        if role == "manager" or json.loads(response.read(4096)).get("registered") is True:
                            print(f"{role}: service is healthy" + (" and registered" if role == "node" else ""))
                            return
            except (OSError, ValueError):
                pass
            time.sleep(0.2)
        raise DeploymentError(f"{role} did not become healthy before timeout")
    except Exception:
        subprocess.run(["systemctl", "stop", spec["unit"]], timeout=20,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            logs = subprocess.run(["journalctl", "-u", spec["unit"], "-n", "12", "--no-pager",
                                   "--output=cat"], text=True, capture_output=True, timeout=10)
            if logs.stdout:
                print(redact(logs.stdout), file=sys.stderr)
        except (OSError, subprocess.SubprocessError):
            pass
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("apply", "start"))
    parser.add_argument("--role", choices=tuple(ROLES), required=True)
    parser.add_argument("--payload")
    parser.add_argument("--binary")
    parser.add_argument("--health-url")
    parser.add_argument("--deployment", required=True)
    arguments = parser.parse_args()
    if not SAFE_DEPLOYMENT.fullmatch(arguments.deployment):
        raise DeploymentError("invalid deployment name")
    if os.geteuid() != 0:
        raise DeploymentError("host deployment must run as root through an administrator channel")
    if arguments.action == "apply":
        if not arguments.payload or not arguments.binary:
            raise DeploymentError("apply requires --payload and --binary")
        payload = read_json(arguments.payload)
        remember_secrets(payload)
        if payload.get("schema_version") != 1 or payload.get("role") != arguments.role \
                or payload.get("deployment") != arguments.deployment \
                or not SAFE_ACCOUNT.fullmatch(payload.get("service_user", "")) \
                or payload.get("service_user") == "root" \
                or not isinstance(payload.get("config"), dict):
            raise DeploymentError("invalid deployment payload")
        # Fail before any account, SSH or filesystem mutation.
        already_managed = assert_maintenance_safe(arguments.role, payload)
        # A first installation has no unit to stop. Conversely, an existing
        # managed unit that cannot be stopped must abort the deployment.
        if already_managed:
            stop_service(arguments.role)
        # Close the admission race between the initial check and stop. Newly
        # accepted work must already be durable before a clean service stop.
        assert_maintenance_safe(arguments.role, payload)
        install_role(arguments.role, payload, arguments.binary)
    else:
        if not arguments.health_url:
            raise DeploymentError("start requires --health-url")
        start_role(arguments.role, arguments.health_url, arguments.deployment)

if __name__ == "__main__":
    try:
        main()
    except Exception as error:
        print(f"Deployment error: {redact(error)}", file=sys.stderr)
        sys.exit(1)
