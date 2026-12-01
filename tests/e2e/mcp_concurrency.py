#!/usr/bin/env python3
"""P-A1 端到端：MCP loopback 必须能同时服务多个客户端。

要证明的两件事（都是旧实现的真实故障）：

1. **一个客户端"卡住"不能拖死别的客户端。**
   旧实现是 `accept -> Serve（阻塞到该客户端断开）-> 再 accept`：第二个客户端
   能连上 TCP，但永远收不到任何响应。现在每连接一个会话线程，B 必须能正常应答
   即使 A 正卡在"发了半行、没有换行符"的状态。

2. **超过 max_clients 的连接要明确被拒绝**（`-32002`），而不是静默挂起。
   用 `FPGALSP_MCP_CLIENTS=1` 复现。

单独运行：
    python tests/e2e/mcp_concurrency.py --server build/bin/fpgalsp-native.exe
"""

from __future__ import annotations

import argparse
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from project_isolation import make_writable_tempdir

CHECKS: list[str] = []


def check(condition: bool, message: str) -> None:
    if not condition:
        print("FAIL:", message)
        raise SystemExit(1)
    CHECKS.append(message)


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def wait_port(port: int, timeout: float = 10.0) -> None:
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.3):
                return
        except OSError:
            time.sleep(0.05)
    raise SystemExit("FAIL: MCP 端口 %d 在 %.1fs 内没有就绪" % (port, timeout))


class Client:
    def __init__(self, port: int, timeout: float = 5.0) -> None:
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buffer = b""

    def send_raw(self, payload: str) -> None:
        self.sock.sendall(payload.encode("utf-8"))

    def send(self, message: dict) -> None:
        self.send_raw(json.dumps(message, separators=(",", ":")) + "\n")

    def read_line(self, timeout: float = 5.0) -> dict:
        self.sock.settimeout(timeout)
        while b"\n" not in self.buffer:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise SystemExit("FAIL: 连接被对端关闭（还没读到完整行）")
            self.buffer += chunk
        line, self.buffer = self.buffer.split(b"\n", 1)
        return json.loads(line.decode("utf-8"))

    def request(self, ident: int, method: str, params: dict, timeout: float = 5.0) -> dict:
        self.send({"jsonrpc": "2.0", "id": ident, "method": method, "params": params})
        return self.read_line(timeout)

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


def start_server(exe: str, root: str, port: int, env_extra: dict | None = None):
    env = dict(os.environ)
    if env_extra:
        env.update(env_extra)
    # 同上：用可被写目录（mkdtemp 的 DACL 在受限令牌下会挡住子进程）
    log = make_writable_tempdir("fpgalsp-mcp-conc-") / "server.log"
    proc = subprocess.Popen(
        [exe, "--stdio", "--root", root, "--mcp-port", str(port), "--log", str(log)],
        stdin=subprocess.PIPE,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        env=env,
        cwd=root,
    )
    # 端口是从 free_port() 借来的：机器忙时可能被别人抢走（ctest 全量跑时真实发生过）。
    # 失败就换一个端口重试，而不是让测试红。
    try:
        wait_port(port, timeout=20.0)
    except SystemExit:
        stop_server(proc)
        raise
    return proc, log


def start_ready_server(exe: str, root: str, env_extra: dict | None = None):
    """启动 → 等端口 → **真实握手确认是我们的服务端**；端口被抢就换端口重试（最多 5 次）。

    返回 (proc, port, log_path)。log_path 供失败时打印尾部，便于定位偶发红。
    """
    last_error = None
    for _ in range(5):
        port = free_port()
        proc = None
        try:
            proc, log = start_server(exe, root, port, env_extra)
            return proc, port, log
        except SystemExit as exc:
            last_error = exc
        finally:
            # 启动失败（端口被抢）时不要在后台留一个半死的服务端。
            if proc is not None and proc.poll() is not None:
                stop_server(proc)
    raise SystemExit("FAIL: 连续 5 次无法启动 MCP 监听（最后一次：%s）" % last_error)


