# build_all.ps1 — VibeKey-F3 Studio 一体化打包脚本
#
#   用法：
#       deploy\build.bat                                                  # 双击打包（推荐：增量构建后打包）
#       deploy\build.bat rebuild                                          # 双击 + 清空 build\release 后重编
#       deploy\build.bat package                                          # 只打包（校验现有 exe）
#       pwsh -ExecutionPolicy Bypass -File deploy\build_all.ps1 [-Rebuild|-PackageOnly] [-KeepStaging] [-QtPrefix <dir>]
#
#   流程（单次构建 → 单次 staging → 单次 NSIS，不再有独立“绿色版”步骤）：
#     [1] 构建 Release：统一输出到 build\release（无 build_green 回退目录）
#           -Rebuild       : 删除 build\release 后全新配置 + 编译
#           默认/AutoRebuild: 直接执行一次 CMake 增量构建（源码/资源/CMakeLists.txt 变更由 CMake 识别）
#           -PackageOnly   : 跳过构建；仍校验 exe 存在且嵌入了 AppVersion.h 的版本号
#     [2] 组装一次性 staging 目录 deploy\.staging\
#           "VibeKey-F3 Studio.exe" + vibekey_worker.exe + windeployqt(Qt 库/插件含 SQLite) + VC++ CRT
#           Qt 前缀由 Resolve-QtPrefix 解析一次（编译/部署/兜底复制共用同一个 Qt）
#     [3] makensis 读取 deploy\.staging 生成 deploy\VibeKey-F3_Studio_Setup_v<版本>.exe
#     收尾：finally 清理 staging（-KeepStaging 时保留用于排查/便携运行）
#
#   日志：deploy\build_all_<时间戳>.log（-Rebuild 时前缀 rebuild_all_）

param(
    # 清空 build\release 后重新配置 + 完整编译
    [switch]$Rebuild,
    # 兼容旧入口：默认（不带 -Rebuild/-PackageOnly）就是增量构建后打包
    [switch]$AutoRebuild,
    # 跳过构建直接打包；仍校验 exe 存在且内嵌版本号与 AppVersion.h 一致
    [switch]$PackageOnly,
    # 打包成功后保留 deploy\.staging（排查问题 / 临时作为便携目录运行）
    [switch]$KeepStaging,
    # 显式指定官方 Qt 根目录（默认按 QT_PREFIX 环境变量或已知路径探测）
    [string]$QtPrefix = ""
)

$ErrorActionPreference = 'Stop'
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Definition   # ...\deploy
$root = Split-Path -Parent $scriptDir                               # 项目根
Push-Location $root
$logPrefix = if ($Rebuild) { "rebuild_all_" } else { "build_all_" }
$log = Join-Path $root ("deploy\" + $logPrefix + (Get-Date -Format yyyyMMdd_HHmmss) + ".log")
function Log($m) { Add-Content -Path $log -Value $m; Write-Output $m }
# 只写文件、不写控制台, 且**不产生任何返回值**。
# 给"返回值有语义"的函数用: 里面调Log 会把日志行写进返回管道，
# 让调用方把"日志"误当成"不通过的原因"。实测踩过这个坑(重编成功却被判失败)。
function Log-NoEcho($m) { Add-Content -Path $log -Value $m }

$stagingRel = "deploy\.staging"
$outDir  = Join-Path $root $stagingRel
$exeName = "appVibeKeyF3Studio.exe"
$renamed = Join-Path $outDir "VibeKey-F3 Studio.exe"

# ============================================================================
#  探测 helper（原先散落在两个脚本里，现合并为一份）
# ============================================================================
function Resolve-QtPrefix([string]$explicit) {
    $valid = {
        param($p)
        if ($p -and (Test-Path (Join-Path $p "bin\windeployqt.exe"))) { return $p }
        return ""
    }
    if ($explicit) {
        $p = & $valid $explicit
        if (-not $p) { throw "指定的 Qt 前缀无效（缺少 bin\windeployqt.exe）: $explicit" }
        return (Resolve-Path $p).Path
    }
    if ($env:QT_PREFIX) {
        $p = & $valid $env:QT_PREFIX
        if ($p) { return (Resolve-Path $p).Path }
    }
    $known = "D:\Qt\6.11.1\msvc2022_64"
    $p = & $valid $known
    if ($p) { return $p }
    $roots = @("D:\Qt", "C:\Qt", "${env:ProgramFiles}\Qt", "${env:ProgramFiles(x86)}\Qt")
    $found = @()
    foreach ($r in $roots) {
        if (-not (Test-Path $r)) { continue }
        $found += Get-ChildItem -Path $r -Recurse -Filter "windeployqt.exe" -ErrorAction SilentlyContinue
    }
    # Windows 构建只用 MSVC 套件；优先 msvc*_64 并按路径取较新版本
    $pick = $found | Where-Object { $_.FullName -match '\\msvc[^\\]*_64\\bin\\windeployqt\.exe$' } |
            Sort-Object FullName -Descending | Select-Object -First 1
    if (-not $pick) { $pick = $found | Sort-Object FullName -Descending | Select-Object -First 1 }
    if ($pick) { return (Split-Path (Split-Path $pick.FullName -Parent) -Parent) }
    return ""
}

# MSVC：优先已知路径（本机），否则用 vswhere 动态找
function Resolve-VcVars {
    $known = "D:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat"
    if (Test-Path $known) { return $known }
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) { return "" }
    $p = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
    if ($p) { return (Join-Path $p "VC\Auxiliary\Build\vcvarsall.bat") }
    return ""
}

