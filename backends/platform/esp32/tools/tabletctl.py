#!/usr/bin/env python3
"""Host side of the tablet's development link (board v1.2, main/tablet_devlink.c).

The board's USB-C port is the ESP32-P4's high-speed USB OTG port: no USB Serial/JTAG, no UART.
The ScummVM firmware exposes two CDC-ACM ports there:
  interface 0 (usually /dev/ttyACM0): log console (ESP_LOG, ScummVM's log)
  interface 2 (usually /dev/ttyACM1): development link, line commands (see tablet_devlink.c)

  tabletctl.py log [--elf E]            follow the log, decode code addresses (addr2line)
  tabletctl.py cmd <command...>         send one command, print the answer
  tabletctl.py info | lcd | ping        shortcuts for cmd
  tabletctl.py shot [out.png] [--div N] screenshot of the panel, rotated to landscape
  tabletctl.py tap X Y [MS] | key NAME  input in landscape coordinates (1280x720) / ScummVM key
  tabletctl.py flash [app.bin]          self-flash the ScummVM slot (ota_0) and restart
  tabletctl.py romflash [app.bin]       restart into the ROM download mode (USB-OTG) and flash
                                        ota_0 with esptool (writes nothing else)
  tabletctl.py reboot

Only the ScummVM slot ota_0 (0x10000) is ever written: never the bootloader, partition table,
otadata or the second firmware in ota_1.
"""
import argparse
import glob
import hashlib
import os
import re
import subprocess
import sys
import time

import serial

HERE = os.path.dirname(os.path.abspath(__file__))
ESP32_DIR = os.path.dirname(HERE)
BOARD = "p4_rgb1280_nv3052c_v1_2"
DEFAULT_BIN = os.path.join(ESP32_DIR, f"build_{BOARD}", "scummvm.bin")
DEFAULT_ELF = os.path.join(ESP32_DIR, f"build_{BOARD}", "scummvm.elf")
OTA0 = 0x10000
OTA0_SIZE = 13760 * 1024


def find_port(intf):
    """The tablet's CDC port of the given interface number (by-id link of the Espressif device)."""
    links = sorted(glob.glob(f"/dev/serial/by-id/usb-Espressif*-if{intf:02d}"))
    if links:
        return os.path.realpath(links[0])
    return None


def wait_port(intf, timeout):
    t = time.time() + timeout
    while time.time() < t:
        p = find_port(intf)
        if p and os.access(p, os.R_OK | os.W_OK):
            return p
        time.sleep(0.2)
    return None


class Link:
    def __init__(self, port=None, timeout=5):
        port = port or wait_port(2, timeout)
        if not port:
            sys.exit("development link (CDC interface 2) not found: is the new firmware running?")
        self.s = serial.Serial(port, 115200, timeout=0.2)
        self.s.dtr = True
        self.buf = b""
        self.s.reset_input_buffer()

    def send(self, line):
        self.s.write(line.encode() + b"\n")

    def read_line(self, timeout=5.0):
        t = time.time() + timeout
        while b"\n" not in self.buf:
            if time.time() > t:
                raise TimeoutError("no answer from the tablet")
            self.buf += self.s.read(max(1, self.s.in_waiting))     # not a fixed size: that waits for the timeout
        line, self.buf = self.buf.split(b"\n", 1)
        return line.decode(errors="replace").rstrip("\r")

    def read_exact(self, n, timeout=30.0):
        t = time.time() + timeout
        while len(self.buf) < n:
            if time.time() > t:
                raise TimeoutError(f"got {len(self.buf)} of {n} bytes")
            self.buf += self.s.read(max(1, min(n - len(self.buf), self.s.in_waiting)))
        data, self.buf = self.buf[:n], self.buf[n:]
        return data

    def answer(self, timeout=5.0):
        """Next @@ line (anything else on this port is ignored)."""
        while True:
            line = self.read_line(timeout)
            if line.startswith("@@"):
                return line

    def cmd(self, line, timeout=5.0):
        self.send(line)
        return self.answer(timeout)


def check(ans):
    if not ans.startswith("@@ok"):
        sys.exit(ans)
    return ans[4:].strip()


