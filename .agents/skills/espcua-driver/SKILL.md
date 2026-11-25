---
name: espcua-driver
description: >-
  Drive a physical target computer at hardware KVM level (BIOS/UEFI, OS login, Wayland/X11 desktop, GUI apps) via ESP32-P4 + C790 over the repo-local `espcua-driver` CLI, zero-dependency stdio MCP server (`espcua-mcp`), or `ESPCUADriver` Python SDK. Use when the user asks to view, operate, automate, or perform GUI/console tasks on a physical machine attached to the ESPCUA IP-KVM.
---

# espcua-driver

Observe the target display via HDMI capture, ground every pixel coordinate visually, batch known USB HID actions in one fail-fast `run-steps --observe` (or MCP `espcua_run_steps`) call, and verify outcomes from the returned screenshot. Unlike host-local `cua-driver`, ESPCUA has no accessibility tree—ground every pointer action on a fresh JPEG captured at the current resolution.

## Repo-Local Entry Points & Configuration

Designed for **single-repository, zero-global-install** usage (Python 3.8+ standard library only):

- **MCP Server (preferred when configured in repo)**: `.agents/skills/espcua-driver/scripts/espcua-mcp` exposes `espcua_status`, `espcua_screenshot` (returns native inline `image/jpeg`, or auto-saves disk path when `mcp_include_image=false` for text-only models), `espcua_run_steps` (batch + inline checkpoint JPEG), `espcua_click` / `move` / `drag` / `scroll` / `type_text` / `press_key` / `hotkey`, `espcua_video_config`, `espcua_wifi`, `espcua_logs`, and `espcua_power` (may appear prefixed as `espcua-driver_espcua_*` or `mcp__espcua__*` depending on the harness).
- **Multi-Harness Repo Setup**: run `./.agents/skills/espcua-driver/scripts/espcua-driver setup --host <ip-or-espcua.local>` (add `--no-inline-image` for text-only DeepSeek models) to mount repo-local skill + MCP configs across **Antigravity (AGY)**, **Claude Code**, **OpenAI Codex**, **DeepSeek Harness (`dsh`)**, and **Cursor** (`--harnesses all`); pass `--uninstall` to cleanly remove projected mounts.
- **Repo-local CLI (zero global dependency)**: run `./.agents/skills/espcua-driver/scripts/espcua-driver` directly from the repository root (falls back to global `espcua-driver` if installed).
- **Python SDK**: add `.agents/skills/espcua-driver/scripts` to `PYTHONPATH` / `sys.path` and construct via `ESPCUADriver.from_repo_config()`.
- **Auto-discovered Repo Config** (precedence: CLI flags > env `ESPCUA_HOST`/`ESPCUA_PORT`/`ESPCUA_TIMEOUT`/`ESPCUA_ALLOW_POWER_CONTROL` > `.espcua.local.json` (gitignored) > `.espcua.json` (shared) > default `espcua.local`):
  - Inspect active target & source files: `./.agents/skills/espcua-driver/scripts/espcua-driver config show`
  - Bind this repo to a specific KVM IP without polluting other repos: `./.agents/skills/espcua-driver/scripts/espcua-driver config init --host <ip-or-espcua.local>`
  - Default mDNS host `espcua.local` automatically bypasses local HTTP proxies and uses an IPv4 fast-path; when joined to the open Direct AP `ESPCUA-Setup`, target `192.168.4.1`.

## Efficient loop

1. **Preflight (`status` / `espcua_status`)**: confirm `system.usb_mounted == true` and `video.video_sync_locked == true` before sending UI input.
   ```bash
   ./.agents/skills/espcua-driver/scripts/espcua-driver status
   ```
   - `usb_mounted: false` → run `usb-reattach`, wait ~2.5s, re-check `status`.
   - `video_sync_locked: false` (monitor DPMS sleep) → wake with `press Shift` or `move` to two distinct points, wait ~1.5s, re-check `status`.
2. **Observe (`screenshot` / `espcua_screenshot`)**:
   - Via MCP: call `espcua_screenshot` to receive dimensions, power state, and the live JPEG image directly.
   - Via CLI: capture to a scratch JPEG path and view it with `read_file` to obtain exact pixel `(x, y)` coordinates in the reported `width×height` space. Never invent coordinates without reading the image.
   ```bash
   ./.agents/skills/espcua-driver/scripts/espcua-driver screenshot -o /tmp/espcua_screen.jpg
   ```
   (`espcua-driver` automatically caches and syncs `width×height` across CLI invocations and `--observe` snapshots.)
