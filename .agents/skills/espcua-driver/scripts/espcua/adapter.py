"""ESPCUADriver: High-level CUA-Driver compatible adapter for ESP32-P4 IP-KVM."""

from __future__ import annotations

import json
import os
import tempfile
import time
import urllib.request
from typing import Any, Optional

from espcua.client import ESPCUAClient
from espcua.config import DEFAULT_HOST, load_repo_config
from espcua.keymap import (
    KEYBOARD_MOD_LALT,
    KEYBOARD_MOD_LCTRL,
    KEYBOARD_MOD_LGUI,
    KEYBOARD_MOD_LSHIFT,
    name_to_hid,
    parse_hotkey,
    split_chord_tokens,
)

# Keys natively recognized by firmware parse_key_name() in kvm_network.c
_FIRMWARE_NATIVE_KEYS = {
    "enter", "return", "escape", "esc", "backspace", "tab", "space",
    "delete", "del", "insert", "home", "end", "pageup", "pagedown",
    "right", "left", "down", "up",
    "capslock", "caps_lock", "caps",
    "numlock", "num_lock", "num",
    "scrolllock", "scroll_lock", "scrl",
    "printscreen", "prtsc", "pause",
    "contextmenu", "menu", "apps",
    "ctrl", "control", "alt", "shift", "gui", "win", "cmd",
    "f1", "f2", "f3", "f4", "f5", "f6", "f7", "f8", "f9", "f10", "f11", "f12",
}

# Aliases normalized to firmware-recognized names when using native press/hotkey
_FIRMWARE_KEY_CANONICAL = {
    "bksp": "backspace",
    "back_space": "backspace",
    "spacebar": "space",
    "print_screen": "printscreen",
    "sysrq": "printscreen",
    "break": "pause",
    "ins": "insert",
    "page_up": "pageup",
    "pgup": "pageup",
    "page_down": "pagedown",
    "pgdn": "pagedown",
    "arrowright": "right",
    "arrow_right": "right",
    "arrowleft": "left",
    "arrow_left": "left",
    "arrowdown": "down",
    "arrow_down": "down",
    "arrowup": "up",
    "arrow_up": "up",
    "context_menu": "contextmenu",
    "lctrl": "ctrl",
    "left_ctrl": "ctrl",
    "lshift": "shift",
    "left_shift": "shift",
    "lalt": "alt",
    "left_alt": "alt",
    "option": "alt",
    "loption": "alt",
    "left_option": "alt",
    "opt": "alt",
    "lopt": "alt",
    "lgui": "win",
    "left_gui": "win",
    "lwin": "win",
    "left_win": "win",
    "lcmd": "cmd",
    "left_cmd": "cmd",
    "command": "cmd",
    "super": "win",
    "lsuper": "win",
    "left_super": "win",
    "windows": "win",
    "meta": "win",
    "lmeta": "win",
    "left_meta": "win",
}

_CHAR_TO_FIRMWARE_SPECIAL = {
    " ": "space",
    "\n": "enter",
    "\r": "enter",
    "\t": "tab",
    "\b": "backspace",
}


def _is_mock_transport() -> bool:
    """Returns True when urllib.request.urlopen is patched by unittest.mock."""
    return type(urllib.request.urlopen).__module__.startswith("unittest.mock")


def _normalize_firmware_key(key: str) -> Optional[str]:
    """Returns a key string natively understood by firmware parse_key_name(), or None."""
    if len(key) == 1:
        if key in _CHAR_TO_FIRMWARE_SPECIAL:
            return _CHAR_TO_FIRMWARE_SPECIAL[key]
        if ("a" <= key <= "z") or ("A" <= key <= "Z") or ("0" <= key <= "9"):
            return key
        return None
    norm = key.strip().lower()
    if norm in _FIRMWARE_KEY_CANONICAL:
        return _FIRMWARE_KEY_CANONICAL[norm]
    if norm in _FIRMWARE_NATIVE_KEYS:
        return key.strip()
    if len(norm) == 1 and (("a" <= norm <= "z") or ("0" <= norm <= "9")):
        return key.strip()
    return None


