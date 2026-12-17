import asyncio
import sys
import json
import time
from pathlib import Path

# ⚠️ 08-27 约定: Windows QProcess 管道下默认 GBK 输出, Qt fromUtf8 乱码; 强制 UTF-8。
try:
    sys.stdout.reconfigure(encoding='utf-8')
    # 10-04: stderr 也要设! C++ 侧用 QString::fromUtf8() 读 stderr，
    # 不设则中文日志输出成 "??" 完全不可读(实测: BLE 服务 denied 的原因说明全变问号)
    sys.stderr.reconfigure(encoding='utf-8')
except AttributeError:
    pass

# 09-03 (BLE 改建键配置): 复用同目录两个 worker 的成熟逻辑 ——
#   ble_led_worker: 多同名设备地址解析 / winrt 连接 / 特征发现框架 / 事件兼容;
#   config_worker : CONF 命令帧组装 / 43B WRITE payload / 52B READ 回包解析(单一事实源)。
# 这样 USB 与 BLE 两条通道的打包/解析永不漂移。
import ble_led_worker as blw
import config_worker as cw

# 固件 0xFF00 服务下的配置特征(16-bit SIG base 展开串, 与 ble_led_worker 的写法一致)
CFG_TX_UUID = "0000ff03-0000-1000-8000-00805f9b34fb"   # 写 CONF 命令帧
CFG_RX_UUID = "0000ff04-0000-1000-8000-00805f9b34fb"   # notify 回包帧

RESP_TIMEOUT = 6.0    # 每命令等回包超时(秒)。BLE 首次连接+服务发现慢, 放宽。
# 12-13 实测结论: write 和 notify 都会偶发卡 3~4s(两个环节都中招), 属于 WinRT
# BLE 链路层的周期性阻塞, 不是某一侧的软件 bug。曾试"0.8s 无 notify 就重发",
# 结果重发那一帧的 write 自己又卡 3.4s, TOTAL 反而 7.0s —— 已撤销, 不要再加。

# 单帧承载能力取决于协商后的 ATT MTU。Windows 客户端总是发起 MTU 交换,
# 固件侧 L2CAP ATT MTU 已由 proj.conf(CONFIG_BT_L2CAP_TX_MTU) 提到 340(09-07,
# 原 128 放不下 L 键扩展后的 277B 写帧 / 276B READ 回包):
#   Write Request 载荷上限 = MTU-3 = 337B >= 323B(命令帧, 10-04 EC 按压滚动扩展后),
#   notify 同为 337B >= 324B(READ 回包)。均为单帧。
# 10-05 固件已实现 EC 按压滚动(详见 config_worker.py 头部注释):
#   特征 max_len 同步 320->336, READ 回 324B / 写帧 323B, MTU=340(MTU-3=337) 均满足。
# 若实测 MTU 偏低(旧固件仍 128), 读长回包会失败 —— 需升级固件, 日志会打印 MTU。
MAX_FRAME = 336       # 固件特征 max_len(10-05 随 323B 写帧/324B READ 回包由 320 放宽; 预留)

g_resp_event = None    # asyncio.Event: 收到一帧 notify
g_resp_data = None     # 收到的字节
g_mtu = 0              # 09-06: 最近一次连接的协商 ATT MTU(0=探测失败)


def log(msg):
    print(msg, file=sys.stderr)
    sys.stderr.flush()


# 12-13: 读取耗时埋点。统一打到 stderr —— 上位机 LightMonitor/KeyConfigManager
# 会把 worker stderr 记进 %TEMP%/vibekey_studio.log（"Config stderr:" 行）。
# 用来区分"慢在上位机流程"还是"慢在蓝牙空口/设备"，避免盲改固定 sleep。
# 格式 TIMING <阶段>=<秒>，since 为 None 时从进程起点算累计。
_T0 = 0.0


def timing(label, since=None):
    now = time.monotonic()
    log("TIMING %s=%.3f" % (label, now - (_T0 if since is None else since)))
    return now


