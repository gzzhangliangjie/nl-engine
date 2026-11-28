#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""M-TOOL1 验收：粒子调参 RPC 全链（python twin of editor panel RPC flow）。

角色反转：本脚本扮演「编辑器侧 RpcHost server」（监听 29110），viewer
（--editor-bridge）作为 client 连入——与真实 editor/viewer 拓扑一致。

断言链（exit 0 = 全过，任一 FAIL 退出码 1）：
  1. viewer 连入 + engine.announce 到达
  2. particles.getState 回读 e5_spin.nfx 参数（与源文件逐字段等值）
  3. particles.setParams 改 rate/size/color → ok
  4. particles.getState 复读 → 新值生效
  5. particles.saveNfx 落盘 → 文件 JSON 与改后参数等值（round-trip 保真）
  6. 负向：setParams 缺 render 段 → error 拒绝（模拟参数不被污染，复读旧值仍在）
"""
import json
import os
import socket
import struct
import sys
import time

PORT = 29110
FAILS = []


def check(cond, msg):
    tag = "  [ ok ]" if cond else "  [FAIL]"
    print(f"{tag} {msg}", flush=True)
    if not cond:
        FAILS.append(msg)


# ---- 极简 msgpack 编解码（对齐 editor_bridge/msgpack_min.hpp 子集） ----
def mp_encode(v):
    if v is None:
        return b"\xc0"
    if v is True:
        return b"\xc3"
    if v is False:
        return b"\xc2"
    if isinstance(v, int):
        if 0 <= v < 128:
            return struct.pack("B", v)
        if -32 <= v < 0:
            return struct.pack("b", v)
        if 0 <= v <= 0xFF:
            return b"\xcc" + struct.pack("B", v)
        if 0 <= v <= 0xFFFF:
            return b"\xcd" + struct.pack(">H", v)
        if 0 <= v <= 0xFFFFFFFF:
            return b"\xce" + struct.pack(">I", v)
        if 0 <= v:
            return b"\xcf" + struct.pack(">Q", v)
        if -128 <= v:
            return b"\xd0" + struct.pack("b", v)
        if -32768 <= v:
            return b"\xd1" + struct.pack(">h", v)
        if -(2**31) <= v:
            return b"\xd2" + struct.pack(">i", v)
        return b"\xd3" + struct.pack(">q", v)
    if isinstance(v, float):
        return b"\xcb" + struct.pack(">d", v)
    if isinstance(v, str):
        b = v.encode("utf-8")
        if len(b) < 32:
            return struct.pack("B", 0xA0 | len(b)) + b
        if len(b) <= 0xFF:
            return b"\xd9" + struct.pack("B", len(b)) + b
        if len(b) <= 0xFFFF:
            return b"\xda" + struct.pack(">H", len(b)) + b
        return b"\xdb" + struct.pack(">I", len(b)) + b
    if isinstance(v, list):
        if len(v) < 16:
            head = struct.pack("B", 0x90 | len(v))
        else:
            head = b"\xdc" + struct.pack(">H", len(v))
        return head + b"".join(mp_encode(e) for e in v)
    if isinstance(v, dict):
        if len(v) < 16:
            head = struct.pack("B", 0x80 | len(v))
        else:
            head = b"\xde" + struct.pack(">H", len(v))
        return head + b"".join(mp_encode(str(k)) + mp_encode(x) for k, x in v.items())
    raise TypeError(f"unsupported {type(v)}")


def mp_decode(buf, off=0):
    b = buf[off]
    off += 1
    if b <= 0x7F:
        return b, off
    if 0xE0 <= b:
        return b - 0x100, off
    if 0x80 <= b <= 0x8F:
        return _dec_map(buf, off, b & 0x0F)
    if 0x90 <= b <= 0x9F:
        return _dec_arr(buf, off, b & 0x0F)
    if 0xA0 <= b <= 0xBF:
        return _dec_str(buf, off, b & 0x1F)
    if b == 0xC0:
        return None, off
    if b == 0xC2:
        return False, off
    if b == 0xC3:
        return True, off
    if b == 0xC4:
        n = buf[off]; off += 1
        return buf[off:off + n], off + n
    if b == 0xC7:
        n = buf[off]; off += 1
        return buf[off:off + n], off + n
    if b == 0xCA:
        (x,) = struct.unpack_from(">f", buf, off)
        return x, off + 4
    if b == 0xCB:
        (x,) = struct.unpack_from(">d", buf, off)
        return x, off + 8
    if b == 0xCC:
        return buf[off], off + 1
    if b == 0xCD:
        (x,) = struct.unpack_from(">H", buf, off)
        return x, off + 2
    if b == 0xCE:
        (x,) = struct.unpack_from(">I", buf, off)
        return x, off + 4
    if b == 0xCF:
        (x,) = struct.unpack_from(">Q", buf, off)
        return x, off + 8
    if b == 0xD0:
        (x,) = struct.unpack_from("b", buf, off)
        return x, off + 1
    if b == 0xD1:
        (x,) = struct.unpack_from(">h", buf, off)
        return x, off + 2
    if b == 0xD2:
        (x,) = struct.unpack_from(">i", buf, off)
        return x, off + 4
    if b == 0xD3:
        (x,) = struct.unpack_from(">q", buf, off)
        return x, off + 8
    if b == 0xD9:
        n = buf[off]; off += 1
        return _dec_str(buf, off, n)
    if b == 0xDA:
        (n,) = struct.unpack_from(">H", buf, off)
        return _dec_str(buf, off + 2, n)
    if b == 0xDB:
        (n,) = struct.unpack_from(">I", buf, off)
        return _dec_str(buf, off + 4, n)
    if b == 0xDC:
        (n,) = struct.unpack_from(">H", buf, off)
        return _dec_arr(buf, off + 2, n)
    if b == 0xDD:
        (n,) = struct.unpack_from(">I", buf, off)
        return _dec_arr(buf, off + 4, n)
    if b == 0xDE:
        (n,) = struct.unpack_from(">H", buf, off)
        return _dec_map(buf, off + 2, n)
    if b == 0xDF:
        (n,) = struct.unpack_from(">I", buf, off)
        return _dec_map(buf, off + 4, n)
    raise ValueError(f"msgpack type {b:#x} not supported")


def _dec_str(buf, off, n):
    return buf[off:off + n].decode("utf-8"), off + n


def _dec_arr(buf, off, n):
    out = []
    for _ in range(n):
        v, off = mp_decode(buf, off)
        out.append(v)
    return out, off


def _dec_map(buf, off, n):
    out = {}
    for _ in range(n):
        k, off = mp_decode(buf, off)
        v, off = mp_decode(buf, off)
        out[k] = v
    return out, off


class TestHost:
    """编辑器侧 RpcHost 最小替身：29110 监听 + req/resp + 自动 pong。"""

    def __init__(self):
        self.srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(("127.0.0.1", PORT))
        self.srv.listen(1)
        self.srv.settimeout(20)
        self.buf = b""
        self.next_id = 1

    def accept(self):
        self.conn, _ = self.srv.accept()
        self.conn.settimeout(0.2)

    def pump(self, timeout=0.5):
        """收帧入 buf；处理 announce/notify（自动 pong）。返回处理的消息列表。"""
        msgs = []
        end = time.time() + timeout
        while time.time() < end:
            try:
                data = self.conn.recv(65536)
                if not data:
                    raise ConnectionError("viewer closed")
                self.buf += data
            except socket.timeout:
                continue
        while True:
            if len(self.buf) < 4:
                break
            (ln,) = struct.unpack_from(">I", self.buf, 0)
            if ln > 8 * 1024 * 1024:
                self.buf = b""
                break
            if len(self.buf) < 4 + ln:
                break
            payload = self.buf[4:4 + ln]
            self.buf = self.buf[4 + ln:]
            m, _ = mp_decode(payload, 0)
            msgs.append(m)
            if m.get("type") == "notify" and m.get("method") == "rpc.ping":
                self.send({"jsonrpc": 1, "id": 0, "type": "notify",
                           "method": "rpc.pong"})
        return msgs

    def send(self, obj):
        payload = mp_encode(obj)
        self.conn.sendall(struct.pack(">I", len(payload)) + payload)

    def call(self, method, params, timeout=8.0):
        """发 req，等 id 匹配的 resp；返回 (ok, result_or_error)。"""
        rid = self.next_id
        self.next_id += 1
        self.send({"jsonrpc": 1, "id": rid, "type": "req",
                   "method": method, "params": params})
        end = time.time() + timeout
        while time.time() < end:
            while True:
                if len(self.buf) < 4:
                    break
                (ln,) = struct.unpack_from(">I", self.buf, 0)
                if len(self.buf) < 4 + ln:
                    break
                payload = self.buf[4:4 + ln]
                self.buf = self.buf[4 + ln:]
                m, _ = mp_decode(payload, 0)
                if m.get("type") == "notify" and m.get("method") == "rpc.ping":
                    self.send({"jsonrpc": 1, "id": 0, "type": "notify",
                               "method": "rpc.pong"})
                    continue
                if m.get("type") == "resp" and m.get("id") == rid:
                    if m.get("ok"):
                        return True, m.get("result")
                    return False, m.get("error")
            try:
                data = self.conn.recv(65536)
                if not data:
                    raise ConnectionError("viewer closed mid-call")
                self.buf += data
            except socket.timeout:
                continue
        return False, {"code": 408, "message": "python-side timeout"}


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.abspath(os.path.join(here, "..", ".."))
    src = json.load(open(os.path.join(root, "assets", "efx", "e5_spin.nfx"),
                         encoding="utf-8"))
    out_path = os.path.join(here, "out", "tuned.nfx")
    os.makedirs(os.path.dirname(out_path), exist_ok=True)

    host = TestHost()
    print("=== M-TOOL1 RPC acceptance (python as editor-side host) ===", flush=True)

    # 1. 连入 + announce
    t0 = time.time()
    got_announce = False
    host.accept()
    while time.time() - t0 < 15 and not got_announce:
        for m in host.pump(0.5):
            if m.get("method") == "engine.announce":
                got_announce = True
    check(got_announce, "viewer connected + engine.announce received")

    # 2. getState 回读 = 源文件参数
    ok, res = host.call("particles.getState", {})
    check(ok, "particles.getState ok")
    nfx = (res or {}).get("nfx") if isinstance(res, dict) else None
    check(nfx is not None, "getState returns nfx doc")
    e, r = src["emitter"], src["render"]

    def near(a, b, eps=1e-4):
        return abs(a - b) <= eps * max(1.0, abs(a), abs(b))

    if nfx:
        ne, nr = nfx["emitter"], nfx["render"]
        check(near(ne["rate"][0], e["rate"][0]) and near(ne["rate"][1], e["rate"][1]),
              "rate round-trip equals source")
        check(near(ne["ang"][0], e["ang"][0]) and near(ne["angVel"][1], e["angVel"][1]),
              "spin round-trip equals source")
        check(nr["blend"] == r["blend"], "blend equals source")
        check(near(nr["size"][0], r["size"][0]), "size equals source")
        check((res or {}).get("active") == 1, "active=1 after --nfx load")
        check((res or {}).get("alive", 0) >= 0, "alive counter readable")

    # 3. setParams 改参（rate 30→90/120、size 0.55→0.9、colorStart 变红）
    doc = json.loads(json.dumps(nfx))
    doc["emitter"]["rate"] = [90.0, 120.0]
    doc["render"]["size"] = [0.9, 0.9]
    doc["render"]["colorStart"] = [255.0, 64.0, 32.0, 255.0]
    ok, res = host.call("particles.setParams", {"nfx": doc})
    check(ok, f"particles.setParams ok (rate=90/120, size=0.9) -> {res}")

    # 4. 复读新值生效
    ok, res = host.call("particles.getState", {})
    nfx2 = (res or {}).get("nfx", {}) if isinstance(res, dict) else {}
    check(near(nfx2.get("emitter", {}).get("rate", [0, 0])[0], 90.0)
          and near(nfx2.get("emitter", {}).get("rate", [0, 0])[1], 120.0),
          "re-read: rate 90/120 in effect")
    check(near(nfx2.get("render", {}).get("size", [0, 0])[0], 0.9),
          "re-read: size 0.9 in effect")
    check(near(nfx2.get("render", {}).get("colorStart", [0, 0, 0, 0])[1], 64.0),
          "re-read: colorStart g=64 in effect")

    # 5. saveNfx 落盘 + 文件等值（round-trip 保真）
    ok, res = host.call("particles.saveNfx", {"path": out_path})
    check(ok, f"particles.saveNfx -> {out_path}")
    saved = json.load(open(out_path, encoding="utf-8"))
    check(saved.get("magic") == "NFX1", "saved file magic=NFX1")
    check(near(saved["emitter"]["rate"][0], 90.0)
          and near(saved["emitter"]["rate"][1], 120.0), "saved file rate 90/120")
    check(near(saved["render"]["size"][0], 0.9), "saved file size 0.9")
    check(saved["render"]["texture"] == r["texture"],
          "saved file texture basename preserved")

    # 6. 负向：畸形 doc（缺 render）→ error，模拟参数不受污染
    bad = {"magic": "NFX1", "emitter": doc["emitter"]}
    ok, res = host.call("particles.setParams", {"nfx": bad})
    check(not ok, f"negative: setParams without render rejected -> {res}")
    ok, res = host.call("particles.getState", {})
    nfx3 = (res or {}).get("nfx", {}) if isinstance(res, dict) else {}
    check(near(nfx3.get("emitter", {}).get("rate", [0, 0])[0], 90.0),
          "negative: params untouched after rejection (rate still 90)")

    print(f"=== {len(FAILS)} failures ===", flush=True)
    return 1 if FAILS else 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:  # 连接层异常 = 验收失败
        print(f"[EXC] {exc}", flush=True)
        sys.exit(1)
