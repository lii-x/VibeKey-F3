#include "LightMonitor.h"
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QUrl>
#include <QDebug>
#include "PortDetector.h"
#include "WorkerRuntime.h"

// 蓝牙连接判定去抖阈值：连续这么多次探测为“断开”才真正判定断开。
// BLE HID 设备空闲时无线电链接会瞬时掉线、有活动时重连，ConnectionStatus 会闪；
// 用迟滞避免 UI 反复“连接/断开”，也避免每次断开都 kill 掉常驻 BLE 进程导致灯控失效。
static const int kBleDiscThreshold = 2;

LightMonitor::LightMonitor(QObject *parent)
    : QObject(parent)
    , m_bleTimer(new QTimer(this))
    , m_bleProc(nullptr)
    , m_bleConnected(false)
    , m_portDetector(nullptr)
    , m_channel("none")
    , m_viaUsb(false)
    , m_process(nullptr)
    , m_bleServeProc(nullptr)
    , m_bleServeReady(false)
    , m_pendingServeState(-1)
{
    /* 12-19: Windows/macOS 的 BLE worker 均已原生化（vibekey_worker ble-led），默认完全不
     * 探测 Python；只有 legacy 回退开关打开时，ensurePython() 才懒解析系统 Python。 */
    (void)0;

    /* ★★ 10-04: 启动时清理上一会话遗留的**孤儿 worker 进程**。
     * 成因：exe 被强制结束（Qt Creator 停止按钮 / 任务管理器 / 崩溃）时，
     *       QProcess 析构不执行 ⇒ 子 python 进程成孤儿，且**持续占用 BLE 连接**；
     *       设备端同一时刻只允许一个 GATT 客户端 ⇒ 新会话的 serve / config worker
     *       一连就 AccessDenied ⇒ 界面"已连接"却"操作失败 / 无响应"。
     *       实测反例：孤儿 PID 12360(START 15:02) 与当前 exe(START 15:07) 并存时，
     *       serve 三次连接全部 `service 0xff00 denied`。
     * 用 PowerShell **异步**清理（startDetached 不阻塞启动）；
     * 只匹配本项目 worker 脚本名，不会误伤用户其它 python 进程。 */
#ifdef Q_OS_WIN
    /* ⚠️ 必须用 ParentProcessId 排除自己的 worker：清理是异步的，
     * 若只用脚本名匹配，可能把本进程刚启动的 serve 一起杀掉（父子关系是
     * 唯一可靠的区分依据 —— 孤儿的特点是它的父进程已经不在了）。 */
    const qint64 myPid = QCoreApplication::applicationPid();
    QProcess::startDetached(QStringLiteral("powershell"), {
        QStringLiteral("-NoProfile"), QStringLiteral("-WindowStyle"), QStringLiteral("Hidden"),
        QStringLiteral("-Command"),
        QStringLiteral("Get-CimInstance Win32_Process -Filter \"name='python.exe'\" | "
                       "Where-Object { $_.CommandLine -match "
                       "'ble_led_worker\\.py|ble_config_worker\\.py|net_worker\\.py|ota_worker\\.py' "
                       "-and $_.ParentProcessId -ne %1 } | "
                       "ForEach-Object { Stop-Process -Id $_.ProcessId -Force "
                       "-ErrorAction SilentlyContinue }; "
                       "Get-CimInstance Win32_Process -Filter \"name='vibekey_worker.exe'\" | "
                       "Where-Object { $_.CommandLine -match ' (ble-led|ble-config|net|ota|config)( |$)' "
                       "-and $_.ParentProcessId -ne %1 } | "
                       "ForEach-Object { Stop-Process -Id $_.ProcessId -Force "
                       "-ErrorAction SilentlyContinue }").arg(myPid)});
#endif

    /* 定时探测 VibeKey 蓝牙设备是否已配对/在线（手动测试时用于通道选择）
     * ★ 11-23: 3s → 10s。每次探测都要**启动一个 Python 子进程**
     * (python ble_worker.py status)，解释器启动 50~150ms + 进程创建开销，
     * 每 3 秒一次长期挂机是纯浪费（笔记本上可见）。
     * 放宽的代价：无 serve 进程时判定断开最多慢到 kBleDiscThreshold×10s=20s；
     * 但 serve 握着链路时以它为准(serveAuthoritative)，这条轮询只是兜底，
     * 慢一点不影响灯效观感。 */
    m_bleTimer->setInterval(10000);
    connect(m_bleTimer, &QTimer::timeout, this, &LightMonitor::checkBleConnection);
    m_bleTimer->start();
    checkBleConnection(); // 立即探一次

    /* ★ 启动后 6s 做一次深度诊断（仅 macOS）。
     * 时机原因：启动瞬间快速 status 还没回来、USB 也还没枚举完，此时扫描
     * 容易和它们抢时间；6s 后状态已稳定，若仍连不上就值得给用户一个
     * "到底卡在哪"的结论（换一台没配过的 Mac 时这几乎是必经路径）。
     * 单次 singleShot，不进轮询。 */
#ifdef Q_OS_MACOS
    QTimer::singleShot(6000, this, [this]() {
        if (!m_bleConnected && !m_bleServeReady)
            probeBleDiagnostics();
    });
#endif

    // 09-03: serve 延迟恢复(见 resumeBleServe 注释)。singleShot 天然防抖:
    // 若延迟窗口内又 pause(新一轮配置), 定时器被停掉, 不会与配置 worker 抢连接。
    // 12-19: 延迟值默认 2000ms, 可用 VIBEKEY_BLE_SERVE_RESUME_MS(300~10000) 覆盖,
    // 仅用于实测调参; 下调前先依据下方埋点日志确认 start→READY 明显小于延迟窗口。
    {
        bool ok = false;
        const int envMs = qEnvironmentVariable("VIBEKEY_BLE_SERVE_RESUME_MS").trimmed().toInt(&ok);
        if (ok && envMs >= 300 && envMs <= 10000) {
            m_serveResumeDelayMs = envMs;
            qDebug() << "[LightMonitor] BLE serve 恢复延迟被环境变量覆盖:" << envMs << "ms";
        }
    }
    m_serveResumeTimer.setSingleShot(true);
    m_serveResumeTimer.setInterval(m_serveResumeDelayMs);
    connect(&m_serveResumeTimer, &QTimer::timeout, this, [this]() {
        const qint64 sincePause = m_servePauseTimer.isValid() ? m_servePauseTimer.elapsed() : -1;
        if (!m_bleServeProc && m_bleConnected) {
            qDebug() << "[LightMonitor] BLE serve 延迟恢复: 启动 (delay=" << m_serveResumeDelayMs
                     << "ms, pause 后" << sincePause << "ms)";
            startBleServe();
        } else {
            qDebug() << "[LightMonitor] BLE serve 延迟恢复: 条件已变跳过 (proc="
                     << (m_bleServeProc != nullptr) << "connected=" << m_bleConnected
                     << ", pause 后" << sincePause << "ms)";
        }
    });

    /* 12-13: serve 意外退出后的带退避重启定时器。
     * 与 m_serveResumeTimer(配置完成后的固定 2s 恢复)分开 —— 前者是"故障自愈"，
     * 后者是"正常让路后的恢复"，混用会让计数与 pending 标志互相污染。 */
    m_serveRestartTimer.setSingleShot(true);
    connect(&m_serveRestartTimer, &QTimer::timeout, this, [this]() {
        if (m_bleServeProc || !m_bleConnected || m_serveSuppressed) {
            qDebug() << "[LightMonitor] serve 重启定时器触发但条件已变，放弃";
            return;
        }
        m_serveRestartPending = true;
        qDebug() << "[LightMonitor] BLE serve 意外退出后自动重启 (第"
                 << m_serveRestartAttempts << "次)";
        startBleServe();
    });
}

void LightMonitor::setBleDeviceVersion(const QString &v)
{
    if (v != m_bleDeviceVersion) {
        m_bleDeviceVersion = v;
        emit bleDeviceVersionChanged();
    }
}

