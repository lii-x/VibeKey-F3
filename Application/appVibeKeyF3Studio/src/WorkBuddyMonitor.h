#ifndef WORKBUDDYMONITOR_H
#define WORKBUDDYMONITOR_H

#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QProcess>
#include <QStringList>
#include <QVariantList>
#include <QHash>
#include <QFutureWatcher>
#include <QJsonObject>

class LightMonitor;      // 前向声明，避免循环 include
class KeyConfigManager;  // 12-19: 按状态配置联动灯 —— C1/C2/C3 通过 KeyConfigManager 的 RGB 通道下发

/* 监控 WorkBuddy 自身运行状态（运行状态页）。
 * 12-19 起默认走原生 WorkBuddyStatusReader（进程内、后台线程执行，每 3s 一次，
 * 不再拉起 python 子进程）；设置 VIBEKEY_LEGACY_PY_WORKERS=1 可退回旧的
 * workbuddy_status.py 子进程路径。
 *
 * 支持通过 deviceLinked 开关把状态同步到设备灯（由 LightMonitor 下发）。
 *
 * 12-19 新增「按状态配置联动灯」（简化版：每个状态最多选一盏目标灯）：
 *   状态集合 = idle(空闲) / busy(忙碌) / await(等待审批/输入) / alert(高风险确认) / error(出错)
 *   目标灯   = LED(状态灯组 LED1/LED2/LED3/蓝灯，经 LightMonitor::sendState) / C1 / C2 / C3(RGB)
 *   每个状态可选择一个目标灯（或不配置），并配置：
 *     action   = on(亮起) | off(熄灭) | toggle(切换：进入该状态时翻转一次)
 *     color    = C1..C3 亮起时的 0xRRGGBB 颜色
 *     brightness = C1..C3 亮起时的亮度百分比(1~30)
 *     ledState = LED 亮起时的颜色态：1=黄 2=绿 3=红 4=蓝
 *   未配置的状态 / 未选中的灯保持原有映射：LED 空闲绿 / 忙碌黄 / await 黄闪 / alert 红闪 / error 红；C1..C3 不动作。
 *   配置保存在本机 JSON（AppConfigLocation/linked_lights.json，可用 VIBEKEY_LINKED_LIGHTS_FILE 覆盖）。 */
class WorkBuddyMonitor : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString status READ status NOTIFY statusChanged)
    Q_PROPERTY(QString taskName READ taskName NOTIFY taskNameChanged)
    Q_PROPERTY(bool active READ active NOTIFY activeChanged)
    /* 10-03: 高风险命令审批（批量删除等）等待确认 —— 上位机据此红灯闪烁 */
    Q_PROPERTY(bool alert READ alert NOTIFY alertChanged)
    Q_PROPERTY(bool deviceLinked READ deviceLinked NOTIFY deviceLinkedChanged)
    Q_PROPERTY(QVariantList recentTasks READ recentTasks NOTIFY recentTasksChanged)
    Q_PROPERTY(int todayRuns READ todayRuns NOTIFY todayStatsChanged)
    Q_PROPERTY(int todaySuccess READ todaySuccess NOTIFY todayStatsChanged)
    Q_PROPERTY(int todayFail READ todayFail NOTIFY todayStatsChanged)
    /* 12-19: 按状态联动灯配置的扁平化列表（每项 = 一个 状态×灯 的完整配置，
     * 未配置的项也以默认值给出，便于 QML 直接渲染） */
    Q_PROPERTY(QVariantList linkConfigs READ linkConfigs NOTIFY linkConfigsChanged)
    Q_PROPERTY(int linkConfiguredCount READ linkConfiguredCount NOTIFY linkConfigsChanged)

