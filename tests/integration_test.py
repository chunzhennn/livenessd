#!/usr/bin/env python3
import argparse
import hashlib
import hmac
import http.server
import json
import os
from pathlib import Path
import signal
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

SECRET = "integration-test-secret"


def free_port(host="127.0.0.1"):
    family = socket.AF_INET6 if ":" in host else socket.AF_INET
    with socket.socket(family) as sock:
        sock.bind((host, 0))
        return sock.getsockname()[1]


def wait_for(predicate, message, timeout=12):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(0.05)
    raise RuntimeError(f"timed out: {message}")


def run(command, cwd):
    subprocess.run(command, cwd=cwd, check=True, stdout=subprocess.DEVNULL)


def make_certificates(directory, openssl):
    run([openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
         "-subj", "/CN=liveness integration CA", "-keyout", "ca.key", "-out", "ca.pem"], directory)
    for name, subject, san in [
        ("server", "/CN=localhost", "subjectAltName=DNS:localhost,IP:127.0.0.1,IP:::1"),
        ("agent-one", "/CN=agent-one", "subjectAltName=DNS:agent-one"),
    ]:
        run([openssl, "req", "-newkey", "rsa:2048", "-nodes", "-subj", subject,
             "-keyout", f"{name}.key", "-out", f"{name}.csr"], directory)
        (directory / f"{name}.ext").write_text(
            san + "\nextendedKeyUsage=serverAuth,clientAuth\n", encoding="utf-8")
        run([openssl, "x509", "-req", "-days", "1", "-in", f"{name}.csr",
             "-CA", "ca.pem", "-CAkey", "ca.key", "-CAcreateserial",
             "-extfile", f"{name}.ext", "-out", f"{name}.pem"], directory)


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        if urllib.parse.urlsplit(self.path).path != "/health":
            self.send_response(404)
            self.end_headers()
            return
        status = int(Path(self.server.status_file).read_text(encoding="utf-8").strip())
        self.send_response(status)
        self.send_header("Content-Length", "2")
        self.end_headers()
        self.wfile.write(b"ok")

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        expected = "sha256=" + hmac.new(SECRET.encode(), body, hashlib.sha256).hexdigest()
        if not hmac.compare_digest(expected, self.headers.get("X-Liveness-Signature", "")):
            self.send_response(401)
            self.end_headers()
            return
        event = json.loads(body)
        if event.get("id") != self.headers.get("X-Liveness-Event-Id"):
            self.send_response(400)
            self.end_headers()
            return
        with self.server.events_lock:
            self.server.events.append(event)
        self.send_response(204)
        self.send_header("Content-Length", "0")
        self.end_headers()


class Receiver(http.server.ThreadingHTTPServer):
    daemon_threads = True


def agent_config(args, directory, target_url):
    return f"""agent_id: agent-one
server_address: "{args.server_address}"
heartbeat_interval_ms: 200
reconnect_initial_ms: 100
reconnect_max_ms: 500
result_batch_size: 10
max_pending_results: 100
tls:
  ca_cert: {directory}/ca.pem
  certificate: {directory}/agent-one.pem
  private_key: {directory}/agent-one.key
groups:
  - name: web
    interval_ms: 200
    concurrency: 2
    timeout_ms: 500
    targets:
{args.targets(target_url)}
"""


def one_target(target_url):
    targets = f"""      - id: site
        type: https
        url: {target_url}
        timeout_ms: 500
        expected_status_min: 200
        expected_status_max: 299"""
    if os.environ.get("LIVENESS_TEST_PING") == "1":
        targets += """
      - id: loopback
        type: ping
        host: 127.0.0.1
        timeout_ms: 200"""
    return targets


def ipv6_target(target_url):
    return one_target(target_url) + """
      - id: ping-v6
        type: ping
        host: "::1"
        timeout_ms: 300"""


def two_targets(target_url):
    return one_target(target_url) + f"""
      - id: site-two
        type: https
        url: {target_url}
        timeout_ms: 500
        expected_status_min: 200
        expected_status_max: 299"""


