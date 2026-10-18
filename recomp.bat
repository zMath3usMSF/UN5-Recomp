@echo off
rem Gera o codigo em out\recomp_stage e copia so o que mudou para ps2xRuntime\src\runner.
rem Depois e so apertar F5 no Visual Studio.
setlocal
cd /d "%~dp0"

echo === Rodando ps2_recomp ===
pushd out\build\ps2xRecomp\Debug
rem Usa o ps2_recomp.exe mais novo (x64-Release do Visual Studio ou o Debug antigo).
set "RECOMP_EXE=ps2_recomp.exe"
for /f "delims=" %%F in ('powershell -NoProfile -Command "Get-ChildItem '%~dp0out\build\x64-Release\ps2xRecomp\ps2_recomp.exe','%~dp0out\build\ps2xRecomp\Debug\ps2_recomp.exe' -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1 -ExpandProperty FullName"') do set "RECOMP_EXE=%%F"
echo usando %RECOMP_EXE%
"%RECOMP_EXE%" config.toml
if errorlevel 1 (
    popd
    echo ps2_recomp falhou, nada foi copiado.
    pause
    exit /b 1
)
popd

echo.
echo === Copiando arquivos alterados para o runner ===
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0sync_runner.ps1"
echo.
echo Pronto. Agora aperte F5 no Visual Studio.
pause