LightMonitor::~LightMonitor()
{
    m_bleTimer->stop();
    /* 10-04: kill() 只是发起终止，**不保证进程已退出**。直接等一下确认，
     * 避免关程序时留下孤儿 python 进程持续占用 BLE 连接
     * （孤儿会与下次启动的 serve / config worker 抢连接 ⇒ AccessDenied）。 */
    if (m_bleProc && m_bleProc->state() != QProcess::NotRunning) {
        m_bleProc->kill();
        m_bleProc->waitForFinished(1000);
    }
    stopBleServe();
    /* 诊断扫描要跑 8~15s，退出时必须主动杀掉，否则 python 子进程会成为孤儿
     * 继续占用 CoreBluetooth（与 serve/config worker 争连接）。 */
    if (m_bleProbeProc && m_bleProbeProc->state() != QProcess::NotRunning) {
        m_bleProbeProc->kill();
        m_bleProbeProc->waitForFinished(1000);
    }
    if (m_process && m_process->state() != QProcess::NotRunning) {
        m_process->kill();
        m_process->waitForFinished(1000);
    }
}

QString LightMonitor::ensurePython()
{
    /* 12-19: 默认全部走原生 worker；只有 VIBEKEY_LEGACY_PY_WORKERS=1 才懒解析系统 Python */
    if (m_pythonPath.isEmpty())
        m_pythonPath = WorkerRuntime::legacyPythonPath();
    return m_pythonPath;
}

/* 12-19: 统一启动 BLE 相关 worker（serve/status/led/monitor）。
 * Windows/macOS 各自的 BLE 脚本默认走原生 vibekey_worker ble-led（C++/WinRT / CoreBluetooth）；
 * 只有 legacy 开关（VIBEKEY_LEGACY_PY_WORKERS=1）才走旧 Python 脚本。 */
void LightMonitor::startBleWorker(QProcess *proc, const QString &script, const QStringList &workerArgs)
{
    if (!WorkerRuntime::legacyPythonWorkers()
        && WorkerRuntime::isNativeBleLedScript(QFileInfo(script).fileName())) {
        WorkerRuntime::startWorker(proc, m_pythonPath, QStringLiteral("ble-led"), script, workerArgs);
        return;
    }
    proc->start(ensurePython(), QStringList() << script << workerArgs);
}

QString LightMonitor::findWorkerScript()
{
    QString appDir = QCoreApplication::applicationDirPath();
    QString scriptName = "config_worker.py";
    QStringList searchPaths = {
        appDir + "/" + scriptName,
        appDir + "/workers/" + scriptName,
        appDir + "/../" + scriptName,
        appDir + "/../workers/" + scriptName,
        appDir + "/../../" + scriptName,
        appDir + "/../../../" + scriptName,
    };
    for (const QString &p : searchPaths) {
        if (QFile::exists(p)) return p;
    }
    return scriptName;
}

QString LightMonitor::findBleWorkerScript()
{
    QString appDir = QCoreApplication::applicationDirPath();
#ifdef Q_OS_MACOS
    /* macOS 用独立实现：原版 ble_led_worker.py 依赖 Windows UWP(winrt) +
     * PowerShell(Get-PnpDevice)，在 macOS 上必然返回 DISCONNECTED（误报）。
     * macOS 版基于 bleak/CoreBluetooth，用 retrieveConnectedPeripheralsWithServices
     * (0xFF00) 判定连接态 + 读 0x180F 电池，输出格式与 Windows 版一致。 */
    QString scriptName = "ble_status_worker_mac.py";
#else
    QString scriptName = "ble_led_worker.py";
#endif
    QStringList searchPaths = {
        appDir + "/" + scriptName,
        appDir + "/workers/" + scriptName,
        appDir + "/../" + scriptName,
        appDir + "/../workers/" + scriptName,
        appDir + "/../../" + scriptName,
        appDir + "/../../../" + scriptName,
    };
    for (const QString &p : searchPaths) {
        if (QFile::exists(p)) return p;
    }
    return scriptName;
}

void LightMonitor::setPortDetector(PortDetector *detector)
{
    m_portDetector = detector;
    if (m_portDetector) {
        // USB 连接状态变化（插拔/握手）时刷新当前通道显示
        connect(m_portDetector, &PortDetector::deviceConnectedChanged,
                this, &LightMonitor::updateChannel);
    }
    updateChannel();
}

void LightMonitor::updateChannel()
{
    QString ch = m_bleConnected
            ? QStringLiteral("ble")
            : (m_portDetector && m_portDetector->deviceConnected()
                   ? QStringLiteral("usb")
                   : QStringLiteral("none"));
    if (ch != m_channel) {
        m_channel = ch;
        emit channelChanged();
    }
    // 蓝牙可用时保持常驻 BLE 连接（手动测试走它，省去重连）；断开即关闭
    if (m_channel != QStringLiteral("ble")) {
        // 12-13: 链路全断(切到 none/usb)时清掉自愈计数，下次重连给干净起点
        m_serveRestartTimer.stop();
        m_serveRestartAttempts = 0;
        m_serveRestartPending = false;
        m_servePauseTimer.invalidate();   /* 12-19: 链路已断, 丢弃未完成的恢复埋点 */
    }
    if (m_channel == QStringLiteral("ble")) {
        /* 09-05: 键配置独占期间不自动拉起 serve —— serve 与 config worker 的
         * GATT 会话并发会让双方的服务发现都拿到空结果(设备端单客户端限制),
         * 并触发"serve 失败→这里复活→再撞车"的循环。恢复由 resumeBleServe
         * 的 2s 延迟定时器负责。 */
        if (!m_bleServeProc && !m_serveSuppressed) startBleServe();
    } else {
        if (m_bleServeProc) stopBleServe();
    }
    updateBlePollInterval();
}

/* 12-19: 断连感知提速 —— 常驻 serve 握着链路时以 serve 看门狗为准(约 1.2s
 * 上报 LOST)；断开态用 2s 快查 + onBleCheckFinished 的 500ms 快速补查。
 * 12-29: serve 进程在跑（启动握手/已 READY）时不再切 2s 快查 —— 该阶段
 * checkBleConnection 会跳过 status 探测，避免并发抢 GATT 拖慢 serve 握手。 */
void LightMonitor::updateBlePollInterval()
{
    if (!m_bleTimer) return;
    /* m_serveSuppressed = 配置 worker 独占连接期：不能 2s 一次 status 探测去抢 GATT，
     * 该场景的快查由操作失败后的 forceCheckBleNow() 负责。 */
    const bool fast = !m_bleServeProc && !m_serveSuppressed;
    const int ms = fast ? 2000 : 10000;
    if (m_bleTimer->interval() != ms)
        m_bleTimer->setInterval(ms);
}

/* 12-19: 配置 worker 操作失败后调用：立即做一次 status 探测，不再等下一轮
 * 定时轮询；并让这次结果若为 DISCONNECTED 就直接采信(绕过 2 次去抖)。 */
void LightMonitor::forceCheckBleNow()
{
    if (!m_bleConnected) return;
    if (m_bleServeProc && m_bleServeReady) return;   /* serve 仍握链，交给看门狗 */
    m_bleForceDiscOnNextFail = true;
    /* 已有一次 status 探测在飞行中：也把强制采信标记挂上，让它的结果生效
     *（否则它可能因 serve 正在启动被丢弃，界面又要白等 serve 重试退出）。 */
    if (m_bleProc && m_bleProc->state() != QProcess::NotRunning) return;
    checkBleConnection();
}

void LightMonitor::cancelBleStatusProbe()
{
    if (m_bleProc) {
        /* 先断信号：这是主动取消，不触发 onBleCheckFinished 去改连接状态 */
        m_bleProc->disconnect(this);
        if (m_bleProc->state() != QProcess::NotRunning) {
            m_bleProc->kill();
            m_bleProc->waitForFinished(500);
        }
        m_bleProc->deleteLater();
        m_bleProc = nullptr;
    }
    if (m_bleProcTimeout)
        m_bleProcTimeout->stop();
}

void LightMonitor::scheduleBleServeRestart()
{
    if (m_serveRestartAttempts >= 3) {
        qWarning() << "[LightMonitor] BLE serve 连续 3 次重启失败，暂停自愈；"
                      "等待连接状态变化或用户操作";
        return;
    }
    static const int kBackoffMs[] = {1000, 2000, 4000};
    const int delay = kBackoffMs[qMin(m_serveRestartAttempts, 2)];
    ++m_serveRestartAttempts;
    qDebug() << "[LightMonitor] BLE serve 意外退出, " << delay
             << "ms 后重启 (第" << m_serveRestartAttempts << "/3 次)";
    m_serveRestartTimer.start(delay);
}