function Resolve-CMake {
    $known = "D:\Qt\Tools\CMake_64\bin\cmake.exe"
    if (Test-Path $known) { return $known }
    $c = Get-Command cmake -ErrorAction SilentlyContinue
    if ($c) { return $c.Source }
    return ""
}

# Windows SDK bin（vcvarsall 因 SDK 在非标准位置不会挂其 PATH，需手动补 rc.exe/mt.exe）
function Resolve-SdkBin {
    $sdkRoot = "D:\Windows Kits\10\bin"
    if (Test-Path $sdkRoot) {
        $c = Get-ChildItem -Path $sdkRoot -Directory -Filter "10.*" -ErrorAction SilentlyContinue |
            Sort-Object Name -Descending | Select-Object -First 1
        if ($c) {
            $p = Join-Path $c.FullName "x64"
            if (Test-Path $p) { return $p }
        }
    }
    $fallback = "D:\Windows Kits\10\bin\10.0.22621.0\x64"
    if (Test-Path $fallback) { return $fallback }
    return ""
}

# Windows SDK 的库目录（um/ucrt）。
# vcvarsall 只认标准安装位置，SDK 在 D 盘时不会挂 LIB —— 链接阶段就会报
# `LNK1181: 无法打开输入文件 user32.lib`（实测）。
function Resolve-SdkLib([string]$sdkBin) {
    if (-not $sdkBin) { return "" }
    # sdkBin 形如 D://Windows Kits\10\bin\10.0.22621.0\x64
    $ver = Split-Path $sdkBin -Parent | Split-Path -Leaf      # 10.0.22621.0
    # sdkBin = <root>\bin\<ver>\x64 ⇒ 连上三层才到 <root>（D://Windows Kits\10）
    $root = Split-Path (Split-Path (Split-Path $sdkBin -Parent) -Parent) -Parent
    $um   = Join-Path $root "Lib\$ver\um\x64"
    $ucrt = Join-Path $root "Lib\$ver\ucrt\x64"
    if ((Test-Path $um) -and (Test-Path $ucrt)) { return "$um;$ucrt" }
    return ""
}

# Windows SDK 的 include 目录（ucrt/shared/um）。
# 与 Lib 同理：SDK 不在标准位置时 vcvarsall 不会挂 INCLUDE，
# 编译阶段就会报 C1083 找不到 stddef.h。
function Resolve-SdkInc([string]$sdkBin) {
    if (-not $sdkBin) { return "" }
    $ver  = Split-Path $sdkBin -Parent | Split-Path -Leaf
    $root = Split-Path (Split-Path (Split-Path $sdkBin -Parent) -Parent) -Parent
    $inc  = Join-Path $root "Include\$ver"
    $ucrt = Join-Path $inc "ucrt"
    if (Test-Path $ucrt) { return "$ucrt;$inc\shared;$inc\um" }
    return ""
}

