#!/usr/bin/env python3
"""Session monitor for the GlucoPatch, over BLE.

A deliberately small read-only view: time remaining in the session, the
receiver value and the temperature. The only two things it can change are the
session length and the pair dwell.

There is nothing to click to connect: the window scans continuously and
attaches to "GlucoPatch PWM" as soon as it appears, which is when a session
starts. It goes back to scanning when the session ends and the device stops
advertising.

For emitter-level control - per-wavelength duty and period, pair selection,
sampling rates, raw commands - use pwm_gui.py instead.

Self-contained: requires only bleak (pip install bleak) and tkinter.

Usage: python monitor_gui.py
"""

import asyncio
import queue
import threading
import tkinter as tk
from collections import deque
from tkinter import ttk

from bleak import BleakClient, BleakScanner

NUS_RX_CHAR = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"  # host -> device (write)
NUS_TX_CHAR = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"  # device -> host (notify)

# Auto-connect target. Matched case-insensitively as a substring of the
# advertised name, so it tolerates the " PWM" suffix and any capitalisation
# of CONFIG_BT_DEVICE_NAME="GlucoPatch PWM".
TARGET_NAME = "glucopatch"

# How long each scan pass waits for a match before starting another.
SCAN_TIMEOUT_S = 5.0
# Pause between an unsuccessful pass and the next, to keep the radio and CPU
# from being pegged at 100% duty on scanning.
SCAN_GAP_S = 1.0
# Pause after a failed connect attempt, so a flapping device does not spin.
RETRY_GAP_S = 2.0


def is_target(device, advertisement) -> bool:
    """True if an advertisement looks like our device."""
    name = device.name or getattr(advertisement, "local_name", "") or ""

    return TARGET_NAME in name.lower()

# Receiver full scale: the analog input measured against the VDD/4 reference
# at 1/4 gain, so 0 .. VDD. Keep in sync with the channel in the board overlay.
ADC_FULL_SCALE_MV = 3300
TRACE_POINTS = 180

# The device speaks milliseconds; these fields are shown in larger units.
MS_PER_SECOND = 1000
MS_PER_MINUTE = 60000

# Palette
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


def ms_to_units(milliseconds: str, scale: int) -> str:
    """Format a device millisecond value in display units, e.g. 300000 -> 5."""
    try:
        return f"{int(milliseconds) / scale:g}"
    except ValueError:
        return milliseconds


def parse_fields(line: str) -> dict[str, str]:
    """Split a "<kind> key=value ..." line into its key/value pairs."""
    fields = {}
    for token in line.split()[1:]:
        key, _, value = token.partition("=")
        fields[key] = value
    return fields


