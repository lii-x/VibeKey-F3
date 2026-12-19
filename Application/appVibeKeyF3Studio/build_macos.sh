#!/bin/bash
# ============================================================================
#  build_macos.sh - VibeKey-F3 Studio macOS 构建脚本
#
#    ./build_macos.sh              -> universal2 Release 构建 + 原生 worker + 签名
#    ./build_macos.sh clean        -> 删除 build/macos 后完整重建
#    ./build_macos.sh build        -> 只编译（不做 macdeployqt / 签名）
#
#  默认产物:
#    build/macos/appVibeKeyF3Studio.app
#    build/macos/VibeKey-F3_Studio_v<版本>_universal.dmg（可拖拽安装）
#    - 官方 Qt 6.8.x（universal2: arm64 + x86_64）
#    - 最低 macOS 14.0
#    - 全部 worker 已原生化（vibekey_worker，与主程序同目录），不内置 Python 运行时
#    - 构建完成后自动 codesign（默认 ad-hoc）+ 制作 DMG
#
#  Qt 依赖（官方 Qt，不要用 Homebrew Qt）:
#    python3 -m pip install aqtinstall
#    aqt install-qt mac desktop 6.8.3 clang_64 --modules qtserialport --outputdir "$HOME/Qt"
#    export QT_PREFIX="$HOME/Qt/6.8.3/macos"
#
#  可选环境变量:
#    QT_PREFIX            官方 Qt 根目录，默认 $HOME/Qt/6.8.3/macos
#    MIN_MACOS            最低系统版本，默认 14.0
#    ARCHS                架构，默认 "arm64;x86_64"；只开发可设 arm64 / x86_64
#    CODESIGN_IDENTITY    签名身份，默认 "-"（ad-hoc）；发布填 Developer ID
#    MAKE_DMG             默认 1，构建完自动打 DMG；设 0 可跳过
#
#  说明：universal2 要求 Qt 自身同时包含 arm64 与 x86_64（官方包满足）；
#  只出单架构时可设 ARCHS=arm64 或 ARCHS=x86_64。
# ============================================================================
set -euo pipefail

cd "$(dirname "$0")"

BUILD_DIR="build/macos"
QT_PREFIX="${QT_PREFIX:-$HOME/Qt/6.8.3/macos}"
MIN_MACOS="${MIN_MACOS:-14.0}"
ARCHS="${ARCHS:-arm64;x86_64}"
CODESIGN_IDENTITY="${CODESIGN_IDENTITY:--}"
MODE="${1:-all}"

if [[ "$MODE" == "clean" ]]; then
    echo "==> 清理 $BUILD_DIR"
    rm -rf "$BUILD_DIR"
    MODE=all
fi

# ---------------------------------------------------------------------------
# 构建互斥：同一个 build 目录只允许一个构建在跑
# ---------------------------------------------------------------------------
# 两个构建并发时后果不只是"慢"——它们会互相覆盖 .app：
#   A 在 codesign 前 B 刚 macdeployqt 改写了 .app，A 签的封条和磁盘内容对不上，
#   失败信息还极其误导（实测只报一句 "No such file or directory"）。
# 用 mkdir 做原子锁（macOS 自带，不依赖 flock）。
LOCK_DIR="$BUILD_DIR/.build.lock"
if ! mkdir "$LOCK_DIR" 2>/dev/null; then
    OWNER_PID="$(cat "$LOCK_DIR/pid" 2>/dev/null || echo '?')"
    if [[ "$OWNER_PID" =~ ^[0-9]+$ ]] && kill -0 "$OWNER_PID" 2>/dev/null; then
        cat >&2 <<EOF
[ERROR] 已有构建在运行（PID $OWNER_PID），同一个 $BUILD_DIR 不能并发构建。
        等它结束后重试，或先执行: kill $OWNER_PID
        锁目录: $LOCK_DIR
EOF
        exit 1
    fi
    echo "    [warn] 发现陈旧构建锁（PID $OWNER_PID 已退出），接管"
    rm -rf "$LOCK_DIR"
    mkdir "$LOCK_DIR"
fi
echo "$$" > "$LOCK_DIR/pid"
cleanup_lock() { rm -rf "$LOCK_DIR"; }
trap cleanup_lock EXIT INT TERM

if [[ ! -d "$QT_PREFIX/lib/cmake/Qt6Quick" ]]; then
    cat >&2 <<EOF
