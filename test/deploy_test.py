#!/usr/bin/env python3
"""Offline tests for deployment planning and privileged host-side safety."""
import base64
import copy
import hashlib
import json
import os
from pathlib import Path
import stat
import sys
import tempfile
import types
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import deploy_cluster as controller  # noqa: E402
import deploy_host as host  # noqa: E402


KEY_BODY = base64.b64encode(b"deployment-test-ed25519-public-key").decode()
PUBLIC_KEY = "ssh-ed25519 " + KEY_BODY
FINGERPRINT = "SHA256:" + base64.b64encode(
    hashlib.sha256(base64.b64decode(KEY_BODY)).digest()).decode().rstrip("=")
TEST_TOKEN = "offline-test-token-0123456789abcdef-not-live"


def topology():
    value = json.loads((ROOT / "config/deployment.example.json").read_text())
    value["manager"].update(ssh_host="manager-admin", service_user="bgfm-manager",
                            bind_host="127.0.0.1", bind_port=18080,
                            advertised_url="http://127.0.0.1:18080",
                            allow_insecure_remote_http=False)
    value["node"].update(ssh_host="node-admin", service_user="bgfm-shell",
                         bind_host="127.0.0.1", bind_port=18081,
                         callback_url="http://127.0.0.1:18081",
                         allow_insecure_remote_http=False)
    return value


