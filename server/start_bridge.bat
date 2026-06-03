@echo off
REM ===========================================================================
REM start_bridge.bat - Lanza UnrealEditor con el .uproject de tu proyecto.
REM El plugin LocalAIBridge (modulo Editor) arranca dentro del editor y atiende
REM el protocolo de archivos (antigravity_command.json / antigravity_response.json).
REM
REM El servidor MCP (ue_mcp_server.py) NO se lanza aqui: lo arranca el cliente
REM MCP (Claude/etc.) por stdio. Ver README.md.
REM
REM RUTAS (sin hardcodear):
REM   - PROJECT_DIR: por defecto = carpeta PADRE de este script (pensado para
REM     vivir en <Proyecto>\Scripts\). Override con la variable LAB_PROJECT_DIR.
REM   - Engine: variable LAB_UE_EXE (ruta al UnrealEditor.exe) o LAB_UE_ROOT
REM     (raiz del engine); si no, busca en C:\Program Files\Epic Games\UE_*.
REM ===========================================================================
setlocal enabledelayedexpansion

REM --- PROJECT_DIR ---
if defined LAB_PROJECT_DIR (
    set "PROJECT_DIR=%LAB_PROJECT_DIR%"
) else (
    REM %~dp0 = carpeta de este .bat (con barra final). Subimos un nivel.
    for %%I in ("%~dp0..") do set "PROJECT_DIR=%%~fI"
)

REM --- UE_EXE ---
set "UE_EXE="
if defined LAB_UE_EXE set "UE_EXE=%LAB_UE_EXE%"
if not defined UE_EXE if defined LAB_UE_ROOT set "UE_EXE=%LAB_UE_ROOT%\Engine\Binaries\Win64\UnrealEditor.exe"
if not defined UE_EXE (
    for /d %%E in ("C:\Program Files\Epic Games\UE_*") do (
        if exist "%%E\Engine\Binaries\Win64\UnrealEditor.exe" set "UE_EXE=%%E\Engine\Binaries\Win64\UnrealEditor.exe"
    )
)

REM --- Localizar el unico *.uproject en PROJECT_DIR ---
set "UPROJECT="
for %%F in ("%PROJECT_DIR%\*.uproject") do (
    if not defined UPROJECT set "UPROJECT=%%~fF"
)

if not defined UPROJECT (
    echo [start_bridge] ERROR: no se encontro ningun .uproject en "%PROJECT_DIR%".
    echo                Define LAB_PROJECT_DIR o copia este script a ^<Proyecto^>\Scripts\.
    exit /b 1
)

if not defined UE_EXE (
    echo [start_bridge] ERROR: no se encontro UnrealEditor.exe.
    echo                Define LAB_UE_EXE o LAB_UE_ROOT (ver README.md^).
    exit /b 1
)
if not exist "%UE_EXE%" (
    echo [start_bridge] ERROR: no existe UnrealEditor.exe en: "%UE_EXE%"
    exit /b 1
)

echo [start_bridge] Proyecto : "%UPROJECT%"
echo [start_bridge] Editor   : "%UE_EXE%"
echo [start_bridge] Lanzando UnrealEditor...

REM Comillas alrededor de ambas rutas (la del engine suele tener espacios).
start "" "%UE_EXE%" "%UPROJECT%"

endlocal
