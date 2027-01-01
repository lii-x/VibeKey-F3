#ifndef NATIVE_NET_H
#define NATIVE_NET_H

#include <QStringList>

/* native_net —— workers/net_worker.py 的原生实现（QNetworkAccessManager）。
 * 参数与输出协议与旧脚本完全一致：
 *   list [bin|setup] [force]      -> RELEASES_JSON:<json> / RELEASES_DONE
 *   download <url> <dest>         -> PROGRESS:n / DOWNLOAD_OK:<path>
 *   usage
 *   stderr: CACHE_HIT / CACHE_STALE 提示；stdout: ERROR: 文本
 * 返回进程退出码。 */
namespace native_net {
int run(const QStringList &args);
}

#endif // NATIVE_NET_H