# ---- log -----------------------------------------------------------------------------------

def addr2line_tool():
    for p in sorted(glob.glob(os.path.expanduser("~/.espressif/tools/riscv32-esp-elf/*/riscv32-esp-elf/bin/riscv32-esp-elf-addr2line")), reverse=True):
        return p
    return "riscv32-esp-elf-addr2line"


ADDR_RE = re.compile(r"0x4[0-9a-fA-F]{7}")


def decode(elf, tool, addrs, cache):
    todo = [a for a in addrs if a not in cache]
    if todo:
        try:
            out = subprocess.run([tool, "-pfiaC", "-e", elf] + todo, capture_output=True, text=True, timeout=10).stdout
            for a, l in zip(todo, out.strip().split("\n")):
                cache[a] = l
        except Exception:
            for a in todo:
                cache[a] = None
    return [cache.get(a) for a in addrs]


def cmd_bt(args):
    ans = Link().cmd(f"bt {args.task} {args.words}")
    if not ans.startswith("@@ok"):
        sys.exit(ans)
    head, _, stack = ans[5:].partition(" stack:")
    print(head)
    regs = dict(kv.split("=") for kv in head.split()[1:] if "=" in kv)
    addrs = [regs.get("pc"), regs.get("ra")] + stack.split()
    addrs = [a for a in addrs if a]
    out = subprocess.run([addr2line_tool(), "-pfiaC", "-e", args.elf] + addrs, capture_output=True, text=True).stdout
    seen = 0
    for i, l in enumerate(out.strip().split("\n")):
        if "??" in l and not l.startswith(" "):
            continue
        tag = "pc " if i == 0 else "ra " if i == 1 else "   "
        print(tag + l)
        seen += 1
        if seen >= args.max:
            break


def cmd_log(args):
    tool = addr2line_tool()
    cache = {}
    while True:
        port = wait_port(0, 3600 * 24)
        try:
            s = serial.Serial(port, 115200, timeout=0.5)
            s.dtr = True
            print(f"--- {port} ---", file=sys.stderr, flush=True)
            buf = b""
            while True:
                d = s.read(4096)
                if not d:
                    continue
                buf += d
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    text = line.decode(errors="replace").rstrip("\r")
                    print(text, flush=True)
                    if args.elf and os.path.exists(args.elf):
                        addrs = ADDR_RE.findall(text)
                        if addrs:
                            for a, l in zip(addrs, decode(args.elf, tool, addrs, cache)):
                                if l and "??" not in l:
                                    print(f"    -> {l}", flush=True)
        except (serial.SerialException, OSError):
            print("--- disconnected ---", file=sys.stderr, flush=True)
            time.sleep(0.5)
        except KeyboardInterrupt:
            return


# ---- screenshot ----------------------------------------------------------------------------

def cmd_shot(args):
    from PIL import Image
    link = Link()
    link.send(f"shot {args.div}")
    ans = link.answer(10)
    if not ans.startswith("@@shot"):
        sys.exit(ans)
    _, w, h = ans.split()
    w, h = int(w), int(h)
    raw = link.read_exact(w * h * 2, 60)
    rgb = bytearray(w * h * 3)
    for i in range(w * h):
        v = raw[2 * i] | (raw[2 * i + 1] << 8)
        rgb[3 * i] = (v >> 8) & 0xF8
        rgb[3 * i + 1] = (v >> 3) & 0xFC
        rgb[3 * i + 2] = (v << 3) & 0xF8
    img = Image.frombytes("RGB", (w, h), bytes(rgb))
    # panel (portrait) -> landscape; CONFIG_TABLET_ROTATE_270 (default of board v1.2): ROTATE_90
    img = img.transpose(Image.Transpose.ROTATE_270 if args.rot90 else Image.Transpose.ROTATE_90)
    img.save(args.out)
    print(f"{args.out}: {img.size[0]}x{img.size[1]}")


# ---- flashing ------------------------------------------------------------------------------

def read_bin(path):
    data = open(path, "rb").read()
    if len(data) > OTA0_SIZE:
        sys.exit(f"{path} is {len(data)} bytes, ota_0 has {OTA0_SIZE}")
    if data[0] != 0xE9:
        sys.exit(f"{path} is not an app image")
    return data


