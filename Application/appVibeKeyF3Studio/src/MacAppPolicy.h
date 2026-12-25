#pragma once

/* macOS 激活策略辅助：控制 Dock 图标显示/隐藏。
 * 关闭主窗口收进菜单栏后调用 macSetDockIconVisible(false)（Accessory），
 * 只保留顶部状态栏图标、Dock 不再显示；从菜单栏恢复窗口时切回 Regular。 */
void macSetDockIconVisible(bool visible);