void LightMonitor::startBleServe()
{
    if (m_bleServeProc) return;
    cancelBleStatusProbe();   /* 防止 status 和 serve 同时开 GATT */
    m_bleServeProc = new QProcess(this);
    m_bleServeReady = false;
    m_pendingServeState = -1;
    m_serveBuf.clear();
    updateBlePollInterval();
    m_serveStartTimer.restart();   /* 12-19: 埋点 start→READY 握手耗时 */

    connect(m_bleServeProc, &QProcess::finished, this, &LightMonitor::onBleServeFinished);
    connect(m_bleServeProc, &QProcess::readyReadStandardOutput, this, [this]() {
        if (!m_bleServeProc) return;
        m_serveBuf.append(m_bleServeProc->readAllStandardOutput());
        int nl;
        while ((nl = m_serveBuf.indexOf('\n')) >= 0) {
            QByteArray line = m_serveBuf.left(nl).trimmed();
            m_serveBuf.remove(0, nl + 1);
            if (line == "READY") {
                /* 12-19: 埋点 —— 正常恢复周期下 pause→READY 是用户可感知总等待;
                 * start→READY 是 GATT 握手耗时, 决定延迟窗口能否缩短。 */
                if (m_serveStartTimer.isValid() || m_servePauseTimer.isValid()) {
                    const qint64 startToReady = m_serveStartTimer.isValid() ? m_serveStartTimer.elapsed() : -1;
                    const qint64 pauseToReady = m_servePauseTimer.isValid() ? m_servePauseTimer.elapsed() : -1;
                    qDebug() << "[LightMonitor] BLE serve READY: start→READY=" << startToReady
                             << "ms, pause→READY=" << pauseToReady << "ms"
                             << "(delay=" << m_serveResumeDelayMs << "ms)";
                }
                m_serveStartTimer.invalidate();
                m_servePauseTimer.invalidate();
                /* 12-13: 重启成功 = 自愈完成。清零退避计数，并通知配置模块
                 * 复位自动读标记重读（否则 serve 恢复了界面却停在"没读"）。 */
                m_serveRestartAttempts = 0;
                m_serveRestartAfterCheck = false;
                if (m_serveRestartPending) {
                    m_serveRestartPending = false;
                    emit bleServeRestarted();
                }
                if (!m_bleServeReady)
                    emit bleServeReadyChanged();   /* 10-04: 通知等待方可以动作了 */
                m_bleServeReady = true;
                updateBlePollInterval();
                if (m_pendingServeState >= 0 && m_bleServeProc
                        && m_bleServeProc->state() == QProcess::Running) {
                    m_bleServeProc->write(QString("led %1\n").arg(m_pendingServeState).toUtf8());
                    m_lastSentState = m_pendingServeState;
                    m_pendingServeState = -1;
                }
            } else if (line == "LOST") {
                /* 常驻进程检测到真实断连：立即改判断开，见 onServeLinkLost()。 */
                onServeLinkLost();
            } else if (line.startsWith("BATTERY ")) {
                bool ok = false;
                const int batt = QString::fromLatin1(line.mid(8)).trimmed().toInt(&ok);
                if (ok && batt >= 0 && batt <= 100 && m_bleBatteryPercent != batt) {
                    m_bleBatteryPercent = batt;
                    emit bleBatteryPercentChanged();
                }
            } else if (line.startsWith("OK") || line.startsWith("ERROR")) {
                qDebug() << "[LightMonitor] BLE serve:" << line;
            }
        }
    });
    connect(m_bleServeProc, &QProcess::readyReadStandardError, this, [this]() {
        QByteArray err = m_bleServeProc->readAllStandardError();
        if (err.isEmpty()) return;
        const QString errText = QString::fromUtf8(err).trimmed();
        qDebug() << "[LightMonitor] BLE serve stderr:" << errText;
        /* ★ 12-29: serve 首次握手报“找不到已配对设备”时，说明设备已经不可达，
         * 但 serve 还要退避重试 3 次(约 9s)才退出；这期间旧逻辑会一直显示“已连接”。
         * 立刻强制跑一次 status 探测（绕过启动握手窗口的跳过逻辑），确认断开就马上改判。 */
        if (errText.contains(QStringLiteral("VibeKey not found in paired devices"))
                || errText.contains(QStringLiteral("LED service not found"))
                || errText.contains(QStringLiteral("cannot open device from address")))
            forceCheckBleNow();
    });

    QString appDir = QCoreApplication::applicationDirPath();
    m_bleServeProc->setWorkingDirectory(appDir);
    QString worker = findBleWorkerScript();
    qDebug() << "[LightMonitor] 启动 BLE 常驻进程:" << worker;
    startBleWorker(m_bleServeProc, worker, {QStringLiteral("serve")});
}

void LightMonitor::stopBleServe()
{
    if (!m_bleServeProc) return;
    m_bleServeReady = false;
    m_pendingServeState = -1;
    m_serveStartTimer.invalidate();
    updateBlePollInterval();
    // 断开该进程到本对象的信号，避免 finished 清理与下方手动清理重复
    disconnect(m_bleServeProc, nullptr, this, nullptr);
    if (m_bleServeProc->state() == QProcess::Running) {
        m_bleServeProc->write("exit\n");
        /* 09-03: 先等进程正常退出(serve 退出前会 close BLE 设备对象, 让
         * Windows 干净释放连接); 强杀会留半开句柄污染后续 GATT 发现。
         * 09-05: 等待窗口 800ms→3s —— serve 可能正卡在服务发现的重试循环里
         * (每轮最长 ~1s), 短窗口会在它握着 GATT 设备对象时强杀, 实测会
         * 把 Windows 的 GATT 缓存污染成"服务在/特征为空", 紧跟着的键配置
         * worker 就撞上 "cfg chars not found"(0905 实测复现)。
         *
         * ⚠️ 10-04 回退：曾把这里改成 600ms+2400ms 分段"提速"，是**错的** ——
         *   QProcess::waitForFinished(ms) 在进程真正结束时就**立即返回**，
         *   根本不会阻塞满整个 ms，所以分段相比单次 3000ms **没有任何提速**。
         *   而实测（10-04）分段版本反而更容易撞上 AccessDenied：serve 未退干净时
         *   就放行下一个 GATT 客户端，两边同时做服务发现 → 设备端只允许一个
         *   客户端 ⇒ 双方都 AccessDenied（0xFF00 服务 denied / cfg chars not found）。
         *   保留原样，勿再"优化"这里。 */
        if (!m_bleServeProc->waitForFinished(3000)
                && m_bleServeProc->state() != QProcess::NotRunning) {
            m_bleServeProc->kill();    // Windows 下 terminate
            /* 10-04 补漏：kill() 只是【发起】终止，**不保证进程已经真的没了**。
             * 之前 kill 完直接 deleteLater()+置空，QProcess 随即析构 ——
             * 若此刻子进程尚未退出，就没人再管它了 ⇒ 变成**孤儿 serve**，
             * 持续占着 BLE 连接不放 ⇒ 上位机自己的新 serve / config worker
             * 一连上去就 AccessDenied（日志实测：孤儿 START=14:27:21，
             * 而新 exe 14:37 才启动，旧的一直在）。
             * ⇒ kill 后必须再等它真正结束，确认状态为 NotRunning。
             * 1s 窗口足够（terminate 是异步的，实测 <100ms 退出）。 */
            if (!m_bleServeProc->waitForFinished(1000))
                qWarning("[LightMonitor] BLE serve kill 未在 1s 内退出，"
                         "可能残留孤儿进程占用 BLE 连接");
        }
    }
    m_bleServeProc->deleteLater();
    m_bleServeProc = nullptr;
}

/* 09-03 (BLE 改建键配置): 暂停常驻 serve, 让配置 worker 独占 BLE 连接。
 * 复用 stopBleServe —— 只杀进程, 不动 m_bleConnected/channel, 恢复由 resume 完成。
 * 同时停掉未触发的延迟恢复定时器, 避免上一轮恢复与新一轮配置抢连接。 */