# 09-03 提速: 进程内缓存最近一次成功解析的设备地址(30s 内复用)。
# resolve_vibekey_address 每次都要跑 powershell Get-PnpDevice(0.5~1.5s),
# 连续读取时没必要重复枚举。
_cached_addr = None
_cached_addr_ts = 0.0


def cached_resolve():
    global _cached_addr, _cached_addr_ts
    addr = _cached_addr
    if not addr or (time.monotonic() - _cached_addr_ts) > 30.0:
        addr = None
    return addr


async def connect_cfg_chars():
    """连接 VibeKey 并返回 (dev, tx_ch, rx_ch, mtu)。tx=0xFF03(写命令),
    rx=0xFF04(notify 回包)。找不到返回 (None,)*4。"""
    from winrt.windows.devices.bluetooth import BluetoothLEDevice, BluetoothCacheMode
    global _cached_addr, _cached_addr_ts
    t = time.monotonic()
    addr = cached_resolve()
    if not addr:
        addr = await blw.resolve_vibekey_address()
        _cached_addr = addr
        _cached_addr_ts = time.monotonic()
    t = timing("resolve_addr", t)
    if not addr:
        log("ERROR: VibeKey not found in paired devices")
        return None, None, None, 0

    dev = await BluetoothLEDevice.from_bluetooth_address_async(addr)
    t = timing("open_device", t)
    if not dev:
        log("ERROR: cannot open device from address %s" % hex(addr))
        return None, None, None, 0
    # ★★ 12-13 试探式服务发现 —— 12-13 实测日志: gatt_ready_wait 稳定 1.2s,
    #   占典型读取 2.17s 的 56%, 而 disc_attempts 恒为 1(一次命中)。
    # 既然 pauseBleServe() 已【同步】等 serve 进程退干净(stopBleServe 里
    # waitForFinished(3000)), 加上本进程开头的 0.3s 前导, Windows 释放句柄
    # 的窗口已被覆盖, 再无条件死等 1.2s 是浪费。
    # 改为: 第 0 轮直接探; 只有第 0 轮失败才在第 1 轮前补等 1.2s。
    #
    # ⚠️ 为什么这次安全、而 10-04 那次"砍到 0.05s"翻车:
    #    10-04 是【无条件】砍掉等待、没有失败补等兜底 => serve 还没退干净时
    #    两个客户端同时发现 => 双方 AccessDenied。本版失败路径原样补等 1.2s,
    #    撞上释放窗口时行为与优化前完全一致, 安全边界没有放宽。
    #    若日志里 gatt_ready_wait 重新出现, 说明本机确实撞了窗口(不是 bug)。
    #
    # 09-05: 尝试 4→10 次 —— 设备端同一时刻只容一个 GATT 客户端做发现(并发发现
    # 返回 AccessDenied/空)。pauseBleServe 与本 worker 启动存在固有重叠(serve 要
    # 从发现循环里退出), 重试必须能熬过这个窗口; 中途一旦独占即可命中。
    tx = rx = None
    last_status = None   # 09-05: 记录最后一次特征发现状态, 失败时给出可执行提示
    t_disc = time.monotonic()
    for attempt in range(10):
        if attempt == 1:
            # 12-13: 第 0 轮试探失败 -> 补等 serve 退出窗口再重试(等同优化前)
            t_wait = time.monotonic()
            await asyncio.sleep(1.2)
            timing("gatt_ready_wait", t_wait)
        try:
            if attempt < 2:
                result = await blw.gatt_services(dev)
            else:
                # UNCACHED 刷新: OS GATT 缓存被污染(服务在/特征空)时的唯一自愈手段。
                # 09-05 起必须走 blw.gatt_services —— winrt 3.x 不再投影
                # get_gatt_services_async(mode) 重载(报 Invalid parameter count)。
                result = await blw.gatt_services(dev, uncached=True)
        except Exception as e:
            log("WARN: get_gatt_services_async failed (%s)" % e)
            await asyncio.sleep(0.5)   # 09-03: 释放窗口已由 0.6s 前导覆盖, 重试不必久等
            continue
        if not result or not result.services:
            await asyncio.sleep(0.5)
            continue
        for svc in result.services:
            svc_uuid = str(svc.uuid).lower().replace("-", "")
            if svc_uuid != blw.LED_SVC_UUID_16.replace("-", ""):
                continue
            chars = None
            for uncached in (False, True):
                try:
                    chars_result = await blw.gatt_characteristics(svc, uncached=uncached)
                except Exception:
                    continue
                if chars_result is not None:
                    last_status = int(chars_result.status)
                if chars_result and chars_result.characteristics:
                    chars = chars_result.characteristics
                    break
            if not chars:
                continue
            for ch in chars:
                u = str(ch.uuid).lower().replace("-", "")
                if u == CFG_TX_UUID.replace("-", ""):
                    tx = ch
                elif u == CFG_RX_UUID.replace("-", ""):
                    rx = ch
            if tx and rx:
                break
        if tx and rx:
            break
        await asyncio.sleep(0.3)
    timing("gatt_discovery", t_disc)
    log("TIMING disc_attempts=%d" % (attempt + 1))
    if not tx or not rx:
        # 09-05: status=3 = GattCommunicationStatus.AccessDenied —— 链路未加密,
        # 设备侧配对/密钥状态失效(服务在、电池服务等普通服务正常, 仅受保护服务
        # 被拒)。重启设备电源可恢复; 无效则需在 Windows 删除设备后重新配对。
        if last_status == 3:
            log("ERROR: cfg chars not found: BLE 链路未加密(AccessDenied), "
                "配对状态可能失效 —— 请先重启 VibeKey 电源重试; 无效则在 Windows "
                "蓝牙设置中删除 VibeKey-F3 后重新配对")
        else:
            log("ERROR: cfg chars not found (tx=%s rx=%s last_status=%s)"
                % (tx is not None, rx is not None, last_status))
        try:
            dev.close()
        except Exception:
            pass
        return None, None, None, 0

    # 实测协商 MTU(方案验证点): GattSession.max_pdu_size。
    # 09-06 修: winrt 3.x 的 from_device_id_async 需要 BluetoothDeviceId 对象,
    # 传字符串(dev.device_id)会抛异常 -> mtu 恒 0, 日志看不到真实协商值。
    global g_mtu
    mtu = 0
    try:
        from winrt.windows.devices.bluetooth.genericattributeprofile import GattSession
        session = await GattSession.from_device_id_async(dev.bluetooth_device_id)
        if session:
            mtu = int(session.max_pdu_size)
            session.close()
    except Exception as e:
        log("WARN: mtu probe failed: %s" % e)
        mtu = 0
    g_mtu = mtu
    log("DEBUG: cfg link up (mtu=%d)" % mtu)
    return dev, tx, rx, mtu


