#include "WorkBuddyMonitor.h"
#include "LightMonitor.h"
#include "KeyConfigManager.h"
#include <QCoreApplication>
#include <QDir>
#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QStandardPaths>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QJsonParseError>
#include <QtConcurrent/QtConcurrentRun>
#include <exception>
#include "WorkerRuntime.h"
#include "WorkBuddyStatusReader.h"

/* 12-19: 按状态联动灯 —— 可配置的状态与目标灯（顺序即 UI 展示顺序） */
static const QStringList kLinkStatuses = {
    QStringLiteral("idle"), QStringLiteral("busy"), QStringLiteral("await"),
    QStringLiteral("alert"), QStringLiteral("error")
};
static const QStringList kLinkLights = {
    QStringLiteral("LED"), QStringLiteral("C1"), QStringLiteral("C2"), QStringLiteral("C3")
};
static const int kLinkCfgVersion = 2;   // v2: 每个状态最多一盏目标灯 {light, action, ...}；兼容读取 v1

WorkBuddyMonitor::WorkBuddyMonitor(QObject *parent)
    : QObject(parent)
    , m_timer(new QTimer(this))
    , m_blinkTimer(new QTimer(this))
    , m_blinkOn(false)
    , m_blinkMode(NoBlink)
    , m_proc(nullptr)
    , m_status("idle")
    , m_taskName()
    , m_active(false)
    , m_alert(false)
    , m_deviceLinked(false)
    , m_lightMonitor(nullptr)
    , m_keyConfig(nullptr)
    , m_todayRuns(0)
    , m_todaySuccess(0)
    , m_todayFail(0)
{
    /* 12-19: 默认走原生 WorkBuddyStatusReader（进程内，后台线程），不再解析/派生
     * Python；只有显式设置 VIBEKEY_LEGACY_PY_WORKERS=1 才回到旧脚本（用系统 Python）。 */
    m_legacyPython = WorkerRuntime::legacyPythonWorkers();
    if (m_legacyPython) {
        m_pythonPath = WorkerRuntime::legacyPythonPath();
    } else {
        m_statusWatcher = new QFutureWatcher<QJsonObject>(this);
        connect(m_statusWatcher, &QFutureWatcher<QJsonObject>::finished,
                this, &WorkBuddyMonitor::onNativeStatusReady);
    }

    connect(m_timer, &QTimer::timeout, this, &WorkBuddyMonitor::poll);
    /* 09-10: await/alert 态设备灯闪烁定时器（350ms 翻转, 与上位机面板 blink 同步）。
     * 仅经 BLE serve 快速写 stdin 才有意义; USB 单条命令 1~2s, 不会真闪但也不出错。 */
    m_blinkTimer->setInterval(350);
    connect(m_blinkTimer, &QTimer::timeout, this, &WorkBuddyMonitor::onBlinkTimeout);
    m_blinkTimer->stop();
    /* 08-31: 1s -> 3s。状态页展示的是 WorkBuddy 运行态, 3s 刷新足够,
     * 且每轮都要起一个 python 子进程, 降频可显著减少进程派生开销。 */
    m_timer->setInterval(3000);
    m_timer->start();

    /* 12-19: 读取本机保存的"按状态联动灯"配置（不存在则全部为默认=现有行为） */
    loadLinkConfig();

    poll(); // 立即读一次
}

WorkBuddyMonitor::~WorkBuddyMonitor()
{
    // 先断掉对 LightMonitor 的引用，防止 kill() 触发 finished -> parseOutput -> pushToDevice()
    // 时 LightMonitor 已因 main() 栈逆序析构而被释放（RTC#2 栈破坏）。
    m_lightMonitor = nullptr;
    m_keyConfig = nullptr;
    m_timer->stop();
    m_blinkTimer->stop();
    if (m_proc) {
        // 断开 finished 等信号，避免 kill() 过程中同步触发本对象槽函数
        disconnect(m_proc, nullptr, this, nullptr);
        if (m_proc->state() != QProcess::NotRunning)
            m_proc->kill();
    }
}

