"""
bridge_core.py — Capa HOST de LocalAIBridge para Unreal Engine 5.

Provee la API que importa ue_mcp_server.py:
  - PROJECT_DIR, UE_EXE, BUILD_BAT, LOGS_DIR, COMMAND_FILE, RESPONSE_FILE, TOKEN_FILE
  - get_token() -> str
  - class BridgeClient: send(action, params, timeout=120) -> dict
  - class EditorLifecycle: is_running(), ping(), open(level=None), close()
  - class Compiler: compile_full(), livecoding()
  - class Logs: read(filter=None, lines=200), structured_errors()

Arquitectura (2 capas):
  Claude --MCP/stdio--> ue_mcp_server.py (HOST) --archivos JSON--> plugin C++ LocalAIBridge (dentro del editor)

Operaciones HOST directas:
  - lanzar / detectar / cerrar UnrealEditor
  - compilar (Build.bat)
  - leer Saved/Logs

Operaciones EDITOR (via protocolo de archivos): COMMAND_FILE / RESPONSE_FILE.

SOLO stdlib. No psutil (se usa 'tasklist'). No HTTP / FastAPI / Docker.
Python 3.11.
"""

from __future__ import annotations

import glob
import json
import os
import re
import secrets
import subprocess
import time
import uuid
from pathlib import Path

# =====================================================================
# CONFIGURACION  (resuelta por: variables de entorno -> bridge_config.json ->
# autodeteccion). NO hardcodear rutas: asi el bridge es portable entre maquinas.
# Ver README.md y bridge_config.example.json.
# =====================================================================

def _load_config() -> dict:
    """Lee bridge_config.json (opcional) junto a este script. {} si no existe."""
    cfg = Path(__file__).resolve().parent / "bridge_config.json"
    try:
        if cfg.is_file():
            return json.loads(cfg.read_text(encoding="utf-8"))
    except Exception:
        pass
    return {}

_CFG = _load_config()

def _cfg(env_key: str, cfg_key: str, default=None):
    """Prioridad: variable de entorno -> bridge_config.json -> default."""
    v = os.environ.get(env_key)
    if v:
        return v
    if _CFG.get(cfg_key):
        return _CFG[cfg_key]
    return default

# --- PROJECT_DIR: carpeta del proyecto UE (la que contiene el .uproject) ---
# Por defecto = carpeta padre de este script (pensado para vivir en <Proyecto>/Scripts/).
_DEFAULT_PROJECT = Path(__file__).resolve().parent.parent
PROJECT_DIR = Path(_cfg("LAB_PROJECT_DIR", "project_dir", str(_DEFAULT_PROJECT)))

# --- Engine: raiz de instalacion de UE (la carpeta que contiene Engine/) ---
def _resolve_engine() -> tuple[Path, Path]:
    exe = _cfg("LAB_UE_EXE", "ue_exe")
    bat = _cfg("LAB_BUILD_BAT", "build_bat")
    if exe and bat:
        return Path(exe), Path(bat)
    root = _cfg("LAB_UE_ROOT", "ue_root")
    if root:
        r = Path(root)
        return (r / "Engine/Binaries/Win64/UnrealEditor.exe",
                r / "Engine/Build/BatchFiles/Build.bat")
    # Fallback: instalaciones del Epic Games Launcher (toma la version mas nueva).
    for base in (Path("C:/Program Files/Epic Games"), Path("D:/Epic Games")):
        if base.is_dir():
            for ver in sorted(base.glob("UE_*"), reverse=True):
                exe_p = ver / "Engine/Binaries/Win64/UnrealEditor.exe"
                if exe_p.is_file():
                    return exe_p, ver / "Engine/Build/BatchFiles/Build.bat"
    # Ultimo recurso: rutas vacias; las ops que las usen fallaran con mensaje claro.
    return Path(""), Path("")

UE_EXE, BUILD_BAT = _resolve_engine()

LOGS_DIR = PROJECT_DIR / "Saved" / "Logs"

# Protocolo de archivos (en la raiz del proyecto)
COMMAND_FILE = PROJECT_DIR / "antigravity_command.json"
RESPONSE_FILE = PROJECT_DIR / "antigravity_response.json"