void LightMonitor::pauseBleServe()
{
    m_serveResumeTimer.stop();
    m_serveRestartTimer.stop();    /* 12-13: 配置独占期不得有重启定时器在等待触发 */
    m_serveRestartPending = false;
    m_serveRestartAfterCheck = false;
    m_serveSuppressed = true;   /* 09-05: updateChannel 在独占期间不得复活 serve */
    /* 在途 status 也要取消：配置/OTA 独占 GATT 期间不能再有第二个客户端进程去碰设备，
     * 否则可能卡到超时，恢复后又和 serve 撞车。 */
    cancelBleStatusProbe();
    if (!m_bleServeProc) {
        /* 12-19: serve 本就不在(启动竞态/已停)也要起算 pause 周期,
         * 使后续 pause→READY 包含配置 worker 实际独占时长。 */
        m_servePauseTimer.restart();
        updateBlePollInterval();
        return;
    }
    QElapsedTimer stopTimer;
    stopTimer.start();
    qDebug() << "[LightMonitor] 暂停 BLE serve(键配置独占连接)";
    stopBleServe();
    updateBlePollInterval();
    m_servePauseTimer.restart();
    qDebug() << "[LightMonitor] BLE serve 已暂停, stopBleServe 耗时" << stopTimer.elapsed() << "ms";
}

/* ★ 10-04: serve 是否可直接下发 —— 必须进程在跑 **且** 已收到 READY。
 * 与 sendState 用同一判据（不用 m_bleConnected：空闲掉线瞬间的抖动会让按钮点了没反应）。 */
bool LightMonitor::bleServeUsable() const
{
    return m_bleServeProc && m_bleServeReady
           && m_bleServeProc->state() == QProcess::Running;
}

/* ★ 10-04: 通过常驻 serve 下发 RGB 预览 —— 毫秒级。
 * 协议与 ble_led_worker.py 的 serve reader 对应:
 *     rgb <idx> <en> <r> <g> <b> <bri>
 * 走这条路的**前提**：serve 初次连接时已把 0xFF03 配置特征一并取到
 * （ble_led_worker.py 的 connect_led_char 返回 (led_ch, cfg_ch)）。
 * 好处：不启新进程、不重做 GATT 发现、**也不需要 pauseBleServe 独占连接**。
 * 返回 false 时调用方应回退到一次性 worker 路径（保证兼容性）。 */
bool LightMonitor::sendRgbViaServe(int ledIndex, bool enabled, int r, int g, int b, int brightnessPct)
{
    QList<ServeRgbReq> reqs;
    reqs.append(ServeRgbReq{ledIndex, enabled, r, g, b, brightnessPct});
    return sendRgbBatchViaServe(reqs);
}

bool LightMonitor::sendRgbBatchViaServe(const QList<ServeRgbReq> &reqs)
{
    if (reqs.isEmpty())
        return true;
    if (!bleServeUsable()) {
        qDebug() << "[LightMonitor] sendRgbViaServe: serve 不可用，回退一次性 worker";
        return false;
    }
    QByteArray all;
    for (const ServeRgbReq &q : reqs) {
        const QString line = QString("rgb %1 %2 %3 %4 %5 %6\n")
                                 .arg(q.idx).arg(q.en ? 1 : 0)
                                 .arg(q.r).arg(q.g).arg(q.b).arg(q.bri);
        all += line.toUtf8();
        qDebug() << "[LightMonitor] RGB via serve:" << line.trimmed();
    }
    m_bleServeProc->write(all);
    return true;
}

bool LightMonitor::sendRgbClearAllViaServe()
{
    if (!bleServeUsable()) {
        qDebug() << "[LightMonitor] sendRgbClearAllViaServe: serve 不可用，回退";
        return false;
    }
    m_bleServeProc->write(QByteArrayLiteral("clearall\n"));
    qDebug() << "[LightMonitor] RGB via serve: clearall";
    return true;
}

/* 09-03: 键配置完成后的恢复入口。不立即重启 —— Windows 释放上一进程的 BLE
 * 连接有 1~2s 延迟, 立刻重连会撞上释放窗口(E_INVALIDARG/特征表空, 实测),
 * 统一延迟 m_serveResumeDelayMs(默认 2000ms)再启(见 m_serveResumeTimer)。
 * 仅当蓝牙仍判定已连接才安排恢复。
 * 12-19 实测调参说明: 想缩短延迟, 先用 VIBEKEY_BLE_SERVE_RESUME_MS 试 1200~1500ms,
 * 跑连续 BLE 读写/重置/复制, 看日志里 "start→READY" 是否稳定小于延迟窗口且无
 * "cfg chars not found / AccessDenied / 服务 denied"; 出现任一即回调延迟。自愈机制
 * (onBleServeFinished 退避重启) 必须保留, 不要改成"立即启动+失败重试"。 */
void LightMonitor::resumeBleServe()
{
    m_serveSuppressed = false;        /* 09-05: 配置会话结束, 允许自动拉起 */
    m_serveRestartAttempts = 0;       /* 12-13: 新一轮配置会话, 给一次干净的自愈机会 */
    m_serveRestartPending = false;
    m_serveRestartAfterCheck = false;
    updateBlePollInterval();
    if (m_bleServeProc) {             // 已在运行(无需恢复)
        m_servePauseTimer.invalidate();
        return;
    }
    if (!m_bleConnected) {            // 配置期间已断开, 不安排
        m_servePauseTimer.invalidate();
        return;
    }
    qDebug() << "[LightMonitor] BLE serve 延迟" << m_serveResumeDelayMs << "ms 恢复 (pause 后已"
             << (m_servePauseTimer.isValid() ? m_servePauseTimer.elapsed() : -1) << "ms)";
    m_serveResumeTimer.start(m_serveResumeDelayMs);
}

void LightMonitor::onBleServeFinished(int exitCode, QProcess::ExitStatus)
{
    if (m_servePauseTimer.isValid())
        qDebug() << "[LightMonitor] BLE serve 退出 code=" << exitCode
                 << " (pause 后" << m_servePauseTimer.elapsed() << "ms, 尚未 READY)";
    else
        qDebug() << "[LightMonitor] BLE serve 退出 code=" << exitCode;
    if (m_bleServeProc) {
        m_bleServeProc->deleteLater();
        m_bleServeProc = nullptr;
    }
    m_bleServeReady = false;
    m_pendingServeState = -1;
    m_serveStartTimer.invalidate();
    updateBlePollInterval();

    /* ★ 12-13: serve 意外退出自动重启 —— 修"BLE 连着但上位机傻傻没反应"。
     * 根因：serve 若启动失败(GATT AccessDenied/缓存污染, 客户机器高频)或崩溃,
     * 旧代码只在 exitCode==2(看门狗真断连)时处理, 其余退出后进程指针一清了之。
     * 而 m_bleConnected 仍为 true(status 探测稳定报 CONNECTED)、channel 不变
     * ⇒ updateChannel 不会再被调用 ⇒ serve 永不复活, 灯控/RGB/按钮全静默失败。
     *
     * 重启条件(三者缺一不可):
     *   - exitCode != 2 : 真断连应交由 status 轮询重新判定, 不能在此复活打架;
     *   - m_bleConnected : 设备确实还连着才有必要重连 GATT;
     *   - !m_serveSuppressed : 配置 worker 独占期不得抢连接(否则 AccessDenied 螺旋)。
     * 退避 1s/2s/4s 最多 3 次: 失败往往是 OS 释放上一连接需要时间, 立即重试
     * 只会撞释放窗口; 连续失败 3 次说明是持续故障, 停手等下一次状态变化或手动,
     * 避免每 2s 杀进程刷屏。收到 READY 由上面清零计数。 */
    if (exitCode == 2) {
        // 兜底：进程以"断连退出码 2"结束时，即便 LOST 行因缓冲原因没解析到，
        // 也要改判断开（比如 stdout 与进程退出竞争、行未及时送达）。
        m_serveRestartTimer.stop();
        m_serveRestartPending = false;
        onServeLinkLost();
        return;
    }
    /* 12-19: serve 非 LOST 退出(启动失败/崩溃)时，设备很可能已经不可达；
     * 立即补一次 status 探测并允许一次 DISCONNECTED 就采信，别让界面在
     * 重启退避期间(1+2+4s)继续显示"已连接"。若 status 仍为 CONNECTED，
     * 下面的自愈重启逻辑照常执行。 */
    if (m_bleConnected && !m_serveSuppressed) {
        /* 先立刻 probe 一次；确认仍在线后才由 scheduleBleServeRestart 排 serve 重启。 */
        if (m_serveRestartAttempts < 3) {
            m_serveRestartAfterCheck = true;
        } else {
            qWarning() << "[LightMonitor] BLE serve 连续 3 次重启失败，暂停自愈；"
                          "等待连接状态变化或用户操作";
        }
        m_bleForceDiscOnNextFail = true;
        QTimer::singleShot(0, this, [this]() {
            if (m_bleConnected && !(m_bleServeProc && m_bleServeReady))
                checkBleConnection();
        });
    } else {
        m_serveRestartAfterCheck = false;
    }
}

