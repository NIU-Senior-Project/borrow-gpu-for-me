#!/usr/bin/env python3
"""Build and deploy one Manager and one Podman GPU Node over trusted SSH."""
import argparse
import base64
from contextlib import ExitStack
import hashlib
import ipaddress
import json
import os
from pathlib import Path
import re
import secrets as random_secrets
import shutil
import stat
import subprocess
import sys
import tempfile
import urllib.error
import urllib.parse
import urllib.request


SOURCE = Path(__file__).resolve().parent.parent
NAME = re.compile(r"[a-z0-9][a-z0-9._-]{0,63}")
ACCOUNT = re.compile(r"[a-z_][a-z0-9_-]{0,31}")
HOST = re.compile(r"[A-Za-z0-9_.@%:+,[\]-]{1,255}")
IDENTIFIER = re.compile(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,127}")
REMOTE_DIRECTORY = re.compile(r"/tmp/bgfm-deploy\.[A-Za-z0-9]{10}")
DIGEST = re.compile(r"sha256:[a-f0-9]{64}")
TERMINAL = "/usr/bin:/bin"
RUNNER_DEFAULTS = {
    "backend": "podman", "require_rootless": True, "require_isolated_runtime": False,
    "require_image_digest": True, "allowed_image_prefixes": ["docker.io/rocm/"],
    "runtime": "", "cpu_limit": "4.0", "memory_limit": "16g", "pids_limit": "512",
    "tmpfs_limit": "256m",
}
SHELL_DEFAULTS = {"enabled": True, "ssh_port": 22, "shell_path": "/bin/bash",
                  "max_session_seconds": 14400, "grant_seconds": 300}


class DeploymentError(RuntimeError):
    pass


def require(condition, message):
    if not condition:
        raise DeploymentError(message)


def ensure_private_directory(path):
    path = Path(path)
    require(path.is_absolute(), "the deployment state directory must be absolute")
    require(not path.is_symlink(), "the deployment state directory cannot be a symbolic link")
    path.mkdir(parents=True, exist_ok=True, mode=0o700)
    require(path.is_dir() and not path.is_symlink(), "invalid deployment state directory")
    mode = stat.S_IMODE(path.stat().st_mode)
    require(mode == 0o700, f"deployment state directory must be 0700, not {mode:04o}")
    return path


def read_private_json(path):
    path = Path(path)
    descriptor = os.open(path, os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0))
    try:
        metadata = os.fstat(descriptor)
        require(stat.S_ISREG(metadata.st_mode) and stat.S_IMODE(metadata.st_mode) == 0o600
                and metadata.st_size <= 1024 * 1024,
                "deployment secrets must be a regular 0600 file no larger than 1 MiB")
        try:
            return json.loads(os.read(descriptor, metadata.st_size + 1))
        except (UnicodeDecodeError, ValueError) as error:
            raise DeploymentError("invalid private deployment state") from error
    finally:
        os.close(descriptor)


def write_private_json(path, value):
    path = Path(path)
    require(not path.is_symlink(), "refusing to replace a symbolic link in deployment state")
    ensure_private_directory(path.parent)
    descriptor, temporary = tempfile.mkstemp(prefix=".state.", dir=path.parent)
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8") as stream:
            json.dump(value, stream, indent=2)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.chmod(temporary, 0o600)
        os.replace(temporary, path)
    finally:
        Path(temporary).unlink(missing_ok=True)


def http_origin(value, field):
    require(isinstance(value, str), f"{field} must be an HTTP(S) origin")
    parsed = urllib.parse.urlsplit(value)
    require(parsed.scheme in ("http", "https") and parsed.hostname and not parsed.username
            and not parsed.password and not parsed.path and not parsed.query and not parsed.fragment,
            f"{field} must be an HTTP(S) origin without credentials, path, query, or fragment")
    try:
        parsed.port
    except ValueError as error:
        raise DeploymentError(f"{field} has an invalid port") from error
    return value


def local_health_url(config, ready=False):
    host = config["bind_host"]
    try:
        address = ipaddress.ip_address(host)
        if address.is_unspecified:
            host = "::1" if address.version == 6 else "127.0.0.1"
    except ValueError:
        pass
    if ":" in host:
        host = "[" + host + "]"
    return f"http://{host}:{config['bind_port']}" + ("/readyz" if ready else "/healthz")


def ssh_fingerprint(public_key):
    fields = public_key.split()
    require(len(fields) >= 2 and fields[0] == "ssh-ed25519",
            "the Node must expose an ED25519 host public key")
    try:
        decoded = base64.b64decode(fields[1], validate=True)
    except ValueError as error:
        raise DeploymentError("invalid SSH ED25519 host public key") from error
    return "SHA256:" + base64.b64encode(hashlib.sha256(decoded).digest()).decode().rstrip("=")


