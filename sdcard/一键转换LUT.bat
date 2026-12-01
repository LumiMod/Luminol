@echo off
chcp 65001 >nul
setlocal enabledelayedexpansion
title Luminol LUT 一键转换

rem 盘符自适应：脚本放在哪个盘的根目录，就用哪个盘的 \LUT
set "ROOT=%~d0\LUT"
set "SRC=%ROOT%\Folder"
set "PY="

echo ============================================================
echo   Luminol LUT 一键转换
echo   当前盘符 : %~d0
echo   工作目录 : %ROOT%
echo   源目录   : %SRC%
echo   提示     : 照片格调请在相机内用悬浮条 SET 选择，本脚本不写格调
echo ============================================================
echo.

echo [步骤 1/4] 检查环境（目录 / Python / 转换脚本）
if not exist "%ROOT%" (
    echo [失败] 未找到目录 %ROOT%
    goto :fail
)
if not exist "%SRC%" (
    echo [失败] 未找到源目录 %SRC%（请把 .cube/.vlt 放进 Folder）
    goto :fail
)
if not exist "%ROOT%\bake_s5l.py" (
    echo [失败] 未找到 %ROOT%\bake_s5l.py
    goto :fail
)
rem Folder 为空（没有 .cube/.vlt）时直接提示并关闭
set "SRCN=0"
for %%F in ("%SRC%\*.cube" "%SRC%\*.vlt") do set /a SRCN+=1
if !SRCN!==0 (
    echo.
    echo [提示] 源目录为空：%SRC%
    echo        请先把要转换的 .cube 或 .vlt 文件放进该文件夹，再重新运行本脚本。
    echo.
    echo 按任意键关闭窗口...
    pause >nul
    exit /b 0
)
rem 依次尝试 py -3.13 / py -3 / py / python / python3，要求 Python 3.7 及以上
for %%V in ("py -3.13" "py -3" "py" "python" "python3") do (
    if not defined PY (
        %%~V -c "import sys;sys.exit(0 if sys.version_info>=(3,7) else 1)" >nul 2>nul
        if not errorlevel 1 set "PY=%%~V"
    )
)
if not defined PY (
    if exist "%ROOT%\s5l_bake.ps1" (
        set "RUNKIND=ps"
    ) else (
        echo [失败] 未找到 Python 3.7+，也未找到 s5l_bake.ps1 备用脚本
        echo        请安装 Python 3 后重试：https://www.python.org/downloads/
        echo        安装时勾选 "Add python.exe to PATH"
        goto :fail
    )
) else (
    set "RUNKIND=py"
    for /f "delims=" %%V in ('%PY% -V 2^>^&1') do set "PYVER=%%V"
)
if "!RUNKIND!"=="py" (
    echo [成功] 环境检查通过（解释器：!PY!，!PYVER!）
) else (
    echo [成功] 环境检查通过（未找到 Python，改用 PowerShell 备用版）
)
call :pause_step
echo.

echo [步骤 2/4] 扫描 Folder 并比对已有对照表
if "!RUNKIND!"=="py" (
    %PY% "%ROOT%\bake_s5l.py" --register "%SRC%" --out-dir "%ROOT%" --stage scan
) else (
    powershell -NoProfile -ExecutionPolicy Bypass -File "%ROOT%\s5l_bake.ps1" -Stage scan -Folder "%SRC%" -OutDir "%ROOT%"
)
if errorlevel 1 (
    echo [失败] 扫描出错
    goto :fail
)
echo.
echo 以上为扫描结果；按任意键开始转换（未登记的 LUT 才会转换）
call :pause_step
echo.

echo [步骤 3/4] 转换新增 LUT
if "!RUNKIND!"=="py" (
    %PY% "%ROOT%\bake_s5l.py" --register "%SRC%" --out-dir "%ROOT%" --stage convert
) else (
    powershell -NoProfile -ExecutionPolicy Bypass -File "%ROOT%\s5l_bake.ps1" -Stage convert -Folder "%SRC%" -OutDir "%ROOT%"
)
if errorlevel 1 (
    echo [失败] 有 LUT 转换失败，请查看上面的 [失败] 行
    call :pause_step
    goto :fail
)
call :pause_step
echo.

echo [步骤 4/4] 更新对照表 / 清理失效登记 / 校验 S5L 文件
if "!RUNKIND!"=="py" (
    %PY% "%ROOT%\bake_s5l.py" --register "%SRC%" --out-dir "%ROOT%" --stage doc
) else (
    powershell -NoProfile -ExecutionPolicy Bypass -File "%ROOT%\s5l_bake.ps1" -Stage doc -Folder "%SRC%" -OutDir "%ROOT%"
)
if errorlevel 1 (
    echo [失败] 校验发现异常 S5L 文件
    goto :fail
)
echo.
echo ============================================================
echo   全部完成
echo   对照文档：%ROOT%\s5L名称对照.TXT
echo   失效清理：BASE.TXT / S5L.TXT / s5L名称对照.TXT 中已删除的 LUT 记录会被移除
echo   格调设置：请在相机内用悬浮条 SET 选择照片格调
echo ============================================================
echo 按任意键关闭窗口...
pause >nul
exit /b 0

:fail
echo.
echo 已中止，按任意键关闭窗口...
pause >nul
exit /b 1

:pause_step
echo 按任意键继续...
pause >nul
exit /b 0
