#include "OtaManager.h"
#include "PortDetector.h"
#include "LightMonitor.h"
#include "ReleasesModel.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QStandardPaths>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonParseError>
#include <QDebug>
#include <QProcessEnvironment>
#include <algorithm>
#include "WorkerRuntime.h"

OtaManager::OtaManager(QObject *parent)
    : QObject(parent)
    , m_portDetector(nullptr)
    , m_otaProcess(nullptr)
    , m_netProcess(nullptr)
    , m_progress(0)
    , m_transferring(false)
    , m_verifyWarned(false)
    , m_releasesModel(new ReleasesModel(this))
    , m_netBusy(false)
    , m_netProgress(-1)
{
    /* 12-19: ota/net 默认走原生 vibekey_worker；只有 legacy 回退开关打开才解析系统 Python */
    if (WorkerRuntime::legacyPythonWorkers())
        m_pythonPath = WorkerRuntime::legacyPythonPath();
}

QAbstractItemModel* OtaManager::releasesModel() const
{
    return m_releasesModel;   /* ReleasesModel* → QAbstractItemModel* 上行转换 */
}

/* ---- 09-13 固件新版本提醒 ---- */

void OtaManager::setPortDetector(PortDetector *detector)
{
    m_portDetector = detector;
    if (m_portDetector) {
        /* 设备插拔 / 固件版本变化 → 重算"是否有新固件"(在线列表已缓存, 不必重新联网) */
        connect(m_portDetector, &PortDetector::deviceVersionChanged,
                this, &OtaManager::refreshFwUpdateState);
        connect(m_portDetector, &PortDetector::deviceConnectedChanged,
                this, &OtaManager::refreshFwUpdateState);
        connect(m_portDetector, &PortDetector::deviceConnectedChanged,
                this, &OtaManager::clearStaleConnectionStatus);
    }
}

void OtaManager::setLightMonitor(LightMonitor *monitor)
{
    m_lightMonitor = monitor;
    if (m_lightMonitor) {
        /* 蓝牙连上 / 版本透传到达 → 重算"是否有新固件"(与 USB 同源, 仅连蓝牙也提醒) */
        connect(m_lightMonitor, &LightMonitor::bleDeviceVersionChanged,
                this, &OtaManager::refreshFwUpdateState);
        connect(m_lightMonitor, &LightMonitor::bleConnectedChanged,
                this, &OtaManager::refreshFwUpdateState);
        connect(m_lightMonitor, &LightMonitor::bleConnectedChanged,
                this, &OtaManager::clearStaleConnectionStatus);
    }
}

/* 设备已连接后，之前"未检测到设备/未检测到蓝牙设备"的旧提示应自动消失，
 * 否则传输完成卡片会一直挂着一行过期警告。 */
void OtaManager::clearStaleConnectionStatus()
{
    if (m_transferring)
        return;
    const bool online = (m_portDetector && m_portDetector->deviceConnected())
                        || (m_lightMonitor && m_lightMonitor->bleConnected());
    if (!online)
        return;
    if (m_statusMessage.startsWith(QStringLiteral("未检测到蓝牙设备"))
            || m_statusMessage.startsWith(QStringLiteral("未检测到设备")))
        setStatus(QString());
}

/* 逐段只取开头的数字部分: 兼容 "v1.4.43"、":1.4.43"、"1.4.43-rc1" 等带前缀/后缀的写法，
 * 避免 toInt() 整段失败返回 0 把 ":1.4.43" 误判成比 "1.3.4" 新。 */
static int vkVersionPart(const QString &s)
{
    int i = 0;
    while (i < s.size() && !s.at(i).isDigit()) ++i;
    int v = 0;
    while (i < s.size() && s.at(i).isDigit()) {
        v = v * 10 + (s.at(i).unicode() - '0');
        ++i;
    }
    return v;
}

int OtaManager::cmpVersion(const QString &a, const QString &b)
{
    const QStringList pa = a.split('.', Qt::SkipEmptyParts);
    const QStringList pb = b.split('.', Qt::SkipEmptyParts);
    const int n = qMax(pa.size(), pb.size());
    for (int i = 0; i < n; ++i) {
        const int va = (i < pa.size()) ? vkVersionPart(pa[i]) : 0;
        const int vb = (i < pb.size()) ? vkVersionPart(pb[i]) : 0;
        if (va != vb) return va - vb;
    }
    return 0;   /* 相等 */
}

