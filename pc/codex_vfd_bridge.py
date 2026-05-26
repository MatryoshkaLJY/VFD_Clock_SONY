#!/usr/bin/env python3
"""Forward Codex events and PC system monitor state to the Quasar-DPA VFD."""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import queue
import secrets
import shutil
import sys
import subprocess
import threading
import time
from dataclasses import dataclass
from datetime import datetime, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any, Callable
from urllib.parse import unquote, urlparse

try:
    from dbus_next import BusType, Variant
    from dbus_next.aio import MessageBus
    from dbus_next.errors import DBusError
except ImportError:  # Tests and dry runs should not require BlueZ bindings.
    BusType = None
    MessageBus = None
    DBusError = Exception

    class Variant:  # type: ignore[no-redef]
        def __init__(self, _signature: str, value: Any) -> None:
            self.value = value

try:
    import paho.mqtt.client as mqtt
except ImportError:  # MQTT mode is optional for the existing local BLE bridge.
    mqtt = None


NUS_RX_UUID = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"
NUS_TX_UUID = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"
DEVICE_NAME_PREFIX = "Quasar-DPA"
BLE_WRITE_CHUNK_SIZE = 20
NOTIFY_TEXT_LIMIT = 16
MONITOR_UNAVAILABLE_PERCENT = 255
MONITOR_UNAVAILABLE_RATE = 0xFFFFFFFF
MQTT_DEFAULT_TOPIC = "codex/vfd/notify"
MQTT_SCHEMA = "codex-vfd-notify.v1"


def utc_now() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def normalize_uuid(value: str) -> str:
    return value.lower()


def variant_value(value):
    return value.value if isinstance(value, Variant) else value


def binary_frame(op: int, payload: bytes) -> bytes:
    length = 1 + len(payload)
    checksum = length ^ op
    for byte in payload:
        checksum ^= byte
    return bytes((0xA5, length, op)) + payload + bytes((checksum,))


def encode_notify_text(text: str) -> bytes:
    compact = " ".join(str(text).split())
    return compact.encode("cp437", errors="replace")[:NOTIFY_TEXT_LIMIT]


def notify_frame(text: str) -> bytes:
    return binary_frame(0x20, encode_notify_text(text))


def notify_clear_frame() -> bytes:
    return binary_frame(0x21, b"")


def monitor_percent_value(value: float | None) -> int:
    if value is None:
        return MONITOR_UNAVAILABLE_PERCENT
    return max(0, min(100, round(value)))


def monitor_rate_value(value: float | None) -> int:
    if value is None:
        return MONITOR_UNAVAILABLE_RATE
    return max(0, min(MONITOR_UNAVAILABLE_RATE - 1, round(value)))


def monitor_control_frame(enabled: bool, page: int, show_now: bool = False) -> bytes:
    flags = (0x01 if enabled else 0x00) | (0x02 if show_now else 0x00)
    return binary_frame(0x10, bytes((flags, page & 0xFF)))


def monitor_time_frame(now: datetime) -> bytes:
    return binary_frame(0x11, bytes((now.hour, now.minute, now.second)))


def monitor_date_frame(now: datetime) -> bytes:
    return binary_frame(
        0x13,
        now.year.to_bytes(2, "little") + bytes((now.month, now.day)),
    )


@dataclass(frozen=True)
class SystemSnapshot:
    cpu_percent: float | None
    mem_percent: float | None
    rx_bytes_per_sec: float | None
    tx_bytes_per_sec: float | None
    gpu_percent: float | None


def monitor_stats_values(snapshot: SystemSnapshot) -> tuple[int, int, int, int, int]:
    return (
        monitor_percent_value(snapshot.cpu_percent),
        monitor_percent_value(snapshot.mem_percent),
        monitor_percent_value(snapshot.gpu_percent),
        monitor_rate_value(snapshot.rx_bytes_per_sec),
        monitor_rate_value(snapshot.tx_bytes_per_sec),
    )


def monitor_stats_frame(snapshot: SystemSnapshot) -> bytes:
    cpu, mem, gpu, rx_bps, tx_bps = monitor_stats_values(snapshot)
    payload = (
        bytes((cpu, mem, gpu))
        + rx_bps.to_bytes(4, "little")
        + tx_bps.to_bytes(4, "little")
    )
    return binary_frame(0x12, payload)


def normalize_event(path: str, payload: dict[str, Any]) -> dict[str, Any]:
    if path == "/codex":
        source = "notify"
        event_type = payload.get("type", "unknown")
    elif path == "/codex-hook":
        source = "hook"
        event_type = (
            payload.get("codex_port_event")
            or payload.get("hook_event_name")
            or payload.get("type")
            or "unknown"
        )
    else:
        source = "unknown"
        event_type = payload.get("type") or payload.get("hook_event_name") or "unknown"

    return {
        "received_at": utc_now(),
        "source": source,
        "path": path,
        "event_type": str(event_type),
        "payload": payload,
    }


def compact_event_name(event_type: str) -> str:
    cleaned = []
    previous_space = False
    for char in event_type.upper():
        if char.isalnum():
            cleaned.append(char)
            previous_space = False
        elif not previous_space:
            cleaned.append(" ")
            previous_space = True

    text = "".join(cleaned).strip()
    return text[:NOTIFY_TEXT_LIMIT] or "CODEX EVENT"