3. **Batch known actions (`run-steps --observe` / `espcua_run_steps`)**: combine every action whose coordinates/keys are already decided into a single fail-fast batch call. It stops at the first error (`failed_step`), waits `--settle-ms` (default `300`), and captures one end screenshot.
   ```bash
   ./.agents/skills/espcua-driver/scripts/espcua-driver run-steps '[
     {"tool":"hotkey","args":{"keys":["ctrl","alt","t"]}},
     {"tool":"wait","args":{"ms":900}},
     {"tool":"type_text","args":{"text":"uname -sr\n"}}
   ]' --observe /tmp/espcua_after.jpg --settle-ms 500
   ```
4. **Verify from the image**: HTTP `"status": "ok"` only confirms USB HID delivery, never that a window opened or a command succeeded. Always inspect the returned observation image at each checkpoint.
5. **Restore & clean up**: leave the remote desktop in the requested clean state and remove any temporary local screenshots before finishing.

## Act

*(Prefix commands with `./.agents/skills/espcua-driver/scripts/espcua-driver`, or use the equivalent `espcua_*` MCP tool.)*

| Goal | Command | Notes |
| :--- | :--- | :--- |
| Inspect / init repo target config | `config show` / `config init --host <host>` | Reads `.espcua.json` + gitignored `.espcua.local.json` (default `espcua.local`) |
| Check health, resolution & LEDs | `status [--lite]` | Verify `usb_mounted`, `video_sync_locked`, `jpeg_quality`, `leds` |
| Capture screen (text / JSON) | `screenshot -o /abs/p.jpg [-q 15..95] [--json]` | Defaults to per-snapshot `q=80` (without changing stream quality); MCP `espcua_screenshot` returns inline JPEG |
| Click / double / right click | `click X Y [--count 2]` | Also `double-click X Y`, `right-click X Y` |
| Move cursor / drag / scroll | `move X Y` / `drag X1 Y1 X2 Y2` / `scroll DELTA [--x X --y Y]` | Negative `scroll` scrolls down (in-place or at `X,Y`) |
| Focus + type ASCII text | `type "cmd\n" [--x X --y Y]` | Add `--delay-ms 12` for slow/BIOS consoles |
| Single key / shortcut combo | `press Enter` / `hotkey ctrl alt t` | Supports aliases (`ArrowDown`, `Super`, `Option`), `F1`–`F24`, punctuation (`ctrl -`, `ctrl +`); check `leds.caps_lock` |
| Batch actions + capture | `run-steps '<json-or-file>' --observe /abs/p.jpg` | Fail-fast; supports `wait`, `type_text`, `click`, `hotkey`, `quality`, etc. |
| Switch HDMI resolution / JPEG Q | `edid 720p\|1080p30\|1080p50\|1024x768` / `quality 15..95` | Re-capture before clicking after `edid` change; default stream quality is `45` (raise to `75`–`85` for crisp small text) |
| Re-handshake display / USB | `hotplug` / `usb-reattach` | Wait ~2–3s after either command |
| Wi-Fi & Direct AP control | `wifi status\|scan\|connect <ssid> [--password P \| --open]\|add\|delete\|clear\|direct-ap on\|off\|ap-portal` | Manage multi-profile NVS Wi-Fi (omit `--password` on `connect` to reuse stored NVS key) or routerless `ESPCUA-Setup` (`192.168.4.1`) |
| ATX power telemetry / control | `power status` | `power_state: "disconnected"` (`connected: false`) means ATX sense wires are unplugged. Repo config `"allow_power_control": false` blocks mutating power calls unless `--force-power` / `force: true` is explicitly passed |
| Start repo-level MCP server | `mcp` (or `scripts/espcua-mcp`) | Zero-dependency stdio JSON-RPC 2.0 server for `.mcp.json` |

## Guardrails & failure recovery

- **Never bypass the KVM**: when operating or testing via `espcua-driver`, use only `espcua-driver` / `espcua-mcp` / `ESPCUADriver` (do not SSH or probe the target behind its back unless separately authorized to inspect).
- **Power safety**: keep `"allow_power_control": false` in repo configs by default; never run `power off`, `power hold`, `power cycle`, `power reset`, or click OS shutdown/restart controls unless the user explicitly authorized it.
- **Display blanked mid-task**: wake with `press Shift` or `move` to two different coordinates (`click` can accidentally trigger UI behind the sleep shield), wait ~1.5s, and re-capture.
- **Wrong click location**: check whether `edid` changed or the screenshot came from an old resolution; run `screenshot -o ...` / `espcua_screenshot` to refresh dimensions and inspect the visual cursor position.
- **Caps Lock mismatch**: check `system.leds.caps_lock` in `status` or the `press` response; toggle with `press CapsLock` if unexpectedly `true`.

## References

Load on demand for repo `.mcp.json`/`.espcua.json` templates, batch JSON schemas, Python scripting loops, and BIOS/power recipes:
- [references/WORKFLOW.md](./references/WORKFLOW.md)
