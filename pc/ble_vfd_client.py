#!/usr/bin/env python3
"""Native BLE GUI client for the Quasar-DPA VFD firmware.

This client avoids Web Bluetooth and talks to BlueZ directly through the
system D-Bus. It requires Linux + BlueZ, Python tkinter, and dbus-next.
"""

from __future__ import annotations

import asyncio
import queue
import shutil
import subprocess
import threading
import time
import tkinter as tk
from dataclasses import dataclass, field
from tkinter import messagebox, ttk
from typing import Callable

from dbus_next import BusType, Variant
from dbus_next.aio import MessageBus
from dbus_next.errors import DBusError


NUS_SERVICE_UUID = "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
NUS_RX_UUID = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"
NUS_TX_UUID = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"
DEVICE_NAME_PREFIX = "Quasar-DPA"
GRID_COUNT = 16
PAGE_COUNT = 9
BAR_FULL_MASK = 0x07FF
BLE_WRITE_CHUNK_SIZE = 20
MONITOR_UNAVAILABLE_PERCENT = 255
MONITOR_UNAVAILABLE_RATE = 0xFFFFFFFF


def normalize_uuid(value: str) -> str:
    return value.lower()


def variant_value(value):
    return value.value if isinstance(value, Variant) else value


def clamp_int(value, minimum: int, maximum: int) -> int:
    try:
        parsed = int(str(value).strip(), 0)
    except ValueError:
        return minimum
    return max(minimum, min(maximum, parsed))


def parse_mask(value) -> int:
    try:
        return int(str(value).strip(), 0) & 0x07FF
    except ValueError:
        return 0


def format_mask(mask: int) -> str:
    return f"0x{mask & 0x07FF:04x}"


def binary_frame(op: int, payload: bytes) -> bytes:
    length = 1 + len(payload)
    checksum = length ^ op
    for byte in payload:
        checksum ^= byte
    return bytes((0xA5, length, op)) + payload + bytes((checksum,))


def encode_display_text(text: str, limit: int) -> bytes:
    return text.encode("cp437", errors="replace")[:limit]


def decode_display_byte(value: int) -> str:
    try:
        return bytes((value,)).decode("cp437")
    except UnicodeDecodeError:
        return " "


def monitor_percent_value(value: float | None) -> int:
    if value is None:
        return MONITOR_UNAVAILABLE_PERCENT
    return max(0, min(100, round(value)))


def monitor_rate_value(value: float | None) -> int:
    if value is None:
        return MONITOR_UNAVAILABLE_RATE
    return max(0, min(MONITOR_UNAVAILABLE_RATE - 1, round(value)))


@dataclass
class PagePreview:
    chars: list[str] = field(default_factory=lambda: [" "] * GRID_COUNT)
    bars: list[int] = field(default_factory=lambda: [0] * GRID_COUNT)


@dataclass
class SystemSnapshot:
    cpu_percent: float | None
    mem_percent: float | None
    rx_bytes_per_sec: float | None
    tx_bytes_per_sec: float | None
    gpu_percent: float | None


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


