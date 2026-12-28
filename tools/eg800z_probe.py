#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
EG800Z-CN 裸机验证探针

用法：
    pip install pyserial
    python eg800z_probe.py                 # 自动列出串口，让你选
    python eg800z_probe.py COM5            # 直接指定
    python eg800z_probe.py COM5 --step net # 只跑到网络这一步

设计原则：
  1. 每条指令都打印 [TX] / [RX]，失败会告诉你卡在哪一条
  2. 不会自动改模块配置（不碰 AT+IPR / AT+CFUN=0 之类）
  3. 透传测试单独用 manual 模式，因为要算静默时间，自动化反而容易出错
"""

import sys
import time
import argparse

try:
    import serial
    from serial.tools import list_ports
except ImportError:
    print("缺少 pyserial，请先执行：  pip install pyserial")
    sys.exit(1)


BAUD = 115200
READ_TIMEOUT = 1.0
LONG_TIMEOUT = 35.0     # QIACT / QIOPEN 可能要几十秒

# 电信普通卡 APN；物联网卡请改成卡商给的
APN = "ctnet"
# 你的后端
SERVER_IP = "47.116.107.124"
SERVER_PORT = 1883
# 公开 echo 服务，用来验证双向收发
ECHO_HOST = "tcpbin.com"
ECHO_PORT = 4242


class Probe:
    def __init__(self, port, baud=BAUD):
        self.ser = serial.Serial(port, baud, timeout=0.2)
        self.log = []

    def close(self):
        if self.ser.is_open:
            self.ser.close()

    # ---------- 底层收发 ----------

    def _read_all(self, wait):
        """在 wait 秒内尽量把串口缓冲区读空"""
        buf = b""
        end = time.time() + wait
        while time.time() < end:
            chunk = self.ser.read(256)
            if chunk:
                buf += chunk
                end = time.time() + 0.25   # 收到数据就再续一点时间
        return buf.decode("utf-8", errors="replace")

    def cmd(self, text, wait=READ_TIMEOUT, expect="OK", show=True):
        """发一条 AT 指令，返回 (是否命中期望, 完整回显)"""
        self.ser.reset_input_buffer()
        line = text + "\r\n"
        self.ser.write(line.encode())
        time.sleep(0.05)
        resp = self._read_all(wait)
        ok = (expect in resp) if expect else True
        if show:
            mark = "OK " if ok else "!! "
            print(f"{mark}[TX] {text}")
            for r in resp.strip().splitlines():
                print(f"      [RX] {r}")
            if not resp.strip():
                print("      [RX] <无返回>")
        self.log.append((text, resp, ok))
        return ok, resp

    def wait_urc(self, keyword, timeout=LONG_TIMEOUT):
        """等一个主动上报（URC），比如 +QIOPEN: / CONNECT"""
        buf = b""
        end = time.time() + timeout
        while time.time() < end:
            chunk = self.ser.read(256)
            if chunk:
                buf += chunk
                if keyword.encode() in buf:
                    break
        text = buf.decode("utf-8", errors="replace")
        return keyword in text, text

    # ---------- 各阶段 ----------

    def step_at(self):
        print("\n===== 阶段 1：AT 通道 =====")
        if not self.cmd("AT")[0]:
            print("""
[诊断] AT 没返回，按顺序检查：
  1. 串口助手/本脚本的波特率是不是 115200
  2. 发送结尾是不是 \\r\\n
  3. TX/RX 是否接反
  4. 是否共地
  5. 模块是否已开机（有没有打印 RDY）