void OtaManager::checkFirmwareUpdate(bool silent)
{
    if (m_netBusy) return;                  /* 已有网络操作在跑, 跳过本次自检 */
    m_fwCheckSilent = silent;
    m_netProgress = -1;
    emit netProgressChanged();
    setNetBusy(true);
    if (!silent) setStatus("正在检查固件更新...");
    startNetWorker({"list"});               /* list 默认只列 .bin 固件 */
}

void OtaManager::downloadLatestFirmware()
{
    if (m_latestFwIndex < 0) {
        setStatus("暂无可用固件版本，请先刷新在线列表");
        return;
    }
    downloadRelease(m_latestFwIndex);
}

void OtaManager::refreshFwUpdateState()
{
    /* 在线列表里挑 tag=vX.Y.Z 中版本号最大的一条, 作为"最新在线固件" */
    QString best;
    int bestIdx = -1;
    const int n = m_releasesModel ? m_releasesModel->count() : 0;
    for (int i = 0; i < n; ++i) {
        const QVariantMap m = m_releasesModel->at(i);
        QString ver = m.value("tag").toString().trimmed();
        if (ver.startsWith('v') || ver.startsWith('V')) ver = ver.mid(1);
        if (ver.isEmpty()) continue;
        if (best.isEmpty() || cmpVersion(ver, best) > 0) { best = ver; bestIdx = i; }
    }

    const bool listChanged = (best != m_latestFwVersion) || (bestIdx != m_latestFwIndex);
    m_latestFwVersion = best;
    m_latestFwIndex = bestIdx;

    /* 与【已连接设备】固件版本比对: USB 优先; 只连蓝牙时用 BLE 透传的版本(与 USB 同源)。
     * 两者都没有(没连设备)则无从判断, 不提醒。 */
    QString cur;
    if (m_portDetector && !m_portDetector->deviceVersion().isEmpty())
        cur = m_portDetector->deviceVersion();
    else if (m_lightMonitor)
        cur = m_lightMonitor->bleDeviceVersion();
    const bool avail = (!best.isEmpty() && !cur.isEmpty() && cmpVersion(best, cur) > 0);
    const bool availChanged = (avail != m_fwUpdateAvailable);
    m_fwUpdateAvailable = avail;

    if (listChanged || availChanged) emit fwUpdateChanged();
    if (availChanged && avail) emit firmwareUpdateAvailable(best, cur);

    /* 设备刚上线但还没有在线列表(启动自检失败/尚未跑) → 补一次静默拉取, 保证
     * "连上设备(USB 或蓝牙)即能对比出固件有没有新版"。只尝试一次, 防反复联网。 */
    const bool online = (m_portDetector && m_portDetector->deviceConnected())
                        || (m_lightMonitor && m_lightMonitor->bleConnected());
    if (!m_fwAutoTried && n == 0 && !m_netBusy && online) {
        m_fwAutoTried = true;
        checkFirmwareUpdate(true);
    }
}

OtaManager::~OtaManager()
{
    cancelTransfer();
    if (m_netProcess && m_netProcess->state() != QProcess::NotRunning) {
        m_netProcess->kill();
        m_netProcess->waitForFinished(2000);
    }
    if (m_netProcess) {
        m_netProcess->deleteLater();
        m_netProcess = nullptr;
    }
}

QString OtaManager::findScript(const QString &scriptName)
{
    // 在可执行文件目录和源码目录中查找 python worker 脚本
    QString appDir = QCoreApplication::applicationDirPath();
    QStringList dirs = {
        appDir,                                   // 可执行文件同目录
        appDir + "/workers",                      // 运行目录下的 workers/ 子目录
        appDir + "/..",                           // 上一级目录 (开发环境)
        appDir + "/../workers",
        appDir + "/../..",                        // 项目源码目录
        appDir + "/../../workers",
        appDir + "/../../..",                     // CMakeLists.txt 所在目录
        appDir + "/../../../workers"
    };
    for (const QString &dir : dirs) {
        QString p = dir + "/" + scriptName;
        if (QFile::exists(p)) return p;
    }
    qWarning() << scriptName << "not found in" << appDir;
    return scriptName;
}

