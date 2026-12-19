#include "native_net.h"
#include "native_worker_io.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QVariant>

using namespace native_io;

namespace {

const QString kRepo = QStringLiteral("lii-x/vibe-key-f3");
const QString kApiBase = QStringLiteral("https://gitee.com/api/v5");
const QString kReleasesUrl = kApiBase + QStringLiteral("/repos/") + kRepo + QStringLiteral("/releases");
const QString kUa = QStringLiteral("VibeKeyF3Studio/1.0 (OTA net worker)");

const double kCacheTtlSec = 1800.0;
const double kCacheStaleMaxSec = 7.0 * 86400.0;

QString cacheDir()      { return QDir::tempPath() + QStringLiteral("/vibekey_ota"); }
QString cacheFile(const QString &kind) { return cacheDir() + QStringLiteral("/list_") + kind + QStringLiteral(".json"); }

double nowSec()
{
    return double(QDateTime::currentMSecsSinceEpoch()) / 1000.0;
}

QString token()
{
    return qEnvironmentVariable("GITEE_TOKEN").trimmed();
}

QNetworkRequest makeRequest(const QUrl &url)
{
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::UserAgentHeader, kUa);
    req.setRawHeader("Accept-Encoding", "identity");
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);
    return req;
}

struct HttpResult {
    bool ok = false;
    int status = 0;
    QString reason;
    QString error;
    QByteArray body;
};

HttpResult httpGet(const QUrl &url, int timeoutMs)
{
    HttpResult r;
    QNetworkAccessManager nam;
    QNetworkRequest req = makeRequest(url);
    req.setTransferTimeout(timeoutMs);
    QNetworkReply *reply = nam.get(req);
    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();

    r.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    r.reason = reply->attribute(QNetworkRequest::HttpReasonPhraseAttribute).toString();
    r.body = reply->readAll();
    if (reply->error() == QNetworkReply::NoError) {
        r.ok = true;
    } else if (r.status >= 400) {
        r.error = QStringLiteral("HTTP %1 %2").arg(r.status).arg(r.reason);
    } else {
        r.error = reply->errorString();
    }
    reply->deleteLater();
    return r;
}

qint64 headSize(const QString &url)
{
    if (url.isEmpty())
        return 0;
    QNetworkAccessManager nam;
    QNetworkRequest req = makeRequest(QUrl(url));
    req.setTransferTimeout(30000);
    QNetworkReply *reply = nam.head(req);
    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();
    qint64 size = 0;
    if (reply->error() == QNetworkReply::NoError) {
        const QVariant cl = reply->header(QNetworkRequest::ContentLengthHeader);
        if (cl.isValid())
            size = cl.toLongLong();
    }
    reply->deleteLater();
    return size > 0 ? size : 0;
}

struct CacheData {
    double ts = 0.0;
    QJsonArray data;
    bool valid = false;
};

CacheData cacheRead(const QString &kind)
{
    CacheData c;
    QFile f(cacheFile(kind));
    if (!f.open(QIODevice::ReadOnly))
        return c;
    QJsonParseError perr;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &perr);
    if (perr.error != QJsonParseError::NoError || !doc.isObject())
        return c;
    const QJsonObject obj = doc.object();
    const QJsonValue data = obj.value(QStringLiteral("data"));
    if (!data.isArray())
        return c;
    c.data = data.toArray();
    const QJsonValue ts = obj.value(QStringLiteral("ts"));
    c.ts = ts.isDouble() ? ts.toDouble() : ts.toString().toDouble();
    if (!(c.ts > 0))
        c.ts = 0.0;
    c.valid = true;
    return c;
}

void cacheWrite(const QString &kind, const QJsonArray &data)
{
    QDir().mkpath(cacheDir());
    const QString path = cacheFile(kind);
    const QString tmp = path + QStringLiteral(".tmp");
    QJsonObject obj;
    obj[QStringLiteral("ts")] = nowSec();
    obj[QStringLiteral("data")] = data;
    {
        QFile f(tmp);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return;
        f.write(QJsonDocument(obj).toJson(QJsonDocument::Compact));
    }
    QFile::remove(path);   // Windows rename 不覆盖已存在文件
    QFile::rename(tmp, path);
}

void emitListOutput(const QJsonArray &items)
{
    native_io::out(QStringLiteral("RELEASES_JSON:")
                   + QString::fromUtf8(QJsonDocument(items).toJson(QJsonDocument::Compact)));
    native_io::out(QStringLiteral("RELEASES_DONE"));
}