async def subscribe_rx(rx_ch, loop):
    """订阅 0xFF04 CCCD notify; 兼容新旧 winrt 事件 API(参照 ble_led_worker.diag)。"""
    from winrt.windows.devices.bluetooth.genericattributeprofile import (
        GattClientCharacteristicConfigurationDescriptorValue)

    def on_changed(sender, args):
        global g_resp_data
        try:
            from winrt.windows.storage.streams import DataReader
            reader = DataReader.from_buffer(args.characteristic_value)
            try:
                raw = reader.read_bytes(int(args.characteristic_value.length))
            except TypeError:
                n = int(args.characteristic_value.length)
                b = bytearray(n)
                reader.read_bytes(b)
                raw = bytes(b)
            if isinstance(raw, bytes):
                data = raw
            else:
                data = bytes(raw)
            g_resp_data = data
            loop.call_soon_threadsafe(g_resp_event.set)
        except Exception as e:
            log("WARN: notify parse err %s" % e)

    using_old = False
    try:
        rx_ch.value_changed += on_changed
    except AttributeError:
        rx_ch.add_value_changed(on_changed)
        using_old = True
    try:
        await rx_ch.write_client_characteristic_configuration_descriptor_async(
            GattClientCharacteristicConfigurationDescriptorValue.NOTIFY)
    except Exception as e:
        log("WARN: enable notify failed: %s" % e)
    return on_changed, using_old


