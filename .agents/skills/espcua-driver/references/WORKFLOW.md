# ESPCUA Repo-Level Setup, MCP Tools, Batch Schema & Python SDK Reference

## 1. Repository-Level Configuration (Single-Repo Setup)

Each repository can bind its own ESPCUA target cleanly with zero global installation:

1. **Repo-shared defaults** (`.espcua.json`, safe to commit):
   ```json
   {
     "host": "espcua.local",
     "port": 80,
     "timeout": 5.0,
     "allow_power_control": false
   }
   ```
2. **Per-machine IP override** (`.espcua.local.json`, add to `.gitignore`):
   ```json
   {
     "host": "192.168.6.146",
     "allow_power_control": false
   }
   ```
3. **Multi-Harness Repo-Local MCP & Skill Projection (`setup`)**:
   Instead of hand-editing per-harness config formats, run one command from the repository root:
   ```bash
   # Mounts repo-local MCP + skill aliases for AGY, Claude Code, Codex, and DeepSeek dsh:
   ./.agents/skills/espcua-driver/scripts/espcua-driver setup --host espcua.local

   # For text-only DeepSeek models (omits base64 image blocks and auto-saves JPEG files to disk):
   ./.agents/skills/espcua-driver/scripts/espcua-driver setup --harnesses dsh --host espcua.local --no-inline-image

   # Cleanly remove all projected harness mounts:
   ./.agents/skills/espcua-driver/scripts/espcua-driver setup --uninstall
   ```
   Generated repo-local mounts (all using portable relative paths):
   - **Antigravity (AGY)**: `.agents/plugins/espcua-driver/{plugin.json, mcp_config.json}` + `.agents/skills/espcua-driver/`
   - **Claude Code**: `.mcp.json` (`mcpServers.espcua`) + `.claude/skills/espcua-driver`
   - **OpenAI Codex**: `.codex/config.toml` (`[mcp_servers.espcua]`) + `.agents/skills/espcua-driver/`
   - **DeepSeek Harness (`dsh`)**: `.dsh/mcp.json`, `.dsh/cordis.espcua.yml`, and `.dsh/skills/espcua-driver`
   - **Cursor** (`--harnesses all` or `cursor`): `.cursor/mcp.json` (`mcpServers.espcua`)

Resolution precedence (highest to lowest):
`CLI flags` > `Env (ESPCUA_HOST, ESPCUA_PORT, ESPCUA_TIMEOUT, ESPCUA_ALLOW_POWER_CONTROL, ESPCUA_MCP_INCLUDE_IMAGE)` > `ESPCUA_CONFIG` > `.espcua.local.json` > `.espcua.json` > default (`espcua.local:80`).

## 2. MCP Tool Catalog (`espcua-mcp`)

| MCP Tool | Purpose | Key Args |
| :--- | :--- | :--- |
| `espcua_status` | Hardware, HDMI, ATX & resolved repo config telemetry | `lite` (bool, optional) |
| `espcua_screenshot` | Live HDMI frame + inline `image/jpeg` block | `quality` (`15..95`, default `80`, per-snapshot), `screenshot_out_file`, `include_image` |
| `espcua_click` / `espcua_move` | Absolute pixel click / cursor move | `x`, `y`, `button`, `count` |
| `espcua_drag` / `espcua_scroll` | Atomic drag-and-drop / wheel scroll | `x1`, `y1`, `x2`, `y2` / `delta`, `x`, `y` |
| `espcua_type_text` | Focus (optional `x`,`y`) and type ASCII text | `text`, `delay_ms`, `x`, `y` |
| `espcua_press_key` / `espcua_hotkey` | Single key or simultaneous shortcut chord | `key`, `down`, `modifiers` / `keys` |
| `espcua_run_steps` | Fail-fast batch + optional inline checkpoint JPEG | `steps`, `delay_ms`, `observe`, `settle_ms`, `quality` (`15..95`), `screenshot_out_file` |
| `espcua_video_config` | EDID switch, JPEG quality (`15..95`), HPD hotplug, USB reattach | `edid_profile`, `jpeg_quality`, `hotplug`, `usb_reattach` |
| `espcua_wifi` | Multi-profile NVS Wi-Fi & routerless Direct AP management | `action`, `ssid`, `password`, `open`, `save`, `enable` |
| `espcua_logs` | Incremental firmware diagnostic logs | `since` |
| `espcua_power` | ATX power telemetry & guarded control | `action`, `force` |

## 3. `run-steps` JSON Schema