public:
    explicit WorkBuddyMonitor(QObject *parent = nullptr);
    ~WorkBuddyMonitor();

    QString status() const { return m_status; }
    QString taskName() const { return m_taskName; }
    bool active() const { return m_active; }
    bool alert() const { return m_alert; }
    bool deviceLinked() const { return m_deviceLinked; }
    QVariantList recentTasks() const { return m_recentTasks; }
    int todayRuns() const { return m_todayRuns; }
    int todaySuccess() const { return m_todaySuccess; }
    int todayFail() const { return m_todayFail; }

    Q_INVOKABLE void setDeviceLinked(bool linked);
    Q_INVOKABLE void pushToDevice();
    /* 注入 LightMonitor，用于 deviceLinked 开启时自动下发 LED 状态 */
    void setLightMonitor(LightMonitor *monitor);
    /* 注入 KeyConfigManager，用于按状态配置的 C1/C2/C3 联动（复用其 RGB 下发通道与当前亮灭态） */
    void setKeyConfigManager(KeyConfigManager *manager);

    /* ---- 12-19: 按状态配置联动灯（简化版：每个状态最多选一盏目标灯） ---- */
    /* 扁平列表：每个状态一项 { status, light(""=未配置), action, color, brightness, ledState } */
    QVariantList linkConfigs() const;
    int linkConfiguredCount() const;
    /* 选择某状态的目标灯：light = "" (不配置/全部保持现有行为) 或 "LED" / "C1" / "C2" / "C3"；
     * 选中某盏灯时默认动作 = on(亮起)，颜色/亮度取该灯默认值。 */
    Q_INVOKABLE void setLinkTarget(const QString &status, const QString &light);
    /* 设置已选目标灯的动作：on(亮起) / off(熄灭) / toggle(切换：进入该状态时翻转一次) */
    Q_INVOKABLE void setLinkAction(const QString &status, const QString &action);
    /* C1..C3：设置亮起/切换点亮时的颜色（0xRRGGBB） */
    Q_INVOKABLE void setLinkColor(const QString &status, int rgb);
    /* C1..C3：设置亮起/切换点亮时的亮度百分比（1~30，越界收敛到硬件上限） */
    Q_INVOKABLE void setLinkBrightness(const QString &status, int brightnessPct);
    /* LED：设置亮起/切换点亮时的颜色态：1=黄 2=绿 3=红 4=蓝 */
    Q_INVOKABLE void setLinkLedState(const QString &status, int ledState);
    /* 清除某状态的配置（该状态恢复现有行为） */
    Q_INVOKABLE void clearLinkStatus(const QString &status);
    /* 清除全部状态的配置（全部恢复现有行为） */
    Q_INVOKABLE void resetLinkConfigs();
    /* 某状态 LED 的现有行为颜色态（1=黄 2=绿 3=红，UI 默认值/提示用） */
    Q_INVOKABLE int linkLedDefaultState(const QString &status) const;
    /* C1/C2/C3 的默认颜色（与手动测试面板默认色一致） */
    Q_INVOKABLE int linkRgbDefaultColor(const QString &light) const;

signals:
    void statusChanged();
    void taskNameChanged();
    void activeChanged();
    void alertChanged();
    void deviceLinkedChanged();
    void recentTasksChanged();
    void todayStatsChanged();
    void linkConfigsChanged();

private slots:
    void poll();
    void onNativeStatusReady();
    void onProcFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void onBlinkTimeout();