def validate_common(service, role):
    require(isinstance(service, dict), f"{role} must be an object")
    require(isinstance(service.get("ssh_host"), str) and HOST.fullmatch(service["ssh_host"])
            and not service["ssh_host"].startswith("-"),
            f"{role}.ssh_host must be a trusted SSH host alias or user@host without whitespace")
    require(isinstance(service.get("service_user"), str)
            and ACCOUNT.fullmatch(service["service_user"]) and service["service_user"] != "root",
            f"{role}.service_user must be a non-root Unix account name")
    bind = service.get("bind_host")
    require(isinstance(bind, str) and bind and not any(char.isspace() for char in bind)
            and len(bind) <= 255 and "/" not in bind,
            f"{role}.bind_host must be a local IP address or hostname")
    require(type(service.get("bind_port")) is int and 1 <= service["bind_port"] <= 65535,
            f"{role}.bind_port must be a TCP port between 1 and 65535")
    insecure = service.get("allow_insecure_remote_http", False)
    require(type(insecure) is bool, f"{role}.allow_insecure_remote_http must be a Boolean")
    if parsed_is_remote_http(service.get("advertised_url", "http://127.0.0.1")):
        require(insecure is True,
                f"{role} uses remote plaintext HTTP; set allow_insecure_remote_http=true explicitly")
    if service.get("allow_insecure_remote_http") is not True:
        try:
            require(ipaddress.ip_address(bind).is_loopback,
                    f"{role} binds plaintext HTTP beyond loopback without explicit opt-in")
        except ValueError:
            require(bind == "localhost",
                    f"{role} binds plaintext HTTP beyond loopback without explicit opt-in")


def parsed_is_remote_http(url):
    parsed = urllib.parse.urlsplit(url) if isinstance(url, str) else None
    if not parsed or parsed.scheme != "http" or not parsed.hostname:
        return False
    try:
        return not ipaddress.ip_address(parsed.hostname).is_loopback
    except ValueError:
        return parsed.hostname != "localhost"


def validate_topology(root):
    require(isinstance(root, dict) and root.get("schema_version") == 1,
            "topology schema_version must be 1")
    require(isinstance(root.get("name"), str) and NAME.fullmatch(root["name"]),
            "name must contain 1-64 lowercase letters, digits, dots, underscores, or dashes")
    manager, node = root.get("manager"), root.get("node")
    validate_common(manager, "manager")
    validate_common(node, "node")
    manager_url = http_origin(manager.get("advertised_url"), "manager.advertised_url")
    callback = http_origin(node.get("callback_url"), "node.callback_url")
    if parsed_is_remote_http(callback):
        require(node.get("allow_insecure_remote_http") is True,
                "a remote plaintext callback URL requires explicit node opt-in")
    require(not any(key in manager for key in ("join_token", "state_directory")) and
            not any(key in node for key in ("join_token", "state_directory")),
            "tokens and state paths are generated separately; do not put them in topology")
    users = root.get("users")
    require(isinstance(users, list) and users, "at least one initial user is required")
    ids = set()
    for user in users:
        require(isinstance(user, dict) and isinstance(user.get("id"), str)
                and IDENTIFIER.fullmatch(user["id"]) and user["id"] not in ids,
                "user IDs must be unique simple identifiers")
        require(set(user) == {"id", "roles"} and isinstance(user["roles"], list)
                and user["roles"] and set(user["roles"]) <= {"user", "admin"},
                "each user needs id and nonempty roles chosen from user/admin")
        ids.add(user["id"])
    require(node.get("owner_id") in ids, "node.owner_id must name an initial user")
    devices = node.get("devices")
    require(isinstance(devices, list) and devices, "node.devices must list real configured GPUs")
    device_ids = set()
    for device in devices:
        require(isinstance(device, dict), "each GPU device must be an object")
        require(isinstance(device.get("id"), str) and IDENTIFIER.fullmatch(device["id"])
                and device["id"] not in device_ids and device.get("vendor") in ("AMD", "NVIDIA")
                and isinstance(device.get("model"), str) and 0 < len(device["model"]) <= 128
                and type(device.get("memory_mb")) is int and device["memory_mb"] > 0,
                "GPU devices need a unique ID, vendor, exact model, and positive memory")
        render = device.get("render_node")
        require(isinstance(render, str) and render.startswith("/dev/") and
                all(char.isalnum() or char in "_./-" for char in render),
                "GPU render_node must be a safe absolute /dev path")
        device_ids.add(device["id"])
    runner = {**RUNNER_DEFAULTS, **node.get("runner", {})}
    require(runner["backend"] == "podman" and runner["require_rootless"] is True
            and runner["require_image_digest"] is True,
            "deployment requires the rootless Podman backend and digest-pinned images")
    shell = {**SHELL_DEFAULTS, **node.get("dev_shell", {})}
    require(isinstance(shell["ssh_host"], str) and shell["ssh_host"]
            and not any(char.isspace() for char in shell["ssh_host"]),
            "node.dev_shell.ssh_host must be the client-reachable SSH hostname")
    require(type(shell["ssh_port"]) is int and 1 <= shell["ssh_port"] <= 65535
            and type(shell["enabled"]) is bool and 1 <= shell["max_session_seconds"] <= 86400
            and 1 <= shell["grant_seconds"] <= 3600
            and str(shell["shell_path"]).startswith("/"),
            "invalid dev-shell port, session/grant bounds, or shell path")
    images = node.get("images", [])
    require(isinstance(images, list), "node.images must be a list")
    for image in images:
        require(isinstance(image, str) and not any(char.isspace() for char in image)
                and "@" in image and DIGEST.fullmatch(image.rsplit("@", 1)[1])
                and any(image.startswith(prefix) for prefix in runner["allowed_image_prefixes"]),
                "each image must match an allowed prefix and carry a full SHA-256 digest")
    forbidden = [path for path, value in walk(root) if "token" in path[-1].lower()]
    require(not forbidden, "topology must not contain tokens; use --client-user for local login")
    return manager_url, callback, users, images


