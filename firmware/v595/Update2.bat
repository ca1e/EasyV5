@echo off 
chcp 65001

setlocal
for /f "tokens=4-5 delims=. " %%i in ('ver') do set VERSION=%%i.%%j

if "%version%" == "6.1" (
if exist "%windir%\sysnative\pnputil.exe" (
    start "STM32 USB DFU DRIVER" %windir%\sysnative\pnputil.exe -i -a  %0\..\DriverNotSigned\DFU_in_HS_Mode.inf
) else (
    start "STM32 USB DFU DRIVER" pnputil -i -a  %0\..\DriverNotSigned\DFU_in_HS_Mode.inf
)
) else (
if exist "%windir%\sysnative\pnputil.exe" (
    start "STM32 USB DFU DRIVER" %windir%\sysnative\pnputil.exe -i -a  %0\..\Driver\STM32Bootloader.inf
) else (
    start "STM32 USB DFU DRIVER" pnputil -i -a  %0\..\Driver\STM32Bootloader.inf
)
)
endlocal

echo 开始更新固件，大约需要30秒，请耐心等待。

TIMEOUT /T 5 /NOBREAK



.\STM32_Programmer_CLI\STM32_Programmer_CLI.exe --connect port=USB1 --download All-In-One_V5.hex --start
IF %ERRORLEVEL% EQU 1 (
echo 写入失败，检查设备连接。
) ELSE (
echo 更新完成。
)

pause