[ERROR] 未找到官方 Qt6: $QT_PREFIX
请安装官方 Qt 6.8.x（Homebrew 的 Qt 是单架构，不能做 universal2）:
  python3 -m pip install aqtinstall
  aqt install-qt mac desktop 6.8.3 clang_64 --modules qtserialport --outputdir "\$HOME/Qt"
或显式指定: QT_PREFIX=/path/to/Qt/6.8.3/macos ./build_macos.sh
EOF
    exit 1
fi
if [[ ! -x "$QT_PREFIX/bin/macdeployqt" ]]; then
    echo "[ERROR] 找不到 $QT_PREFIX/bin/macdeployqt" >&2
    exit 1
fi

echo "==> 构建配置"
QT_MINOS="$(vtool -show-build "$QT_PREFIX/lib/QtCore.framework/Versions/A/QtCore" 2>/dev/null | awk '/minos/{print $2; exit}')"
echo "    Qt       : $QT_PREFIX"
echo "    Qt 最低系统: ${QT_MINOS:-未知}"
echo "    目标系统  : macOS $MIN_MACOS"
echo "    架构      : $ARCHS"
echo "    签名      : $CODESIGN_IDENTITY"

# 防止误用 Homebrew Qt（单架构 / 可能按当前 macOS 26 构建）：
# 若 Qt 自身要求的最低系统高于目标，产出的 .app 在 14/15 上仍然起不来。
if [[ -n "$QT_MINOS" ]] && \
   [[ "$(printf '%s\n%s\n' "$MIN_MACOS" "$QT_MINOS" | sort -V | tail -1)" == "$QT_MINOS" ]] && \
   [[ "$QT_MINOS" != "$MIN_MACOS" ]]; then
    echo "[ERROR] Qt 最低系统 $QT_MINOS 高于目标 $MIN_MACOS；请使用官方 Qt 6.8.x（minos 12.0）" >&2
    exit 1
fi

echo "==> CMake 配置 (Release)"
cmake -B "$BUILD_DIR" -S . \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$QT_PREFIX" \
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$MIN_MACOS" \
    -DCMAKE_OSX_ARCHITECTURES="$ARCHS"

echo "==> 编译"
cmake --build "$BUILD_DIR" --parallel "$(sysctl -n hw.ncpu)"

APP="$BUILD_DIR/appVibeKeyF3Studio.app"
if [[ "$MODE" == "build" ]]; then
    echo "==> 完成（跳过打包/签名）: $APP"
    exit 0
fi

# ---------------------------------------------------------------------------
# 校验目标架构在 Qt 内均可用（universal2 要求 Qt 同时含 arm64 和 x86_64）
# ---------------------------------------------------------------------------
IFS=';' read -r -a BUILD_ARCHS <<< "$ARCHS"
for arch in "${BUILD_ARCHS[@]}"; do
    case "$arch" in
        arm64|x86_64) ;;
        *) echo "[ERROR] 不支持的架构: $arch（只支持 arm64 / x86_64）" >&2; exit 1 ;;
    esac
    if ! lipo -info "$QT_PREFIX/lib/QtCore.framework/Versions/A/QtCore" 2>/dev/null | grep -qw "$arch"; then
        echo "[ERROR] 当前 Qt 不包含 $arch 架构；universal2 构建必须使用官方 Qt" >&2
        exit 1
    fi
done

# ---------------------------------------------------------------------------
# macdeployqt
# ---------------------------------------------------------------------------
echo "==> macdeployqt 打包"
if [[ ! -f "$APP/Contents/MacOS/vibekey_worker" ]]; then
    echo "[ERROR] 缺少原生 worker 帮手: $APP/Contents/MacOS/vibekey_worker" >&2
    exit 1
fi
set +e
# 原生 worker 帮手（net/ota/config/ble）与主程序同在 Contents/MacOS，需一并做 Qt 框架部署
"$QT_PREFIX/bin/macdeployqt" "$APP" \
    -executable="$APP/Contents/MacOS/vibekey_worker" \
    -qmldir=qml \
    -libpath="$QT_PREFIX/lib" >"$BUILD_DIR/macdeployqt.log" 2>&1
MACDEPLOY_RC=$?
set -e
if [[ $MACDEPLOY_RC -ne 0 ]]; then
    echo "[ERROR] macdeployqt 失败 (exit $MACDEPLOY_RC)，完整日志: $BUILD_DIR/macdeployqt.log" >&2
    exit "$MACDEPLOY_RC"
fi

