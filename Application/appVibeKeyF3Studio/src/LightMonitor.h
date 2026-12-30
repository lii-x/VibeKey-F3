#ifndef LIGHTMONITOR_H
#define LIGHTMONITOR_H

#include <QObject>
#include <QProcess>
#include <QTimer>
#include <QElapsedTimer>
#include "PortDetector.h"

class LightMonitor : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool bleConnected READ bleConnected NOTIFY bleConnectedChanged)
    Q_PROPERTY(QString bleDeviceName READ bleDeviceName NOTIFY bleDeviceNameChanged)
    /* 蓝牙连接时通过 CONF INFO 命令透传的固件版本号(与 USB 的 deviceVersion 同源);
     * 空串表示未知/未取到。供连接状态显示拼接 "vX.Y.Z"。 */
    Q_PROPERTY(QString bleDeviceVersion READ bleDeviceVersion NOTIFY bleDeviceVersionChanged)
    /* 当前发送通道：ble=蓝牙已连走蓝牙；usb=蓝牙未连走 USB；none=两者都无 */
    Q_PROPERTY(QString channel READ channel NOTIFY channelChanged)
    /* 蓝牙连接时通过 BLE Battery Service 读到的电量；<0 表示未知/未读成功 */
    Q_PROPERTY(int bleBatteryPercent READ bleBatteryPercent NOTIFY bleBatteryPercentChanged)
    /* ★ 蓝牙诊断状态 —— 回答"看不到设备到底卡在哪"，用于给出**针对性**引导。
     *   空串     = 未知（还没探测过 / 非 macOS）
     *   "found"  = 设备正在广播但系统没连 -> 多半没配对 / 槽位不匹配
     *   "absent" = 附近没有设备在广播 -> 设备睡了（按键唤醒）或没开机
     *   "paired" = 本机有配对记录但当前未连接 -> 去系统蓝牙点连接
     *   "slot"   = 本机配对的是另一个蓝牙地址（设备停在别的槽位）-> 按 C 键切槽
     *   "busy"   = 系统显示已连接，但配置通道拿不到 -> 配对记录异常，需重新配对
     *   "btoff"  = 这台 Mac 的蓝牙已关闭
     *   "noperm" = 扫描被系统拦截（蓝牙权限未授予）-> 去隐私设置授权
     * 只有 macOS 的 probe 会给出非空值；其余平台恒为空，UI 据空串隐藏提示。 */
    Q_PROPERTY(QString bleDiagnostic READ bleDiagnostic NOTIFY bleDiagnosticChanged)

