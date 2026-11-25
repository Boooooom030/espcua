# Agent Installation Guide (`espcua-driver`)

> **Target Audience**: AI coding agents (**Antigravity / AGY**, **Claude Code**, **OpenAI Codex**, **DeepSeek Harness `dsh`**, **Cursor**, etc.) asked by a user to install or configure ESPCUA in a workspace.  
> **Runtime Requirements**: Python >= 3.8 standard library only (**zero third-party pip packages required**).

---

## Mandatory Agent Guardrails

1. **Default to Repo-Local Isolation (`--project <TARGET_REPO>`)**:
   - **NEVER** write to `~/.local`, `~/.gemini`, `~/.claude`, `~/.codex`, `~/.dsh`, or `~/.agents` unless the user explicitly asks for a **global** machine-wide installation.
2. **Power Safety Default**:
   - Always keep `"allow_power_control": false` (the default) unless the user explicitly authorizes ATX motherboard power/reset control (`--allow-power-control`).
3. **Preserve Existing Configs**:
   - Never overwrite `<TARGET_REPO>/.mcp.json`, `<TARGET_REPO>/.codex/config.toml`, or `<TARGET_REPO>/.gitignore` by hand; always use `install.py` / `install.sh` or `espcua-driver setup`, which merge entries surgically and preserve existing servers/settings.
4. **Never Commit Per-Machine Configs**:
   - `<TARGET_REPO>/.espcua.local.json` holds machine-specific KVM host/IP overrides and must remain in `.gitignore` (handled automatically by the installer).

---

## Step 1: Resolve Parameters Before Running

Determine these 4 values from the user's request (do not invent unrequested flags):

| Parameter | How to Decide | Default |
| :--- | :--- | :--- |
| `<TARGET_REPO>` | Absolute path of the repository where the agent will operate the KVM target | Current workspace root |
| `--host <HOST>` | IP or mDNS hostname of the ESP32-P4 IP-KVM (`192.168.4.1` if connected to `ESPCUA-Setup` Direct AP) | `espcua.local` |
| `--harnesses <LIST>` | Comma-separated list from `agy,claude,codex,dsh,cursor,all`. Use the user's active harness(es), or omit to mount all 4 primary harnesses (`agy,claude,codex,dsh`). | `agy,claude,codex,dsh` |
| `--no-inline-image` | Pass **ONLY** when the active model/endpoint is **text-only** (e.g., `deepseek-chat`, `deepseek-reasoner`) and rejects MCP `image/jpeg` blocks. Omit for multimodal models (Gemini, Claude, GPT/Codex, DeepSeek-VL). | Omitted (`mcp_include_image=true`) |

---

## Step 2: Execute Repo-Local Installation

### Case A — Installing into `<TARGET_REPO>` from GitHub or a local `espcua-driver` clone / bundle

**macOS / Linux:**
```bash
TMP_ESPCUA=$(mktemp -d)
git clone --depth 1 https://github.com/chnzzh/espcua-driver.git "$TMP_ESPCUA/espcua-driver"

"$TMP_ESPCUA/espcua-driver/install.sh" \
  --project "<TARGET_REPO>" \
  --mcp \
  --host "<HOST>"

rm -rf "$TMP_ESPCUA"
```

**Windows (PowerShell):**
```powershell
$Tmp = Join-Path $env:TEMP ("espcua_" + [guid]::NewGuid().ToString("N"))
git clone --depth 1 https://github.com/chnzzh/espcua-driver.git $Tmp
python "$Tmp\install.py" --project "<TARGET_REPO>" --mcp --host "<HOST>"
Remove-Item -Recurse -Force $Tmp
```

*Optional flags to append when requested:*
- Specific harness(es) only: `--harnesses agy` / `--harnesses claude,codex` / `--harnesses all`
- Text-only LLM mode (auto-saves JPEGs to disk & omits base64 image blocks): `--no-inline-image`
- Keep generated harness files out of git status in third-party repos: `--gitignore-mounts`

