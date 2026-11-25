"""Command-line interface (CLI) for ESPCUA IP-KVM driver."""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Optional

from espcua.adapter import ESPCUADriver, _is_mock_transport
from espcua.config import DEFAULT_HOST, DEFAULT_PORT, DEFAULT_TIMEOUT, load_repo_config, write_repo_config
from espcua.harnesses import (
    DEFAULT_PROJECT_HARNESSES,
    ensure_gitignore_entries,
    setup_project_harnesses,
    teardown_project_harnesses,
)
from espcua.mcp_server import serve_driver


def _find_git_repo() -> Optional[str]:
    cur = os.path.dirname(os.path.realpath(__file__))
    for _ in range(3):
        cur = os.path.dirname(cur)
        if not cur:
            break
        has_git = os.path.exists(os.path.join(cur, ".git"))
        has_pkg = os.path.isdir(os.path.join(cur, "espcua")) and (
            os.path.exists(os.path.join(cur, "pyproject.toml"))
            or os.path.exists(os.path.join(cur, "setup.py"))
        )
        if has_git and has_pkg:
            return cur
    return None


def _detect_isolated_tool_env(exec_path: str) -> Optional[str]:
    """Detects whether sys.executable lives inside a uv or pipx isolated tool environment."""
    parts = [p.lower() for p in os.path.normpath(exec_path or "").split(os.sep) if p]
    if "uv" in parts:
        return "uv"
    if "pipx" in parts:
        return "pipx"
    return None


def _run_tool_upgrade(tool: str) -> Optional[int]:
    exe = shutil.which(tool)
    if not exe:
        return None
    cmd = [exe, "tool", "upgrade", "espcua"] if tool == "uv" else [exe, "upgrade", "espcua"]
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False, timeout=60)
    except (OSError, subprocess.TimeoutExpired) as e:
        print(json.dumps({"status": "error", "method": tool, "error": str(e)}, indent=2))
        return 1
    out = ((proc.stdout or "") + ("\n" + proc.stderr if proc.stderr else "")).strip()
    if proc.returncode != 0:
        print(
            json.dumps(
                {
                    "status": "error",
                    "method": tool,
                    "error": out or f"{tool} upgrade failed with code {proc.returncode}",
                },
                indent=2,
            )
        )
        return 1
    print(json.dumps({"status": "ok", "method": tool, "output": out}, indent=2))
    return 0


def _run_self_update() -> int:
    repo_root = _find_git_repo()
    if not repo_root:
        detected_tool = _detect_isolated_tool_env(sys.executable or "")
        if detected_tool:
            rc = _run_tool_upgrade(detected_tool)
            if rc is not None:
                return rc
        print(
            json.dumps(
                {
                    "status": "error",
                    "error": "Not installed from a git clone; upgrade via: uv tool upgrade espcua",
                },
                indent=2,
            )
        )
        return 1

    git_env = dict(os.environ)
    git_env.setdefault("GIT_TERMINAL_PROMPT", "0")
    try:
        before = subprocess.run(
            ["git", "-C", repo_root, "rev-parse", "--short", "HEAD"],
            capture_output=True,
            text=True,
            check=False,
            timeout=15,
            env=git_env,
        ).stdout.strip()
        pull = subprocess.run(
            ["git", "-C", repo_root, "pull", "--ff-only"],
            capture_output=True,
            text=True,
            check=False,
            timeout=60,
            env=git_env,
        )
        after = subprocess.run(
            ["git", "-C", repo_root, "rev-parse", "--short", "HEAD"],
            capture_output=True,
            text=True,
            check=False,
            timeout=15,
            env=git_env,
        ).stdout.strip()
    except (OSError, subprocess.TimeoutExpired) as e:
        print(json.dumps({"status": "error", "repo": repo_root, "error": str(e)}, indent=2))
        return 1

    out = ((pull.stdout or "") + ("\n" + pull.stderr if pull.stderr else "")).strip()
    if pull.returncode != 0:
        print(
            json.dumps(
                {
                    "status": "error",
                    "repo": repo_root,
                    "before": before,
                    "after": after,
                    "error": out or f"git pull failed with code {pull.returncode}",
                },
                indent=2,
            )
        )
        return 1

    print(
        json.dumps(
            {
                "status": "ok",
                "repo": repo_root,
                "before": before,
                "after": after,
                "updated": bool(before and after and before != after),
                "output": out,
            },
            indent=2,
        )
    )
    return 0