def notification_text_for_event(event: dict[str, Any], show_all_events: bool = False) -> str | None:
    event_type = str(event.get("event_type", "unknown"))
    lowered = event_type.lower()

    if lowered in {"agent-turn-complete", "stop"}:
        return "CODEX DONE"
    if lowered in {"permission", "permissionrequest", "permission-request"}:
        return "APPROVAL NEEDED"
    if "input" in lowered or "prompt" in lowered:
        return "INPUT NEEDED"

    if show_all_events:
        return compact_event_name(event_type)
    return None


@dataclass(frozen=True)
class MqttConfig:
    host: str
    port: int
    topic: str
    username: str | None = None
    password: str | None = None
    client_id: str = ""
    keepalive: int = 60
    qos: int = 0
    retain: bool = False
    tls: bool = False
    ca_certs: str | None = None
    insecure_tls: bool = False


@dataclass(frozen=True)
class MqttNotification:
    action: str
    text: str | None = None
    event: dict[str, Any] | None = None


def mqtt_payload_for_notification(text: str, event: dict[str, Any] | None = None) -> bytes:
    payload: dict[str, Any] = {
        "schema": MQTT_SCHEMA,
        "action": "notify",
        "text": text,
        "created_at": utc_now(),
    }
    if event is not None:
        payload["event"] = event
        payload["event_type"] = event.get("event_type")
        payload["source"] = event.get("source")
    return json.dumps(payload, ensure_ascii=False, separators=(",", ":")).encode("utf-8")


def mqtt_payload_for_clear() -> bytes:
    return json.dumps(
        {
            "schema": MQTT_SCHEMA,
            "action": "clear",
            "created_at": utc_now(),
        },
        ensure_ascii=False,
        separators=(",", ":"),
    ).encode("utf-8")


def parse_mqtt_notification_payload(data: bytes) -> MqttNotification | None:
    text_payload = data.decode("utf-8", errors="replace").strip()
    if not text_payload:
        return None

    try:
        payload = json.loads(text_payload)
    except json.JSONDecodeError:
        return MqttNotification("notify", text_payload)

    if isinstance(payload, str):
        return MqttNotification("notify", payload)
    if not isinstance(payload, dict):
        return None

    action = str(
        payload.get("action")
        or payload.get("kind")
        or payload.get("command")
        or "notify"
    ).lower()
    if action in {"clear", "notify_clear", "notification_clear"} or payload.get("clear") is True:
        return MqttNotification("clear", event=payload.get("event"))

    text = payload.get("text", payload.get("message"))
    if text is None:
        return None
    return MqttNotification("notify", str(text), payload.get("event"))


def _mqtt_client_id(role: str) -> str:
    return f"codex-vfd-{role}-{secrets.token_hex(4)}"


def _mqtt_client(client_id: str):
    if mqtt is None:
        raise RuntimeError("paho-mqtt is required for MQTT mode; install it with: python3 -m pip install paho-mqtt")

    try:
        callback_version = mqtt.CallbackAPIVersion.VERSION2
    except AttributeError:
        callback_version = None

    if callback_version is not None:
        try:
            return mqtt.Client(
                callback_version,
                client_id=client_id,
                protocol=mqtt.MQTTv311,
            )
        except TypeError:
            pass
    return mqtt.Client(client_id=client_id, protocol=mqtt.MQTTv311)


def _mqtt_reason_ok(reason_code: Any) -> bool:
    if reason_code in (0, "0"):
        return True
    value = getattr(reason_code, "value", reason_code)
    return value == 0


def _configure_mqtt_client(client, config: MqttConfig) -> None:
    if config.username is not None:
        client.username_pw_set(config.username, config.password)

    if config.tls:
        client.tls_set(ca_certs=config.ca_certs)
        if config.insecure_tls:
            client.tls_insecure_set(True)


def _parse_mqtt_url(value: str) -> dict[str, Any]:
    parsed = urlparse(value)
    if parsed.scheme not in {"mqtt", "mqtts", "tcp", "ssl"}:
        raise ValueError("--mqtt-url must use mqtt://, mqtts://, tcp://, or ssl://")
    if not parsed.hostname:
        raise ValueError("--mqtt-url must include a host")

    tls = parsed.scheme in {"mqtts", "ssl"}
    topic = unquote(parsed.path.lstrip("/")) if parsed.path else ""
    return {
        "host": parsed.hostname,
        "port": parsed.port or (8883 if tls else 1883),
        "topic": topic or None,
        "username": unquote(parsed.username) if parsed.username is not None else None,
        "password": unquote(parsed.password) if parsed.password is not None else None,
        "tls": tls,
    }


