#ifndef WORKBUDDYSTATUSREADER_H
#define WORKBUDDYSTATUSREADER_H

/* WorkBuddyStatusReader —— workbuddy_status.py 的原生 C++ 等价实现（12-19）。
 *
 * 读取 ~/.workbuddy/workbuddy.db 等状态来源，返回与旧 worker 单行 JSON 完全同构的
 * QJsonObject（字段：status/task/active/alert/alertDetail/recent/todayRuns/
 * todaySuccess/todayFail/lastError）。逻辑逐条对照 workers/workbuddy_status.py，
 * 含"完成才空闲"保持期、await/alert 判定与 1.2s 迟滞、state 文件等全部细节。
 *
 * 阻塞函数（SQLite 查询 + 进程枚举），调用方应放在后台线程执行
 * （WorkBuddyMonitor 用 QtConcurrent::run，避免每 3s 阻塞 GUI 线程）。 */

#include <QJsonObject>

namespace WorkBuddyStatusReader {

QJsonObject readStatus();

} // namespace WorkBuddyStatusReader

#endif // WORKBUDDYSTATUSREADER_H