def _build_sub_common_parser() -> argparse.ArgumentParser:
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--cwd", default=argparse.SUPPRESS, help="Directory used to discover .espcua.json / .espcua.local.json")
    common.add_argument("--host", default=argparse.SUPPRESS, help="ESP32-P4 IP/host (or ESPCUA_HOST / .espcua.local.json)")
    common.add_argument("--port", type=int, default=argparse.SUPPRESS, help="HTTP server port (or ESPCUA_PORT)")
    common.add_argument("--timeout", type=float, default=argparse.SUPPRESS, help="HTTP timeout in seconds")
    common.add_argument("--screen-width", type=int, default=argparse.SUPPRESS, help="Override target screen width")
    common.add_argument("--screen-height", type=int, default=argparse.SUPPRESS, help="Override target screen height")
    pwr_grp = common.add_mutually_exclusive_group()
    pwr_grp.add_argument(
        "--allow-power-control",
        dest="allow_power_control",
        action="store_true",
        default=argparse.SUPPRESS,
        help="Allow mutating ATX power/reset calls for this invocation",
    )
    pwr_grp.add_argument(
        "--no-power-control",
        dest="allow_power_control",
        action="store_false",
        default=argparse.SUPPRESS,
        help="Block mutating ATX power/reset calls unless --force-power is passed",
    )
    return common