def mqtt_config_from_args(args: argparse.Namespace, role: str) -> MqttConfig:
    values: dict[str, Any] = {}
    if args.mqtt_url:
        values.update(_parse_mqtt_url(args.mqtt_url))

    host = args.mqtt_host or values.get("host") or os.environ.get("CODEX_VFD_MQTT_HOST")
    if not host:
        raise ValueError("MQTT mode requires --mqtt-host or --mqtt-url")

    port = (
        args.mqtt_port
        or values.get("port")
        or int(os.environ.get("CODEX_VFD_MQTT_PORT", "0") or "0")
        or (8883 if (args.mqtt_tls or values.get("tls")) else 1883)
    )
    topic = (
        args.mqtt_topic
        or values.get("topic")
        or os.environ.get("CODEX_VFD_MQTT_TOPIC")
        or MQTT_DEFAULT_TOPIC
    )
    username = (
        args.mqtt_username
        if args.mqtt_username is not None
        else values.get("username", os.environ.get("CODEX_VFD_MQTT_USERNAME"))
    )
    password = (
        args.mqtt_password
        if args.mqtt_password is not None
        else values.get("password", os.environ.get("CODEX_VFD_MQTT_PASSWORD"))
    )
    tls = bool(args.mqtt_tls or values.get("tls") or os.environ.get("CODEX_VFD_MQTT_TLS") == "1")
    return MqttConfig(
        host=host,
        port=int(port),
        topic=topic,
        username=username,
        password=password,
        client_id=args.mqtt_client_id or _mqtt_client_id(role),
        keepalive=max(5, int(args.mqtt_keepalive)),
        qos=max(0, min(2, int(args.mqtt_qos))),
        retain=bool(args.mqtt_retain),
        tls=tls,
        ca_certs=args.mqtt_ca_cert,
        insecure_tls=bool(args.mqtt_insecure_tls),
    )


class SystemStatsSampler:
    def __init__(self) -> None:
        self.nvidia_smi = shutil.which("nvidia-smi")
        self.gpu_value: float | None = None
        self.gpu_next_poll = 0.0
        self.reset()

    def reset(self) -> None:
        self.cpu_sample: tuple[int, int] | None = None
        self.net_sample: tuple[float, int, int] | None = None

    def sample(self) -> SystemSnapshot:
        rx_rate, tx_rate = self._net_rates()
        return SystemSnapshot(
            cpu_percent=self._cpu_percent(),
            mem_percent=self._mem_percent(),
            rx_bytes_per_sec=rx_rate,
            tx_bytes_per_sec=tx_rate,
            gpu_percent=self._gpu_percent(),
        )

    def _cpu_percent(self) -> float | None:
        try:
            with open("/proc/stat", "r", encoding="ascii") as handle:
                fields = handle.readline().split()[1:]
        except OSError:
            return None

        if len(fields) < 5:
            return None

        values = [int(value) for value in fields]
        idle = values[3] + values[4]
        total = sum(values)
        previous = self.cpu_sample
        self.cpu_sample = (idle, total)
        if previous is None:
            return None

        prev_idle, prev_total = previous
        total_delta = total - prev_total
        idle_delta = idle - prev_idle
        if total_delta <= 0:
            return None
        value = (total_delta - idle_delta) * 100.0 / total_delta
        return max(0.0, min(100.0, value))

    def _mem_percent(self) -> float | None:
        values: dict[str, int] = {}
        try:
            with open("/proc/meminfo", "r", encoding="ascii") as handle:
                for line in handle:
                    key, _, rest = line.partition(":")
                    fields = rest.strip().split()
                    if fields:
                        values[key] = int(fields[0])
        except OSError:
            return None

        total = values.get("MemTotal")
        available = values.get("MemAvailable", values.get("MemFree"))
        if not total or available is None:
            return None
        return (total - available) * 100.0 / total

    def _net_rates(self) -> tuple[float | None, float | None]:
        try:
            rx_total, tx_total = self._net_totals()
        except OSError:
            return None, None

        now = time.monotonic()
        previous = self.net_sample
        self.net_sample = (now, rx_total, tx_total)
        if previous is None:
            return None, None

        prev_time, prev_rx, prev_tx = previous
        elapsed = now - prev_time
        if elapsed <= 0:
            return None, None
        return (
            max(0.0, (rx_total - prev_rx) / elapsed),
            max(0.0, (tx_total - prev_tx) / elapsed),
        )

    def _net_totals(self) -> tuple[int, int]:
        rx_total = 0
        tx_total = 0
        with open("/proc/net/dev", "r", encoding="ascii") as handle:
            for line in handle:
                if ":" not in line:
                    continue
                iface, _, stats = line.partition(":")
                if iface.strip() == "lo":
                    continue
                fields = stats.split()
                if len(fields) >= 16:
                    rx_total += int(fields[0])
                    tx_total += int(fields[8])
        return rx_total, tx_total

    def _gpu_percent(self) -> float | None:
        if not self.nvidia_smi:
            return None

        now = time.monotonic()
        if now < self.gpu_next_poll:
            return self.gpu_value

        self.gpu_next_poll = now + 2.0
        try:
            proc = subprocess.run(
                [
                    self.nvidia_smi,
                    "--query-gpu=utilization.gpu",
                    "--format=csv,noheader,nounits",
                ],
                check=False,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                text=True,
                timeout=0.8,
            )
        except (OSError, subprocess.TimeoutExpired):
            self.gpu_value = None
            return None

        if proc.returncode != 0:
            self.gpu_value = None
            return None

        values: list[float] = []
        for line in proc.stdout.splitlines():
            line = line.strip()
            if not line:
                continue
            try:
                values.append(float(line.split(",", 1)[0].strip()))
            except ValueError:
                continue

        self.gpu_value = max(values) if values else None
        return self.gpu_value