def walk(value, path=()):
    if isinstance(value, dict):
        for key, child in value.items():
            yield from walk(child, path + (str(key),))
    elif isinstance(value, list):
        for index, child in enumerate(value):
            yield from walk(child, path + (str(index),))
    else:
        yield path, value


def secret_state(store, topology, users):
    path = store / "secrets.json"
    if path.exists():
        saved = read_private_json(path)
        require(saved.get("schema_version") == 1 and saved.get("name") == topology["name"]
                and isinstance(saved.get("join_token"), str) and len(saved["join_token"]) >= 32
                and set(saved.get("user_tokens", {})) == {user["id"] for user in users}
                and all(isinstance(token, str) and len(token) >= 32
                        for token in saved["user_tokens"].values()),
                "private deployment state does not match this topology; refusing to rotate secrets")
        return saved, False
    saved = {"schema_version": 1, "name": topology["name"],
             "join_token": random_secrets.token_urlsafe(48),
             "user_tokens": {user["id"]: random_secrets.token_urlsafe(48) for user in users}}
    write_private_json(path, saved)
    return saved, True


def payloads(topology, saved, manager_url, callback, images, fingerprint):
    manager = {key: value for key, value in topology["manager"].items()
               if key not in ("ssh_host", "service_user", "advertised_url")}
    manager.update(join_token=saved["join_token"], users=[
        {"id": user["id"], "token": saved["user_tokens"][user["id"]], "roles": user["roles"]}
        for user in topology["users"]])
    node = {key: value for key, value in topology["node"].items()
            if key not in ("ssh_host", "service_user", "images")}
    node.update(manager_url=manager_url, callback_url=callback, join_token=saved["join_token"])
    node["runner"] = {**RUNNER_DEFAULTS, **node.get("runner", {})}
    node["dev_shell"] = {**SHELL_DEFAULTS, **node.get("dev_shell", {})}
    shell = {"enabled": node["dev_shell"]["enabled"], "trusted_host_key_fingerprint": fingerprint}
    return ({"schema_version": 1, "deployment": topology["name"], "role": "manager",
             "service_user": topology["manager"]["service_user"], "config": manager},
            {"schema_version": 1, "deployment": topology["name"], "role": "node",
             "service_user": topology["node"]["service_user"], "config": node,
             "images": images, "dev_shell": shell})


def run_checked(arguments, **kwargs):
    result = subprocess.run([str(argument) for argument in arguments], **kwargs)
    if result.returncode:
        raise DeploymentError(f"local command exited with status {result.returncode}: "
                              f"{Path(str(arguments[0])).name}")