QString OtaManager::findWorkerScript()
{
    return findScript("ota_worker.py");
}

void OtaManager::selectFirmware(const QString &filePath)
{
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        setStatus("无法读取固件文件");
        return;
    }

    QByteArray data = file.readAll();
    m_firmwarePath = filePath;
    file.close();

    QFileInfo info(filePath);
    m_firmwareInfo = QString("%1 (%2 字节)").arg(info.fileName()).arg(data.size());
    emit firmwareInfoChanged();

    setStatus(QString("已选择固件: %1").arg(info.fileName()));
    qDebug() << "Firmware loaded:" << data.size() << "bytes";
}

void OtaManager::startTransfer(const QString &transport)
{
    if (m_transferring) {
        setStatus("正在传输中...");
        return;
    }

    if (m_firmwarePath.isEmpty()) {
        setStatus("请先选择固件文件");
        return;
    }

    /* 12-23: 重新编译固件后不重新浏览选择、直接再次点升级时，按磁盘上最新文件刷新
       「文件名 (N 字节)」显示（worker 读取的本来就是 m_firmwarePath，会用新内容）；
       文件被移走/删除则直接拦下，避免 worker 读不到文件才报错。 */
    {
        const QFileInfo fi(m_firmwarePath);
        if (!fi.exists() || !fi.isFile()) {
            setStatus("固件文件不存在：请重新选择固件");
            return;
        }
        const QString latestInfo = QString("%1 (%2 字节)").arg(fi.fileName()).arg(fi.size());
        if (latestInfo != m_firmwareInfo) {
            m_firmwareInfo = latestInfo;
            emit firmwareInfoChanged();
        }
    }

    /* 12-23: 通道选择 —— 显式指定优先；空=自动(USB 优先, 只连蓝牙时走蓝牙) */
    const bool usbReady = m_portDetector && !m_portDetector->devicePort().isEmpty();
    const bool bleReady = m_lightMonitor && m_lightMonitor->bleConnected();
    bool useBle = false;
    if (transport.compare(QLatin1String("ble"), Qt::CaseInsensitive) == 0) {
        useBle = true;
    } else if (transport.compare(QLatin1String("usb"), Qt::CaseInsensitive) == 0) {
        useBle = false;
    } else {
        useBle = !usbReady && bleReady;
    }

    if (useBle) {
        if (!bleReady) {
            setStatus("未检测到设备：请先通过 USB 或蓝牙连接 VibeKey-F3");
            return;
        }
        /* 蓝牙 BLE OTA 需要设备固件 >= 2.0.0；旧固件只能走 USB 串口升级。 */
        QString curVer;
        if (m_portDetector && m_portDetector->deviceConnected()
                && !m_portDetector->deviceVersion().isEmpty())
            curVer = m_portDetector->deviceVersion();
        else if (m_lightMonitor)
            curVer = m_lightMonitor->bleDeviceVersion();
        if (curVer.isEmpty() || cmpVersion(curVer, QStringLiteral("2.0.0")) < 0) {
            setStatus("蓝牙 BLE 升级需要设备固件版本 2.0.0 及以上，请改用 USB 串口升级");
            return;
        }
        setStatus("正在通过蓝牙启动升级...");
        m_otaTransport = QStringLiteral("ble");
        /* 暂停常驻 BLE serve(0xFF00 轮询), 避免与 OTA 会话抢连接/带宽; 结束后 resumeBleServe */
        if (m_lightMonitor) m_lightMonitor->pauseBleServe();
        m_otaProcess = new QProcess(this);
        /* 升级前版本直接取常驻 serve 已上报的版本，带给 ota-ble worker 做升级后比对；
         * 不在暂停 serve 后另开 0xFF03 预读，避免撞 Windows 释放 GATT 的窗口，
         * 也不额外占用 OTA 启动时间。 */
        QProcessEnvironment otaEnv = QProcessEnvironment::systemEnvironment();
        otaEnv.insert(QStringLiteral("VIBEKEY_OTA_OLD_VERSION"), curVer);
        m_otaProcess->setProcessEnvironment(otaEnv);
        connect(m_otaProcess, &QProcess::readyReadStandardOutput, this, &OtaManager::onProcessReadyRead);
        connect(m_otaProcess, &QProcess::finished, this, &OtaManager::onProcessFinished);
        connect(m_otaProcess, &QProcess::errorOccurred, this, &OtaManager::onProcessError);
        WorkerRuntime::startWorker(m_otaProcess, m_pythonPath, QStringLiteral("ota-ble"),
                                   findScript("ota_ble_worker.py"), {m_firmwarePath});
        m_transferring = true;
        m_verifyWarned = false;
        m_progress = 0;
        emit transferringChanged();
        emit progressChanged();
        return;
    }

    // 端口完全由共享探测器决定（已自动识别到 VibeKey 设备）
    QString port = m_portDetector ? m_portDetector->devicePort() : QString();
    if (port.isEmpty()) {
        setStatus("未检测到设备：请先通过 USB 或蓝牙连接 VibeKey-F3");
        return;
    }

    QString workerScript = findWorkerScript();

    setStatus("正在启动升级...");
    m_otaTransport = QStringLiteral("usb");

    // 通知共享探测器：串口将被本进程占用，暂停探测避免抢端口
    if (m_portDetector) m_portDetector->setPortInUse(true);
    // 彻底停掉轮询定时器，避免 CONF 查询包混入固件流导致设备端 CRC 校验失败
    if (m_portDetector) m_portDetector->pausePolling();

    m_otaProcess = new QProcess(this);
    connect(m_otaProcess, &QProcess::readyReadStandardOutput, this, &OtaManager::onProcessReadyRead);
    connect(m_otaProcess, &QProcess::finished, this, &OtaManager::onProcessFinished);
    connect(m_otaProcess, &QProcess::errorOccurred, this, &OtaManager::onProcessError);

    WorkerRuntime::startWorker(m_otaProcess, m_pythonPath, QStringLiteral("ota"), workerScript,
                               {port, m_firmwarePath});

    m_transferring = true;
    m_verifyWarned = false;   /* 新一次升级重置版本未变化标记 */
    m_progress = 0;
    emit transferringChanged();
    emit progressChanged();
}