def cmd_flash(args):
    import zlib
    data = read_bin(args.bin)
    md5 = hashlib.md5(data).hexdigest()
    payload = data if args.raw else zlib.compress(data, 9)
    link = Link()
    t0 = time.time()
    link.send(f"flash {OTA0:#x} {len(data)} {md5}" + ("" if args.raw else f" {len(payload)}"))
    ans = link.answer(10)
    if not ans.startswith("@@ready"):
        sys.exit(ans)
    block = int(ans.split()[1])
    sent = 0
    written = 0
    while True:
        ans = link.answer(60)
        if ans == "@@more":
            link.s.write(payload[sent:sent + block])
            sent = min(sent + block, len(payload))
        elif ans.startswith("@@ack"):
            pos = int(ans.split()[1])
            written += int(ans.split()[2])
            print(f"\r{pos * 100 // len(data):3d}%  {pos >> 10} KiB, {written} sectors changed", end="", flush=True)
        elif ans.startswith("@@ok"):
            print(f"\nverified ({ans[5:]}), {len(payload) >> 10} KiB sent, {time.time() - t0:.1f} s")
            break
        else:
            sys.exit(f"\n{ans}")
    if not args.no_reboot:
        print(link.cmd("reboot"))


# ESP32-P4 registers to drive PWR_EN (GPIO 20) high from the ROM download mode: the ROM does not,
# and without it the board stays on only while the power button is held
GPIO_OUT_W1TS = 0x500E0008
GPIO_ENABLE_W1TS = 0x500E0024
GPIO_FUNC20_OUT_SEL_CFG = 0x500E05A8
IO_MUX_GPIO20 = 0x500E1054
PWR_EN = 20


def power_hold(esp):
    esp.write_reg(GPIO_OUT_W1TS, 1 << PWR_EN)
    esp.write_reg(GPIO_FUNC20_OUT_SEL_CFG, 256 | (1 << 10))     # simple GPIO output, OE from GPIO_ENABLE
    mux = esp.read_reg(IO_MUX_GPIO20)
    esp.write_reg(IO_MUX_GPIO20, (mux & ~(7 << 12)) | (1 << 12))  # MCU_SEL = 1 (GPIO)
    esp.write_reg(GPIO_ENABLE_W1TS, 1 << PWR_EN)


def disable_watchdogs(esp):
    """esptool does this only for USB Serial/JTAG; over USB-OTG the RTC WDT and the super watchdog
    reset the chip in the middle of a long write"""
    esp.write_reg(esp.RTC_CNTL_WDTWPROTECT_REG, esp.RTC_CNTL_WDT_WKEY)
    esp.write_reg(esp.RTC_CNTL_WDTCONFIG0_REG, 0)
    esp.write_reg(esp.RTC_CNTL_WDTWPROTECT_REG, 0)
    esp.write_reg(esp.RTC_CNTL_SWD_WPROTECT_REG, esp.RTC_CNTL_SWD_WKEY)
    esp.write_reg(esp.RTC_CNTL_SWD_CONF_REG, esp.read_reg(esp.RTC_CNTL_SWD_CONF_REG) | esp.RTC_CNTL_SWD_AUTO_FEED_EN)
    esp.write_reg(esp.RTC_CNTL_SWD_WPROTECT_REG, 0)


def find_rom_port(timeout):
    """The ROM's USB-OTG download device: an Espressif CDC port that is not the app's."""
    t = time.time() + timeout
    while time.time() < t:
        ports = sorted(glob.glob("/dev/serial/by-id/usb-Espressif*"))
        roms = [p for p in ports if "Espressif_Device" not in p]
        if roms:
            return os.path.realpath(roms[0])
        if not ports:
            acm = sorted(glob.glob("/dev/ttyACM*"))
            if acm:
                time.sleep(0.3)         # by-id links come a moment later
                if not glob.glob("/dev/serial/by-id/usb-Espressif*"):
                    return acm[0]
        time.sleep(0.1)
    return None


