#include <QApplication>
#include <QFile>
#include <QDir>
#include <QDateTime>
#include <QMutex>
#include <cstdio>
#include <cstdlib>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickWindow>
#include <QIcon>
#include <QQuickStyle>
#include <QTimer>
#include <functional>
#include "OtaManager.h"
#include "KeyConfigManager.h"
#include "SystemTray.h"
#include "PortDetector.h"
#include "WorkBuddyMonitor.h"
#include "LightMonitor.h"
#include "ReleasesModel.h"
#include "AppUpdater.h"
#ifdef Q_OS_MACOS
#include "MacAppPolicy.h"
#endif

/* ★ 11-24 崩溃/断言落盘。
 * 背景: Debug 版 abort() 时，Qt Creator 的"应用程序输出"经常被截断，命令行又会丢，
 * 结果只知道崩了、不知道崩在哪。这里接管消息处理器：所有 qDebug/qWarning/qFatal
 * 都写进 %TEMP%/vibekey_studio.log。**qFatal 仍然要 abort**（不 abort 会带着
 * 半初始化状态继续跑，比崩更危险）。 */
static void vkMsgHandler(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
{
    static QMutex mtx;
    QMutexLocker lock(&mtx);

    const char *lvl = (type == QtFatalMsg)   ? "FATAL"
                    : (type == QtWarningMsg) ? "WARN "
                    : (type == QtCriticalMsg)? "CRIT "
                    :                          "INFO ";

    QFile f(QDir::tempPath() + "/vibekey_studio.log");
    if (f.open(QIODevice::WriteOnly | QIODevice::Append)) {
        QString line = QString("[%1] %2 %3:%4  %5\n")
                .arg(QDateTime::currentDateTime().toString("HH:mm:ss.zzz"))
                .arg(QString::fromLatin1(lvl))
                .arg(ctx.file ? QString::fromUtf8(ctx.file) : QStringLiteral("-"))
                .arg(ctx.line)
                .arg(msg);
        f.write(line.toUtf8());
        f.flush();
    }

    /* 控制台输出：按级别分流。
     * ⚠️ Qt Creator 把 **stderr 一律染红**，而 qDebug/qInfo 原本是正常调试信息；
     * 之前这里全走 stderr，导致启动时几行 "VibeKey candidate ports"、"PythonLocator: 采用…"
     * 全是红的，根本分不清哪条才是真报错（用户 12-03 反馈"日志爆红"）。
     * 现在：debug/info → stdout（黑字），warning 及以上 → stderr（红字）。
     * 落盘日志 (`%TEMP%/vibekey_studio.log`) 不受影响，仍带 INFO/WARN/CRIT 级别前缀。 */
    const bool isErr = (type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg);
    FILE *console = isErr ? stderr : stdout;
    fprintf(console, "%s\n", msg.toLocal8Bit().constData());
    fflush(console);

    if (type == QtFatalMsg)
        abort();
}

int main(int argc, char *argv[])
{
    /* 禁止 Python worker 在 app bundle 内写 __pycache__ 目录和 .pyc 文件。
     * macOS 的代码签名会封存 bundle 资源；运行时新增/修改 .pyc 会让
     * `codesign --verify` 立刻报 "a sealed resource is missing or invalid"。
     * 这里设置的环境变量会被 QProcess 子进程继承（所有 worker 都生效）。 */
    qputenv("PYTHONDONTWRITEBYTECODE", "1");

#ifdef Q_OS_MACOS
    /* 内置 Python 必须自包含：忽略用户级 site-packages（~/.local/lib/pythonX.Y/）。
     *
     * CPython 默认把用户级 site-packages 排在 bundle 自带目录**之前**，于是用户
     * 为别的项目装过的旧版本会劫持内置依赖。真实事故：机器 ~/.local 里残留
     * bleak 3.0.2，而 bundle 内置的是 3.1.0；worker 里 `from bleak import
     * BleakAdapter`（3.1 才有的 API）直接 ImportError，每个 BLE worker 都崩在
     * stderr，C++ 侧只读到空 stdout ⇒ 界面永远"未连接"。同一份 DMG 在构建机上
     * 正常，因为那台机器的 ~/.local 是干净的 —— 这就是"换一台 Mac 就看不到设备"
     * 里最隐蔽的一层。
     *
     * 环境变量会被 QProcess 子进程继承，所有 worker 一并生效；两套架构的内置
     * 运行时都装了 pyserial + bleak，不需要 user site 补充。
     * 只在 macOS 设置：Windows 版允许用户用 `pip install --user` 给系统 Python
     * 补依赖（没有内置运行时的回退路径），不能切断 user site。 */
    qputenv("PYTHONNOUSERSITE", "1");
#endif

    // 使用 QApplication（而非 QGuiApplication），因为系统托盘右键菜单用到了 QWidget（QMenu）
    qInstallMessageHandler(vkMsgHandler);

    QApplication app(argc, argv);

    // 强制使用非 native 风格（Fusion）。本工程大量自定义了 Slider/ProgressBar 等控件的
    // background/handle/contentItem，而 Windows 的 native(Fluent) 风格不支持这些自定义，
    // 在 Qt 6.11 + Debug 下重绘时会直接段错误（terminated abnormally）。
    // Fusion 完整支持自定义且跨平台外观一致，可彻底消除此类崩溃与“style does not support
    // customization”警告。若想换 Basic/Material 也可在此修改。
    QQuickStyle::setStyle("Fusion");

    // 尽早设置应用级图标，作为所有窗口的默认图标（任务栏/ALT+TAB 等会优先使用）
    app.setWindowIcon(QIcon(":/appicon.png"));

    PortDetector portDetector;
    OtaManager otaManager;
    KeyConfigManager keyConfigManager;
    SystemTray systemTray;
    WorkBuddyMonitor workbuddyMonitor;
    LightMonitor lightMonitor;
    AppUpdater appUpdater;   /* 09-05: 上位机应用自更新(托盘检查/安装) */

    // 共享的设备探测器注入各业务模块
    otaManager.setPortDetector(&portDetector);
    keyConfigManager.setPortDetector(&portDetector);
    lightMonitor.setPortDetector(&portDetector);
    workbuddyMonitor.setLightMonitor(&lightMonitor);
    /* 09-03: BLE 改建键配置 —— 把 BLE 连接状态源注入键配置管理器:
     * 插 USB 走 USB 通道; 未插 USB 且蓝牙已连时键配置读写走 BLE 通道(OTA 仍仅 USB)。 */
    keyConfigManager.setLightMonitor(&lightMonitor);
    /* 09-14: OTA 也接蓝牙版本源 —— 只连蓝牙(没插 USB)时也能比对"固件有没有新版本"并提醒 */
    otaManager.setLightMonitor(&lightMonitor);

    QQmlApplicationEngine engine;
    /* 09-05: 把 ReleasesModel 注册到 QML 模块, 让 QML 能在基类指针属性上
     * 正确分发到具体类的元对象(否则 count()/at() 这种方法可能解析失败)。 */
    qmlRegisterUncreatableType<ReleasesModel>("VibeKeyF3Studio", 1, 0,
        "ReleasesModel", QStringLiteral("由 OtaManager.releasesModel 提供"));
    engine.rootContext()->setContextProperty("portDetector", &portDetector);
    engine.rootContext()->setContextProperty("otaManager", &otaManager);
    engine.rootContext()->setContextProperty("keyConfig", &keyConfigManager);
    engine.rootContext()->setContextProperty("workbuddyMonitor", &workbuddyMonitor);
    engine.rootContext()->setContextProperty("lightMonitor", &lightMonitor);
    engine.rootContext()->setContextProperty("systemTray", &systemTray);
    engine.rootContext()->setContextProperty("appUpdater", &appUpdater);
    engine.loadFromModule("VibeKeyF3Studio", "Main");

    QObject::connect(
        &engine,
        &QQmlApplicationEngine::objectCreationFailed,
        &app,
        []() { QCoreApplication::exit(-1); },
        Qt::QueuedConnection);

    // 健壮获取主窗口：优先 rootObjects[0]，失败则遍历查找 QQuickWindow
    QQuickWindow *win = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0));
    if (!win) {
        for (QObject *obj : engine.rootObjects()) {
            if ((win = qobject_cast<QQuickWindow *>(obj)))
                break;
            if ((win = obj->findChild<QQuickWindow *>()))
                break;
        }
    }

    // 在窗口显示之前设置图标，确保 Windows 任务栏按钮创建时即捕获正确图标
    if (win) {
        systemTray.setWindow(win);
        win->create();                              // 强制创建原生窗口句柄（HWND），确保后续 setIcon 能写入
        win->setIcon(QIcon(":/appicon.png"));
    }

    // 初始化系统托盘（其内部 m_window->setIcon 作为双保险，不冲突）
    systemTray.setAppUpdater(&appUpdater);   // 注入自更新管理器(先于 init 建菜单连接)
    /* 注: 托盘只提醒【上位机自身】更新; 固件更新提醒在应用内(OtaManager → QML 横幅/弹窗/小红点)。 */
    systemTray.init();

    // 启动 3 秒后后台静默查一次应用更新(静默: 无新版/失败都不弹气泡, 有新版才提示)
    // ⚠️ 只在支持自更新的平台(Windows)执行: macOS 没有 .exe 安装资产, 查了也装不上,
    //    白白派生一个 python 进程去请求 Gitee。见 AppUpdater.h 的平台说明。
    if (AppUpdater::supported())
        QTimer::singleShot(3000, &app, [&appUpdater]() { appUpdater.checkNow(true); });
    // 启动 5 秒后后台静默查一次固件更新: 拉到在线最新固件并与【已连接设备】版本比对,
    // 在线更新才提醒。未插设备时只缓存最新版; 之后插上 USB 由 deviceVersionChanged 触发比对。
    QTimer::singleShot(5000, &app, [&otaManager]() { otaManager.checkFirmwareUpdate(true); });

    // 现在才显式显示窗口，任务栏捕获带图标的窗口
    if (win)
        win->show();

