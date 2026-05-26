#!/usr/bin/env python3
"""Tests for pc/codex_vfd_bridge.py."""

from __future__ import annotations

import json
import sys
import time
import unittest
import urllib.request
from datetime import datetime
from http.server import ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "pc"))

import codex_vfd_bridge as bridge  # noqa: E402


class FakeSink:
    def __init__(self) -> None:
        self.messages: list[str] = []
        self.clears = 0

    def enqueue_notify(self, text: str) -> None:
        self.messages.append(text)

    def enqueue_clear(self) -> None:
        self.clears += 1


class FakeEventSink:
    def __init__(self) -> None:
        self.events: list[tuple[str, dict]] = []

    def enqueue_event(self, text: str, event: dict) -> None:
        self.events.append((text, event))


class FakeTransport:
    def __init__(self, fail_connects: int = 0) -> None:
        self.fail_connects = fail_connects
        self.connect_attempts = 0
        self.disconnects = 0
        self.writes: list[tuple[bytes, str]] = []

    async def ensure_connected(self) -> None:
        self.connect_attempts += 1
        if self.connect_attempts <= self.fail_connects:
            raise RuntimeError("not ready")

    async def write(self, data: bytes, label: str) -> None:
        self.writes.append((data, label))

    async def disconnect(self) -> None:
        self.disconnects += 1