class BluezNusTransport:
    def __init__(
        self,
        name_prefix: str,
        scan_seconds: float,
        log: Callable[[str], None],
    ) -> None:
        self.name_prefix = name_prefix
        self.scan_seconds = scan_seconds
        self.log = log

        self.bus: MessageBus | None = None
        self.adapter_path: str | None = None
        self.device_path: str | None = None
        self.rx_char = None
        self.tx_char = None
        self.tx_props = None
        self.connected = False
        self.write_lock: asyncio.Lock | None = None

    async def ensure_connected(self) -> None:
        if MessageBus is None or BusType is None:
            raise RuntimeError("dbus-next is required for BLE transport")
        if self.connected and self.rx_char is not None:
            return
        await self._connect()

    async def disconnect(self) -> None:
        if self.tx_char is not None:
            try:
                await self.tx_char.call_stop_notify()
            except Exception:
                pass

        if self.device_path:
            try:
                device = await self._proxy_iface(self.device_path, "org.bluez.Device1")
                await device.call_disconnect()
            except Exception:
                pass

        self.rx_char = None
        self.tx_char = None
        self.tx_props = None
        self.device_path = None
        self.connected = False

    async def write(self, data: bytes, label: str) -> None:
        if self.rx_char is None:
            raise RuntimeError("not connected")

        if self.write_lock is None:
            self.write_lock = asyncio.Lock()

        async with self.write_lock:
            for start in range(0, len(data), BLE_WRITE_CHUNK_SIZE):
                chunk = data[start : start + BLE_WRITE_CHUNK_SIZE]
                options = {"type": Variant("s", "command")}
                try:
                    await self.rx_char.call_write_value(bytes(chunk), options)
                except DBusError:
                    options = {"type": Variant("s", "request")}
                    await self.rx_char.call_write_value(bytes(chunk), options)
        self.log(f"ble tx {label}")

    async def _ensure_bus(self) -> MessageBus:
        if self.bus is None:
            self.bus = await MessageBus(bus_type=BusType.SYSTEM).connect()
        return self.bus

    async def _object_manager(self):
        bus = await self._ensure_bus()
        introspection = await bus.introspect("org.bluez", "/")
        obj = bus.get_proxy_object("org.bluez", "/", introspection)
        return obj.get_interface("org.freedesktop.DBus.ObjectManager")

    async def _managed_objects(self) -> dict:
        manager = await self._object_manager()
        return await manager.call_get_managed_objects()

    async def _find_adapter(self) -> str:
        objects = await self._managed_objects()
        for path, interfaces in objects.items():
            if "org.bluez.Adapter1" in interfaces:
                return path
        raise RuntimeError("no BlueZ BLE adapter found")

    async def _proxy_iface(self, path: str, iface_name: str):
        bus = await self._ensure_bus()
        introspection = await bus.introspect("org.bluez", path)
        obj = bus.get_proxy_object("org.bluez", path, introspection)
        return obj.get_interface(iface_name)

    async def _props_iface(self, path: str):
        return await self._proxy_iface(path, "org.freedesktop.DBus.Properties")

    async def _find_device_by_prefix(self, name_prefix: str) -> tuple[str, str] | None:
        objects = await self._managed_objects()
        for path, interfaces in objects.items():
            props = interfaces.get("org.bluez.Device1")
            if not props:
                continue

            name = str(variant_value(props.get("Name", props.get("Alias", Variant("s", "")))))
            alias = str(variant_value(props.get("Alias", Variant("s", ""))))
            address = str(variant_value(props.get("Address", Variant("s", ""))))
            if name.startswith(name_prefix) or alias.startswith(name_prefix):
                return path, f"{name or alias} ({address})"
        return None

    async def _connect(self) -> None:
        await self.disconnect()

        self.adapter_path = await self._find_adapter()
        adapter = await self._proxy_iface(self.adapter_path, "org.bluez.Adapter1")
        adapter_props = await self._props_iface(self.adapter_path)

        try:
            await adapter_props.call_set("org.bluez.Adapter1", "Powered", Variant("b", True))
        except DBusError as exc:
            self.log(f"warn adapter power: {getattr(exc, 'text', exc)}")

        try:
            await adapter.call_set_discovery_filter(
                {
                    "Transport": Variant("s", "le"),
                    "DuplicateData": Variant("b", False),
                }
            )
        except DBusError as exc:
            self.log(f"warn discovery filter: {getattr(exc, 'text', exc)}")

        found = await self._find_device_by_prefix(self.name_prefix)
        if found is None:
            await adapter.call_start_discovery()
            deadline = time.monotonic() + max(1.0, self.scan_seconds)
            try:
                while time.monotonic() < deadline:
                    found = await self._find_device_by_prefix(self.name_prefix)
                    if found is not None:
                        break
                    await asyncio.sleep(0.5)
            finally:
                try:
                    await adapter.call_stop_discovery()
                except DBusError:
                    pass

        if found is None:
            raise RuntimeError(f"device not found: {self.name_prefix}")

        self.device_path, device_label = found
        self.log(f"ble connect {device_label}")
        device = await self._proxy_iface(self.device_path, "org.bluez.Device1")
        props = await self._props_iface(self.device_path)
        connected = variant_value(await props.call_get("org.bluez.Device1", "Connected"))
        if not connected:
            await device.call_connect()

        await self._wait_for_nus_characteristics()
        await self._start_notifications()
        self.connected = True
        self.log("ble connected")

    async def _wait_for_nus_characteristics(self) -> None:
        if not self.device_path:
            raise RuntimeError("device path missing")

        deadline = time.monotonic() + 12.0
        while time.monotonic() < deadline:
            rx_path = None
            tx_path = None
            objects = await self._managed_objects()
            for path, interfaces in objects.items():
                if not path.startswith(self.device_path + "/"):
                    continue
                props = interfaces.get("org.bluez.GattCharacteristic1")
                if not props:
                    continue
                uuid = normalize_uuid(str(variant_value(props.get("UUID"))))
                if uuid == NUS_RX_UUID:
                    rx_path = path
                elif uuid == NUS_TX_UUID:
                    tx_path = path

            if rx_path and tx_path:
                self.rx_char = await self._proxy_iface(rx_path, "org.bluez.GattCharacteristic1")
                self.tx_char = await self._proxy_iface(tx_path, "org.bluez.GattCharacteristic1")
                self.tx_props = await self._props_iface(tx_path)
                return

            await asyncio.sleep(0.5)

        raise RuntimeError("connected, but NUS RX/TX characteristics were not found")

    async def _start_notifications(self) -> None:
        if self.tx_char is None or self.tx_props is None:
            raise RuntimeError("TX characteristic missing")

        def on_props_changed(interface_name, changed, invalidated):
            del invalidated
            if interface_name != "org.bluez.GattCharacteristic1":
                return
            value = changed.get("Value")
            if value is None:
                return
            data = bytes(variant_value(value))
            text = data.decode("utf-8", errors="replace").rstrip("\n")
            if text:
                self.log(f"ble rx {text}")

        self.tx_props.on_properties_changed(on_props_changed)
        await self.tx_char.call_start_notify()