/* 常驻 BLE 进程上报真实断连（连续多次 ConnectionStatus 非 CONNECTED）。
 *
 * 背景：本类原先以"常驻 serve 进程 READY"作为连接状态的唯一权威
 * （checkBleConnection / onBleCheckFinished 的 serveAuthoritative 分支），
 * 用意是避开 BLE HID 空闲瞬时掉线导致的 UI 反复横跳。但 serve 进程只会在收到
 * exit 命令或启动失败时退出 —— 设备断电 / 走远 / 休眠都不会让它退出，于是
 * m_bleConnected 长期停在 true，表现为"设备断连了还显示已连接"。
 * 现在由 serve 侧主动盯链路并上报 LOST，这里收到后立即改判断开；
 * 进程随后自行退出，清理由 onBleServeFinished 负责。 */
void LightMonitor::onServeLinkLost()
{
    qDebug() << "[LightMonitor] BLE serve 上报链路断开 (LOST)";
    m_bleServeReady = false;
    m_bleForceDiscOnNextFail = false;
    // 置到阈值：断开侧立刻生效（无需再等 kBleDiscThreshold 次探测），
    // 而恢复仍走"一次 CONNECTED 即判定已连接"，保持原有的防抖语义不变。
    m_bleDiscStreak = kBleDiscThreshold;

    if (m_bleConnected) {
        m_bleConnected = false;
        m_bleDeviceName.clear();
        m_bleDeviceVersion.clear();
        if (m_bleBatteryPercent != -1) {
            m_bleBatteryPercent = -1;
            emit bleBatteryPercentChanged();
        }
        emit bleConnectedChanged();
        emit bleDeviceNameChanged();
        emit bleDeviceVersionChanged();
        updateChannel();
        qDebug() << "[LightMonitor] BLE DISCONNECTED (link lost)";
    }

    /* ★ 12-29: 链路丢失且 serve 已退出后，立即补一次 status 探测（不等 2s/10s 定时 tick）：
     * 若设备其实仍在线（只是 serve 侧掉链，例如换连/切槽后 GATT 需要重建），
     * WinRT 快速枚举很快就能确认 CONNECTED，界面随即恢复并重新拉起 serve；
     * 若确实断开则尽快保持未连接态。配置独占期不探测，避免抢 GATT。 */
    if (!m_bleServeProc && !m_serveSuppressed)
        QTimer::singleShot(0, this, &LightMonitor::checkBleConnection);
}

void LightMonitor::sendState(int state)
{
    m_desiredState = state;   // 始终记住最新想要的状态，供 USB 发送完成后补发
    emit ledStateSent(state); // 通知联动模块：状态灯最新请求态（0=灭，1~4=亮）

    // 蓝牙通道优先：常驻 BLE 进程已真正就绪（握住设备连接）就立即写 stdin，
    // 不受下方 USB 发送占用的影响。用 serve 就绪作为判据，而非瞬时轮询的
    // m_bleConnected，避免空闲掉线瞬间的“断开”抖动让按钮点了没反应。
    if (m_bleServeProc && m_bleServeReady) {
        // 防 Debug 断言/崩溃：必须确认进程确实还在运行才写 stdin；
        // 否则说明 serve 已异常退出但 finished 信号尚未处理，重置 ready 标志并走兜底。
        if (m_bleServeProc->state() == QProcess::Running) {
            m_bleServeProc->write(QString("led %1\n").arg(state).toUtf8());
            m_viaUsb = false;
            m_lastSentState = state;
            qDebug() << "[LightMonitor] 发送状态 state=" << state << "通道=蓝牙(BLE)";
            return;
        }
        // serve 已不在运行：重置 ready 标志，落到下方 USB 兜底，避免状态被静默丢弃
        qDebug() << "[LightMonitor] BLE serve 已不在运行，重置 ready 标志，改走 USB 兜底，state=" << state;
        m_bleServeReady = false;
    }

    // USB 通道：若上一次发送（config_worker.py 单次约 1~2s）仍在飞行中，
    // 不再直接丢弃，而是标记有更新待补发，等本次发送结束后再下发最新状态。
    // 否则任务完成→idle 等快速连续变化会丢失，导致页面已空闲但灯不变。
    if (m_process && m_process->state() != QProcess::NotRunning) {
        m_usbPending = true;
        qDebug() << "[LightMonitor] USB 发送进行中，缓存最新 state=" << state << "（完成后补发）";
        return;
    }

    // 蓝牙显示已连接但 serve 没启动/没就绪：启动/保持 serve，让后续点击能走蓝牙，
    // 同时仍走下方 USB 兜底立刻发出，保证一定有反应。
    if (m_bleConnected && !m_bleServeProc) {
        startBleServe();
        m_pendingServeState = state;
        qDebug() << "[LightMonitor] BLE serve 未启动，已启动并缓存 state=" << state;
    } else if (m_bleConnected && m_bleServeProc && !m_bleServeReady) {
        // 已经在启动中，只保留最新一次点击
        m_pendingServeState = state;
        qDebug() << "[LightMonitor] BLE serve 启动中，缓存 state=" << state;
    }

    // 兜底：只要 USB 已连接，立刻用 USB 发出去，保证按钮一定有反应。
    // 蓝牙 serve 后续就绪后，再点击的按钮会走蓝牙。
    QString port = m_portDetector ? m_portDetector->devicePort() : QString();
    if (port.isEmpty()) {
        qDebug() << "[LightMonitor] 发送失败：USB 未连接且蓝牙未就绪，state=" << state;
        return;
    }

    /* ★ 11-23 USB 直发快路径：直接写一帧 CONF_CMD_LED(0x05)，
     * 耗时 1~5ms；原来每次点击都起一个 config_worker.py（约 1~2s），
     * 那排"黄灯/绿灯/红灯/蓝灯/关灯"按钮因此明显发滞。
     * 打开失败（端口被探测占用）时返回 false，自动落到下面的进程路径。 */
    if (m_portDetector && m_portDetector->sendUsbLedState(port, state)) {
        m_viaUsb = true;
        m_lastSentState = state;
        m_usbPending = false;
        return;
    }

    // 占用串口，避免探测线程抢端口造成冲突
    if (m_portDetector) m_portDetector->setPortInUse(true);
    m_viaUsb = true;

    m_process = new QProcess(this);
    connect(m_process, &QProcess::finished, this, &LightMonitor::onProcessFinished);
    connect(m_process, &QProcess::readyReadStandardError, m_process, [this, proc = m_process]() {
        if (proc == m_process)
            m_stderrBuf.append(proc->readAllStandardError());
    });
    connect(m_process, &QProcess::readyReadStandardOutput, m_process, [this, proc = m_process]() {
        if (proc == m_process)
            m_stdoutBuf.append(proc->readAllStandardOutput());
    });

    QString appDir = QCoreApplication::applicationDirPath();
    m_process->setWorkingDirectory(appDir);
    qDebug() << "[LightMonitor] 发送状态 state=" << state << "通道=USB(" + port + ")";
    m_lastSentState = state;
    /* 12-19: USB LED 兜底同样走原生 config worker（协议不变）；legacy 才需要 Python */
    if (WorkerRuntime::legacyPythonWorkers())
        ensurePython();
    WorkerRuntime::startWorker(m_process, m_pythonPath, QStringLiteral("config"),
                               findWorkerScript(),
                               {port, QStringLiteral("led"), QString::number(state)});
}

