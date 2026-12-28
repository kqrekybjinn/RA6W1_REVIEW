"""Store the bound owner and two credentials in board VEE via a RAM staging buffer."""
from getpass import getpass
import os
import sys
from pathlib import Path
import re
import subprocess
import time

import pylink

from board import dll, elf

owner = (Path(os.environ["LOCALAPPDATA"]) / "RA6W1-Feishu/owner.txt").read_text("ascii").strip()
if not re.fullmatch(r"ou_[a-zA-Z0-9_-]{1,44}", owner):
    raise SystemExit("请先使用本地适配器完成本人绑定")
symbols = subprocess.check_output(["arm-none-eabi-nm", "-S", elf], text=True)
if not re.search(r"^\w+ 000000b4 B mc_bot$", symbols, re.M):
    raise SystemExit("需要第 11 版直连固件及对应 ELF")
addresses = {s.split()[-1]: int(s.split()[0], 16) for s in symbols.splitlines()
             if s.endswith((" mc_bot", " mc_bot_ready", " _SEGGER_RTT"))}
probe = pylink.JLink(lib=pylink.library.Library(dllpath=dll))
probe.open()
try:
    probe.set_tif(pylink.enums.JLinkInterfaces.SWD)
    probe.connect("R7SA6W1CE", speed=4000)
    if probe.halted():
        raise SystemExit("板子已暂停")
    probe.rtt_start(addresses["_SEGGER_RTT"])
    time.sleep(0.6)
    probe.rtt_read(0, 8192)
    probe.rtt_write(0, list(b"tool capabilities\n"))
    time.sleep(0.6)
    if b"feishu=board_wifi" not in bytes(probe.rtt_read(0, 8192)):
        raise SystemExit("未检测到直连固件，未写入凭证")
    ready = addresses["mc_bot_ready"]
    if probe.memory_read32(ready, 1)[0] and "--replace" not in sys.argv:
        raise SystemExit("板上已有配置，使用 --replace 更新")
    secret = getpass("飞书 App Secret（隐藏输入）: ")
    key = getpass("DeepSeek API Key（隐藏输入）: ")
    if not re.fullmatch(r"[A-Za-z0-9_-]{16,64}", secret) or secret.startswith(("cli_", "sk-")):
        raise SystemExit("飞书凭证格式不符")
    if not re.fullmatch(r"sk-[A-Za-z0-9_-]{12,61}", key):
        raise SystemExit("DeepSeek 凭证格式不符")
    packet = f"{owner}:{secret}:{key}".encode("ascii").ljust(180, b"\0")
    addr = addresses["mc_bot"]
    probe.memory_write8(addr, list(packet))
    if bytes(probe.memory_read8(addr, len(packet))) != packet:
        probe.memory_write8(addr, [0]*len(packet))
        raise SystemExit("写入失败")
    probe.memory_write32(ready, [3])
    for _ in range(150):
        time.sleep(0.2)
        state = probe.memory_read32(ready, 1)[0]
        if state in (1, 2):
            print("VEE 写入并读取成功")
            break
        if state == 0:
            raise SystemExit("VEE 存储失败")
    else:
        raise SystemExit("尚未确认写入，请检查 Wi-Fi 和 RTT")
finally:
    probe.close()