def _mod_mask_to_firmware_list(mod_mask: int) -> Optional[list[str]]:
    """Converts a left-modifier bitmask into firmware's modifiers array, or None if right-mods used."""
    if mod_mask & 0xF0:
        return None
    mods: list[str] = []
    if mod_mask & KEYBOARD_MOD_LCTRL:
        mods.append("ctrl")
    if mod_mask & KEYBOARD_MOD_LSHIFT:
        mods.append("shift")
    if mod_mask & KEYBOARD_MOD_LALT:
        mods.append("alt")
    if mod_mask & KEYBOARD_MOD_LGUI:
        mods.append("gui")
    return mods


class ESPCUADriver:
    """Provides high-level methods matching CUA-Driver and LLM agent conventions."""

    def __init__(
        self,
        host: str = DEFAULT_HOST,
        port: int = 80,
        timeout: float = 5.0,
        auto_sync_dims: bool = False,
        allow_power_control: Optional[bool] = None,
    ):
        self.client = ESPCUAClient(host=host, port=port, timeout=timeout)
        self.screen_width = 1920
        self.screen_height = 1080
        self._dims_synced = False
        self._auto_sync_dims = auto_sync_dims
        self.allow_power_control: Optional[bool] = allow_power_control
        self.repo_config: Optional[dict[str, Any]] = None
        if auto_sync_dims:
            self._dims_synced = self._load_dims_cache()

    @classmethod
    def from_repo_config(
        cls,
        cwd: Optional[str] = None,
        *,
        host: Optional[str] = None,
        port: Optional[int] = None,
        timeout: Optional[float] = None,
        screen_width: Optional[int] = None,
        screen_height: Optional[int] = None,
        auto_sync_dims: bool = True,
        allow_power_control: Optional[bool] = None,
    ) -> "ESPCUADriver":
        """Constructs an ESPCUADriver using repo-level `.espcua.json` / `.espcua.local.json` discovery."""
        cfg = load_repo_config(
            start_dir=cwd,
            host=host,
            port=port,
            timeout=timeout,
            screen_width=screen_width,
            screen_height=screen_height,
            allow_power_control=allow_power_control,
        )
        eff_auto_sync = auto_sync_dims and not (_is_mock_transport() and cfg["host"] == "127.0.0.1")
        drv = cls(
            host=cfg["host"],
            port=cfg["port"],
            timeout=cfg["timeout"],
            auto_sync_dims=eff_auto_sync,
            allow_power_control=cfg["allow_power_control"],
        )
        drv.repo_config = cfg
        if cfg["screen_width"] is not None and cfg["screen_height"] is not None:
            drv.screen_width = cfg["screen_width"]
            drv.screen_height = cfg["screen_height"]
            drv._dims_synced = True
        return drv

    def _dims_cache_path(self) -> str:
        safe = "".join(c if c.isalnum() or c in ".-_" else "_" for c in self.client.host)
        uid_tag = f"_{os.getuid()}" if hasattr(os, "getuid") else ""
        return os.path.join(tempfile.gettempdir(), f"espcua_dims{uid_tag}_{safe}_{self.client.port}.json")

    def _should_persist_dims_cache(self) -> bool:
        return not (_is_mock_transport() and self.client.host == "127.0.0.1")

    def _save_dims_cache(self, width: int, height: int) -> None:
        if width <= 64 or height <= 64 or not self._should_persist_dims_cache():
            return
        try:
            with open(self._dims_cache_path(), "w", encoding="utf-8") as f:
                json.dump({"width": int(width), "height": int(height)}, f)
        except Exception:
            pass

    def _load_dims_cache(self) -> bool:
        if not self._should_persist_dims_cache():
            return False
        try:
            with open(self._dims_cache_path(), "r", encoding="utf-8") as f:
                data = json.load(f)
            w = int(data.get("width") or 0)
            h = int(data.get("height") or 0)
            if w > 64 and h > 64:
                self.screen_width = w
                self.screen_height = h
                return True
        except Exception:
            pass
        return False

    def sync_dimensions(self) -> tuple[int, int]:
        """Queries live detected HDMI resolution and updates/caches screen dimensions."""
        vid = self.client.get_video_status()
        det = vid.get("detected_resolution") or {}
        w = int(det.get("width") or 0)
        h = int(det.get("height") or 0)
        if w > 64 and h > 64:
            self.screen_width = w
            self.screen_height = h
            self._dims_synced = True
            self._save_dims_cache(w, h)
        return self.screen_width, self.screen_height

    def _ensure_dims(self) -> None:
        if self._auto_sync_dims and not self._dims_synced:
            try:
                self.sync_dimensions()
            except Exception:
                pass

    def normalize_coordinates(self, x: int, y: int) -> tuple[int, int]:
        """Maps target pixel coordinates (X, Y) to normalized absolute HID pointer coordinates (0..32767)."""
        w = max(1, self.screen_width)
        h = max(1, self.screen_height)

        # Clamping
        cx = max(0, min(x, w))
        cy = max(0, min(y, h))

        abs_x = int((cx * 32767) / w)
        abs_y = int((cy * 32767) / h)

        return min(32767, max(0, abs_x)), min(32767, max(0, abs_y))

    def capture_frame(
        self,
        screenshot_out_file: Optional[str] = None,
        quality: Optional[int] = 80,
    ) -> tuple[bytes, dict[str, Any]]:
        """Captures a fresh HDMI JPEG frame and returns ``(jpeg_bytes, metadata_dict)``.

        Updates cached screen dimensions from headers and optionally writes the JPEG to disk.
        """
        jpeg_bytes, headers = self.client.capture(quality=quality)

        # Update detected dimensions if valid (>64x64)
        w_hdr = headers.get("X-Video-Width") or headers.get("x-video-width")
        h_hdr = headers.get("X-Video-Height") or headers.get("x-video-height")
        q_hdr = headers.get("X-JPEG-Quality") or headers.get("x-jpeg-quality")
        updated_from_hdr = False
        if w_hdr and h_hdr:
            try:
                w = int(w_hdr)
                h = int(h_hdr)
                if w > 64 and h > 64:
                    self.screen_width = w
                    self.screen_height = h
                    self._dims_synced = True
                    updated_from_hdr = True
                    self._save_dims_cache(w, h)
            except (ValueError, TypeError):
                pass
        if not updated_from_hdr and self._auto_sync_dims:
            try:
                self.sync_dimensions()
            except Exception:
                pass

        if screenshot_out_file:
            parent_dir = os.path.dirname(os.path.abspath(screenshot_out_file))
            if parent_dir:
                os.makedirs(parent_dir, exist_ok=True)
            with open(screenshot_out_file, "wb") as f:
                f.write(jpeg_bytes)

        atx_info = {}
        try:
            atx_info = self.client.get_atx_status()
        except Exception:
            pass

        out: dict[str, Any] = {
            "target": {"kind": "desktop", "display_id": "primary"},
            "dimensions": {"width": self.screen_width, "height": self.screen_height},
            "screenshot_out_file": screenshot_out_file,
            "power_state": atx_info.get("power_state", "unknown"),
            "status": "ok",
        }
        if q_hdr:
            try:
                parsed_q = int(q_hdr)
                if parsed_q > 0:
                    out["jpeg_quality"] = parsed_q
            except (ValueError, TypeError):
                pass
        if "connected" in atx_info:
            out["atx_connected"] = atx_info["connected"]
        return jpeg_bytes, out

    def get_desktop_state(
        self,
        screenshot_out_file: Optional[str] = None,
        quality: Optional[int] = 80,
    ) -> dict[str, Any]:
        """Emulates CUA-Driver's get_desktop_state by capturing a fresh HDMI video frame.

        Returns target metadata, dimensions, power state, and optionally saves the screenshot.
        """
        _, out = self.capture_frame(screenshot_out_file=screenshot_out_file, quality=quality)
        return out

    def click(self, x: int, y: int, button: str = "left", count: int = 1) -> dict[str, Any]:
        """Sends pixel-grounded mouse click using Absolute Pointer coordinates."""
        self._ensure_dims()
        action = "click" if count <= 1 else "double_click"
        payload = {
            "mode": "absolute",
            "action": action,
            "x": x,
            "y": y,
            "screen_width": self.screen_width,
            "screen_height": self.screen_height,
            "button": button,
        }
        return self.client.send_mouse(payload)

    def double_click(self, x: int, y: int, button: str = "left") -> dict[str, Any]:
        """Convenience method for double clicking at (x, y)."""
        return self.click(x, y, button=button, count=2)

    def right_click(self, x: int, y: int) -> dict[str, Any]:
        """Convenience method for right clicking at (x, y)."""
        return self.click(x, y, button="right", count=1)

    def move_cursor(self, x: int, y: int) -> dict[str, Any]:
        """Moves cursor to pixel (x, y) via Absolute Pointer."""
        self._ensure_dims()
        payload = {
            "mode": "absolute",
            "action": "move",
            "x": x,
            "y": y,
            "screen_width": self.screen_width,
            "screen_height": self.screen_height,
        }
        return self.client.send_mouse(payload)

    def drag(
        self,
        x1: int,
        y1: int,
        x2: int,
        y2: int,
        button: str = "left",
        steps: int = 12,
        delay_ms: int = 12,
    ) -> dict[str, Any]:
        """Executes an atomic drag-and-drop gesture from (x1, y1) to (x2, y2) via firmware HID."""
        self._ensure_dims()
        payload = {
            "mode": "absolute",
            "action": "drag",
            "x": x1,
            "y": y1,
            "x2": x2,
            "y2": y2,
            "screen_width": self.screen_width,
            "screen_height": self.screen_height,
            "button": button,
            "steps": max(2, steps),
            "delay_ms": max(1, delay_ms),
        }
        return self.client.send_mouse(payload)

    def scroll(self, delta: int, x: Optional[int] = None, y: Optional[int] = None) -> dict[str, Any]:
        """Scrolls mouse wheel by delta units (+127..-127), optionally moving to (x, y) first."""
        if (x is None) != (y is None):
            raise ValueError("Both x and y must be provided together for positioned scroll")
        clamped_delta = max(-127, min(127, int(delta)))
        if x is not None and y is not None:
            self._ensure_dims()
            payload: dict[str, Any] = {
                "mode": "absolute",
                "action": "scroll",
                "x": x,
                "y": y,
                "wheel": clamped_delta,
                "screen_width": self.screen_width,
                "screen_height": self.screen_height,
            }
        else:
            payload = {
                "mode": "relative",
                "action": "scroll",
                "dx": 0,
                "dy": 0,
                "wheel": clamped_delta,
            }
        return self.client.send_mouse(payload)

    def press_key(
        self,
        key: str,
        down: Optional[bool] = None,
        modifiers: Optional[list[str]] = None,
    ) -> dict[str, Any]:
        """Presses, holds, or releases a single key."""
        if down is True:
            action = "down"
        elif down is False:
            action = "up"
        else:
            action = "press"

        if action == "up":
            return self.client.send_keyboard({"action": "up", "key": key})

        kc, key_mod = name_to_hid(key)
        if kc == 0 and key_mod == 0:
            raise ValueError(f"Unsupported key: {key!r}")

        extra_mod = 0
        if modifiers:
            for m in modifiers:
                _, m_mod = name_to_hid(m)
                if m_mod == 0:
                    raise ValueError(f"Unsupported modifier: {m!r}")
                extra_mod |= m_mod

        total_mod = key_mod | extra_mod
        fw_key = _normalize_firmware_key(key)
        fw_extra_mods = _mod_mask_to_firmware_list(extra_mod)

        if fw_key is not None and fw_extra_mods is not None and (key_mod & 0xF0) == 0:
            payload: dict[str, Any] = {"action": action, "key": fw_key}
            if fw_extra_mods:
                payload["modifiers"] = fw_extra_mods
            return self.client.send_keyboard(payload)

        fw_total_mods = _mod_mask_to_firmware_list(total_mod)
        if fw_total_mods is not None:
            payload = {"action": action, "key": kc}
            if fw_total_mods:
                payload["modifiers"] = fw_total_mods
            return self.client.send_keyboard(payload)

        raw_keys = [kc] if kc > 0 else []
        if action == "down":
            return self.client.send_keyboard({"action": "raw", "modifiers": total_mod, "keycodes": raw_keys})
        try:
            self.client.send_keyboard({"action": "raw", "modifiers": total_mod, "keycodes": raw_keys})
            if not _is_mock_transport():
                time.sleep(0.03)
        finally:
            res = self.client.send_keyboard({"action": "up"})
        return res

    def hotkey(self, keys: list[str]) -> dict[str, Any]:
        """Sends simultaneous hotkey combinations (e.g. ['ctrl', 'alt', 'del'], ['ctrl', '+'])."""
        tokens = split_chord_tokens(keys)
        if not tokens:
            raise ValueError("hotkey requires at least one key")

        fw_tokens: list[str] = []
        all_fw_native = True
        for tok in tokens:
            kc, mod = name_to_hid(tok)
            if kc == 0 and mod == 0:
                raise ValueError(f"Unsupported key in hotkey: {tok!r}")
            fw_tok = _normalize_firmware_key(tok)
            if fw_tok is None or (mod & 0xF0) != 0:
                all_fw_native = False
            else:
                fw_tokens.append(fw_tok)

        if all_fw_native:
            return self.client.send_keyboard({"action": "hotkey", "keys": fw_tokens})

        keycodes, combined_mod = parse_hotkey(tokens)
        fw_mods = _mod_mask_to_firmware_list(combined_mod)
        if len(keycodes) <= 1 and fw_mods is not None:
            payload: dict[str, Any] = {
                "action": "press",
                "key": keycodes[0] if keycodes else 0,
                "hold_ms": 100,
            }
            if fw_mods:
                payload["modifiers"] = fw_mods
            return self.client.send_keyboard(payload)

        try:
            self.client.send_keyboard({"action": "raw", "modifiers": combined_mod, "keycodes": keycodes})
            if not _is_mock_transport():
                time.sleep(0.05)
        finally:
            res = self.client.send_keyboard({"action": "up"})
        return res

    def type_text(
        self,
        text: str,
        delay_ms: int = 10,
        x: Optional[int] = None,
        y: Optional[int] = None,
    ) -> dict[str, Any]:
        """Types string of text via USB HID Keyboard emulation, optionally focusing (x, y) first."""
        if (x is None) != (y is None):
            raise ValueError("Both x and y must be provided together to focus before typing")
        if x is not None and y is not None:
            self.click(x, y, button="left")
            if not _is_mock_transport():
                time.sleep(0.08)
        payload = {"action": "type", "text": text, "delay_ms": delay_ms}
        return self.client.send_keyboard(payload)

    def power(self, action: str, force: bool = False) -> dict[str, Any]:
        """ATX Motherboard power management.

        Supported actions: 'on', 'off', 'click', 'hold', 'cycle', 'reset', 'status'.
        When ``allow_power_control`` is explicitly ``False`` (e.g. via repo config),
        all mutating actions are blocked unless ``force=True`` is supplied.
        """
        act = action.strip().lower()
        if act == "status":
            return self.client.get_atx_status()
        if act not in ("click", "hold", "on", "off", "cycle", "reset"):
            raise ValueError(f"Unsupported power action: {action}")
        if self.allow_power_control is False and not force:
            raise PermissionError(
                f"ATX power action {act!r} is disabled by repo config (allow_power_control=false). "
                "Set allow_power_control=true in .espcua.local.json or pass force=True / --force-power."
            )
        if act == "reset":
            return self.client.send_reset()
        return self.client.send_power(act)

    def set_jpeg_quality(self, quality: int) -> dict[str, Any]:
        """Dynamically updates hardware JPEG encoder quality (15..95)."""
        return self.client.set_jpeg_quality(quality)

    def set_edid(self, profile: str, wait_lock_sec: float = 2.5) -> dict[str, Any]:
        """Switches active C790 EDID profile ('720p', '1080p30', '1080p50', '1024x768')."""
        res = self.client.set_video_config({"edid_profile": profile})
        if wait_lock_sec > 0:
            deadline = time.monotonic() + wait_lock_sec
            time.sleep(min(0.6, wait_lock_sec))
            while time.monotonic() < deadline:
                try:
                    vid = self.client.get_video_status()
                    det = vid.get("detected_resolution") or {}
                    w = int(det.get("width") or 0)
                    h = int(det.get("height") or 0)
                    if vid.get("video_sync_locked") and w > 64 and h > 64:
                        self.screen_width = w
                        self.screen_height = h
                        self._dims_synced = True
                        self._save_dims_cache(w, h)
                        break
                except Exception:
                    pass
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    break
                time.sleep(min(0.4, remaining))
            res["detected_resolution"] = {"width": self.screen_width, "height": self.screen_height}
        return res

    def hotplug(self) -> dict[str, Any]:
        """Pulses HDMI HPD low/high to trigger target EDID re-read."""
        return self.client.set_video_config({"hotplug": True})

    def usb_reattach(self) -> dict[str, Any]:
        """Simulates physical USB HID cable replug via passive SE0."""
        return self.client.set_video_config({"usb_reattach": True})

    @staticmethod
    def _validate_wifi_ssid(ssid: str) -> str:
        if not isinstance(ssid, str):
            raise ValueError("Wi-Fi SSID must be a string")
        raw_len = len(ssid.encode("utf-8"))
        if raw_len < 1 or raw_len > 32:
            raise ValueError("Wi-Fi SSID must be between 1 and 32 UTF-8 bytes")
        return ssid

    @staticmethod
    def _validate_wifi_password(password: str) -> str:
        if not isinstance(password, str):
            raise ValueError("Wi-Fi password must be a string")
        if len(password.encode("utf-8")) > 64:
            raise ValueError("Wi-Fi password must be at most 64 UTF-8 bytes")
        return password

    def wifi_status(self) -> dict[str, Any]:
        """Returns current Wi-Fi STA/AP mode, connection state, mDNS host, and saved NVS profiles."""
        return self.client.get_wifi_status()

    def wifi_scan(self) -> dict[str, Any]:
        """Scans nearby Wi-Fi access points and returns signal/security metadata."""
        return self.client.scan_wifi()

    def wifi_connect(
        self,
        ssid: str,
        password: Optional[str] = None,
        save: bool = True,
    ) -> dict[str, Any]:
        """Connects asynchronously to a Wi-Fi SSID (omits password when None to reuse stored NVS credentials)."""
        clean_ssid = self._validate_wifi_ssid(ssid)
        payload: dict[str, Any] = {
            "action": "connect",
            "ssid": clean_ssid,
            "save": bool(save),
        }
        if password is not None:
            payload["password"] = self._validate_wifi_password(password)
        return self.client.configure_wifi(payload)

    def wifi_add(self, ssid: str, password: str = "") -> dict[str, Any]:
        """Saves or updates a Wi-Fi profile in NVS without immediately switching networks."""
        clean_ssid = self._validate_wifi_ssid(ssid)
        clean_pw = self._validate_wifi_password(password)
        return self.client.configure_wifi({"action": "add", "ssid": clean_ssid, "password": clean_pw})

    def wifi_delete(self, ssid: str) -> dict[str, Any]:
        """Deletes a saved Wi-Fi profile from NVS by SSID."""
        clean_ssid = self._validate_wifi_ssid(ssid)
        return self.client.configure_wifi({"action": "delete", "ssid": clean_ssid})

    def wifi_clear(self) -> dict[str, Any]:
        """Clears all saved Wi-Fi profiles from NVS."""
        return self.client.configure_wifi({"action": "clear"})

    def wifi_direct_ap(self, enable: bool) -> dict[str, Any]:
        """Enables or disables persistent Direct AP mode (ESPCUA-Setup @ 192.168.4.1 for routerless KVM)."""
        return self.client.configure_wifi({"action": "direct_ap", "enable": bool(enable)})

    def wifi_ap_portal(self) -> dict[str, Any]:
        """Starts the open SoftAP provisioning portal (ESPCUA-Setup @ 192.168.4.1)."""
        return self.client.configure_wifi({"action": "ap_portal"})

    def get_status(self, lite: bool = False) -> dict[str, Any]:
        """Returns combined system, video, and ATX status telemetry."""
        sys_res = self.client.get_system_status()
        vid_res = self.client.get_video_status(lite=lite)
        atx_res = self.power("status")
        det = vid_res.get("detected_resolution") or {}
        w = int(det.get("width") or 0)
        h = int(det.get("height") or 0)
        if w > 64 and h > 64:
            self.screen_width = w
            self.screen_height = h
            self._dims_synced = True
            self._save_dims_cache(w, h)
        return {"system": sys_res, "video": vid_res, "atx": atx_res}

    def run_steps(
        self,
        steps: list[dict[str, Any]],
        delay_ms: int = 100,
        observe: Any = None,
        settle_ms: int = 300,
    ) -> dict[str, Any]:
        """Executes a batch of CUA-Driver tool actions fail-fast, with optional end observation."""
        results: list[dict[str, Any]] = []
        failed_step: Optional[int] = None
        for idx, step in enumerate(steps):
            tool = step.get("tool") if isinstance(step, dict) else None
            try:
                if not isinstance(step, dict):
                    raise ValueError(f"Step {idx} must be a JSON object")
                args = step.get("args") or {}
                if not isinstance(args, dict):
                    raise ValueError(f"Step {idx} 'args' must be an object")

                if tool == "click":
                    res = self.click(args["x"], args["y"], args.get("button", "left"), args.get("count", 1))
                elif tool == "double_click":
                    res = self.double_click(args["x"], args["y"], args.get("button", "left"))
                elif tool == "triple_click":
                    self.double_click(args["x"], args["y"], args.get("button", "left"))
                    if not _is_mock_transport():
                        time.sleep(0.03)
                    res = self.click(args["x"], args["y"], button=args.get("button", "left"), count=1)
                elif tool == "right_click":
                    res = self.right_click(args["x"], args["y"])
                elif tool in ("move_cursor", "move"):
                    res = self.move_cursor(args["x"], args["y"])
                elif tool == "drag":
                    sx = args["x1"] if "x1" in args else args["x"]
                    sy = args["y1"] if "y1" in args else args["y"]
                    res = self.drag(
                        sx,
                        sy,
                        args["x2"],
                        args["y2"],
                        args.get("button", "left"),
                        args.get("steps", 12),
                        args.get("delay_ms", 12),
                    )
                elif tool == "scroll":
                    if "delta" in args:
                        delta = int(args["delta"])
                    elif "wheel" in args:
                        delta = int(args["wheel"])
                    elif "dy" in args:
                        delta = -int(args["dy"])
                    else:
                        raise KeyError("delta")
                    res = self.scroll(delta, args.get("x"), args.get("y"))
                elif tool in ("type_text", "type"):
                    res = self.type_text(
                        args["text"],
                        args.get("delay_ms", 10),
                        x=args.get("x"),
                        y=args.get("y"),
                    )
                elif tool in ("press_key", "press"):
                    res = self.press_key(args["key"], args.get("down"), modifiers=args.get("modifiers"))
                elif tool == "hotkey":
                    res = self.hotkey(args["keys"])
                elif tool in ("wait", "sleep"):
                    ms = int(args.get("ms", args.get("duration_ms", 250)))
                    if ms > 0:
                        time.sleep(ms / 1000.0)
                    res = {"status": "ok", "waited_ms": ms}
                elif tool == "power":
                    res = self.power(args["action"], force=bool(args.get("force", False)))
                elif tool == "edid":
                    res = self.set_edid(args["profile"], wait_lock_sec=float(args.get("wait_lock_sec", 2.5)))
                elif tool in ("jpeg_quality", "quality"):
                    res = self.set_jpeg_quality(args["quality"])
                elif tool == "hotplug":
                    res = self.hotplug()
                elif tool == "usb_reattach":
                    res = self.usb_reattach()
                elif tool == "get_desktop_state":
                    res = self.get_desktop_state(args.get("screenshot_out_file"), quality=args.get("quality", 80))
                else:
                    raise ValueError(f"Unknown tool in step {idx}: {tool}")

                results.append({"step": idx, "tool": tool, "ok": True, "result": res})
            except Exception as e:
                results.append({"step": idx, "tool": tool, "ok": False, "error": str(e)})
                failed_step = idx
                break

            if delay_ms > 0 and idx + 1 < len(steps):
                time.sleep(delay_ms / 1000.0)

        obs_state = None
        obs_failed = False
        if observe is not None and observe is not False:
            obs_file = None
            obs_settle = settle_ms
            obs_quality: Optional[int] = 80
            if isinstance(observe, str):
                obs_file = observe
            elif isinstance(observe, dict):
                obs_file = observe.get("screenshot_out_file")
                obs_settle = int(observe.get("settle_ms", settle_ms))
                if "quality" in observe:
                    obs_quality = observe.get("quality")
            if obs_settle > 0:
                time.sleep(obs_settle / 1000.0)
            try:
                obs_state = self.get_desktop_state(screenshot_out_file=obs_file, quality=obs_quality)
            except Exception as e:
                obs_failed = True
                obs_state = {
                    "status": "error",
                    "error": str(e),
                    "screenshot_out_file": obs_file,
                }

        out: dict[str, Any] = {
            "status": "ok" if (failed_step is None and not obs_failed) else "error",
            "total_steps": len(steps),
            "steps": results,
        }
        if failed_step is not None:
            out["failed_step"] = failed_step
        if obs_state is not None:
            out["observation"] = obs_state
        return out