class BluezNusClient:
    def __init__(
        self,
        log_cb: Callable[[str, str], None],
        status_cb: Callable[[str, bool], None],
        rx_cb: Callable[[str], None],
    ) -> None:
        self.log_cb = log_cb
        self.status_cb = status_cb
        self.rx_cb = rx_cb

        self.loop = asyncio.new_event_loop()
        self.thread = threading.Thread(
            target=self._run_loop,
            name="bluez-nus-loop",
            daemon=True,
        )
        self.thread.start()

        self.bus: MessageBus | None = None
        self.adapter_path: str | None = None
        self.device_path: str | None = None
        self.rx_char = None
        self.tx_char = None
        self.tx_props = None
        self.connected = False
        self.write_lock: asyncio.Lock | None = None

    def _run_loop(self) -> None:
        asyncio.set_event_loop(self.loop)
        self.loop.run_forever()

    def submit(self, coro) -> None:
        future = asyncio.run_coroutine_threadsafe(coro, self.loop)
        future.add_done_callback(self._done)

    def _done(self, future) -> None:
        try:
            future.result()
        except Exception as exc:  # noqa: BLE GUI should surface all async errors.
            self.log_cb("warn", str(exc))
            self.status_cb("error", False)

    def connect(self, name_prefix: str, scan_seconds: float) -> None:
        self.submit(self._connect(name_prefix, scan_seconds))

    def disconnect(self) -> None:
        self.submit(self._disconnect())

    def write(self, data: bytes, label: str, log: bool = True) -> None:
        self.submit(self._write(data, label, log))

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
        raise RuntimeError("未找到 BlueZ BLE adapter")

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
            name = str(
                variant_value(props.get("Name", props.get("Alias", Variant("s", ""))))
            )
            alias = str(variant_value(props.get("Alias", Variant("s", ""))))
            address = str(variant_value(props.get("Address", Variant("s", ""))))
            if name.startswith(name_prefix) or alias.startswith(name_prefix):
                return path, f"{name or alias} ({address})"
        return None

    async def _connect(self, name_prefix: str, scan_seconds: float) -> None:
        await self._disconnect(silent=True)
        self.status_cb("scanning", False)
        self.log_cb("meta", f"扫描 {name_prefix}")

        self.adapter_path = await self._find_adapter()
        adapter = await self._proxy_iface(self.adapter_path, "org.bluez.Adapter1")
        adapter_props = await self._props_iface(self.adapter_path)

        try:
            await adapter_props.call_set("org.bluez.Adapter1", "Powered", Variant("b", True))
        except DBusError as exc:
            self.log_cb("warn", f"无法设置 adapter Powered: {exc.text}")

        try:
            await adapter.call_set_discovery_filter(
                {
                    "Transport": Variant("s", "le"),
                    "DuplicateData": Variant("b", False),
                }
            )
        except DBusError as exc:
            self.log_cb("warn", f"DiscoveryFilter 被忽略: {exc.text}")

        found = await self._find_device_by_prefix(name_prefix)
        if found is None:
            await adapter.call_start_discovery()
            deadline = time.monotonic() + max(1.0, scan_seconds)
            try:
                while time.monotonic() < deadline:
                    found = await self._find_device_by_prefix(name_prefix)
                    if found is not None:
                        break
                    await asyncio.sleep(0.5)
            finally:
                try:
                    await adapter.call_stop_discovery()
                except DBusError:
                    pass

        if found is None:
            raise RuntimeError(f"未发现设备: {name_prefix}")

        self.device_path, device_label = found
        self.status_cb("connecting", False)
        self.log_cb("meta", f"连接 {device_label}")

        device = await self._proxy_iface(self.device_path, "org.bluez.Device1")
        props = await self._props_iface(self.device_path)
        connected = variant_value(
            await props.call_get("org.bluez.Device1", "Connected")
        )
        if not connected:
            await device.call_connect()

        await self._wait_for_nus_characteristics()
        await self._start_notifications()
        self.connected = True
        self.status_cb(device_label, True)
        self.log_cb("meta", "connected")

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

        raise RuntimeError("已连接，但未找到 NUS RX/TX characteristics")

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
            self.rx_cb(text)

        self.tx_props.on_properties_changed(on_props_changed)
        await self.tx_char.call_start_notify()

    async def _disconnect(self, silent: bool = False) -> None:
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
        was_connected = self.connected
        self.connected = False
        if not silent and was_connected:
            self.log_cb("meta", "disconnected")
            self.status_cb("disconnected", False)

    async def _write(self, data: bytes, label: str, log: bool = True) -> None:
        if self.rx_char is None:
            if log:
                raise RuntimeError("未连接")
            return

        if self.write_lock is None:
            self.write_lock = asyncio.Lock()

        try:
            async with self.write_lock:
                await self._write_locked(data, label, log)
        except Exception as exc:
            if log:
                raise
            self.log_cb("warn", f"{label}: {exc}")

    async def _write_locked(self, data: bytes, label: str, log: bool = True) -> None:
        for start in range(0, len(data), BLE_WRITE_CHUNK_SIZE):
            chunk = data[start : start + BLE_WRITE_CHUNK_SIZE]
            options = {"type": Variant("s", "command")}
            try:
                await self.rx_char.call_write_value(bytes(chunk), options)
            except DBusError:
                options = {"type": Variant("s", "request")}
                await self.rx_char.call_write_value(bytes(chunk), options)
        if log:
            self.log_cb("tx", label)