# 在 cmd 里跑：加载 vcvars -> 补 SDK -> 执行命令
# 用 cmd /v:on 延迟展开 !PATH!（执行期才展开，含 vcvarsall 加上的 nmake/cl.exe）。
# 关键修复：原先的 `set Path=%PATH%` 会在 cmd 解析整行时就展开，把 vcvarsall
# 刚加上的 nmake/cl.exe 抹掉，导致 cmake 探测 `nmake -?` 失败。
function Invoke-WithMSVC([string]$vcvars, [string]$sdkBin, [string]$cmdTail) {
    $sdkLib = Resolve-SdkLib $sdkBin
    # ★ 11-25 显式指定资源编译器路径。
    # 现象：CMake 报 `Could not find compiler set in environment variable RC: 0.`
    # 原因：本机环境里 RC 被别的东西污染成 "0"（VS/SDK 都装在非标准盘符，
    #       vcvarsall 没有把它改回来），而 CMake 用 RC 环境变量定位 rc.exe。
    # 处理：不管环境里是什么，都在调用 cmake 之前把它钉成 SDK 里的真实路径；
    #       找不到时退回 "rc.exe"（依赖下面补的 PATH）。
    $rcExe = if ($sdkBin -and (Test-Path (Join-Path $sdkBin "rc.exe"))) {
        (Join-Path $sdkBin "rc.exe")
    } else { "rc.exe" }
    # LIB 必须**显式拼全**，不能只追加。
    # 实测：本机 vcvarsall 没把 LIB 配好 —— 先是缺 SDK 的 user32.lib，
    # 补了 SDK 又缺 MSVC 自己的 msvcprt.lib。干脆两段都自己写：
    #   ① MSVC 运行时库（VCToolsInstallDir 由 vcvarsall 提供）
    #   ② Windows SDK 的 um / ucrt
    $libPrefix = if ($sdkLib) { $sdkLib + ";" } else { "" }
    $sdkInc    = Resolve-SdkInc $sdkBin
    $incPrefix = if ($sdkInc) { $sdkInc + ";" } else { "" }
    cmd /v:on /c "call `"$vcvars`" x64 && set RC=$rcExe && set PATH=$sdkBin;!PATH! && set LIB=!VCToolsInstallDir!lib\x64;$libPrefix!LIB! && set INCLUDE=!VCToolsInstallDir!include;$incPrefix!INCLUDE! && $cmdTail"
}

$step = 1
$failed = $false
try {
    # ===================== [1] 确保 Release exe =====================
    Log "=== [1/3] build/verify Release exe ==="
    $vcvars   = Resolve-VcVars
    $cmake    = Resolve-CMake
    $sdkBin   = Resolve-SdkBin
    Log "    vcvars=$vcvars"
    Log "    cmake=$cmake  sdkBin=$sdkBin"

    $qtRoot = Resolve-QtPrefix $QtPrefix
    if (-not $qtRoot) { throw "Qt (windeployqt.exe) not found. Pass -QtPrefix <Qt dir> or set QT_PREFIX." }
    $qtRootFwd = $qtRoot -replace '\\', '/'
    $windeploy = Join-Path $qtRoot "bin\windeployqt.exe"
    Log "    Qt prefix=$qtRoot"

    $relDir  = Join-Path $root "build\release"
    $ExePath = Join-Path $relDir $exeName

    if (-not $PackageOnly) {
        if ($Rebuild -and (Test-Path $relDir)) {
            Log "    -Rebuild: wiping $relDir"
            Remove-Item -LiteralPath $relDir -Recurse -Force
        }
        if (-not $vcvars) { throw "MSVC (vcvarsall.bat) not found. Build the Release first or fix VS install." }
        if (-not $cmake)  { throw "cmake not found. Install CMake or put it on PATH." }

        # CMakeCache 自愈：缓存缺失或记录的是别的构建目录时，清掉重新配置
        $cache = Join-Path $relDir "CMakeCache.txt"
        $needConfigure = $true
        if (Test-Path $cache) {
            $cf = Select-String -Path $cache -Pattern '^CMAKE_CACHEFILE_DIR:INTERNAL=(.*)$'
            if ($cf) {
                $cacheFileDir = ($cf.Matches[0].Groups[1].Value -replace '/', '\').TrimEnd('\')
                if ($cacheFileDir -eq $relDir.TrimEnd('\')) {
                    $needConfigure = $false
                } else {
                    Log "    build tree was created at $cacheFileDir (moved); wiping build/release"
                    Remove-Item -LiteralPath $relDir -Recurse -Force -ErrorAction SilentlyContinue
                }
            }
        }
        if ($needConfigure) {
            Log "    configure build/release (Release + Qt $qtRoot)"
            Invoke-WithMSVC $vcvars $sdkBin "cmake -S `"$root`" -B `"$relDir`" -G `"NMake Makefiles`" -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=`"$qtRootFwd`"" *>> $log
            if ($LASTEXITCODE -ne 0) { throw "cmake configure failed (rc=$LASTEXITCODE)" }
        }
        Log "    compiling (incremental)..."
        Invoke-WithMSVC $vcvars $sdkBin "cmake --build `"$relDir`"" *>> $log
        if ($LASTEXITCODE -ne 0) { throw "cmake build failed (rc=$LASTEXITCODE)" }
    } else {
        Log "    -PackageOnly: skipping build (still verifying exe/version)"
    }

    if (-not (Test-Path $ExePath)) {
        $foundExe = Get-ChildItem -Path $relDir -Recurse -Filter $exeName -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($foundExe) { $ExePath = $foundExe.FullName }
    }
    if (-not (Test-Path $ExePath)) {
        throw "Release exe not found: $ExePath (run without -PackageOnly first)"
    }

    # 目标版本：从 AppVersion.h 单源读取（与 makensis /DVERSION 同源）
    $verM = Select-String -Path (Join-Path $root "src\AppVersion.h") `
                       -Pattern '#define VIBEKEY_STUDIO_VERSION "([^"]+)"'
    if (-not $verM -or -not $verM.Matches[0].Groups[1]) {
        throw "AppVersion.h 里找不到 VIBEKEY_STUDIO_VERSION"
    }
    $ver = $verM.Matches[0].Groups[1].Value

    # 内容校验：exe 必须内嵌当前 AppVersion.h 的版本号，防止旧 exe 被打成新版本号
    $bytes = [System.IO.File]::ReadAllBytes($ExePath)
    $needle = [System.Text.Encoding]::ASCII.GetBytes($ver)
    $foundVer = $false
    for ($i = 0; $i -le ($bytes.Length - $needle.Length); $i++) {
        $hit = $true
        for ($j = 0; $j -lt $needle.Length; $j++) {
            if ($bytes[$i + $j] -ne $needle[$j]) { $hit = $false; break }
        }
        if ($hit) { $foundVer = $true; break }
    }
    if (-not $foundVer) {
        throw "exe does not contain version string '$ver' (from AppVersion.h): $ExePath (rebuild Release first)"
    }
    Log "    exe: $ExePath"
    Log "    target version: $ver (verified embedded in exe)"
    # ===================== [2] 组装暂存目录 =====================
    $step = 2
    Log "=== [2/3] assemble staging dir (single deployment pass) ==="

    Log "  Using Qt: $qtRoot"
    Log "      windeployqt: $windeploy"

    # staging 必须是全新空目录：删除失败就中断，避免旧 staging 残留被一起打进安装包
    if (Test-Path $outDir) {
        try { Remove-Item -LiteralPath $outDir -Recurse -Force -ErrorAction Stop }
        catch { throw "cannot remove old staging dir ${outDir}: $_" }
    }
    New-Item -ItemType Directory -Path $outDir -Force | Out-Null

    Log "  Copying exe/helper and deploying Qt libraries (windeployqt)..."
    # 直接复制成最终显示名，省掉后面的 Rename/Move 及其占用重试逻辑
    Copy-Item $ExePath -Destination $renamed
    Log "      Copied VibeKey-F3 Studio.exe"
    # 原生 worker 帮手（net/ota/config/status），必须与主程序同目录
    $helperPath = Join-Path (Split-Path -Parent $ExePath) "vibekey_worker.exe"
    if (-not (Test-Path $helperPath)) {
        throw "vibekey_worker.exe not found next to main exe: $helperPath (rebuild Release first)"
    }
    Copy-Item $helperPath -Destination $outDir
    Log "      Copied vibekey_worker.exe"

    # 跑 windeployqt 并抓住它的 stderr。
    # 为什么要抓：windeployqt 有两种完全不同的失败模式，**报错文本几乎一样**
    # （都是"qwindows.dll 没出来"），但处置方式相反：
    #   (a) "Unable to query qtpaths"  → windeployqt 连自己的伴生工具都启动不了。
    #       它内部用 QProcess 拉 qtpaths.exe，QProcess 必须建匿名管道；若这一步
    #       拿到 ERROR_NO_SYSTEM_RESOURCES(1450)，报的就是
    #       "QProcess: CreateFile failed. (所有的管道范例都在使用中。)"。
    #       这是**环境问题**（系统句柄/非分页池耗尽、被安全软件拦截），
    #       跟 Qt 安装、跟本项目代码都无关 —— 重启或关掉一批程序 often 就好了。
    #   (b) qtpaths 查询成功、但插件没部署 → windeployqt 静默跳过，
    #       重跑一次通常能补上（下面就是这么做的）。
    # 不区分就只会抛一句"deployment is broken"，把环境问题误导成安装包问题。
    function Invoke-Windeploy {
        $prev = $ErrorActionPreference
        $ErrorActionPreference = "Continue"   # 原生 stderr 在 EAP=Stop 下会变成终止性错误
        # 12-19 精简部署：去掉未用样式/语言包/调试插件/软件渲染回退等，降低安装包体积（实测 -70MB+）
        # --no-compiler-runtime：CRT 由下面显式复制，不依赖 windeployqt
        $cap = & $windeploy --release --qmldir (Join-Path $root "qml") `
            --no-opengl-sw --no-system-d3d-compiler --no-system-dxc-compiler `
            --no-translations --skip-plugin-types qmltooling,generic `
            --no-compiler-runtime `
            $outDir 2>&1
        $code = $LASTEXITCODE
        $ErrorActionPreference = $prev
        return [pscustomobject]@{ Exit = $code; Text = (($cap | Out-String)) }
    }

    $wdq = Invoke-Windeploy
    if ($wdq.Exit -ne 0) {
        Log "      (windeployqt exit=$($wdq.Exit) - verifying below)"
    }
    # ------------------------------------------------------------------
    # ★ 带退避的重试(2026-10-07 加)
    # 背景: windeployqt 启动 qtpaths 子进程时会用匿名管道捕获输出, 偶发被系统
    #   以 ERROR_NO_SYSTEM_RESOURCES(1450, "所有的管道范例都在使用中") 拒绝。
    #   实测同一台机器上 qtpaths.exe 单独跑正常 => Qt 安装是好的, 纯粹是宿主
    #   瞬时资源紧张(句柄/非分页池被别的进程占满, 常由杀软扫描/大量程序引起)。
    #   这类抖动重跑一次通常就好, 所以在"大声失败"之前先退避重试若干次,
    #   免得用户点一次构建就因为瞬时抖动白等几分钟。
    #   注意: 只对"管道/QProcess 类"错误重试, 真正的配置错误仍会立刻失败。
    # ------------------------------------------------------------------
    $wdTries = 0
    $wdMax   = 4
    while ($wdq.Exit -ne 0 -and
           ($wdq.Text -match "qtpaths|QProcess|CreateFile") -and
           $wdTries -lt $wdMax) {
        $wdTries++
        $waitSec = 3 * $wdTries
        Log ("      windeployqt hit a transient pipe/QProcess error; retry {0}/{1} in {2}s ..." -f $wdTries, $wdMax, $waitSec)
        Start-Sleep -Seconds $waitSec
        $wdq = Invoke-Windeploy
        if ($wdq.Exit -eq 0) { Log "      [ok] windeployqt succeeded on retry $wdTries" }
    }
    if ($wdTries -gt 0) { Log "      (windeployqt final exit=$($wdq.Exit) after $wdTries retries)" }

    # 关键校验：没有 platforms\qwindows.dll，应用会以
    # "This application failed to start because no Qt platform plugin could be
    # initialized" 启动即崩。windeployqt 在某些环境会静默跳过插件部署，
    # 所以这里大声失败，而不是发一个装完跑不起来的包。
    $qwindows = Join-Path $outDir "platforms\qwindows.dll"
    if (-not (Test-Path $qwindows)) {
        # windeployqt 自己没把 qtpaths 拉起来 —— 重试没有意义，先把归因分清。
        # 实测（不要靠猜）：直接跑一次 qtpaths。它能跑 => Qt 安装是好的，
        # 那失败就在 windeployqt 内部的 QProcess 建管道这一步 => 环境问题。
        # 它跑不了 => 才是 Qt 安装真的坏了。
        if ($wdq.Text -match "qtpaths") {
            Log "---- windeployqt stderr ----"
            foreach ($l in ($wdq.Text -split "`r?`n")) { if ($l.Trim()) { Log "  | $l" } }
            $qtpathsExe = Join-Path (Split-Path $windeploy) "qtpaths.exe"
            $probe = ""
            $probeOk = $false
            $prev2 = $ErrorActionPreference
            $ErrorActionPreference = "Continue"
            try {
                if (Test-Path $qtpathsExe) {
                    $r = & $qtpathsExe --qt-version 2>&1
                    $probe = (($r | Out-String)).Trim()
                    $probeOk = ($LASTEXITCODE -eq 0 -and $probe -match "^\d+\.\d+")
                } else { $probe = "qtpaths.exe not found next to windeployqt" }
            } catch { $probe = "threw: $_" }
            $ErrorActionPreference = $prev2
            Log "      self-test: qtpaths.exe --qt-version -> '$probe' (ok=$probeOk)"
            if ($probeOk) {
                throw ("windeployqt failed to start its own helper even though qtpaths.exe runs fine on its own" +
                       " ('$probe'). So the Qt install is GOOD and the fault is inside windeployqt's QProcess," +
                       " which needs an anonymous pipe to capture the child's output - that CreateFile is being" +
                       " refused with ERROR_NO_SYSTEM_RESOURCES (1450, '所有的管道范例都在使用中')." +
                       " This is a HOST/environment problem (system handle / nonpaged-pool exhaustion, or endpoint" +
                       " security blocking child-process creation) - NOT a broken Qt install, NOT this project." +
                       " Retry later, or reboot / close many apps first. No installer was produced.")
            }
            throw ("windeployqt cannot query its Qt installation, and qtpaths.exe itself is not usable either" +
                   " ('$probe'). The Qt install at $(Split-Path $windeploy) looks incomplete or damaged" +
                   " - run 'windeployqt --version' in a plain cmd window to see the underlying error.")
        }
        # qtpaths 查询成功、只是插件没部署出来 -> 重跑一次通常能补上
        Log "      (qwindows.dll missing after first pass - retrying windeployqt)..."
        $wdq2 = Invoke-Windeploy
        if (-not (Test-Path $qwindows)) {
            Log "---- windeployqt stderr (retry) ----"
            foreach ($l in ($wdq2.Text -split "`r?`n")) { if ($l.Trim()) { Log "  | $l" } }
            throw "platforms\qwindows.dll still missing after windeployqt. Deployment is broken; aborting."
        }
    }
    Log "      Qt platform plugin present: platforms\qwindows.dll"

    # 12-19 安装包体积精简：windeployqt 会全量部署多套 Quick Controls 样式、翻译、
    # QML 调试插件、软件 OpenGL/DXC 回退等，本应用实际只用到 Basic + Fusion 样式、
    # 中文界面无翻译器、渲染走 D3D11，实测这些文件均未加载。这里做确定性清理，
    # 保留启动/对话框/网络/TLS/SQLite 所需目录，实测 staging 从 ~135MB 降到 ~62MB。
    $pruneFiles = @(
        "dxcompiler.dll","dxil.dll","opengl32sw.dll","D3Dcompiler_47.dll",
        "Qt6QuickControls2Imagine.dll","Qt6QuickControls2ImagineStyleImpl.dll",
        "Qt6QuickControls2FluentWinUI3StyleImpl.dll","Qt6QuickControls2WindowsStyleImpl.dll",
        "Qt6QuickControls2Material.dll","Qt6QuickControls2MaterialStyleImpl.dll",
        "Qt6QuickControls2Universal.dll","Qt6QuickControls2UniversalStyleImpl.dll"
    )
    $pruneDirs = @(
        "translations","qmltooling","generic",
        "qml\QtQuick\Controls\FluentWinUI3","qml\QtQuick\Controls\Windows",
        "qml\QtQuick\Controls\Material","qml\QtQuick\Controls\Universal",
        "qml\QtQuick\Controls\Imagine","qml\QtQuick\NativeStyle"
    )
    $prunedCount = 0
    $prunedBytes = [int64]0
    foreach ($rel in $pruneFiles) {
        $p = Join-Path $outDir $rel
        if (Test-Path -LiteralPath $p -PathType Leaf) {
            $prunedBytes += (Get-Item -LiteralPath $p).Length
            Remove-Item -LiteralPath $p -Force
            $prunedCount++
        }
    }
    foreach ($rel in $pruneDirs) {
        $p = Join-Path $outDir $rel
        if (Test-Path -LiteralPath $p -PathType Container) {
            $prunedBytes += (Get-ChildItem -LiteralPath $p -Recurse -File | Measure-Object Length -Sum).Sum
            Remove-Item -LiteralPath $p -Recurse -Force
            $prunedCount++
        }
    }
    $sqlDir = Join-Path $outDir "sqldrivers"
    if (Test-Path -LiteralPath $sqlDir) {
        foreach ($f in (Get-ChildItem -LiteralPath $sqlDir -File | Where-Object { $_.Name -ne "qsqlite.dll" })) {
            $prunedBytes += $f.Length
            Remove-Item -LiteralPath $f.FullName -Force
            $prunedCount++
        }
    }
    if ($prunedCount -gt 0) {
        Log ("      Pruned unused Qt styles/translations/debug/render fallbacks: {0} items, ~{1:N1} MB" -f $prunedCount, ($prunedBytes/1MB))
    }

    # 12-19: WorkBuddyStatusReader 走 QtSql(QSQLITE)。windeployqt 正常会带上
    # Qt6Sql.dll + sqldrivers\qsqlite.dll；这里兜底补齐，缺了会导致状态页恒 idle。
    $qsqlite = Join-Path $outDir "sqldrivers\qsqlite.dll"
    if (-not (Test-Path $qsqlite)) {
        $srcSqlite = Join-Path $qtRoot "plugins\sqldrivers\qsqlite.dll"
        if (Test-Path $srcSqlite) {
            New-Item -ItemType Directory -Path (Join-Path $outDir "sqldrivers") -Force | Out-Null
            Copy-Item $srcSqlite -Destination $qsqlite
            Log "      Copied sqldrivers\qsqlite.dll from Qt install"
        } else {
            throw "sqldrivers\qsqlite.dll missing and not found under $qtRoot\plugins\sqldrivers"
        }
    }
    if (-not (Test-Path (Join-Path $outDir "Qt6Sql.dll"))) {
        $srcSqlDll = Join-Path $qtRoot "bin\Qt6Sql.dll"
        if (Test-Path $srcSqlDll) { Copy-Item $srcSqlDll -Destination (Join-Path $outDir "Qt6Sql.dll") }
        else { throw "Qt6Sql.dll missing in staging dir" }
    }
    Log "      Qt SQLite driver present: sqldrivers\qsqlite.dll"

    # 12-19（去 Python Phase 3）：全部 worker 已原生化（vibekey_worker.exe：workbuddy/net/ota/
    # config/ble-led/ble-config），安装包不再捆绑 Python 运行时、pip 包或 workers/*.py。
    # 旧 Python 脚本仅保留在源码仓库，供开发机用 VIBEKEY_LEGACY_PY_WORKERS=1 回退调试。

    Log "  Bundling VC++ 2022 x64 runtime (so it runs on a clean PC without VS2022)..."
    # windeployqt 的 --compiler-runtime 在某些环境不可靠（实测静默什么都没做），
    # 所以直接从 MSVC redist 显式拷 CRT DLL。
    # 这些是 Qt6*.dll 与 vibekey_worker.exe 的硬依赖；缺了应用会以
    # 'no Qt platform plugin could be initialized' 启动即崩。
    $vcCrt = ""
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
        if ($vsPath) {
            $c = Get-ChildItem -Path (Join-Path $vsPath "VC\Redist\MSVC") -Recurse -Filter "vcruntime140.dll" -ErrorAction SilentlyContinue |
                Where-Object { $_.FullName -match '\\x64\\Microsoft\.VC143\.CRT\\' }
            if ($c) { $vcCrt = $c[0].DirectoryName }
        }
    }
    if ($vcCrt -and (Test-Path (Join-Path $vcCrt "vcruntime140.dll"))) {
        foreach ($dll in @("concrt140.dll","msvcp140.dll","msvcp140_1.dll","msvcp140_2.dll","msvcp140_atomic_wait.dll","msvcp140_codecvt_ids.dll","vccorlib140.dll","vcruntime140.dll","vcruntime140_1.dll","vcruntime140_threads.dll")) {
            $srcDll = Join-Path $vcCrt $dll
            if (Test-Path $srcDll) { Copy-Item $srcDll -Destination $outDir }
        }
        Log "      Copied VC++ 2022 x64 CRT DLLs (portable on clean PCs)."
    } else {
        Write-Warning "VC++ 2022 x64 CRT not found via vswhere; the build may fail to start on PCs without the VS2022 runtime."
        $vcrCands = @((Join-Path $root "vc_redist.x64.exe"), (Join-Path $root "deploy\vc_redist.x64.exe"), "D:\vc_redist.x64.exe")
        $vcr = $vcrCands | Where-Object { Test-Path $_ } | Select-Object -First 1
        if ($vcr) { Copy-Item $vcr -Destination $outDir; Log "      (also copied vc_redist.x64.exe for manual install)" }
    }
    Log "      Staging ready: $outDir"

    # ===================== [3] makensis 打包 =====================
    $step = 3
    Log "=== [3/3] build NSIS installer (version from src\AppVersion.h) ==="
    # 杀残留 makensis（用原生 cmdlet，避免 taskkill 找不到进程时 stderr+非零退出码
    # 在 EAP=Stop 下被转成终止错误）
    Get-Process -Name makensis -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    # 版本号沿用第 1 步② 已从 AppVersion.h 读出的 $ver(单源, 勿在此重复读一次)
    if (-not $ver) { throw "内部错误: \$ver 未在步骤[1] 赋值" }
    $out = Join-Path $root "deploy\VibeKey-F3_Studio_Setup_v$ver.exe"
    # installer.nsi 放在 deploy\ （与本脚本同目录）。
    #
    # ⚠️⚠️ makensis 的路径基准 —— 实测定论（10-03；三轮实测才搞清，勿再改）：
    #    makensis **默认会把 CWD 切换到脚本自身所在目录**，然后按它解析
    #    File / !system 的相对路径。对照实测（脚本在 deploy\，数据在 根\data）：
    #      不带 /NOCD，CWD=根，File "data\payload.txt"     -> no files found（按 deploy\ 找）
    #      带   /NOCD，CWD=根，File "data\payload.txt"     -> 成功（按 CWD=根 找）
    #      带   /NOCD，CWD=别处                            -> no files found
    #    ⇒ 想要"相对项目根"的路径，必须**同时**满足两点：
    #       ① 传 /NOCD（否则 makensis 强制切到脚本目录）
    #       ② 让 makensis 的 CWD == 项目根
    #
    # ⚠️ ② 不能靠 cd / Push-Location：那只改 PowerShell 自身位置，
    #    子进程继承的是 [Environment]::CurrentDirectory（= 脚本启动时的 CWD）。
    #    实测 Push-Location 到项目根后，[Environment]::CurrentDirectory 仍是
    #    A:\VibeKey-F3\Firmware ⇒ 从 Firmware 目录调用本脚本必然失败。
    #    正解是 Start-Process -WorkingDirectory（唯一可靠手段）。
    $nsi = Join-Path $root "deploy\installer.nsi"
    if (-not (Test-Path $nsi)) { throw "installer.nsi not found: $nsi" }
    # 打包前先自检暂存目录，否则报错会指向 NSIS 而不是真正原因
    if (-not (Test-Path (Join-Path $outDir "platforms\qwindows.dll"))) {
        throw "staging dir is incomplete (no platforms\qwindows.dll): $outDir"
    }
    $prevEAP = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    $mk = Get-Command makensis.exe -ErrorAction SilentlyContinue
    $mkExe = if ($mk) { $mk.Source } else { "D:\NSIS\Bin\makensis.exe" }
    if (-not (Test-Path $mkExe)) {
        $ErrorActionPreference = $prevEAP
        throw "makensis.exe not found (looked on PATH and at D:\NSIS\Bin\makensis.exe)"
    }
    # 必须用 Start-Process -WorkingDirectory，**不能**用 call operator 加 -WorkingDirectory
    # （后者是 makensis 自己的参数，PowerShell 不会拦；实测它也能过，但那是碰巧 ——
    #  一旦 NSIS 将来解析到同名参数就会静默失效）。
    # 也不能靠 `cd`/Push-Location：那只改 PowerShell 自己的位置，子进程继承的是
    # [Environment]::CurrentDirectory（= 脚本启动时的 CWD），改不了。
    # /NOCD 必带：否则 makensis 强制把 CWD 切到 installer.nsi 所在目录(deploy\)，
    # ${SRC}="deploy\..." 就会变成 deploy\deploy\... -> "no files found"。
    # 配 /NOCD + -WorkingDirectory $root 才是"相对项目根解析"。
    $mkLog = Join-Path $scriptDir "makensis_build.log"
    $mkArgs = @("/NOCD", "/DVERSION=$ver", "/DOUTFILE=$out", "/DSRC=$stagingRel")
    if (Test-Path (Join-Path $outDir "vc_redist.x64.exe")) { $mkArgs += "/DHAS_VCREDIST=1" }
    $mkArgs += $nsi
    $mkProc = Start-Process -FilePath $mkExe -ArgumentList $mkArgs `
                           -WorkingDirectory $root -NoNewWindow -Wait -PassThru `
                           -RedirectStandardOutput $mkLog `
                           -RedirectStandardError  "$mkLog.err"
    $mkExit = $mkProc.ExitCode
    $ErrorActionPreference = $prevEAP
    # makensis 输出重定向到了独立文件，拼进主日志便于 build.bat 的 tail 展示
    foreach ($f in @($mkLog, "$mkLog.err")) {
        if (Test-Path $f) {
            $body = Get-Content -LiteralPath $f -Raw -ErrorAction SilentlyContinue
            if ($body) { Add-Content -Path $log -Value $body }
            Remove-Item -LiteralPath $f -Force -ErrorAction SilentlyContinue
        }
    }
    if ($mkExit -ne 0) { throw "makensis failed (rc=$mkExit) - see $log" }


    if (-not (Test-Path $out)) { throw "installer not created: $out" }

    Log "=== ALL DONE: $out ($([math]::Round((Get-Item $out).Length/1MB,1)) MB) ==="
} catch {
    $failed = $true
    Log "=== FAILED at step ${step} : $_ ==="
} finally {
    if (Test-Path $outDir) {
        if ($KeepStaging) {
            Log "      kept staging dir: $outDir"
        } else {
            try {
                Remove-Item -LiteralPath $outDir -Recurse -Force -ErrorAction Stop
                Log "      cleaned staging dir (only Setup exe kept)"
            } catch {
                Log "      (warn: could not remove staging dir, left in place: $_)"
            }
        }
    }
}
if ($failed) { exit 1 }
exit 0