private:
    /* 单元测试入口（src 外 harness 通过它注入状态对象 / 读取闪烁态，不对外暴露） */
    friend class WorkBuddyMonitorTest;

    /* 单个状态的目标灯配置（每个状态最多配一盏灯；未出现在 map 里 = 未配置） */
    struct LinkLightCfg {
        QString light;       // "" 未配置 | "LED" | "C1" | "C2" | "C3"
        QString action = QStringLiteral("inherit"); // inherit(未配置) | on | off | toggle
        int color = 0;       // C1..C3: 0xRRGGBB
        int brightness = 0;  // C1..C3: 1..30 (%)
        int ledState = 0;    // LED: 1=黄 2=绿 3=红 4=蓝（0 表示按状态现有颜色）
    };

    QString findScript();
    void parseOutput(const QByteArray &data);
    void applyStatusObject(const QJsonObject &o);
    int mapStatusToCode() const;
    void maybePushToDevice();
    /* 10-03: 闪烁统一入口。mode = AwaitBlink（黄，审批/可选项）
     * 或 AlertBlink（红，高风险命令审批）。两种模式互斥，切换时先停再起，
     * 避免残留的 timer 带着旧颜色继续闪。 */
    enum BlinkMode { NoBlink = 0, AwaitBlink, AlertBlink };
    void startBlink(BlinkMode mode);
    void stopBlink();
    int  blinkCode() const;

    /* ---- 12-19: 按状态联动灯内部实现 ---- */
    static bool isValidLinkStatus(const QString &status);
    static bool isValidLinkLight(const QString &light);
    static int rgbIndexForLight(const QString &light);   // "C1".."C3" -> 0..2，其余 -1
    QString effectiveLinkStatus() const;                 // 未知状态按 idle 查配置（与现有默认绿一致）
    int legacyLedStateFor(const QString &status) const;  // 现有 LED 映射（不含闪烁态）
    LinkLightCfg defaultLinkCfg(const QString &status, const QString &light) const;
    LinkLightCfg linkCfgFor(const QString &status, const QString &light) const;
    /* 按当前状态把配置应用到各目标灯；allowToggle=true 时 toggle 动作翻转一次，
     * false 时 toggle 只同步颜色/保持亮灭（用于配置修改、active 抖动等非状态切换场景）。 */
    void applyLinkedLights(bool allowToggle);
    void applyLinkConfigIfCurrent(const QString &status);
    void outputLed(int state);
    void outputRgbLight(int idx, bool on, const LinkLightCfg &cfg);
    QString linkConfigFilePath() const;
    void loadLinkConfig();
    void saveLinkConfig() const;

    QTimer *m_timer;
    QTimer *m_blinkTimer;          // await/alert 态时驱动设备灯闪烁
    bool m_blinkOn;
    /* 10-03: 当前闪烁模式。alert(红) 优先于 await(黄) —— 高风险审批更紧急。
     * 没有单独的 m_alertBlinkTimer，两种模式共用 m_blinkTimer，
     * 因为同一时刻只可能有一种（status 字段是单值，alert 判定优先级最高）。 */
    BlinkMode m_blinkMode;
    QProcess *m_proc;
    QByteArray m_buf;
    /* 12-19: 原生路径（默认）。后台线程读取状态，结束后回主线程套用。 */
    bool m_legacyPython = false;
    QFutureWatcher<QJsonObject> *m_statusWatcher = nullptr;

    /* 12-19: 仅 legacy 回退模式缓存系统 Python 路径（正常路径完全不用 Python）。 */
    QString m_pythonPath;

    QString m_status;
    QString m_taskName;
    bool m_active;
    bool m_alert;              // 10-03: 高风险命令审批等待确认
    bool m_deviceLinked;
    QPointer<LightMonitor> m_lightMonitor;
    KeyConfigManager *m_keyConfig = nullptr;   // main() 栈上对象，生命周期长于本对象
    QVariantList m_recentTasks;
    int m_todayRuns;
    int m_todaySuccess;
    int m_todayFail;

    /* ---- 12-19: 按状态联动灯状态 ---- */
    QHash<QString, LinkLightCfg> m_linkCfg;  // status -> 该状态唯一配置的目标灯（未配置的状态不在表中）
    bool m_ledOn = false;          // 状态灯软件当前亮/灭（toggle 判据；blink 期间视为亮）
    int  m_ledColor = 0;           // 状态灯最近一次亮起的颜色态 1..4
    bool m_linkedRgbLit[3] = {false, false, false};  // 当前是否由联动点亮 C1/C2/C3（关闭联动时只熄这些）
};

#endif // WORKBUDDYMONITOR_H