async def _write_conf_frame(tx_ch, cmd_bytes):
    """把一帧 CONF 命令写到 0xFF03, 返回 (是否成功, 失败原因)。
    12-13: 从 do_cmd 抽出供幂等重发复用 —— 每次重发必须新建 DataWriter/buffer,
    复用 detach_buffer() 出来的 IBuffer 会被 WinRT 拒绝(Invalid parameter count)。"""
    from winrt.windows.devices.bluetooth.genericattributeprofile import (
        GattCommunicationStatus, GattWriteOption)
    from winrt.windows.storage.streams import DataWriter

    w = DataWriter()
    w.write_bytes(cmd_bytes)
    buf = w.detach_buffer()
    last = None
    for opt in (None, GattWriteOption.WRITE_WITH_RESPONSE, GattWriteOption.WRITE_WITHOUT_RESPONSE):
        try:
            if opt is None:
                res = await tx_ch.write_value_async(buf)
            else:
                res = await tx_ch.write_value_async(buf, opt)
            if res == GattCommunicationStatus.SUCCESS:
                return True, "ok"
            last = "status=%s" % res
        except Exception as e:
            last = "exc=%s" % e
    return False, last


async def do_cmd(tx_ch, cmd_bytes):
    """写一条 CONF 命令帧并等固件 notify 回包(每命令一帧)。返回回包字节或 None(超时/失败)。"""
    global g_resp_data
    g_resp_data = None
    g_resp_event.clear()
    t_cmd = time.monotonic()

    ok, last = await _write_conf_frame(tx_ch, cmd_bytes)
    if not ok:
        log("ERROR: cmd write failed (%s)" % last)
        return None
    t_write = timing("cmd_write", t_cmd)

    try:
        await asyncio.wait_for(g_resp_event.wait(), timeout=RESP_TIMEOUT)
    except asyncio.TimeoutError:
        log("ERROR: no notify response within %.1fs (mtu=%d)" % (RESP_TIMEOUT, g_mtu))
        return None
    timing("cmd_notify_wait", t_write)
    return g_resp_data


async def get_device_info(tx_ch):
    """INFO 命令一次返回固件版本/电量/激活槽(MODEL|FW_VERSION|bat|slot)。
    供取激活槽与透传版本号共用, 避免重复 query。"""
    resp = await do_cmd(tx_ch, cw.build_conf_frame(cw.CONF_CMD_INFO, 0))
    if not resp:
        return None
    try:
        text = resp.decode("utf-8", errors="replace")
    except Exception:
        return None
    return cw.parse_info_response(text)


async def get_active_slot(tx_ch):
    """INFO 命令拿当前激活蓝牙槽(1~3)。失败返回 0(调用方按槽1兜底)。"""
    info = await get_device_info(tx_ch)
    if info and 1 <= info.get("slot", 0) <= 3:
        return info["slot"]
    return 0


async def cmd_read(tx_ch, slot):
    """读指定槽(0~2)的 Flash 配置 —— 与 USB 语义一致, 无需设备切槽。
    配置存在每槽独立 4KB Flash 页, 固件可按任意槽读。"""
    resp = await do_cmd(tx_ch, cw.build_conf_frame(cw.CONF_CMD_READ, slot))
    if not resp:
        # 10-05: READ 回包 = 324B(EC 按压滚动扩展后, sizeof(key_config_storage_t))。
        # 若固件 ATT MTU < 327, 固件发不出这条通知(写命令本身成功, 但回包石沉大海) ——
        # 典型成因是固件工程丢了 proj.conf 的 CONFIG_BT_L2CAP_TX_MTU=340。
        log("ERROR: READ 回包未收到 —— 回包 324B 需固件 ATT MTU>=327 "
            "(实测协商 mtu=%d)。请确认固件 proj.conf 含 CONFIG_BT_L2CAP_TX_MTU=340 "
            "并删除固件 build 目录重新编译烧录" % g_mtu)
        return False
    try:
        cfg = cw.parse_read_response(resp)
    except ValueError as e:
        print("ERROR:%s" % e)
        return False
    print(json.dumps(cfg))
    print("DONE", flush=True)
    return True