# Token compartido con el plugin (Scripts/.bridge_token)
TOKEN_FILE = PROJECT_DIR / "Scripts" / ".bridge_token"

# --- Nombre del target Editor para Build.bat (convencion UE: <Proyecto>Editor) ---
def _derive_editor_target() -> str:
    forced = _cfg("LAB_EDITOR_TARGET", "editor_target")
    if forced:
        return forced
    ups = sorted(PROJECT_DIR.glob("*.uproject"))
    return (ups[0].stem + "Editor") if ups else "UnrealEditor"

EDITOR_TARGET = _derive_editor_target()

# Cadencia de polling del response (s) y timeouts por defecto
_POLL_INTERVAL = 0.1
_DEFAULT_TIMEOUT = 120.0
_COMPILE_TIMEOUT = 600.0


# =====================================================================
# DETECCION DEL .uproject
# =====================================================================

def _find_uproject() -> Path:
    """Detecta el unico *.uproject dentro de PROJECT_DIR.

    Si no hay ninguno, cae a un valor convencional (PROJECT_DIR/<nombre>.uproject)
    para no romper en import-time; las operaciones que lo usen fallaran limpio.
    """
    matches = sorted(PROJECT_DIR.glob("*.uproject"))
    if matches:
        return matches[0]
    return PROJECT_DIR / (PROJECT_DIR.name + ".uproject")


UPROJECT = _find_uproject()


# =====================================================================
# TOKEN
# =====================================================================

def get_token() -> str:
    """Lee el token compartido desde TOKEN_FILE.

    Si el archivo no existe, lo crea con secrets.token_urlsafe(32) y devuelve
    el valor recien generado. El plugin valida comparando contra este mismo
    archivo (FPaths::ProjectDir()/Scripts/.bridge_token).
    """
    try:
        if TOKEN_FILE.exists():
            tok = TOKEN_FILE.read_text(encoding="utf-8").strip()
            if tok:
                return tok
    except OSError:
        # Si la lectura falla, intentamos regenerar mas abajo.
        pass

    tok = secrets.token_urlsafe(32)
    try:
        TOKEN_FILE.parent.mkdir(parents=True, exist_ok=True)
        # Escritura atomica del token.
        _atomic_write(TOKEN_FILE, tok)
    except OSError:
        # Si no se puede persistir, igual devolvemos un token de proceso.
        pass
    return tok


# =====================================================================
# HELPERS DE ARCHIVO (escritura atomica / borrado robusto)
# =====================================================================