void OtaManager::clearResult()
{
    if (m_transferring)
        return;
    if (m_progress != 0) {
        m_progress = 0;
        emit progressChanged();
    }
    if (!m_statusMessage.isEmpty()) {
        m_statusMessage.clear();
        emit statusMessageChanged();
    }
    m_verifyWarned = false;
}

void OtaManager::cancelTransfer()
{
    if (m_otaProcess) {
        /* 用户手动取消：先断开进程信号再 kill，避免 kill 触发的 crashed/errorOccurred
         * 走进 onProcessError 被当成"升级程序崩溃"，并抢先把进度/状态改乱。 */
        m_otaProcess->disconnect(this);
        if (m_otaProcess->state() != QProcess::NotRunning) {
            m_otaProcess->kill();
            m_otaProcess->waitForFinished(3000);
        }
        m_otaProcess->deleteLater();
        m_otaProcess = nullptr;
    }

    // 释放串口占用
    if (m_portDetector) m_portDetector->setPortInUse(false);
    if (m_portDetector) m_portDetector->resumePolling();
    if (m_otaTransport == QLatin1String("ble") && m_lightMonitor) m_lightMonitor->resumeBleServe();

    if (m_transferring) {
        m_transferring = false;
        m_progress = 0;
        emit transferringChanged();
        emit progressChanged();
        setStatus("传输已取消");
        /* 取消提示属于一次性反馈，显示几秒后自动消失，避免一直留在页面上。 */
        QTimer::singleShot(3000, this, [this]() {
            if (m_statusMessage == QStringLiteral("传输已取消"))
                setStatus(QString());
        });
    }
}

