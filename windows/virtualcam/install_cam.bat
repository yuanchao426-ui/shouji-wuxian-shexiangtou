@echo off
chcp 65001 >nul
echo 正在注册 WiCam 虚拟摄像头...
net session >nul 2>&1
if %errorlevel% neq 0 (
    echo 请右键以管理员身份运行此脚本！
    pause
    exit /b 1
)
regsvr32 /s "%~dp0WiCamCam.dll"
if %errorlevel% equ 0 (
    echo [成功] WiCam Camera 虚拟摄像头已注册！请在微信视频号直播伴侣中选择 "WiCam Camera"。
) else (
    echo [失败] 注册失败，错误码: %errorlevel%
)
pause