QString WorkBuddyMonitor::findScript()
{
    QString appDir = QCoreApplication::applicationDirPath();
    QString scriptName = "workbuddy_status.py";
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

void WorkBuddyMonitor::poll()
{
    /* 12-19: 原生路径 —— 后台线程读 SQLite/进程状态，完成后回主线程；上一轮没跑完则跳过 */
    if (!m_legacyPython) {
        if (!m_statusWatcher || m_statusWatcher->isRunning())
            return;
        m_statusWatcher->setFuture(QtConcurrent::run(&WorkBuddyStatusReader::readStatus));
        return;
    }
    if (!m_proc)
        m_proc = new QProcess(this);
    if (m_proc->state() != QProcess::NotRunning)
        return; // 上一轮还没结束，跳过本次
    connect(m_proc, &QProcess::finished, this, &WorkBuddyMonitor::onProcFinished);
    connect(m_proc, &QProcess::readyReadStandardOutput, this, [this]() {
        parseOutput(m_proc->readAllStandardOutput());
    });
    m_proc->setWorkingDirectory(QCoreApplication::applicationDirPath());
    /* 12-19: m_pythonPath 在构造函数（仅 legacy 模式）里通过 legacyPythonPath() 缓存 */
    m_proc->start(m_pythonPath, {findScript()});
}

void WorkBuddyMonitor::onProcFinished(int exitCode, QProcess::ExitStatus)
{
    Q_UNUSED(exitCode)
    if (m_proc) {
        // 收尾可能残留的输出
        parseOutput(m_proc->readAllStandardOutput());
        m_proc->deleteLater();
        m_proc = nullptr;
    }
}

void WorkBuddyMonitor::onNativeStatusReady()
{
    if (!m_statusWatcher)
        return;
    /* 12-28: QFutureWatcher::result() 会重抛后台任务存下的异常；在槽内兜住并落日志，
     * 避免异常从事件处理器逃逸触发 MSVC abort()。 */
    try {
        applyStatusObject(m_statusWatcher->result());
    } catch (const std::exception &e) {
        qCritical() << "[WorkBuddy] status reader exception:" << e.what();
    } catch (...) {
        qCritical() << "[WorkBuddy] status reader unknown exception";
    }
}

void WorkBuddyMonitor::parseOutput(const QByteArray &data)
{
    m_buf.append(data);
    int nl;
    while ((nl = m_buf.indexOf('\n')) >= 0) {
        QByteArray line = m_buf.left(nl).trimmed();
        m_buf.remove(0, nl + 1);
        if (line.isEmpty()) continue;

        QJsonParseError err;
        QJsonDocument doc = QJsonDocument::fromJson(line, &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject())
            continue;
        applyStatusObject(doc.object());
    }
}

void WorkBuddyMonitor::applyStatusObject(const QJsonObject &o)
{
    {

        QString st = o.value("status").toString();
        QString tn = o.value("task").toString();
        bool act = o.value("active").toBool();
        /* 10-03: alert 独立字段。worker 已在其内部用 1.2s 迟滞做过防抖，
         * 这里直接采信即可；status 仍会同时是 "alert"，两者都传是冗余但无害，
         * 保留 alert 字段是为了 QML 能单独取用而不用字符串比较。 */
        bool alrt = o.value("alert").toBool();

        QVariantList rl;
        QJsonArray rec = o.value("recent").toArray();
        for (const QJsonValue &v : rec) {
            QJsonObject ro = v.toObject();
            QVariantMap m;
            m["name"] = ro.value("name").toString();
            m["success"] = ro.value("success").toBool();
            m["timeText"] = ro.value("timeText").toString();
            rl.append(m);
        }

        int tr = o.value("todayRuns").toInt();
        int ts = o.value("todaySuccess").toInt();
        int tf = o.value("todayFail").toInt();

        if (st != m_status) {
            m_status = st;
            emit statusChanged();
            /* 12-19: 状态切换 = 进入新状态：按当前状态应用联动配置（toggle 动作翻转一次；
             * 未配置的灯保持现有行为：LED 红/黄闪或黄/红/绿常亮，C1..C3 不动作）。 */
            applyLinkedLights(true);
        }
        if (alrt != m_alert) { m_alert = alrt; emit alertChanged(); }
        if (tn != m_taskName) { m_taskName = tn; emit taskNameChanged(); }
        if (act != m_active) {
            m_active = act;
            emit activeChanged();
            /* 12-19: active 抖动（非状态切换）只同步配置，不重复触发 toggle，避免灯反复翻转 */
            applyLinkedLights(false);
        }
        if (rl != m_recentTasks) { m_recentTasks = rl; emit recentTasksChanged(); }
        if (tr != m_todayRuns || ts != m_todaySuccess || tf != m_todayFail) {
            m_todayRuns = tr; m_todaySuccess = ts; m_todayFail = tf;
            emit todayStatsChanged();
        }
    }
}

void WorkBuddyMonitor::setDeviceLinked(bool linked)
{
    if (m_deviceLinked == linked) return;
    m_deviceLinked = linked;
    emit deviceLinkedChanged();
    if (!linked) {
        /* 联动关闭（保持现有行为）：先停闪，再下发 LED 灭灯；另外把"由联动点亮"的
         * C1/C2/C3 熄灭（手动点亮的 C 灯不动，未配置的 C 灯依旧不动作）。 */
        stopBlink();
        outputLed(0);
        for (int i = 0; i < 3; ++i) {
            if (m_linkedRgbLit[i] && m_keyConfig) {
                m_keyConfig->ledTestClear(i);
                m_linkedRgbLit[i] = false;
                qDebug() << "[WorkBuddy] 联动关闭: 熄灭联动点亮的 C" << (i + 1);
            }
        }
        return;
    }
    /* 联动开启：按当前状态应用配置（toggle 视为进入一次） */
    applyLinkedLights(true);
}

void WorkBuddyMonitor::setLightMonitor(LightMonitor *monitor)
{
    if (m_lightMonitor)
        disconnect(m_lightMonitor, nullptr, this, nullptr);
    m_lightMonitor = monitor;
    if (!m_lightMonitor) return;
    /* 12-19: 跟踪状态灯的软件亮/灭态 —— 手动测试面板直接调 lightMonitor.sendState()
     * 也会走到这里；闪烁翻转期间不更新（闪烁结束由 applyLinkedLights 重新下发）。 */
    connect(m_lightMonitor, &LightMonitor::ledStateSent, this, [this](int state) {
        if (m_blinkTimer->isActive()) return;
        m_ledOn = (state != 0);
        if (state != 0) m_ledColor = state;
    });
    /* 构造期就进入等待态时 lightMonitor 尚未注入，此处补齐 */
    if (m_deviceLinked) applyLinkedLights(false);
}

void WorkBuddyMonitor::setKeyConfigManager(KeyConfigManager *manager)
{
    m_keyConfig = manager;
    emit linkConfigsChanged();   // 默认亮度等可能随 KeyConfigManager 变化
}

int WorkBuddyMonitor::mapStatusToCode() const
{
    if (!m_deviceLinked) return 0;      // 联动关闭 -> 灭灯（唯一灭灯条件）
    if (m_status == "alert") return 3;  // 10-03: 高风险命令审批 = 红灯（闪烁期间由 blinkCode 接管）
    if (m_status == "await") return 1;  // 黄灯（等待审批/输入；09-10 新增，上位机侧闪烁）
    if (m_status == "busy") return 1;   // 黄灯（工作中）
    if (m_status == "error") return 3;  // 红灯（出错）
    return 2;                           // 绿灯（空闲 / 任务已完成 / 未运行 均保持常亮）
}

void WorkBuddyMonitor::pushToDevice()
{
    /* 12-19: 改为按状态配置的统一应用入口（不含 toggle 翻转，供外部刷新用） */
    applyLinkedLights(false);
}

void WorkBuddyMonitor::maybePushToDevice()
{
    if (m_deviceLinked) applyLinkedLights(false);
}

/* ---- 闪烁（10-03 重构：统一入口，支持黄/红两色）--------------------------
 * 原设计只有 await 一种闪烁，故 startAwaitBlink/stopAwaitBlink 里颜色写死 1(黄)。
 * 10-03 起有第二种：alert = 高风险命令审批（批量删除等），必须红灯 —— 危险等级
 * 明显高于普通"选一个选项"，红色闪烁才不会被当成"工作中"忽略掉。
 * 两种模式共用 m_blinkTimer：status 是单值字段且 alert 判定优先级最高，
 * 不存在两种同时成立的情况，因此一个 timer 足够，也避免两个 timer 打架。 */
int WorkBuddyMonitor::blinkCode() const
{
    // LED 编码: 0=灭 1=黄 2=绿 3=红
    return (m_blinkMode == AlertBlink) ? 3 : 1;
}

void WorkBuddyMonitor::startBlink(BlinkMode mode)
{
    if (!m_lightMonitor || !m_deviceLinked) return;
    if (m_blinkTimer->isActive() && m_blinkMode == mode) return;  // 已在按同色闪
    m_blinkMode = mode;
    m_blinkOn = true;
    outputLed(blinkCode());   // 先点亮对应颜色（同时把逻辑态记为亮）
    m_blinkTimer->start();
}

void WorkBuddyMonitor::stopBlink()
{
    if (m_blinkTimer->isActive()) {
        m_blinkTimer->stop();
        m_blinkOn = false;
    }
    m_blinkMode = NoBlink;
}

void WorkBuddyMonitor::onBlinkTimeout()
{
    if (!m_lightMonitor || !m_deviceLinked || m_blinkMode == NoBlink) {
        stopBlink();
        return;
    }
    m_blinkOn = !m_blinkOn;
    // 亮/灭交替 = 闪烁；颜色由 blinkMode 决定（黄=await，红=alert）。
    // 这里直接走 sendState（不走 outputLed）：闪烁相位不代表逻辑亮/灭态，m_ledOn 保持"亮"。
    m_lightMonitor->sendState(m_blinkOn ? blinkCode() : 0);
}

/* ============================================================================
 * 12-19: 按状态配置联动灯
 * ========================================================================== */

bool WorkBuddyMonitor::isValidLinkStatus(const QString &status)
{
    return kLinkStatuses.contains(status);
}

bool WorkBuddyMonitor::isValidLinkLight(const QString &light)
{
    return kLinkLights.contains(light);
}

int WorkBuddyMonitor::rgbIndexForLight(const QString &light)
{
    if (light == QLatin1String("C1")) return 0;
    if (light == QLatin1String("C2")) return 1;
    if (light == QLatin1String("C3")) return 2;
    return -1;
}

QString WorkBuddyMonitor::effectiveLinkStatus() const
{
    return isValidLinkStatus(m_status) ? m_status : QStringLiteral("idle");
}

int WorkBuddyMonitor::legacyLedStateFor(const QString &status) const
{
    /* 与改造前的 mapStatusToCode 完全一致（不含 await/alert 的闪烁） */
    if (status == QLatin1String("alert")) return 3;  // 红
    if (status == QLatin1String("await")) return 1;  // 黄
    if (status == QLatin1String("busy"))  return 1;  // 黄
    if (status == QLatin1String("error")) return 3;  // 红
    return 2;                                        // 绿（空闲/未知）
}

int WorkBuddyMonitor::linkLedDefaultState(const QString &status) const
{
    return legacyLedStateFor(status);
}

int WorkBuddyMonitor::linkRgbDefaultColor(const QString &light) const
{
    if (light == QLatin1String("C2")) return 0x20FF20;
    if (light == QLatin1String("C3")) return 0x2020FF;
    return 0xFF2020;
}

WorkBuddyMonitor::LinkLightCfg WorkBuddyMonitor::defaultLinkCfg(const QString &status,
                                                               const QString &light) const
{
    LinkLightCfg c;
    c.light = isValidLinkLight(light) ? light : QString();
    c.action = QStringLiteral("inherit");
    if (c.light == QLatin1String("LED")) {
        c.ledState = legacyLedStateFor(status);
        c.color = 0;
        c.brightness = 0;
    } else if (!c.light.isEmpty()) {
        c.color = linkRgbDefaultColor(c.light);
        c.brightness = m_keyConfig ? m_keyConfig->ledBrightnessDefault() : 15;
        c.ledState = 0;
    }
    return c;
}

WorkBuddyMonitor::LinkLightCfg WorkBuddyMonitor::linkCfgFor(const QString &status,
                                                           const QString &light) const
{
    /* 简化版：每个状态最多配置一盏灯；只有配置的灯返回其动作，其余灯返回 inherit(现有行为) */
    const auto it = m_linkCfg.constFind(status);
    if (it != m_linkCfg.constEnd() && isValidLinkLight(light)
        && it->light == light && it->action != QLatin1String("inherit"))
        return *it;
    return defaultLinkCfg(status, light);
}

QVariantList WorkBuddyMonitor::linkConfigs() const
{
    QVariantList out;
    for (const QString &st : kLinkStatuses) {
        const auto it = m_linkCfg.constFind(st);
        const bool configured = (it != m_linkCfg.constEnd() && isValidLinkLight(it->light)
                                 && it->action != QLatin1String("inherit"));
        QVariantMap m;
        m[QStringLiteral("status")] = st;
        if (configured) {
            const LinkLightCfg &c = *it;
            m[QStringLiteral("light")] = c.light;
            m[QStringLiteral("action")] = c.action;
            if (c.light == QLatin1String("LED")) {
                m[QStringLiteral("color")] = 0;
                m[QStringLiteral("brightness")] = 0;
                m[QStringLiteral("ledState")] =
                    (c.ledState >= 1 && c.ledState <= 4) ? c.ledState : legacyLedStateFor(st);
            } else {
                m[QStringLiteral("color")] = c.color & 0xFFFFFF;
                m[QStringLiteral("brightness")] = c.brightness;
                m[QStringLiteral("ledState")] = legacyLedStateFor(st);
            }
        } else {
            m[QStringLiteral("light")] = QString();       // "" = 未配置（全部保持现有行为）
            m[QStringLiteral("action")] = QStringLiteral("inherit");
            m[QStringLiteral("color")] = 0;
            m[QStringLiteral("brightness")] = 0;
            m[QStringLiteral("ledState")] = legacyLedStateFor(st);
        }
        out.append(m);
    }
    return out;
}

int WorkBuddyMonitor::linkConfiguredCount() const
{
    int n = 0;
    for (auto it = m_linkCfg.constBegin(); it != m_linkCfg.constEnd(); ++it) {
        if (isValidLinkLight(it->light) && it->action != QLatin1String("inherit"))
            ++n;
    }
    return n;
}

void WorkBuddyMonitor::setLinkTarget(const QString &status, const QString &light)
{
    if (!isValidLinkStatus(status))
        return;
    if (!light.isEmpty() && !isValidLinkLight(light))
        return;
    const auto it = m_linkCfg.constFind(status);
    const QString curLight = (it != m_linkCfg.constEnd()) ? it->light : QString();
    if (curLight == light)
        return;

    if (light.isEmpty()) {
        /* 不配置：该状态所有灯恢复现有行为 */
        m_linkCfg.remove(status);
        saveLinkConfig();
        emit linkConfigsChanged();
        qDebug() << "[WorkBuddy] 联动配置:" << status << "-> 不配置(保持现有行为)";
        applyLinkConfigIfCurrent(status);
        return;
    }

    /* 选中目标灯：默认动作=亮起(on)，颜色/亮度取该灯默认值 */
    LinkLightCfg c = defaultLinkCfg(status, light);
    c.action = QStringLiteral("on");
    m_linkCfg[status] = c;
    saveLinkConfig();
    emit linkConfigsChanged();
    qDebug() << "[WorkBuddy] 联动配置:" << status << "目标灯=" << light << "action= on";
    applyLinkConfigIfCurrent(status);
}

void WorkBuddyMonitor::setLinkAction(const QString &status, const QString &action)
{
    if (!isValidLinkStatus(status))
        return;
    if (action != QLatin1String("on") && action != QLatin1String("off")
        && action != QLatin1String("toggle"))
        return;
    auto it = m_linkCfg.find(status);
    if (it == m_linkCfg.end() || !isValidLinkLight(it->light))
        return;   // 未选目标灯：需先 setLinkTarget
    if (it->action == action)
        return;
    it->action = action;
    const LinkLightCfg c = *it;
    saveLinkConfig();
    emit linkConfigsChanged();
    qDebug() << "[WorkBuddy] 联动配置:" << status << c.light << "action=" << action;

    /* 若改的是当前状态：立即生效。刚切到"切换"动作时对这一盏灯翻转一次作为即时反馈；
     * 其余（改色/改亮度/切到亮起或熄灭）走非切换重应用，不会把 toggle 灯反复翻转。 */
    if (m_deviceLinked && status == effectiveLinkStatus() && m_lightMonitor) {
        if (action == QLatin1String("toggle")) {
            if (c.light == QLatin1String("LED")) {
                stopBlink();
                const int target = (c.ledState >= 1 && c.ledState <= 4)
                        ? c.ledState : legacyLedStateFor(status);
                outputLed(m_ledOn ? 0 : target);
            } else if (m_keyConfig) {
                const int idx = rgbIndexForLight(c.light);
                outputRgbLight(idx, !m_keyConfig->rgbLightIsOn(idx), c);
            }
        }
        applyLinkedLights(false);
    }
}

void WorkBuddyMonitor::setLinkColor(const QString &status, int rgb)
{
    if (!isValidLinkStatus(status))
        return;
    auto it = m_linkCfg.find(status);
    if (it == m_linkCfg.end() || rgbIndexForLight(it->light) < 0)
        return;   // 仅 C1..C3 有颜色
    rgb &= 0xFFFFFF;
    if (it->color == rgb)
        return;
    it->color = rgb;
    saveLinkConfig();
    emit linkConfigsChanged();
    applyLinkConfigIfCurrent(status);
}

void WorkBuddyMonitor::setLinkBrightness(const QString &status, int brightnessPct)
{
    if (!isValidLinkStatus(status))
        return;
    auto it = m_linkCfg.find(status);
    if (it == m_linkCfg.end() || rgbIndexForLight(it->light) < 0)
        return;   // 仅 C1..C3 有亮度
    const int cap = m_keyConfig ? m_keyConfig->ledBrightnessHardwareCap() : 30;
    const int clamped = qBound(1, brightnessPct, cap > 0 ? cap : 30);
    if (it->brightness == clamped)
        return;
    it->brightness = clamped;
    saveLinkConfig();
    emit linkConfigsChanged();
    applyLinkConfigIfCurrent(status);
}

void WorkBuddyMonitor::setLinkLedState(const QString &status, int ledState)
{
    if (!isValidLinkStatus(status) || ledState < 1 || ledState > 4)
        return;
    auto it = m_linkCfg.find(status);
    if (it == m_linkCfg.end() || it->light != QLatin1String("LED"))
        return;   // 仅当选中的目标灯为 LED 时可设颜色态
    if (it->ledState == ledState)
        return;
    it->ledState = ledState;
    saveLinkConfig();
    emit linkConfigsChanged();
    applyLinkConfigIfCurrent(status);
}

void WorkBuddyMonitor::clearLinkStatus(const QString &status)
{
    if (!isValidLinkStatus(status))
        return;
    if (m_linkCfg.remove(status) == 0)
        return;
    saveLinkConfig();
    emit linkConfigsChanged();
    qDebug() << "[WorkBuddy] 联动配置: 清除状态" << status << "的配置（恢复现有行为）";
    applyLinkConfigIfCurrent(status);
}

void WorkBuddyMonitor::resetLinkConfigs()
{
    if (m_linkCfg.isEmpty())
        return;
    m_linkCfg.clear();
    saveLinkConfig();
    emit linkConfigsChanged();
    qDebug() << "[WorkBuddy] 联动配置: 已全部恢复默认";
    if (m_deviceLinked)
        applyLinkedLights(false);
}

void WorkBuddyMonitor::applyLinkConfigIfCurrent(const QString &status)
{
    if (!m_deviceLinked || !m_lightMonitor)
        return;
    if (status != effectiveLinkStatus())
        return;
    applyLinkedLights(false);
}

void WorkBuddyMonitor::outputLed(int state)
{
    m_ledOn = (state != 0);
    if (state != 0)
        m_ledColor = state;
    if (m_lightMonitor)
        m_lightMonitor->sendState(state);
}

void WorkBuddyMonitor::outputRgbLight(int idx, bool on, const LinkLightCfg &cfg)
{
    if (!m_keyConfig || idx < 0 || idx > 2)
        return;
    if (on) {
        const int cap = m_keyConfig->ledBrightnessHardwareCap();
        int bri = cfg.brightness > 0 ? cfg.brightness : m_keyConfig->ledBrightnessDefault();
        bri = qBound(1, bri, cap > 0 ? cap : 30);
        const int col = cfg.color & 0xFFFFFF;
        qDebug() << "[WorkBuddy] 联动 C" << (idx + 1) << "亮起 rgb="
                 << QString("%1,%2,%3").arg((col >> 16) & 0xFF).arg((col >> 8) & 0xFF).arg(col & 0xFF)
                 << "bri=" << bri;
        m_keyConfig->ledTestSet(idx, (col >> 16) & 0xFF, (col >> 8) & 0xFF, col & 0xFF, bri);
        m_linkedRgbLit[idx] = true;
    } else {
        qDebug() << "[WorkBuddy] 联动 C" << (idx + 1) << "熄灭";
        m_keyConfig->ledTestClear(idx);
        m_linkedRgbLit[idx] = false;
    }
}

void WorkBuddyMonitor::applyLinkedLights(bool allowToggle)
{
    if (!m_lightMonitor)
        return;
    /* 联动关闭：不下发任何状态（保持现有行为：关闭瞬间已统一下发 LED=0） */
    if (!m_deviceLinked)
        return;

    const QString st = effectiveLinkStatus();

    /* ---- 状态灯 LED（LED1/LED2/LED3，经 LightMonitor::sendState） ---- */
    const LinkLightCfg led = linkCfgFor(st, QStringLiteral("LED"));
    if (led.action == QLatin1String("inherit")) {
        /* 现有行为：alert 红闪、await 黄闪、busy 黄、error 红、其余绿 */
        if (st == QLatin1String("alert")) {
            startBlink(AlertBlink);
        } else if (st == QLatin1String("await")) {
            startBlink(AwaitBlink);
        } else {
            stopBlink();
            outputLed(legacyLedStateFor(st));
        }
    } else {
        stopBlink();
        const int target = (led.ledState >= 1 && led.ledState <= 4)
                ? led.ledState : legacyLedStateFor(st);
        if (led.action == QLatin1String("on")) {
            outputLed(target);
        } else if (led.action == QLatin1String("off")) {
            outputLed(0);
        } else if (led.action == QLatin1String("toggle")) {
            if (allowToggle)
                outputLed(m_ledOn ? 0 : target);   // 进入该状态：亮↔灭翻转一次
            else if (m_ledOn)
                outputLed(target);                 // 非切换场景：保持亮灭，只同步颜色
        }
    }

    /* ---- C1/C2/C3 RGB（经 KeyConfigManager::ledTestSet / ledTestClear） ---- */
    static const char *kRgbIds[3] = {"C1", "C2", "C3"};
    for (int i = 0; i < 3; ++i) {
        const LinkLightCfg c = linkCfgFor(st, QString::fromLatin1(kRgbIds[i]));
        if (c.action == QLatin1String("inherit"))
            continue;   // 现有行为：联动不驱动 C1..C3
        const bool cur = m_keyConfig && m_keyConfig->rgbLightIsOn(i);
        if (c.action == QLatin1String("on")) {
            outputRgbLight(i, true, c);
        } else if (c.action == QLatin1String("off")) {
            outputRgbLight(i, false, c);
        } else if (c.action == QLatin1String("toggle")) {
            if (allowToggle)
                outputRgbLight(i, !cur, c);      // 进入该状态：亮↔灭翻转一次
            else if (cur)
                outputRgbLight(i, true, c);      // 非切换场景：保持亮起，只同步颜色/亮度
        }
    }
}

QString WorkBuddyMonitor::linkConfigFilePath() const
{
    const QByteArray env = qgetenv("VIBEKEY_LINKED_LIGHTS_FILE");
    if (!env.isEmpty())
        return QString::fromLocal8Bit(env);
    QString dir = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    if (dir.isEmpty())
        dir = QCoreApplication::applicationDirPath();
    return dir + QStringLiteral("/linked_lights.json");
}

void WorkBuddyMonitor::loadLinkConfig()
{
    const QString path = linkConfigFilePath();
    QFile f(path);
    if (!f.exists())
        return;
    if (!f.open(QIODevice::ReadOnly)) {
        qWarning() << "[WorkBuddy] 读取联动灯配置失败(无法打开):" << path;
        return;
    }
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    f.close();
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        qWarning() << "[WorkBuddy] 联动灯配置 JSON 无效，忽略:" << path << err.errorString();
        return;
    }
    const QJsonObject statuses = doc.object().value(QStringLiteral("statuses")).toObject();
    const int cap = m_keyConfig ? m_keyConfig->ledBrightnessHardwareCap() : 30;
    const int briCap = cap > 0 ? cap : 30;

    /* 从 JSON 对象读取一盏灯的附加参数（color/brightness 仅 C 灯，ledState 仅 LED） */
    auto readExtra = [&](LinkLightCfg &c, const QJsonObject &o) {
        if (c.light == QLatin1String("LED")) {
            const int ls = o.value(QStringLiteral("ledState")).toInt(c.ledState);
            if (ls >= 1 && ls <= 4)
                c.ledState = ls;
        } else if (isValidLinkLight(c.light)) {
            if (o.contains(QStringLiteral("color")))
                c.color = o.value(QStringLiteral("color")).toInt(c.color) & 0xFFFFFF;
            const int bri = o.value(QStringLiteral("brightness")).toInt(c.brightness);
            c.brightness = qBound(1, bri, briCap);
        }
    };

    int loaded = 0;
    for (auto sit = statuses.constBegin(); sit != statuses.constEnd(); ++sit) {
        const QString status = sit.key();
        if (!isValidLinkStatus(status) || !sit.value().isObject())
            continue;
        const QJsonObject o = sit.value().toObject();

        if (o.contains(QStringLiteral("light"))) {
            /* ---- v2: { light, action, color?, brightness?, ledState? } ---- */
            const QString light = o.value(QStringLiteral("light")).toString();
            const QString action = o.value(QStringLiteral("action")).toString();
            if (!isValidLinkLight(light))
                continue;   // "" / 非法灯 = 不配置
            if (action != QLatin1String("on") && action != QLatin1String("off")
                && action != QLatin1String("toggle"))
                continue;
            LinkLightCfg c = defaultLinkCfg(status, light);
            c.action = action;
            readExtra(c, o);
            m_linkCfg[status] = c;
            ++loaded;
            continue;
        }

        /* ---- v1 旧格式迁移：{ "LED": {...}, "C1": {...} } -> 取第一盏合法配置的灯 ---- */
        for (const QString &light : kLinkLights) {
            if (!o.value(light).isObject())
                continue;
            const QJsonObject lo = o.value(light).toObject();
            const QString action = lo.value(QStringLiteral("action")).toString();
            if (action != QLatin1String("on") && action != QLatin1String("off")
                && action != QLatin1String("toggle"))
                continue;
            LinkLightCfg c = defaultLinkCfg(status, light);
            c.action = action;
            readExtra(c, lo);
            m_linkCfg[status] = c;
            ++loaded;
            break;
        }
    }
    if (loaded > 0)
        qDebug() << "[WorkBuddy] 已加载联动灯配置" << loaded << "个状态:" << path;
}