def cmd_romflash(args):
    from esptool.cmds import attach_flash, detect_chip, reset_chip, run_stub, write_flash
    read_bin(args.bin)
    if not args.already:
        link = Link()
        print(link.cmd("dl"))
        link.s.close()
        time.sleep(1.0)
    print("waiting for the ROM download device (BOOT held while resetting, or 'dl')...")
    port = find_rom_port(args.wait)
    if not port:
        sys.exit("ROM download device did not show up; ports: " + " ".join(glob.glob("/dev/serial/by-id/*")))
    print(f"ROM download port: {port}")
    esp = None
    for _ in range(20):
        try:
            esp = detect_chip(port, connect_mode="no-reset", connect_attempts=1)
            break
        except Exception as e:      # port not ready yet
            last = e
            time.sleep(0.2)
    if esp is None:
        sys.exit(f"cannot connect: {last}")
    power_hold(esp)
    print("PWR_EN (GPIO 20) driven high: the power button can be released")
    disable_watchdogs(esp)
    esp = run_stub(esp)
    disable_watchdogs(esp)
    attach_flash(esp)
    write_flash(esp, [(OTA0, args.bin)], flash_freq="keep", flash_mode="keep", flash_size="keep")
    if not args.no_reboot:
        reset_chip(esp, "hard-reset")
    esp._port.close()


# ---- main ----------------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="what", required=True)
    p = sub.add_parser("log")
    p.add_argument("--elf", default=DEFAULT_ELF)
    p = sub.add_parser("bt", help="where a task is (stack scan, decoded)")
    p.add_argument("task")
    p.add_argument("--words", type=int, default=1024)
    p.add_argument("--max", type=int, default=40)
    p.add_argument("--elf", default=DEFAULT_ELF)
    sub.add_parser("tasks")
    p = sub.add_parser("cmd")
    p.add_argument("words", nargs="+")
    p.add_argument("--timeout", type=float, default=10)
    for c in ("info", "lcd", "ping", "reboot"):
        sub.add_parser(c)
    p = sub.add_parser("shot")
    p.add_argument("out", nargs="?", default="shot.png")
    p.add_argument("--div", type=int, default=1)
    p.add_argument("--rot90", action="store_true", help="board built without CONFIG_TABLET_ROTATE_270")
    p = sub.add_parser("tap")
    p.add_argument("x", type=int)
    p.add_argument("y", type=int)
    p.add_argument("ms", type=int, nargs="?", default=100)
    p = sub.add_parser("key")
    p.add_argument("name")
    for c in ("flash", "romflash"):
        p = sub.add_parser(c)
        p.add_argument("bin", nargs="?", default=DEFAULT_BIN)
        p.add_argument("--no-reboot", action="store_true")
        if c == "flash":
            p.add_argument("--raw", action="store_true", help="send uncompressed")
        if c == "romflash":
            p.add_argument("--already", action="store_true", help="board is put into download mode by hand (BOOT button)")
            p.add_argument("--wait", type=float, default=60, help="seconds to wait for the ROM device")
    args = ap.parse_args()

    if args.what == "log":
        cmd_log(args)
    elif args.what == "bt":
        cmd_bt(args)
    elif args.what == "tasks":
        print(Link().cmd("tasks"))
    elif args.what == "cmd":
        # multi-line answers: plain lines before the final @@ line are part of it
        link = Link()
        link.send(" ".join(args.words))
        while True:
            line = link.read_line(args.timeout)
            print(line)
            if line.startswith("@@"):
                break
    elif args.what in ("info", "lcd", "ping", "reboot"):
        ans = Link().cmd(args.what)
        if args.what == "info":
            print("\n".join(ans.split(" ")[1:]))
        else:
            print(ans)
    elif args.what == "shot":
        cmd_shot(args)
    elif args.what == "tap":
        print(Link().cmd(f"tap {args.x} {args.y} {args.ms}"))
    elif args.what == "key":
        print(Link().cmd(f"key {args.name}"))
    elif args.what == "flash":
        cmd_flash(args)
    elif args.what == "romflash":
        cmd_romflash(args)


if __name__ == "__main__":
    main()