def _atomic_write(path: Path, content: str) -> None:
    """Escribe `content` en `path` de forma atomica (tmp + os.replace).

    El archivo temporal vive en el mismo directorio para que os.replace
    sea un rename atomico dentro del mismo volumen.
    """
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    # Nombre temporal unico para evitar colisiones entre escrituras concurrentes.
    tmp = path.with_name(f".{path.name}.{os.getpid()}.{uuid.uuid4().hex}.tmp")
    try:
        with open(tmp, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(content)
            fh.flush()
            os.fsync(fh.fileno())
        os.replace(tmp, path)  # atomico en Windows/NTFS para el mismo volumen
    finally:
        # Si algo fallo antes del replace, limpiamos el tmp.
        if tmp.exists():
            try:
                tmp.unlink()
            except OSError:
                pass


def _safe_unlink(path: Path) -> None:
    """Borra `path` ignorando si no existe o esta bloqueado momentaneamente."""
    path = Path(path)
    for _ in range(5):
        try:
            if path.exists():
                path.unlink()
            return
        except FileNotFoundError:
            return
        except PermissionError:
            # El plugin podria estar leyendo/escribiendo justo ahora; reintenta.
            time.sleep(0.02)
        except OSError:
            return


def _read_json(path: Path):
    """Lee y parsea un JSON; devuelve dict o None si no existe / esta a medio escribir."""
    path = Path(path)
    try:
        raw = path.read_text(encoding="utf-8")
    except (FileNotFoundError, OSError):
        return None
    if not raw.strip():
        return None
    try:
        return json.loads(raw)
    except (json.JSONDecodeError, ValueError):
        # Escritura parcial del plugin: tratamos como "todavia no listo".
        return None


# =====================================================================
# CLIENTE DEL PROTOCOLO DE ARCHIVOS
# =====================================================================

class BridgeClient:
    """Habla con el plugin C++ via el protocolo de archivos.

    send(action, params, timeout) escribe COMMAND_FILE y hace polling de
    RESPONSE_FILE hasta que el id coincida o expire el timeout.

    Siempre devuelve un dict. En error de transporte devuelve:
      {"ok": False, "error": "...", "code": "NO_EDITOR" | "TIMEOUT" | "..."}
    """

    @staticmethod
    def send(action: str, params: dict | None = None, timeout: float = _DEFAULT_TIMEOUT) -> dict:
        params = params or {}
        cmd_id = uuid.uuid4().hex

        command = {
            "id": cmd_id,
            "action": action,
            "params": params,
            "token": get_token(),
        }

        # Si no hay editor corriendo no tiene sentido esperar: cortamos rapido.
        # (ping se permite siempre porque es justamente como se detecta vivacidad
        #  a nivel plugin; igualmente si no hay proceso, devolvemos NO_EDITOR.)
        if not EditorLifecycle.is_running():
            return {
                "ok": False,
                "error": "Unreal Editor no esta corriendo para este proyecto.",
                "code": "NO_EDITOR",
            }

        # 1) Limpiamos cualquier response viejo para no leer uno con id ajeno.
        _safe_unlink(RESPONSE_FILE)

        # 2) Escribimos el command de forma atomica.
        try:
            _atomic_write(COMMAND_FILE, json.dumps(command, ensure_ascii=False))
        except OSError as exc:
            return {
                "ok": False,
                "error": f"No se pudo escribir el command file: {exc}",
                "code": "IO_ERROR",
            }

        # 3) Polling del response hasta que coincida el id o expire el timeout.
        deadline = time.monotonic() + max(0.0, float(timeout))
        while True:
            resp = _read_json(RESPONSE_FILE)
            if isinstance(resp, dict) and resp.get("id") == cmd_id:
                # Consumimos el response: lo borramos.
                _safe_unlink(RESPONSE_FILE)
                # Garantizamos la clave 'ok' para el caller.
                if "ok" not in resp:
                    resp["ok"] = bool(not resp.get("error"))
                return resp

            if time.monotonic() >= deadline:
                # Timeout: cancelamos borrando el command para que el plugin no
                # ejecute tarde una accion ya abandonada (ej. spawn/delete). El
                # plugin deduplica por LastServicedId pero no cancela un command
                # pendiente; borrarlo del lado python es la cancelacion correcta.
                _safe_unlink(COMMAND_FILE)
                return {
                    "ok": False,
                    "error": (
                        f"Timeout ({timeout}s) esperando respuesta del plugin "
                        f"para action='{action}' (id={cmd_id})."
                    ),
                    "code": "TIMEOUT",
                }

            time.sleep(_POLL_INTERVAL)


# =====================================================================
# DETECCION DE PROCESO (sin psutil) — tasklist
# =====================================================================

def _tasklist_unrealeditor_pids() -> list[str]:
    """Devuelve PIDs de procesos UnrealEditor*.exe via 'tasklist' (CSV).

    Usa un comodin en IMAGENAME ('UnrealEditor*') para capturar tambien las
    builds Debug / DebugGame / Test (UnrealEditor-Win64-Debug.exe, etc.) en una
    sola invocacion, no solo el binario Development.
    """
    pids: list[str] = []
    seen: set[str] = set()
    try:
        out = subprocess.run(
            ["tasklist", "/FI", "IMAGENAME eq UnrealEditor*", "/FO", "CSV", "/NH"],
            capture_output=True,
            text=True,
            timeout=15,
            creationflags=_no_window_flags(),
        )
    except (OSError, subprocess.SubprocessError):
        return pids
    for line in out.stdout.splitlines():
        line = line.strip()
        if not line or line.startswith('"INFO:'):
            continue
        # CSV: "Image Name","PID","Session Name","Session#","Mem Usage"
        parts = [p.strip().strip('"') for p in line.split('","')]
        if len(parts) >= 2 and parts[1].isdigit() and parts[1] not in seen:
            seen.add(parts[1])
            pids.append(parts[1])
    return pids


def _no_window_flags() -> int:
    """CREATE_NO_WINDOW en Windows; 0 en otras plataformas."""
    return getattr(subprocess, "CREATE_NO_WINDOW", 0)


def _process_owns_uproject(pid: str) -> bool:
    """Comprueba si la linea de comando del PID referencia el .uproject.

    Usa PowerShell + CIM (Get-CimInstance Win32_Process), presente en Windows 11
    (a diferencia de 'wmic', deprecado/removido). Esto es lo que evita que close()
    mate editores Unreal de OTROS proyectos.

    Contrato: True solo si el .uproject (nombre o stem) aparece en la cmdline.
    Si el comando falla de verdad (no se pudo consultar), cae a True como antes
    (mejor un falso positivo de 'esta corriendo' que matar un editor ajeno).
    """
    uproj_name = UPROJECT.name.lower()
    uproj_stem = UPROJECT.stem.lower()
    ps_cmd = (
        "$ErrorActionPreference='Stop';"
        f"(Get-CimInstance Win32_Process -Filter 'ProcessId={int(pid)}')"
        ".CommandLine"
    )
    try:
        out = subprocess.run(
            [
                "powershell",
                "-NoProfile",
                "-NonInteractive",
                "-Command",
                ps_cmd,
            ],
            capture_output=True,
            text=True,
            timeout=20,
            creationflags=_no_window_flags(),
        )
        cmdline = (out.stdout or "").lower()
        if not cmdline.strip():
            # CIM no devolvio cmdline (proceso ya muerto / sin acceso): no podemos
            # confirmar -> asumimos que si para no bloquear is_running().
            return True
        return (uproj_name in cmdline) or (uproj_stem in cmdline)
    except (OSError, ValueError, subprocess.SubprocessError):
        # PowerShell/CIM no disponible o pid invalido: no podemos filtrar.
        return True


# =====================================================================
# CICLO DE VIDA DEL EDITOR
# =====================================================================

class EditorLifecycle:
    """Lanzar / detectar / cerrar UnrealEditor para el proyecto configurado."""

    @staticmethod
    def is_running() -> bool:
        """True si hay un proceso UnrealEditor que (probablemente) abrio este .uproject."""
        pids = _tasklist_unrealeditor_pids()
        if not pids:
            return False
        for pid in pids:
            if _process_owns_uproject(pid):
                return True
        return False

    @staticmethod
    def ping(timeout: float = 3.0) -> bool:
        """Ping al plugin via el protocolo de archivos (action 'ping' -> {'pong':true})."""
        resp = BridgeClient.send("ping", {}, timeout=timeout)
        return bool(resp.get("ok")) and (
            bool(resp.get("result", {}).get("pong"))
            if isinstance(resp.get("result"), dict)
            else bool(resp.get("pong"))
        )

    @staticmethod
    def open(level: str | None = None) -> dict:
        """Lanza UnrealEditor.exe con el .uproject (opcionalmente abriendo un level).

        No bloquea: arranca el proceso y vuelve. El caller que necesite
        garantia de 'listo' debe usar ping en bucle (ue_lifecycle_wait_ready).
        """
        if EditorLifecycle.is_running():
            return {
                "ok": True,
                "result": {"already_running": True},
                "message": "El editor ya estaba corriendo.",
            }

        if not UE_EXE.exists():
            return {
                "ok": False,
                "error": f"UnrealEditor.exe no encontrado en: {UE_EXE}",
                "code": "NO_ENGINE",
            }
        if not UPROJECT.exists():
            return {
                "ok": False,
                "error": f".uproject no encontrado: {UPROJECT}",
                "code": "NO_UPROJECT",
            }

        args = [str(UE_EXE), str(UPROJECT)]
        if level:
            args.append(str(level))

        try:
            # DETACHED para que el editor sobreviva al proceso MCP.
            flags = 0
            if os.name == "nt":
                flags = getattr(subprocess, "DETACHED_PROCESS", 0) | getattr(
                    subprocess, "CREATE_NEW_PROCESS_GROUP", 0
                )
            proc = subprocess.Popen(
                args,
                creationflags=flags,
                close_fds=True,
            )
        except (OSError, subprocess.SubprocessError) as exc:
            return {
                "ok": False,
                "error": f"No se pudo lanzar el editor: {exc}",
                "code": "LAUNCH_FAILED",
            }

        return {
            "ok": True,
            "result": {
                "pid": proc.pid,
                "uproject": str(UPROJECT),
                "level": level,
            },
            "message": "Editor lanzado (asincrono). Usa wait_ready/ping para confirmar.",
        }

    @staticmethod
    def close() -> dict:
        """Cierra los procesos UnrealEditor del proyecto via 'taskkill'."""
        pids = [p for p in _tasklist_unrealeditor_pids() if _process_owns_uproject(p)]
        if not pids:
            return {
                "ok": True,
                "result": {"killed": []},
                "message": "No habia editor corriendo.",
            }

        killed: list[str] = []
        errors: list[str] = []
        for pid in pids:
            try:
                out = subprocess.run(
                    ["taskkill", "/PID", pid, "/T", "/F"],
                    capture_output=True,
                    text=True,
                    timeout=30,
                    creationflags=_no_window_flags(),
                )
                if out.returncode == 0:
                    killed.append(pid)
                else:
                    errors.append(f"pid {pid}: {out.stderr.strip() or out.stdout.strip()}")
            except (OSError, subprocess.SubprocessError) as exc:
                errors.append(f"pid {pid}: {exc}")

        # Limpieza de los archivos de protocolo para no dejar comandos colgados.
        _safe_unlink(COMMAND_FILE)
        _safe_unlink(RESPONSE_FILE)

        result = {"killed": killed}
        if errors:
            result["errors"] = errors
        return {
            "ok": len(killed) > 0 or not errors,
            "result": result,
            "message": f"Cerrados {len(killed)} proceso(s).",
        }


# =====================================================================
# COMPILACION
# =====================================================================

class Compiler:
    """Compilacion C++ del target Editor (Build.bat) y live coding (via plugin)."""

    @staticmethod
    def compile_full() -> dict:
        """Compila el target Editor (EDITOR_TARGET) con Build.bat (bloqueante, timeout 600s)."""
        if not BUILD_BAT.exists():
            return {
                "ok": False,
                "error": f"Build.bat no encontrado en: {BUILD_BAT}",
                "code": "NO_BUILD_BAT",
            }
        if not UPROJECT.exists():
            return {
                "ok": False,
                "error": f".uproject no encontrado: {UPROJECT}",
                "code": "NO_UPROJECT",
            }

        args = [
            str(BUILD_BAT),
            EDITOR_TARGET,
            "Win64",
            "Development",
            f"-Project={UPROJECT}",
            "-WaitMutex",
        ]

        try:
            out = subprocess.run(
                args,
                capture_output=True,
                text=True,
                timeout=_COMPILE_TIMEOUT,
                creationflags=_no_window_flags(),
            )
        except subprocess.TimeoutExpired:
            return {
                "ok": False,
                "error": f"Compilacion excedio el timeout ({_COMPILE_TIMEOUT}s).",
                "code": "TIMEOUT",
            }
        except (OSError, subprocess.SubprocessError) as exc:
            return {
                "ok": False,
                "error": f"No se pudo ejecutar Build.bat: {exc}",
                "code": "BUILD_FAILED",
            }

        stdout = out.stdout or ""
        stderr = out.stderr or ""
        # Ultimas lineas para no inundar el response.
        tail = "\n".join((stdout + stderr).splitlines()[-60:])

        return {
            "ok": out.returncode == 0,
            "result": {
                "returncode": out.returncode,
                "target": EDITOR_TARGET,
                "tail": tail,
            },
            "error": None if out.returncode == 0 else f"Build fallo (rc={out.returncode}).",
            "code": None if out.returncode == 0 else "BUILD_ERROR",
        }

    @staticmethod
    def livecoding() -> dict:
        """Dispara Live Coding dentro del editor (action 'livecoding_trigger' del plugin)."""
        return BridgeClient.send("livecoding_trigger", {}, timeout=_COMPILE_TIMEOUT)


# =====================================================================
# LOGS
# =====================================================================

class Logs:
    """Lectura de Saved/Logs y extraccion estructurada de errores/warnings."""

    @staticmethod
    def _latest_log() -> Path | None:
        """Devuelve el .log mas reciente de LOGS_DIR (por mtime)."""
        try:
            candidates = glob.glob(str(LOGS_DIR / "*.log"))
        except OSError:
            return None
        if not candidates:
            return None
        candidates.sort(key=lambda p: os.path.getmtime(p), reverse=True)
        return Path(candidates[0])

    @staticmethod
    def read(filter: str | None = None, lines: int = 200) -> dict:
        """Lee las ultimas `lines` lineas del log mas reciente.

        Si `filter` (subcadena, case-insensitive) se da, solo devuelve lineas
        que la contengan (y luego recorta a `lines`).
        """
        log = Logs._latest_log()
        if log is None:
            return {
                "ok": False,
                "error": f"No hay archivos .log en {LOGS_DIR}.",
                "code": "NO_LOGS",
            }

        try:
            with open(log, "r", encoding="utf-8", errors="replace") as fh:
                all_lines = fh.read().splitlines()
        except OSError as exc:
            return {
                "ok": False,
                "error": f"No se pudo leer el log {log}: {exc}",
                "code": "IO_ERROR",
            }

        if filter:
            needle = filter.lower()
            all_lines = [ln for ln in all_lines if needle in ln.lower()]

        n = max(0, int(lines))
        tail = all_lines[-n:] if n else all_lines

        return {
            "ok": True,
            "result": {
                "log_file": str(log),
                "line_count": len(tail),
                "lines": tail,
            },
        }

    @staticmethod
    def structured_errors() -> dict:
        """Extrae Errors / Warnings del log mas reciente via regex."""
        log = Logs._latest_log()
        if log is None:
            return {
                "ok": False,
                "error": f"No hay archivos .log en {LOGS_DIR}.",
                "code": "NO_LOGS",
            }

        try:
            with open(log, "r", encoding="utf-8", errors="replace") as fh:
                content = fh.read().splitlines()
        except OSError as exc:
            return {
                "ok": False,
                "error": f"No se pudo leer el log {log}: {exc}",
                "code": "IO_ERROR",
            }

        # Formato tipico UE: "[timestamp][frame]LogCategory: Error: mensaje"
        err_re = re.compile(r":\s*Error\s*:", re.IGNORECASE)
        warn_re = re.compile(r":\s*Warning\s*:", re.IGNORECASE)

        errors: list[str] = []
        warnings: list[str] = []
        for ln in content:
            if err_re.search(ln):
                errors.append(ln.strip())
            elif warn_re.search(ln):
                warnings.append(ln.strip())

        # Limitar para no inundar el response.
        max_each = 200
        return {
            "ok": True,
            "result": {
                "log_file": str(log),
                "error_count": len(errors),
                "warning_count": len(warnings),
                "errors": errors[-max_each:],
                "warnings": warnings[-max_each:],
            },
        }


# =====================================================================
# AUTOTEST MINIMO (no se ejecuta en import)
# =====================================================================

if __name__ == "__main__":
    # Smoke-test local (no toca el editor salvo deteccion).
    print("PROJECT_DIR :", PROJECT_DIR)
    print("UPROJECT    :", UPROJECT, "(existe:", UPROJECT.exists(), ")")
    print("UE_EXE      :", UE_EXE, "(existe:", UE_EXE.exists(), ")")
    print("BUILD_BAT   :", BUILD_BAT, "(existe:", BUILD_BAT.exists(), ")")
    print("LOGS_DIR    :", LOGS_DIR, "(existe:", LOGS_DIR.exists(), ")")
    print("TOKEN_FILE  :", TOKEN_FILE)
    print("token       :", get_token()[:8], "... (len ok)")
    print("editor run? :", EditorLifecycle.is_running())