public:
    explicit LightMonitor(QObject *parent = nullptr);
    ~LightMonitor();

    bool bleConnected() const { return m_bleConnected; }
    QString bleDeviceName() const { return m_bleDeviceName; }
    QString bleDeviceVersion() const { return m_bleDeviceVersion; }
    void setBleDeviceVersion(const QString &v);   /* 09-03: 由 KeyConfigManager 解析 BLE worker 的 VERSION 行设置 */
    QString channel() const { return m_channel; }
    int bleBatteryPercent() const { return m_bleBatteryPercent; }
    QString bleDiagnostic() const { return m_bleDiagnostic; }

    Q_INVOKABLE void sendState(int state);
    Q_INVOKABLE void setPortName(const QString &port);
    Q_INVOKABLE void refreshBle();
    /* 12-19: 配置 worker(BLE) 操作失败后立刻校正连接态 —— 不等 10s 轮询/2 次去抖，
     * 避免设备已断连、界面还停在"已连接"。若 serve 仍握着权威链路则跳过。 */
    void forceCheckBleNow();
    /* ★ macOS 深度诊断：已连接列表查不到时主动扫描，区分
     *   "设备在广播但没配对" 与 "设备压根不在附近"。
     * 低频调用（用户点刷新 / 首次发现连不上），**不要**进常规轮询 ——
     * 一次扫描要 8s，塞进轮询会堆积。 */
    Q_INVOKABLE void probeBleDiagnostics();
    /* macOS：打开系统“蓝牙”设置页，引导用户先把设备配对/连接。
     * macOS 的 CoreBluetooth 只暴露系统已连接的外设，App 本身无法发起配对。 */
    Q_INVOKABLE void openBluetoothSettings();
    /* macOS：打开「隐私与安全性 → 蓝牙」权限页。
     * 用途：诊断出 noperm（扫描被 TCC 拦截）时，直接把用户送到授权开关，
     * 而不是让他自己去系统设置里翻。 */
    Q_INVOKABLE void openBluetoothPrivacySettings();
    /* macOS：按**当前**诊断结论把用户送到对应的系统面板。
     * 为什么不放在 QML 里判断：probe 是异步的（8~25s），QML 里
     * `probeBleDiagnostics(); if (bleDiagnostic === ...)` 读到的永远是
     * **上一次**的结论 —— 第一次点"点此授权"会什么都不打开。
     * 这里由 C++ 直接读 m_bleDiagnostic 分派，语义明确、不依赖时序。 */
    Q_INVOKABLE void openDiagnosticSettings();
    /* 注入共享的设备探测器，用于蓝牙未连接时走 USB 发送 */
    void setPortDetector(PortDetector *detector);

    /* 09-03 (BLE 改建键配置): Windows 同一 BLE 设备的 GATT 连接同时只允许一个
     * 客户端进程 —— 常驻 serve 占着连接时, 配置 worker 第二个进程的服务发现会
     * 失败(E_INVALIDARG/空服务表)。故 BLE 配置操作前暂停 serve(独占连接),
     * 操作完成后再恢复。只停/启 serve 进程, 不动 m_bleConnected/channel 状态。 */
    void pauseBleServe();
    void resumeBleServe();

    /* ★ 10-04: 通过**常驻 BLE serve 连接**下发单键 RGB 预览。
     * 复用 serve 已持有的 GATT 会话（与 sendState 走同一条路），因此**毫秒级**完成。
     * 关键收益：不再为每次调色启一个一次性 config worker 进程 + 重新做 GATT
     * 服务/特征发现（原方案 1~2s/次），也**不需要 pauseBleServe 独占连接** ——
     * 0xFF03 配置特征与 0xFF01 LED 特征在同一个 0xFF00 服务里，serve 一次就取到。
     * 返回 true 表示已交给 serve（无需再走 USB/一次性进程兜底）。 */
    bool sendRgbViaServe(int ledIndex, bool enabled, int r, int g, int b, int brightnessPct);
    /* 12-19: 一次往 serve stdin 写多条 rgb 行（"全部熄灭"三颗同拍下发，不再一颗占一个
     * 40ms 预览 tick）。serve 按行顺序消费，等价多条单发但省掉逐拍等待。 */
    struct ServeRgbReq { int idx; bool en; int r; int g; int b; int bri; };
    bool sendRgbBatchViaServe(const QList<ServeRgbReq> &reqs);
    /* 12-19 B 方案：让 serve 发一条 CONF_CMD_RGB_CLEAR_ALL(0x07) 一帧全灭三颗
     * （serve stdin 命令: "clearall"；native 与旧 python worker 均已支持）。 */
    bool sendRgbClearAllViaServe();
    /* serve 是否已就绪（收到 READY）且进程在跑 —— 决定能否走快速通道 */
    bool bleServeUsable() const;