void LightMonitor::setPortName(const QString &port)
{
    m_portName = port;
}

void LightMonitor::refreshBle()
{
    checkBleConnection();
    /* 刷新按钮同时做一次深度诊断：用户点刷新通常正是因为"看不到设备"，
     * 只跑快速 status 仍然只能得到"未连接"，无从判断下一步做什么。 */
    probeBleDiagnostics();
}

/* ★ 深度诊断（仅 macOS 有意义）。
 *
 * 为什么需要它：macOS 的 CoreBluetooth 只能拿到"系统已配对且已连接"的外设
 * （retrieveConnectedPeripheralsWithServices）。换一台从没配对过的 Mac，
 * 该列表恒为空 —— 旧实现据此报"未连接"，用户完全不知道是
 *   · 设备没开机/睡着了，
 *   · 还是该去系统设置里配对，
 *   · 还是设备槽位绑在老电脑上（固件白名单只放行已记录的那一个地址）。
 * 这里让 worker 主动扫描一次，把"设备其实就在旁边广播"这种情况识别出来，
 * UI 才能给出正确引导。
 *
 * 一次扫描 8~15s，因此**只允许低频触发**，不进常规轮询；同一时刻只跑一个。 */
void LightMonitor::probeBleDiagnostics()
{
#ifdef Q_OS_MACOS
    if (m_bleProbeProc && m_bleProbeProc->state() != QProcess::NotRunning)
        return;   // 已有诊断在跑，丢弃本次
    // 已连接就不必诊断（已连接是终态，扫描只会浪费 8s 无线电时间）
    if (m_bleConnected)
        return;

    m_bleProbeProc = new QProcess(this);
    connect(m_bleProbeProc, &QProcess::finished, this, &LightMonitor::onBleProbeFinished);
    connect(m_bleProbeProc, &QProcess::readyReadStandardError, this, [this]() {
        if (!m_bleProbeProc) return;
        const QByteArray err = m_bleProbeProc->readAllStandardError();
        if (!err.isEmpty())
            qDebug() << "[LightMonitor] BLE probe stderr:" << QString::fromUtf8(err).trimmed();
    });

    const QString worker = findBleWorkerScript();
    m_bleProbeProc->setWorkingDirectory(QCoreApplication::applicationDirPath());
    qDebug() << "[LightMonitor] BLE 深度诊断(扫描)启动";
    startBleWorker(m_bleProbeProc, worker, {QStringLiteral("probe")});
    /* 硬超时：probe 里授权未决时最多等 25s（用户点"检查设备"后要看到反馈，
     * 不能无限挂着）。再加扫描 8s + 系统查询 5s 的余量，60s 足够收尾。
     * 定时器只建一次：probe 可被反复点击，每次 new 会让旧定时器成为
     * 永不释放的 QObject 子对象（内存随点击次数线性增长）。 */
    if (!m_bleProbeTimeout) {
        m_bleProbeTimeout = new QTimer(this);
        m_bleProbeTimeout->setSingleShot(true);
        connect(m_bleProbeTimeout, &QTimer::timeout, this, [this]() {
            if (m_bleProbeProc && m_bleProbeProc->state() != QProcess::NotRunning) {
                qDebug() << "[LightMonitor] BLE probe 超时, 杀进程";
                m_bleProbeProc->kill();
            }
        });
    }
    m_bleProbeTimeout->start(60000);
#else
    qDebug() << "[LightMonitor] probeBleDiagnostics: 仅 macOS 需要";
#endif
}

void LightMonitor::onBleProbeFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    Q_UNUSED(exitStatus);
    QString diag;
    if (m_bleProbeTimeout)
        m_bleProbeTimeout->stop();
    if (m_bleProbeProc) {
        const QString output = QString::fromUtf8(m_bleProbeProc->readAllStandardOutput()).trimmed();
        qDebug() << "[LightMonitor] BLE probe exit=" << exitCode << "out=" << output;
        if (output.startsWith("CONNECTED", Qt::CaseInsensitive)) {
            diag.clear();          // 能连上就不需要任何引导
        } else if (output.startsWith("PAIRED_BUSY", Qt::CaseInsensitive)) {
            diag = QStringLiteral("busy");
        } else if (output.startsWith("SLOT_MISMATCH", Qt::CaseInsensitive)) {
            diag = QStringLiteral("slot");
        } else if (output.startsWith("PAIRED", Qt::CaseInsensitive)) {
            diag = QStringLiteral("paired");
        } else if (output.startsWith("FOUND", Qt::CaseInsensitive)) {
            diag = QStringLiteral("found");
        } else if (output.startsWith("BT_OFF", Qt::CaseInsensitive)) {
            diag = QStringLiteral("btoff");
        } else if (output.startsWith("NOPERM", Qt::CaseInsensitive)) {
            diag = QStringLiteral("noperm");
        } else {
            diag = QStringLiteral("absent");
        }
        m_bleProbeProc->deleteLater();
        m_bleProbeProc = nullptr;
    }
    if (diag != m_bleDiagnostic) {
        m_bleDiagnostic = diag;
        emit bleDiagnosticChanged();
        qDebug() << "[LightMonitor] BLE 诊断状态:" << (diag.isEmpty() ? "connected/none" : diag);
    }
}

void LightMonitor::openBluetoothSettings()
{
#ifdef Q_OS_MACOS
    /* 实测 macOS 26：com.apple.settings.Bluetooth 会落到“通用”，
     * com.apple.Bluetooth 才正确打开蓝牙面板（14/15 也兼容）。 */
    QDesktopServices::openUrl(QUrl(QStringLiteral("x-apple.systempreferences:com.apple.Bluetooth")));
#else
    qDebug() << "[LightMonitor] openBluetoothSettings: 当前平台无需系统蓝牙设置页";
#endif
}

void LightMonitor::openBluetoothPrivacySettings()
{
#ifdef Q_OS_MACOS
    /* 诊断出 noperm 时用：CoreBluetooth 被 TCC 拦截不会报错，只会静默不回调，
     * 用户看到的现象和"设备不在附近"一模一样，必须直接送到授权开关。
     * macOS 13+ 的隐私面板锚点是 Privacy_Bluetooth（14/15/26 一致）。 */
    QDesktopServices::openUrl(QUrl(QStringLiteral(
        "x-apple.systempreferences:com.apple.preference.security?Privacy_Bluetooth")));
#else
    qDebug() << "[LightMonitor] openBluetoothPrivacySettings: 仅 macOS";
#endif
}

void LightMonitor::openDiagnosticSettings()
{
    /* probe 是异步的：QML 里"先 probe 再读 bleDiagnostic"必然拿到上一次的结论，
     * 所以由这里统一分派。语义：
     *   noperm                 -> 隐私与安全性 → 蓝牙（授权开关）
     *   btoff/paired/busy/found-> 系统蓝牙面板（连接/配对都在那里）
     *   slot/absent            -> 不打开任何面板：要动的是设备本身
     *                             （按键唤醒 / 关机后按 C 键切槽），软件帮不上 */
    const QString d = m_bleDiagnostic;
    if (d == QStringLiteral("noperm")) {
        openBluetoothPrivacySettings();
    } else if (d == QStringLiteral("btoff") || d == QStringLiteral("paired")
               || d == QStringLiteral("busy") || d == QStringLiteral("found")) {
        openBluetoothSettings();
    } else {
        qDebug() << "[LightMonitor] openDiagnosticSettings: 无需打开系统面板, diag=" << d;
    }
}

/* 探测 VibeKey 蓝牙设备是否已配对/在线。通过独立的 QProcess 运行
 * ble_led_worker.py status，避免与 LED 写入进程（m_process）互相干扰。 */
