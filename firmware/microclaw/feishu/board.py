"""Read one fresh status sample through the existing MicroClaw RTT console."""
import re
import subprocess
import time
from datetime import datetime

import pylink

elf = "D:/ra6w1/microclaw-net/bb_voice/Debug/bb_voice.elf"
dll = "E:/toolchain/SEGGER/JLink_V894/JLink_x64.dll"


def sample():
    symbols = subprocess.check_output(["arm-none-eabi-nm", elf], text=True)
    rtt = int(re.search(r"^([0-9a-fA-F]+) . _SEGGER_RTT$", symbols, re.M)[1], 16)
    probe = pylink.JLink(lib=pylink.library.Library(dllpath=dll))
    if len(probe.connected_emulators()) != 1:
        return "调试器离线或未唯一识别，无法读取板子状态"
    probe.open()
    try:
        probe.set_tif(pylink.enums.JLinkInterfaces.SWD)
        probe.connect("R7SA6W1CE", speed=4000)
        if probe.halted():
            return "处理器已暂停，未恢复运行"
        probe.rtt_start(rtt)
        time.sleep(0.5)
        while probe.rtt_read(0, 8192):
            pass
        replies = []
        for command in (b"status\n", b"wifi\n"):
            if probe.rtt_write(0, list(command)) != len(command):
                return "RTT 请求未完整送达，状态未知"
            deadline = time.monotonic() + 1.5
            buf = bytearray()
            while b"microclaw> " not in buf:
                if time.monotonic() > deadline:
                    return "板子响应超时，状态未知"
                time.sleep(0.04)
                buf.extend(probe.rtt_read(0, 8192))
            replies.append(buf.decode("ascii", errors="replace"))
    finally:
        probe.close()
    info = re.search(r"MICROCLAW [^\r\n]*platform=EK-RA6W1/[^\r\n]* uptime_ms=(\d+) cpu_cycles=\d+\r?\nheap_free_bytes=(\d+) heap_min_ever_bytes=(\d+)", replies[0])
    wifi = re.search(r"^wifi=([a-z0-9_]+)(?: dns=([a-z]+))?\r?$", replies[1], re.M)
    if not info or not wifi:
        return "回包不完整或固件不匹配，状态未知"
    uptime, free, minimum = map(int, info.groups())
    network = wifi[1] + (f"，DNS {wifi[2]}" if wifi[2] else "")
    return (f"板子在线，运行 {uptime / 1000:.1f} 秒\n"
            f"空闲堆 {free} 字节，历史最低 {minimum} 字节\nWi-Fi {network}")


if __name__ == "__main__":
    print(sample())
    print(datetime.now().astimezone().isoformat(timespec="seconds"))