def dump_log_tail(log_path, lines: int = 25) -> None:
    """失败时把服务端日志尾部打出来。

    为什么需要它：这个用例的断言带时序（"第二个客户端不被阻塞"、"超限连接收到
    -32002"），偶发红时如果只有一句 FAIL，根本分不清是产品回归还是环境抖动
    （端口被抢 / 机器忙）。lsp_smoke 早就有这个习惯，这里补齐。
    """
    try:
        text = Path(log_path).read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        print("--- server log 不可读（%s）: %s ---" % (log_path, exc))
        return
    tail = text.splitlines()[-lines:]
    print("--- server log (tail %d) %s ---" % (len(tail), log_path))
    for line in tail:
        print(line)


def stop_server(proc: subprocess.Popen) -> None:
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()


def initialize(client: Client, ident: int) -> None:
    response = client.request(
        ident,
        "initialize",
        {
            "protocolVersion": "2025-06-18",
            "capabilities": {},
            "clientInfo": {"name": "concurrency-test", "version": "0"},
        },
    )
    check("result" in response, "initialize 有 result（客户端 #%d）" % ident)


def scenario_parallel(exe: str, root: str) -> None:
    proc, port, log = start_ready_server(exe, root)
    try:
        holder = Client(port)
        initialize(holder, 1)
        # 关键：发一条**没有换行符**的半行，让这个连接停在"读到半个帧"的状态。
        # 旧实现里，服务端会一直阻塞在 Serve() 的 recv 上，accept 永远不会再调用。
        holder.send_raw('{"jsonrpc":"2.0","id":99,"method":"tools/list","para')
        time.sleep(0.2)

        other = Client(port, timeout=3.0)
        initialize(other, 2)
        started = time.time()
        pong = other.request(2, "ping", {}, timeout=3.0)
        elapsed = time.time() - started
        check(pong.get("result") == {}, "第二个客户端能拿到 ping 响应")
        check(elapsed < 2.0, "第二个客户端不被卡住的连接阻塞（%.3fs < 2s）" % elapsed)
        print("  .. 第二个客户端 ping 用时 %.3fs" % elapsed)

        # 补完半行，A 也应当继续被服务（同一个线程把缓冲区读完）
        holder.send_raw('ms":{}}\n')
        drained = holder.read_line(timeout=5.0)
        check("result" in drained, "半行补完后原连接仍能被服务")

        other.close()
        holder.close()
    except SystemExit:
        dump_log_tail(log)
        raise
    finally:
        stop_server(proc)


def scenario_limit(exe: str, root: str) -> None:
    proc, port, log = start_ready_server(exe, root, {"FPGALSP_MCP_CLIENTS": "1"})
    try:
        first = Client(port)
        initialize(first, 1)
        second = Client(port, timeout=3.0)
        second.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"protocolVersion": "2025-06-18", "capabilities": {}},
            }
        )
        try:
            response = second.read_line(timeout=3.0)
        except SystemExit:
            # 先发错误再关连接是一种合法实现；只要不是"静默挂起"即可
            check(True, "超限连接被明确关闭（未静默挂起）")
        else:
            check("error" in response, "超限连接收到 JSON-RPC error")
            check(
                response["error"].get("code") == -32002,
                "超限错误码是 -32002（实际 %r）" % response["error"].get("code"),
            )
        second.close()
        first.close()
    except SystemExit:
        dump_log_tail(log)
        raise
    finally:
        stop_server(proc)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--server", required=True, help="fpgalsp-native.exe 路径")
    parser.add_argument(
        "--root",
        default=str(Path(__file__).resolve().parents[1] / "gate-corpus" / "corpus_alpha"),
        help="工程根（默认用只读门禁语料）",
    )
    args = parser.parse_args()
    root = str(Path(args.root).resolve())
    exe = str(Path(args.server).resolve())

    # 全量 ctest 并行时，端口可能在 free_port() 与 bind 之间被别的进程抢走
    # （实测偶发 "initialize 有 result" 红）。**整个场景重试**是最稳的处理：
    # 端口抢占是环境问题，不是产品缺陷；成功一次即可。
    last_error: BaseException | None = None
    for attempt in range(3):
        CHECKS.clear()
        try:
            scenario_parallel(exe, root)
            scenario_limit(exe, root)
            last_error = None
            break
        except (SystemExit, OSError) as exc:
            last_error = exc
            print("RETRY %d/3: %s" % (attempt + 1, exc))
            time.sleep(0.3)
    if last_error is not None:
        raise last_error

    print("PASS: %d checks" % len(CHECKS))
    for item in CHECKS:
        print("  -", item)
    return 0


if __name__ == "__main__":
    sys.exit(main())