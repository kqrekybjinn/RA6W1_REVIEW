"""Single-owner Feishu IM demo for Windows. No board control API."""
import getpass
import json
import logging
import msvcrt
import os
from pathlib import Path
from queue import Queue
import re
import secrets
import subprocess
import sys
import threading
import time

APP = "YOUR_FEISHU_APP_ID"
HOME = Path(os.environ["LOCALAPPDATA"]) / "RA6W1-Feishu"
OWNER = HOME / "owner.txt"


def report(status):
    print(status, flush=True)
    with (HOME / "events.log").open("a", encoding="utf8") as log:
        print(time.strftime("%H:%M:%S"), status, file=log)


def read_status():
    try:
        run = subprocess.run([sys.executable, "-X", "utf8", str(Path(__file__).with_name("board.py"))],
                             timeout=7, capture_output=True, encoding="utf8")
    except subprocess.TimeoutExpired:
        report("board_timeout")
        return "RA6W1 采集超时，当前状态未知（J-Link RTT）"
    if run.returncode:
        report(f"board_error exit={run.returncode}")
        return "RA6W1 无法读取，检查调试器连接、占用和固件版本（J-Link RTT）"
    sample, stamp = run.stdout.strip().rsplit("\n", 1)
    report("board_sample_ok" if sample.startswith("板子在线") else "board_unavailable")
    return f"RA6W1 状态\n{sample}\n采集时间 {stamp}\n来源 MicroClaw / J-Link RTT"


class Inbox:
    def __init__(self):
        self.owner = OWNER.read_text(encoding="ascii").strip() if OWNER.exists() else None
        self.code = "绑定 " + secrets.token_hex(6) if self.owner is None else None
        self.jobs = Queue()
        self.seen = {}

    def receive(self, data):
        if data.header.app_id != APP:
            return
        msg, sender = data.event.message, data.event.sender
        if msg.chat_type != "p2p" or msg.message_type != "text" or sender.sender_type != "user":
            return
        uid = sender.sender_id.open_id
        if not uid or not msg.message_id or (self.owner and uid != self.owner):
            return
        try:
            content = json.loads(msg.content)
        except (ValueError, TypeError):
            report("invalid_content")
            return
        if not isinstance(content, dict) or not isinstance(content.get("text"), str):
            return
        text = content["text"].strip()
        if self.owner is None:
            if text == self.code:
                with OWNER.open("x", encoding="ascii") as out:
                    out.write(uid)
                self.owner = uid
                self.code = None
                report("owner_bound")
                print("绑定成功，请在同一私聊发送 查询状态", flush=True)
            return
        if text != "查询状态":
            return
        now = time.monotonic()
        self.seen = {mid: expiry for mid, expiry in self.seen.items() if expiry > now}
        if msg.message_id not in self.seen:
            self.seen[msg.message_id] = now + 3600
            self.jobs.put(msg.message_id)
            report("query_received")


class SafeLog(logging.Handler):
    def emit(self, record):
        msg = record.getMessage()
        if msg.startswith("connected to "):
            report("ws_connected")
        elif record.levelno >= logging.WARNING:
            code = re.search(r"err: (\d+):", msg)
            report("sdk_" + record.levelname + (" code=" + code[1] if code else ""))


def main():
    HOME.mkdir(exist_ok=True)
    lock = (HOME / "instance.lock").open("a+b")
    msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
    report("loading_sdk")
    import lark_oapi as lark
    from lark_oapi.api.im.v1 import ReplyMessageRequest, ReplyMessageRequestBody
    from lark_oapi.ws.exception import ClientException
    from lark_oapi.core.exception import ObtainAccessTokenException
    import requests

    inbox = Inbox()
    print("RA6W1 评测助手", APP, flush=True)
    report("waiting_for_secret")
    secret = getpass.getpass("飞书 App Secret（输入隐藏，粘贴后回车）: ").strip()
    while not secret.isascii() or not secret.isprintable() or len(secret) < 16 or secret.startswith(("cli_", "sk-")):
        print("输入不完整，或粘贴了其他凭证。请右键粘贴飞书 App Secret。")
        secret = getpass.getpass("App Secret: ").strip()
    client = lark.Client.builder().app_id(APP).app_secret(secret).timeout(10).build()

    def worker():
        while True:
            mid = inbox.jobs.get()
            body = ReplyMessageRequestBody.builder().msg_type("text").content(
                json.dumps({"text": read_status()}, ensure_ascii=False)).build()
            request = ReplyMessageRequest.builder().message_id(mid).request_body(body).build()
            try:
                result = client.im.v1.message.reply(request)
            except ObtainAccessTokenException as exc:
                report(f"token_error code={exc.code}")
                continue
            except requests.RequestException as exc:
                report("reply_transport_error " + type(exc).__name__)
                continue
            report("reply_ok" if result.success() else f"reply_failed code={result.code}")

    handler = lark.EventDispatcherHandler.builder("", "").register_p2_im_message_receive_v1(inbox.receive).build()
    ws = lark.ws.Client(APP, secret, event_handler=handler, log_level=lark.LogLevel.INFO)
    logger = logging.getLogger("Lark")
    logger.handlers[:] = [SafeLog()]
    logger.propagate = False
    threading.Thread(target=worker, daemon=True).start()
    print("看到 ws_connected 后，请私聊 RA6W1 评测助手发送", inbox.code or "查询状态", flush=True)
    report("connecting")
    while True:
        try:
            ws.start()
            return
        except ClientException as exc:
            report(f"auth_or_config_error code={exc.code}")
            if exc.code != 1000040345:
                raise SystemExit(1) from None
            secret = getpass.getpass("凭证未通过，请再次复制此应用的 App Secret，右键粘贴后回车: ").strip()
            client = lark.Client.builder().app_id(APP).app_secret(secret).timeout(10).build()
            ws = lark.ws.Client(APP, secret, event_handler=handler, log_level=lark.LogLevel.INFO)
        except KeyboardInterrupt:
            report("stopped")
            return


if __name__ == "__main__":
    main()