#ifndef Q_OS_WIN
    /* ===== macOS/Linux: 切走再切回时自动召回窗口 =====
     * 本工程 onClosing 是"收进托盘"(close.accepted=false + hide()), 不是真退出
     * (见 qml/Main.qml 末尾)。Windows 上点任务栏图标能叫回来, 但 macOS 没有对应
     * 机制: 点 Dock 图标 / Cmd+Tab 切回只会切应用, 隐藏的窗口不会出现, 用户只能
     * 去菜单栏找那个小图标 —— 表现就是"切换后无法切到前台"。
     *
     * ⚠️ 判据必须是 visibility() 而不是 isVisible():
     *   hide()      -> isVisible()==false, visibility()==Hidden
     *   最小化      -> isVisible()==true (!), visibility()==Minimized
     * 只用 isVisible() 会漏掉"最小化"这条路径 —— 实测点 ✕ 收进托盘后窗口是
     * Hidden, 但用户若用最小化按钮/快捷键收起, 窗口是 Minimized, 同样回不来。 */
    auto restoreIfCollapsed = [win]() {
        if (!win)
            return;
        const QWindow::Visibility vis = win->visibility();
        if (vis == QWindow::Hidden || vis == QWindow::Minimized) {
#ifdef Q_OS_MACOS
            /* 关闭窗口后应用处于 Accessory（无 Dock 图标）；召回窗口时恢复 Regular。 */
            macSetDockIconVisible(true);
#endif
            win->show();
            win->raise();
            win->requestActivate();
        }
    };

    QObject::connect(&app, &QGuiApplication::applicationStateChanged, win,
                     [restoreIfCollapsed](Qt::ApplicationState state) {
        if (state == Qt::ApplicationActive)
            restoreIfCollapsed();
    });
#ifdef Q_OS_MACOS
    /* 点 Dock 图标触发的是"重开"(reopen) 而非状态变化: 应用已是 Active 时
     * Dock 点击不会再发 applicationStateChanged, 上面的 lambda 收不到。
     * 用事件过滤拦 QEvent::ApplicationActivate 作为补充路径。 */
    struct ReopenFilter : QObject {
        std::function<void()> restore;
        explicit ReopenFilter(std::function<void()> fn, QObject *parent = nullptr)
            : QObject(parent), restore(std::move(fn)) {}
        bool eventFilter(QObject *, QEvent *e) override {
            if (e->type() == QEvent::ApplicationActivate)
                restore();
            return false;   // 不吞事件
        }
    };
    app.installEventFilter(new ReopenFilter(restoreIfCollapsed, &app));
#endif
#endif

    return app.exec();
}