def main(args: Optional[list[str]] = None) -> int:
    common = _build_sub_common_parser()
    parser = argparse.ArgumentParser(
        prog="espcua-driver",
        description="Command-line tool for controlling ESP32-P4 IP-KVM via CUA-Driver primitives.",
    )
    parser.add_argument(
        "--cwd",
        default=None,
        help="Working directory for discovering .espcua.json / .espcua.local.json",
    )
    parser.add_argument(
        "--host",
        default=None,
        help=f"ESP32-P4 IP/hostname (default: ESPCUA_HOST, repo config, or {DEFAULT_HOST})",
    )
    parser.add_argument(
        "--port",
        type=int,
        default=None,
        help=f"HTTP server port (default: ESPCUA_PORT, repo config, or {DEFAULT_PORT})",
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=None,
        help=f"HTTP timeout in seconds (default: ESPCUA_TIMEOUT, repo config, or {DEFAULT_TIMEOUT})",
    )
    parser.add_argument("--screen-width", type=int, default=None, help="Override target screen width")
    parser.add_argument("--screen-height", type=int, default=None, help="Override target screen height")
    top_pwr_grp = parser.add_mutually_exclusive_group()
    top_pwr_grp.add_argument(
        "--allow-power-control",
        dest="allow_power_control",
        action="store_true",
        default=None,
        help="Allow mutating ATX power/reset calls for this invocation",
    )
    top_pwr_grp.add_argument(
        "--no-power-control",
        dest="allow_power_control",
        action="store_false",
        help="Block mutating ATX power/reset calls unless --force-power is passed",
    )

    subparsers = parser.add_subparsers(dest="command", required=True, help="Command to execute")

    # screenshot / get_desktop_state / capture
    p_screen = subparsers.add_parser(
        "screenshot",
        aliases=["get_desktop_state", "capture"],
        parents=[common],
        help="Capture a desktop frame to file",
    )
    p_screen.add_argument("-o", "--output", default="desktop.jpg", help="Output file path (default: desktop.jpg)")
    p_screen.add_argument(
        "-q",
        "--quality",
        type=int,
        default=80,
        help="Per-snapshot JPEG quality 15..95 (default: 80; does not alter MJPEG stream quality)",
    )
    p_screen.add_argument("--json", action="store_true", help="Print JSON metadata instead of summary line")

    # click
    p_click = subparsers.add_parser("click", parents=[common], help="Mouse click at screen coordinates")
    p_click.add_argument("x", type=int, help="X pixel coordinate")
    p_click.add_argument("y", type=int, help="Y pixel coordinate")
    p_click.add_argument("--button", default="left", choices=["left", "right", "middle"], help="Mouse button")
    p_click.add_argument("--count", type=int, default=1, help="Click count (1=single, 2=double)")

    # double-click
    p_dbl = subparsers.add_parser(
        "double-click", aliases=["double_click"], parents=[common], help="Double-click at screen coordinates"
    )
    p_dbl.add_argument("x", type=int)
    p_dbl.add_argument("y", type=int)
    p_dbl.add_argument("--button", default="left", choices=["left", "right", "middle"])

    # right-click
    p_rclick = subparsers.add_parser(
        "right-click", aliases=["right_click"], parents=[common], help="Right-click at screen coordinates"
    )
    p_rclick.add_argument("x", type=int)
    p_rclick.add_argument("y", type=int)

    # move / move_cursor
    p_move = subparsers.add_parser(
        "move", aliases=["move_cursor"], parents=[common], help="Move cursor to screen coordinates"
    )
    p_move.add_argument("x", type=int, help="X pixel coordinate")
    p_move.add_argument("y", type=int, help="Y pixel coordinate")

    # drag
    p_drag = subparsers.add_parser("drag", parents=[common], help="Mouse drag gesture from (X1, Y1) to (X2, Y2)")
    p_drag.add_argument("x1", type=int)
    p_drag.add_argument("y1", type=int)
    p_drag.add_argument("x2", type=int)
    p_drag.add_argument("y2", type=int)
    p_drag.add_argument("--button", default="left", choices=["left", "right", "middle"])
    p_drag.add_argument("--steps", type=int, default=12)
    p_drag.add_argument("--delay-ms", type=int, default=12)

    # scroll
    p_scroll = subparsers.add_parser("scroll", parents=[common], help="Scroll mouse wheel")
    p_scroll.add_argument("delta", type=int, help="Wheel delta (-127..127)")
    p_scroll.add_argument("--x", type=int, default=None)
    p_scroll.add_argument("--y", type=int, default=None)

    # type / type_text
    p_type = subparsers.add_parser(
        "type", aliases=["type_text"], parents=[common], help="Type text string via USB Keyboard emulation"
    )
    p_type.add_argument("text", help="Text string to type")
    p_type.add_argument("--delay-ms", type=int, default=10, help="Inter-key delay in ms")
    p_type.add_argument("--x", type=int, default=None, help="Optional X coordinate to focus before typing")
    p_type.add_argument("--y", type=int, default=None, help="Optional Y coordinate to focus before typing")

    # press / press_key
    p_press = subparsers.add_parser(
        "press", aliases=["press_key"], parents=[common], help="Press single key (Enter, Escape, F1, etc.)"
    )
    p_press.add_argument("key", help="Key name to press")
    p_press.add_argument("--down", dest="down", action="store_true", default=None, help="Hold key down")
    p_press.add_argument("--up", dest="down", action="store_false", help="Release key up")
    p_press.add_argument("--mod", nargs="*", default=None, help="Optional modifier keys (ctrl, alt, shift, gui)")

    # hotkey
    p_hotkey = subparsers.add_parser("hotkey", parents=[common], help="Send hotkey combination")
    p_hotkey.add_argument("keys", nargs="+", help="Key names (e.g. ctrl alt delete)")

    # edid
    p_edid = subparsers.add_parser("edid", parents=[common], help="Switch C790 EDID resolution profile")
    p_edid.add_argument("profile", choices=["720p", "1080p30", "1080p50", "1024x768"])
    p_edid.add_argument("--no-wait", action="store_true", help="Do not wait for HDMI re-lock")

    # quality
    p_quality = subparsers.add_parser(
        "quality", aliases=["jpeg-quality", "jpeg_quality"], parents=[common], help="Set hardware JPEG quality (15..95)"
    )
    p_quality.add_argument("value", type=int, help="JPEG quality between 15 and 95")

    # hotplug
    subparsers.add_parser("hotplug", parents=[common], help="Pulse HDMI HPD to re-negotiate display")

    # usb-reattach
    subparsers.add_parser(
        "usb-reattach", aliases=["usb_reattach"], parents=[common], help="Trigger passive SE0 USB HID re-attach"
    )

    # power
    p_power = subparsers.add_parser("power", parents=[common], help="ATX Power and Reset Control")
    p_power.add_argument("action", choices=["on", "off", "click", "hold", "cycle", "reset", "status"])
    p_power.add_argument(
        "--force-power",
        action="store_true",
        help="Override repo allow_power_control=false guardrail for this call",
    )

    # status
    p_status = subparsers.add_parser("status", parents=[common], help="Get system, video, and ATX telemetry")
    p_status.add_argument("--lite", action="store_true", help="Use lightweight /api/v1/video/status?lite=1 query")

    # config
    p_cfg = subparsers.add_parser("config", parents=[common], help="Inspect or initialize repo-level ESPCUA config")
    cfg_sub = p_cfg.add_subparsers(dest="config_action", help="Config action (default: show)")
    cfg_sub.add_parser("show", parents=[common], help="Show resolved repo/env/CLI configuration and source files")
    p_cfg_init = cfg_sub.add_parser("init", parents=[common], help="Write .espcua.local.json (or --shared .espcua.json)")
    p_cfg_init.add_argument("--shared", action="store_true", help="Write shared .espcua.json instead of .espcua.local.json")
    p_cfg_init.add_argument("--force", action="store_true", help="Overwrite existing config file")
    cfg_img_grp = p_cfg_init.add_mutually_exclusive_group()
    cfg_img_grp.add_argument(
        "--inline-image",
        dest="mcp_include_image",
        action="store_true",
        default=None,
        help="Set mcp_include_image=true in generated config",
    )
    cfg_img_grp.add_argument(
        "--no-inline-image",
        dest="mcp_include_image",
        action="store_false",
        default=None,
        help="Set mcp_include_image=false in generated config (for text-only LLM harnesses)",
    )

    # setup (universal multi-harness repo-local setup / teardown)
    p_setup = subparsers.add_parser(
        "setup",
        parents=[common],
        help="Configure or remove repo-local skill & MCP mounts across AGY, Claude Code, Codex, DeepSeek dsh, and Cursor",
    )
    p_setup.add_argument(
        "--project",
        default=None,
        help="Target repository directory containing .agents/skills/espcua-driver (default: --cwd or current directory)",
    )
    p_setup.add_argument(
        "-H",
        "--harnesses",
        action="append",
        default=None,
        help=f"Comma-separated or repeatable harnesses: agy,claude,codex,dsh,cursor,all (default: {','.join(DEFAULT_PROJECT_HARNESSES)})",
    )
    p_setup.add_argument("--no-mcp", action="store_true", help="Mount skill aliases only without writing MCP configs")
    p_setup.add_argument("--copy", action="store_true", help="Copy skill aliases instead of creating relative symlinks")
    p_setup.add_argument("--gitignore", action="store_true", help="Append generated harness mount paths to .gitignore")
    p_setup.add_argument("--uninstall", action="store_true", help="Remove projected harness skill/MCP mounts from the repo")
    p_setup.add_argument(
        "--remove-local-config",
        action="store_true",
        help="With --uninstall: also remove .espcua.local.json",
    )
    setup_img_grp = p_setup.add_mutually_exclusive_group()
    setup_img_grp.add_argument(
        "--inline-image",
        dest="mcp_include_image",
        action="store_true",
        default=None,
        help="Enable inline image/jpeg blocks in .espcua.local.json",
    )
    setup_img_grp.add_argument(
        "--no-inline-image",
        dest="mcp_include_image",
        action="store_false",
        default=None,
        help="Disable inline image/jpeg blocks in .espcua.local.json (auto-saves JPEG paths for text-only models)",
    )

    # mcp
    p_mcp = subparsers.add_parser("mcp", parents=[common], help="Run zero-dependency stdio MCP server for this repository")
    mcp_img_grp = p_mcp.add_mutually_exclusive_group()
    mcp_img_grp.add_argument("--inline-image", dest="mcp_include_image", action="store_true", default=None)
    mcp_img_grp.add_argument("--no-inline-image", dest="mcp_include_image", action="store_false", default=None)

    # logs
    p_logs = subparsers.add_parser("logs", parents=[common], help="Fetch firmware runtime logs")
    p_logs.add_argument("--since", type=int, default=0, help="Fetch logs with seq > SINCE")

    # wifi
    p_wifi = subparsers.add_parser(
        "wifi",
        parents=[common],
        help="Manage runtime Wi-Fi profiles, SoftAP provisioning, and Direct AP mode",
    )
    wifi_sub = p_wifi.add_subparsers(dest="wifi_action", required=True, help="Wi-Fi action")

    wifi_sub.add_parser("status", parents=[common], help="Get current Wi-Fi / SoftAP status and saved profiles")
    wifi_sub.add_parser("scan", parents=[common], help="Scan nearby Wi-Fi networks")

    p_wifi_conn = wifi_sub.add_parser("connect", parents=[common], help="Connect to a Wi-Fi network")
    p_wifi_conn.add_argument("ssid", help="Target Wi-Fi SSID")
    pw_group = p_wifi_conn.add_mutually_exclusive_group()
    pw_group.add_argument("--password", default=None, help="Wi-Fi password (omit to reuse stored NVS password)")
    pw_group.add_argument("--open", action="store_true", help="Connect to an open (passwordless) network")
    p_wifi_conn.add_argument("--no-save", action="store_true", help="Do not persist credentials to NVS")

    p_wifi_add = wifi_sub.add_parser("add", parents=[common], help="Save a backup Wi-Fi profile to NVS")
    p_wifi_add.add_argument("ssid", help="Wi-Fi SSID to save")
    p_wifi_add.add_argument("--password", default="", help="Wi-Fi password (default: empty/open)")

    p_wifi_del = wifi_sub.add_parser(
        "delete", aliases=["rm", "remove"], parents=[common], help="Delete a saved Wi-Fi profile"
    )
    p_wifi_del.add_argument("ssid", help="Saved Wi-Fi SSID to remove")

    wifi_sub.add_parser("clear", parents=[common], help="Clear all saved Wi-Fi profiles from NVS")

    p_wifi_dap = wifi_sub.add_parser(
        "direct-ap",
        aliases=["direct_ap"],
        parents=[common],
        help="Toggle persistent routerless Direct AP mode (ESPCUA-Setup @ 192.168.4.1)",
    )
    p_wifi_dap.add_argument("state", type=str.lower, choices=["on", "off"], help="Enable (on) or disable (off)")

    wifi_sub.add_parser(
        "ap-portal",
        aliases=["ap_portal"],
        parents=[common],
        help="Start SoftAP provisioning portal (ESPCUA-Setup @ 192.168.4.1)",
    )

    # update / self-update
    subparsers.add_parser(
        "update",
        aliases=["self-update", "self_update"],
        parents=[common],
        help="Pull latest version when installed from a git clone",
    )

    # run-steps / run_steps
    p_steps = subparsers.add_parser(
        "run-steps",
        aliases=["run_steps"],
        parents=[common],
        help="Execute batch of CUA-Driver steps from JSON string or file",
    )
    p_steps.add_argument("steps", help="JSON array/object string or file path containing steps")
    p_steps.add_argument("--delay-ms", type=int, default=None, help="Inter-step delay in ms")
    p_steps.add_argument("--observe", default=None, help="Save end checkpoint screenshot to file")
    p_steps.add_argument("--settle-ms", type=int, default=None, help="Settle delay before observation capture")
    p_steps.add_argument(
        "--observe-quality",
        type=int,
        default=None,
        help="Per-snapshot JPEG quality 15..95 for --observe capture (default: 80)",
    )

    parsed = parser.parse_args(args)
    if parsed.command in ("update", "self-update", "self_update"):
        return _run_self_update()

    if (parsed.screen_width is None) != (parsed.screen_height is None):
        print("Error: --screen-width and --screen-height must be specified together", file=sys.stderr)
        return 1
    if parsed.screen_width is not None and (parsed.screen_width <= 0 or parsed.screen_height <= 0):
        print("Error: --screen-width and --screen-height must be positive integers", file=sys.stderr)
        return 1

    if parsed.command == "config" and getattr(parsed, "config_action", None) == "init":
        try:
            dest_path = write_repo_config(
                parsed.cwd or os.getcwd(),
                host=parsed.host or DEFAULT_HOST,
                port=parsed.port if parsed.port is not None else DEFAULT_PORT,
                timeout=parsed.timeout if parsed.timeout is not None else DEFAULT_TIMEOUT,
                allow_power_control=bool(parsed.allow_power_control) if parsed.allow_power_control is not None else False,
                mcp_include_image=getattr(parsed, "mcp_include_image", None),
                shared=bool(parsed.shared),
                overwrite=bool(parsed.force),
            )
            print(json.dumps({"status": "ok", "path": dest_path}, indent=2))
            return 0
        except Exception as e:
            print(f"Error: {e}", file=sys.stderr)
            return 1

    if parsed.command == "setup":
        target_proj = Path(parsed.project or parsed.cwd or os.getcwd()).expanduser().resolve()
        try:
            if parsed.uninstall:
                res_td = teardown_project_harnesses(
                    target_proj,
                    harnesses=parsed.harnesses,
                    remove_canonical_skill=False,
                    remove_local_config=bool(parsed.remove_local_config),
                )
                print(json.dumps(res_td, indent=2))
                return 0

            res_su = setup_project_harnesses(
                target_proj,
                harnesses=parsed.harnesses or DEFAULT_PROJECT_HARNESSES,
                enable_mcp=not bool(parsed.no_mcp),
                prefer_symlink=not bool(parsed.copy),
                gitignore_mounts=bool(parsed.gitignore),
            )
            wrote_cfg = None
            if (
                parsed.host is not None
                or parsed.port is not None
                or parsed.timeout is not None
                or parsed.allow_power_control is not None
                or parsed.mcp_include_image is not None
            ):
                wrote_cfg = write_repo_config(
                    str(target_proj),
                    host=parsed.host or DEFAULT_HOST,
                    port=parsed.port if parsed.port is not None else DEFAULT_PORT,
                    timeout=parsed.timeout if parsed.timeout is not None else DEFAULT_TIMEOUT,
                    allow_power_control=bool(parsed.allow_power_control) if parsed.allow_power_control is not None else False,
                    mcp_include_image=parsed.mcp_include_image,
                    shared=False,
                    overwrite=True,
                )
                ensure_gitignore_entries(target_proj, [".espcua.local.json"])
            if wrote_cfg:
                res_su["local_config"] = wrote_cfg
            print(json.dumps(res_su, indent=2))
            return 0
        except Exception as e:
            print(f"Error: {e}", file=sys.stderr)
            return 1

    try:
        cfg = load_repo_config(
            start_dir=parsed.cwd,
            host=parsed.host,
            port=parsed.port,
            timeout=parsed.timeout,
            screen_width=parsed.screen_width,
            screen_height=parsed.screen_height,
            allow_power_control=parsed.allow_power_control,
        )
    except Exception as e:
        print(f"Error: {e}", file=sys.stderr)
        return 1

    if parsed.command == "config":
        print(json.dumps(cfg, indent=2))
        return 0

    auto_sync = not (_is_mock_transport() and cfg["host"] == "127.0.0.1")
    driver = ESPCUADriver(
        host=cfg["host"],
        port=cfg["port"],
        timeout=cfg["timeout"],
        auto_sync_dims=auto_sync,
        allow_power_control=cfg["allow_power_control"],
    )
    driver.repo_config = cfg
    if cfg["screen_width"] is not None and cfg["screen_height"] is not None:
        driver.screen_width = cfg["screen_width"]
        driver.screen_height = cfg["screen_height"]
        driver._dims_synced = True

    if parsed.command == "mcp":
        return serve_driver(driver, default_include_image=getattr(parsed, "mcp_include_image", None))

    try:
        cmd = parsed.command
        if cmd in ("screenshot", "get_desktop_state", "capture"):
            res = driver.get_desktop_state(screenshot_out_file=parsed.output, quality=parsed.quality)
            if parsed.json or cmd == "get_desktop_state":
                print(json.dumps(res, indent=2))
            else:
                q_suffix = f", q={res['jpeg_quality']}" if "jpeg_quality" in res else ""
                print(
                    f"Captured screenshot saved to {parsed.output} "
                    f"({res['dimensions']['width']}x{res['dimensions']['height']}{q_suffix})"
                )
        elif cmd == "click":
            res = driver.click(parsed.x, parsed.y, button=parsed.button, count=parsed.count)
            print(json.dumps(res, indent=2))
        elif cmd in ("double-click", "double_click"):
            res = driver.double_click(parsed.x, parsed.y, button=parsed.button)
            print(json.dumps(res, indent=2))
        elif cmd in ("right-click", "right_click"):
            res = driver.right_click(parsed.x, parsed.y)
            print(json.dumps(res, indent=2))
        elif cmd in ("move", "move_cursor"):
            res = driver.move_cursor(parsed.x, parsed.y)
            print(json.dumps(res, indent=2))
        elif cmd == "drag":
            res = driver.drag(
                parsed.x1,
                parsed.y1,
                parsed.x2,
                parsed.y2,
                button=parsed.button,
                steps=parsed.steps,
                delay_ms=parsed.delay_ms,
            )
            print(json.dumps(res, indent=2))
        elif cmd == "scroll":
            res = driver.scroll(parsed.delta, x=parsed.x, y=parsed.y)
            print(json.dumps(res, indent=2))
        elif cmd in ("type", "type_text"):
            res = driver.type_text(parsed.text, delay_ms=parsed.delay_ms, x=parsed.x, y=parsed.y)
            print(json.dumps(res, indent=2))
        elif cmd in ("press", "press_key"):
            res = driver.press_key(parsed.key, down=parsed.down, modifiers=parsed.mod)
            print(json.dumps(res, indent=2))
        elif cmd == "hotkey":
            res = driver.hotkey(parsed.keys)
            print(json.dumps(res, indent=2))
        elif cmd == "edid":
            res = driver.set_edid(parsed.profile, wait_lock_sec=0.0 if parsed.no_wait else 2.5)
            print(json.dumps(res, indent=2))
        elif cmd in ("quality", "jpeg-quality", "jpeg_quality"):
            res = driver.set_jpeg_quality(parsed.value)
            print(json.dumps(res, indent=2))
        elif cmd == "hotplug":
            res = driver.hotplug()
            print(json.dumps(res, indent=2))
        elif cmd in ("usb-reattach", "usb_reattach"):
            res = driver.usb_reattach()
            print(json.dumps(res, indent=2))
        elif cmd == "power":
            res = driver.power(parsed.action, force=bool(parsed.force_power))
            print(json.dumps(res, indent=2))
        elif cmd == "status":
            print(json.dumps(driver.get_status(lite=bool(parsed.lite)), indent=2))
        elif cmd == "logs":
            print(json.dumps(driver.client.get_logs(since=parsed.since), indent=2))
        elif cmd == "wifi":
            wact = parsed.wifi_action
            if wact == "status":
                res = driver.wifi_status()
            elif wact == "scan":
                res = driver.wifi_scan()
            elif wact == "connect":
                pw = "" if parsed.open else parsed.password
                res = driver.wifi_connect(parsed.ssid, password=pw, save=not parsed.no_save)
            elif wact == "add":
                res = driver.wifi_add(parsed.ssid, password=parsed.password)
            elif wact in ("delete", "rm", "remove"):
                res = driver.wifi_delete(parsed.ssid)
            elif wact == "clear":
                res = driver.wifi_clear()
            elif wact in ("direct-ap", "direct_ap"):
                res = driver.wifi_direct_ap(parsed.state == "on")
            elif wact in ("ap-portal", "ap_portal"):
                res = driver.wifi_ap_portal()
            else:
                raise ValueError(f"Unknown wifi action: {wact}")
            print(json.dumps(res, indent=2))
        elif cmd in ("run-steps", "run_steps"):
            raw_txt = parsed.steps.lstrip()
            if raw_txt.startswith("[") or raw_txt.startswith("{"):
                raw_data = json.loads(parsed.steps)
            else:
                with open(parsed.steps, "r", encoding="utf-8") as f:
                    raw_data = json.load(f)

            delay_ms = 100
            observe = None
            settle_ms = 300
            if isinstance(raw_data, dict):
                if "steps" not in raw_data:
                    raise ValueError("JSON object passed to run-steps must contain a 'steps' list")
                steps_list = raw_data["steps"]
                delay_ms = int(raw_data.get("delay_ms", delay_ms))
                observe = raw_data.get("observe")
                settle_ms = int(raw_data.get("settle_ms", settle_ms))
            else:
                steps_list = raw_data

            if not isinstance(steps_list, list):
                raise ValueError("run-steps 'steps' must be a JSON array")

            if parsed.delay_ms is not None:
                delay_ms = parsed.delay_ms
            if parsed.settle_ms is not None:
                settle_ms = parsed.settle_ms
                if isinstance(observe, dict):
                    observe = dict(observe, settle_ms=settle_ms)
            if parsed.observe is not None:
                observe = {"screenshot_out_file": parsed.observe, "settle_ms": settle_ms}
            if parsed.observe_quality is not None and observe is not None and observe is not False:
                if isinstance(observe, str):
                    observe = {"screenshot_out_file": observe, "settle_ms": settle_ms, "quality": parsed.observe_quality}
                elif isinstance(observe, dict):
                    observe = dict(observe, quality=parsed.observe_quality)

            res = driver.run_steps(steps_list, delay_ms=delay_ms, observe=observe, settle_ms=settle_ms)
            print(json.dumps(res, indent=2))
            if res.get("status") != "ok" or any(not s.get("ok", False) for s in res.get("steps", [])):
                return 1
        return 0
    except Exception as e:
        print(f"Error: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