class RemoteRole:
    """SSH commands carry paths only, never secrets, and use existing known_hosts."""
    def __init__(self, topology, role, binary):
        self.settings = topology[role]
        self.alias = self.settings["ssh_host"]
        self.role = role
        self.name = topology["name"]
        self.binary = Path(binary)
        self.directory = None

    def command(self, arguments, *, capture=False, privileged=False):
        remote = list(arguments)
        if privileged:
            remote = ["sudo", "--"] + remote
        ssh = ["ssh", "-o", "BatchMode=no", "-o", "StrictHostKeyChecking=yes"]
        if privileged:
            ssh.append("-tt")
        result = subprocess.run(ssh + ["--", self.alias, *remote], text=True,
                                stdout=subprocess.PIPE if capture else None,
                                stderr=subprocess.PIPE if capture else None,
                                timeout=3700 if not privileged else 3900)
        if result.returncode:
            detail = ("; " + (result.stderr or result.stdout).strip()) if capture else ""
            raise DeploymentError(f"remote {self.role} command failed{detail}")
        return result.stdout if capture else ""

    def upload(self, local, name):
        run_checked(["scp", "-p", "-o", "StrictHostKeyChecking=yes", "--",
                     local, f"{self.alias}:{self.directory}/{name}"])

    def __enter__(self):
        require(self.binary.is_file() and os.access(self.binary, os.X_OK),
                f"missing local executable for {self.role}: {self.binary}")
        output = self.command(["mktemp", "-d", "/tmp/bgfm-deploy.XXXXXXXXXX"], capture=True)
        self.directory = output.strip()
        require(REMOTE_DIRECTORY.fullmatch(self.directory), "unexpected remote staging path")
        try:
            # The service UID must be able to execute the uploaded binary. Do
            # not expose directory listings or change the separate 0600 payload.
            self.command(["chmod", "0711", self.directory])
            self.upload(SOURCE / "scripts" / "deploy_host.py", "deploy_host.py")
            self.upload(self.binary, self.role)
        except Exception:
            self.close()
            raise
        return self

    def apply(self, payload):
        with tempfile.TemporaryDirectory(prefix="bgfm-payload-", dir=tempfile.gettempdir()) as temp:
            path = Path(temp) / "payload.json"
            write_private_json(path, payload)
            self.upload(path, "payload.json")
        self.command(["python3", f"{self.directory}/deploy_host.py", "apply",
                      "--role", self.role, "--deployment", self.name,
                      "--payload", f"{self.directory}/payload.json",
                      "--binary", f"{self.directory}/{self.role}"], privileged=True)

    def host_key(self):
        output = self.command(["cat", "/etc/ssh/ssh_host_ed25519_key.pub"], capture=True)
        public_key = " ".join(output.strip().split()[:2])
        require(ssh_fingerprint(public_key), "missing trusted Node host public key")
        return public_key, ssh_fingerprint(public_key)

    def start(self, health_url):
        self.command(["python3", f"{self.directory}/deploy_host.py", "start",
                      "--role", self.role, "--deployment", self.name,
                      "--health-url", health_url], privileged=True)

    def close(self):
        if self.directory:
            subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=yes",
                            "--", self.alias, "rm", "-rf", "--", self.directory],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=20)
            self.directory = None

    def __exit__(self, *_):
        self.close()


def build_binaries(build_dir):
    build_dir = Path(build_dir).resolve()
    run_checked(["cmake", "-S", SOURCE, "-B", build_dir, "-DCMAKE_BUILD_TYPE=Release",
                 "-DBUILD_TESTING=OFF"])
    run_checked(["cmake", "--build", build_dir, "--parallel", str(os.cpu_count() or 2),
                 "--target", "bgfm-manager", "bgfm-node-agent", "bgfm"])
    return build_dir


def registered_inventory(manager_url, token, expected_node, fingerprint):
    request = urllib.request.Request(manager_url + "/v1/nodes",
                                     headers={"Authorization": "Bearer " + token})
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    try:
        with opener.open(request, timeout=10) as response:
            payload = json.loads(response.read(1024 * 1024))
    except (OSError, ValueError, urllib.error.URLError) as error:
        raise DeploymentError(f"authenticated inventory check failed: {error}") from error
    nodes = payload.get("nodes")
    require(isinstance(nodes, list) and len(nodes) == 1,
            "the new deployment should have exactly one registered Node")
    node = nodes[0]
    require(node.get("online") is True and node.get("name") == expected_node["node_name"]
            and node.get("callback_url") == expected_node["callback_url"]
            and node.get("devices") == expected_node["devices"],
            "registered Node name, callback, online lease, or configured GPU inventory does not match")
    shell = node.get("dev_shell")
    if expected_node["dev_shell"]["enabled"]:
        require(isinstance(shell, dict) and shell.get("ssh_host") ==
                expected_node["dev_shell"]["ssh_host"]
                and shell.get("ssh_port") == expected_node["dev_shell"]["ssh_port"]
                and shell.get("ssh_user") == expected_node["service_user"]
                and ssh_fingerprint(shell.get("ssh_host_public_key", "")) == fingerprint,
                "registered dev-shell endpoint does not match the trusted SSH host")
    else:
        require(shell is None, "disabled dev shell was unexpectedly advertised")
    return {key: node.get(key) for key in ("node_id", "name", "online", "callback_url",
                                           "devices", "dev_shell")}


