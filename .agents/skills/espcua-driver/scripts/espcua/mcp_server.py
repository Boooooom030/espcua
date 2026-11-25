"""Zero-dependency repo-level MCP (Model Context Protocol) stdio server for ESPCUA IP-KVM."""

from __future__ import annotations

import argparse
import base64
import json
import os
import sys
import tempfile
import time
from typing import Any, BinaryIO, Optional

from espcua.adapter import ESPCUADriver

SERVER_NAME = "espcua-mcp"
SERVER_VERSION = "1.2.0"
DEFAULT_PROTOCOL_VERSION = "2025-03-26"
SUPPORTED_PROTOCOL_VERSIONS = {"2024-11-05", "2025-03-26", "2025-06-18"}

SERVER_INSTRUCTIONS = (
    "Hardware IP-KVM control for a physical computer attached to an ESP32-P4 + C790 KVM. "
    "Workflow: (1) call espcua_status to verify usb_mounted and video_sync_locked (check leds.caps_lock); "
    "(2) call espcua_screenshot to inspect the display and visually ground exact pixel (x, y) coordinates "
    "(never guess coordinates; on localized OSes check taskbar IME indicators before typing ASCII); "
    "(3) batch deterministic actions with espcua_run_steps(observe=true) to minimize round-trips and verify "
    "outcomes visually from the returned checkpoint JPEG; (4) never call mutating espcua_power actions or OS "
    "shutdown/restart controls unless explicitly authorized by the user."
)