# macdeployqt 可能把 Finder 残留带进包；签名前清掉 .DS_Store。
find "$APP" -name '.DS_Store' -delete 2>/dev/null || true

# ---------------------------------------------------------------------------
# 重新签名（macdeployqt 会让原链接期签名失效）
# ---------------------------------------------------------------------------
echo "==> codesign"
xattr -cr "$APP" || true
if [[ "$CODESIGN_IDENTITY" == "-" ]]; then
    # ★ 11-25: ad-hoc 签名必须显式固定 identifier + designated requirement，
    #   否则蓝牙授权（TCC）在每次重新构建后都会失效。
    #
    # 原因：`codesign --sign -` 默认的 designated requirement 是
    #     designated => cdhash H"<当前二进制哈希>"
    # 而 cdhash **每次重新构建都会变**。TCC 里存的蓝牙授权正是绑定这条 DR 的，
    # 新构建一对不上就被当作全新请求、重新弹窗。tccd 日志实证：
    #     Failed to match existing code requirement ... cdhash H"9dc7..."
    #     AUTHREQ_PROMPTING: service=kTCCServiceBluetoothAlways
    # 叠加"常驻 BLE worker 进程不断重连/触碰 CoreBluetooth"，就是用户看到的
    # "关掉就马上又弹、永远点不完"（实测 6 小时 160 次弹窗，无一次成功授权）。
    #
    # 改成基于 identifier 的 DR 后，只要 bundle id 不变，授权就能跨重建复用：
    #     designated => identifier "com.vibekey.f3studio"
    # 说明：这条 DR 比 cdhash 宽松（同 identifier 的任何构建都视为同一主体），
    # 对本地开发/自用足够；对外分发仍应使用 Developer ID + 公证。
    BUNDLE_ID="$(plutil -extract CFBundleIdentifier raw "$APP/Contents/Info.plist")"
    # 第一遍 --deep：给 Frameworks / PlugIns / 原生 worker 等嵌套组件各自签名
    codesign --force --deep --sign - "$APP"
    # 第二遍只签主 bundle：覆写主可执行文件的 identifier 与 DR，
    # 且**不加 --deep**，避免把嵌套组件的 identifier 也一起改掉。
    codesign --force --sign - \
        --identifier "$BUNDLE_ID" \
        -r="designated => identifier \"$BUNDLE_ID\"" \
        "$APP"
else
    codesign --force --deep --options runtime --timestamp \
        --sign "$CODESIGN_IDENTITY" "$APP"
fi
codesign --verify --deep --strict --verbose=2 "$APP"
echo "    designated requirement:"
codesign -d -r- "$APP" 2>&1 | tail -1 | sed 's/^/      /'

# ---------------------------------------------------------------------------
# DMG（可拖拽安装）
# ---------------------------------------------------------------------------
if [[ "${MAKE_DMG:-1}" == "1" ]]; then
    echo
    echo "==> 制作 DMG"
    CODESIGN_IDENTITY="$CODESIGN_IDENTITY" ./build_dmg_macos.sh "$APP"
fi

# ---------------------------------------------------------------------------
# 结果
# ---------------------------------------------------------------------------
echo
echo "==> 产物: $(pwd)/$APP"
echo "    bundle id : $(plutil -extract CFBundleIdentifier raw "$APP/Contents/Info.plist")"
echo "    version   : $(plutil -extract CFBundleShortVersionString raw "$APP/Contents/Info.plist")"
echo "    min macOS : $(plutil -extract LSMinimumSystemVersion raw "$APP/Contents/Info.plist")"
echo "    arch      : $(file "$APP/Contents/MacOS/appVibeKeyF3Studio" | sed 's/.*: //')"
for arch in arm64 x86_64; do
    if lipo -info "$APP/Contents/MacOS/appVibeKeyF3Studio" 2>/dev/null | grep -qw "$arch"; then
        echo "    minos/$arch: $(vtool -show-build -arch "$arch" "$APP/Contents/MacOS/appVibeKeyF3Studio" 2>/dev/null | awk '/minos/{print $2; exit}')"
    fi
done
echo "    大小      : $(du -sh "$APP" | cut -f1)"
if spctl --assess --type execute "$APP" >/dev/null 2>&1; then
    echo "    Gatekeeper: accepted"
else
    echo "    Gatekeeper: 未通过（ad-hoc 签名正常；对外分发需 Developer ID + notarization）"
fi
echo
echo "运行: open \"$APP\""