class ControllerTests(unittest.TestCase):
    def setUp(self):
        controller._temp_dir = tempfile.TemporaryDirectory(prefix="bgfm-deploy-test-")
        self.temp = Path(controller._temp_dir.name)

    def tearDown(self):
        controller._temp_dir.cleanup()

    def validated(self, value=None):
        value = value or topology()
        return value, controller.validate_topology(value)

    def test_example_is_nonsecret_and_has_pinned_gpu_image(self):
        text = (ROOT / "config/deployment.example.json").read_text()
        self.assertNotIn("join_token", text)
        self.assertNotIn('"token"', text)
        value, (_, _, users, images) = self.validated()
        self.assertEqual(users[0]["id"], "alice")
        self.assertIn("@sha256:", images[0])
        self.assertEqual(value["node"]["devices"][0]["render_node"], "/dev/dri/renderD128")

    def test_accepts_colocated_loopback_cluster(self):
        _, (manager_url, callback, _, _) = self.validated()
        self.assertEqual(manager_url, "http://127.0.0.1:18080")
        self.assertEqual(callback, "http://127.0.0.1:18081")
        self.assertEqual(controller.local_health_url({"bind_host": "0.0.0.0", "bind_port": 8080},
                                                     ready=True),
                         "http://127.0.0.1:8080/readyz")

    def test_rejects_implicit_remote_http_fake_runner_and_unpinned_images(self):
        value = topology()
        value["manager"]["advertised_url"] = "http://192.0.2.10:18080"
        with self.assertRaisesRegex(controller.DeploymentError, "explicitly"):
            controller.validate_topology(value)
        value = topology()
        value["node"]["runner"] = {"backend": "fake"}
        with self.assertRaisesRegex(controller.DeploymentError, "rootless Podman"):
            controller.validate_topology(value)
        value = topology()
        value["node"]["images"] = ["docker.io/rocm/dev-ubuntu-22.04:latest"]
        with self.assertRaisesRegex(controller.DeploymentError, "full SHA-256"):
            controller.validate_topology(value)

    def test_rejects_tokens_in_topology_and_invalid_devices(self):
        value = topology()
        value["manager"]["join_token"] = TEST_TOKEN
        with self.assertRaisesRegex(controller.DeploymentError, "do not put them"):
            controller.validate_topology(value)
        value = topology()
        value["node"]["owner_id"] = "nobody"
        with self.assertRaisesRegex(controller.DeploymentError, "owner_id"):
            controller.validate_topology(value)
        value = topology()
        value["node"]["devices"][0]["render_node"] = "/tmp/not-a-device"
        with self.assertRaisesRegex(controller.DeploymentError, "render_node"):
            controller.validate_topology(value)
        value = topology()
        value["users"].append(value["users"][0].copy())
        with self.assertRaisesRegex(controller.DeploymentError, "unique"):
            controller.validate_topology(value)

    def test_payload_separates_control_channels_and_preserves_images(self):
        value, (manager_url, callback, _, images) = self.validated()
        saved = {"join_token": TEST_TOKEN, "user_tokens": {"alice": TEST_TOKEN}}
        manager, node = controller.payloads(value, saved, manager_url, callback, images, FINGERPRINT)
        self.assertNotIn("ssh_host", manager["config"])
        self.assertNotIn("service_user", manager["config"])
        self.assertEqual(manager["config"]["users"][0]["token"], TEST_TOKEN)
        self.assertEqual(node["config"]["callback_url"], callback)
        self.assertEqual(node["config"]["runner"]["backend"], "podman")
        self.assertTrue(node["config"]["runner"]["require_rootless"])
        self.assertEqual(node["images"], images)
        self.assertEqual(node["dev_shell"]["trusted_host_key_fingerprint"], FINGERPRINT)

    def test_unknown_client_user_is_rejected_before_remote_staging(self):
        topology_path = self.temp / "cluster.json"
        topology_path.write_text(json.dumps(topology()))
        with mock.patch.object(controller, "RemoteRole") as remote, \
                self.assertRaisesRegex(controller.DeploymentError, "client-user"):
            controller.main(["--topology", str(topology_path), "--state-dir", str(self.temp / "state"),
                             "--build-dir", str(self.temp / "build"), "--skip-build",
                             "--client-user", "nobody"])
        remote.assert_not_called()

    def test_private_state_reuses_tokens_and_requires_0600(self):
        value = topology()
        store = self.temp / "state"
        first, created = controller.secret_state(store, value, value["users"])
        second, recreated = controller.secret_state(store, value, value["users"])
        self.assertTrue(created)
        self.assertFalse(recreated)
        self.assertEqual(first, second)
        self.assertEqual(stat.S_IMODE(store.stat().st_mode), 0o700)
        self.assertEqual(stat.S_IMODE((store / "secrets.json").stat().st_mode), 0o600)
        self.assertGreaterEqual(len(first["join_token"]), 32)
        other = topology()
        other["name"] = "different-cluster"
        with self.assertRaisesRegex(controller.DeploymentError, "refusing to rotate"):
            controller.secret_state(store, other, other["users"])
        (store / "secrets.json").chmod(0o644)
        with self.assertRaisesRegex(controller.DeploymentError, "0600"):
            controller.secret_state(store, value, value["users"])

    def test_host_key_comment_is_canonical_and_fingerprint_matches(self):
        value = topology()
        remote = controller.RemoteRole(value, "node", self.temp / "node")
        with mock.patch.object(remote, "command", return_value=PUBLIC_KEY + " root@host\n"):
            public_key, fingerprint = remote.host_key()
        self.assertEqual(public_key, PUBLIC_KEY)
        self.assertEqual(fingerprint, FINGERPRINT)
        self.assertEqual(controller.ssh_fingerprint(PUBLIC_KEY + " admin@node"), FINGERPRINT)

    def test_staged_binary_is_traversable_without_listing_or_exposing_payload(self):
        value = topology()
        binary = self.temp / "bgfm-manager"
        binary.write_text("offline test executable")
        binary.chmod(0o755)
        remote = controller.RemoteRole(value, "manager", binary)
        remote.command = mock.Mock(return_value="/tmp/bgfm-deploy.Abcd123456\n")
        remote.upload = mock.Mock()
        with mock.patch.object(remote, "close"):
            remote.__enter__()
        self.assertEqual(remote.command.call_args_list[1].args[0],
                         ["chmod", "0711", "/tmp/bgfm-deploy.Abcd123456"])
        self.assertEqual(remote.upload.call_args_list[1].args[1], "manager")
        remote.directory = None

    def test_ssh_requires_known_hosts_and_apply_does_not_put_tokens_in_argv(self):
        value, (manager_url, callback, _, images) = self.validated()
        saved = {"join_token": TEST_TOKEN, "user_tokens": {"alice": TEST_TOKEN}}
        manager, _ = controller.payloads(value, saved, manager_url, callback, images, FINGERPRINT)
        remote = controller.RemoteRole(value, "manager", self.temp / "manager")
        remote.directory = "/tmp/bgfm-deploy.Abcd123456"
        remote.command = mock.Mock()
        uploaded_modes = []

        def upload(path, name):
            uploaded_modes.append((name, stat.S_IMODE(Path(path).stat().st_mode)))

        remote.upload = upload
        remote.apply(manager)
        self.assertIn(("payload.json", 0o600), uploaded_modes)
        arguments = remote.command.call_args.args[0]
        self.assertEqual(arguments[:2], ["python3", "/tmp/bgfm-deploy.Abcd123456/deploy_host.py"])
        self.assertTrue(remote.command.call_args.kwargs["privileged"])
        self.assertNotIn(TEST_TOKEN, " ".join(arguments))
        with mock.patch.object(controller.subprocess, "run") as execute:
            remote.close()
        close_arguments = execute.call_args.args[0]
        self.assertIn("StrictHostKeyChecking=yes", close_arguments)
        self.assertNotIn("ssh-keyscan", close_arguments)

    def test_inventory_authenticates_and_checks_capability(self):
        value = topology()
        public = {key: value["node"][key] for key in
                  ("node_name", "callback_url", "devices", "dev_shell")}
        node = {"node_id": "node_offline-test", "name": public["node_name"], "online": True,
                "callback_url": public["callback_url"], "devices": public["devices"],
                "dev_shell": {"ssh_host": public["dev_shell"]["ssh_host"], "ssh_port": 22,
                              "ssh_user": "bgfm-shell", "ssh_host_public_key": PUBLIC_KEY}}
        request_seen = []

        class Response:
            def __enter__(self):
                return self

            def __exit__(self, *_):
                pass

            def read(self, _):
                return json.dumps({"nodes": [node]}).encode()

        class Opener:
            def open(self, request, timeout):
                request_seen.append(request)
                self.timeout = timeout
                return Response()

        with mock.patch.object(controller.urllib.request, "build_opener", return_value=Opener()):
            inventory = controller.registered_inventory("http://127.0.0.1:18080", TEST_TOKEN,
                                                        value["node"], FINGERPRINT)
        self.assertEqual(request_seen[0].get_header("Authorization"), "Bearer " + TEST_TOKEN)
        self.assertNotIn("token", json.dumps(inventory).lower())
        self.assertEqual(inventory["devices"], value["node"]["devices"])
        node["dev_shell"]["ssh_host_public_key"] = PUBLIC_KEY.replace(KEY_BODY,
                                                                   base64.b64encode(b"other").decode())
        with mock.patch.object(controller.urllib.request, "build_opener", return_value=Opener()), \
                self.assertRaisesRegex(controller.DeploymentError, "trusted SSH host"):
            controller.registered_inventory("http://127.0.0.1:18080", TEST_TOKEN,
                                            value["node"], FINGERPRINT)


class HostTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="bgfm-host-test-")
        self.temp = Path(self.temporary.name)
        host._SECRET_VALUES.clear()

    def tearDown(self):
        self.temporary.cleanup()

    def test_subordinate_ids_do_not_overlap(self):
        first, last = host.first_free_subid([("alice", 100000, 65536), ("bob", 200000, 65536)])
        self.assertEqual((first, last), (265536, 331071))
        first, last = host.first_free_subid([("future", 200000, 65536)])
        self.assertEqual((first, last), (100000, 165535))
        with self.assertRaises(ValueError):
            host.first_free_subid([("bad", -2, 65536)])

    def test_unfinished_jobs_are_detected_from_actual_persisted_status(self):
        state = self.temp / "manager"
        state.mkdir()
        jobs = [
            {"job_id": "job_queued", "status": "QUEUED"},
            {"job_id": "job_running", "status": "RUNNING"},
            {"job_id": "job_canceled", "status": "CANCELED"},
            {"job_id": "job_lost", "status": "LOST"},
        ]
        (state / "state.json").write_text(json.dumps({"schema_version": 1, "jobs": jobs}))
        self.assertEqual(host.unfinished_in_manager(state), ["job_queued", "job_running"])
        (state / "jobs/job_terminal").mkdir(parents=True)
        (state / "jobs/job_terminal/metadata.json").write_text(
            json.dumps({"job_id": "job_terminal", "status": "CANCELED"}))
        self.assertEqual(host.unfinished_in_node(state), [])

    def test_maintenance_rejects_unfinished_jobs_before_restart(self):
        config_path = self.temp / "manager.json"
        payload = {"schema_version": 1, "deployment": "test-cluster", "service_user": "bgfm-manager",
                   "config": {"bind_host": "127.0.0.1", "bind_port": 18080,
                              "join_token": TEST_TOKEN,
                              "users": [{"id": "alice", "token": TEST_TOKEN, "roles": ["user"]}]}}
        config_path.write_text(json.dumps({"state_directory": "/var/lib/bgfm/manager",
                                           **payload["config"]}))
        units = self.temp / "units"
        units.mkdir()
        (units / "bgfm-manager.service").write_text(
            "[Unit]\nX-BGFM-Deployment=test-cluster\n[Service]\nUser=bgfm-manager\n")
        real_path = host.Path

        def fake_path(value):
            return units if str(value) == "/etc/systemd/system" else real_path(value)

        with mock.patch.dict(host.ROLES["manager"], {"config": config_path}), \
                mock.patch.object(host, "Path", side_effect=fake_path), \
                mock.patch.object(host, "unfinished_in_manager", return_value=["job_queued"]):
            with self.assertRaisesRegex(host.DeploymentError, "unfinished jobs"):
                host.assert_maintenance_safe("manager", payload)
        with mock.patch.dict(host.ROLES["manager"], {"config": config_path}), \
                mock.patch.object(host, "Path", side_effect=fake_path), \
                mock.patch.object(host, "unfinished_in_manager", return_value=[]):
            host.assert_maintenance_safe("manager", payload)
        changed = copy.deepcopy(payload)
        changed["config"]["join_token"] = TEST_TOKEN + "-changed"
        with mock.patch.dict(host.ROLES["manager"], {"config": config_path}), \
                mock.patch.object(host, "Path", side_effect=fake_path):
            with self.assertRaisesRegex(host.DeploymentError, "join token"):
                host.assert_maintenance_safe("manager", changed)

    def test_binary_preflight_does_not_require_a_login_shell(self):
        binary = self.temp / "bgfm-manager"
        binary.write_bytes(b"offline-binary-placeholder" * 100)
        user = types.SimpleNamespace(pw_name="bgfm-manager", pw_gid=999, pw_uid=999,
                                     pw_dir="/home/bgfm-manager")
        completed = types.SimpleNamespace(returncode=2, stdout="", stderr="usage: bgfm-manager")
        with mock.patch.object(host.subprocess, "run", return_value=completed) as execute:
            host.validate_binary(binary, user)
        arguments = execute.call_args.args[0]
        self.assertEqual(arguments[0], "setpriv")
        self.assertIn("--reuid=999", arguments)
        self.assertIn("--regid=999", arguments)
        self.assertNotIn("runuser", arguments)
        self.assertNotIn("/usr/sbin/nologin", arguments)

    def test_jobs_are_rechecked_after_manager_admission_stops(self):
        payload = {"schema_version": 1, "deployment": "test-cluster", "role": "manager",
                   "service_user": "bgfm-manager", "config": {"join_token": TEST_TOKEN}}
        events = []
        def check(role, value):
            events.append((role, "checked"))
            return True

        with mock.patch.object(host.os, "geteuid", return_value=0), \
                mock.patch.object(host, "read_json", return_value=payload), \
                mock.patch.object(host, "assert_maintenance_safe", side_effect=check), \
                mock.patch.object(host, "stop_service",
                                  side_effect=lambda role: events.append((role, "stopped"))), \
                mock.patch.object(host, "install_role",
                                  side_effect=lambda role, value, binary: events.append((role, "installed"))), \
                mock.patch.object(host.sys, "argv", ["deploy_host.py", "apply", "--role", "manager",
                                                     "--deployment", "test-cluster",
                                                     "--payload", "/private/payload.json",
                                                     "--binary", "/private/bgfm-manager"]):
            host.main()
        self.assertEqual(events, [("manager", "checked"), ("manager", "stopped"),
                                  ("manager", "checked"), ("manager", "installed")])

    def test_fresh_install_does_not_stop_a_nonexistent_unit(self):
        payload = {"schema_version": 1, "deployment": "test-cluster", "role": "manager",
                   "service_user": "bgfm-manager", "config": {"join_token": TEST_TOKEN}}
        with mock.patch.object(host.os, "geteuid", return_value=0), \
                mock.patch.object(host, "read_json", return_value=payload), \
                mock.patch.object(host, "assert_maintenance_safe", return_value=False) as check, \
                mock.patch.object(host, "stop_service") as stop, \
                mock.patch.object(host, "install_role") as install, \
                mock.patch.object(host.sys, "argv", ["deploy_host.py", "apply", "--role", "manager",
                                                     "--deployment", "test-cluster",
                                                     "--payload", "/private/payload.json",
                                                     "--binary", "/private/bgfm-manager"]):
            host.main()
        self.assertEqual(check.call_count, 2)
        stop.assert_not_called()
        install.assert_called_once()

    def test_existing_unix_account_is_never_silently_adopted(self):
        user = types.SimpleNamespace(pw_name="young", pw_gid=1000, pw_uid=1000,
                                     pw_dir="/home/young")
        with mock.patch.object(host.pwd, "getpwnam", return_value=user), \
                mock.patch.object(host, "account_record_path",
                                  return_value=self.temp / "no-account-record.json"), \
                mock.patch.object(host, "directory"), \
                mock.patch.object(host, "command") as execute, \
                mock.patch.object(host.os, "chown") as chown:
            with self.assertRaisesRegex(host.DeploymentError, "pre-existing Unix account"):
                host.account("young", "/bin/sh", "node", "test-cluster")
        execute.assert_not_called()
        chown.assert_not_called()

    def test_managed_account_uid_must_match_ownership_record(self):
        user = types.SimpleNamespace(pw_name="bgfm-shell", pw_gid=1001, pw_uid=1001,
                                     pw_dir="/home/bgfm-shell")
        group = types.SimpleNamespace(gr_name="bgfm-shell")
        record = {"schema_version": 1, "deployment": "test-cluster", "role": "node",
                  "name": "bgfm-shell", "group": "bgfm-shell", "uid": 1099, "gid": 1001,
                  "home": "/home/bgfm-shell"}
        with mock.patch.object(host.grp, "getgrgid", return_value=group), \
                self.assertRaisesRegex(host.DeploymentError, "ownership record"):
            host.validate_account_record(record, user, "node", "test-cluster")

    def test_gpu_provisioning_adds_only_required_render_group(self):
        user = types.SimpleNamespace(pw_name="bgfm-shell", pw_gid=1001, pw_uid=1001,
                                     pw_dir="/home/bgfm-shell")
        render_group = types.SimpleNamespace(gr_name="render")
        devices = [{"vendor": "AMD", "render_node": "/dev/dri/renderD128"}]
        real_path = host.Path

        class Device:
            def __init__(self, path):
                self.path = path

            def __str__(self):
                return self.path

            def is_symlink(self):
                return False

            def exists(self):
                return True

            def stat(self):
                return types.SimpleNamespace(st_gid=986, st_mode=stat.S_IFCHR | 0o660)

        with mock.patch.object(host, "Path", side_effect=lambda value: Device(str(value))
                               if str(value).startswith("/dev/") else real_path(value)), \
                mock.patch.object(host.grp, "getgrgid", return_value=render_group), \
                mock.patch.object(host.os, "getgrouplist", return_value=[1001]), \
                mock.patch.object(host, "device_access_succeeds",
                                  side_effect=lambda user, path, groups: 986 in groups), \
                mock.patch.object(host, "command") as execute:
            host.provision_gpu_access(user, devices)
        arguments = execute.call_args.args[0]
        self.assertEqual(arguments, ["usermod", "--append", "--groups", "render", "bgfm-shell"])
        self.assertNotIn("root", arguments)

    def test_root_owned_restricted_gpu_device_is_not_opened_through_root_group(self):
        user = types.SimpleNamespace(pw_name="bgfm-shell", pw_gid=1001, pw_uid=1001,
                                     pw_dir="/home/bgfm-shell")
        real_path = host.Path

        class Device:
            def __init__(self, path):
                self.path = path

            def __str__(self):
                return self.path

            def is_symlink(self):
                return False

            def exists(self):
                return True

            def stat(self):
                return types.SimpleNamespace(st_gid=0, st_mode=stat.S_IFCHR | 0o660)

        with mock.patch.object(host, "Path", side_effect=lambda value: Device(str(value))
                               if str(value).startswith("/dev/") else real_path(value)), \
                mock.patch.object(host, "device_access_succeeds", return_value=False), \
                mock.patch.object(host.os, "getgrouplist", return_value=[1001]), \
                mock.patch.object(host, "command") as execute, \
                self.assertRaisesRegex(host.DeploymentError, "safe"):
            host.provision_gpu_access(user, [{"vendor": "AMD", "render_node": "/dev/dri/renderD128"}])
        execute.assert_not_called()

    def test_amd_requires_podman_with_keep_groups_support(self):
        user = types.SimpleNamespace(pw_name="bgfm-shell")
        with mock.patch.object(host, "command", return_value="4.2.4\n"), \
                self.assertRaisesRegex(host.DeploymentError, "4.3 or newer"):
            host.require_supported_podman(user, [], "/usr/bin/podman", [{"vendor": "AMD"}])
        with mock.patch.object(host, "command", return_value="5.8.1\n"):
            host.require_supported_podman(user, [], "/usr/bin/podman", [{"vendor": "AMD"}])

    def test_systemd_uses_actual_node_uid_and_manager_config(self):
        user = types.SimpleNamespace(pw_name="bgfm-shell", pw_gid=1042, pw_uid=1042,
                                     pw_dir="/home/bgfm-shell")
        group = types.SimpleNamespace(gr_name="bgfm-shell")
        with mock.patch.object(host.grp, "getgrgid", return_value=group):
            unit = host.service_unit("node", user, "test-cluster")
        self.assertIn("X-BGFM-Deployment=test-cluster", unit)
        self.assertIn("User=bgfm-shell", unit)
        self.assertIn("Environment=XDG_RUNTIME_DIR=/run/user/1042", unit)
        self.assertIn("DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1042/bus", unit)
        self.assertNotIn("/run/user/0", unit)
        self.assertNotIn("%U", unit)
        with mock.patch.object(host.grp, "getgrgid", return_value=group):
            manager = host.service_unit("manager", user, "test-cluster")
        self.assertIn("BGFM_MANAGER_CONFIG=/etc/bgfm/manager.json", manager)
        self.assertNotIn("DBUS_SESSION", manager)

    def test_ssh_dropin_is_account_scoped_and_failure_restores_files(self):
        main_path = self.temp / "sshd_config"
        dropin_path = self.temp / "60-bgfm-dev-shell.conf"
        main_original = "Include /etc/ssh/sshd_config.d/*.conf\nPasswordAuthentication yes\n"
        dropin_original = "# previous administrator drop-in\n"
        main_path.write_text(main_original)
        dropin_path.write_text(dropin_original)
        service_path = self.temp / "sshd.service"
        service_path.write_text("[Service]\n")
        authorized = Path("/home/bgfm-shell/.ssh/authorized_keys")
        dropin = host.ssh_dropin("bgfm-shell", authorized)
        self.assertIn("Match User bgfm-shell", dropin)
        self.assertIn("AuthenticationMethods publickey", dropin)
        self.assertIn("DisableForwarding yes", dropin)
        self.assertIn("PasswordAuthentication no", dropin)
        self.assertIn("Match all", dropin)
        self.assertNotIn("StrictModes", dropin)
        policy = {"strictmodes": "yes", "authenticationmethods": "publickey",
                  "pubkeyauthentication": "yes", "passwordauthentication": "no",
                  "kbdinteractiveauthentication": "no", "authorizedkeysfile": str(authorized),
                  "disableforwarding": "yes", "x11forwarding": "no", "permittunnel": "no",
                  "permittty": "yes"}
        real_path = host.Path
        mappings = {"/etc/ssh/sshd_config": main_path,
                    "/etc/ssh/sshd_config.d/60-bgfm-dev-shell.conf": dropin_path,
                    "/usr/lib/systemd/system/sshd.service": service_path}

        def fake_run(arguments, **_):
            code = 1 if "is-active" in arguments or "is-enabled" in arguments else 0
            return types.SimpleNamespace(returncode=code, stdout="", stderr="")

        real_atomic = host.atomic_text

        def test_atomic(path, content, mode, owner=0, group=0):
            return real_atomic(path, content, mode, os.getuid(), os.getgid())

        with mock.patch.object(host, "Path", side_effect=lambda value: mappings.get(
                str(value), real_path(value))), \
                mock.patch.object(host.shutil, "which", return_value="/fake/sshd"), \
                mock.patch.object(host, "effective_sshd", return_value=policy), \
                mock.patch.object(host, "directory"), \
                mock.patch.object(host, "atomic_text", side_effect=test_atomic), \
                mock.patch.object(host.subprocess, "run", side_effect=fake_run) as processes, \
                mock.patch.object(host, "command",
                                  side_effect=host.DeploymentError("injected SSH start failure")), \
                self.assertRaisesRegex(host.DeploymentError, "previous configuration was restored"):
            host.configure_sshd("bgfm-shell", authorized)
        self.assertEqual(main_path.read_text(), main_original)
        self.assertEqual(dropin_path.read_text(), dropin_original)
        rollback_calls = [call.args[0] for call in processes.call_args_list
                          if call.args[0][:2] in (["systemctl", "stop"], ["systemctl", "disable"])]
        self.assertEqual(rollback_calls, [["systemctl", "stop", "sshd.service"],
                                          ["systemctl", "disable", "sshd.service"]])

    def test_token_redaction_covers_nested_tokens(self):
        host.remember_secrets({"users": [{"token": TEST_TOKEN}],
                               "node": {"node_token": "other-offline-node-token"}})
        self.assertNotIn(TEST_TOKEN, host.redact("token=" + TEST_TOKEN))
        self.assertNotIn("other-offline-node-token", host.redact("other-offline-node-token"))

    def test_private_manager_config_is_root_owned_and_read_only_to_service_group(self):
        path = self.temp / "manager.json"
        host.atomic_text(path, json.dumps({"join_token": TEST_TOKEN}) + "\n", 0o640,
                         owner=os.getuid(), group=os.getgid())
        self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o640)
        alias = self.temp / "link"
        alias.symlink_to(path)
        with self.assertRaisesRegex(host.DeploymentError, "symbolic link"):
            host.atomic_text(alias, "{}", 0o600)


if __name__ == "__main__":
    unittest.main()