int fallbackOrFail(const QString &kind, const CacheData &cached, const QString &why)
{
    const double now = nowSec();
    if (cached.valid && (now - cached.ts) < kCacheStaleMaxSec) {
        err(QStringLiteral("CACHE_STALE:获取失败(%1), 改用 %2 分钟前的缓存")
                .arg(why).arg(qRound64((now - cached.ts) / 60.0)));
        emitListOutput(cached.data);
        return 0;
    }
    out(QStringLiteral("ERROR:获取版本列表失败: ") + why);
    if (why.contains(QStringLiteral("403"))) {
        out(QStringLiteral("ERROR:原因: Gitee 匿名 API 配额已耗尽(限流, 通常按小时恢复)。"
                           "可设置 GITEE_TOKEN 环境变量以提高配额, 或稍后再试。"));
    }
    return 1;
}

QString setupAssetVersion(const QString &fname)
{
    const QString low = fname.toLower();
    if (!(low.startsWith(QStringLiteral("vibekey-f3_studio_setup_")) && low.endsWith(QStringLiteral(".exe"))))
        return QString();
    static const QRegularExpression re(QStringLiteral("_v(\\d+(?:\\.\\d+){1,2})\\.exe$"));
    const QRegularExpressionMatch m = re.match(low);
    return m.hasMatch() ? m.captured(1) : QStringLiteral("0");
}

QString asString(const QJsonValue &v, const QString &def = QString())
{
    if (v.isString())
        return v.toString();
    if (v.isDouble())
        return QString::number(qint64(v.toDouble()));
    if (v.isBool())
        return v.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    return def;
}

int cmdList(const QString &kind, bool force)
{
    if (kind != QLatin1String("bin") && kind != QLatin1String("setup")) {
        out(QStringLiteral("ERROR:未知资产类型 %1 (可选 bin|setup)").arg(kind));
        return 2;
    }

    /* ① 缓存新鲜且未强制刷新 -> 直接返回 */
    CacheData cached = cacheRead(kind);
    const double now = nowSec();
    if (!force && cached.valid && (now - cached.ts) < kCacheTtlSec) {
        err(QStringLiteral("CACHE_HIT:复用 %1 秒前的缓存(未请求 Gitee)")
                .arg(qRound64(now - cached.ts)));
        emitListOutput(cached.data);
        return 0;
    }

    /* ② 请求 Gitee releases */
    QUrl url(kReleasesUrl);
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("per_page"), QStringLiteral("20"));
    const QString tok = token();
    if (!tok.isEmpty())
        query.addQueryItem(QStringLiteral("access_token"), tok);
    url.setQuery(query);

    const HttpResult res = httpGet(url, 30000);
    if (!res.ok)
        return fallbackOrFail(kind, cached, res.error);

    QJsonParseError perr;
    const QJsonDocument doc = QJsonDocument::fromJson(res.body, &perr);
    if (perr.error != QJsonParseError::NoError || !doc.isArray()) {
        const QString snippet = QString::fromUtf8(res.body.left(200));
        return fallbackOrFail(kind, cached,
                              QStringLiteral("版本列表格式异常: ") + snippet);
    }

    const QJsonArray releases = doc.array();
    QJsonArray outArr;
    for (const QJsonValue &rv : releases) {
        if (!rv.isObject())
            continue;
        const QJsonObject rel = rv.toObject();
        const QString tag = asString(rel.value(QStringLiteral("tag_name")));
        const QJsonArray assets = rel.value(QStringLiteral("assets")).toArray();
        for (const QJsonValue &av : assets) {
            if (!av.isObject())
                continue;
            const QJsonObject a = av.toObject();
            const QString fname = asString(a.value(QStringLiteral("name")));
            QString ver;
            if (kind == QLatin1String("bin")) {
                if (!fname.toLower().endsWith(QStringLiteral(".bin")))
                    continue;
            } else {
                ver = setupAssetVersion(fname);
                if (ver.isEmpty())
                    continue;
            }
            const QString url2 = asString(a.value(QStringLiteral("browser_download_url")));
            qint64 size = 0;
            const QJsonValue sv = a.value(QStringLiteral("size"));
            if (sv.isDouble())
                size = qint64(sv.toDouble());
            else if (sv.isString())
                size = sv.toString().toLongLong();
            if (size <= 0 && !url2.isEmpty())
                size = headSize(url2);

            QJsonObject item;
            item[QStringLiteral("tag")] = tag;
            const QString relName = asString(rel.value(QStringLiteral("name")));
            item[QStringLiteral("name")] = relName.isEmpty() ? tag : relName;
            QString date = asString(rel.value(QStringLiteral("published_at")));
            if (date.isEmpty())
                date = asString(rel.value(QStringLiteral("created_at")));
            item[QStringLiteral("date")] = date;
            item[QStringLiteral("body")] = asString(rel.value(QStringLiteral("body")));
            item[QStringLiteral("file")] = fname;
            item[QStringLiteral("url")] = url2;
            item[QStringLiteral("size")] = QJsonValue(size);
            item[QStringLiteral("ver")] = ver;
            outArr.append(item);
        }
    }

    cacheWrite(kind, outArr);
    emitListOutput(outArr);
    if (outArr.isEmpty()) {
        const QString hint = (kind == QLatin1String("bin")) ? QStringLiteral("固件 .bin")
                                                            : QStringLiteral("上位机安装包");
        out(QStringLiteral("STATUS:仓库暂无可用%1发布").arg(hint));
    }
    return 0;
}