void LightMonitor::checkBleConnection()
{
    // 常驻 BLE 进程已真正握住链路(READY)：它就是连接状态的唯一权威。
    // 此时不再跑 status 探测——既避免周期性开/关设备造成的无线电链接抖动
    // （弱适配器上尤其明显，正是“显示断开但实际连着”的根源），也避免 racy 的
    // ConnectionStatus 轮询把 m_bleConnected 误判为断开、进而 kill 掉常驻进程。
    if (m_bleServeProc && m_bleServeReady) {
        if (!m_bleConnected) {
            m_bleConnected = true;
            m_bleDeviceName = QStringLiteral("VibeKey-F3");
            emit bleConnectedChanged();
            emit bleDeviceNameChanged();
            updateChannel();
        }
        return;
    }

    /* 配置 / BLE OTA 独占 GATT 期间禁止跑 status 探测：此时设备可能正在重启，
     * 去 open/GATT 已离线设备会卡住很久，还会抢独占连接。恢复后由 resume 流程接管。 */
    if (m_serveSuppressed)
        return;
    /* serve 恢复已排期（延迟 2s）：等 serve 直接建链，避免同一时刻再起一个 status
     * 探测和它并发抢 GATT。serve 失败退出后 onBleServeFinished 会补 probe。 */
    if (m_serveResumeTimer.isActive())
        return;

    /* ★ 12-29: serve 正在启动/握手（尚未 READY）期间暂时不要起 status 探测：
     * serve 自己会建立 GATT 链路，并发 status 会打开同一设备做连接检查/服务发现，
     * 既拖慢 serve 握手（READY 变晚 → 自动读配置推迟），也可能引起 AccessDenied。
     * serve 若意外退出，onBleServeFinished 会立即补一次 status 兜底。
     * 只跳过启动后的握手窗口(12s)：若 serve 长时间卡在未 READY，仍恢复 status 探测，
     * 避免界面永久停在“未连接”。 */
    if (m_bleServeProc && m_serveStartTimer.isValid()
            && m_serveStartTimer.elapsed() < 12000
            && !m_bleForceDiscOnNextFail)
        return;

    /* ★ 11-25: 蓝牙权限被拒/未授权时**停止常规轮询**，改低频退避。
     *
     * 成因（实测 tccd 日志：6 小时 160 次弹窗、一次都没授权成功；
     * 当时的轮询周期是 3s，现已放宽到 10s，但机制完全相同）：
     *   每轮一次新 python 进程 → 每次碰 CoreBluetooth 都是一次新的 TCC 询问；
     *   旧 status 只等 6s 就退出，进程一退系统把弹窗撤掉，用户根本来不及点。
     *   于是"关掉就马上再弹"，永远点不完。
     *
     * worker 侧已改成：授权未决时把进程留住等用户选择（见 _await_authorization）。
     * 但若用户明确拒绝，继续按常规周期只会白刷 —— 退到 30s 一次，
     * 让用户有时间去「隐私与安全性 → 蓝牙」把开关打开，无需重启客户端。 */
    if (m_bleNoPerm && m_bleNoPermTimer.isValid()
            && m_bleNoPermTimer.elapsed() < 30000) {
        return;   // 退避窗口内不再发起探测
    }
    m_bleNoPermTimer.restart();   // 本次探测起，重新计退避窗口

    if (m_bleProc && m_bleProc->state() != QProcess::NotRunning)
        return;

    m_bleProc = new QProcess(this);
    connect(m_bleProc, &QProcess::finished, this, &LightMonitor::onBleCheckFinished);
    /* 硬超时：授权未决时 worker 会留在原地等用户点系统弹窗（最长 90s），
     * 期间进程不能变成永久僵尸。给一个略大于 worker 预算的上限，
     * 超时就杀掉并当作"仍无权限"处理（下一轮退避再试）。
     * 正常路径（已授权）通常 <1s 就返回，这个定时器不会触发。
     * 定时器只建一次：本函数每轮轮询都被调一次，每次 new 会持续泄漏 QObject。 */
    if (!m_bleProcTimeout) {
        m_bleProcTimeout = new QTimer(this);
        m_bleProcTimeout->setSingleShot(true);
        connect(m_bleProcTimeout, &QTimer::timeout, this, [this]() {
            if (m_bleProc && m_bleProc->state() != QProcess::NotRunning) {
                qDebug() << "[LightMonitor] BLE status 超时(设备离线/栈卡住), 杀进程并按断开采信";
                /* 超时后不能继续把 m_bleConnected 留在 true：设备重启/断开时
                 * 一次 status 卡住几十秒，就是界面长时间显示“已连接”的直接原因。 */
                m_bleForceDiscOnNextFail = true;
                m_bleProc->kill();
            }
        });
    }
#ifdef Q_OS_WIN
    /* 原生 WinRT status 正常 <0.5s；5s 不返回就是卡在离线设备/GATT 上 */
    m_bleProcTimeout->start(5000);
#else
    m_bleProcTimeout->start(100000);   // 100s > macOS worker 的 90s 授权等待预算
#endif
    /* worker 把真正的原因（ModuleNotFoundError / 蓝牙未授权 / 适配器错误）
     * 都打在 stderr，stdout 只剩一句 DISCONNECTED。不读 stderr 的话，界面
     * 只显示"未连接"，日志里也查不到为什么 —— 实测过一个案例：本机
     * ~/.local 的旧 bleak 劫持了内置版本，所有 BLE 功能静默失效。 */
    connect(m_bleProc, &QProcess::readyReadStandardError, this, [this]() {
        if (!m_bleProc) return;
        const QByteArray err = m_bleProc->readAllStandardError();
        if (!err.isEmpty())
            qDebug() << "[LightMonitor] BLE status stderr:" << QString::fromUtf8(err).trimmed();
    });

    QString worker = findBleWorkerScript();
    QString appDir = QCoreApplication::applicationDirPath();
    m_bleProc->setWorkingDirectory(appDir);
    /* ★ 11-23 原来每次轮询都打一行 → 日志被刷爆；只在结果变化时打(见下)。 */
    startBleWorker(m_bleProc, worker, {QStringLiteral("status")});
}

