#!/usr/bin/env python3
"""GUI for the GlucoPatch emitter controller over BLE.

Drives six emitter pairs, each holding one 860 nm emitter (ir860nm_1..6) and
one 960 nm emitter (ir960nm_1..6). All 860 nm emitters share one period and
duty, all 960 nm emitters share another.

Talks to the firmware's Nordic UART Service using newline terminated ASCII
commands. Every command is answered with a "status key=value ..." line, which
drives the readout at the bottom of the window.

Requires: bleak (pip install bleak). tkinter ships with CPython.

Usage: python pwm_gui.py
"""

import asyncio
import queue
import threading
import tkinter as tk
from collections import deque
from tkinter import ttk, scrolledtext

from bleak import BleakClient, BleakScanner

NUS_RX_CHAR = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"  # phone -> device (write)
NUS_TX_CHAR = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"  # device -> phone (notify)

DEVICE_NAME = "GlucoPatch PWM"

# Emitter pairs. Each pair is one 860 nm and one 960 nm emitter; the pin each
# one sits on is a hardware detail and is deliberately not surfaced here.
GROUP_COUNT = 6
SIDE_860 = "860"
SIDE_960 = "960"

# The two duty cycles are independent; neither may exceed 80 %.
# Mirrors PWM_DUTY_* in src/pwm_groups.h.
DUTY_MIN = 0
DUTY_MAX = 80


def group_text(num: int) -> str:
    if num == 0:
        return "all off"
    return f"ir860nm_{num} / ir960nm_{num}"


# Milliseconds per display unit. The device speaks milliseconds throughout;
# these only affect what the entry boxes show and accept.
MS_PER_SECOND = 1000
MS_PER_MINUTE = 60000


def ms_to_units(milliseconds: str, scale: int) -> str:
    """Format a device millisecond value in display units, e.g. 300000 -> 5."""
    try:
        return f"{int(milliseconds) / scale:g}"
    except ValueError:
        return milliseconds

# Analog input: P0.02 / AIN0 against the VDD/4 reference at 1/4 gain, so full
# scale is the supply itself. Keep this in sync with the board overlay.
ADC_FULL_SCALE_MV = 3300
TRACE_POINTS = 180

# Dark palette. Hues are reused consistently: accent for interactive things,
# OK/WARN/ERR for state, and one colour per PWM group.
BG = "#181b21"
PANEL = "#222732"
FIELD = "#2b313d"
GRID = "#2f3746"
FG = "#e7ebf2"
MUTED = "#94a0b4"
ACCENT = "#38bdf8"
ACCENT_HI = "#7dd3fc"
OK = "#4ade80"
WARN = "#fbbf24"
ERR = "#f87171"

TRACE_BG = "#12151a"
TRACE_FILL = "#164e63"

GROUP_COLORS = {
    0: MUTED,
    1: "#38bdf8",
    2: "#4ade80",
    3: "#fbbf24",
    4: "#fb923c",
    5: "#f472b6",
    6: "#a78bfa",
}

# Period presets in nanoseconds. The firmware clamps to 500 ns .. 262 ms.
PERIOD_PRESETS = [
    ("1 us (1 MHz)", 1000),
    ("2 us (500 kHz)", 2000),
    ("10 us (100 kHz)", 10000),
    ("100 us (10 kHz)", 100000),
    ("1 ms (1 kHz)", 1000000),
    ("25 ms (40 Hz)", 25000000),
]