def post_json(url: str, payload: dict) -> int:
    request = urllib.request.Request(
        url,
        data=json.dumps(payload).encode("utf-8"),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    with urllib.request.urlopen(request, timeout=2) as response:
        return response.status


class CodexVfdBridgeTests(unittest.TestCase):
    def test_event_mapping_defaults(self):
        cases = [
            ("/codex", {"type": "agent-turn-complete"}, "CODEX DONE"),
            ("/codex-hook", {"codex_port_event": "stop"}, "CODEX DONE"),
            ("/codex-hook", {"hook_event_name": "PermissionRequest"}, "APPROVAL NEEDED"),
            ("/codex-hook", {"type": "user-input-request"}, "INPUT NEEDED"),
        ]

        for path, payload, expected in cases:
            with self.subTest(payload=payload):
                event = bridge.normalize_event(path, payload)
                self.assertEqual(bridge.notification_text_for_event(event), expected)

        event = bridge.normalize_event("/codex", {"type": "token-count"})
        self.assertIsNone(bridge.notification_text_for_event(event))
        self.assertEqual(
            bridge.notification_text_for_event(event, show_all_events=True),
            "TOKEN COUNT",
        )

    def test_http_handler_enqueues_mapped_messages(self):
        sink = FakeSink()
        controller = bridge.BridgeController(
            sink,
            bridge.BridgeConfig(show_all_events=False),
        )
        server = ThreadingHTTPServer(("127.0.0.1", 0), bridge.make_handler(controller))
        host, port = server.server_address

        import threading

        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            status = post_json(
                f"http://{host}:{port}/codex-hook",
                {"hook_event_name": "PermissionRequest"},
            )
            ignored = post_json(f"http://{host}:{port}/codex", {"type": "token-count"})
        finally:
            server.shutdown()
            server.server_close()
            thread.join(timeout=2)

        self.assertEqual(status, 204)
        self.assertEqual(ignored, 204)
        self.assertEqual(sink.messages, ["APPROVAL NEEDED"])

    def test_controller_passes_event_to_event_sink(self):
        sink = FakeEventSink()
        controller = bridge.BridgeController(
            sink,
            bridge.BridgeConfig(show_all_events=False),
        )

        controller.handle_event("/codex-hook", {"hook_event_name": "PermissionRequest"})

        self.assertEqual(len(sink.events), 1)
        text, event = sink.events[0]
        self.assertEqual(text, "APPROVAL NEEDED")
        self.assertEqual(event["event_type"], "PermissionRequest")
        self.assertEqual(event["source"], "hook")

    def test_mqtt_payload_contains_notification_and_event(self):
        event = bridge.normalize_event("/codex", {"type": "agent-turn-complete"})
        payload = bridge.mqtt_payload_for_notification("CODEX DONE", event)
        decoded = json.loads(payload.decode("utf-8"))

        self.assertEqual(decoded["schema"], bridge.MQTT_SCHEMA)
        self.assertEqual(decoded["action"], "notify")
        self.assertEqual(decoded["text"], "CODEX DONE")
        self.assertEqual(decoded["event_type"], "agent-turn-complete")
        self.assertEqual(decoded["source"], "notify")
        self.assertEqual(decoded["event"]["payload"]["type"], "agent-turn-complete")

    def test_parse_mqtt_notification_payload(self):
        notify = bridge.parse_mqtt_notification_payload(
            b'{"schema":"codex-vfd-notify.v1","action":"notify","text":"INPUT NEEDED"}'
        )
        clear = bridge.parse_mqtt_notification_payload(b'{"action":"clear"}')
        plain = bridge.parse_mqtt_notification_payload(b"HELLO VFD")

        self.assertIsNotNone(notify)
        self.assertEqual(notify.action, "notify")
        self.assertEqual(notify.text, "INPUT NEEDED")
        self.assertIsNotNone(clear)
        self.assertEqual(clear.action, "clear")
        self.assertIsNotNone(plain)
        self.assertEqual(plain.text, "HELLO VFD")

    def test_mqtt_config_parses_authenticated_url(self):
        args = bridge.parse_args(
            [
                "--event-source",
                "mqtt",
                "--mqtt-url",
                "mqtts://user:pass@example.test:8884/codex/vfd",
                "--mqtt-client-id",
                "unit-test-client",
            ]
        )

        config = bridge.mqtt_config_from_args(args, "test")

        self.assertEqual(config.host, "example.test")
        self.assertEqual(config.port, 8884)
        self.assertEqual(config.topic, "codex/vfd")
        self.assertEqual(config.username, "user")
        self.assertEqual(config.password, "pass")
        self.assertEqual(config.client_id, "unit-test-client")
        self.assertTrue(config.tls)

    def test_notify_binary_frame(self):
        payload = b"APPROVAL NEEDED"
        self.assertEqual(bridge.notify_frame("APPROVAL NEEDED"), bridge.binary_frame(0x20, payload))
        self.assertEqual(bridge.notify_clear_frame(), bridge.binary_frame(0x21, b""))
        self.assertEqual(
            bridge.notify_frame("1234567890ABCDEFG"),
            bridge.binary_frame(0x20, b"1234567890ABCDEF"),
        )

    def test_monitor_binary_frames(self):
        now = datetime(2026, 5, 26, 1, 2, 3)
        snapshot = bridge.SystemSnapshot(
            cpu_percent=12.4,
            mem_percent=55.5,
            rx_bytes_per_sec=123.4,
            tx_bytes_per_sec=None,
            gpu_percent=99.9,
        )

        self.assertEqual(bridge.monitor_control_frame(True, 1), bridge.binary_frame(0x10, b"\x01\x01"))
        self.assertEqual(bridge.monitor_time_frame(now), bridge.binary_frame(0x11, b"\x01\x02\x03"))
        self.assertEqual(
            bridge.monitor_date_frame(now),
            bridge.binary_frame(0x13, (2026).to_bytes(2, "little") + b"\x05\x1a"),
        )
        self.assertEqual(
            bridge.monitor_stats_frame(snapshot),
            bridge.binary_frame(
                0x12,
                bytes((12, 56, 100))
                + (123).to_bytes(4, "little")
                + bridge.MONITOR_UNAVAILABLE_RATE.to_bytes(4, "little"),
            ),
        )

    def test_worker_retries_and_writes_latest_notify_frame(self):
        transport = FakeTransport(fail_connects=1)
        worker = bridge.BleNotifyWorker(
            transport,
            retry_seconds=0.02,
            log=lambda _message: None,
        )

        worker.start()
        try:
            worker.enqueue_notify("OLD EVENT")
            worker.enqueue_notify("CODEX DONE")

            deadline = time.monotonic() + 2
            while time.monotonic() < deadline and not transport.writes:
                time.sleep(0.01)
        finally:
            worker.stop()

        self.assertGreaterEqual(transport.connect_attempts, 2)
        self.assertGreaterEqual(transport.disconnects, 1)
        self.assertEqual(transport.writes, [(bridge.notify_frame("CODEX DONE"), "NOTIFY CODEX DONE")])

    def test_worker_coalesces_monitor_frames(self):
        transport = FakeTransport()
        worker = bridge.BleNotifyWorker(
            transport,
            retry_seconds=0.02,
            log=lambda _message: None,
        )
        old_frame = bridge.binary_frame(0x12, b"old")
        new_frame = bridge.binary_frame(0x12, b"new")

        worker.enqueue_write(old_frame, "old stat", coalesce_key="monitor-stats")
        worker.enqueue_write(new_frame, "new stat", coalesce_key="monitor-stats")
        worker.start()
        try:
            deadline = time.monotonic() + 2
            while time.monotonic() < deadline and not transport.writes:
                time.sleep(0.01)
        finally:
            worker.stop()

        self.assertEqual(transport.writes, [(new_frame, "new stat")])


if __name__ == "__main__":
    unittest.main(verbosity=2)