signals:
    /* 12-19: 每次 sendState() 被请求下发时发出（含手动测试与联动）。供 WorkBuddyMonitor
     * 跟踪状态灯的"软件当前亮/灭"状态，用于按状态配置里的"切换(toggle)"动作。 */
    void ledStateSent(int state);
    void bleConnectedChanged();
    void bleDeviceNameChanged();
    void bleDeviceVersionChanged();
    void channelChanged();
    void bleBatteryPercentChanged();
    void bleDiagnosticChanged();
    /* ★ 10-04: 常驻 serve 进程【连接就绪】状态变化。
     * 启动时序关键：channel=="ble" 早于 serve READY，若此时就自动读配置，
     * 会把"正在连接中的 serve"杀掉去抢连接 ⇒ AccessDenied ⇒ 表现为
     * "已连接但操作失败/无响应"。KeyConfigManager 据此把自动读推迟到
     * serve 真正握手完成之后。 */
    void bleServeReadyChanged();
    /* ★ 12-13: serve 意外退出(启动失败/崩溃)后自动重启成功。
     * KeyConfigManager 据此复位自动读标记并重读配置 —— 否则 serve 虽已恢复，
     * 界面却停在"连上但没读"，表现为"傻傻的没反应"。 */
    void bleServeRestarted();

private slots:
    void onProcessFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void checkBleConnection();
    void onBleCheckFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void onBleServeFinished(int exitCode, QProcess::ExitStatus exitStatus);
    /* 常驻 BLE 进程上报真实断连（连续多次 ConnectionStatus 非 CONNECTED） */
    void onServeLinkLost();
    /* probe 诊断子进程结束：解析 CONNECTED/FOUND/DISCONNECTED 到 m_bleDiagnostic */
    void onBleProbeFinished(int exitCode, QProcess::ExitStatus exitStatus);