class Arguments:
    pass


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--server-binary", required=True)
    parser.add_argument("--agent-binary", required=True)
    parser.add_argument("--openssl", default="openssl")
    parser.add_argument("--gdb-server", action="store_true", help=argparse.SUPPRESS)
    cli = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="liveness-integration-") as temporary:
        directory = Path(temporary)
        make_certificates(directory, cli.openssl)
        status_file = directory / "status"
        status_file.write_text("200", encoding="utf-8")
        target_port = free_port()
        use_ipv6 = os.environ.get("LIVENESS_TEST_IPV6") == "1"
        if use_ipv6 and not ipv6_loopback_available():
            print("IPv6 loopback is unavailable; skipping")
            return 77
        if use_ipv6:
            class IpV6Receiver(Receiver):
                address_family = socket.AF_INET6

            target = IpV6Receiver(("::", target_port), Handler)
        else:
            target = Receiver(("127.0.0.1", target_port), Handler)
        tls_context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls_context.load_cert_chain(directory / "server.pem", directory / "server.key")
        target.socket = tls_context.wrap_socket(target.socket, server_side=True)
        target.status_file = str(status_file)
        target.events = []
        target.events_lock = threading.Lock()
        threading.Thread(target=target.serve_forever, daemon=True).start()
        target_host = "[::1]" if use_ipv6 else "127.0.0.1"
        target_url = f"https://{target_host}:{target_port}/health"

        listen_host = "::1" if use_ipv6 else "127.0.0.1"
        grpc_host = f"[{listen_host}]" if ":" in listen_host else listen_host
        server_port = free_port(listen_host)
        args = Arguments()
        args.server_port = server_port
        args.server_address = f"{grpc_host}:{server_port}"
        args.targets = one_target
        agent_path = directory / "agent.yaml"
        agent_path.write_text(agent_config(args, directory, target_url), encoding="utf-8")
        server_path = directory / "server.yaml"
        server_path.write_text(f"""listen_address: "{args.server_address}"
bind_address: "{args.server_address}"
heartbeat_interval_ms: 200
heartbeat_timeout_ms: 600
allowed_agents: [agent-one]
tls:
  ca_cert: {directory}/ca.pem
  certificate: {directory}/server.pem
  private_key: {directory}/server.key
limits:
  max_groups_per_agent: 10
  max_targets_per_group: 10
  max_group_concurrency: 4
webhooks:
  - url: https://{target_host}:{target_port}/events
    signing_secret: {SECRET}
    timeout_ms: 500
    max_attempts: 2
    initial_backoff_ms: 10
    max_backoff_ms: 20
    queue_capacity: 100
""", encoding="utf-8")

        processes = []
        logs = []
        agent = None
        tls_environment = dict(os.environ, SSL_CERT_FILE=str(directory / "ca.pem"))
        try:
            server_log = (directory / "server.log").open("w+")
            logs.append(server_log)
            server_command = [cli.server_binary, "--config", str(server_path)]
            if cli.gdb_server:
                server_command = ["gdb", "-batch", "-ex", "run", "-ex", "bt", "--args"] + server_command
            server = subprocess.Popen(server_command, stdout=server_log, stderr=subprocess.STDOUT,
                                      env=tls_environment)
            processes.append(server)
            wait_for(lambda: server.poll() is not None or
                     can_connect(args.server_port, listen_host), "server startup")
            started = wait_for_event(target, "server.started", lambda event: True,
                                     "server.started payload")
            assert started["old_state"] == "STARTING", started
            assert started["new_state"] == "RUNNING", started
            assert "agent_id" not in started, started
            assert "group_name" not in started, started
            assert "target_id" not in started, started
            clear_events(target)

            agent_log = (directory / "agent.log").open("w+")
            logs.append(agent_log)
            agent = subprocess.Popen([cli.agent_binary, "--config", str(agent_path)],
                                     stdout=agent_log, stderr=subprocess.STDOUT,
                                     env=tls_environment)
            processes.append(agent)

            time.sleep(0.8)
            with target.events_lock:
                assert not target.events, f"unexpected initial events: {target.events}"

            if os.environ.get("LIVENESS_TEST_IPV6") == "1":
                args.targets = ipv6_target
                agent_path.write_text(agent_config(args, directory, target_url), encoding="utf-8")
                os.kill(agent.pid, signal.SIGHUP)
                time.sleep(0.8)
                with target.events_lock:
                    assert not target.events, f"IPv6 target unexpectedly down: {target.events}"
                args.targets = one_target
                agent_path.write_text(agent_config(args, directory, target_url), encoding="utf-8")
                os.kill(agent.pid, signal.SIGHUP)
                time.sleep(0.4)
                clear_events(target)

            status_file.write_text("500", encoding="utf-8")
            wait_for(lambda: has_events(target, {"target.down", "group.down"}), "down events")
            group_down = wait_for_event(
                target, "group.down", lambda event: event.get("group_name") == "web",
                "group.down payload")
            assert group_down.get("targets"), f"group.down has no per-target state: {group_down}"
            detail = {item["target_id"]: item for item in group_down["targets"]}
            assert set(detail) == {"site"}, detail
            assert detail["site"]["health"] == "DOWN", detail
            assert detail["site"]["error"], detail
            assert detail["site"]["url"].startswith("https://"), detail
            # observed_at_unix_ms comes from the agent clock and must be real.
            assert detail["site"]["observed_at_unix_ms"] > 0, detail
            assert group_down["targets_down"] == 1, group_down
            clear_events(target)
            status_file.write_text("200", encoding="utf-8")
            wait_for(lambda: has_events(target, {"target.recovered", "group.recovered"}), "recovery events")
            group_recovered = wait_for_event(
                target, "group.recovered", lambda event: event.get("group_name") == "web",
                "group.recovered payload")
            recovered_detail = {item["target_id"]: item for item in group_recovered["targets"]}
            assert recovered_detail["site"]["health"] == "UP", recovered_detail
            assert group_recovered["targets_up"] == 1, group_recovered
            clear_events(target)

            os.kill(agent.pid, signal.SIGSTOP)
            wait_for(lambda: has_events(target, {"agent.down", "group.unknown"}), "offline events")
            with target.events_lock:
                assert all(event["new_state"] != "UNKNOWN" or event["type"] == "group.unknown"
                           for event in target.events), target.events
            group_unknown = wait_for_event(
                target, "group.unknown", lambda event: event.get("group_name") == "web",
                "group.unknown payload")
            unknown_detail = {item["target_id"]: item for item in group_unknown["targets"]}
            # Offline means current health is unknown, but the last real probe
            # result and its observed time are still reported.
            assert unknown_detail["site"]["health"] == "UNKNOWN", unknown_detail
            assert unknown_detail["site"]["last_known_health"] == "UP", unknown_detail
            assert unknown_detail["site"]["observed_at_unix_ms"] > 0, unknown_detail
            clear_events(target)
            os.kill(agent.pid, signal.SIGCONT)
            wait_for(lambda: has_events(target, {"agent.up", "group.recovered"}), "online recovery")
            clear_events(target)

            status_file.write_text("500", encoding="utf-8")
            args.targets = two_targets
            agent_path.write_text(agent_config(args, directory, target_url), encoding="utf-8")
            os.kill(agent.pid, signal.SIGHUP)
            wait_for(lambda: has_events(target, {"group.down"}), "dynamic target down")
            with target.events_lock:
                assert all(event.get("target_id") != "site-two" for event in target.events), target.events
            clear_events(target)
            status_file.write_text("200", encoding="utf-8")
            wait_for(lambda: has_events(target, {"group.recovered", "target.recovered"}),
                     "dynamic target recovery")
            # SIGTERM must terminate the server promptly even while an agent is
            # connected: the bare grpc Shutdown() waits for the open bidi stream
            # forever, which used to make every service restart end in SIGKILL.
            time.sleep(0.3)
            clear_events(target)
            server.terminate()
            try:
                server.wait(timeout=10)
            except subprocess.TimeoutExpired:
                raise AssertionError("livenessd did not exit within 10s of SIGTERM")
            stopping = wait_for_event(target, "server.stopping", lambda event: True,
                                      "server.stopping payload")
            assert stopping["old_state"] == "RUNNING", stopping
            assert stopping["new_state"] == "STOPPING", stopping
            assert "agent_id" not in stopping, stopping
            with target.events_lock:
                assert [event["type"] for event in target.events] == ["server.stopping"], target.events
            clear_events(target)

            restarted_log = (directory / "server-restarted.log").open("w+")
            logs.append(restarted_log)
            server = subprocess.Popen(server_command, stdout=restarted_log, stderr=subprocess.STDOUT,
                                      env=tls_environment)
            processes.append(server)
            wait_for(lambda: server.poll() is not None or
                     can_connect(args.server_port, listen_host), "server restart")
            restarted = wait_for_event(target, "server.started", lambda event: True,
                                       "server.started after restart")
            assert restarted["new_state"] == "RUNNING", restarted
            clear_events(target)
            status_file.write_text("500", encoding="utf-8")
            wait_for(lambda: has_events(target, {"group.down"}),
                     "agent results after server restart")
            status_file.write_text("200", encoding="utf-8")
            wait_for(lambda: has_events(target, {"target.recovered", "group.recovered"}),
                     "agent recovery after server restart")
            print("integration test passed")
        except Exception:
            for log in logs:
                log.flush()
                log.seek(0)
                print(log.read())
            raise
        finally:
            for process in reversed(processes):
                if process == agent:
                    try:
                        os.kill(agent.pid, signal.SIGCONT)
                    except (ProcessLookupError, UnboundLocalError):
                        pass
                if process.poll() is None:
                    process.terminate()
            for process in reversed(processes):
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
            target.shutdown()
            target.server_close()
            for log in logs:
                log.close()


def can_connect(port, host="127.0.0.1"):
    try:
        with socket.create_connection((host, port), timeout=0.1):
            return True
    except OSError:
        return False


def has_events(target, expected):
    with target.events_lock:
        actual = {event["type"] for event in target.events}
        return expected.issubset(actual)


def clear_events(target):
    with target.events_lock:
        target.events.clear()


def find_event(target, event_type, predicate=lambda event: True):
    with target.events_lock:
        for event in target.events:
            if event["type"] == event_type and predicate(event):
                return event
    return None


def wait_for_event(target, event_type, predicate, description):
    deadline = time.time() + 10
    while time.time() < deadline:
        event = find_event(target, event_type, predicate)
        if event is not None:
            return event
        time.sleep(0.05)
    raise AssertionError(f"timed out waiting for {description}")


def ipv6_loopback_available():
    try:
        with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as sock:
            sock.bind(("::1", 0))
            return True
    except OSError:
        return False


if __name__ == "__main__":
    sys.exit(main())
