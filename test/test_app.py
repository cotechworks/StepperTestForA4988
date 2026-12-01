"""StepperTest USB serial GUI.

準備: python -m pip install pyserial
起動: python test/test_app.py
PlatformIOのシリアルモニターは閉じてから接続してください。
"""

import math
import tkinter as tk
from tkinter import messagebox, ttk
from tkinter.scrolledtext import ScrolledText

try:
    import serial
    from serial.tools import list_ports
except ImportError:
    serial = None


PROMPTS = {
    "mode (1=speed, 2=position)": "mode",
    "MOTOR_STEPS (1..32767)": "steps",
    "MICROSTEPS (1,2,4,8,16)": "microsteps",
    "speed RPM (0.1..300)": "speed",
    "angle degrees (-360000..360000, relative)": "angle",
}


def validate_settings(values):
    """Return protocol values after checking the firmware's limits."""
    mode = values["mode"]
    steps = int(values["steps"])
    microsteps = int(values["microsteps"])
    speed = float(values["speed"])
    angle = float(values["angle"]) if mode == "2" else 360.0
    if mode not in ("1", "2"):
        raise ValueError("運転モードを選択してください。")
    if not 1 <= steps <= 32767:
        raise ValueError("MOTOR_STEPSは1～32767の整数です。")
    if microsteps not in (1, 2, 4, 8, 16):
        raise ValueError("MICROSTEPSは1, 2, 4, 8, 16から選択してください。")
    if not math.isfinite(speed) or not 0.1 <= speed <= 300:
        raise ValueError("速度は0.1～300 RPMです。")
    if not math.isfinite(angle) or not -360000 <= angle <= 360000:
        raise ValueError("相対角度は-360000～360000度です。")
    if 60000000 / steps / microsteps / speed < 4:
        raise ValueError("STEP周期が4 µs未満です。速度・ステップ数を下げてください。")
    return {"mode": mode, "steps": str(steps), "microsteps": str(microsteps),
            "speed": str(speed), "angle": str(angle)}