def _tool_definitions() -> list[dict[str, Any]]:
    return [
        {
            "name": "espcua_status",
            "description": (
                "Inspect ESPCUA IP-KVM hardware telemetry (USB HID mount status, keyboard LEDs, "
                "HDMI sync lock, detected resolution, JPEG quality, ATX power state, and resolved repo config)."
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "lite": {
                        "type": "boolean",
                        "description": "Use lightweight /api/v1/video/status?lite=1 polling (skips slow I2C register dump).",
                        "default": False,
                    }
                },
                "additionalProperties": False,
            },
            "annotations": {"readOnlyHint": True, "idempotentHint": True, "openWorldHint": False},
        },
        {
            "name": "espcua_screenshot",
            "description": (
                "Capture a live HDMI JPEG frame from the physical target machine. Returns dimensions, "
                "ATX power state, and an inline base64 JPEG image so multimodal models can ground pixel coordinates."
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "quality": {
                        "type": "integer",
                        "minimum": 15,
                        "maximum": 95,
                        "default": 80,
                        "description": "Per-snapshot hardware JPEG quality 15..95 (default 80; does not alter ongoing MJPEG stream quality).",
                    },
                    "screenshot_out_file": {
                        "type": "string",
                        "description": "Optional local path to also save the captured JPEG file.",
                    },
                    "include_image": {
                        "type": "boolean",
                        "default": True,
                        "description": "Include base64 JPEG image content block in the response (default true).",
                    },
                },
                "additionalProperties": False,
            },
            "annotations": {"readOnlyHint": True, "openWorldHint": False},
        },
        {
            "name": "espcua_click",
            "description": "Click (or double/right click) at pixel coordinates (x, y) in the current HDMI resolution.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "x": {"type": "integer", "description": "X pixel coordinate."},
                    "y": {"type": "integer", "description": "Y pixel coordinate."},
                    "button": {
                        "type": "string",
                        "enum": ["left", "right", "middle"],
                        "default": "left",
                    },
                    "count": {
                        "type": "integer",
                        "minimum": 1,
                        "maximum": 2,
                        "default": 1,
                        "description": "1 for single click, 2 for double click.",
                    },
                },
                "required": ["x", "y"],
                "additionalProperties": False,
            },
            "annotations": {"readOnlyHint": False, "destructiveHint": False, "openWorldHint": False},
        },
        {
            "name": "espcua_move",
            "description": "Move the USB absolute pointer to pixel coordinates (x, y) without clicking.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "x": {"type": "integer"},
                    "y": {"type": "integer"},
                },
                "required": ["x", "y"],
                "additionalProperties": False,
            },
            "annotations": {"readOnlyHint": False, "destructiveHint": False, "openWorldHint": False},
        },
        {
            "name": "espcua_drag",
            "description": "Execute an atomic mouse drag-and-drop gesture from (x1, y1) to (x2, y2).",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "x1": {"type": "integer"},
                    "y1": {"type": "integer"},
                    "x2": {"type": "integer"},
                    "y2": {"type": "integer"},
                    "button": {"type": "string", "enum": ["left", "right", "middle"], "default": "left"},
                    "steps": {"type": "integer", "minimum": 2, "default": 12},
                    "delay_ms": {"type": "integer", "minimum": 1, "default": 12},
                },
                "required": ["x1", "y1", "x2", "y2"],
                "additionalProperties": False,
            },
            "annotations": {"readOnlyHint": False, "destructiveHint": False, "openWorldHint": False},
        },
        {
            "name": "espcua_scroll",
            "description": "Scroll the mouse wheel (-127..127; negative scrolls down), optionally at (x, y).",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "delta": {"type": "integer", "minimum": -127, "maximum": 127},
                    "x": {"type": "integer", "description": "Optional X coordinate (must pair with y)."},
                    "y": {"type": "integer", "description": "Optional Y coordinate (must pair with x)."},
                },
                "required": ["delta"],
                "additionalProperties": False,
            },
            "annotations": {"readOnlyHint": False, "destructiveHint": False, "openWorldHint": False},
        },
        {
            "name": "espcua_type_text",
            "description": "Type ASCII text via USB HID keyboard emulation, optionally clicking (x, y) first to focus.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "text": {"type": "string", "description": "Text to type (supports \\n and \\t)."},
                    "delay_ms": {"type": "integer", "minimum": 1, "default": 10},
                    "x": {"type": "integer", "description": "Optional focus X coordinate."},
                    "y": {"type": "integer", "description": "Optional focus Y coordinate."},
                },
                "required": ["text"],
                "additionalProperties": False,
            },
            "annotations": {"readOnlyHint": False, "destructiveHint": False, "openWorldHint": False},
        },
        {
            "name": "espcua_press_key",
            "description": "Press, hold (down=true), or release (down=false) a single key (Enter, Escape, Tab, Shift, CapsLock, F1-F24, ArrowUp, etc.).",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "key": {"type": "string"},
                    "down": {"type": "boolean", "description": "Omit for tap; true to hold; false to release."},
                    "modifiers": {
                        "type": "array",
                        "items": {"type": "string"},
                        "description": "Optional modifier keys (ctrl, shift, alt, gui).",
                    },
                },
                "required": ["key"],
                "additionalProperties": False,
            },
            "annotations": {"readOnlyHint": False, "destructiveHint": False, "openWorldHint": False},
        },
        {
            "name": "espcua_hotkey",
            "description": "Send a simultaneous keyboard shortcut chord (e.g. ['ctrl', 'alt', 't'], ['win', 'r'], ['alt', 'f4']).",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "keys": {
                        "type": "array",
                        "items": {"type": "string"},
                        "minItems": 1,
                    }
                },
                "required": ["keys"],
                "additionalProperties": False,
            },
            "annotations": {"readOnlyHint": False, "destructiveHint": False, "openWorldHint": False},
        },
        {
            "name": "espcua_run_steps",
            "description": (
                "Execute a fail-fast batch of HID/wait/video steps in one call and optionally capture "
                "a post-action checkpoint JPEG (returned inline as an image block)."
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "steps": {
                        "type": "array",
                        "items": {
                            "type": "object",
                            "properties": {
                                "tool": {"type": "string"},
                                "args": {"type": "object"},
                            },
                            "required": ["tool"],
                        },
                        "description": (
                            "List of step objects: click, double_click, triple_click, right_click, move, drag, "
                            "scroll, type_text, press_key, hotkey, wait, edid, jpeg_quality, hotplug, usb_reattach, power."
                        ),
                    },
                    "delay_ms": {"type": "integer", "minimum": 0, "default": 100},
                    "observe": {
                        "type": "boolean",
                        "default": True,
                        "description": "Capture an observation screenshot after running steps (default true).",
                    },
                    "settle_ms": {"type": "integer", "minimum": 0, "default": 300},
                    "screenshot_out_file": {
                        "type": "string",
                        "description": "Optional path to save the observation JPEG.",
                    },
                    "quality": {
                        "type": "integer",
                        "minimum": 15,
                        "maximum": 95,
                        "default": 80,
                        "description": "Per-snapshot hardware JPEG quality 15..95 for the observation screenshot (default 80).",
                    },
                    "include_image": {
                        "type": "boolean",
                        "default": True,
                        "description": "Return the observation JPEG inline as an MCP image block (default true).",
                    },
                },
                "required": ["steps"],
                "additionalProperties": False,
            },
            "annotations": {"readOnlyHint": False, "destructiveHint": False, "openWorldHint": False},
        },
        {
            "name": "espcua_video_config",
            "description": "Configure C790 HDMI/USB parameters: switch EDID profile, adjust hardware JPEG quality (15..95), pulse HDMI HPD hotplug, or trigger USB HID SE0 reattach.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "edid_profile": {
                        "type": "string",
                        "enum": ["720p", "1080p30", "1080p50", "1024x768"],
                    },
                    "wait_lock_sec": {"type": "number", "minimum": 0, "default": 2.5},
                    "jpeg_quality": {"type": "integer", "minimum": 15, "maximum": 95},
                    "hotplug": {"type": "boolean"},
                    "usb_reattach": {"type": "boolean"},
                },
                "additionalProperties": False,
            },
            "annotations": {"readOnlyHint": False, "destructiveHint": False, "openWorldHint": False},
        },
        {
            "name": "espcua_wifi",
            "description": "Inspect or manage ESPCUA Wi-Fi STA profiles, scan nearby APs, toggle routerless Direct AP mode (ESPCUA-Setup @ 192.168.4.1), or launch SoftAP provisioning.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "action": {
                        "type": "string",
                        "enum": ["status", "scan", "connect", "add", "delete", "clear", "direct_ap", "ap_portal"],
                    },
                    "ssid": {"type": "string", "description": "Required for connect, add, delete."},
                    "password": {
                        "type": "string",
                        "description": "Optional Wi-Fi password (omit on connect to reuse stored NVS credentials).",
                    },
                    "open": {
                        "type": "boolean",
                        "default": False,
                        "description": "Set true on connect to join an open/passwordless SSID.",
                    },
                    "save": {"type": "boolean", "default": True, "description": "Persist credentials to NVS on connect."},
                    "enable": {"type": "boolean", "description": "Required for direct_ap action."},
                },
                "required": ["action"],
                "additionalProperties": False,
            },
            "annotations": {"readOnlyHint": False, "destructiveHint": False, "openWorldHint": False},
        },
        {
            "name": "espcua_logs",
            "description": "Fetch incremental firmware diagnostic logs from /api/v1/logs.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "since": {"type": "integer", "minimum": 0, "default": 0},
                },
                "additionalProperties": False,
            },
            "annotations": {"readOnlyHint": True, "openWorldHint": False},
        },
        {
            "name": "espcua_power",
            "description": (
                "Query ATX power status ('status') or trigger ATX power/reset actions ('on', 'off', 'click', 'hold', 'cycle', 'reset'). "
                "Mutating actions are blocked when repo config sets allow_power_control=false unless force=true."
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "action": {
                        "type": "string",
                        "enum": ["status", "on", "off", "click", "hold", "cycle", "reset"],
                    },
                    "force": {
                        "type": "boolean",
                        "default": False,
                        "description": "Explicitly override repo allow_power_control=false guardrail (use only when user authorized).",
                    },
                },
                "required": ["action"],
                "additionalProperties": False,
            },
            "annotations": {"readOnlyHint": False, "destructiveHint": True, "openWorldHint": False},
        },
    ]