@dataclass(frozen=True)
class BleCommand:
    kind: str
    data: bytes
    label: str
    coalesce_key: str | None = None


class BleNotifyWorker:
    def __init__(
        self,
        transport,
        retry_seconds: float = 3.0,
        log: Callable[[str], None] | None = None,
    ) -> None:
        self.transport = transport
        self.retry_seconds = retry_seconds
        self.log = log or (lambda _message: None)
        self.wakeup: queue.Queue[None] = queue.Queue()
        self.lock = threading.Lock()
        self.latest_notify: BleCommand | None = None
        self.pending_frames: list[BleCommand] = []
        self.pending_coalesced: dict[str, BleCommand] = {}
        self.stop_event = threading.Event()
        self.thread: threading.Thread | None = None

    def start(self) -> None:
        if self.thread is not None:
            return
        self.thread = threading.Thread(target=self._thread_main, name="codex-vfd-ble", daemon=True)
        self.thread.start()

    def stop(self) -> None:
        self.stop_event.set()
        self._wake()
        if self.thread is not None:
            self.thread.join(timeout=3)

    def enqueue_notify(self, text: str) -> None:
        command = BleCommand("notify", notify_frame(text), f"NOTIFY {text}")
        with self.lock:
            self.latest_notify = command
        self._wake()

    def enqueue_clear(self) -> None:
        command = BleCommand("notify", notify_clear_frame(), "NOTIFY_CLEAR")
        with self.lock:
            self.latest_notify = command
        self._wake()

    def enqueue_write(self, data: bytes, label: str, coalesce_key: str | None = None) -> None:
        command = BleCommand("write", data, label, coalesce_key)
        with self.lock:
            if coalesce_key is None:
                self.pending_frames.append(command)
            else:
                self.pending_coalesced[coalesce_key] = command
        self._wake()

    def _wake(self) -> None:
        self.wakeup.put(None)

    def _thread_main(self) -> None:
        asyncio.run(self._run())

    async def _run(self) -> None:
        try:
            while not self.stop_event.is_set():
                command = self._next_command()
                if command is None:
                    try:
                        await asyncio.to_thread(self.wakeup.get, True, 0.2)
                    except queue.Empty:
                        pass
                    continue

                await self._send_with_retry(command)
        finally:
            try:
                await self.transport.disconnect()
            except Exception:
                pass

    def _next_command(self) -> BleCommand | None:
        with self.lock:
            if self.latest_notify is not None:
                command = self.latest_notify
                self.latest_notify = None
                return command
            if self.pending_frames:
                return self.pending_frames.pop(0)
            if self.pending_coalesced:
                key = next(iter(self.pending_coalesced))
                return self.pending_coalesced.pop(key)
        return None

    def _refresh_command(self, command: BleCommand) -> BleCommand:
        with self.lock:
            if self.latest_notify is not None:
                replacement = self.latest_notify
                self.latest_notify = None
                return replacement
            if (
                command.coalesce_key is not None
                and command.coalesce_key in self.pending_coalesced
            ):
                return self.pending_coalesced.pop(command.coalesce_key)
        return command

    async def _send_with_retry(self, command: BleCommand) -> None:
        while not self.stop_event.is_set():
            command = self._refresh_command(command)

            try:
                await self.transport.ensure_connected()
                await self.transport.write(command.data, command.label)
                return
            except Exception as exc:
                self.log(f"ble unavailable: {exc}")
                try:
                    await self.transport.disconnect()
                except Exception:
                    pass

            deadline = time.monotonic() + self.retry_seconds
            while time.monotonic() < deadline and not self.stop_event.is_set():
                try:
                    await asyncio.to_thread(self.wakeup.get, True, 0.05)
                    break
                except queue.Empty:
                    pass