void WorkBuddyMonitor::saveLinkConfig() const
{
    QJsonObject statuses;
    for (auto it = m_linkCfg.constBegin(); it != m_linkCfg.constEnd(); ++it) {
        const LinkLightCfg &c = it.value();
        if (!isValidLinkLight(c.light) || c.action == QLatin1String("inherit"))
            continue;
        QJsonObject o;
        o[QStringLiteral("light")] = c.light;
        o[QStringLiteral("action")] = c.action;
        if (c.light == QLatin1String("LED")) {
            o[QStringLiteral("ledState")] = c.ledState >= 1 && c.ledState <= 4
                    ? c.ledState : legacyLedStateFor(it.key());
        } else {
            o[QStringLiteral("color")] = c.color & 0xFFFFFF;
            o[QStringLiteral("brightness")] = c.brightness;
        }
        statuses[it.key()] = o;
    }
    QJsonObject root;
    root[QStringLiteral("version")] = kLinkCfgVersion;
    root[QStringLiteral("statuses")] = statuses;

    const QString path = linkConfigFilePath();
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        qWarning() << "[WorkBuddy] 保存联动灯配置失败(无法写入):" << path;
        return;
    }
    f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    if (!f.commit())
        qWarning() << "[WorkBuddy] 保存联动灯配置失败(commit):" << path;
}