private:
    /* 12-19: 懒解析系统 Python 路径 —— 仅 legacy 回退时使用；默认全部走原生 worker */
    QString ensurePython();
    void startBleWorker(QProcess *proc, const QString &script, const QStringList &workerArgs);
    QString findWorkerScript();
    QString findBleWorkerScript();
    void updateChannel();
    /* 12-19: 自适应状态轮询周期 —— 常驻 serve 未就绪(配置独占/重启中)且仍判定
     * 已连接时用 2s 快查，其余 10s，避免断连后 UI 长时间停在"已连接"。 */
    void updateBlePollInterval();
    void startBleServe();
    void stopBleServe();
    /* 取消在途的 status 探测（配置/OTA 独占或启动 serve 前调用，避免两个 GATT
     * 客户端进程并发把 Windows BLE 栈拖死）。 */
    void cancelBleStatusProbe();
    /* serve 意外退出后的带退避重启（等一次 status 确认仍在线后再排期）。 */
    void scheduleBleServeRestart();

    QTimer *m_bleTimer;
    QProcess *m_bleProc;
    QTimer *m_bleProcTimeout = nullptr;  // status 探测硬超时(等授权时防止进程堆积)
    bool m_bleConnected;
    QString m_bleDeviceName;
    QString m_bleDeviceVersion;   // 蓝牙连接透传的固件版本号(空=未知)
    int m_bleBatteryPercent = -1;  // 通过 BLE Battery Service 读到的电量，<0 表示未知
    int m_bleDiscStreak = 0;       // 曾连接后连续探测为"断开"的次数(去抖, 见 onBleCheckFinished);
                                   // 从未连接时首次 DISCONNECTED 直接判定断开, 不攒计数
    /* 12-19: 配置操作失败/serve 启动失败后，下一次 status 探测若为 DISCONNECTED
     * 立即采信（绕过 2 次去抖），让界面断连状态不再慢半拍。 */
    bool m_bleForceDiscOnNextFail = false;
    /* ★ 11-25: 蓝牙权限被拒/未授权。
     * 置位后 checkBleConnection 从 3s 轮询退到 30s —— 未授权时每 3s 新起一个
     * python 进程碰 CoreBluetooth，就是每 3s 一次新的 TCC 弹窗；而旧进程只等 6s
     * 就退出，进程一退弹窗被系统撤掉，用户永远点不到"允许"。
     * （实测 tccd 日志：6 小时 160 次弹窗，一次成功授权都没有。）
     * m_bleNoPermTimer 记录退避窗口起点。 */
    bool m_bleNoPerm = false;
    QElapsedTimer m_bleNoPermTimer;
    /* 蓝牙诊断状态（仅 macOS 的 probe 会写）：
     *   ""/"found"/"absent"，含义见 Q_PROPERTY 注释。 */
    QString m_bleDiagnostic;
    QProcess *m_bleProbeProc = nullptr;   // probe 诊断子进程（同一时刻只允许一个）
    QTimer *m_bleProbeTimeout = nullptr;  // probe 硬超时(等授权时防止进程堆积)

    PortDetector *m_portDetector;   // 蓝牙未连接时走 USB 发送用
    QString m_channel;              // "ble" / "usb" / "none"
    bool m_viaUsb;                  // 上一次发送是否占用 USB（用于结束后释放）

    QString m_pythonPath;
    QString m_portName;
    QProcess *m_process;
    QByteArray m_stderrBuf;
    QByteArray m_stdoutBuf;

    // 蓝牙常驻发送进程：保持一条 BLE 连接，手动测试直接写 stdin，避免每次重连+服务发现
    QProcess *m_bleServeProc;
    bool m_bleServeReady;           // 收到 READY 后为 true
    int m_pendingServeState;        // 未就绪时缓存最后一次 state（-1 = 无）
    QByteArray m_serveBuf;          // 累积 serve 进程 stdout 用于按行解析
    /* 09-03: serve 延迟恢复定时器 —— Windows 释放上一进程的 BLE 连接有 1~2s
     * 延迟, config worker 退出后立刻重连 serve 会撞释放窗口(E_INVALIDARG/
     * 特征空), 统一延迟后再启; pause 时停表避免与新一轮配置抢连接。
     * 12-19: 延迟默认 2000ms, 可用环境变量 VIBEKEY_BLE_SERVE_RESUME_MS 覆盖
     * (300~10000ms, 仅实测调参用); 下调前先看下面埋点日志的 start→READY 耗时。 */
    QTimer m_serveResumeTimer;
    int m_serveResumeDelayMs = 2000;
    /* 12-19: 恢复耗时埋点(仅日志, 不改行为):
     *   m_servePauseTimer  pauseBleServe() 起算, READY/放弃时失效 → "pause→READY" 总耗时;
     *   m_serveStartTimer  startBleServe() 起算, READY/退出时失效  → "start→READY" 握手耗时。 */
    QElapsedTimer m_servePauseTimer;
    QElapsedTimer m_serveStartTimer;
    /* 09-05: 配置独占标志 —— pauseBleServe 置位, resumeBleServe 清除。
     * updateChannel 的"蓝牙可用即自动拉起 serve"在此期间必须跳过, 否则 serve
     * 会在 config worker 会话中途复活, 与其抢 GATT(设备端并发发现返回空),
     * 是"配置失败→serve 反复重启→缓存反复污染"螺旋的直接推手。 */
    bool m_serveSuppressed = false;

    /* ★ 12-13: serve 意外退出(非 LOST、非人为 pause)后的带退避自动重启。
     * 客户机器上 GATT 启动失败远高于本机；此前 serve 一死就再也不拉起，
     * 界面仍显示"已连接"但灯控/RGB/按钮全静默失败。 */
    QTimer m_serveRestartTimer;
    int m_serveRestartAttempts = 0;   // 连续失败次数，收到 READY 清零
    bool m_serveRestartPending = false;  // 本次重启是否为意外重启(用于发 bleServeRestarted)
    bool m_serveRestartAfterCheck = false; // 等本轮 status 确认在线后再排 serve 重启，避免和探测抢 GATT

    // 灯效下发合并缓存：USB 发送在飞时（config_worker.py 单次约 1~2s），记住最新一次
    // 想要的状态，待发送完成后补发，避免任务完成→idle 等快速连续状态变化被顶部守卫丢弃。
    int m_desiredState = -1;        // 最近一次请求的灯效状态（sendState 入口始终刷新）
    int m_lastSentState = -1;       // 最近一次实际已下发（USB/BLE）的状态，用于去重
    bool m_usbPending = false;      // USB 发送期间有更新的状态待补发
};

#endif // LIGHTMONITOR_H