async def cmd_write(tx_ch, config_path, slot):
    with open(config_path, "r") as f:
        config = json.load(f)
    try:
        payload = cw.build_write_payload(config)
    except ValueError as e:
        print("ERROR:%s" % e)
        return False
    frame = cw.build_conf_frame(cw.CONF_CMD_WRITE, slot, payload)
    resp = await do_cmd(tx_ch, frame)
    if not resp:
        return False
    if len(resp) >= 1 and resp[0] == 0x00:
        print("DONE", flush=True)
        return True
    print("ERROR:Device rejected config", flush=True)
    return False


async def cmd_copy(tx_ch, src_slot, dst_slot):
    """12-03: 把 src 槽的按键/功能配置复制到 dst 槽。

    槽位是帧头参数(各槽在 Flash 里独立), 因此整个复制过程**不用切设备槽**。
    解析/编码/合并规则全部复用 config_worker（cw），与 USB 通道行为一致。
    """
    async def read_slot(s):
        resp = await do_cmd(tx_ch, cw.build_conf_frame(cw.CONF_CMD_READ, s))
        if not resp:
            log("ERROR: READ 回包未收到 —— 回包需固件 ATT MTU>=327 (实测 mtu=%d)" % g_mtu)
            raise ValueError("no READ response for slot %d" % (s + 1))
        return cw.parse_read_response(resp)

    try:
        src = await read_slot(src_slot)
        dst = src if src_slot == dst_slot else await read_slot(dst_slot)
        payload = cw.build_write_payload(cw.merge_slot_config(src, dst))
    except ValueError as e:
        print("ERROR:%s" % e, flush=True)
        return False

    resp = await do_cmd(tx_ch, cw.build_conf_frame(cw.CONF_CMD_WRITE, dst_slot, payload))
    if not resp:
        return False
    if len(resp) >= 1 and resp[0] == 0x00:
        print("DONE", flush=True)
        return True
    print("ERROR:Device rejected config", flush=True)
    return False


async def cmd_reset(tx_ch, slot):
    resp = await do_cmd(tx_ch, cw.build_conf_frame(cw.CONF_CMD_RESET, slot))
    if not resp:
        return False
    if len(resp) >= 1 and resp[0] == 0x00:
        print("DONE", flush=True)
        return True
    print("ERROR:Device rejected reset", flush=True)
    return False


async def cmd_rgb(tx_ch, key_index, enabled, r, g, b, brightness):
    """C1/C2/C3 单键 RGB 实时预览（不落盘）—— 10-04 新增。

    与 USB 侧 config_worker.py 的 conf_rgb() 完全对应（同一 CONF_CMD_RGB_APPLY 帧），
    固件 dfu_device.c 一视同仁处理，不区分 USB/BLE。
    ⚠️ 此前本 worker 只有 read/write/reset（无 rgb）⇒ 蓝牙通道下按"亮/灭"毫无反应，
    而 USB 通道正常。这是"按亮灭固件无反应"的根因（10-04 真机确认通道=蓝牙）。
    """
    import struct
    payload = struct.pack("BBBBBB", key_index & 0xFF, enabled & 0xFF,
                          r & 0xFF, g & 0xFF, b & 0xFF, brightness & 0xFF)
    resp = await do_cmd(tx_ch, cw.build_conf_frame(cw.CONF_CMD_RGB_APPLY, 0, payload))
    if not resp:
        print("ERROR:no response from device (cmd not delivered?)", flush=True)
        return False
    if len(resp) >= 1 and resp[0] == 0x00:
        # 10-04: 固件改为回 2 字节 [0]=0x00 已受理 [1]=实际生效的限幅后亮度。
        # 打印出来便于确认"命令真的到了 + 限幅真的生效"，而不是只看到笼统的 DONE。
        eff = resp[1] if len(resp) >= 2 else -1
        print("DONE eff_bri=%d" % eff, flush=True)
        return True
    print("ERROR:Device rejected RGB command (code=%s len=%d)"
          % (resp[0] if resp else "none", len(resp)), flush=True)
    return False