class VfdClientApp(tk.Tk):
    def __init__(self) -> None:
        super().__init__()
        self.title("Quasar-DPA BLE VFD Client")
        self.minsize(980, 680)

        self.ui_queue: queue.Queue[tuple[str, str, bool | None]] = queue.Queue()
        self.ble = BluezNusClient(self.post_log, self.post_status, self.post_rx)

        self.mode = tk.StringVar(value="text")
        self.status_text = tk.StringVar(value="未连接")
        self.device_prefix = tk.StringVar(value=DEVICE_NAME_PREFIX)
        self.scan_seconds = tk.DoubleVar(value=8.0)
        self.active_page = 0
        self.preview = [PagePreview() for _ in range(PAGE_COUNT)]
        self.monitor_page = tk.IntVar(value=1)
        self.monitor_refresh_ms = tk.IntVar(value=2000)
        self.monitor_show_page = tk.BooleanVar(value=True)
        self.monitor_status = tk.StringVar(value="停止")
        self.monitor_sampler = SystemStatsSampler()
        self.monitor_running = False
        self.monitor_last_page: int | None = None
        self.monitor_last_show: bool | None = None
        self.monitor_last_time_minute: tuple[int, int, int, int] | None = None
        self.monitor_last_date: tuple[int, int, int] | None = None
        self.monitor_last_stats: tuple[int, int, int, int, int] | None = None

        self._build_ui()
        self._render_preview()
        self._render_bar_preview()
        self.after(80, self._drain_ui_queue)
        self.protocol("WM_DELETE_WINDOW", self._on_close)

    def post_log(self, kind: str, message: str) -> None:
        self.ui_queue.put(("log", f"{kind}\0{message}", None))

    def post_status(self, text: str, connected: bool) -> None:
        self.ui_queue.put(("status", text, connected))

    def post_rx(self, text: str) -> None:
        self.ui_queue.put(("log", f"rx\0{text}", None))

    def _drain_ui_queue(self) -> None:
        while True:
            try:
                kind, message, flag = self.ui_queue.get_nowait()
            except queue.Empty:
                break
            if kind == "log":
                log_kind, text = message.split("\0", 1)
                self._append_log(log_kind, text)
            elif kind == "status":
                self.status_text.set(message)
                self.connect_button.configure(state=("disabled" if flag else "normal"))
                self.disconnect_button.configure(state=("normal" if flag else "disabled"))
                if flag and self.monitor_running:
                    self._monitor_force_resync()
                elif flag is False:
                    self.monitor_last_page = None
                    self.monitor_last_show = None
                    self.monitor_last_time_minute = None
                    self.monitor_last_date = None
                    self.monitor_last_stats = None
        self.after(80, self._drain_ui_queue)

    def _build_ui(self) -> None:
        root = ttk.Frame(self, padding=12)
        root.grid(row=0, column=0, sticky="nsew")
        self.columnconfigure(0, weight=1)
        self.rowconfigure(0, weight=1)
        root.columnconfigure(0, weight=3)
        root.columnconfigure(1, weight=2)
        root.rowconfigure(1, weight=1)

        header = ttk.Frame(root)
        header.grid(row=0, column=0, columnspan=2, sticky="ew", pady=(0, 10))
        header.columnconfigure(1, weight=1)
        ttk.Label(header, text="Quasar-DPA BLE VFD Client", font=("", 16, "bold")).grid(
            row=0, column=0, sticky="w"
        )
        ttk.Label(header, textvariable=self.status_text).grid(row=0, column=1, sticky="e")
        self.connect_button = ttk.Button(header, text="连接", command=self._connect)
        self.connect_button.grid(row=0, column=2, padx=(10, 4))
        self.disconnect_button = ttk.Button(
            header,
            text="断开",
            command=self.ble.disconnect,
            state="disabled",
        )
        self.disconnect_button.grid(row=0, column=3)

        left_outer = ttk.Frame(root)
        left_outer.grid(row=1, column=0, sticky="nsew", padx=(0, 10))
        left_outer.columnconfigure(0, weight=1)
        left_outer.rowconfigure(0, weight=1)

        left_canvas = tk.Canvas(left_outer, highlightthickness=0)
        left_canvas.grid(row=0, column=0, sticky="nsew")
        left_scroll = ttk.Scrollbar(left_outer, orient="vertical", command=left_canvas.yview)
        left_scroll.grid(row=0, column=1, sticky="ns")
        left_canvas.configure(yscrollcommand=left_scroll.set)

        left = ttk.Frame(left_canvas)
        left.columnconfigure(0, weight=1)
        left_window = left_canvas.create_window((0, 0), window=left, anchor="nw")

        def update_left_scroll_region(_event=None) -> None:
            left_canvas.configure(scrollregion=left_canvas.bbox("all"))

        def match_left_width(event) -> None:
            left_canvas.itemconfigure(left_window, width=event.width)

        left.bind("<Configure>", update_left_scroll_region)
        left_canvas.bind("<Configure>", match_left_width)

        right = ttk.Frame(root)
        right.grid(row=1, column=1, sticky="nsew")
        right.columnconfigure(0, weight=1)
        right.rowconfigure(1, weight=1)

        self._build_connection_panel(left)
        self._build_monitor_panel(left)
        self._build_page_panel(left)
        self._build_text_panel(left)
        self._build_bar_panel(left)
        self._build_raw_panel(left)
        self._build_preview_panel(right)
        self._build_log_panel(right)

    def _panel(self, parent, title: str, row: int):
        frame = ttk.LabelFrame(parent, text=title, padding=10)
        frame.grid(row=row, column=0, sticky="ew", pady=(0, 10))
        frame.columnconfigure(0, weight=1)
        return frame

    def _build_connection_panel(self, parent) -> None:
        panel = self._panel(parent, "连接与协议", 0)
        panel.columnconfigure(1, weight=1)
        ttk.Label(panel, text="设备名前缀").grid(row=0, column=0, sticky="w")
        ttk.Entry(panel, textvariable=self.device_prefix).grid(row=0, column=1, sticky="ew")
        ttk.Label(panel, text="扫描秒数").grid(row=0, column=2, sticky="w", padx=(10, 0))
        ttk.Spinbox(panel, from_=1, to=30, increment=1, textvariable=self.scan_seconds, width=6).grid(
            row=0, column=3, sticky="w"
        )
        ttk.Radiobutton(panel, text="文本", value="text", variable=self.mode).grid(
            row=1, column=0, sticky="w", pady=(8, 0)
        )
        ttk.Radiobutton(panel, text="二进制", value="binary", variable=self.mode).grid(
            row=1, column=1, sticky="w", pady=(8, 0)
        )

    def _build_page_panel(self, parent) -> None:
        panel = self._panel(parent, "页面", 2)
        buttons = ttk.Frame(panel)
        buttons.grid(row=0, column=0, columnspan=4, sticky="ew")
        for i in range(PAGE_COUNT):
            buttons.columnconfigure(i, weight=1)
            ttk.Button(buttons, text=str(i), command=lambda p=i: self._send_show(p)).grid(
                row=0, column=i, sticky="ew", padx=1
            )

        self.page_value = tk.IntVar(value=1)
        self.page_action = tk.StringVar(value="show")
        ttk.Label(panel, text="页面").grid(row=1, column=0, sticky="w", pady=(8, 0))
        ttk.Spinbox(panel, from_=0, to=8, textvariable=self.page_value, width=6).grid(
            row=1, column=1, sticky="w", pady=(8, 0)
        )
        ttk.Combobox(
            panel,
            textvariable=self.page_action,
            values=("show", "clear"),
            width=10,
            state="readonly",
        ).grid(row=1, column=2, sticky="w", pady=(8, 0))
        ttk.Button(panel, text="发送", command=self._send_page_action).grid(
            row=1, column=3, sticky="e", pady=(8, 0)
        )
        ttk.Label(panel, text="Page 0 会被谱面播放器继续刷新；Page 8 是 OSD。").grid(
            row=2, column=0, columnspan=4, sticky="w", pady=(8, 0)
        )

    def _build_text_panel(self, parent) -> None:
        panel = self._panel(parent, "文本", 3)
        panel.columnconfigure(5, weight=1)
        self.text_page = tk.IntVar(value=1)
        self.text_grid = tk.IntVar(value=0)
        self.text_value = tk.StringVar(value="HELLO VFD")
        ttk.Label(panel, text="页面").grid(row=0, column=0, sticky="w")
        ttk.Spinbox(panel, from_=0, to=8, textvariable=self.text_page, width=5).grid(
            row=0, column=1, padx=(4, 10)
        )
        ttk.Label(panel, text="GRID").grid(row=0, column=2, sticky="w")
        ttk.Spinbox(panel, from_=0, to=15, textvariable=self.text_grid, width=5).grid(
            row=0, column=3, padx=(4, 10)
        )
        ttk.Entry(panel, textvariable=self.text_value).grid(row=0, column=4, columnspan=2, sticky="ew")
        ttk.Button(panel, text="写文本", command=self._send_text).grid(
            row=0, column=6, padx=(10, 0)
        )

    def _build_bar_panel(self, parent) -> None:
        panel = self._panel(parent, "Bar", 4)
        panel.columnconfigure(4, weight=1)
        self.bar_page = tk.IntVar(value=1)
        self.bar_grid = tk.IntVar(value=7)
        self.bar_mask = tk.StringVar(value="0x07ff")
        self.bar_level = tk.IntVar(value=11)
        ttk.Label(panel, text="页面").grid(row=0, column=0, sticky="w")
        ttk.Spinbox(panel, from_=0, to=8, textvariable=self.bar_page, width=5).grid(
            row=0, column=1, padx=(4, 10)
        )
        ttk.Label(panel, text="GRID").grid(row=0, column=2, sticky="w")
        ttk.Spinbox(panel, from_=0, to=15, textvariable=self.bar_grid, width=5).grid(
            row=0, column=3, padx=(4, 10)
        )
        ttk.Entry(panel, textvariable=self.bar_mask, width=10).grid(row=0, column=4, sticky="w")
        ttk.Button(panel, text="设置 Bar", command=self._send_bar).grid(row=0, column=5, padx=(10, 0))
        slider = ttk.Scale(panel, from_=0, to=11, variable=self.bar_level, command=self._on_bar_level)
        slider.grid(row=1, column=0, columnspan=6, sticky="ew", pady=(10, 6))
        self.bar_canvas = tk.Canvas(panel, height=24, highlightthickness=0)
        self.bar_canvas.grid(row=2, column=0, columnspan=6, sticky="ew")
        self.bar_mask.trace_add("write", lambda *_: self._render_bar_preview())
        self.bar_canvas.bind("<Configure>", lambda _event: self._render_bar_preview())

    def _build_monitor_panel(self, parent) -> None:
        panel = self._panel(parent, "系统监控", 1)
        panel.columnconfigure(5, weight=1)
        ttk.Label(panel, text="页面").grid(row=0, column=0, sticky="w")
        ttk.Spinbox(panel, from_=0, to=8, textvariable=self.monitor_page, width=5).grid(
            row=0, column=1, padx=(4, 10)
        )
        ttk.Label(panel, text="刷新 ms").grid(row=0, column=2, sticky="w")
        ttk.Spinbox(
            panel,
            from_=1000,
            to=10000,
            increment=500,
            textvariable=self.monitor_refresh_ms,
            width=6,
        ).grid(row=0, column=3, padx=(4, 10))
        ttk.Checkbutton(panel, text="显示", variable=self.monitor_show_page).grid(
            row=0, column=4, sticky="w"
        )
        self.monitor_start_button = ttk.Button(panel, text="开始", command=self._start_monitor)
        self.monitor_start_button.grid(row=1, column=0, columnspan=2, sticky="ew", pady=(8, 0))
        self.monitor_stop_button = ttk.Button(
            panel,
            text="停止",
            command=self._stop_monitor,
            state="disabled",
        )
        self.monitor_stop_button.grid(row=1, column=2, columnspan=2, sticky="ew", pady=(8, 0))
        ttk.Label(panel, textvariable=self.monitor_status).grid(
            row=1, column=4, columnspan=2, sticky="w", padx=(10, 0), pady=(8, 0)
        )

    def _build_raw_panel(self, parent) -> None:
        panel = self._panel(parent, "原始文本命令", 5)
        panel.columnconfigure(0, weight=1)
        self.raw_command = tk.StringVar(value="TEXT 1 0 BLE READY")
        entry = ttk.Entry(panel, textvariable=self.raw_command)
        entry.grid(row=0, column=0, sticky="ew")
        entry.bind("<Return>", lambda _event: self._send_raw())
        ttk.Button(panel, text="发送", command=self._send_raw).grid(row=0, column=1, padx=(10, 0))

    def _build_preview_panel(self, parent) -> None:
        panel = ttk.LabelFrame(parent, text="本地预览", padding=10)
        panel.grid(row=0, column=0, sticky="ew", pady=(0, 10))
        panel.columnconfigure(0, weight=1)
        self.preview_canvas = tk.Canvas(panel, height=230, bg="#111917", highlightthickness=0)
        self.preview_canvas.grid(row=0, column=0, sticky="ew")
        self.preview_canvas.bind("<Configure>", lambda _event: self._render_preview())
        ttk.Button(panel, text="重置预览", command=self._reset_preview).grid(row=1, column=0, sticky="e", pady=(8, 0))

    def _build_log_panel(self, parent) -> None:
        panel = ttk.LabelFrame(parent, text="日志", padding=10)
        panel.grid(row=1, column=0, sticky="nsew")
        panel.columnconfigure(0, weight=1)
        panel.rowconfigure(0, weight=1)
        self.log_text = tk.Text(panel, height=16, wrap="word", state="disabled")
        self.log_text.grid(row=0, column=0, sticky="nsew")
        scroll = ttk.Scrollbar(panel, orient="vertical", command=self.log_text.yview)
        scroll.grid(row=0, column=1, sticky="ns")
        self.log_text.configure(yscrollcommand=scroll.set)
        self.log_text.tag_configure("rx", foreground="#b91c1c")
        self.log_text.tag_configure("tx", foreground="#1d4ed8")
        self.log_text.tag_configure("meta", foreground="#047857")
        self.log_text.tag_configure("warn", foreground="#b45309")
        ttk.Button(panel, text="清空", command=self._clear_log).grid(row=1, column=0, sticky="e", pady=(8, 0))

    def _connect(self) -> None:
        self.status_text.set("扫描中")
        self.ble.connect(self.device_prefix.get().strip() or DEVICE_NAME_PREFIX, self.scan_seconds.get())

    def _mode(self) -> str:
        return self.mode.get()

    def _send_bytes(
        self,
        text_command: str,
        op: int | None = None,
        payload: bytes = b"",
        log: bool = True,
    ) -> None:
        if self._mode() == "binary":
            if op is None:
                self.ble.write(
                    (text_command + "\n").encode("utf-8"),
                    f"TX text {text_command}",
                    log=log,
                )
            else:
                self.ble.write(binary_frame(op, payload), f"TX bin {text_command}", log=log)
        else:
            self.ble.write(
                (text_command + "\n").encode("utf-8"),
                f"TX text {text_command}",
                log=log,
            )

    def _send_show(self, page) -> None:
        page = clamp_int(page, 0, 8)
        self._send_bytes(f"SHOW {page}", 0x01, bytes((page,)))
        self.active_page = page
        self._render_preview()

    def _send_clear(self, page) -> None:
        page = clamp_int(page, 0, 8)
        self._send_bytes(f"CLR {page}", 0x02, bytes((page,)))
        self.preview[page] = PagePreview()
        self._render_preview()

    def _send_page_action(self) -> None:
        if self.page_action.get() == "clear":
            self._send_clear(self.page_value.get())
        else:
            self._send_show(self.page_value.get())

    def _send_text(self) -> None:
        page = clamp_int(self.text_page.get(), 0, 8)
        grid = clamp_int(self.text_grid.get(), 0, 15)
        text = self.text_value.get()
        encoded = encode_display_text(text, 16 - grid)
        if self._mode() == "binary" or any(byte < 0x20 for byte in encoded):
            payload = bytes((page, grid)) + encoded
            self.ble.write(binary_frame(0x03, payload), f"TX bin TEXT {page} {grid} {text}")
        else:
            data = f"TEXT {page} {grid} ".encode("ascii") + encoded + b"\n"
            self.ble.write(data, f"TX text TEXT {page} {grid} {text}")
        for idx, byte in enumerate(encoded):
            pos = grid + idx
            if pos >= GRID_COUNT:
                break
            self.preview[page].chars[pos] = decode_display_byte(byte)
        self._render_preview()

    def _send_bar(self) -> None:
        page = clamp_int(self.bar_page.get(), 0, 8)
        grid = clamp_int(self.bar_grid.get(), 0, 15)
        mask = parse_mask(self.bar_mask.get())
        payload = bytes((page, grid, mask & 0xFF, (mask >> 8) & 0xFF))
        self._send_bytes(f"BAR {page} {grid} {format_mask(mask)}", 0x04, payload)
        self.preview[page].bars[grid] = mask
        self._render_preview()

    def _send_raw(self) -> None:
        command = self.raw_command.get().rstrip()
        if command:
            self.ble.write((command + "\n").encode("cp437", errors="replace"), f"TX text {command}")

    def _start_monitor(self) -> None:
        if self.monitor_running:
            return

        self.monitor_running = True
        self.monitor_sampler.reset()
        self.monitor_last_page = None
        self.monitor_last_show = None
        self.monitor_last_time_minute = None
        self.monitor_last_date = None
        self.monitor_last_stats = None
        self.monitor_status.set("运行")
        self.monitor_start_button.configure(state="disabled")
        self.monitor_stop_button.configure(state="normal")
        self._monitor_tick()

    def _stop_monitor(self) -> None:
        self.monitor_running = False
        if self.ble.connected:
            self._send_bytes("MON OFF", 0x10, bytes((0x00, self._monitor_page())), log=False)
        self.monitor_last_page = None
        self.monitor_last_show = None
        self.monitor_last_time_minute = None
        self.monitor_last_date = None
        self.monitor_last_stats = None
        self.monitor_status.set("停止")
        self.monitor_start_button.configure(state="normal")
        self.monitor_stop_button.configure(state="disabled")

    def _monitor_page(self) -> int:
        page = clamp_int(self.monitor_page.get(), 0, 8)
        self.monitor_page.set(page)
        return page

    def _monitor_refresh_interval_ms(self) -> int:
        interval = clamp_int(self.monitor_refresh_ms.get(), 1000, 10000)
        self.monitor_refresh_ms.set(interval)
        return interval

    def _monitor_tick(self) -> None:
        if not self.monitor_running:
            return

        self._monitor_publish_state(force=False)
        self.after(self._monitor_refresh_interval_ms(), self._monitor_tick)

    def _monitor_force_resync(self) -> None:
        self.monitor_last_page = None
        self.monitor_last_show = None
        self.monitor_last_time_minute = None
        self.monitor_last_date = None
        self.monitor_last_stats = None
        self._monitor_publish_state(force=True)

    def _monitor_publish_state(self, force: bool) -> None:
        if not self.monitor_running:
            return

        page = self._monitor_page()
        show_now = bool(self.monitor_show_page.get())
        if force or page != self.monitor_last_page or show_now != self.monitor_last_show:
            if self._send_monitor_control(page, enabled=True, show_now=show_now):
                self.monitor_last_page = page
                self.monitor_last_show = show_now
                self.preview[page] = PagePreview()
                if show_now:
                    self.active_page = page
                self._render_preview()

        self._send_monitor_time(force=force)
        self._send_monitor_date(force=force)
        snapshot = self.monitor_sampler.sample()
        self._send_monitor_stats(snapshot, force=force)
        self.monitor_status.set(f"运行 {time.strftime('%H:%M')}")

    def _send_monitor_control(self, page: int, enabled: bool, show_now: bool) -> bool:
        if not self.ble.connected:
            return False

        if self._mode() == "binary":
            flags = (0x01 if enabled else 0x00) | (0x02 if show_now else 0x00)
            self.ble.write(
                binary_frame(0x10, bytes((flags, page))),
                f"TX bin MON_CTRL flags={flags} page={page}",
                log=False,
            )
        else:
            command = f"MON {'ON' if enabled else 'OFF'}"
            if enabled:
                command = f"{command} {page}"
            self.ble.write((command + "\n").encode("utf-8"), f"TX text {command}", log=False)
            if enabled and show_now:
                self.ble.write(b"MON SHOW\n", "TX text MON SHOW", log=False)
        return True

    def _send_monitor_time(self, force: bool) -> None:
        if not self.ble.connected:
            return

        now = time.localtime()
        minute_key = (now.tm_year, now.tm_yday, now.tm_hour, now.tm_min)
        if not force and minute_key == self.monitor_last_time_minute:
            return

        if self._mode() == "binary":
            self.ble.write(
                binary_frame(0x11, bytes((now.tm_hour, now.tm_min, now.tm_sec))),
                f"TX bin TIME {now.tm_hour:02d}:{now.tm_min:02d}:{now.tm_sec:02d}",
                log=False,
            )
        else:
            command = f"TIME {now.tm_hour:02d}:{now.tm_min:02d}:{now.tm_sec:02d}"
            self.ble.write((command + "\n").encode("utf-8"), f"TX text {command}", log=False)
        self.monitor_last_time_minute = minute_key

    def _send_monitor_date(self, force: bool) -> None:
        if not self.ble.connected:
            return

        now = time.localtime()
        date_key = (now.tm_year, now.tm_mon, now.tm_mday)
        if not force and date_key == self.monitor_last_date:
            return

        if self._mode() == "binary":
            payload = (
                int(now.tm_year).to_bytes(2, "little")
                + bytes((now.tm_mon, now.tm_mday))
            )
            self.ble.write(
                binary_frame(0x13, payload),
                f"TX bin DATE {now.tm_year:04d}-{now.tm_mon:02d}-{now.tm_mday:02d}",
                log=False,
            )
        else:
            command = f"DATE {now.tm_year:04d}-{now.tm_mon:02d}-{now.tm_mday:02d}"
            self.ble.write((command + "\n").encode("utf-8"), f"TX text {command}", log=False)
        self.monitor_last_date = date_key

    def _send_monitor_stats(self, snapshot: SystemSnapshot, force: bool) -> None:
        if not self.ble.connected:
            return

        values = (
            monitor_percent_value(snapshot.cpu_percent),
            monitor_percent_value(snapshot.mem_percent),
            monitor_percent_value(snapshot.gpu_percent),
            monitor_rate_value(snapshot.rx_bytes_per_sec),
            monitor_rate_value(snapshot.tx_bytes_per_sec),
        )
        if not force and values == self.monitor_last_stats:
            return

        cpu, mem, gpu, rx_bps, tx_bps = values
        if self._mode() == "binary":
            payload = (
                bytes((cpu, mem, gpu))
                + rx_bps.to_bytes(4, "little")
                + tx_bps.to_bytes(4, "little")
            )
            self.ble.write(binary_frame(0x12, payload), "TX bin STAT", log=False)
        else:
            command = f"STAT {cpu} {mem} {gpu} {rx_bps} {tx_bps}"
            self.ble.write((command + "\n").encode("utf-8"), f"TX text {command}", log=False)
        self.monitor_last_stats = values

    def _on_bar_level(self, _value=None) -> None:
        level = clamp_int(self.bar_level.get(), 0, 11)
        mask = (1 << level) - 1 if level > 0 else 0
        self.bar_mask.set(format_mask(mask))

    def _render_bar_preview(self) -> None:
        if not hasattr(self, "bar_canvas"):
            return
        canvas = self.bar_canvas
        canvas.delete("all")
        width = max(canvas.winfo_width(), 1)
        height = max(canvas.winfo_height(), 1)
        gap = 3
        seg_w = max((width - gap * 10) / 11, 1)
        mask = parse_mask(self.bar_mask.get())
        for idx in range(11):
            x0 = idx * (seg_w + gap)
            x1 = x0 + seg_w
            fill = "#0f766e" if mask & (1 << idx) else "#edf1ee"
            outline = "#0f766e" if mask & (1 << idx) else "#cbd5d1"
            canvas.create_rectangle(x0, 2, x1, height - 2, fill=fill, outline=outline)

    def _render_preview(self) -> None:
        if not hasattr(self, "preview_canvas"):
            return
        canvas = self.preview_canvas
        canvas.delete("all")
        width = max(canvas.winfo_width(), 1)
        height = max(canvas.winfo_height(), 1)
        margin = 8
        gap = 4
        cell_w = max((width - margin * 2 - gap * (GRID_COUNT - 1)) / GRID_COUNT, 12)
        cell_h = max(height - margin * 2, 120)
        page = self.preview[self.active_page]

        for grid in range(GRID_COUNT):
            x0 = margin + grid * (cell_w + gap)
            y0 = margin
            x1 = x0 + cell_w
            y1 = y0 + cell_h
            canvas.create_rectangle(x0, y0, x1, y1, fill="#16211e", outline="#273a36")
            canvas.create_text(
                (x0 + x1) / 2,
                y0 + cell_h * 0.30,
                text=page.chars[grid],
                fill="#9ff0d1",
                font=("TkFixedFont", max(8, int(cell_w * 0.42)), "bold"),
            )
            mask = page.bars[grid]
            bar_top = y0 + cell_h * 0.54
            bar_h = max((y1 - bar_top - 6) / 11, 1)
            for seg in range(11):
                sy0 = bar_top + seg * bar_h
                sy1 = sy0 + max(bar_h - 1, 1)
                fill = "#e7ff84" if mask & (1 << seg) else "#20302c"
                canvas.create_rectangle(x0 + 4, sy0, x1 - 4, sy1, fill=fill, outline=fill)

        canvas.create_text(
            margin,
            height - 4,
            anchor="sw",
            fill="#a7f3d0",
            text=f"page {self.active_page}",
            font=("TkDefaultFont", 9),
        )

    def _reset_preview(self) -> None:
        self.preview = [PagePreview() for _ in range(PAGE_COUNT)]
        self.active_page = 0
        self._render_preview()

    def _append_log(self, kind: str, message: str) -> None:
        timestamp = time.strftime("%H:%M:%S")
        self.log_text.configure(state="normal")
        self.log_text.insert("end", f"[{timestamp}] {message}\n", kind)
        self.log_text.see("end")
        self.log_text.configure(state="disabled")

    def _clear_log(self) -> None:
        self.log_text.configure(state="normal")
        self.log_text.delete("1.0", "end")
        self.log_text.configure(state="disabled")

    def _on_close(self) -> None:
        self.monitor_running = False
        try:
            self.ble.disconnect()
        except Exception:
            pass
        self.destroy()


def main() -> None:
    try:
        app = VfdClientApp()
    except Exception as exc:
        messagebox.showerror("启动失败", str(exc))
        raise
    app.mainloop()


if __name__ == "__main__":
    main()