class MqttNotifyPublisher:
    def __init__(
        self,
        config: MqttConfig,
        log: Callable[[str], None] | None = None,
    ) -> None:
        self.config = config
        self.log = log or (lambda _message: None)
        self.client = None

    def start(self) -> None:
        if self.client is not None:
            return
        client = _mqtt_client(self.config.client_id)
        _configure_mqtt_client(client, self.config)
        client.on_connect = self._on_connect
        client.on_disconnect = self._on_disconnect
        client.connect_async(self.config.host, self.config.port, self.config.keepalive)
        client.loop_start()
        self.client = client
        self.log(f"mqtt publish target {self.config.host}:{self.config.port} topic={self.config.topic}")

    def stop(self) -> None:
        if self.client is None:
            return
        try:
            self.client.disconnect()
            self.client.loop_stop()
        finally:
            self.client = None

    def enqueue_notify(self, text: str) -> None:
        self.enqueue_event(text, None)

    def enqueue_event(self, text: str, event: dict[str, Any] | None) -> None:
        self._publish(mqtt_payload_for_notification(text, event), f"NOTIFY {text}")

    def enqueue_clear(self) -> None:
        self._publish(mqtt_payload_for_clear(), "NOTIFY_CLEAR")

    def _publish(self, payload: bytes, label: str) -> None:
        if self.client is None:
            raise RuntimeError("MQTT publisher is not started")
        info = self.client.publish(
            self.config.topic,
            payload,
            qos=self.config.qos,
            retain=self.config.retain,
        )
        if getattr(info, "rc", 0) != 0:
            self.log(f"mqtt queue failed rc={info.rc} {label}")
            return
        self.log(f"mqtt tx {label}")

    def _on_connect(self, _client, _userdata, _flags, reason_code, _properties=None):
        if _mqtt_reason_ok(reason_code):
            self.log("mqtt connected")
        else:
            self.log(f"mqtt connect failed rc={reason_code}")

    def _on_disconnect(self, _client, _userdata, *args):
        reason_code = args[-2] if len(args) >= 2 else (args[-1] if args else 0)
        if _mqtt_reason_ok(reason_code):
            self.log("mqtt disconnected")
        else:
            self.log(f"mqtt disconnected rc={reason_code}")


class MqttNotifySubscriber:
    def __init__(
        self,
        config: MqttConfig,
        sink,
        log: Callable[[str], None] | None = None,
    ) -> None:
        self.config = config
        self.sink = sink
        self.log = log or (lambda _message: None)
        self.client = None

    def start(self) -> None:
        if self.client is not None:
            return
        client = _mqtt_client(self.config.client_id)
        _configure_mqtt_client(client, self.config)
        client.on_connect = self._on_connect
        client.on_disconnect = self._on_disconnect
        client.on_message = self._on_message
        client.connect_async(self.config.host, self.config.port, self.config.keepalive)
        client.loop_start()
        self.client = client
        self.log(f"mqtt subscribe target {self.config.host}:{self.config.port} topic={self.config.topic}")

    def stop(self) -> None:
        if self.client is None:
            return
        try:
            self.client.disconnect()
            self.client.loop_stop()
        finally:
            self.client = None

    def _on_connect(self, client, _userdata, _flags, reason_code, _properties=None):
        if not _mqtt_reason_ok(reason_code):
            self.log(f"mqtt connect failed rc={reason_code}")
            return
        result, mid = client.subscribe(self.config.topic, qos=self.config.qos)
        if result == 0:
            self.log(f"mqtt connected subscribed mid={mid}")
        else:
            self.log(f"mqtt subscribe failed rc={result}")

    def _on_disconnect(self, _client, _userdata, *args):
        reason_code = args[-2] if len(args) >= 2 else (args[-1] if args else 0)
        if _mqtt_reason_ok(reason_code):
            self.log("mqtt disconnected")
        else:
            self.log(f"mqtt disconnected rc={reason_code}")

    def _on_message(self, _client, _userdata, message) -> None:
        notification = parse_mqtt_notification_payload(bytes(message.payload))
        if notification is None:
            self.log(f"mqtt ignore topic={message.topic}")
            return
        if notification.action == "clear":
            clear = getattr(self.sink, "enqueue_clear", None)
            if clear is None:
                self.log("mqtt clear ignored: sink does not support clear")
                return
            clear()
            self.log(f"mqtt rx clear topic={message.topic}")
            return
        if notification.text is None:
            self.log(f"mqtt ignore empty notify topic={message.topic}")
            return
        self.sink.enqueue_notify(notification.text)
        self.log(f"mqtt rx NOTIFY {notification.text} topic={message.topic}")


