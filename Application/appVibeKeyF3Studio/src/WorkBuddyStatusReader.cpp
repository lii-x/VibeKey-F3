#include "WorkBuddyStatusReader.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QJsonValue>
#include <QProcess>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QString>
#include <QUuid>
#include <QVariant>
#include <QDebug>

#ifdef Q_OS_WIN
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <tlhelp32.h>
#endif

namespace WorkBuddyStatusReader {
namespace {

/* ---- 常量（与 workbuddy_status.py 保持一致） ---- */
constexpr qint64 HOLD_MS = 15 * 1000;             // busy 状态保持时长
constexpr qint64 COMPLETE_GRACE_MS = 1500;        // 刚回完缓冲期
constexpr qint64 AUTO_FRESH_MS = 15 * 1000;       // 自动化任务新鲜窗口
constexpr qint64 AWAIT_TIMEOUT_MS = 120 * 1000;   // 哨兵文件有效期
constexpr qint64 SAFEDEL_MAX_AGE_MS = 30 * 60 * 1000;
constexpr qint64 ALERT_LINGER_MS = 1200;          // 高风险审批迟滞
constexpr qint64 RECENT_WINDOW_MS = 7LL * 24 * 60 * 60 * 1000;
constexpr qint64 ERROR_WINDOW_MS = 3 * 60 * 1000;

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

/* 与 Python os.path.expanduser("~") 同语义：
 * Windows 优先 USERPROFILE（再 HOMEDRIVE+HOMEPATH），不看 HOME；
 * 类 Unix 优先 HOME。QDir::homePath() 在 Windows 走 KnownFolder（忽略环境变量），
 * 与旧 worker 不一致，故这里显式按环境变量解析。 */
QString homeDir()
{
#ifdef Q_OS_WIN
    const QString up = qEnvironmentVariable("USERPROFILE");
    if (!up.isEmpty())
        return QDir::cleanPath(up);
    const QString hd = qEnvironmentVariable("HOMEDRIVE");
    const QString hp = qEnvironmentVariable("HOMEPATH");
    if (!hd.isEmpty() && !hp.isEmpty())
        return QDir::cleanPath(hd + hp);
    return QDir::homePath();
#else
    const QString h = qEnvironmentVariable("HOME");
    if (!h.isEmpty())
        return QDir::cleanPath(h);
    return QDir::homePath();
#endif
}

/* 与 Python tempfile.gettempdir() 同顺序：TMPDIR / TEMP / TMP（存在的第一个）。 */
QString tempDir()
{
    const char *vars[] = {"TMPDIR", "TEMP", "TMP"};
    for (const char *v : vars) {
        const QString s = qEnvironmentVariable(v);
        if (!s.isEmpty() && QDir(s).exists())
            return QDir::cleanPath(s);
    }
    return QDir::tempPath();
}

QString wbHome()
{
    return homeDir() + "/.workbuddy";
}

QString dbPath()        { return wbHome() + "/workbuddy.db"; }
QString stateFilePath() { return wbHome() + "/wb_monitor_state.json"; }
QString sentinelPath()  { return wbHome() + "/wb_awaiting.json"; }
QString safedelDir()    { return tempDir() + "/codebuddy-safe-delete"; }

/* 可能是秒/毫秒的时间戳统一成毫秒（created_at/updated_at 均为毫秒）。 */
qint64 ms(qint64 v)
{
    if (v <= 0)
        return 0;
    return (v > 1000000000000LL) ? v : v * 1000;
}

QString relTime(qint64 msVal)
{
    if (msVal == 0)
        return QString();
    double secs = (nowMs() - msVal) / 1000.0;
    if (secs < 0)
        secs = 0;
    if (secs < 60)
        return QStringLiteral("刚刚");
    if (secs < 3600)
        return QStringLiteral("%1分钟前").arg(int(secs / 60));
    if (secs < 86400)
        return QStringLiteral("%1小时前").arg(int(secs / 3600));
    return QDateTime::fromMSecsSinceEpoch(msVal).toString(QStringLiteral("MM-dd HH:mm"));
}

QJsonObject loadState()
{
    QFile f(stateFilePath());
    if (!f.open(QIODevice::ReadOnly))
        return QJsonObject();
    const QByteArray raw = f.readAll();
    QJsonParseError perr;
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &perr);
    if (perr.error != QJsonParseError::NoError || !doc.isObject())
        return QJsonObject();
    return doc.object();
}

void saveState(const QJsonObject &obj)
{
    QFile f(stateFilePath());
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return;
    f.write(QJsonDocument(obj).toJson(QJsonDocument::Compact));
}

double loadStateNumber(const QString &key)
{
    const QJsonValue v = loadState().value(key);
    if (v.isDouble())
        return v.toDouble();
    if (v.isString()) {
        bool ok = false;
        const double d = v.toString().toDouble(&ok);
        return ok ? d : 0.0;
    }
    return 0.0;
}

void saveStateNumber(const QString &key, double value)
{
    QJsonObject st = loadState();
    st[key] = value;
    saveState(st);
}

/* 高风险命令审批检测：%TEMP%/codebuddy-safe-delete/ 下最近的 report-* 文件。
 * 判据是"文件存在"而非新鲜（见 py 注释），30 分钟仅防漏删残留。 */
bool highRiskApprovalPending(QString *detail)
{
    detail->clear();
    QDir dir(safedelDir());
    if (!dir.exists())
        return false;
    const QFileInfoList entries = dir.entryInfoList(QStringList() << QStringLiteral("report-*"),
                                                    QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot,
                                                    QDir::Time);
    qint64 newest = 0;
    QString name;
    for (const QFileInfo &fi : entries) {
        if (!fi.isFile())
            continue;
        if (!fi.fileName().startsWith(QStringLiteral("report-")))
            continue;
        const qint64 mt = fi.lastModified().toMSecsSinceEpoch();
        if (mt > newest) {
            newest = mt;
            name = fi.fileName();
        }
    }
    if (!name.isEmpty() && (nowMs() - newest) < SAFEDEL_MAX_AGE_MS) {
        *detail = name;
        return true;
    }
    return false;
}

/* WorkBuddy 主进程是否在运行（跨平台）。
 * Windows：原生进程快照按镜像名前缀 workbuddy 匹配（兼容 WorkBuddy.exe / WorkBuddy-app.exe），
 *          不再每 3s 拉起 tasklist 子进程。
 * macOS：pgrep -f 匹配 WorkBuddy(-app)?.app/Contents/MacOS/(Electron|WorkBuddy(-app)?) 路径。 */
bool workbuddyProcAlive()
{
#ifdef Q_OS_WIN
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return false;
    bool found = false;
    PROCESSENTRY32W pe;
    ZeroMemory(&pe, sizeof(pe));
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            const QString exe = QString::fromWCharArray(pe.szExeFile).toLower();
            if (exe.startsWith(QStringLiteral("workbuddy"))) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
#else
    QProcess proc;
    proc.start(QStringLiteral("pgrep"),
               QStringList() << QStringLiteral("-f")
                             << QStringLiteral("/WorkBuddy(?:-app)?\\.app/Contents/MacOS/(?:Electron|WorkBuddy(?:-app)?)$"));
    if (!proc.waitForFinished(5000))
        return false;
    return proc.exitCode() == 0 && !proc.readAllStandardOutput().trimmed().isEmpty();
#endif
}

bool isDoneState(const QString &s)
{
    return s == QLatin1String("active") || s == QLatin1String("completed")
        || s == QLatin1String("terminated") || s == QLatin1String("archived");
}

QJsonObject defaultResult()
{
    QJsonObject r;
    r[QStringLiteral("status")] = QStringLiteral("idle");
    r[QStringLiteral("task")] = QJsonValue::Null;
    r[QStringLiteral("active")] = false;
    r[QStringLiteral("alert")] = false;
    r[QStringLiteral("alertDetail")] = QString();
    r[QStringLiteral("recent")] = QJsonArray();
    r[QStringLiteral("todayRuns")] = 0;
    r[QStringLiteral("todaySuccess")] = 0;
    r[QStringLiteral("todayFail")] = 0;
    r[QStringLiteral("lastError")] = QJsonValue::Null;
    return r;
}

} // namespace

