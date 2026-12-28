#!/usr/bin/env python3
"""假装是一台插在 USB 口上的 Mac，用来在没有车也没有线的情况下测试 src/mac/mac_usb_link.cpp。

通过 Linux 的 USB/IP 虚拟主机控制器（vhci_hcd）插入一个 05ac:1905 设备，带两组和真机一样的 NCM 接口
（控制接口没有端点）。第一组接口连到本机的 TAP 网卡 mac0，内核协议栈就扮演 Mac 的网络；
监听 0.0.0.0:47111，把连接转发到车机的 fe80::2，这样真正的 CarDisplay 也能从这条“线”走。

警告：只能在用完即弃的虚拟机里运行。车机代码断开时会取消未完成的 USB 请求，实测 Linux 6.10
（Docker Desktop 自带的内核）的 vhci_hcd 会因此崩溃，整台虚拟机连同里面所有容器一起停掉。

需要 root、vhci_hcd 和 /dev/net/tun。用法：fake_mac_usb.py --disposable-vm [秒数]，时间到就“拔线”。
"""
import fcntl
import os
import socket
import struct
import subprocess
import sys
import threading
import time

PORT = 47110
HOST_MAC = "024350AABB01"  # 描述符里给主机（车机）用的地址
VHCI = "/sys/devices/platform/vhci_hcd.0"


def interface_group(ctrl, ep, mac_string):
    data = ctrl + 1
    d = bytes([9, 4, ctrl, 0, 0, 0x02, 0x0D, 0, 0])
    d += bytes([5, 0x24, 0x00, 0x10, 0x01]) + bytes([5, 0x24, 0x06, ctrl, data])
    d += struct.pack("<BBBBIHHB", 13, 0x24, 0x0F, mac_string, 0, 1514, 0, 0)
    d += bytes([6, 0x24, 0x1A, 0x00, 0x01, 0])
    d += bytes([9, 4, data, 0, 0, 0x0A, 0, 1, 0]) + bytes([9, 4, data, 1, 2, 0x0A, 0, 1, 0])
    d += struct.pack("<BBBBHB", 7, 5, 0x80 | ep, 2, 512, 0) + struct.pack("<BBBBHB", 7, 5, ep, 2, 512, 0)
    return d


DEVICE = struct.pack("<BBHBBBBHHHBBBB", 18, 1, 0x0200, 0, 0, 0, 64, 0x05AC, 0x1905, 0x1406, 1, 2, 3, 1)
_body = interface_group(0, 1, 4) + interface_group(2, 2, 5)
CONFIG = struct.pack("<BBHBBBBB", 9, 2, 9 + len(_body), 4, 1, 0, 0xC0, 0) + _body
STRINGS = {1: "Apple Inc.", 2: "Mac", 3: "FAKE0001", 4: HOST_MAC, 5: "024350AABB02"}