Pass either a JSON array `[...]` (with CLI flags `--delay-ms`, `--observe`, `--settle-ms`) or an object `{"steps": [...], "delay_ms": 100, "observe": {"screenshot_out_file": "/abs/out.jpg", "settle_ms": 400}}` to `./.agents/skills/espcua-driver/scripts/espcua-driver run-steps` (or MCP `espcua_run_steps`). Execution stops immediately on the first failing step (`failed_step`) and still captures `observation` if requested.

Supported step `tool` entries:

| `tool` (aliases) | Required `args` | Optional `args` |
| :--- | :--- | :--- |
| `click` | `x`, `y` | `button` (`left`/`right`/`middle`), `count` (`1`/`2`) |
| `double_click` | `x`, `y` | `button` |
| `triple_click` | `x`, `y` | `button` |
| `right_click` | `x`, `y` | — |
| `move_cursor` (`move`) | `x`, `y` | — |
| `drag` | `x1`/`x`, `y1`/`y`, `x2`, `y2` | `button`, `steps` (`12`), `delay_ms` (`12`) |
| `scroll` | `delta` (or `wheel` / `dy`, clamped `-127..127`) | `x`, `y` (omit both to scroll in-place) |
| `type_text` (`type`) | `text` | `delay_ms` (`10`), `x`, `y` (clicks `(x, y)` first) |
| `press_key` (`press`) | `key` (`Enter`, `Escape`, `Tab`, `Shift`, `CapsLock`, `ArrowUp`/`Down`, `F1`–`F24`, `a`–`z`, etc.) | `down` (`true`/`false`), `modifiers` (`["ctrl","shift"]`) |
| `hotkey` | `keys` (e.g. `["ctrl","alt","t"]`, `["alt","f4"]`, `["ctrl","+"]`, `["super","r"]`) | — |
| `wait` (`sleep`) | — | `ms` / `duration_ms` (default `250`) |
| `get_desktop_state` | — | `screenshot_out_file` |
| `edid` | `profile` (`720p`/`1080p30`/`1080p50`/`1024x768`) | `wait_lock_sec` (`2.5`) |
| `jpeg_quality` (`quality`) | `quality` (`15..95`) | — |
| `hotplug` / `usb_reattach` | — | — |
| `power` | `action` (`status`, `on`, `click`, etc.) | `force` (`false`) |

## 4. Python SDK (`run_script` equivalent)

When an automation needs loops, polling, or conditional branching based on visual/telemetry checks, run one self-contained `python3` script from the repository root:

```python
import os
import sys

# Load the bundled zero-dependency package directly from this repo's skill directory:
sys.path.insert(0, os.path.abspath(".agents/skills/espcua-driver/scripts"))

from espcua import ESPCUADriver

# Auto-discovers .espcua.json / .espcua.local.json / env vars (defaults to espcua.local)
drv = ESPCUADriver.from_repo_config()
st = drv.get_status()
if not st["system"]["usb_mounted"]:
    drv.usb_reattach()

res = drv.run_steps(
    [
        {"tool": "hotkey", "args": {"keys": ["ctrl", "alt", "t"]}},
        {"tool": "wait", "args": {"ms": 1000}},
        {"tool": "type_text", "args": {"text": "echo ok\n"}},
    ],
    observe={"screenshot_out_file": "/tmp/espcua_term.jpg", "settle_ms": 400},
)
print(res)
```

## 5. Common Recipes

- **Wake a sleeping display cleanly**: send `press Shift` or `move` to `(100, 100)` + `wait 1500ms` rather than clicking blind coordinates.
- **Read tiny terminal text clearly**: raise JPEG quality temporarily (`quality 80`), take a screenshot, then lower back to `quality 45` for fluid interactive MJPEG streaming.
- **Switch resolution cleanly**: run `edid 720p`, wait for the returned `detected_resolution`, then take a fresh screenshot before issuing any pixel clicks (`edid` changes display geometry).
- **Enter UEFI / BIOS after cold power-on**: power on with `power on` (with explicit user authorization), wait ~1.5s, loop `press_key("F2")` / `press_key("Delete")` every 250ms while checking `get_desktop_state`.
- **Switch networks or enter offline AP mode**: use `wifi status` / `wifi scan` / `wifi connect <ssid> --password <pw>` or `wifi direct-ap on` (then target `192.168.4.1`).
- **Verify `usb_reattach` / `logs`**: inspect firmware event logs via `logs --since 0` if HDMI lock or HID attach behaves unexpectedly.