class BleWorker:
    """Owns an asyncio loop on a background thread and the BLE connection.

    GUI-bound updates are pushed onto an event queue as (kind, payload) pairs
    rather than touching tkinter from the asyncio thread.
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

    def _is_connected(self) -> bool:
        return self._client is not None and self._client.is_connected

    async def auto_connect_loop(self):
        """Scan forever, connecting whenever the device shows up.

        The device only advertises while a session is running, so most passes
        will find nothing; that is the normal idle state, not an error.
        """
        while True:
            if self._is_connected():
                await asyncio.sleep(SCAN_GAP_S)
                continue

            try:
                device = await BleakScanner.find_device_by_filter(
                    is_target, timeout=SCAN_TIMEOUT_S
                )
            except Exception as exc:
                # A missing or busy adapter must not kill the loop.
                self._emit("error", f"Scan failed: {exc}")
                await asyncio.sleep(RETRY_GAP_S)
                continue

            if device is None:
                await asyncio.sleep(SCAN_GAP_S)
                continue

            if not await self._connect(device):
                await asyncio.sleep(RETRY_GAP_S)

    async def _connect(self, device) -> bool:
        self._emit("connecting", device.name or device.address)
        try:
            client = BleakClient(device, disconnected_callback=self._on_disconnect)
            await client.connect()
            await client.start_notify(NUS_TX_CHAR, self._on_notify)
        except Exception as exc:
            self._emit("error", f"Connect failed: {exc}")
            self._emit("disconnected")
            return False

        self._client = client
        self._emit("connected", device.name or device.address)
        await self.send("status")

        return True

    async def send(self, command: str):
        client = self._client
        if client is None or not client.is_connected:
            self._emit("error", "Not connected")
            return
        try:
            await client.write_gatt_char(
                NUS_RX_CHAR, (command + "\n").encode("ascii"), response=False
            )
        except Exception as exc:
            self._emit("error", f"Write failed: {exc}")


class Monitor(ttk.Frame):
    def __init__(self, master: tk.Tk):
        super().__init__(master, padding=12)
        self.grid(sticky="nsew")
        master.columnconfigure(0, weight=1)
        master.rowconfigure(0, weight=1)

        self.events: queue.Queue = queue.Queue()
        self.ble = BleWorker(self.events)
        self.connected = False
        self.samples: deque[int] = deque(maxlen=TRACE_POINTS)
        self._search_dots = 0

        self._apply_theme()
        self._build()
        self._set_controls_enabled(False)
        self.after(100, self._drain_events)
        self._animate_search()

        # Scan and connect without any user action, and keep doing so after
        # the device drops off at the end of a session.
        self.ble.submit(self.ble.auto_connect_loop())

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

        # Three readout sizes: the countdown dominates, then the sensors.
        style.configure("Clock.TLabel", background=BG, foreground=OK,
                        font=("TkDefaultFont", 34, "bold"))
        style.configure("Readout.TLabel", background=BG, foreground=ACCENT,
                        font=("TkDefaultFont", 20, "bold"))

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

        style.configure("TEntry", fieldbackground=FIELD, foreground=FG,
                        insertcolor=ACCENT, padding=4)
        style.map("TEntry", foreground=[("disabled", GRID)])

        style.configure("TCombobox", fieldbackground=FIELD, background=FIELD,
                        foreground=FG, arrowcolor=ACCENT, padding=4)
        style.map("TCombobox",
                  fieldbackground=[("readonly", FIELD), ("disabled", PANEL)],
                  foreground=[("disabled", GRID)],
                  arrowcolor=[("disabled", GRID)])

        root.option_add("*TCombobox*Listbox.background", FIELD)
        root.option_add("*TCombobox*Listbox.foreground", FG)
        root.option_add("*TCombobox*Listbox.selectBackground", ACCENT)
        root.option_add("*TCombobox*Listbox.selectForeground", BG)

    # ---------------------------------------------------------------- layout

    def _build(self):
        self.columnconfigure(0, weight=1)
        # Widgets that only make sense while a device is connected.
        self._controls: list[tk.Widget] = []

        # -- connection ---------------------------------------------------
        # No controls: the worker scans continuously and connects on its own,
        # so this panel only reports what it is doing.
        conn = ttk.LabelFrame(self, text="Device", padding=8)
        conn.grid(row=0, column=0, sticky="ew")
        conn.columnconfigure(0, weight=1)

        self.conn_label = ttk.Label(conn, text="●  Searching", foreground=MUTED)
        self.conn_label.grid(row=0, column=0, sticky="w")

        # -- session ------------------------------------------------------
        session = ttk.LabelFrame(self, text="Session", padding=8)
        session.grid(row=1, column=0, sticky="ew", pady=(10, 0))
        session.columnconfigure(2, weight=1)

        self.clock_label = ttk.Label(session, text="--:--", style="Clock.TLabel")
        self.clock_label.grid(row=0, column=0, sticky="w")
        self.clock_note = ttk.Label(session, text="time left", style="Muted.TLabel")
        self.clock_note.grid(row=0, column=1, sticky="sw", padx=(8, 0), pady=(0, 8))

        # Status key -> (entry variable, milliseconds per display unit).
        self.length_var = tk.StringVar(value="5")
        self.dwell_var = tk.StringVar(value="5")
        self._time_fields = {
            "length": (self.length_var, MS_PER_MINUTE),
            "dwell": (self.dwell_var, MS_PER_SECOND),
        }

        edit = ttk.Frame(session)
        edit.grid(row=1, column=0, columnspan=3, sticky="ew", pady=(4, 0))
        edit.columnconfigure(1, weight=1)

        for row, (text, var, command, scale) in enumerate((
            ("Session length (min)", self.length_var, "length", MS_PER_MINUTE),
            ("Pair dwell (s)", self.dwell_var, "dwell", MS_PER_SECOND),
        )):
            pad = (0 if row == 0 else 6, 0)
            ttk.Label(edit, text=text).grid(row=row, column=0, sticky="w", pady=pad)
            entry = ttk.Entry(edit, textvariable=var, width=10)
            entry.grid(row=row, column=1, sticky="ew", padx=8, pady=pad)
            btn = ttk.Button(
                edit, text="Set",
                command=lambda v=var, c=command, s=scale: self._on_time_field(c, v, s),
            )
            btn.grid(row=row, column=2, pady=pad)
            entry.bind(
                "<Return>",
                lambda _e, v=var, c=command, s=scale: self._on_time_field(c, v, s),
            )
            self._controls += [entry, btn]

        # -- receiver -----------------------------------------------------
        receiver = ttk.LabelFrame(self, text="Receiver Value", padding=8)
        receiver.grid(row=2, column=0, sticky="ew", pady=(10, 0))
        receiver.columnconfigure(0, weight=1)

        self.adc_label = ttk.Label(receiver, text="--- mV", style="Readout.TLabel")
        self.adc_label.grid(row=0, column=0, sticky="w")

        self.trace = tk.Canvas(receiver, height=90, background=TRACE_BG,
                               highlightthickness=0)
        self.trace.grid(row=1, column=0, sticky="ew", pady=(8, 0))
        self.trace.bind("<Configure>", lambda _e: self._redraw_trace())

        # -- temperature --------------------------------------------------
        temp = ttk.LabelFrame(self, text="Temperature", padding=8)
        temp.grid(row=3, column=0, sticky="ew", pady=(10, 0))

        self.temp_label = ttk.Label(temp, text="--- °C", style="Readout.TLabel")
        self.temp_label.grid(row=0, column=0, sticky="w")

        # -- message line -------------------------------------------------
        # Client-side feedback only: scan progress, connection failures and
        # invalid input. Device log lines are never shown here.
        self.note_label = ttk.Label(self, text="", style="Muted.TLabel",
                                    padding=(0, 10))
        self.note_label.grid(row=4, column=0, sticky="w")

    # --------------------------------------------------------------- actions

    def _send(self, command: str):
        self.ble.submit(self.ble.send(command))

    def _animate_search(self):
        """Cycle the dots after "Searching" so the window looks alive while
        the worker is between scan passes.
        """
        if not self.connected:
            self._search_dots = (self._search_dots + 1) % 4
            self.conn_label.config(
                text="●  Searching" + "." * self._search_dots, foreground=MUTED
            )

        self.after(500, self._animate_search)

    def _on_time_field(self, command: str, var: tk.StringVar, scale: int):
        """Send a timing entry, converting its display units to milliseconds.

        Fractional values are allowed, so 0.5 min works as expected.
        """
        try:
            milliseconds = round(float(var.get()) * scale)
        except ValueError:
            self._note(f"{command}: not a number: {var.get()!r}", ERR)
            return

        self._send(f"{command} {milliseconds}")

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
        if kind == "note":
            self._note(payload, MUTED)
        elif kind == "error":
            self._note(payload, ERR)
        elif kind == "line":
            self._handle_line(payload)
        elif kind == "connecting":
            self.conn_label.config(text=f"●  Connecting to {payload}",
                                   foreground=WARN)
        elif kind == "connected":
            self.connected = True
            self.conn_label.config(text=f"●  Connected  {payload}", foreground=OK)
            self._set_controls_enabled(True)
            self._note("")
        elif kind == "disconnected":
            self.connected = False
            self._set_controls_enabled(False)
            self._reset_readouts()
            # The search animation takes the label back over from here.

    def _handle_line(self, line: str):
        """Device lines are status/tick/adc/temp/log/err.

        Only the readouts this window shows are acted on. Device "log" lines
        are dropped on purpose - this is a monitor, not a console; use
        pwm_gui.py to see them.
        """
        if line.startswith("tick "):
            fields = parse_fields(line)
            try:
                self._set_clock(int(fields["left"]), active=True)
            except (KeyError, ValueError):
                pass
        elif line.startswith("adc "):
            self._apply_adc(line)
        elif line.startswith("temp "):
            self._apply_temp(line)
        elif line.startswith("status "):
            self._apply_status(line)
        elif line.startswith("err "):
            # A rejected command is actionable, so it is still surfaced.
            self._note(f"Device rejected: {line[4:]}", ERR)

    def _apply_status(self, line: str):
        """Pull only the two editable fields and the countdown from status."""
        fields = parse_fields(line)

        for key, (var, scale) in self._time_fields.items():
            if key in fields:
                var.set(ms_to_units(fields[key], scale))

        active = fields.get("session") == "1"
        try:
            left = int(fields.get("left", "0") or 0)
        except ValueError:
            left = 0
        self._set_clock(left, active)

    def _apply_adc(self, line: str):
        """Handle an "adc raw=<counts> mv=<millivolts>" sample.

        The raw counts are ignored: only the converted millivolts are shown.
        """
        fields = parse_fields(line)
        try:
            millivolts = int(fields["mv"])
        except (KeyError, ValueError):
            return

        self.adc_label.config(text=f"{millivolts} mV")
        self.samples.append(millivolts)
        self._redraw_trace()

    def _apply_temp(self, line: str):
        fields = parse_fields(line)
        try:
            millicelsius = int(fields["mc"])
        except (KeyError, ValueError):
            return

        self.temp_label.config(text=f"{millicelsius / 1000:.2f} °C")

    def _set_clock(self, left_seconds: int, active: bool):
        if active:
            self.clock_label.config(
                text=f"{left_seconds // 60}:{left_seconds % 60:02d}", foreground=OK
            )
            self.clock_note.config(text="time left")
        else:
            self.clock_label.config(text="--:--", foreground=MUTED)
            self.clock_note.config(text="idle")

    def _reset_readouts(self):
        self._set_clock(0, active=False)
        self.adc_label.config(text="--- mV")
        self.temp_label.config(text="--- °C")
        self.samples.clear()
        self._redraw_trace()

    def _redraw_trace(self):
        """Scrolling millivolt trace, fixed to the 0 .. full-scale range."""
        canvas = self.trace
        canvas.delete("all")
        width = canvas.winfo_width()
        height = canvas.winfo_height()
        if width <= 1 or height <= 1:
            return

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

        area = [points[0], height] + points + [points[-2], height]
        canvas.create_polygon(*area, fill=TRACE_FILL, outline="")
        canvas.create_line(*points, fill=ACCENT, width=2, smooth=True)

        x, y = points[-2], points[-1]
        level = self.samples[-1] / ADC_FULL_SCALE_MV
        color = ERR if level > 0.9 else WARN if level > 0.7 else OK
        canvas.create_oval(x - 3, y - 3, x + 3, y + 3, fill=color, outline=BG)

    def _set_controls_enabled(self, enabled: bool):
        state = "normal" if enabled else "disabled"
        for widget in self._controls:
            try:
                widget.config(state=state)
            except tk.TclError:
                pass

    def _note(self, text: str, color: str = MUTED):
        self.note_label.config(text=text, foreground=color)


def main():
    root = tk.Tk()
    root.title("GlucoPatch monitor")
    # Tall enough for the whole stack without scrolling; the content needs
    # about 565 px, so this leaves a little margin for larger system fonts.
    root.geometry("480x620")
    root.minsize(420, 600)
    Monitor(root)
    root.mainloop()


if __name__ == "__main__":
    main()