QJsonObject readStatus()
{
    QJsonObject result = defaultResult();
    if (!QFileInfo::exists(dbPath()))
        return result;

    const QString conn = QStringLiteral("wbstatus_") + QUuid::createUuid().toString(QUuid::Id128);
    bool dbError = false;
    QString dbErrorText;

    bool hasLast = false;
    QString lastTitle;
    QVariant lastSuccess;     // 保留 NULL / 0 / 1 语义（Python `last[1] == 0`）
    qint64 lastCreatedAt = 0;
    qint64 lastUpdatedAt = 0;
    QJsonArray recent;
    int todayRuns = 0, todaySuccess = 0, todayFail = 0;
    QJsonValue lastError = QJsonValue::Null;

    bool sessionActive = false;
    QString activeSessionKey;
    QString lastSessionKey;
    QString sessionTitle;
    qint64 lastSessionLa = 0;

    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
        db.setDatabaseName(dbPath());
        if (!db.open()) {
            dbErrorText = db.lastError().text();
            dbError = true;
        } else {
            QSqlQuery q(db);
            const qint64 now = nowMs();

            /* 1) 最近运行（7 天内，limit 5） */
            const qint64 cutoff = now - RECENT_WINDOW_MS;
            if (!q.prepare(QStringLiteral(
                    "SELECT thread_title, result_success, status, created_at, updated_at "
                    "FROM automation_runs "
                    "WHERE created_at >= ? OR updated_at >= ? "
                    "ORDER BY max(created_at, updated_at) DESC LIMIT 5"))) {
                dbError = true; dbErrorText = q.lastError().text();
            } else {
                q.addBindValue(cutoff);
                q.addBindValue(cutoff);
                if (!q.exec()) {
                    dbError = true; dbErrorText = q.lastError().text();
                }
            }

            if (!dbError) {
                while (q.next()) {
                    const QVariant tTitle = q.value(0);
                    const QVariant tSuccess = q.value(1);
                    const qint64 created = ms(q.value(3).toLongLong());
                    const qint64 updated = ms(q.value(4).toLongLong());
                    const qint64 shown = updated ? updated : created;

                    if (!hasLast) {
                        hasLast = true;
                        lastTitle = tTitle.isNull() ? QString() : tTitle.toString();
                        lastSuccess = tSuccess;
                        lastCreatedAt = created;
                        lastUpdatedAt = updated;
                    }
                    QJsonObject item;
                    item[QStringLiteral("name")] = (tTitle.isNull() || tTitle.toString().isEmpty())
                            ? QStringLiteral("(未命名任务)") : tTitle.toString();
                    item[QStringLiteral("success")] = !tSuccess.isNull() && tSuccess.toInt() != 0;
                    item[QStringLiteral("timeText")] = relTime(shown);
                    recent.append(item);
                }

                /* 今日统计（本地时区零点） */
                if (!dbError) {
                    const qint64 todayStart = QDateTime(QDate::currentDate(), QTime(0, 0)).toMSecsSinceEpoch();
                    if (!q.prepare(QStringLiteral(
                            "SELECT count(*), "
                            "sum(CASE WHEN result_success = 1 THEN 1 ELSE 0 END), "
                            "sum(CASE WHEN result_success = 0 THEN 1 ELSE 0 END) "
                            "FROM automation_runs WHERE created_at >= ?"))) {
                        dbError = true; dbErrorText = q.lastError().text();
                    } else {
                        q.addBindValue(todayStart);
                        if (!q.exec()) {
                            dbError = true; dbErrorText = q.lastError().text();
                        } else if (q.next()) {
                            todayRuns = q.value(0).isNull() ? 0 : q.value(0).toInt();
                            todaySuccess = q.value(1).isNull() ? 0 : q.value(1).toInt();
                            todayFail = q.value(2).isNull() ? 0 : q.value(2).toInt();
                        }
                    }
                }

                /* last_error */
                if (!dbError) {
                    if (!q.exec(QStringLiteral(
                            "SELECT last_error FROM automation_runtime_state "
                            "WHERE last_error IS NOT NULL AND last_error != '' LIMIT 1"))) {
                        dbError = true; dbErrorText = q.lastError().text();
                    } else if (q.next()) {
                        const QVariant le = q.value(0);
                        if (!le.isNull())
                            lastError = QJsonValue(le.toString());
                    }
                }
            }

            /* 会话状态（独立 try/except：表缺失等只影响会话判定，不影响整体） */
            if (!dbError) {
                const qint64 sNow = nowMs();
                bool sessionErr = false;

                /* ① 进行中会话（working/planning）优先 */
                {
                    QSqlQuery qa(db);
                    if (!qa.exec(QStringLiteral(
                            "SELECT title, status FROM sessions "
                            "WHERE lower(status) IN ('working','planning') "
                            "ORDER BY max(updated_at, last_activity_at) DESC LIMIT 1"))) {
                        sessionErr = true;
                    } else if (qa.next()) {
                        const QVariant st = qa.value(1);
                        activeSessionKey = st.isNull() ? QString() : st.toString().toLower();
                        sessionActive = true;
                        const QVariant ti = qa.value(0);
                        sessionTitle = (ti.isNull() || ti.toString().isEmpty()) ? QString() : ti.toString();
                    }
                }

                /* ② 回退：全局最新一条 */
                if (!sessionErr) {
                    QSqlQuery qb(db);
                    if (!qb.exec(QStringLiteral(
                            "SELECT title, status, last_activity_at FROM sessions "
                            "ORDER BY max(updated_at, last_activity_at) DESC LIMIT 1"))) {
                        sessionErr = true;
                    } else if (qb.next()) {
                        const QVariant st = qb.value(1);
                        lastSessionKey = st.isNull() ? QString() : st.toString().toLower();
                        const qint64 la = qb.value(2).isNull() ? 0 : ms(qb.value(2).toLongLong());
                        lastSessionLa = la;
                        if (!sessionActive && isDoneState(lastSessionKey) && la
                            && (sNow - la) < COMPLETE_GRACE_MS) {
                            sessionActive = true;
                            const QVariant ti = qb.value(0);
                            sessionTitle = (ti.isNull() || ti.toString().isEmpty()) ? QString() : ti.toString();
                        }
                    }
                }

                /* 与 Python except 分支一致：会话查询出错只把 session_active 置 False */
                if (sessionErr)
                    sessionActive = false;
            }

            db.close();
        }
    }
    QSqlDatabase::removeDatabase(conn);

    if (dbError) {
        result[QStringLiteral("lastError")] = QStringLiteral("db_error: %1").arg(dbErrorText);
        return result;
    }

    /* ---- 状态判定 ---- */
    const bool procAlive = workbuddyProcAlive();
    bool recentRunFresh = false;
    if (hasLast) {
        const qint64 ru = lastUpdatedAt ? lastUpdatedAt : lastCreatedAt;
        recentRunFresh = (nowMs() - ru) < AUTO_FRESH_MS;
    }
    const bool nowBusy = procAlive && (sessionActive || recentRunFresh);

    const qint64 now = nowMs();
    const bool completedDone = !sessionActive && isDoneState(lastSessionKey)
            && lastSessionLa && (now - lastSessionLa) > COMPLETE_GRACE_MS;

    const qint64 lastBusy = qint64(loadStateNumber(QStringLiteral("last_busy_ts")));
    bool busy = false;
    if (nowBusy) {
        busy = true;
        saveStateNumber(QStringLiteral("last_busy_ts"), double(now));
    } else if (completedDone) {
        busy = false;
    } else if (procAlive && (now - lastBusy) < HOLD_MS) {
        busy = true;
    } else {
        busy = false;
    }

    QString taskName;
    bool hasTask = false;
    QString status;
    if (busy) {
        status = QStringLiteral("busy");
        if (sessionActive && !sessionTitle.isEmpty()) {
            taskName = sessionTitle;
            hasTask = true;
        } else if (hasLast) {
            if (!lastTitle.isEmpty()) {
                taskName = lastTitle;
                hasTask = true;
            }
        }
    } else if (hasLast && !lastSuccess.isNull() && lastSuccess.toInt() == 0
               && (nowMs() - lastCreatedAt) < ERROR_WINDOW_MS) {
        status = QStringLiteral("error");
        if (!lastTitle.isEmpty()) {
            taskName = lastTitle;
            hasTask = true;
        }
    } else {
        status = QStringLiteral("idle");
    }

    /* ---- await ---- */
    bool isAwait = (activeSessionKey == QLatin1String("planning")
                    || lastSessionKey == QLatin1String("planning"));
    QString awaitPrompt;
    if (!isAwait) {
        QFile sf(sentinelPath());
        if (sf.exists() && sf.open(QIODevice::ReadOnly)) {
            QJsonParseError perr;
            const QJsonDocument doc = QJsonDocument::fromJson(sf.readAll(), &perr);
            if (perr.error == QJsonParseError::NoError && doc.isObject()) {
                const QJsonObject sj = doc.object();
                const QJsonValue tsV = sj.value(QStringLiteral("ts"));
                qint64 ts = 0;
                if (tsV.isDouble())
                    ts = qint64(tsV.toDouble());
                else if (tsV.isString()) {
                    bool ok = false;
                    ts = tsV.toString().toLongLong(&ok);
                    if (!ok)
                        ts = 0;
                }
                if ((nowMs() - ts) < AWAIT_TIMEOUT_MS) {
                    isAwait = true;
                    const QJsonValue pr = sj.value(QStringLiteral("prompt"));
                    if (pr.isString() && !pr.toString().isEmpty())
                        awaitPrompt = pr.toString();
                }
            }
        }
    }
    if (isAwait) {
        status = QStringLiteral("await");
        if (!awaitPrompt.isEmpty()) {
            taskName = awaitPrompt;
            hasTask = true;
        }
    }

    /* ---- alert（高风险命令审批，优先级最高） ---- */
    QString alertDetail;
    const bool alertHit = highRiskApprovalPending(&alertDetail);
    const qint64 lastAlert = qint64(loadStateNumber(QStringLiteral("last_alert_ts")));
    bool isAlert;
    if (alertHit) {
        saveStateNumber(QStringLiteral("last_alert_ts"), double(nowMs()));
        isAlert = true;
    } else {
        isAlert = (nowMs() - lastAlert) < ALERT_LINGER_MS;
    }
    if (isAlert) {
        status = QStringLiteral("alert");
        if (alertHit) {
            taskName = QStringLiteral("等待确认：高风险命令");
            hasTask = true;
        }
    }

    result[QStringLiteral("status")] = status;
    result[QStringLiteral("task")] = hasTask ? QJsonValue(taskName) : QJsonValue(QJsonValue::Null);
    result[QStringLiteral("active")] = (busy || isAwait || isAlert);
    result[QStringLiteral("alert")] = isAlert;
    result[QStringLiteral("alertDetail")] = alertHit ? alertDetail : QString();
    result[QStringLiteral("recent")] = recent;
    result[QStringLiteral("todayRuns")] = todayRuns;
    result[QStringLiteral("todaySuccess")] = todaySuccess;
    result[QStringLiteral("todayFail")] = todayFail;
    result[QStringLiteral("lastError")] = lastError;
    return result;
}

} // namespace WorkBuddyStatusReader