class FakeMac:
    def __init__(self):
        self.sock, self.kernel_end = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
        self.tx_lock = threading.Lock()
        self.lock = threading.Lock()
        self.reads = []  # 主机等着收数据的 URB：(序号, 长度)
        self.frames = []
        self.alt = 0
        self.sequence = 0
        self.requests = []
        self.tap = os.open("/dev/net/tun", os.O_RDWR)
        fcntl.ioctl(self.tap, 0x400454CA, struct.pack("16sH", b"mac0", 0x0002 | 0x1000))  # TAP | NO_PI
        subprocess.run(["ip", "link", "set", "mac0", "up"], check=True)

    def attach(self):
        with open(f"{VHCI}/attach", "w") as f:
            f.write(f"0 {self.kernel_end.fileno()} 65538 3")  # 端口 0，High Speed

    def detach(self):
        with open(f"{VHCI}/detach", "w") as f:
            f.write("0")

    def reply(self, seq, status, data=b"", length=None):
        head = struct.pack(">IIIIIiIIII8x", 3, seq, 0, 0, 0, status, len(data) if length is None else length, 0, 0, 0)
        with self.tx_lock:
            self.sock.sendall(head + data)

    def read_exact(self, n):
        out = b""
        while len(out) < n:
            part = self.sock.recv(n - len(out))
            if not part:
                raise EOFError
            out += part
        return out

    def control(self, setup, data):
        kind, request, value, index, length = struct.unpack("<BBHHH", setup)
        self.requests.append((kind, request, value, index))
        if (kind, request) == (0x80, 6):
            what, n = value >> 8, value & 0xFF
            if what == 1:
                return DEVICE[:length]
            if what == 2:
                return CONFIG[:length]
            if what == 3:
                s = b"\x09\x04" if n == 0 else STRINGS.get(n, "").encode("utf-16-le")
                return (bytes([len(s) + 2, 3]) + s)[:length]
            return None
        if (kind, request) == (0xA1, 0x80):  # GET_NTB_PARAMETERS，上限故意大于 64 KiB
            return struct.pack("<HHIHHHHIHHHH", 28, 1, 131072, 4, 0, 4, 0, 65536, 4, 0, 4, 0)[:length]
        if (kind, request) == (0x01, 11):  # SET_INTERFACE
            if index == 1:
                self.alt = value
                print(f"网卡{'启用' if value else '停用'}", flush=True)
            return b""
        if (kind, request) in ((0x00, 9), (0x21, 0x86), (0x02, 1), (0x00, 5)):
            return b""
        if (kind, request) == (0x80, 0):
            return b"\x01\x00"
        return None  # 其余的一律拒绝（STALL），例如可选的包过滤

    def serve(self):
        try:
            while True:
                head = self.read_exact(48)
                command, seq, _, direction, ep = struct.unpack(">IIIII", head[:20])
                if command == 2:  # UNLINK
                    target = struct.unpack(">I", head[20:24])[0]
                    with self.lock:
                        found = any(s == target for s, _ in self.reads)
                        self.reads = [r for r in self.reads if r[0] != target]
                    with self.tx_lock:
                        self.sock.sendall(struct.pack(">IIIIIi24x", 4, seq, 0, 0, 0, -104 if found else 0))
                    continue
                length = struct.unpack(">I", head[24:28])[0]
                data = self.read_exact(length) if direction == 0 and length else b""
                if ep == 0:
                    out = self.control(head[40:48], data)
                    if out is None:
                        self.reply(seq, -32)
                    elif direction:
                        self.reply(seq, 0, out)
                    else:
                        self.reply(seq, 0, length=length)
                elif direction:
                    with self.lock:
                        self.reads.append((seq, length))
                    self.pump()
                else:
                    self.from_car(data)
                    self.reply(seq, 0, length=length)
        except (EOFError, OSError):
            pass

    def from_car(self, ntb):
        assert ntb[:4] == b"NCMH", ntb[:16]
        total, at = struct.unpack("<HH", ntb[8:12])
        assert total == len(ntb), (total, len(ntb))
        while at:
            size, following = struct.unpack("<HH", ntb[at + 4:at + 8])
            for i in range(at + 8, at + size, 4):
                start, n = struct.unpack("<HH", ntb[i:i + 4])
                if not start or not n:
                    break
                os.write(self.tap, ntb[start:start + n])
            at = following

    def from_mac(self):
        while True:
            frame = os.read(self.tap, 2000)
            if self.alt:
                with self.lock:
                    if len(self.frames) < 2000:
                        self.frames.append(frame)
                self.pump()

    def pump(self):
        """像真机一样，把积压的多个以太网帧合成一个 NTB。"""
        with self.lock:
            if not self.reads or not self.frames:
                return
            seq, limit = self.reads.pop(0)
            batch, size = [], 12
            while self.frames and len(batch) < 40 and size + len(self.frames[0]) + 4 * (len(batch) + 4) + 12 < min(limit, 65000):
                frame = self.frames.pop(0)
                batch.append(frame)
                size += (len(frame) + 3) & ~3
            table = size
            pointers, body, at = b"", b"", 12
            for frame in batch:
                pointers += struct.pack("<HH", at, len(frame))
                padded = frame + b"\0" * (-len(frame) % 4)
                body += padded
                at += len(padded)
            ndp = b"NCM0" + struct.pack("<HH", 8 + len(pointers) + 4, 0) + pointers + b"\0" * 4
            head = b"NCMH" + struct.pack("<HHHH", 12, self.sequence & 0xFFFF, 12 + len(body) + len(ndp), table)
            self.sequence += 1
        self.reply(seq, 0, head + body + ndp)


def forward():
    listener = socket.create_server(("0.0.0.0", PORT + 1))
    scope = socket.if_nametoindex("mac0")

    def copy(a, b):
        try:
            while data := a.recv(65536):
                b.sendall(data)
        except OSError:
            pass
        for s in (a, b):
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    while True:
        client, _ = listener.accept()
        client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        car = socket.socket(socket.AF_INET6)
        car.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        car.settimeout(3)
        try:
            car.connect(("fe80::2", PORT, 0, scope))
        except OSError as e:
            print("连不上 fe80::2:", e, flush=True)
            client.close()
            continue
        car.settimeout(None)
        print("已经由“数据线”连上 fe80::2", flush=True)
        for a, b in ((client, car), (car, client)):
            threading.Thread(target=copy, args=(a, b), daemon=True).start()


if __name__ == "__main__":
    if sys.argv[1:2] != ["--disposable-vm"]:
        sys.exit("可能让内核崩溃，只能在用完即弃的虚拟机里运行；确认后加上 --disposable-vm")
    mac = FakeMac()
    for job in (mac.serve, mac.from_mac, forward):
        threading.Thread(target=job, daemon=True).start()
    mac.attach()
    print("已插入", flush=True)
    time.sleep(float(sys.argv[2]) if len(sys.argv) > 2 else 3600)
    mac.detach()
    print("已拔出；控制请求:", sorted({(hex(k), hex(r)) for k, r, *_ in mac.requests}), flush=True)
    time.sleep(0.5)
