@echo off
chcp 65001 >nul
cd /d "%~dp0"
echo Starting ESP32-S3 Wi-Fi Mic Receiver...
python wifi_mic_receiver.py --verbose
if errorlevel 1 pause