""")
            return False
        for c in ["ATE0", "ATI", "AT+CGMM", "AT+CPIN?", "AT+CFUN?"]:
            self.cmd(c, wait=2.0, expect=None)
        return True

    def step_sim(self):
        print("\n===== 阶段 2：SIM 与网络注册 =====")
        ok, r = self.cmd("AT+CPIN?", expect="READY")
        if not ok:
            print("[诊断] SIM 未就绪。常见：+CME ERROR: 10 表示没插卡；SIM PIN 表示有 PIN 锁")
            return False
        self.cmd("AT+QCCID", expect=None)
        ok, r = self.cmd("AT+CSQ", expect="+CSQ")
        if "+CSQ: 99" in r:
            print("[诊断] CSQ=99 表示无信号：天线没接好，或不在服务区")
        self.cmd("AT+QCSQ", expect=None)
        self.cmd("AT+CEREG=1")
        # 最多等 40 秒注册
        print("  ... 等待网络注册（最多 40 秒）")
        for i in range(8):
            ok, r = self.cmd("AT+CEREG?", wait=1.5, expect=None, show=False)
            print(f"  第 {i+1} 次查询 CEREG: {r.strip().replace(chr(13),'').replace(chr(10),' ')}")
            if ",1" in r or ",5" in r:
                print("  ✓ 已注册")
                break
            time.sleep(4)
        else:
            print("[诊断] 40 秒仍未注册，查：天线、卡的激活状态、模块是否 CN 版本")
            return False
        self.cmd("AT+COPS?", expect=None)
        self.cmd("AT+CGATT?", expect=None)
        self.cmd("AT+QNWINFO", expect=None)
        return True

    def step_data(self):
        print("\n===== 阶段 3：PDP 激活 =====")
        self.cmd(f'AT+QICSGP=1,1,"{APN}","","",0')
        print("  ... 激活 PDP，可能要 10~30 秒")
        ok, r = self.cmd("AT+QIACT=1", wait=LONG_TIMEOUT, expect="OK")
        if not ok:
            print("[诊断] QIACT 失败：确认 APN 是否正确（物联网卡要用专用 APN）")
            return False
        self.cmd("AT+QIACT?", expect=None)
        self.cmd("AT+CGPADDR=1", expect=None)
        return True

    def step_tcp(self):
        print("\n===== 阶段 4：TCP 连通性 =====")
        print(f"  4.A 连公开 echo 服务 {ECHO_HOST}:{ECHO_PORT}")
        self.cmd("AT+QICLOSE=0", expect=None, show=False)
        ok, r = self.cmd(f'AT+QIOPEN=1,0,"TCP","{ECHO_HOST}",{ECHO_PORT},0,0',
                         wait=LONG_TIMEOUT, expect="OK")
        if ok:
            got, urc = self.wait_urc("+QIOPEN:", 15)
            print(f"      [URC] {urc.strip()}")
            if "+QIOPEN: 0,0" in urc:
                print("  ✓ TCP 建立成功")
                self.cmd("AT+QISEND=0,5", expect=">")
                self.ser.write(b"hello")
                resp = self._read_all(2.5)
                print(f"      [RX] {resp.strip()}")
                if "echo" in resp.lower() or "hello" in resp.lower():
                    print("  ✓ 双向收发成功")
            else:
                print("  连接失败，看错误码")
        self.cmd("AT+QICLOSE=0", expect=None)

        print(f"\n  4.B 连你的后端 {SERVER_IP}:{SERVER_PORT}")
        self.cmd("AT+QICLOSE=1", expect=None, show=False)
        ok, r = self.cmd(f'AT+QIOPEN=1,1,"TCP","{SERVER_IP}",{SERVER_PORT},0,0',
                         wait=LONG_TIMEOUT, expect="OK")
        if ok:
            got, urc = self.wait_urc("+QIOPEN:", 15)
            print(f"      [URC] {urc.strip()}")
            if "+QIOPEN: 1,0" in urc:
                print("  ✓ 后端可达（这条链路没问题）")
            else:
                print("  后端不可达，检查服务器防火墙 / EMQX 是否在跑")
        # 立刻关掉，别往 MQTT 端口乱发数据
        self.cmd("AT+QICLOSE=1", expect=None)
        return True

    def step_mqtt(self):
        print("\n===== 阶段 5：MQTT =====")
        self.cmd("AT+QMTCLOSE=0", expect=None, show=False)
        ok, r = self.cmd(f'AT+QMTOPEN=0,"{SERVER_IP}",{SERVER_PORT}',
                         wait=LONG_TIMEOUT, expect="OK")
        if not ok:
            return False
        got, urc = self.wait_urc("+QMTOPEN:", 15)
        print(f"      [URC] {urc.strip()}")
        if "+QMTOPEN: 0,0" not in urc:
            return False

        client_id = f"stm32_probe_{int(time.time()) % 100000}"
        ok, r = self.cmd(f'AT+QMTCONN=0,"{client_id}"', wait=LONG_TIMEOUT, expect="OK")
        if ok:
            got, urc = self.wait_urc("+QMTCONN:", 15)
            print(f"      [URC] {urc.strip()}")

        payload = b"hello world"
        ok, r = self.cmd(f'AT+QMTPUBEX=0,0,0,0,"test/topic",{len(payload)}',
                         expect=">")
        if ok:
            self.ser.write(payload)
            got, urc = self.wait_urc("+QMTPUBEX:", 10)
            print(f"      [URC] {urc.strip()}")
            if "+QMTPUBEX: 0,0,0" in urc:
                print("  ✓ 发布成功，去 EMQX 后台看 test/topic 有没有这条消息")

        self.cmd("AT+QMTDISC=0", expect=None)
        self.cmd("AT+QMTCLOSE=0", expect=None)
        return True

    # ---------- 报告 ----------

    def report(self):
        print("\n===== 汇总 =====")
        total = len(self.log)
        failed = [t for t, r, ok in self.log if not ok]
        print(f"共执行 {total} 条，失败 {len(failed)} 条")
        if failed:
            print("失败清单：")
            for t in failed:
                print("  -", t)


def pick_port():
    ports = list(list_ports.comports())
    if not ports:
        print("没找到任何串口。检查 USB 线（要是数据线）、驱动是否装好。")
        sys.exit(1)
    print("可用串口：")
    for i, p in enumerate(ports):
        print(f"  [{i}] {p.device}  {p.description}")
    idx = input("选一个（回车默认 0）：").strip() or "0"
    return ports[int(idx)].device


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("port", nargs="?", help="串口号，如 COM5")
    ap.add_argument("--step", default="all",
                    choices=["all", "at", "net", "data", "tcp", "mqtt"],
                    help="只跑到某一步")
    args = ap.parse_args()

    port = args.port or pick_port()
    print(f"打开 {port} @ {BAUD} 8N1")

    p = Probe(port)
    time.sleep(0.3)
    p.ser.reset_input_buffer()
    # 先敲个回车，把可能残留的半截命令行冲掉
    p.ser.write(b"\r\n")
    time.sleep(0.3)
    p.ser.reset_input_buffer()

    try:
        if args.step in ("all", "at"):
            if not p.step_at():
                return
        if args.step in ("all", "net"):
            if not p.step_sim():
                return
        if args.step in ("all", "data"):
            if not p.step_data():
                return
        if args.step in ("all", "tcp"):
            p.step_tcp()
        if args.step in ("all", "mqtt"):
            p.step_mqtt()
    except KeyboardInterrupt:
        print("\n用户中断")
    finally:
        p.report()
        p.close()
        print("\n透传（QIOPEN 第7参数=2 / +++ 退出）建议手动在串口助手里做，")
        print("因为要精确控制前后 1 秒静默，自动化反而容易踩坑。")


if __name__ == "__main__":
    main()