def main(arguments=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--topology", required=True, help="non-secret deployment JSON")
    parser.add_argument("--state-dir", help="private directory, default: XDG state/deployments/NAME")
    parser.add_argument("--build-dir", default=str(SOURCE / "build-deploy"))
    parser.add_argument("--skip-build", action="store_true", help="use an already-built Release directory")
    parser.add_argument("--client-user", help="explicitly log this local CLI user in after deployment")
    args = parser.parse_args(arguments)
    topology_path = Path(args.topology).resolve()
    require(topology_path.is_file() and topology_path.stat().st_size <= 1024 * 1024,
            "topology must be a regular file no larger than 1 MiB")
    try:
        topology = json.loads(topology_path.read_text(encoding="utf-8"))
    except ValueError as error:
        raise DeploymentError("invalid topology JSON") from error
    manager_url, callback, users, images = validate_topology(topology)
    default_state = Path(os.environ.get("XDG_STATE_HOME", str(Path.home() / ".local/state")))
    store = Path(args.state_dir) if args.state_dir else default_state / "bgfm/deployments" / topology["name"]
    ensure_private_directory(store)
    for executable in ("cmake", "ssh", "scp"):
        require(shutil.which(executable), f"missing local prerequisite: {executable}")
    build_dir = Path(args.build_dir).resolve()
    if not args.skip_build:
        build_dir = build_binaries(build_dir)
    saved, fresh = secret_state(store, topology, users)
    require(args.client_user is None or args.client_user in saved["user_tokens"],
            "--client-user must name an initial user")
    print(f"Deployment state: {store} ({'created' if fresh else 'reused'}; tokens are not logged)")
    with ExitStack() as stack:
        manager = stack.enter_context(RemoteRole(topology, "manager", build_dir / "bgfm-manager"))
        node = stack.enter_context(RemoteRole(topology, "node", build_dir / "bgfm-node-agent"))
        print("Reading the Node host public key through its already-authenticated SSH connection")
        public_key, fingerprint = node.host_key() if topology["node"]["dev_shell"].get(
            "enabled", SHELL_DEFAULTS["enabled"]) else ("", "")
        manager_payload, node_payload = payloads(topology, saved, manager_url, callback, images, fingerprint)
        if topology["node"]["dev_shell"].get("enabled", True):
            node_payload["config"]["dev_shell"]["ssh_host_public_key"] = public_key
        print(f"Applying Manager on {manager.alias}; unfinished jobs will block this deployment")
        manager.apply(manager_payload)
        print(f"Applying Node on {node.alias}; existing jobs are not canceled")
        node.apply(node_payload)
        print("Starting Manager, then waiting for Node registration")
        manager.start(local_health_url(manager_payload["config"], ready=True))
        node.start(local_health_url(node_payload["config"]))
    owner_token = saved["user_tokens"][topology["node"]["owner_id"]]
    inventory = registered_inventory(manager_url, owner_token, topology["node"], fingerprint)
    write_private_json(store / "inventory.json", inventory)
    if args.client_user:
        require(args.client_user in saved["user_tokens"], "--client-user must name an initial user")
        command = [str(build_dir / "bgfm"), "login", "--manager", manager_url]
        result = subprocess.run(command, input=saved["user_tokens"][args.client_user] + "\n",
                                text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=20)
        require(result.returncode == 0, "local client login failed; deployment itself is healthy")
        try:
            print(json.dumps(json.loads(result.stdout)))
        except ValueError:
            print("Local client login succeeded")
    print("\nDeployment complete: services healthy, Node registered, advertised GPU inventory checked.")
    print(f"Manager: {manager_url}")
    print(f"SSH host key: {fingerprint or 'dev shell disabled'}")
    print(f"Private reusable tokens: {store / 'secrets.json'} (0600; do not commit or paste into chat)")
    print("This is not a real GPU workload or end-to-end interactive SSH acceptance test.")


if __name__ == "__main__":
    try:
        main()
    except (DeploymentError, OSError, subprocess.SubprocessError) as error:
        print(f"Deployment error: {error}", file=sys.stderr)
        sys.exit(1)