async def main():
    global g_resp_event, _T0
    _T0 = time.monotonic()
    if len(sys.argv) < 2:
        print("ERROR:Usage: ble_config_worker.py read|write|reset|copy|rgb [args...] [slot]")
        return 1
    cmd = sys.argv[1]
    if cmd == "write":
        # 09-03 修: 之前 < 3 在主入口已 return 1, write 分支单独检查 config_path 即可
        if len(sys.argv) < 3:
            print("ERROR:Usage: ble_config_worker.py write <config.json> [slot]")
            return 1
    elif cmd == "rgb":
        # 10-04 新增: rgb <key_index> <enabled> <r> <g> <b> <brightness>
        if len(sys.argv) < 8:
            print("ERROR:Usage: ble_config_worker.py rgb <key> <on> <r> <g> <b> <bri>")
            return 1
    elif cmd == "copy":
        # 12-03 新增: copy <src_slot> <dst_slot>  (槽号 0~2)
        if len(sys.argv) < 4:
            print("ERROR:Usage: ble_config_worker.py copy <src_slot> <dst_slot>")
            return 1
    elif cmd not in ("read", "reset"):
        print("ERROR:Unknown command: %s" % cmd)
        return 1

    # read/reset: 参数2 可带 slot; write: 参数2=json, 参数3=slot
    # rgb(10-04): 参数2~7 = key,on,r,g,b,bri —— **没有 slot**，所以必须跳过，
    #            否则会把 key_index("0") 当成 slot，后面白跑一轮 INFO/slot 解析。
    slot_arg = None
    config_path = None
    if cmd == "write":
        config_path = sys.argv[2]
        if len(sys.argv) >= 4:
            slot_arg = sys.argv[3]
    elif cmd not in ("rgb", "copy"):
        if len(sys.argv) >= 3:
            slot_arg = sys.argv[2]

    loop = asyncio.get_event_loop()
    g_resp_event = asyncio.Event()
    # 09-03 提速: serve 干净退出后 Windows 释放连接 ~0.5s, 而连接内部还有
    # resolve(缓存 0.2s) + 0.4s GATT 就绪才做发现, 前导 0.3s 足够; 撞窗口由
    # connect_cfg_chars 多轮重试(0.5s 间隔)兜底。
    await asyncio.sleep(0.3)
    timing("lead_sleep")
    dev, tx_ch, rx_ch, mtu = await connect_cfg_chars()
    timing("connect_total")
    if tx_ch is None or rx_ch is None:
        return 1
    try:
        on_changed, using_old = await subscribe_rx(rx_ch, loop)

        # 槽位解析前置(12-13)：显式槽(0~2)的 read/write/reset 不再发 INFO。
        # INFO 只提供两样东西：① VERSION 展示 ② slot_arg=0xFF 时的当前激活槽。
        # 手动点槽读取两样都用不到，而实测 INFO 的 notify 偶发 3.375s
        # (BLE 连接事件/sniff 窗口，非设备组包慢)，留在切槽关键路径上就是
        # 用户说的"切槽读取有时候慢"。VERSION 在连接后的自动读(0xFF)里
        # 已经上报过一次，跳过不会让状态栏版本消失。
        # 10-04: rgb 预览无槽参数，copy 两槽均显式 —— 整段跳过槽解析，
        #        否则会把 key_index("0") 当槽号，白跑一轮 INFO。
        slot_val = 0xFF
        if cmd not in ("rgb", "copy"):
            try:
                slot_val = int(slot_arg) if slot_arg is not None else 0xFF
            except ValueError:
                slot_val = 0xFF
        explicit_slot = 0 <= slot_val <= 2

        # ⚠️ info 必须**无条件**先赋值 None 再按需填充 —— 下方的自动读分支会访问 info，
        #    若只在条件里赋值，跳过 INFO 的路径会抛 UnboundLocalError(10-04 实测踩过)。
        info = None
        if cmd not in ("rgb", "copy") and not explicit_slot:
            t_info = time.monotonic()
            info = await get_device_info(tx_ch)
            timing("INFO_roundtrip", t_info)
            if info and info.get("version"):
                print("VERSION %s" % info["version"], flush=True)
        elif explicit_slot:
            # 便于实测日志确认真的绕开了 INFO（而不是换了台设备恰好快）
            log("SKIP INFO (explicit slot=%d)" % (slot_val + 1))

        # 10-04: rgb 与槽无关，**整段跳过** slot 解析（否则既白等 INFO、又多打 "SLOT n"，
        # 而且 slot 解析会访问 info，rgb 路径根本没取过 info ⇒ UnboundLocalError）。
        if cmd == "rgb":
            ok = await cmd_rgb(tx_ch,
                               int(sys.argv[2]), int(sys.argv[3]),
                               int(sys.argv[4]), int(sys.argv[5]),
                               int(sys.argv[6]), int(sys.argv[7]))
        elif cmd == "copy":
            # 12-03: 复制槽位 —— 两个槽号都是显式参数, 不需要"当前激活槽"逻辑
            ok = await cmd_copy(tx_ch, int(sys.argv[2]), int(sys.argv[3]))
        else:
            # 09-03 槽语义(与 USB 完全一致, 配置在各槽独立 Flash 页, 无需设备切槽):
            #   slot 参数 = 0~2 -> 直接读写该槽(手动点槽 tab / 读取按钮, 尊重用户选择,
            #                 不输出 SLOT, 不弹回; 12-13 起连 INFO 也不再发);
            #   slot 缺失或 0xFF   -> 先 INFO 拿"当前激活槽"再操作(连接自动读用,
            #                 顺带输出 "SLOT n" 供 C++ 同步 UI 到当前生效槽)。
            if explicit_slot:
                slot = slot_val
            else:
                # 09-05 修: INFO 回包的激活槽是 1~3(1-based), 而帧头 slot 是 0~2
                # (0-based, build_conf_frame 注释: slot 0~2=槽1~3)。原实现把 1~3
                # 直接透传进帧头, 导致自动读(0xFF 路径)永远错位: 激活槽1→读槽2,
                # 激活槽2→读槽3, 激活槽3→帧头3越界被固件回落槽1; INFO 解析失败
                # 兜底 slot=1 同样错读槽2。表现即"蓝牙连上自动读的第一次, 显示的
                # 不是当前激活槽的配置"(手动点槽读走 0~2 分支不受影响)。
                if info and 1 <= info.get("slot", 0) <= 3:
                    slot = info["slot"] - 1
                else:
                    slot = 0     # 兜底槽1
                    log("WARN: INFO slot parse failed, fallback slot=1")
                print("SLOT %d" % (slot + 1), flush=True)   # 输出保持 1~3, 供 C++ 同步 UI

            t_op = time.monotonic()
            if cmd == "read":
                ok = await cmd_read(tx_ch, slot)
            elif cmd == "write":
                ok = await cmd_write(tx_ch, config_path, slot)
            else:
                ok = await cmd_reset(tx_ch, slot)
            timing("OP_%s" % cmd.upper(), t_op)

        try:
            if using_old:
                rx_ch.remove_value_changed(on_changed)
            else:
                rx_ch.value_changed -= on_changed
        except Exception:
            pass
        timing("TOTAL")
        return 0 if ok else 1
    finally:
        try:
            dev.close()
        except Exception:
            pass


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