class ESPCUAMCPServer:
    """In-process and stdio JSON-RPC 2.0 MCP server backed by an ESPCUADriver instance."""

    def __init__(self, driver: ESPCUADriver, default_include_image: Optional[bool] = None):
        self.driver = driver
        if default_include_image is not None:
            self.default_include_image = bool(default_include_image)
        elif driver.repo_config and driver.repo_config.get("mcp_include_image") is not None:
            self.default_include_image = bool(driver.repo_config["mcp_include_image"])
        else:
            self.default_include_image = True
        self._tools = _tool_definitions()
        self._tool_names = {t["name"] for t in self._tools}

    def _resolve_include_image_and_path(
        self,
        args: dict[str, Any],
        default_basename: str,
    ) -> tuple[bool, Optional[str]]:
        raw_inc = args.get("include_image")
        inc = self.default_include_image if raw_inc is None else bool(raw_inc)
        out_file = args.get("screenshot_out_file")
        if not inc and not out_file:
            safe_host = "".join(c if c.isalnum() or c in ".-_" else "_" for c in self.driver.client.host)
            out_file = os.path.join(
                tempfile.gettempdir(),
                f"espcua_{safe_host}_{self.driver.client.port}_{default_basename}.jpg",
            )
        return inc, out_file

    @staticmethod
    def _json_result(req_id: Any, result: dict[str, Any]) -> dict[str, Any]:
        return {"jsonrpc": "2.0", "id": req_id, "result": result}

    @staticmethod
    def _json_error(req_id: Any, code: int, message: str, data: Any = None) -> dict[str, Any]:
        err: dict[str, Any] = {"code": code, "message": message}
        if data is not None:
            err["data"] = data
        return {"jsonrpc": "2.0", "id": req_id, "error": err}

    @staticmethod
    def _text_block(payload: Any) -> dict[str, str]:
        text = payload if isinstance(payload, str) else json.dumps(payload, indent=2, ensure_ascii=False)
        return {"type": "text", "text": text}

    @staticmethod
    def _jpeg_block(jpeg_bytes: bytes) -> dict[str, str]:
        return {
            "type": "image",
            "data": base64.b64encode(jpeg_bytes).decode("ascii"),
            "mimeType": "image/jpeg",
        }

    def _call_tool(self, name: str, args: dict[str, Any]) -> dict[str, Any]:
        drv = self.driver
        if name == "espcua_status":
            res = drv.get_status(lite=bool(args.get("lite", False)))
            if drv.repo_config is not None:
                res["config"] = {
                    "host": drv.client.host,
                    "port": drv.client.port,
                    "allow_power_control": drv.allow_power_control,
                    "mcp_include_image": self.default_include_image,
                    "config_files": drv.repo_config.get("config_files", []),
                }
            return {"content": [self._text_block(res)], "isError": False}

        if name == "espcua_screenshot":
            quality = int(args.get("quality", 80))
            include_image, out_file = self._resolve_include_image_and_path(args, "latest")
            jpeg_bytes, meta = drv.capture_frame(screenshot_out_file=out_file, quality=quality)
            meta["bytes"] = len(jpeg_bytes)
            content: list[dict[str, str]] = [self._text_block(meta)]
            if include_image:
                content.append(self._jpeg_block(jpeg_bytes))
            return {"content": content, "isError": False}

        if name == "espcua_click":
            res = drv.click(
                int(args["x"]),
                int(args["y"]),
                button=str(args.get("button", "left")),
                count=int(args.get("count", 1)),
            )
            return {"content": [self._text_block(res)], "isError": False}

        if name == "espcua_move":
            res = drv.move_cursor(int(args["x"]), int(args["y"]))
            return {"content": [self._text_block(res)], "isError": False}

        if name == "espcua_drag":
            res = drv.drag(
                int(args["x1"]),
                int(args["y1"]),
                int(args["x2"]),
                int(args["y2"]),
                button=str(args.get("button", "left")),
                steps=int(args.get("steps", 12)),
                delay_ms=int(args.get("delay_ms", 12)),
            )
            return {"content": [self._text_block(res)], "isError": False}

        if name == "espcua_scroll":
            x = args.get("x")
            y = args.get("y")
            res = drv.scroll(
                int(args["delta"]),
                x=int(x) if x is not None else None,
                y=int(y) if y is not None else None,
            )
            return {"content": [self._text_block(res)], "isError": False}

        if name == "espcua_type_text":
            x = args.get("x")
            y = args.get("y")
            res = drv.type_text(
                str(args["text"]),
                delay_ms=int(args.get("delay_ms", 10)),
                x=int(x) if x is not None else None,
                y=int(y) if y is not None else None,
            )
            return {"content": [self._text_block(res)], "isError": False}

        if name == "espcua_press_key":
            down = args.get("down")
            mods = args.get("modifiers")
            res = drv.press_key(str(args["key"]), down=down, modifiers=mods)
            return {"content": [self._text_block(res)], "isError": False}

        if name == "espcua_hotkey":
            keys = args["keys"]
            if not isinstance(keys, list) or not keys:
                raise ValueError("'keys' must be a non-empty list of key names")
            res = drv.hotkey([str(k) for k in keys])
            return {"content": [self._text_block(res)], "isError": False}

        if name == "espcua_run_steps":
            steps = args["steps"]
            if not isinstance(steps, list):
                raise ValueError("'steps' must be an array of step objects")
            delay_ms = int(args.get("delay_ms", 100))
            observe = bool(args.get("observe", True))
            settle_ms = int(args.get("settle_ms", 300))
            obs_quality = int(args.get("quality", 80))
            include_image, out_file = self._resolve_include_image_and_path(args, "observe")

            res = drv.run_steps(steps, delay_ms=delay_ms, observe=False, settle_ms=0)
            jpeg_bytes: Optional[bytes] = None
            obs_failed = False

            if observe:
                if settle_ms > 0:
                    time.sleep(settle_ms / 1000.0)
                try:
                    jpeg_bytes, obs_meta = drv.capture_frame(screenshot_out_file=out_file, quality=obs_quality)
                    obs_meta["bytes"] = len(jpeg_bytes)
                    res["observation"] = obs_meta
                except Exception as e:
                    obs_failed = True
                    res["status"] = "error"
                    res["observation"] = {
                        "status": "error",
                        "error": str(e),
                        "screenshot_out_file": out_file,
                    }

            is_err = res.get("status") != "ok" or obs_failed
            content = [self._text_block(res)]
            if jpeg_bytes is not None and include_image:
                content.append(self._jpeg_block(jpeg_bytes))
            return {"content": content, "isError": is_err}

        if name == "espcua_video_config":
            results: dict[str, Any] = {}
            did_any = False
            if "edid_profile" in args and args["edid_profile"] is not None:
                results["edid"] = drv.set_edid(
                    str(args["edid_profile"]),
                    wait_lock_sec=float(args.get("wait_lock_sec", 2.5)),
                )
                did_any = True
            if "jpeg_quality" in args and args["jpeg_quality"] is not None:
                results["jpeg_quality"] = drv.set_jpeg_quality(args["jpeg_quality"])
                did_any = True
            if args.get("hotplug") is True:
                results["hotplug"] = drv.hotplug()
                did_any = True
            if args.get("usb_reattach") is True:
                results["usb_reattach"] = drv.usb_reattach()
                did_any = True
            if not did_any:
                raise ValueError(
                    "espcua_video_config requires at least one of: edid_profile, jpeg_quality, hotplug, usb_reattach"
                )
            return {"content": [self._text_block({"status": "ok", "results": results})], "isError": False}

        if name == "espcua_wifi":
            act = str(args["action"]).strip().lower()
            if act == "status":
                res = drv.wifi_status()
            elif act == "scan":
                res = drv.wifi_scan()
            elif act == "connect":
                ssid = args.get("ssid")
                if not ssid:
                    raise ValueError("'ssid' is required for wifi connect")
                pw = "" if args.get("open") else args.get("password")
                res = drv.wifi_connect(str(ssid), password=pw, save=bool(args.get("save", True)))
            elif act == "add":
                ssid = args.get("ssid")
                if not ssid:
                    raise ValueError("'ssid' is required for wifi add")
                res = drv.wifi_add(str(ssid), password=str(args.get("password") or ""))
            elif act == "delete":
                ssid = args.get("ssid")
                if not ssid:
                    raise ValueError("'ssid' is required for wifi delete")
                res = drv.wifi_delete(str(ssid))
            elif act == "clear":
                res = drv.wifi_clear()
            elif act == "direct_ap":
                if "enable" not in args or not isinstance(args["enable"], bool):
                    raise ValueError("'enable' boolean is required for wifi direct_ap")
                res = drv.wifi_direct_ap(args["enable"])
            elif act == "ap_portal":
                res = drv.wifi_ap_portal()
            else:
                raise ValueError(f"Unsupported wifi action: {act!r}")
            return {"content": [self._text_block(res)], "isError": False}

        if name == "espcua_logs":
            res = drv.client.get_logs(since=int(args.get("since", 0)))
            return {"content": [self._text_block(res)], "isError": False}

        if name == "espcua_power":
            res = drv.power(str(args["action"]), force=bool(args.get("force", False)))
            return {"content": [self._text_block(res)], "isError": False}

        raise KeyError(f"Unknown tool: {name}")

    def handle_message(self, msg: Any) -> Optional[dict[str, Any]]:
        """Handles one decoded JSON-RPC 2.0 message and returns a response dict (or None for notifications)."""
        if not isinstance(msg, dict):
            return self._json_error(None, -32600, "Invalid Request: expected JSON object")

        req_id = msg.get("id")
        is_notification = "id" not in msg
        method = msg.get("method")
        if not isinstance(method, str):
            if is_notification:
                return None
            return self._json_error(req_id, -32600, "Invalid Request: missing string 'method'")

        params = msg.get("params")
        if params is None:
            params = {}
        elif not isinstance(params, dict):
            if is_notification:
                return None
            return self._json_error(req_id, -32602, "Invalid params: expected object")

        if method == "notifications/initialized" or method.startswith("notifications/"):
            return None

        if method == "initialize":
            req_ver = params.get("protocolVersion")
            if isinstance(req_ver, str) and (req_ver in SUPPORTED_PROTOCOL_VERSIONS or req_ver.startswith("202")):
                proto_ver = req_ver
            else:
                proto_ver = DEFAULT_PROTOCOL_VERSION
            return self._json_result(
                req_id,
                {
                    "protocolVersion": proto_ver,
                    "capabilities": {"tools": {"listChanged": False}},
                    "serverInfo": {"name": SERVER_NAME, "version": SERVER_VERSION},
                    "instructions": SERVER_INSTRUCTIONS,
                },
            )

        if method == "ping":
            return self._json_result(req_id, {})

        if method == "tools/list":
            return self._json_result(req_id, {"tools": self._tools})

        if method == "resources/list":
            return self._json_result(req_id, {"resources": []})

        if method == "prompts/list":
            return self._json_result(req_id, {"prompts": []})

        if method == "tools/call":
            tool_name = params.get("name")
            if not isinstance(tool_name, str) or tool_name not in self._tool_names:
                return self._json_error(req_id, -32602, f"Unknown tool: {tool_name!r}")
            tool_args = params.get("arguments")
            if tool_args is None:
                tool_args = {}
            elif not isinstance(tool_args, dict):
                return self._json_error(req_id, -32602, "Tool 'arguments' must be a JSON object")
            try:
                call_res = self._call_tool(tool_name, tool_args)
            except Exception as e:
                call_res = {"content": [self._text_block(f"Error: {e}")], "isError": True}
            return self._json_result(req_id, call_res)

        if is_notification:
            return None
        return self._json_error(req_id, -32601, f"Method not found: {method}")

    @staticmethod
    def _read_framed_message(stream: BinaryIO) -> tuple[Optional[bytes], str]:
        """Reads either newline-delimited JSON or Content-Length framed JSON from stream."""
        while True:
            line = stream.readline()
            if not line:
                return None, "jsonl"
            stripped = line.strip()
            if not stripped:
                continue

            # Support LSP-style Content-Length framing if a legacy client uses it
            lower = stripped.lower()
            if lower.startswith(b"content-length:"):
                try:
                    length = int(stripped.split(b":", 1)[1].strip())
                except ValueError:
                    return stripped, "jsonl"
                while True:
                    hdr = stream.readline()
                    if not hdr or hdr in (b"\r\n", b"\n"):
                        break
                body = stream.read(length) if length > 0 else b""
                return body, "content-length"

            return stripped, "jsonl"

    @staticmethod
    def _write_framed_message(stream: BinaryIO, payload: dict[str, Any], framing: str) -> None:
        encoded = json.dumps(payload, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
        if framing == "content-length":
            header = f"Content-Length: {len(encoded)}\r\n\r\n".encode("ascii")
            stream.write(header)
            stream.write(encoded)
        else:
            stream.write(encoded + b"\n")
        stream.flush()

    def serve(self, stdin: Optional[BinaryIO] = None, stdout: Optional[BinaryIO] = None) -> int:
        """Runs the blocking stdio JSON-RPC loop until EOF."""
        in_stream = sys.stdin.buffer if stdin is None else stdin
        out_stream = sys.stdout.buffer if stdout is None else stdout

        while True:
            raw, framing = self._read_framed_message(in_stream)
            if raw is None:
                return 0
            try:
                msg = json.loads(raw.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError) as e:
                resp = self._json_error(None, -32700, f"Parse error: {e}")
                self._write_framed_message(out_stream, resp, framing)
                continue

            if isinstance(msg, list):
                responses = []
                for item in msg:
                    r = self.handle_message(item)
                    if r is not None:
                        responses.append(r)
                if responses:
                    self._write_framed_message(out_stream, responses, framing)  # type: ignore[arg-type]
                continue

            resp = self.handle_message(msg)
            if resp is not None:
                self._write_framed_message(out_stream, resp, framing)


def serve_driver(driver: ESPCUADriver, default_include_image: Optional[bool] = None) -> int:
    """Starts the stdio MCP server using an already-configured ESPCUADriver."""
    return ESPCUAMCPServer(driver, default_include_image=default_include_image).serve()


def main(args: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        prog=SERVER_NAME,
        description="Zero-dependency repo-level stdio MCP server for ESPCUA hardware IP-KVM.",
    )
    parser.add_argument("--cwd", default=None, help="Working directory for .espcua.json / .espcua.local.json lookup")
    parser.add_argument("--host", default=None, help="Override ESP32-P4 IP or hostname (default: repo config or espcua.local)")
    parser.add_argument("--port", type=int, default=None, help="Override HTTP server port")
    parser.add_argument("--timeout", type=float, default=None, help="Override HTTP timeout in seconds")
    parser.add_argument("--screen-width", type=int, default=None, help="Override target screen width")
    parser.add_argument("--screen-height", type=int, default=None, help="Override target screen height")
    pwr_grp = parser.add_mutually_exclusive_group()
    pwr_grp.add_argument(
        "--allow-power-control",
        dest="allow_power_control",
        action="store_true",
        default=None,
        help="Allow mutating ATX power/reset calls",
    )
    pwr_grp.add_argument(
        "--no-power-control",
        dest="allow_power_control",
        action="store_false",
        help="Block mutating ATX power/reset calls unless force=true",
    )
    img_grp = parser.add_mutually_exclusive_group()
    img_grp.add_argument(
        "--inline-image",
        dest="mcp_include_image",
        action="store_true",
        default=None,
        help="Include inline image/jpeg blocks in MCP responses (default)",
    )
    img_grp.add_argument(
        "--no-inline-image",
        dest="mcp_include_image",
        action="store_false",
        default=None,
        help="Omit inline image/jpeg blocks and auto-save screenshots to disk (for text-only LLM harnesses)",
    )

    parsed = parser.parse_args(args)
    try:
        driver = ESPCUADriver.from_repo_config(
            cwd=parsed.cwd,
            host=parsed.host,
            port=parsed.port,
            timeout=parsed.timeout,
            screen_width=parsed.screen_width,
            screen_height=parsed.screen_height,
            auto_sync_dims=True,
            allow_power_control=parsed.allow_power_control,
        )
    except Exception as e:
        sys.stderr.write(f"Error initializing {SERVER_NAME}: {e}\n")
        return 1

    return serve_driver(driver, default_include_image=parsed.mcp_include_image)


if __name__ == "__main__":
    raise SystemExit(main())