### Case B — `<TARGET_REPO>` already contains `.agents/skills/espcua-driver/`

Do **not** re-clone; project harness mounts directly with the bundled zero-dependency CLI:

```bash
cd "<TARGET_REPO>"
python3 ./.agents/skills/espcua-driver/scripts/espcua-driver setup --host "<HOST>"
```

---

## Step 3: Verify the Installation

Run these two checks from `<TARGET_REPO>`:

```bash
# 1. Offline config resolution check (must show .espcua.local.json and allow_power_control: false)
python3 ./.agents/skills/espcua-driver/scripts/espcua-driver config show

# 2. Live hardware preflight (run if the ESPCUA device is powered and reachable on the LAN)
python3 ./.agents/skills/espcua-driver/scripts/espcua-driver status --lite
```

Expected repo-local layout (100% portable relative paths, zero global modifications):

| Harness | Skill Path | Repo-Local MCP Config |
| :--- | :--- | :--- |
| **Antigravity (AGY)** | `.agents/skills/espcua-driver/` | `.agents/plugins/espcua-driver/{plugin.json, mcp_config.json}` |
| **Claude Code** | `.claude/skills/espcua-driver` *(symlink/copy)* | `.mcp.json` (`mcpServers.espcua`) |
| **OpenAI Codex** | `.agents/skills/espcua-driver/` | `.codex/config.toml` (`[mcp_servers.espcua]`) |
| **DeepSeek (`dsh`)** | `.dsh/skills/espcua-driver` & `.agents/skills/espcua-driver/` | `.dsh/mcp.json` + `.dsh/cordis.espcua.yml` |
| **Cursor** *(`--harnesses cursor`/`all`)* | `.agents/skills/espcua-driver/` | `.cursor/mcp.json` (`mcpServers.espcua`) |

---

## Step 4: Tell the User How to Activate in Their Harness

Report concisely which files were created and mention the activation note for their harness:

- **Antigravity (AGY)**: Workspace plugin `.agents/plugins/espcua-driver` is discovered automatically; refresh **Additional Options (`...`) > MCP Servers** or start a new chat turn to call `espcua-driver_espcua_*` tools.
- **Claude Code**: Run `claude` in `<TARGET_REPO>` and approve the project-scoped `espcua` server from `.mcp.json` when prompted (check with `claude mcp get espcua`).
- **OpenAI Codex**: Ensure `<TARGET_REPO>` is marked trusted by Codex so `.codex/config.toml` is loaded (check with `codex mcp get espcua`).
- **DeepSeek Harness (`dsh`)**: Project-scoped MCP loaders read `.dsh/mcp.json`; if using profile-scoped `@deepseek-ai/dsh-mcp-client`, merge `.dsh/cordis.espcua.yml` into `~/.dsh/profiles/<profile>/cordis.patch.yml`.

---

## Uninstall / Clean Rollback

To cleanly remove all projected harness configs and skills from `<TARGET_REPO>` without disturbing unrelated MCP servers or settings:

```bash
# If .agents/skills/espcua-driver is still present (keeps canonical skill unless using install.py):
python3 ./.agents/skills/espcua-driver/scripts/espcua-driver setup --harnesses all --uninstall --remove-local-config

# Or full removal (including .agents/skills/espcua-driver) via install.py / install.sh:
./install.sh --project "<TARGET_REPO>" --mcp --harnesses all --uninstall --remove-local-config
```

---

## Optional: Machine-Wide Global Skill & CLI Install

**Only** run if the user explicitly requests global installation across all projects:

```bash
./install.sh --all    # Installs global CLI (~/.local/bin/espcua-driver, espcua-mcp) + skills into ~/.gemini, ~/.claude, ~/.codex, ~/.dsh, ~/.agents
./install.sh --uninstall
```