void OtaManager::onProcessReadyRead()
{
    if (!m_otaProcess) return;

    QByteArray output = m_otaProcess->readAllStandardOutput();
    QString text = QString::fromUtf8(output);

    QStringList lines = text.split("\n", Qt::SkipEmptyParts);
    for (const QString &line : lines) {
        QString trimmed = line.trimmed();
        if (trimmed.isEmpty()) continue;

        if (trimmed.startsWith("PROGRESS:")) {
            int pct = trimmed.mid(9).toInt();
            m_progress = pct;
            emit progressChanged();
        } else if (trimmed.startsWith("STATUS:")) {
            setStatus(trimmed.mid(7));
        } else if (trimmed.startsWith("ERROR:")) {
            m_transferring = false;
            emit transferringChanged();
            emit transferFailed(trimmed.mid(6));
        } else if (trimmed.startsWith("SIZE:")) {
            // 忽略
        } else if (trimmed.startsWith("VERIFY_OK:")) {
            /* "VERIFY_OK:" 共 10 个字符；原 mid(9) 会把冒号一起当版本号(":1.4.43")，
             * 导致紧跟着的固件版本比较把设备版本误判成更新而弹出"发现新固件"。 */
            QString ver = trimmed.mid(10).trimmed();
            while (ver.startsWith(':') || ver.startsWith('v') || ver.startsWith('V'))
                ver = ver.mid(1).trimmed();
            /* 12-19 修复"上面已连接的版本号慢半拍": OTA 重握手拿到的版本号是设备刚上线的最新值，
             * 立即回写 PortDetector（发 deviceVersionChanged），顶部状态栏和固件更新提醒
             * 不用等下一轮 1.5s 探测才刷新。 */
            if (m_portDetector && !ver.isEmpty())
                m_portDetector->reportDeviceVersion(ver);
            /* 12-23: 蓝牙 OTA 完成后同步刷新蓝牙侧版本(顶部版本号/固件更新提醒立即更新) */
            if (m_otaTransport == QLatin1String("ble") && m_lightMonitor && !ver.isEmpty())
                m_lightMonitor->setBleDeviceVersion(ver);
            setStatus(QString("设备已重新上线，版本 %1").arg(ver));
        } else if (trimmed == "VERIFY_WARN_SAME_VERSION") {
            /* 设备活着但版本未变：固件未真正生效（典型如设备端 CRC 校验失败回退旧固件）。
             * ⚠️ 08-27 修复: 原来只 setStatus(界面未显示 statusMessage, 警告被吞),
             * 且后续 DONE 仍触发"升级完成" → 用户看到成功提示但版本没变。
             * 现在升级为失败信号(醒目提示)并抑制 DONE 的成功提示。 */
            m_verifyWarned = true;
            m_transferring = false;
            emit transferringChanged();
            emit transferFailed("升级未生效：设备版本未变化（固件校验可能失败），请重试");
        } else if (trimmed == "VERIFY_FAIL") {
            // 重握手超时：设备未重新上线（检测窗口见 ota_worker.py 的 attempt 次数）
            m_transferring = false;
            emit transferringChanged();
            setStatus("设备未重新上线");
            emit transferFailed("升级可能失败：升级后设备未重新上线，请检查设备，如升级后出现异常可长按滚轮中键+电源开机后侧边黄灯闪烁进入安全模式进行升级");
        } else if (trimmed == "DONE") {
            if (m_verifyWarned) return;   /* 已按失败提示处理, 不再发"升级完成" */
            m_progress = 100;
            emit progressChanged();
            m_transferring = false;
            emit transferringChanged();
            emit transferComplete();
        }
    }
}

void OtaManager::onProcessFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    qDebug() << "OTA process finished:" << exitCode << exitStatus;

    // 释放串口占用
    if (m_portDetector) m_portDetector->setPortInUse(false);
    if (m_portDetector) m_portDetector->resumePolling();
    if (m_otaTransport == QLatin1String("ble") && m_lightMonitor) m_lightMonitor->resumeBleServe();

    if (m_otaProcess) {
        m_otaProcess->deleteLater();
        m_otaProcess = nullptr;
    }

    if (m_transferring) {
        m_transferring = false;
        emit transferringChanged();

        if (exitStatus == QProcess::CrashExit || exitCode != 0) {
            setStatus("升级进程异常退出");
            emit transferFailed("升级失败 (exit code: " + QString::number(exitCode) + ")");
        }
    }
}