class SystemMonitorPublisher:
    def __init__(
        self,
        sink: BleNotifyWorker,
        page: int = 1,
        interval_seconds: float = 2.0,
        show_now: bool = False,
        log: Callable[[str], None] | None = None,
    ) -> None:
        self.sink = sink
        self.page = max(0, min(8, page))
        self.interval_seconds = max(0.5, interval_seconds)
        self.show_now = show_now
        self.log = log or (lambda _message: None)
        self.sampler = SystemStatsSampler()
        self.stop_event = threading.Event()
        self.thread: threading.Thread | None = None
        self.last_control_key: tuple[int, bool, int] | None = None
        self.last_time_key: tuple[int, int, int, int] | None = None
        self.last_date_key: tuple[int, int, int] | None = None
        self.last_stats: tuple[int, int, int, int, int] | None = None

    def start(self) -> None:
        if self.thread is not None:
            return
        self.thread = threading.Thread(target=self._run, name="vfd-monitor", daemon=True)
        self.thread.start()

    def stop(self) -> None:
        self.stop_event.set()
        if self.thread is not None:
            self.thread.join(timeout=3)

    def _run(self) -> None:
        self.sampler.reset()
        while not self.stop_event.is_set():
            self._publish()
            self.stop_event.wait(self.interval_seconds)

    def _publish(self) -> None:
        now = datetime.now()
        control_epoch = int(time.monotonic() // 60)
        control_key = (self.page, self.show_now, control_epoch)
        if control_key != self.last_control_key:
            self.sink.enqueue_write(
                monitor_control_frame(True, self.page, self.show_now),
                f"MON ON {self.page}{' SHOW' if self.show_now else ''}",
                coalesce_key="monitor-control",
            )
            self.last_control_key = control_key

        time_key = (now.year, now.timetuple().tm_yday, now.hour, now.minute)
        if time_key != self.last_time_key:
            self.sink.enqueue_write(
                monitor_time_frame(now),
                f"TIME {now.hour:02d}:{now.minute:02d}:{now.second:02d}",
                coalesce_key="monitor-time",
            )
            self.last_time_key = time_key

        date_key = (now.year, now.month, now.day)
        if date_key != self.last_date_key:
            self.sink.enqueue_write(
                monitor_date_frame(now),
                f"DATE {now.year:04d}-{now.month:02d}-{now.day:02d}",
                coalesce_key="monitor-date",
            )
            self.last_date_key = date_key

        snapshot = self.sampler.sample()
        stats = monitor_stats_values(snapshot)
        if stats != self.last_stats:
            self.sink.enqueue_write(
                monitor_stats_frame(snapshot),
                "STAT cpu/mem/gpu",
                coalesce_key="monitor-stats",
            )
            self.last_stats = stats


@dataclass
class BridgeConfig:
    show_all_events: bool = False


class BridgeController:
    def __init__(
        self,
        sink,
        config: BridgeConfig,
        log: Callable[[str], None] | None = None,
    ) -> None:
        self.sink = sink
        self.config = config
        self.log = log or (lambda _message: None)

    def handle_event(self, path: str, payload: dict[str, Any]) -> str | None:
        event = normalize_event(path, payload)
        text = notification_text_for_event(event, self.config.show_all_events)
        if text is None:
            self.log(f"ignore {event['event_type']} source={event['source']}")
            return None

        enqueue_event = getattr(self.sink, "enqueue_event", None)
        if enqueue_event is not None:
            enqueue_event(text, event)
        else:
            self.sink.enqueue_notify(text)
        self.log(f"notify {text} event={event['event_type']} source={event['source']}")
        return text


def make_handler(controller: BridgeController):
    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path == "/health":
                body = b"ok\n"
                self.send_response(200)
                self.send_header("Content-Type", "text/plain; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            self.send_error(404)

        def do_POST(self):
            if self.path not in {"/codex", "/codex-hook"}:
                self.send_error(404)
                return

            length = int(self.headers.get("Content-Length", "0"))
            raw_body = self.rfile.read(length)
            try:
                payload = json.loads(raw_body.decode("utf-8"))
            except json.JSONDecodeError as exc:
                self.send_error(400, f"invalid JSON: {exc}")
                return

            if not isinstance(payload, dict):
                self.send_error(400, "JSON payload must be an object")
                return

            controller.handle_event(self.path, payload)
            self.send_response(204)
            self.end_headers()

        def log_message(self, format, *args):
            return

    return Handler


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Bridge Codex events to MQTT or to the Quasar-DPA VFD over BLE."
    )
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", default=8765, type=int)
    parser.add_argument(
        "--event-source",
        choices=("http", "mqtt"),
        default="http",
        help="Where Codex notification events are received from.",
    )
    parser.add_argument(
        "--event-sink",
        choices=("ble", "mqtt"),
        default="ble",
        help="Where mapped notification messages are sent.",
    )
    parser.add_argument("--device-prefix", default=DEVICE_NAME_PREFIX)
    parser.add_argument("--scan-seconds", default=8.0, type=float)
    parser.add_argument("--retry-seconds", default=3.0, type=float)
    parser.add_argument("--show-all-events", action="store_true")
    parser.add_argument("--no-monitor", dest="monitor", action="store_false")
    parser.add_argument("--monitor-page", default=1, type=int)
    parser.add_argument("--monitor-interval", default=2.0, type=float)
    parser.add_argument("--monitor-show", action="store_true")
    parser.add_argument("--mqtt-url", default=os.environ.get("CODEX_VFD_MQTT_URL"))
    parser.add_argument("--mqtt-host", default=None)
    parser.add_argument("--mqtt-port", default=None, type=int)
    parser.add_argument("--mqtt-topic", default=None)
    parser.add_argument("--mqtt-username", default=None)
    parser.add_argument("--mqtt-password", default=None)
    parser.add_argument("--mqtt-client-id", default=None)
    parser.add_argument("--mqtt-keepalive", default=60, type=int)
    parser.add_argument("--mqtt-qos", default=0, type=int, choices=(0, 1, 2))
    parser.add_argument("--mqtt-retain", action="store_true")
    parser.add_argument("--mqtt-tls", action="store_true")
    parser.add_argument("--mqtt-ca-cert", default=None)
    parser.add_argument("--mqtt-insecure-tls", action="store_true")
    parser.add_argument("--quiet", action="store_true")
    parser.set_defaults(monitor=True)
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv or sys.argv[1:])

    def log(message: str) -> None:
        if not args.quiet:
            print(f"[{utc_now()}] {message}", file=sys.stderr, flush=True)

    if args.event_source == "mqtt" and args.event_sink == "mqtt":
        raise SystemExit("Refusing MQTT->MQTT mode; use HTTP->MQTT on the Codex host and MQTT->BLE near the VFD.")

    mqtt_config = None
    if args.event_source == "mqtt" or args.event_sink == "mqtt":
        try:
            mqtt_config = mqtt_config_from_args(args, f"{args.event_source}-{args.event_sink}")
        except ValueError as exc:
            raise SystemExit(str(exc)) from exc
        if mqtt is None:
            raise SystemExit(
                "MQTT mode requires paho-mqtt; install PC tool dependencies with: "
                "python3 -m pip install -r pc/requirements.txt"
            )

    sink = None
    ble_worker = None
    mqtt_publisher = None

    if args.event_sink == "ble":
        transport = BluezNusTransport(args.device_prefix, args.scan_seconds, log)
        ble_worker = BleNotifyWorker(transport, retry_seconds=args.retry_seconds, log=log)
        sink = ble_worker
    else:
        if mqtt_config is None:
            raise SystemExit("MQTT sink requires MQTT configuration")
        mqtt_publisher = MqttNotifyPublisher(mqtt_config, log=log)
        sink = mqtt_publisher

    controller = BridgeController(
        sink,
        BridgeConfig(show_all_events=args.show_all_events),
        log=log,
    )

    monitor = None
    if args.monitor and args.event_sink == "ble":
        monitor = SystemMonitorPublisher(
            sink,
            page=args.monitor_page,
            interval_seconds=args.monitor_interval,
            show_now=args.monitor_show,
            log=log,
        )
    elif args.monitor:
        log("monitor disabled because event sink is not BLE")

    subscriber = None
    server = None
    if args.event_source == "mqtt":
        if mqtt_config is None:
            raise SystemExit("MQTT source requires MQTT configuration")
        subscriber = MqttNotifySubscriber(mqtt_config, sink, log=log)
    else:
        server = ThreadingHTTPServer((args.host, args.port), make_handler(controller))

    if ble_worker is not None:
        ble_worker.start()
    if mqtt_publisher is not None:
        mqtt_publisher.start()
    if subscriber is not None:
        subscriber.start()
    if monitor is not None:
        monitor.start()

    if server is not None:
        print(
            f"Listening for Codex events on http://{args.host}:{args.port}"
            f" -> {args.event_sink.upper()}"
            f"{' with system monitor' if monitor is not None else ''}",
            flush=True,
        )
    else:
        print(
            f"Listening for MQTT events on {mqtt_config.host}:{mqtt_config.port}"
            f" topic={mqtt_config.topic} -> {args.event_sink.upper()}"
            f"{' with system monitor' if monitor is not None else ''}",
            flush=True,
        )

    try:
        if server is not None:
            server.serve_forever()
        else:
            while True:
                time.sleep(3600)
    except KeyboardInterrupt:
        print("\nStopping Codex VFD bridge.", flush=True)
    finally:
        if server is not None:
            server.server_close()
        if subscriber is not None:
            subscriber.stop()
        if monitor is not None:
            monitor.stop()
        if mqtt_publisher is not None:
            mqtt_publisher.stop()
        if ble_worker is not None:
            ble_worker.stop()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