class BleWorker:
    """Owns an asyncio loop on a background thread and the BLE connection.

    All GUI-bound updates are pushed onto an event queue as (kind, payload)
    tuples rather than touching tkinter from the asyncio thread.
    """

    def __init__(self, events: queue.Queue):
        self._events = events
        self._loop = asyncio.new_event_loop()
        self._client = None
        self._rx_buf = ""
        self._thread = threading.Thread(target=self._run_loop, daemon=True)
        self._thread.start()

    def _run_loop(self):
        asyncio.set_event_loop(self._loop)
        self._loop.run_forever()

    def submit(self, coro):
        """Schedule a coroutine on the worker loop from the GUI thread."""
        return asyncio.run_coroutine_threadsafe(coro, self._loop)

    def _emit(self, kind, payload=None):
        self._events.put((kind, payload))

    def _on_notify(self, _sender, data: bytearray):
        """Reassemble notification fragments into whole lines."""
        self._rx_buf += data.decode("utf-8", errors="replace")
        while "\n" in self._rx_buf:
            line, self._rx_buf = self._rx_buf.split("\n", 1)
            line = line.strip()
            if line:
                self._emit("line", line)

    def _on_disconnect(self, _client):
        self._client = None
        self._rx_buf = ""
        self._emit("disconnected")

    async def scan(self, timeout: float = 5.0):
        self._emit("log", f"Scanning {timeout:.0f}s ...")
        try:
            devices = await BleakScanner.discover(timeout=timeout)
        except Exception as exc:  # adapter missing, permissions, etc.
            self._emit("log", f"Scan failed: {exc}")
            return

        found = [(d.name or "(unnamed)", d.address) for d in devices]
        # Surface the firmware's advertised name first.
        found.sort(key=lambda item: (item[0] != DEVICE_NAME, item[0]))
        self._emit("devices", found)
        self._emit("log", f"Found {len(found)} device(s)")

    async def connect(self, address: str):
        await self.disconnect()
        self._emit("log", f"Connecting to {address} ...")
        try:
            client = BleakClient(address, disconnected_callback=self._on_disconnect)
            await client.connect()
            await client.start_notify(NUS_TX_CHAR, self._on_notify)
        except Exception as exc:
            self._emit("log", f"Connect failed: {exc}")
            self._emit("disconnected")
            return

        self._client = client
        self._emit("connected", address)
        await self.send("status")

    async def disconnect(self):
        client, self._client = self._client, None
        if client is None:
            return
        try:
            await client.disconnect()
        except Exception as exc:
            self._emit("log", f"Disconnect error: {exc}")
        self._emit("disconnected")

    async def send(self, command: str):
        client = self._client
        if client is None or not client.is_connected:
            self._emit("log", "Not connected")
            return
        try:
            await client.write_gatt_char(
                NUS_RX_CHAR, (command + "\n").encode("ascii"), response=False
            )
        except Exception as exc:
            self._emit("log", f"Write failed: {exc}")
            return
        self._emit("sent", command)