void OtaManager::onProcessError(QProcess::ProcessError error)
{
    QString msg;
    switch (error) {
    case QProcess::FailedToStart:
        msg = "无法启动升级程序 (缺少 vibekey_worker 或安装不完整)";
        break;
    case QProcess::Crashed:
        msg = "升级程序崩溃";
        break;
    case QProcess::Timedout:
        msg = "升级程序超时";
        break;
    case QProcess::WriteError:
        msg = "写入错误";
        break;
    case QProcess::ReadError:
        msg = "读取错误";
        break;
    default:
        msg = "未知错误";
        break;
    }

    setStatus(msg);
    m_transferring = false;
    emit transferringChanged();
    emit transferFailed(msg);

    // 释放串口占用
    if (m_portDetector) m_portDetector->setPortInUse(false);
    if (m_portDetector) m_portDetector->resumePolling();
    if (m_otaTransport == QLatin1String("ble") && m_lightMonitor) m_lightMonitor->resumeBleServe();

    if (m_otaProcess) {
        m_otaProcess->deleteLater();
        m_otaProcess = nullptr;
    }
}

/* ============ 09-05: 网络获取固件 (Gitee Releases) ============ */

void OtaManager::setNetBusy(bool busy)
{
    if (m_netBusy == busy) return;
    m_netBusy = busy;
    emit netBusyChanged();
}

void OtaManager::startNetWorker(const QStringList &args)
{
    if (m_netProcess) {
        m_netProcess->deleteLater();
        m_netProcess = nullptr;
    }
    QString script = findScript("net_worker.py");
    m_netProcess = new QProcess(this);
    connect(m_netProcess, &QProcess::readyReadStandardOutput, this, &OtaManager::onNetReadyRead);
    connect(m_netProcess, &QProcess::finished, this, &OtaManager::onNetFinished);
    connect(m_netProcess, &QProcess::errorOccurred, this, &OtaManager::onNetError);
    qDebug() << "net_worker start:" << script << args;
    WorkerRuntime::startWorker(m_netProcess, m_pythonPath, QStringLiteral("net"), script, args);
}

void OtaManager::refreshReleases()
{
    if (m_netBusy) {
        setStatus("网络操作进行中...");
        return;
    }
    m_fwCheckSilent = false;   /* 手动刷新: 正常刷状态文案 */
    m_netProgress = -1;
    emit netProgressChanged();
    setNetBusy(true);
    setStatus("正在获取在线版本...");
    /* 10-05: 手动刷新传 force —— 绕过 net_worker 的 30min 缓存 TTL。
     * 本函数是**用户主动点击**触发的, 应当拿到实时结果;
     * 启动时的自动检查(checkFirmwareUpdate)则吃缓存, 以保护 Gitee 匿名配额。 */
    startNetWorker({"list", "bin", "force"});
}

void OtaManager::downloadRelease(int index)
{
    if (m_netBusy) {
        setStatus("网络操作进行中...");
        return;
    }
    if (index < 0 || index >= m_releasesModel->count()) {
        setStatus("请先选择要下载的版本");
        return;
    }
    QVariantMap rel = m_releasesModel->at(index);
    QString url = rel.value("url").toString();
    QString file = rel.value("file").toString();
    if (url.isEmpty()) {
        setStatus("该版本缺少下载地址");
        return;
    }
    if (file.isEmpty()) file = "firmware.bin";
    QString dest = QStandardPaths::writableLocation(QStandardPaths::TempLocation)
                   + "/vibekey_ota_" + file;
    m_netProgress = 0;
    emit netProgressChanged();
    setNetBusy(true);
    setStatus(QString("正在下载 %1 ...").arg(file));
    startNetWorker({"download", url, dest});
}

void OtaManager::onNetReadyRead()
{
    if (!m_netProcess) return;
    m_netStdout += m_netProcess->readAllStandardOutput();
    int idx;
    while ((idx = m_netStdout.indexOf('\n')) >= 0) {
        QByteArray lineB = m_netStdout.left(idx);
        m_netStdout.remove(0, idx + 1);
        QString line = QString::fromUtf8(lineB).trimmed();
        if (!line.isEmpty()) handleNetLine(line);
    }
}