class StepperApp:
    def __init__(self, root):
        self.root = root
        self.port = None
        self.device_state = "unknown"
        self.buffer = bytearray()
        self.prompt = None
        self.pending = None
        root.title("StepperTest シリアル操作")
        root.geometry("860x680")
        root.minsize(700, 580)
        root.protocol("WM_DELETE_WINDOW", self.close)

        connection = ttk.Frame(root, padding=10)
        connection.pack(fill="x")
        ttk.Label(connection, text="ポート").pack(side="left")
        self.port_name = tk.StringVar()
        self.ports = ttk.Combobox(connection, textvariable=self.port_name, width=24)
        self.ports.pack(side="left", padx=6)
        ttk.Button(connection, text="更新", command=self.refresh_ports).pack(side="left")
        self.connect_button = ttk.Button(connection, text="接続", command=self.toggle_connection)
        self.connect_button.pack(side="left", padx=6)
        ttk.Label(connection, text="115200 baud / 8N1").pack(side="left")
        self.status = tk.StringVar(value="未接続")
        ttk.Label(root, textvariable=self.status, padding=(10, 0)).pack(anchor="w")

        settings = ttk.LabelFrame(root, text="運転設定", padding=10)
        settings.pack(fill="x", padx=10, pady=10)
        self.values = {key: tk.StringVar(value=value) for key, value in
                       {"mode": "1", "steps": "400", "microsteps": "8",
                        "speed": "60", "angle": "360"}.items()}
        modes = ttk.Frame(settings)
        modes.grid(row=0, column=1, sticky="w")
        ttk.Label(settings, text="モード").grid(row=0, column=0, sticky="w")
        for text, value in (("速度運転（連続）", "1"), ("位置運転（相対角度）", "2")):
            ttk.Radiobutton(modes, text=text, variable=self.values["mode"], value=value).pack(side="left")
        for row, (key, label) in enumerate((("steps", "1回転のステップ数"),
                                          ("microsteps", "マイクロステップ"),
                                          ("speed", "速度 [RPM]"),
                                          ("angle", "相対角度 [度]（位置運転のみ）")), 1):
            ttk.Label(settings, text=label).grid(row=row, column=0, sticky="w", pady=3)
            if key == "microsteps":
                widget = ttk.Combobox(settings, textvariable=self.values[key],
                                      values=(1, 2, 4, 8, 16), state="readonly", width=18)
            else:
                widget = ttk.Entry(settings, textvariable=self.values[key], width=21)
            widget.grid(row=row, column=1, sticky="w", padx=8)
        actions = ttk.Frame(settings)
        actions.grid(row=5, column=0, columnspan=2, sticky="w", pady=(8, 0))
        ttk.Button(actions, text="設定を送信して運転開始", command=self.start).pack(side="left")
        ttk.Button(actions, text="停止・再設定 (config)", command=self.stop).pack(side="left", padx=8)
        ttk.Label(root, text="停止は現在の回転／移動の終了後に反映されます。切断してもモーターは停止しません。",
                  padding=(10, 0)).pack(anchor="w")

        self.log = ScrolledText(root, wrap="word", height=14, state="disabled")
        self.log.pack(fill="both", expand=True, padx=10, pady=8)
        manual = ttk.Frame(root, padding=(10, 0, 10, 10))
        manual.pack(fill="x")
        ttk.Label(manual, text="手動送信").pack(side="left")
        self.command = tk.StringVar()
        entry = ttk.Entry(manual, textvariable=self.command)
        entry.pack(side="left", fill="x", expand=True, padx=6)
        entry.bind("<Return>", lambda event: self.manual_send())
        ttk.Button(manual, text="送信", command=self.manual_send).pack(side="left")
        ttk.Button(manual, text="ログ消去", command=self.clear_log).pack(side="left", padx=(6, 0))
        self.refresh_ports()
        root.after(50, self.poll)

    def refresh_ports(self):
        names = [port.device for port in list_ports.comports()] if serial else []
        self.ports["values"] = names
        if not self.port_name.get() and names:
            self.port_name.set(names[0])

    def append_log(self, text):
        self.log.configure(state="normal")
        self.log.insert("end", text)
        if int(self.log.index("end-1c").split(".")[0]) > 3000:
            self.log.delete("1.0", "501.0")
        self.log.see("end")
        self.log.configure(state="disabled")

    def clear_log(self):
        self.log.configure(state="normal")
        self.log.delete("1.0", "end")
        self.log.configure(state="disabled")

    def disconnect(self):
        if self.port:
            try:
                self.port.close()
            except OSError as error:
                self.append_log(f"\n????????: {error}\n")
        self.port = None
        self.device_state = "unknown"
        self.pending = None
        self.prompt = None
        self.buffer.clear()
        self.connect_button.configure(text="接続")
        self.status.set("未接続（モーターの停止状態は保証されません）")

    def toggle_connection(self):
        if self.port:
            self.disconnect()
            return
        if serial is None:
            messagebox.showerror("依存ライブラリ", "python -m pip install pyserial を実行してください。")
            return
        try:
            self.port = serial.Serial(self.port_name.get().strip(), 115200,
                                      timeout=0, write_timeout=0.5)
        except (serial.SerialException, OSError, ValueError) as error:
            messagebox.showerror("接続エラー", str(error))
            return
        self.connect_button.configure(text="切断")
        self.status.set("接続済み：受信待ち")
        self.append_log("\n--- 接続 ---\n")

    def send(self, value):
        if not self.port:
            messagebox.showerror("未接続", "シリアルポートに接続してください。")
            return False
        try:
            self.port.write((value + "\n").encode("ascii"))
        except (OSError, serial.SerialException, UnicodeError) as error:
            self.append_log(f"\n通信エラー: {error}\n")
            self.disconnect()
            return False
        self.prompt = None
        self.append_log(f"> {value or '(Enter)'}\n")
        return True

    def start(self):
        if not self.port:
            messagebox.showerror("未接続", "シリアルポートに接続してください。")
            return
        if self.pending is not None:
            return
        try:
            self.pending = validate_settings({key: value.get().strip() for key, value in self.values.items()})
        except ValueError as error:
            self.pending = None
            messagebox.showerror("設定エラー", str(error))
            return
        self.status.set("設定送信中：装置の応答待ち")
        if self.prompt:
            self.send(self.pending[self.prompt])
        elif self.device_state in ("running", "idle"):
            self.device_state = "waiting"
            self.send("config")
        else:
            self.status.set("???????????????????????????????")

    def stop(self):
        self.pending = None
        if self.prompt:
            self.status.set("設定入力待ち（運転開始前）")
        elif self.send("config"):
            self.status.set("停止・再設定要求を送信：現在の移動終了を待機")

    def manual_send(self):
        value = self.command.get()
        if "\r" in value or "\n" in value or len(value) > 63:
            messagebox.showerror("入力エラー", "63文字以内の1行を入力してください。")
            return
        self.pending = None
        if self.send(value):
            self.command.set("")

    def process_line(self, line):
        for prefix, key in PROMPTS.items():
            if line.startswith(prefix):
                self.device_state = "configuring"
                self.prompt = key
                self.status.set(f"設定入力待ち：{key}")
                if self.pending is not None:
                    self.send(self.pending[key])
                return
        if line.startswith(("Send config to configure the next move.",
                            "Motor stopped. Send config",
                            'Send "config" to stop and configure.')):
            self.device_state = "idle"
            if self.pending is not None:
                self.device_state = "waiting"
                self.send("config")
        elif line.startswith("Running:"):
            self.device_state = "running"
            self.pending = None
            self.prompt = None
            self.status.set(line)
        elif line.startswith("Move complete."):
            self.device_state = "idle"
            self.status.set("移動完了（モーター励磁解除）")
        elif line.startswith(("Invalid value.", "STEP period", "Waiting for motor.")):
            self.pending = None
            self.status.set("装置の応答を確認し、必要に応じて再送信してください")

    def communication_error(self, error):
        self.append_log(f"\n?????: {error}\n")
        self.disconnect()
        self.status.set("????USB???COM?????????????????")
        self.append_log("USB?????????????????????????????????????\n")

    def poll(self):
        if self.port:
            try:
                self.buffer.extend(self.port.read(min(self.port.in_waiting, 8192)))
                while b"\n" in self.buffer:
                    raw, _, remainder = self.buffer.partition(b"\n")
                    self.buffer = bytearray(remainder)
                    line = raw.decode("utf-8", errors="replace").rstrip("\r")
                    self.append_log(line + "\n")
                    self.process_line(line)
                if len(self.buffer) > 8192:
                    self.append_log(self.buffer.decode("utf-8", errors="replace"))
                    self.buffer.clear()
            except (OSError, serial.SerialException) as error:
                self.append_log(f"\n通信エラー: {error}\n")
                self.disconnect()
        self.root.after(50, self.poll)

    def close(self):
        self.disconnect()
        self.root.destroy()


if __name__ == "__main__":
    window = tk.Tk()
    StepperApp(window)
    window.mainloop()