int cmdDownload(const QString &url, const QString &dest)
{
    if (!url.startsWith(QStringLiteral("http"))) {
        out(QStringLiteral("ERROR:无效下载地址"));
        return 1;
    }

    QFile file(dest);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        out(QStringLiteral("ERROR:下载失败: 无法写入 %1").arg(dest));
        return 1;
    }

    QNetworkAccessManager nam;
    QNetworkRequest req = makeRequest(QUrl(url));
    req.setTransferTimeout(60000);
    QNetworkReply *reply = nam.get(req);

    qint64 total = -1;
    qint64 done = 0;
    int lastPct = -1;
    bool wroteAny = false;

    auto consume = [&]() {
        const QByteArray chunk = reply->readAll();
        if (chunk.isEmpty())
            return;
        if (total < 0) {
            const QVariant cl = reply->header(QNetworkRequest::ContentLengthHeader);
            total = cl.isValid() ? cl.toLongLong() : 0;
            if (total < 0)
                total = 0;
        }
        file.write(chunk);
        wroteAny = true;
        done += chunk.size();
        if (total > 0) {
            const int pct = int(done * 100 / total);
            if (pct != lastPct) {
                lastPct = pct;
                out(QStringLiteral("PROGRESS:%1").arg(pct));
            }
        }
    };

    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::readyRead, &loop, consume);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();
    consume();
    file.close();

    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QString reason = reply->attribute(QNetworkRequest::HttpReasonPhraseAttribute).toString();
    const bool ok = (reply->error() == QNetworkReply::NoError) && status < 400;
    if (!ok) {
        if (status >= 400)
            out(QStringLiteral("ERROR:下载失败 HTTP %1: %2").arg(status).arg(reason));
        else
            out(QStringLiteral("ERROR:下载失败: ") + reply->errorString());
        reply->deleteLater();
        QFile::remove(dest);
        return 1;
    }
    reply->deleteLater();

    out(QStringLiteral("DOWNLOAD_OK:") + dest);
    return 0;
}

} // namespace

namespace native_net {

int run(const QStringList &args)
{
    if (args.isEmpty()) {
        out(QStringLiteral("Usage: net_worker.py list [bin|setup] | download <url> <dest>"));
        return 2;
    }
    const QString cmd = args.at(0);
    if (cmd == QLatin1String("usage")) {
        out(QStringLiteral("Usage: net_worker.py list [bin|setup] | download <url> <dest>"));
        return 0;
    }
    if (cmd == QLatin1String("list")) {
        const QString kind = args.size() > 1 ? args.at(1) : QStringLiteral("bin");
        const bool force = args.size() > 2 && args.at(2) == QLatin1String("force");
        return cmdList(kind, force);
    }
    if (cmd == QLatin1String("download")) {
        if (args.size() < 3) {
            out(QStringLiteral("ERROR:Usage: net_worker.py download <url> <dest>"));
            return 2;
        }
        return cmdDownload(args.at(1), args.at(2));
    }
    out(QStringLiteral("ERROR:未知命令 %1").arg(cmd));
    return 2;
}

} // namespace native_net