void OtaManager::handleNetLine(const QString &trimmed)
{
    if (trimmed.startsWith("RELEASES_JSON:")) {
        parseReleases(trimmed.mid(14));
    } else if (trimmed.startsWith("DOWNLOAD_OK:")) {
        QString path = trimmed.mid(12);
        selectFirmware(path);                 // 复用本地固件校验/传输链路
        m_netProgress = -1;
        emit netProgressChanged();
        setNetBusy(false);
        setStatus("已下载固件，可点击「开始升级」");
    } else if (trimmed.startsWith("PROGRESS:")) {
        int pct = trimmed.mid(9).toInt();
        if (pct != m_netProgress) {
            m_netProgress = pct;
            emit netProgressChanged();
        }
    } else if (trimmed.startsWith("STATUS:")) {
        setStatus(trimmed.mid(7));
    } else if (trimmed.startsWith("ERROR:")) {
        m_netProgress = -1;
        emit netProgressChanged();
        setNetBusy(false);
        emit netFailed(trimmed.mid(6));
    }
}

void OtaManager::parseReleases(const QString &json)
{
    QJsonParseError perr;
    QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &perr);
    if (perr.error != QJsonParseError::NoError || !doc.isArray()) {
        qWarning() << "parseReleases error:" << perr.errorString();
        setNetBusy(false);
        emit netFailed("在线版本列表解析失败");
        return;
    }
    /* 先构建本地列表, 再原子塞入模型(beginResetModel/endResetModel);
     * 避免在 QML 仍持有旧引用时反复 clear/append 触发 Qt 6.11 共享追加断言 */
    QList<QVariantMap> items;
    const QJsonArray arr = doc.array();
    for (const QJsonValue &v : arr) {
        if (!v.isObject()) continue;
        QJsonObject o = v.toObject();
        QVariantMap map;
        map["tag"]  = o.value("tag").toString();
        map["name"] = o.value("name").toString();
        map["date"] = o.value("date").toString();
        map["body"] = o.value("body").toString();
        map["file"] = o.value("file").toString();
        map["url"]  = o.value("url").toString();
        map["size"] = o.value("size").toDouble();
        items.append(map);
    }
    /* 与网页端 otaCmpRelease 一致：按版本号从新到旧排序，不依赖接口返回顺序。 */
    std::sort(items.begin(), items.end(), [](const QVariantMap &a, const QVariantMap &b) {
        const QString ta = a.value("tag").toString();
        const QString tb = b.value("tag").toString();
        const int c = OtaManager::cmpVersion(ta, tb);
        if (c != 0) return c > 0;
        return ta.localeAwareCompare(tb) > 0;
    });
    m_releasesModel->setReleases(items);
    /* 09-13: 刷新后重算"固件是否有新版本"(与已连接设备比对) */
    refreshFwUpdateState();
    if (!m_fwCheckSilent) {
        if (m_releasesModel->count() == 0) {
            setStatus("仓库暂无可用固件发布");
        } else {
            setStatus(QString("获取到 %1 个可用版本，请选择后下载").arg(m_releasesModel->count()));
        }
    }
    m_fwCheckSilent = false;   /* 复位: 后续默认非静默 */
    setNetBusy(false);
}

void OtaManager::onNetFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    if (m_netProcess) {
        m_netProcess->deleteLater();
        m_netProcess = nullptr;
    }
    // 若还处于忙碌态但没收到终止标记，说明进程异常退出
    if (m_netBusy) {
        m_netProgress = -1;
        emit netProgressChanged();
        setNetBusy(false);
        if (exitStatus == QProcess::CrashExit || exitCode != 0)
            emit netFailed(QString("网络操作异常退出 (exit code %1)").arg(exitCode));
    }
}

void OtaManager::onNetError(QProcess::ProcessError error)
{
    QString msg;
    switch (error) {
    case QProcess::FailedToStart: msg = "无法启动网络进程"; break;
    case QProcess::Crashed: msg = "网络进程崩溃"; break;
    default: msg = "网络进程错误"; break;
    }
    if (m_netProcess) {
        m_netProcess->deleteLater();
        m_netProcess = nullptr;
    }
    m_netProgress = -1;
    emit netProgressChanged();
    setNetBusy(false);
    emit netFailed(msg);
}

void OtaManager::setStatus(const QString &msg)
{
    m_statusMessage = msg;
    emit statusMessageChanged();
    qDebug() << "Status:" << msg;
}
