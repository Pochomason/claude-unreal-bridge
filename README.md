# LocalAIBridge — drive Unreal Engine 5 from an MCP client

A small, **local, file-protocol bridge** that lets an external MCP client (Claude Code, or any
[Model Context Protocol](https://modelcontextprotocol.io) client) **control the Unreal Editor 5** —
run Python in the live editor, compile C++, manage the project lifecycle, spawn/inspect actors,
drive Play-In-Editor, take screenshots, read Blueprints, and more.

No HTTP. No FastAPI. No Docker. Just a stdio MCP server on the host and a tiny C++ editor plugin
that talk through JSON files in the project folder.

```
 MCP client (e.g. Claude)  --MCP / stdio-->  server/ue_mcp_server.py   (HOST)
     HOST ops  : launch / detect / close editor, compile (Build.bat), read Saved/Logs
     EDITOR ops: writes/reads JSON files  <-->  LocalAIBridge plugin (runs INSIDE the editor)
```

> Tested on **Unreal Engine 5.7** (Windows). The plugin uses `FPaths::ProjectDir()` and the
> server resolves all paths from config/env/auto-detection, so it is project-agnostic.

---

## Requirements

- **Unreal Engine 5** (5.7 recommended) with C++ project support (Visual Studio toolchain).
- **Python 3.11+** with the MCP SDK. Unreal ships a Python; you can use any 3.11 interpreter that has `mcp`:
  ```bash
  pip install -r server/requirements.txt
  ```
- The plugin enables: `PythonScriptPlugin`, `EditorScriptingUtilities`, `EnhancedInput`.

## Install

1. **Plugin** — copy `plugin/LocalAIBridge/` into your project's `Plugins/` folder:
   ```
   <YourProject>/Plugins/LocalAIBridge/
   ```
   Then regenerate project files and build (the editor will offer to build it on first open).

2. **Server** — copy the contents of `server/` into your project's `Scripts/` folder:
   ```
   <YourProject>/Scripts/bridge_core.py
   <YourProject>/Scripts/ue_mcp_server.py
   <YourProject>/Scripts/start_bridge.bat
   ```
   (Placing it in `Scripts/` lets the server auto-detect the project — see below. You can put it
   anywhere if you set `LAB_PROJECT_DIR`.)

## Configure

Paths are resolved in this order: **environment variables → `bridge_config.json` → auto-detection.**
Nothing is hardcoded.

| What | Env var | `bridge_config.json` key | Default / auto-detect |
|---|---|---|---|
| Project folder (has the `.uproject`) | `LAB_PROJECT_DIR` | `project_dir` | parent folder of the server script |
| Engine root | `LAB_UE_ROOT` | `ue_root` | scans `C:\Program Files\Epic Games\UE_*` |
| Editor exe (overrides root) | `LAB_UE_EXE` | `ue_exe` | derived from engine root |
| `Build.bat` (overrides root) | `LAB_BUILD_BAT` | `build_bat` | derived from engine root |
| Editor target name | `LAB_EDITOR_TARGET` | `editor_target` | `<UProjectName>Editor` |

Optional: copy `server/bridge_config.example.json` → `server/bridge_config.json` (gitignored) and fill in your engine path.

**MCP client config** — add this to your client (e.g. `.claude.json` / `claude_desktop_config.json`),
pointing at a Python 3.11 that has `mcp`:

```json
{
  "mcpServers": {
    "unreal-engine": {
      "type": "stdio",
      "command": "C:/path/to/python.exe",
      "args": ["C:/path/to/YourProject/Scripts/ue_mcp_server.py"]
    }
  }
}
```

> The MCP client launches the server over stdio — **do not run it by hand.**

## Run

1. Launch the editor with the plugin attending the file protocol:
   ```bat
   Scripts\start_bridge.bat
   ```
2. In your MCP client, verify with `ue_health` (works without the editor) and then `ue_selftest`
   (with the editor open).

## Tools (`ue_*`)

**Host** (don't need the editor running for `ue_health`): `ue_health`, `ue_selftest`,
`ue_lifecycle_open(level=None)`, `ue_lifecycle_close`, `ue_lifecycle_status`,
`ue_lifecycle_wait_ready(timeout=60)`, `ue_compile_full`, `ue_compile_livecoding`,
`ue_logs(filter=None, lines=200)`, `ue_errors_structured`.

**Editor** (via the plugin): `ue_python(code)`, `ue_run_console(cmd)`, `ue_file_read/write`,
`ue_assets_list/search/save_all`, `ue_actors_list/spawn/set_transform/set_property/get_properties/delete`,
`ue_level_list/load`, `ue_pie_start/stop/is_active/send_key/send_action/player_state`,
`ue_viewport_screenshot`, `ue_bp_read_context`, `ue_bp_list_variables`, `ue_class_info`.

## Security

- Runs **entirely on your machine.** The MCP server and the editor communicate through JSON files
  inside the project folder; nothing is exposed to the network.
- Every command is **token-gated**: the plugin validates a shared secret read from
  `Scripts/.bridge_token`. The token is **auto-generated on first run** (`secrets.token_urlsafe(32)`)
  and is **gitignored** — it never leaves your machine.
- This bridge can run arbitrary Python in the editor and trigger builds (that is the point). Treat it
  as a local dev tool: only run it on hardware you control, with your own token.
- This repository contains **no secrets and no machine-specific paths.**

## How it works (file protocol)

- **Command**: `<ProjectDir>/antigravity_command.json` =
  `{"id":"<uuid>","action":"<name>","params":{...},"token":"<Scripts/.bridge_token>"}`
- **Response**: `<ProjectDir>/antigravity_response.json` =
  `{"id":"<uuid>","ok":true,"result":{...}}` or `{"id":"<uuid>","ok":false,"error":"...","code":"..."}`
- The plugin validates the token, dispatches on the game thread (`FTSTicker`), writes the response,
  and deletes the command. Everything is wrapped in try/catch — it never crashes the editor.

## Troubleshooting

- **`NO_EDITOR`** — the editor isn't open or the plugin didn't answer. Run `start_bridge.bat`, retry `ue_health`.
- **`BAD_TOKEN` / `NO_TOKEN`** — the token lives in `Scripts/.bridge_token` (auto-created). The plugin
  compares against that file.
- **`ModuleNotFoundError: mcp`** — point the MCP `command` at a Python 3.11 that has `mcp`
  (`pip install -r server/requirements.txt`).
- **Editor hangs after a command** — usually a modal Slate window opened in the editor; close it.

## Notes

- The plugin is **source-only** (no prebuilt binaries); your project compiles it.
- Source code comments are in Spanish; the public API/tools and this README are in English.

## License

[MIT](LICENSE).