class App(ttk.Frame):
    def __init__(self, master: tk.Tk):
        # The panel stack is taller than most screens, and tkinter clips
        # rather than scrolls, so the content lives inside a scrollable
        # canvas instead of being gridded straight into the window.
        master.columnconfigure(0, weight=1)
        master.rowconfigure(0, weight=1)

        self._canvas = tk.Canvas(master, highlightthickness=0, background=BG)
        self._canvas.grid(row=0, column=0, sticky="nsew")

        scrollbar = ttk.Scrollbar(master, orient="vertical",
                                  command=self._canvas.yview)
        scrollbar.grid(row=0, column=1, sticky="ns")
        self._canvas.configure(yscrollcommand=scrollbar.set)

        super().__init__(self._canvas, padding=10)
        self._window = self._canvas.create_window((0, 0), window=self, anchor="nw")

        self.bind("<Configure>", self._on_content_configure)
        self._canvas.bind("<Configure>", self._on_canvas_configure)
        master.bind_all("<MouseWheel>", self._on_mousewheel)

        self.events: queue.Queue = queue.Queue()
        self.ble = BleWorker(self.events)
        self.devices: list[tuple[str, str]] = []
        self.connected = False

        self._apply_theme()
        self._build()
        self._set_controls_enabled(False)
        self.after(100, self._drain_events)

    # -------------------------------------------------------------- scrolling

    def _on_content_configure(self, _event):
        """Content changed size: refresh what the canvas considers scrollable."""
        self._canvas.configure(scrollregion=self._canvas.bbox("all"))

    def _on_canvas_configure(self, event):
        """Keep the content exactly as wide as the viewport."""
        self._canvas.itemconfigure(self._window, width=event.width)

    def _on_mousewheel(self, event):
        # Windows reports delta in multiples of 120.
        self._canvas.yview_scroll(-int(event.delta / 120), "units")

    # ----------------------------------------------------------------- theme

    def _apply_theme(self):
        """Dark ttk theme. Needs 'clam' - the native Windows theme ignores
        most background and fieldbackground settings.
        """
        root = self.winfo_toplevel()
        root.configure(background=BG)

        style = ttk.Style()
        style.theme_use("clam")

        style.configure(".", background=BG, foreground=FG,
                        fieldbackground=FIELD, bordercolor=GRID,
                        lightcolor=GRID, darkcolor=GRID, borderwidth=0)
        style.configure("TFrame", background=BG)
        style.configure("TLabel", background=BG, foreground=FG)
        style.configure("Muted.TLabel", background=BG, foreground=MUTED)
        style.configure("Readout.TLabel", background=BG, foreground=ACCENT,
                        font=("TkDefaultFont", 15, "bold"))
        style.configure("Duty.TLabel", background=BG, foreground=ACCENT,
                        font=("TkDefaultFont", 10, "bold"))

        style.configure("TLabelframe", background=BG, bordercolor=GRID,
                        relief="solid", borderwidth=1)
        style.configure("TLabelframe.Label", background=BG, foreground=ACCENT,
                        font=("TkDefaultFont", 9, "bold"))

        style.configure("TButton", background=FIELD, foreground=FG,
                        borderwidth=0, focusthickness=0, padding=(10, 5))
        style.map("TButton",
                  background=[("disabled", PANEL), ("active", ACCENT)],
                  foreground=[("disabled", GRID), ("active", BG)])

        style.configure("Accent.TButton", background=ACCENT, foreground=BG,
                        font=("TkDefaultFont", 9, "bold"))
        style.map("Accent.TButton",
                  background=[("disabled", PANEL), ("active", ACCENT_HI)],
                  foreground=[("disabled", GRID)])

        style.configure("Stop.TButton", background=FIELD, foreground=ERR)
        style.map("Stop.TButton",
                  background=[("disabled", PANEL), ("active", ERR)],
                  foreground=[("disabled", GRID), ("active", BG)])

        style.configure("Go.TButton", background=FIELD, foreground=OK)
        style.map("Go.TButton",
                  background=[("disabled", PANEL), ("active", OK)],
                  foreground=[("disabled", GRID), ("active", BG)])

        style.configure("TEntry", fieldbackground=FIELD, foreground=FG,
                        insertcolor=ACCENT, padding=4)
        style.map("TEntry", foreground=[("disabled", GRID)])

        style.configure("TCombobox", fieldbackground=FIELD, background=FIELD,
                        foreground=FG, arrowcolor=ACCENT, padding=4)
        style.map("TCombobox",
                  fieldbackground=[("readonly", FIELD), ("disabled", PANEL)],
                  foreground=[("disabled", GRID)],
                  arrowcolor=[("disabled", GRID)])

        style.configure("Horizontal.TScale", background=BG, troughcolor=FIELD)
        style.map("Horizontal.TScale", background=[("active", BG)])

        style.configure("Vertical.TScrollbar", background=FIELD, troughcolor=BG,
                        bordercolor=BG, arrowcolor=MUTED,
                        darkcolor=FIELD, lightcolor=FIELD)
        style.map("Vertical.TScrollbar", background=[("active", ACCENT)])

        # One style per group so each radio button carries its own colour.
        for num, color in GROUP_COLORS.items():
            name = f"Group{num}.TRadiobutton"
            style.configure(name, background=BG, foreground=color,
                            indicatorcolor=FIELD, padding=3)
            style.map(name,
                      background=[("active", PANEL)],
                      foreground=[("disabled", GRID)],
                      indicatorcolor=[("disabled", PANEL), ("selected", color),
                                      ("!selected", FIELD)])

        # The combobox dropdown is a plain Tk listbox, styled via options.
        root.option_add("*TCombobox*Listbox.background", FIELD)
        root.option_add("*TCombobox*Listbox.foreground", FG)
        root.option_add("*TCombobox*Listbox.selectBackground", ACCENT)
        root.option_add("*TCombobox*Listbox.selectForeground", BG)

    # ---------------------------------------------------------------- layout

    def _build_side(self, side: str, title: str, row: int):
        """Duty and period controls for one wavelength (SIDE_860 or SIDE_960)."""
        frame = ttk.LabelFrame(self, text=title, padding=8)
        frame.grid(row=row, column=0, sticky="ew", pady=(10, 0))
        frame.columnconfigure(1, weight=1)

        # Duty: send on release so dragging does not flood the link.
        default = 40 if side == SIDE_860 else 60
        ttk.Label(frame, text="Duty").grid(row=0, column=0, sticky="w")
        var = tk.IntVar(value=default)
        label = ttk.Label(frame, text=f"{default} %", width=6, style="Duty.TLabel")
        scale = ttk.Scale(
            frame, from_=DUTY_MIN, to=DUTY_MAX, variable=var,
            command=lambda _v, s=side: self._on_duty_move(s),
        )
        scale.grid(row=0, column=1, sticky="ew", padx=6)
        scale.bind("<ButtonRelease-1>", lambda _e, s=side: self._on_duty_release(s))
        label.grid(row=0, column=2, sticky="e")

        ttk.Label(frame, text=f"{DUTY_MIN}-{DUTY_MAX} %",
                  style="Muted.TLabel").grid(row=1, column=1, sticky="w", padx=6)

        ttk.Label(frame, text="Period").grid(row=2, column=0, sticky="w", pady=(8, 0))
        box = ttk.Combobox(frame, values=[name for name, _ns in PERIOD_PRESETS])
        box.set("1 us (1 MHz)")
        box.grid(row=2, column=1, sticky="ew", padx=6, pady=(8, 0))
        box.bind("<<ComboboxSelected>>", lambda _e, s=side: self._on_period(s))
        btn = ttk.Button(frame, text="Set", command=lambda s=side: self._on_period(s))
        btn.grid(row=2, column=2, pady=(8, 0))

        self.duty_var[side] = var
        self.duty_label[side] = label
        self.duty_scale[side] = scale
        self.period_box[side] = box
        self._controls += [scale, box, btn]

    def _build(self):
        self.columnconfigure(0, weight=1)
        # Widgets that only make sense while a device is connected.
        self._controls: list[tk.Widget] = []

        conn = ttk.LabelFrame(self, text="Connection", padding=8)
        conn.grid(row=0, column=0, sticky="ew")
        conn.columnconfigure(1, weight=1)

        ttk.Button(conn, text="Scan", command=self._on_scan).grid(row=0, column=0)
        self.device_box = ttk.Combobox(conn, state="readonly", values=[])
        self.device_box.grid(row=0, column=1, sticky="ew", padx=6)
        self.connect_btn = ttk.Button(conn, text="Connect", style="Accent.TButton",
                                      command=self._on_connect)
        self.connect_btn.grid(row=0, column=2)

        self.conn_label = ttk.Label(conn, text="●  Disconnected", foreground=ERR)
        self.conn_label.grid(row=1, column=0, columnspan=2, sticky="w", pady=(6, 0))

        # The device only advertises while a session is running, so scanning
        # finds nothing until the button has been held for 3 s.
        self.session_label = ttk.Label(conn, text="idle", foreground=MUTED,
                                       font=("TkDefaultFont", 9, "bold"))
        self.session_label.grid(row=1, column=2, sticky="e", pady=(6, 0))

        # The two sides are independent, so each gets its own duty and period.
        self.duty_var: dict[str, tk.IntVar] = {}
        self.duty_label: dict[str, ttk.Label] = {}
        self.duty_scale: dict[str, ttk.Scale] = {}
        self.period_box: dict[str, ttk.Combobox] = {}

        self._build_side(SIDE_860, "ir860nm  ·  all six 860 nm emitters", row=1)
        self._build_side(SIDE_960, "ir960nm  ·  all six 960 nm emitters", row=2)

        timing = ttk.LabelFrame(self, text="Timing", padding=8)
        timing.grid(row=3, column=0, sticky="ew", pady=(10, 0))
        timing.columnconfigure(1, weight=1)

        self.dwell_var = tk.StringVar(value="5")
        self.length_var = tk.StringVar(value="5")

        # Status key -> (entry variable, milliseconds per display unit), used
        # to convert device values back into the units shown here.
        self._time_fields: dict[str, tuple[tk.StringVar, int]] = {
            "dwell": (self.dwell_var, MS_PER_SECOND),
            "length": (self.length_var, MS_PER_MINUTE),
        }

        # The button hold time is still settable over BLE with "hold <ms>",
        # it just has no dedicated control here.
        for row, (text, var, command, scale) in enumerate((
            ("Pair dwell (s)", self.dwell_var, "dwell", MS_PER_SECOND),
            ("Session length (min)", self.length_var, "length", MS_PER_MINUTE),
        )):
            pad = (0 if row == 0 else 8, 0)
            ttk.Label(timing, text=text).grid(row=row, column=0, sticky="w", pady=pad)
            entry = ttk.Entry(timing, textvariable=var)
            entry.grid(row=row, column=1, sticky="ew", padx=6, pady=pad)
            btn = ttk.Button(
                timing, text="Set",
                command=lambda v=var, c=command, s=scale: self._on_time_field(c, v, s),
            )
            btn.grid(row=row, column=2, pady=pad)
            entry.bind(
                "<Return>",
                lambda _e, v=var, c=command, s=scale: self._on_time_field(c, v, s),
            )
            self._controls += [entry, btn]

        groups = ttk.LabelFrame(self, text="Emitter pair", padding=8)
        groups.grid(row=4, column=0, sticky="ew", pady=(10, 0))

        self.group_var = tk.IntVar(value=-1)
        for num in range(GROUP_COUNT + 1):
            label = "All off" if num == 0 else group_text(num)
            radio = ttk.Radiobutton(
                groups, text=label, value=num, variable=self.group_var,
                command=self._on_group, style=f"Group{num}.TRadiobutton",
            )
            radio.grid(row=num // 2, column=num % 2, sticky="w", padx=(0, 16))
            self._controls.append(radio)

        cycle = ttk.Frame(groups)
        cycle.grid(row=4, column=0, columnspan=2, sticky="w", pady=(8, 0))
        start_btn = ttk.Button(cycle, text="▶  Start cycling", style="Go.TButton",
                               command=lambda: self._send("cycle 1"))
        start_btn.grid(row=0, column=0)
        stop_btn = ttk.Button(cycle, text="■  Stop cycling", style="Stop.TButton",
                              command=lambda: self._send("cycle 0"))
        stop_btn.grid(row=0, column=1, padx=6)
        refresh_btn = ttk.Button(cycle, text="Refresh", command=lambda: self._send("status"))
        refresh_btn.grid(row=0, column=2)

        self._controls += [start_btn, stop_btn, refresh_btn]

        analog = ttk.LabelFrame(self, text="Analog input", padding=8)
        analog.grid(row=5, column=0, sticky="ew", pady=(10, 0))
        analog.columnconfigure(3, weight=1)

        self.adc_label = ttk.Label(analog, text="--- mV", style="Readout.TLabel")
        self.adc_label.grid(row=0, column=0, sticky="w")
        self.adc_raw_label = ttk.Label(analog, text="raw ---", style="Muted.TLabel")
        self.adc_raw_label.grid(row=0, column=1, sticky="w", padx=(10, 16))

        ttk.Label(analog, text="Every (s)", style="Muted.TLabel").grid(
            row=0, column=2, sticky="e"
        )
        self.adc_rate_var = tk.StringVar(value="1")
        self._time_fields["adcrate"] = (self.adc_rate_var, MS_PER_SECOND)
        adc_rate_entry = ttk.Entry(analog, textvariable=self.adc_rate_var, width=8)
        adc_rate_entry.grid(row=0, column=3, sticky="w", padx=6)
        adc_rate_btn = ttk.Button(analog, text="Set", command=self._on_adc_rate)
        adc_rate_btn.grid(row=0, column=4)
        adc_stop_btn = ttk.Button(analog, text="Stop", style="Stop.TButton",
                                  command=lambda: self._send("adcrate 0"))
        adc_stop_btn.grid(row=0, column=5, padx=(6, 0))
        adc_once_btn = ttk.Button(analog, text="Read once",
                                  command=lambda: self._send("adc"))
        adc_once_btn.grid(row=0, column=6, padx=(6, 0))

        self.trace = tk.Canvas(analog, height=80, background=TRACE_BG,
                               highlightthickness=0)
        self.trace.grid(row=1, column=0, columnspan=7, sticky="ew", pady=(8, 0))
        self.trace.bind("<Configure>", lambda _e: self._redraw_trace())
        self.samples: deque[int] = deque(maxlen=TRACE_POINTS)

        self._controls += [adc_rate_entry, adc_rate_btn, adc_stop_btn, adc_once_btn]

        temp = ttk.LabelFrame(self, text="Temperature", padding=8)
        temp.grid(row=6, column=0, sticky="ew", pady=(10, 0))
        temp.columnconfigure(2, weight=1)

        self.temp_label = ttk.Label(temp, text="--- °C", style="Readout.TLabel")
        self.temp_label.grid(row=0, column=0, sticky="w")

        ttk.Label(temp, text="Every (s)", style="Muted.TLabel").grid(
            row=0, column=1, sticky="e", padx=(16, 0)
        )
        self.temp_rate_var = tk.StringVar(value="1")
        self._time_fields["temprate"] = (self.temp_rate_var, MS_PER_SECOND)
        temp_rate_entry = ttk.Entry(temp, textvariable=self.temp_rate_var, width=8)
        temp_rate_entry.grid(row=0, column=2, sticky="w", padx=6)
        temp_rate_btn = ttk.Button(
            temp, text="Set",
            command=lambda: self._on_time_field("temprate", self.temp_rate_var,
                                                MS_PER_SECOND),
        )
        temp_rate_btn.grid(row=0, column=3)
        temp_stop_btn = ttk.Button(temp, text="Stop", style="Stop.TButton",
                                   command=lambda: self._send("temprate 0"))
        temp_stop_btn.grid(row=0, column=4, padx=(6, 0))
        temp_once_btn = ttk.Button(temp, text="Read once",
                                   command=lambda: self._send("temp"))
        temp_once_btn.grid(row=0, column=5, padx=(6, 0))

        self._controls += [temp_rate_entry, temp_rate_btn, temp_stop_btn,
                           temp_once_btn]

        self.status_label = ttk.Label(self, text="No status yet", padding=(0, 8),
                                      style="Muted.TLabel")
        self.status_label.grid(row=7, column=0, sticky="w")

        raw = ttk.Frame(self)
        raw.grid(row=8, column=0, sticky="ew")
        raw.columnconfigure(0, weight=1)
        self.raw_var = tk.StringVar()
        entry = ttk.Entry(raw, textvariable=self.raw_var)
        entry.grid(row=0, column=0, sticky="ew")
        entry.bind("<Return>", lambda _e: self._on_raw())
        raw_btn = ttk.Button(raw, text="Send", command=self._on_raw)
        raw_btn.grid(row=0, column=1, padx=(6, 0))

        self._controls += [entry, raw_btn]

        self.log = scrolledtext.ScrolledText(
            self, height=10, state="disabled", background=TRACE_BG,
            foreground=MUTED, insertbackground=ACCENT, borderwidth=0,
            font=("Consolas", 9), padx=6, pady=4,
        )
        self.log.grid(row=9, column=0, sticky="nsew", pady=(10, 0))
        self.rowconfigure(9, weight=1)

        self.log.tag_config("sent", foreground=ACCENT)
        self.log.tag_config("device", foreground=OK)
        self.log.tag_config("error", foreground=ERR)
        self.log.tag_config("status", foreground=MUTED)
        self.log.tag_config("info", foreground=WARN)

    # --------------------------------------------------------------- actions

    def _send(self, command: str):
        self.ble.submit(self.ble.send(command))

    def _on_scan(self):
        self.ble.submit(self.ble.scan())

    def _on_connect(self):
        if self.connected:
            self.ble.submit(self.ble.disconnect())
            return
        index = self.device_box.current()
        if index < 0 or index >= len(self.devices):
            self._log("Pick a device first (Scan, then choose from the list)")
            return
        self.ble.submit(self.ble.connect(self.devices[index][1]))

    def _on_duty_move(self, side: str):
        """Track one duty slider. The wavelengths are independent, so this
        only refreshes its own readout.
        """
        self.duty_label[side].config(text=f"{self.duty_var[side].get()} %")

    def _on_duty_release(self, side: str):
        self._send(f"duty{side} {self.duty_var[side].get()}")

    def _on_period(self, side: str):
        text = self.period_box[side].get().strip()
        for name, ns in PERIOD_PRESETS:
            if text == name:
                self._send(f"period{side} {ns}")
                return
        # Allow a raw nanosecond value typed into the combobox.
        try:
            self._send(f"period{side} {int(text)}")
        except ValueError:
            self._log(f"Not a period: {text!r} (pick a preset or type nanoseconds)")

    def _on_time_field(self, command: str, var: tk.StringVar, scale: int):
        """Send a timing entry, converting its display units to milliseconds.

        Fractional values are allowed, so 0.5 min or 2.5 s work as expected.
        """
        try:
            milliseconds = round(float(var.get()) * scale)
        except ValueError:
            self._log(f"{command}: not a number: {var.get()!r}")
            return

        self._send(f"{command} {milliseconds}")

    def _on_group(self):
        self._send(f"group {self.group_var.get()}")

    def _on_adc_rate(self):
        self._on_time_field("adcrate", self.adc_rate_var, MS_PER_SECOND)

    def _on_raw(self):
        command = self.raw_var.get().strip()
        if command:
            self._send(command)
            self.raw_var.set("")

    # ---------------------------------------------------------------- events

    def _drain_events(self):
        try:
            while True:
                kind, payload = self.events.get_nowait()
                self._handle_event(kind, payload)
        except queue.Empty:
            pass
        self.after(100, self._drain_events)

    def _handle_event(self, kind, payload):
        if kind == "log":
            self._log(payload, "info")
        elif kind == "sent":
            self._log(f"→  {payload}", "sent")
        elif kind == "line":
            # Device lines are "status ...", "adc ...", "err ..." or "log ...".
            if payload.startswith("status "):
                self._log(f"←  {payload}", "status")
                self._apply_status(payload)
            elif payload.startswith("adc "):
                self._apply_adc(payload)
            elif payload.startswith("temp "):
                self._apply_temp(payload)
            elif payload.startswith("tick "):
                self._apply_tick(payload)
            elif payload.startswith("log "):
                self._log(f"←  {payload[4:]}", "device")
            elif payload.startswith("err "):
                self._log(f"←  {payload[4:]} rejected", "error")
            else:
                self._log(f"←  {payload}", "status")
        elif kind == "devices":
            self.devices = payload
            self.device_box["values"] = [f"{name}  [{addr}]" for name, addr in payload]
            if payload:
                self.device_box.current(0)
        elif kind == "connected":
            self.connected = True
            self.conn_label.config(text=f"●  Connected to {payload}", foreground=OK)
            self.connect_btn.config(text="Disconnect", style="Stop.TButton")
            self._set_controls_enabled(True)
        elif kind == "disconnected":
            self.connected = False
            self.conn_label.config(text="●  Disconnected", foreground=ERR)
            self.connect_btn.config(text="Connect", style="Accent.TButton")
            self._set_controls_enabled(False)
            self.status_label.config(text="No status yet")
            self._set_session_label(False)
            self.adc_label.config(text="--- mV")
            self.adc_raw_label.config(text="raw ---")
            self.temp_label.config(text="--- °C")

    @staticmethod
    def _parse_fields(line: str) -> dict[str, str]:
        fields = {}
        for token in line.split()[1:]:
            key, _, value = token.partition("=")
            fields[key] = value
        return fields

    def _apply_adc(self, line: str):
        """Handle an "adc raw=<counts> mv=<millivolts>" sample."""
        fields = self._parse_fields(line)
        try:
            millivolts = int(fields["mv"])
            raw = int(fields["raw"])
        except (KeyError, ValueError):
            self._log(f"< {line}")
            return

        self.adc_label.config(text=f"{millivolts} mV")
        self.adc_raw_label.config(text=f"raw {raw}")
        self.samples.append(millivolts)
        self._redraw_trace()

    def _set_session_label(self, active: bool, left_seconds: int = 0):
        if active:
            self.session_label.config(
                text=f"session {left_seconds // 60}:{left_seconds % 60:02d} left",
                foreground=OK,
            )
        else:
            self.session_label.config(text="idle", foreground=MUTED)

    def _apply_tick(self, line: str):
        """Handle a "tick left=<seconds>" countdown push.

        Deliberately not logged: it arrives once a second and would bury
        everything else in the log pane.
        """
        fields = self._parse_fields(line)
        try:
            self._set_session_label(True, int(fields["left"]))
        except (KeyError, ValueError):
            pass

    def _apply_temp(self, line: str):
        """Handle a "temp mc=<millicelsius>" sample."""
        fields = self._parse_fields(line)
        try:
            millicelsius = int(fields["mc"])
        except (KeyError, ValueError):
            self._log(f"< {line}")
            return

        self.temp_label.config(text=f"{millicelsius / 1000:.2f} °C")

    def _redraw_trace(self):
        """Scrolling millivolt trace, fixed to the 0 .. 3600 mV input range."""
        canvas = self.trace
        canvas.delete("all")
        width = canvas.winfo_width()
        height = canvas.winfo_height()
        if width <= 1 or height <= 1:
            return

        # Quarter-scale gridlines, with the midpoint picked out.
        for fraction in (0.25, 0.5, 0.75):
            y = height * (1.0 - fraction)
            canvas.create_line(0, y, width, y,
                               fill=GRID if fraction == 0.5 else PANEL)
        canvas.create_text(4, 2, anchor="nw", fill=MUTED,
                           font=("Consolas", 7), text=f"{ADC_FULL_SCALE_MV} mV")
        canvas.create_text(4, height - 2, anchor="sw", fill=MUTED,
                           font=("Consolas", 7), text="0")

        if len(self.samples) < 2:
            return

        step = width / (TRACE_POINTS - 1)
        points = []
        # Right-align so the newest sample sits at the right edge.
        first = TRACE_POINTS - len(self.samples)
        for index, millivolts in enumerate(self.samples):
            fraction = min(max(millivolts / ADC_FULL_SCALE_MV, 0.0), 1.0)
            points.append((first + index) * step)
            points.append(height - fraction * height)

        # Shaded area under the curve, then the curve itself.
        area = [points[0], height] + points + [points[-2], height]
        canvas.create_polygon(*area, fill=TRACE_FILL, outline="")
        canvas.create_line(*points, fill=ACCENT, width=2, smooth=True)

        # Marker on the newest sample, tinted by how hot the reading is.
        x, y = points[-2], points[-1]
        level = self.samples[-1] / ADC_FULL_SCALE_MV
        color = ERR if level > 0.9 else WARN if level > 0.7 else OK
        canvas.create_oval(x - 3, y - 3, x + 3, y + 3, fill=color, outline=BG)

    def _apply_status(self, line: str):
        """Reflect device state in the widgets without re-sending commands."""
        fields = self._parse_fields(line)

        try:
            # d860/d960 are the per-wavelength duty cycles, p860/p960 the
            # per-wavelength periods.
            for side in (SIDE_860, SIDE_960):
                key = f"d{side}"
                if key in fields:
                    self.duty_var[side].set(int(fields[key]))
                    self.duty_label[side].config(text=f"{fields[key]} %")
            # The device reports milliseconds; each entry shows its own unit.
            for key, (var, scale) in self._time_fields.items():
                if key in fields:
                    var.set(ms_to_units(fields[key], scale))
            if "group" in fields:
                # Radiobutton command fires on click only, so this is safe.
                self.group_var.set(int(fields["group"]))
        except ValueError:
            pass

        cycling = fields.get("cycle") == "1"
        group = fields.get("group", "?")
        pair = (group_text(int(group))
                if group.isdigit() and int(group) <= GROUP_COUNT else "?")

        # The device only advertises during a session, so "idle" here means
        # the session ended while we were still connected.
        self._set_session_label(fields.get("session") == "1",
                                int(fields.get("left", "0") or 0))
        self.status_label.config(
            text=(
                f"ir860nm: {fields.get('p860', '?')} ns @ {fields.get('d860', '?')} %   "
                f"ir960nm: {fields.get('p960', '?')} ns @ {fields.get('d960', '?')} %   "
                f"dwell {ms_to_units(fields.get('dwell', '?'), MS_PER_SECOND)} s   "
                f"{'cycling' if cycling else 'held'}   "
                f"{pair}"
            )
        )

    def _set_controls_enabled(self, enabled: bool):
        state = "normal" if enabled else "disabled"
        for widget in self._controls:
            try:
                widget.config(state=state)
            except tk.TclError:
                pass

    def _log(self, text: str, tag: str = "info"):
        self.log.config(state="normal")
        self.log.insert("end", text + "\n", tag)
        self.log.see("end")
        self.log.config(state="disabled")


def main():
    root = tk.Tk()
    root.title("GlucoPatch PWM control")
    # Deliberately shorter than the full content: the panel stack scrolls, so
    # this only needs to fit comfortably on a laptop screen.
    root.geometry("640x780")
    App(root)
    root.mainloop()


if __name__ == "__main__":
    main()