void LightMonitor::onBleCheckFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    Q_UNUSED(exitStatus);
    bool connected = false;
    bool noPerm = false;
    QString name;
    int battery = -1;

    if (m_bleProc) {
        /* ★ 11-23: 把 worker 的 stderr 也打出来 —— 里面是"为什么判成未连接"
         * 的现场（DEBUG: no addr resolved / from_bluetooth_address_async=None
         * / pnp enumeration empty ...）。不收集的话，客户端只能看到一句
         * "未连接"，客户和我们都没法判断原因。 */
        {
            QByteArray err = m_bleProc->readAllStandardError();
            if (!err.trimmed().isEmpty())
                qDebug() << "[LightMonitor] BLE status stderr:"
                         << QString::fromUtf8(err).trimmed();
        }
        QByteArray out = m_bleProc->readAllStandardOutput();
        QString output = QString::fromUtf8(out).trimmed();
        {   /* ★ 11-23 只在输出变化时打印（结果通常不变） */
            static QString lastOut;
            static int lastExit = -1;
            if (output != lastOut || exitCode != lastExit) {
                lastOut = output;
                lastExit = exitCode;
                qDebug() << "[LightMonitor] BLE status exit=" << exitCode << "out=" << output;
            }
        }
        /* NOPERM：蓝牙权限被拒或授权框等待超时。
         * 置标记 → checkBleConnection 的轮询退避到 30s，避免无限刷系统弹窗；
         * 同时把诊断态设为 noperm，让界面直接给出"去授权"的引导，
         * 而不是让用户去折腾设备（此时设备可能就好好连着）。 */
        if (output.startsWith("NOPERM", Qt::CaseInsensitive)) {
            noPerm = true;
        } else if (output.startsWith("CONNECTED", Qt::CaseInsensitive)) {
            connected = true;
            name = "VibeKey-F3";
            QStringList parts = output.split(' ');
            if (parts.size() > 1) {
                int tmp = parts[1].toInt();
                battery = (tmp >= 0 && tmp <= 100) ? tmp : -1;
            }
        }
        m_bleProc->deleteLater();
        m_bleProc = nullptr;
    }
    if (m_bleProcTimeout)
        m_bleProcTimeout->stop();

    /* NOPERM 不会自己恢复：用户必须去系统设置里授权。
     * 这里只负责**降频**（见 checkBleConnection 的 30s 退避）并给出诊断态，
     * 不再继续按常规周期撞 TCC —— 那正是"弹窗关掉就再弹"的直接来源。
     * 一旦授权被打开，下一轮退避探测会拿到 CONNECTED 并自动清掉诊断态。 */
    if (noPerm) {
        m_bleNoPerm = true;
        if (m_bleDiagnostic != QStringLiteral("noperm")) {
            m_bleDiagnostic = QStringLiteral("noperm");
            emit bleDiagnosticChanged();
        }
        qDebug() << "[LightMonitor] BLE 无权限：轮询退避到 30s";
    } else {
        m_bleNoPerm = false;
    }

    /* ★ 12-29: status 探测在飞行期间 serve 启动了（尚未 READY）：这次结果已过期，
     * 直接丢弃，避免把 serve 正在建立的链路误判成断开，也避免与 serve 的
     * GATT 发现并发。serve 结束后 onBleServeFinished 会立即补一次 status。 */
    if (m_bleServeProc && !m_bleServeReady && !m_serveSuppressed
            && m_serveStartTimer.isValid() && m_serveStartTimer.elapsed() < 12000
            && !m_bleForceDiscOnNextFail) {
        return;
    }

    // 去抖（迟滞）：出现一次 CONNECTED 立即判定为已连接并清零计数；
    // 只有连续 kBleDiscThreshold 次 DISCONNECTED 才真正判定为断开。
    //
    // 关键修正：当常驻 BLE 进程已真正握住链路(READY)时，以它为唯一权威——
    // 忽略 racy 的 status 轮询结果。BLE HID 设备空闲时无线电链接会瞬时掉线，
    // ConnectionStatus 会闪，但 serve 进程持稳的那条 GATT 链接才是“实际连着”
    // 的真实体现。否则轮询的瞬时 DISCONNECTED 会把 m_bleConnected 误判断开，
    // 进而触发 stopBleServe() 杀掉常驻进程、灯控随之失效，并让 UI 反复横跳。
    const bool forceDisc = m_bleForceDiscOnNextFail;
    m_bleForceDiscOnNextFail = false;
    const bool wasConnected = m_bleConnected;
    bool serveAuthoritative = (m_bleServeProc && m_bleServeReady);
    bool effective = false;
    if (serveAuthoritative) {
        // serve 握着真实链路：设备名沿用已设的 "VibeKey-F3"，避免轮询偶发
        // DISCONNECTED(空 name) 把显示名清空。
        effective = true;
        name = QStringLiteral("VibeKey-F3");
        m_bleDiscStreak = 0;
    } else if (connected) {
        m_bleDiscStreak = 0;
        effective = true;
    } else if (m_bleConnected) {
        // 曾判定连接：迟滞去抖 —— 连续 kBleDiscThreshold 次 DISCONNECTED 才真正
        // 断开（BLE HID 空闲瞬时掉线会闪 ConnectionStatus，避免 UI 反复横跳）。
        // 12-19: 若由配置失败/serve 启动失败触发(forceDisc)，这一次直接采信。
        ++m_bleDiscStreak;
        if (forceDisc) m_bleDiscStreak = kBleDiscThreshold;
        effective = (m_bleDiscStreak < kBleDiscThreshold);
    } else {
        // 从未连上（或已确认断开）：本次结果即权威，不再攒断开计数。
        // 修复: 启动即无 BLE 时, 首次 DISCONNECTED 被去抖成"仍连接"
        // (streak 0→1 < 阈值2) → 误显示已连接并触发 BLE 自动读/拉起 serve。
        // 去抖只对"曾经连着、可能瞬时抖动"有意义; 从未连接就无从谈抖动。
        effective = false;
    }

    if (effective != m_bleConnected || (effective && name != m_bleDeviceName)) {
        m_bleConnected = effective;
        m_bleDeviceName = effective ? name : QString();
        emit bleConnectedChanged();
        emit bleDeviceNameChanged();
        /* 断开时清掉旧版本，避免顶栏残留“已连接 VibeKey-F3 vX.Y.Z” */
        if (!effective && !m_bleDeviceVersion.isEmpty()) {
            m_bleDeviceVersion.clear();
            emit bleDeviceVersionChanged();
        }
        updateChannel();
        /* 连上即清除诊断态：之前的"设备在附近但没连"引导已过期，
         * 留着会让 UI 在已连接时仍显示配对提示。 */
        if (m_bleConnected && !m_bleDiagnostic.isEmpty()) {
            m_bleDiagnostic.clear();
            emit bleDiagnosticChanged();
        }
        qDebug() << "[LightMonitor] BLE" << (m_bleConnected ? "CONNECTED" : "DISCONNECTED")
                 << "(discStreak=" << m_bleDiscStreak << ")";
    }

    /* 12-19: 确认断开就立刻清掉 BLE 电量，别让上一次连接残留的数值继续挂在界面上
     * （UI 侧 effectiveBatteryPercent 也加了 bleConnected 门控，这里从数据源头再兜一层）。 */
    if (!effective && m_bleBatteryPercent != -1) {
        m_bleBatteryPercent = -1;
        emit bleBatteryPercentChanged();
    }

    // 电量独立刷新：即使连接状态没变，电量变化也要及时更新显示。
    // serve READY 时电量由 serve 的 BATTERY 行负责；若此前已在途的 status 返回 -1
    // 不能覆盖 serve 读到的有效电量，只有拿到有效值才更新。
    if ((!serveAuthoritative || battery >= 0) && m_bleBatteryPercent != battery) {
        m_bleBatteryPercent = battery;
        emit bleBatteryPercentChanged();
    }

    /* ★ 12-29: 断开态本轮 worker 结束后 500ms 立即补查，不再干等下一个 2s 定时 tick。
     * 原生 status 现已走 WinRT 快速枚举（~0.1~0.3s），补查能在一秒内翻成“已连接”，
     * 换连另一台设备/刚开上位机时见效最明显；checkBleConnection 内部自带
     * m_bleProc 防重入，且 serve 启动/配置独占/无权限退避期不会触发。 */
    if (wasConnected && !effective && !m_bleConnected && m_bleTimer && m_bleTimer->isActive()
            && m_bleTimer->interval() <= 2000
            && !m_bleServeProc && !m_serveSuppressed && !m_bleNoPerm) {
        QTimer::singleShot(500, this, &LightMonitor::checkBleConnection);
    }

    /* serve 意外退出后的重启：等本轮 status 确认设备确实还在线再排期。
     * 之前是 probe 与 1s 后的 serve 重启同时进行，离线/重启中的设备会让两个
     * 进程互相拖死，界面停在旧的“已连接”。 */
    if (m_serveRestartAfterCheck) {
        m_serveRestartAfterCheck = false;
        if (m_bleConnected && !m_bleServeProc && !m_serveSuppressed)
            scheduleBleServeRestart();
    }
}

void LightMonitor::onProcessFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    Q_UNUSED(exitStatus);
    // 若上一次发送走的是 USB，结束后释放串口占用，让探测线程恢复
    if (m_viaUsb) {
        if (m_portDetector) m_portDetector->setPortInUse(false);
        m_viaUsb = false;
    }

    QByteArray stdout_data = m_process->readAllStandardOutput();
    QByteArray stderr_data = m_stderrBuf;
    m_stderrBuf.clear();
    m_stdoutBuf.clear();

    QString output = QString::fromUtf8(stdout_data).trimmed();
    QString errOutput = QString::fromUtf8(stderr_data).trimmed();

    qDebug() << "[LightMonitor] exit=" << exitCode << "stdout=" << output << "stderr=" << errOutput;

    if (exitCode != 0 || output.contains("ERROR")) {
        QString msg = output.isEmpty() ? errOutput : output;
        qDebug() << "[LightMonitor] LED failed:" << msg;
    }

    m_process->deleteLater();
    m_process = nullptr;

    // 补发 USB 发送期间被合并的最新状态。例：任务完成→idle 的绿灯下发若落在
    // 上一次（busy 红灯）USB 发送窗口内被缓存，此处统一补发，确保灯最终与状态一致。
    if (m_usbPending) {
        m_usbPending = false;
        if (m_desiredState != m_lastSentState)
            sendState(m_desiredState);
    }
}
