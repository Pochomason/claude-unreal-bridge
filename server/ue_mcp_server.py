#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""
ue_mcp_server.py — Servidor MCP (stdio) "unreal-engine".

Capa 1 del bridge LocalAIBridge. Expone TODAS las tools ue_* del contrato.
  - Tools HOST: llaman directo a bridge_core (lifecycle, compile, logs, health).
  - Tools PLUGIN: hacen BridgeClient(...).send("<misma action>", params) -> protocolo de archivos.

Arranque (lo lanza el cliente MCP por stdio):  <python-3.11> <ruta>/ue_mcp_server.py
Transporte: stdio (mcp.run()).

NO usa HTTP/FastAPI/Docker. Solo stdlib + bridge_core + el SDK mcp (FastMCP de alto nivel).
"""

import sys
import os
from pathlib import Path

# --- Asegurar que bridge_core.py (misma carpeta) sea importable ---
_THIS_DIR = Path(__file__).resolve().parent
if str(_THIS_DIR) not in sys.path:
    sys.path.insert(0, str(_THIS_DIR))

from mcp.server.fastmcp import FastMCP  # API de alto nivel CONFIRMADA disponible

import bridge_core  # noqa: E402  (debe vivir en la misma carpeta)
from bridge_core import (  # noqa: E402
    BridgeClient,
    EditorLifecycle,
    Compiler,
    Logs,
)

mcp = FastMCP("unreal-engine")

# Instancias reutilizables de la capa host.
_lifecycle = EditorLifecycle()
_compiler = Compiler()
_logs = Logs()


# ---------------------------------------------------------------------------
# Helper PLUGIN: un unico cliente por llamada (sin estado compartido fragil).
# Devuelve el dict crudo del protocolo de archivos: {"ok":bool, ...}.
# ---------------------------------------------------------------------------
def _plugin(action: str, params: dict | None = None, timeout: float = 120.0) -> dict:
    return BridgeClient().send(action, params or {}, timeout=timeout)


# ===========================================================================
# TOOLS HOST  (ue_mcp_server -> bridge_core directo, sin tocar el editor salvo
# lo necesario). ue_health NO requiere editor.
# ===========================================================================

@mcp.tool()
def ue_health() -> dict:
    """Salud del bridge SIN requerir el editor abierto.

    Reporta: si el proceso UnrealEditor del proyecto esta corriendo, si responde
    el ping del plugin, presencia del token y rutas clave (uproject, engine).
    """
    running = False
    pong = False
    try:
        running = _lifecycle.is_running()
    except Exception as exc:  # nunca tumbar el server por health
        return {"ok": False, "error": f"is_running fallo: {exc}", "code": "HEALTH_ERROR"}

    if running:
        try:
            pong = _lifecycle.ping(timeout=3)
        except Exception:
            pong = False

    token_present = False
    token_file = None
    try:
        token_file = str(bridge_core.TOKEN_FILE)
        token_present = Path(bridge_core.TOKEN_FILE).exists()
    except Exception:
        pass

    return {
        "ok": True,
        "result": {
            "editor_running": running,
            "plugin_responding": pong,
            "token_present": token_present,
            "token_file": token_file,
            "project_dir": str(getattr(bridge_core, "PROJECT_DIR", "")),
            "ue_exe": str(getattr(bridge_core, "UE_EXE", "")),
            "build_bat": str(getattr(bridge_core, "BUILD_BAT", "")),
            "logs_dir": str(getattr(bridge_core, "LOGS_DIR", "")),
        },
    }


@mcp.tool()
def ue_selftest() -> dict:
    """Sanity end-to-end del bridge: estado del proceso + ping del plugin + lectura de logs.

    Es un health "vivo": util tras abrir el editor para confirmar que el plugin
    atiende el protocolo de archivos.
    """
    out: dict = {"checks": {}}
    try:
        running = _lifecycle.is_running()
    except Exception as exc:
        return {"ok": False, "error": f"is_running fallo: {exc}", "code": "SELFTEST_ERROR"}
    out["checks"]["editor_running"] = running

    if not running:
        out["checks"]["plugin_responding"] = False
        return {"ok": False, "error": "Editor no esta corriendo", "code": "NO_EDITOR", "result": out}

    try:
        pong = _lifecycle.ping(timeout=5)
    except Exception:
        pong = False
    out["checks"]["plugin_responding"] = pong

    # ping crudo via plugin para traer la version del plugin
    try:
        ping_raw = _plugin("ping", {}, timeout=5)
        out["checks"]["ping_raw"] = ping_raw
    except Exception as exc:
        out["checks"]["ping_raw"] = {"ok": False, "error": str(exc)}

    if not pong:
        return {"ok": False, "error": "Plugin no responde al ping", "code": "PLUGIN_SILENT", "result": out}

    return {"ok": True, "result": out}


@mcp.tool()
def ue_lifecycle_open(level: str | None = None) -> dict:
    """Lanza UnrealEditor con el .uproject del proyecto (opcionalmente abriendo `level`)."""
    return _lifecycle.open(level=level)


@mcp.tool()
def ue_lifecycle_close() -> dict:
    """Cierra el proceso UnrealEditor del proyecto."""
    return _lifecycle.close()


@mcp.tool()
def ue_lifecycle_status() -> dict:
    """Estado del editor: corriendo y si el plugin responde al ping."""
    try:
        running = _lifecycle.is_running()
    except Exception as exc:
        return {"ok": False, "error": str(exc), "code": "STATUS_ERROR"}
    pong = False
    if running:
        try:
            pong = _lifecycle.ping(timeout=3)
        except Exception:
            pong = False
    return {"ok": True, "result": {"editor_running": running, "plugin_responding": pong}}


@mcp.tool()
def ue_lifecycle_wait_ready(timeout: float = 60.0) -> dict:
    """Espera hasta que el plugin responda al ping (editor listo) o venza `timeout` (s)."""
    import time
    deadline = time.time() + float(timeout)
    last = False
    while time.time() < deadline:
        try:
            if _lifecycle.ping(timeout=3):
                last = True
                break
        except Exception:
            pass
        time.sleep(1.0)
    if last:
        return {"ok": True, "result": {"ready": True}}
    return {"ok": False, "error": f"Editor no quedo listo en {timeout}s", "code": "TIMEOUT",
            "result": {"ready": False}}


@mcp.tool()
def ue_compile_full() -> dict:
    """Compilacion completa C++ via Build.bat (UBT). Puede tardar; bridge_core usa timeout largo."""
    return _compiler.compile_full()


@mcp.tool()
def ue_compile_livecoding() -> dict:
    """Dispara Live Coding dentro del editor (recompilacion rapida en caliente)."""
    return _compiler.livecoding()


@mcp.tool()
def ue_logs(filter: str | None = None, lines: int = 200) -> dict:
    """Lee el .log mas reciente del proyecto. `filter`: substring opcional; `lines`: cuantas devolver."""
    return _logs.read(filter=filter, lines=lines)


@mcp.tool()
def ue_errors_structured() -> dict:
    """Errores/warnings parseados (regex) del log mas reciente."""
    return _logs.structured_errors()


# ===========================================================================
# TOOLS PLUGIN  (via BridgeClient.send; action == nombre de la tool sin prefijo
# de transporte). El editor DEBE estar corriendo o devuelven code=NO_EDITOR.
# ===========================================================================

# ---- Python / consola ----

@mcp.tool()
def ue_python(code: str) -> dict:
    """Ejecuta `code` Python dentro del editor (IPythonScriptPlugin). Devuelve output capturado."""
    return _plugin("ue_python", {"code": code})


@mcp.tool()
def ue_run_console(cmd: str) -> dict:
    """Ejecuta un comando de consola del editor (ej. 'stat fps')."""
    return _plugin("ue_run_console", {"cmd": cmd})


# ---- Archivos (dentro del proyecto, via plugin) ----

@mcp.tool()
def ue_file_read(path: str) -> dict:
    """Lee un archivo de texto desde el editor (resuelto por el plugin)."""
    return _plugin("ue_file_read", {"path": path})


@mcp.tool()
def ue_file_write(path: str, content: str) -> dict:
    """Escribe `content` en `path` desde el editor."""
    return _plugin("ue_file_write", {"path": path, "content": content})


# ---- Assets ----

@mcp.tool()
def ue_assets_list(path: str = "/Game") -> dict:
    """Lista assets bajo `path` (ruta de contenido UE, ej. '/Game')."""
    return _plugin("ue_assets_list", {"path": path})


@mcp.tool()
def ue_assets_search(query: str) -> dict:
    """Busca assets cuyo nombre/ruta coincida con `query`."""
    return _plugin("ue_assets_search", {"query": query})


@mcp.tool()
def ue_assets_save_all() -> dict:
    """Guarda todos los assets modificados (dirty) del proyecto."""
    return _plugin("ue_assets_save_all", {})


# ---- Actores ----

@mcp.tool()
def ue_actors_list() -> dict:
    """Lista los actores del nivel actual."""
    return _plugin("ue_actors_list", {})


@mcp.tool()
def ue_actors_spawn(
    class_path: str,
    location: list | None = None,
    rotation: list | None = None,
    name: str | None = None,
) -> dict:
    """Spawnea un actor de `class_path`. `location`/`rotation` = [x,y,z]; `name` opcional."""
    params: dict = {"class_path": class_path}
    if location is not None:
        params["location"] = location
    if rotation is not None:
        params["rotation"] = rotation
    if name is not None:
        params["name"] = name
    return _plugin("ue_actors_spawn", params)


@mcp.tool()
def ue_actors_set_transform(
    name: str,
    location: list | None = None,
    rotation: list | None = None,
    scale: list | None = None,
) -> dict:
    """Fija transform del actor `name`. Cualquiera de location/rotation/scale ([x,y,z]) es opcional."""
    params: dict = {"name": name}
    if location is not None:
        params["location"] = location
    if rotation is not None:
        params["rotation"] = rotation
    if scale is not None:
        params["scale"] = scale
    return _plugin("ue_actors_set_transform", params)


@mcp.tool()
def ue_actors_set_property(name: str, prop: str, value) -> dict:
    """Asigna `value` a la propiedad `prop` del actor `name`."""
    return _plugin("ue_actors_set_property", {"name": name, "prop": prop, "value": value})


@mcp.tool()
def ue_actors_get_properties(name: str) -> dict:
    """Devuelve las propiedades del actor `name`."""
    return _plugin("ue_actors_get_properties", {"name": name})


@mcp.tool()
def ue_actors_delete(name: str) -> dict:
    """Elimina el actor `name` del nivel."""
    return _plugin("ue_actors_delete", {"name": name})


# ---- Niveles ----

@mcp.tool()
def ue_level_list() -> dict:
    """Lista los niveles (maps) del proyecto."""
    return _plugin("ue_level_list", {})


@mcp.tool()
def ue_level_load(path: str) -> dict:
    """Carga el nivel en `path` (ruta de contenido UE)."""
    return _plugin("ue_level_load", {"path": path})


# ---- PIE (Play In Editor) ----

@mcp.tool()
def ue_pie_start() -> dict:
    """Inicia PIE (Play In Editor)."""
    return _plugin("ue_pie_start", {})


@mcp.tool()
def ue_pie_stop() -> dict:
    """Detiene PIE."""
    return _plugin("ue_pie_stop", {})


@mcp.tool()
def ue_pie_is_active() -> dict:
    """Indica si PIE esta activo."""
    return _plugin("ue_pie_is_active", {})


@mcp.tool()
def ue_pie_send_key(key: str, pressed: bool = True) -> dict:
    """Envia un evento de tecla a PIE. `key` = nombre de FKey; `pressed` True=down/False=up."""
    return _plugin("ue_pie_send_key", {"key": key, "pressed": pressed})


@mcp.tool()
def ue_pie_send_action(action: str, value: float = 1.0) -> dict:
    """Envia una Enhanced Input Action a PIE con `value` (default 1.0)."""
    return _plugin("ue_pie_send_action", {"action": action, "value": value})


@mcp.tool()
def ue_pie_player_state() -> dict:
    """Devuelve el estado del jugador en PIE (transform, salud, etc. segun handler)."""
    return _plugin("ue_pie_player_state", {})


# ---- Screenshot ----

@mcp.tool()
def ue_viewport_screenshot(path: str | None = None) -> dict:
    """Captura el viewport del editor. `path` opcional; si falta lo decide el plugin."""
    params: dict = {}
    if path is not None:
        params["path"] = path
    return _plugin("ue_viewport_screenshot", params)


# ---- Blueprints (lectura) ----

@mcp.tool()
def ue_bp_read_context(bp_path: str) -> dict:
    """Lee contexto de un Blueprint en `bp_path` (variables, grafos, padre, etc.)."""
    return _plugin("ue_bp_read_context", {"bp_path": bp_path})


@mcp.tool()
def ue_bp_list_variables(bp_path: str) -> dict:
    """Lista las variables del Blueprint en `bp_path`."""
    return _plugin("ue_bp_list_variables", {"bp_path": bp_path})


# ---- Reflexion de clases ----

@mcp.tool()
def ue_class_info(class_name: str) -> dict:
    """Info de reflexion de una UClass por nombre (`class_name`): props, funciones, padre."""
    return _plugin("ue_class_info", {"class_name": class_name})


# ===========================================================================
# Entry point — stdio.
# ===========================================================================
if __name__ == "__main__":
    mcp.run()
