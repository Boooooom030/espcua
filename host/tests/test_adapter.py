"""Comprehensive test suite for ESPCUA Host Adapter and CUA-Driver Bridge."""

import os
import sys
import io
import json
import re
import subprocess
import tempfile
import unittest
from unittest.mock import patch
import urllib.parse
import urllib.request
import urllib.error

# Add host directory to python path
sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), "..")))

from espcua.keymap import (
    KEYBOARD_MOD_NONE,
    KEYBOARD_MOD_LCTRL,
    KEYBOARD_MOD_LSHIFT,
    KEYBOARD_MOD_LALT,
    KEYBOARD_MOD_LGUI,
    char_to_hid,
    name_to_hid,
    parse_hotkey,
)
from espcua.client import ESPCUAClient, ESPCUAClientError
from espcua.adapter import ESPCUADriver
from espcua import cli


# Minimal valid JPEG binary for test responses
MOCK_JPEG = bytes([
    0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x01, 0x00, 0x48,
    0x00, 0x48, 0x00, 0x00, 0xFF, 0xDB, 0x00, 0x43, 0x00, 0x10, 0x0B, 0x0C, 0x0E, 0x0C, 0x0A, 0x10,
    0x0E, 0x0D, 0x0E, 0x12, 0x11, 0x10, 0x13, 0x18, 0x28, 0x1A, 0x18, 0x16, 0x16, 0x18, 0x31, 0x23,
    0x25, 0x1D, 0x28, 0x3A, 0x33, 0x3D, 0x3C, 0x39, 0x33, 0x38, 0x37, 0x40, 0x48, 0x5C, 0x4E, 0x40,
    0x44, 0x57, 0x45, 0x37, 0x38, 0x50, 0x6D, 0x51, 0x57, 0x5F, 0x62, 0x67, 0x68, 0x67, 0x3E, 0x4D,
    0x71, 0x79, 0x70, 0x64, 0x78, 0x5C, 0x65, 0x67, 0x63, 0xFF, 0xC0, 0x00, 0x0B, 0x08, 0x00, 0x10,
    0x00, 0x10, 0x01, 0x01, 0x11, 0x00, 0xFF, 0xC4, 0x00, 0x1F, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04,
    0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0xFF, 0xDA, 0x00, 0x08, 0x01, 0x01, 0x00, 0x00, 0x3F,
    0x00, 0xF9, 0xFE, 0x8A, 0x28, 0xAF, 0xFF, 0xD9
])


class MockHTTPResponse:
    """Simulates an http.client.HTTPResponse object."""

    def __init__(self, body: bytes, headers: dict[str, str], status: int = 200):
        self._body = body
        self.headers = headers
        self.status = status

    def read(self) -> bytes:
        return self._body

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc_val, exc_tb):
        pass


class MockKVMDispatcher:
    """In-memory mock HTTP dispatcher for ESP32-P4 IP-KVM endpoints."""

    default_logs = [
        {"seq": 1, "ts_ms": 1500, "line": "I (1500) MAIN: ESP32-P4 IP-KVM starting..."},
        {"seq": 2, "ts_ms": 2041, "line": "I (2041) C790: TC358743 C790 HDMI bridge initialized successfully"},
        {"seq": 3, "ts_ms": 7187, "line": "I (7187) KVM_NET: Got IPv4 Address: 192.168.1.100"},
    ]
    requests_log = []
    power_state = "on"
    logs = []
    dropped_logs = 0

    @classmethod
    def reset(cls):
        cls.requests_log = []
        cls.power_state = "on"
        cls.logs = [dict(entry) for entry in cls.default_logs]
        cls.dropped_logs = 0

    @classmethod
    def handle_request(cls, req: urllib.request.Request, timeout: float = 5.0):
        url = req.full_url
        method = req.get_method()
        path = req.selector

        # Simulate unreachable port
        if ":65530" in url:
            raise urllib.error.URLError("Connection refused")

        parsed_path = path.split("?")[0]
        body_data = req.data
        parsed_body = json.loads(body_data.decode("utf-8")) if body_data else {}

        cls.requests_log.append({
            "method": method,
            "path": path,
            "url": url,
            "body": parsed_body
        })

        if method == "GET":
            if parsed_path == "/":
                webui_path = os.path.abspath(
                    os.path.join(
                        os.path.dirname(__file__),
                        "..",
                        "..",
                        "components",
                        "kvm_network",
                        "webui",
                        "index.html",
                    )
                )
                if os.path.exists(webui_path) and os.path.getsize(webui_path) > 0:
                    with open(webui_path, "rb") as f:
                        html_bytes = f.read()
                else:
                    html_bytes = (
                        b"<!DOCTYPE html><html><head><meta charset='utf-8'>"
                        b"<title>ESP32-P4 IP-KVM Console</title></head>"
                        b"<body><img id='video-stream' src='/api/v1/stream'></body></html>"
                    )
                headers = {
                    "Content-Type": "text/html; charset=utf-8",
                    "Cache-Control": "no-cache",
                    "Access-Control-Allow-Origin": "*",
                    "Content-Length": str(len(html_bytes)),
                }
                return MockHTTPResponse(html_bytes, headers, 200)
            elif parsed_path == "/api/v1/capture":
                headers = {
                    "Content-Type": "image/jpeg",
                    "Content-Length": str(len(MOCK_JPEG)),
                    "X-Video-Width": "1920",
                    "X-Video-Height": "1080",
                    "X-Frame-Timestamp": "123456789"
                }
                return MockHTTPResponse(MOCK_JPEG, headers, 200)
            elif parsed_path == "/api/v1/video/status":
                resp = {
                    "ddc5v_present": True,
                    "tmds_clock_locked": True,
                    "video_sync_locked": True,
                    "is_hdmi": True,
                    "detected_resolution": {"width": 1920, "height": 1080, "interlaced": False},
                    "stream_stats": {"current_fps": 30.0, "frames_captured": 1000}
                }
                return MockHTTPResponse(json.dumps(resp).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif parsed_path == "/api/v1/atx/status":
                resp = {
                    "connected": cls.power_state != "disconnected",
                    "power_state": cls.power_state,
                    "pwr_led": (cls.power_state == "on"),
                    "hdd_led": False,
                    "uptime_seconds": 120
                }
                return MockHTTPResponse(json.dumps(resp).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif parsed_path == "/api/v1/system/status":
                resp = {
                    "status": "ok",
                    "device": "ESP32-P4-Nano-IPKVM",
                    "free_heap": 250000,
                    "free_psram": 31457280,
                    "free_internal_heap": 250000,
                    "uptime_sec": 120,
                }
                return MockHTTPResponse(json.dumps(resp).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif parsed_path == "/api/v1/logs":
                query = path.split("?", 1)[1] if "?" in path else ""
                params = urllib.parse.parse_qs(query)
                since_raw = params.get("since", ["0"])[0]
                try:
                    since_seq = max(0, int(since_raw))
                except ValueError:
                    since_seq = 0
                filtered = [entry for entry in cls.logs if entry["seq"] > since_seq][:64]
                if filtered:
                    next_seq = filtered[-1]["seq"]
                elif cls.logs:
                    next_seq = max(since_seq, cls.logs[-1]["seq"])
                else:
                    next_seq = since_seq
                resp = {
                    "status": "ok",
                    "next_seq": next_seq,
                    "dropped": cls.dropped_logs,
                    "logs": filtered,
                }
                return MockHTTPResponse(json.dumps(resp).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif parsed_path == "/api/v1/error/500":
                raise urllib.error.HTTPError(url, 500, "Internal Server Error", {}, io.BytesIO(b"Internal Server Error"))
            else:
                raise urllib.error.HTTPError(url, 404, "Not Found", {}, io.BytesIO(b"Not Found"))

        elif method == "POST":
            if path == "/api/v1/hid/keyboard":
                resp = {
                    "status": "ok",
                    "leds": {"num_lock": False, "caps_lock": False, "scroll_lock": False}
                }
                return MockHTTPResponse(json.dumps(resp).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif path == "/api/v1/hid/mouse":
                return MockHTTPResponse(json.dumps({"status": "ok"}).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif path == "/api/v1/atx/power":
                action = parsed_body.get("action", "click")
                if action in ("on", "click"):
                    cls.power_state = "on"
                elif action in ("off", "hold"):
                    cls.power_state = "off"
                resp = {"status": "ok", "power_state": cls.power_state}
                return MockHTTPResponse(json.dumps(resp).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif path == "/api/v1/atx/reset":
                return MockHTTPResponse(json.dumps({"status": "ok"}).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif path == "/api/v1/video/config":
                return MockHTTPResponse(
                    json.dumps({"status": "ok", "edid_profile": parsed_body.get("edid_profile", "720p")}).encode("utf-8"),
                    {"Content-Type": "application/json"},
                    200,
                )
            elif path == "/api/v1/error/400":
                raise urllib.error.HTTPError(url, 400, "Bad Request", {}, io.BytesIO(json.dumps({"error": "Bad request"}).encode("utf-8")))
            else:
                raise urllib.error.HTTPError(url, 404, "Not Found", {}, io.BytesIO(b"Not Found"))

        raise urllib.error.HTTPError(url, 405, "Method Not Allowed", {}, io.BytesIO(b""))


class MockServerTestCase(unittest.TestCase):
    """Base TestCase mocking urllib.request.urlopen."""

    def setUp(self):
        MockKVMDispatcher.reset()
        self.patcher = patch("urllib.request.urlopen", side_effect=MockKVMDispatcher.handle_request)
        self.patcher.start()

    def tearDown(self):
        self.patcher.stop()


# =============================================================================
# 1. Test Keymap Mappings & Translators
# =============================================================================
class TestKeymap(unittest.TestCase):
    """Tests keyboard mapping from ASCII and key names to HID keycodes."""

    def test_lowercase_ascii(self):
        kc, mod = char_to_hid('a')
        self.assertEqual(kc, 0x04)
        self.assertEqual(mod, KEYBOARD_MOD_NONE)

        kc_z, mod_z = char_to_hid('z')
        self.assertEqual(kc_z, 0x1D)
        self.assertEqual(mod_z, KEYBOARD_MOD_NONE)

    def test_uppercase_ascii(self):
        kc, mod = char_to_hid('A')
        self.assertEqual(kc, 0x04)
        self.assertEqual(mod, KEYBOARD_MOD_LSHIFT)

        kc_m, mod_m = char_to_hid('M')
        self.assertEqual(kc_m, 0x10)
        self.assertEqual(mod_m, KEYBOARD_MOD_LSHIFT)

    def test_digits_and_symbols(self):
        # '1' vs '!'
        kc1, mod1 = char_to_hid('1')
        self.assertEqual(kc1, 0x1E)
        self.assertEqual(mod1, KEYBOARD_MOD_NONE)

        kcexcl, modexcl = char_to_hid('!')
        self.assertEqual(kcexcl, 0x1E)
        self.assertEqual(modexcl, KEYBOARD_MOD_LSHIFT)

        # Control characters
        kc_enter, _ = char_to_hid('\n')
        self.assertEqual(kc_enter, 0x28)

        kc_space, _ = char_to_hid(' ')
        self.assertEqual(kc_space, 0x2C)

    def test_special_key_names(self):
        # Enter, Escape, Backspace, Tab
        self.assertEqual(name_to_hid("Enter"), (0x28, KEYBOARD_MOD_NONE))
        self.assertEqual(name_to_hid("ESC"), (0x29, KEYBOARD_MOD_NONE))
        self.assertEqual(name_to_hid("Backspace"), (0x2A, KEYBOARD_MOD_NONE))
        self.assertEqual(name_to_hid("Tab"), (0x2B, KEYBOARD_MOD_NONE))

        # Function Keys
        self.assertEqual(name_to_hid("F1"), (0x3A, KEYBOARD_MOD_NONE))
        self.assertEqual(name_to_hid("F12"), (0x45, KEYBOARD_MOD_NONE))

        # Navigation
        self.assertEqual(name_to_hid("Right"), (0x4F, KEYBOARD_MOD_NONE))
        self.assertEqual(name_to_hid("Left"), (0x50, KEYBOARD_MOD_NONE))
        self.assertEqual(name_to_hid("Down"), (0x51, KEYBOARD_MOD_NONE))
        self.assertEqual(name_to_hid("Up"), (0x52, KEYBOARD_MOD_NONE))

    def test_modifiers_and_hotkeys(self):
        # Standalone modifiers
        self.assertEqual(name_to_hid("Ctrl"), (0, KEYBOARD_MOD_LCTRL))
        self.assertEqual(name_to_hid("Alt"), (0, KEYBOARD_MOD_LALT))
        self.assertEqual(name_to_hid("Shift"), (0, KEYBOARD_MOD_LSHIFT))
        self.assertEqual(name_to_hid("Win"), (0, KEYBOARD_MOD_LGUI))

        # Hotkey combination: Ctrl + Alt + Delete
        kcodes, mods = parse_hotkey(["ctrl", "alt", "delete"])
        self.assertEqual(mods, KEYBOARD_MOD_LCTRL | KEYBOARD_MOD_LALT)
        self.assertEqual(kcodes, [0x4C])

        # Hotkey combination: Win + R
        kcodes_r, mods_r = parse_hotkey(["win", "r"])
        self.assertEqual(mods_r, KEYBOARD_MOD_LGUI)
        self.assertEqual(kcodes_r, [0x15])

    def test_edge_cases(self):
        # Empty string
        self.assertEqual(name_to_hid(""), (0, 0))
        self.assertEqual(char_to_hid(""), (0, 0))
        # Multi-char unknown
        self.assertEqual(name_to_hid("NotAKey"), (0, 0))


# =============================================================================
# 2. Test Coordinate Normalization
# =============================================================================
class TestCoordinateNormalization(unittest.TestCase):
    """Tests mapping screen pixel coordinates to 0..32767 absolute HID space."""

    def setUp(self):
        self.driver = ESPCUADriver(host="127.0.0.1", port=80)

    def test_1080p_normalization(self):
        self.driver.screen_width = 1920
        self.driver.screen_height = 1080

        # Top-left (0, 0)
        self.assertEqual(self.driver.normalize_coordinates(0, 0), (0, 0))

        # Center (960, 540)
        x_norm, y_norm = self.driver.normalize_coordinates(960, 540)
        self.assertAlmostEqual(x_norm, 16383, delta=1)
        self.assertAlmostEqual(y_norm, 16383, delta=1)

        # Bottom-right (1920, 1080)
        self.assertEqual(self.driver.normalize_coordinates(1920, 1080), (32767, 32767))

    def test_720p_normalization(self):
        self.driver.screen_width = 1280
        self.driver.screen_height = 720

        # Center (640, 360)
        x_norm, y_norm = self.driver.normalize_coordinates(640, 360)
        self.assertAlmostEqual(x_norm, 16383, delta=1)
        self.assertAlmostEqual(y_norm, 16383, delta=1)

    def test_1024x768_normalization(self):
        self.driver.screen_width = 1024
        self.driver.screen_height = 768

        # Center (512, 384)
        x_norm, y_norm = self.driver.normalize_coordinates(512, 384)
        self.assertAlmostEqual(x_norm, 16383, delta=1)
        self.assertAlmostEqual(y_norm, 16383, delta=1)

    def test_boundary_clamping(self):
        self.driver.screen_width = 1920
        self.driver.screen_height = 1080

        # Negative coordinates
        self.assertEqual(self.driver.normalize_coordinates(-100, -50), (0, 0))

        # Out-of-bounds coordinates
        self.assertEqual(self.driver.normalize_coordinates(2500, 1500), (32767, 32767))


# =============================================================================
# 3. Test ESPCUAClient with Mock Server
# =============================================================================
class TestESPCUAClient(MockServerTestCase):
    """Tests the low-level REST client communicating with the mock dispatcher."""

    def setUp(self):
        super().setUp()
        self.client = ESPCUAClient(host="127.0.0.1", port=80, timeout=2.0)

    def test_capture_endpoint(self):
        jpeg_bytes, headers = self.client.capture()
        self.assertEqual(jpeg_bytes, MOCK_JPEG)
        self.assertEqual(headers.get("X-Video-Width"), "1920")
        self.assertEqual(headers.get("X-Video-Height"), "1080")

    def test_get_video_status(self):
        res = self.client.get_video_status()
        self.assertTrue(res["tmds_clock_locked"])
        self.assertEqual(res["detected_resolution"]["width"], 1920)

    def test_send_keyboard(self):
        res = self.client.send_keyboard({"action": "press", "key": "Enter"})
        self.assertEqual(res["status"], "ok")
        self.assertIn("leds", res)

    def test_send_mouse(self):
        res = self.client.send_mouse({"mode": "absolute", "action": "click", "x": 100, "y": 200})
        self.assertEqual(res["status"], "ok")

    def test_send_power_and_atx_status(self):
        res = self.client.send_power("off")
        self.assertEqual(res["status"], "ok")
        self.assertEqual(res["power_state"], "off")

        status = self.client.get_atx_status()
        self.assertEqual(status["power_state"], "off")

        # Turn back on
        res_on = self.client.send_power("on")
        self.assertEqual(res_on["power_state"], "on")

    def test_send_reset(self):
        res = self.client.send_reset(500)
        self.assertEqual(res["status"], "ok")

    def test_get_system_status(self):
        res = self.client.get_system_status()
        self.assertEqual(res["device"], "ESP32-P4-Nano-IPKVM")

    def test_client_error_handling(self):
        # 400 Bad Request
        with self.assertRaises(ESPCUAClientError) as ctx:
            self.client._request("POST", "/api/v1/error/400")
        self.assertEqual(ctx.exception.status_code, 400)

        # 500 Internal Server Error
        with self.assertRaises(ESPCUAClientError) as ctx:
            self.client._request("GET", "/api/v1/error/500")
        self.assertEqual(ctx.exception.status_code, 500)

        # Connection error (unreachable port simulation)
        bad_client = ESPCUAClient(host="127.0.0.1", port=65530, timeout=0.5)
        with self.assertRaises(ESPCUAClientError):
            bad_client.capture()


# =============================================================================
# 4. Test ESPCUADriver (CUA-Driver Compatible Primitives)
# =============================================================================
class TestESPCUADriver(MockServerTestCase):
    """Tests high-level methods matching CUA-Driver primitives."""

    def setUp(self):
        super().setUp()
        self.driver = ESPCUADriver(host="127.0.0.1", port=80, timeout=2.0)

    def test_get_desktop_state(self):
        with tempfile.NamedTemporaryFile(suffix=".jpg", delete=False) as tmp:
            tmp_path = tmp.name

        try:
            state = self.driver.get_desktop_state(screenshot_out_file=tmp_path)
            self.assertEqual(state["status"], "ok")
            self.assertEqual(state["target"]["kind"], "desktop")
            self.assertEqual(state["dimensions"]["width"], 1920)
            self.assertEqual(state["dimensions"]["height"], 1080)
            self.assertEqual(state["power_state"], "on")
            self.assertTrue(os.path.exists(tmp_path))
            self.assertEqual(os.path.getsize(tmp_path), len(MOCK_JPEG))
        finally:
            if os.path.exists(tmp_path):
                os.remove(tmp_path)

    def test_click_and_double_click(self):
        res = self.driver.click(500, 300, button="left", count=1)
        self.assertEqual(res["status"], "ok")
        last_req = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req["body"]["action"], "click")
        self.assertEqual(last_req["body"]["x"], 500)
        self.assertEqual(last_req["body"]["y"], 300)

        res_dbl = self.driver.double_click(500, 300)
        self.assertEqual(res_dbl["status"], "ok")
        last_req_dbl = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req_dbl["body"]["action"], "double_click")

    def test_right_click_and_move(self):
        res_r = self.driver.right_click(800, 600)
        self.assertEqual(res_r["status"], "ok")
        last_req_r = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req_r["body"]["button"], "right")

        res_mv = self.driver.move_cursor(100, 150)
        self.assertEqual(res_mv["status"], "ok")
        last_req_mv = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req_mv["body"]["action"], "move")

    def test_drag(self):
        res_drag = self.driver.drag(100, 100, 200, 200, steps=3, delay_ms=1)
        self.assertEqual(res_drag["status"], "ok")
        last_req = MockKVMDispatcher.requests_log[-1]["body"]
        self.assertEqual(last_req.get("action"), "drag")
        self.assertEqual(last_req.get("x"), 100)
        self.assertEqual(last_req.get("y"), 100)
        self.assertEqual(last_req.get("x2"), 200)
        self.assertEqual(last_req.get("y2"), 200)
        self.assertEqual(last_req.get("steps"), 3)

    def test_scroll(self):
        res = self.driver.scroll(-5, x=400, y=300)
        self.assertEqual(res["status"], "ok")
        last_req = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req["body"]["action"], "scroll")
        self.assertEqual(last_req["body"]["wheel"], -5)

    def test_keyboard_actions(self):
        # type_text
        res_type = self.driver.type_text("ls -la\n", delay_ms=5)
        self.assertEqual(res_type["status"], "ok")
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["body"]["text"], "ls -la\n")

        # press_key
        res_press = self.driver.press_key("F2")
        self.assertEqual(res_press["status"], "ok")
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["body"]["key"], "F2")

        # hotkey
        res_hotkey = self.driver.hotkey(["ctrl", "alt", "del"])
        self.assertEqual(res_hotkey["status"], "ok")
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["body"]["keys"], ["ctrl", "alt", "del"])

    def test_power_primitives(self):
        res_on = self.driver.power("on")
        self.assertEqual(res_on["power_state"], "on")

        res_off = self.driver.power("off")
        self.assertEqual(res_off["power_state"], "off")

        res_status = self.driver.power("status")
        self.assertEqual(res_status["power_state"], "off")

        res_reset = self.driver.power("reset")
        self.assertEqual(res_reset["status"], "ok")

        with self.assertRaises(ValueError):
            self.driver.power("invalid_action")

    def test_run_steps_batch(self):
        steps = [
            {"tool": "move_cursor", "args": {"x": 100, "y": 200}},
            {"tool": "click", "args": {"x": 100, "y": 200}},
            {"tool": "type_text", "args": {"text": "echo hello\n"}},
            {"tool": "hotkey", "args": {"keys": ["ctrl", "c"]}},
            {"tool": "scroll", "args": {"delta": 2}},
        ]
        result = self.driver.run_steps(steps, delay_ms=1)
        self.assertEqual(result["status"], "ok")
        self.assertEqual(result["total_steps"], 5)
        self.assertTrue(all(s["ok"] for s in result["steps"]))

    def test_run_steps_fail_fast_and_observe(self):
        with tempfile.NamedTemporaryFile(suffix=".jpg", delete=False) as tmp:
            tmp_path = tmp.name
        try:
            steps = [
                {"tool": "click", "args": {"x": 10, "y": 20}},
                {"tool": "nonexistent_tool", "args": {}},
                {"tool": "click", "args": {"x": 30, "y": 40}},
            ]
            res = self.driver.run_steps(
                steps,
                delay_ms=1,
                observe={"screenshot_out_file": tmp_path, "settle_ms": 0},
            )
            self.assertEqual(res["status"], "error")
            self.assertEqual(res["failed_step"], 1)
            self.assertEqual(len(res["steps"]), 2)
            self.assertIn("observation", res)
            self.assertTrue(os.path.exists(tmp_path))
            self.assertEqual(os.path.getsize(tmp_path), len(MOCK_JPEG))
        finally:
            if os.path.exists(tmp_path):
                os.remove(tmp_path)

    def test_dims_cache_across_cli_invocations(self):
        test_host = "192.168.99.99"
        cache_probe = ESPCUADriver(host=test_host, port=80)
        cache_file = cache_probe._dims_cache_path()
        if os.path.exists(cache_file):
            os.remove(cache_file)

        orig_handle = MockKVMDispatcher.handle_request

        def handle_720p(req, timeout=5.0):
            resp = orig_handle(req, timeout)
            if req.selector.startswith("/api/v1/capture"):
                resp.headers["X-Video-Width"] = "1280"
                resp.headers["X-Video-Height"] = "720"
            return resp

        try:
            with patch("urllib.request.urlopen", side_effect=handle_720p):
                with tempfile.NamedTemporaryFile(suffix=".jpg", delete=False) as tmp:
                    tmp_path = tmp.name
                try:
                    cli.main(["--host", test_host, "screenshot", "-o", tmp_path])
                finally:
                    if os.path.exists(tmp_path):
                        os.remove(tmp_path)

            driver2 = ESPCUADriver(host=test_host, port=80, auto_sync_dims=True)
            self.assertEqual((driver2.screen_width, driver2.screen_height), (1280, 720))
        finally:
            if os.path.exists(cache_file):
                os.remove(cache_file)


# =============================================================================
# 5. Test CLI Subcommands
# =============================================================================
class TestCLI(MockServerTestCase):
    """Tests the command-line interface execution and argument parsing."""

    def test_cli_click(self):
        cli.main(["--host", "127.0.0.1", "--port", "80", "click", "500", "400"])
        last_req = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req["body"]["action"], "click")

    def test_cli_type(self):
        cli.main(["--host", "127.0.0.1", "--port", "80", "type", "reboot"])
        last_req = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req["body"]["text"], "reboot")

    def test_cli_hotkey(self):
        cli.main(["--host", "127.0.0.1", "--port", "80", "hotkey", "ctrl", "alt", "delete"])
        last_req = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req["body"]["keys"], ["ctrl", "alt", "delete"])

    def test_cli_power(self):
        cli.main(["--host", "127.0.0.1", "--port", "80", "power", "cycle"])
        last_req = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req["body"]["action"], "cycle")

    def test_cli_screenshot(self):
        with tempfile.NamedTemporaryFile(suffix=".jpg", delete=False) as tmp:
            tmp_path = tmp.name

        try:
            cli.main(["--host", "127.0.0.1", "--port", "80", "screenshot", "-o", tmp_path])
            self.assertTrue(os.path.exists(tmp_path))
            self.assertEqual(os.path.getsize(tmp_path), len(MOCK_JPEG))
        finally:
            if os.path.exists(tmp_path):
                os.remove(tmp_path)

    def test_cli_run_steps(self):
        batch = json.dumps([
            {"tool": "click", "args": {"x": 50, "y": 50}},
            {"tool": "press_key", "args": {"key": "Enter"}}
        ])
        cli.main(["--host", "127.0.0.1", "--port", "80", "run-steps", batch])
        self.assertEqual(len(MockKVMDispatcher.requests_log), 2)

    def test_cli_edid_and_run_steps_alias(self):
        cli.main(["edid", "720p", "--host", "127.0.0.1", "--no-wait"])
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["path"], "/api/v1/video/config")
        self.assertTrue(MockKVMDispatcher.requests_log[-1]["url"].startswith("http://127.0.0.1:80/"))
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["body"]["edid_profile"], "720p")

        cli.main(["--host", "192.168.6.200", "hotplug"])
        self.assertTrue(MockKVMDispatcher.requests_log[-1]["url"].startswith("http://192.168.6.200:80/"))

        with tempfile.NamedTemporaryFile(suffix=".jpg", delete=False) as tmp:
            tmp_path = tmp.name
        try:
            payload = json.dumps({
                "steps": [
                    {"tool": "move", "args": {"x": 100, "y": 200}},
                    {"tool": "click", "args": {"x": 100, "y": 200}},
                ],
                "observe": {"screenshot_out_file": tmp_path, "settle_ms": 0},
            })
            cli.main(["--host", "127.0.0.1", "run_steps", payload])
            self.assertTrue(os.path.exists(tmp_path))
            self.assertEqual(os.path.getsize(tmp_path), len(MOCK_JPEG))
        finally:
            if os.path.exists(tmp_path):
                os.remove(tmp_path)


# =============================================================================
# 6. Real-World Application Workloads (Tier 4)
# =============================================================================
class TestRealWorldWorkloads(MockServerTestCase):
    """Tier 4 end-to-end integration scenarios simulating LLM agents controlling bare-metal PCs."""

    def setUp(self):
        super().setUp()
        self.driver = ESPCUADriver(host="127.0.0.1", port=80, timeout=2.0)

    def test_scenario_1_cold_boot_and_bios(self):
        """Scenario 1: Motherboard Cold Boot & BIOS Setup.

        Flow: Check initial status (off) -> Power on -> Wait TMDS lock -> Inject F2 to enter BIOS.
        """
        MockKVMDispatcher.power_state = "off"
        # 1. Read power status
        stat = self.driver.power("status")
        self.assertEqual(stat["power_state"], "off")

        # 2. Power on
        pw_res = self.driver.power("on")
        self.assertEqual(pw_res["power_state"], "on")

        # 3. Capture screen to confirm display output
        desktop = self.driver.get_desktop_state()
        self.assertEqual(desktop["dimensions"]["width"], 1920)

        # 4. Repeatedly press F2 to enter BIOS setup
        for _ in range(3):
            res = self.driver.press_key("F2")
            self.assertEqual(res["status"], "ok")

    def test_scenario_2_automated_login(self):
        """Scenario 2: Automated OS Desktop Login.

        Flow: Capture login screen -> Click user password box -> Type credentials -> Press Enter.
        """
        # 1. Capture screen
        state = self.driver.get_desktop_state()
        self.assertEqual(state["status"], "ok")

        # 2. Click password field at center of screen (960, 600)
        click_res = self.driver.click(960, 600, button="left")
        self.assertEqual(click_res["status"], "ok")

        # 3. Type user password
        type_res = self.driver.type_text("SecretPassword123!\n")
        self.assertEqual(type_res["status"], "ok")

    def test_scenario_3_force_shutdown_and_recovery(self):
        """Scenario 3: Emergency Force Shutdown & Recovery.

        Flow: Target machine frozen -> Long power button hold (5s) -> Verify off -> Power on.
        """
        # 1. Force shutdown
        hold_res = self.driver.power("hold")
        self.assertEqual(hold_res["power_state"], "off")

        # 2. Verify state is off
        status_off = self.driver.power("status")
        self.assertEqual(status_off["power_state"], "off")

        # 3. Power back on
        on_res = self.driver.power("on")
        self.assertEqual(on_res["power_state"], "on")

    def test_scenario_4_batch_agent_execution(self):
        """Scenario 4: Batch Action Sequence via run_steps.

        Flow: Multi-step automation script executed in single batch call.
        """
        batch_script = [
            {"tool": "get_desktop_state", "args": {}},
            {"tool": "move_cursor", "args": {"x": 200, "y": 150}},
            {"tool": "click", "args": {"x": 200, "y": 150, "button": "left"}},
            {"tool": "type_text", "args": {"text": "sudo apt update\n"}},
            {"tool": "hotkey", "args": {"keys": ["ctrl", "c"]}},
        ]
        result = self.driver.run_steps(batch_script, delay_ms=1)
        self.assertEqual(result["status"], "ok")
        self.assertEqual(len(result["steps"]), 5)


class TestFirmwareEDIDIntegrity(unittest.TestCase):
    """Verifies that the firmware default EDID table adheres to VESA EDID checksum standards."""

    def test_default_edid_checksum_and_length(self):
        c790_path = os.path.abspath(
            os.path.join(os.path.dirname(__file__), "..", "..", "components", "c790_hdmi", "c790.c")
        )
        self.assertTrue(os.path.exists(c790_path), f"c790.c not found at {c790_path}")
        with open(c790_path, "r", encoding="utf-8") as f:
            content = f.read()

        match = re.search(r"s_default_edid\[128\]\s*=\s*\{([^}]+)\};", content, re.DOTALL)
        self.assertIsNotNone(match, "s_default_edid[128] array declaration not found in c790.c")

        lines = [line.split("//")[0] for line in match.group(1).splitlines()]
        raw_bytes = [x.strip() for x in " ".join(lines).split(",") if x.strip()]
        edid_bytes = [int(x, 16) for x in raw_bytes]

        self.assertEqual(len(edid_bytes), 128, f"Expected 128 bytes, got {len(edid_bytes)}")
        self.assertEqual(edid_bytes[127], 0xAC, f"Expected checksum 0xAC, got 0x{edid_bytes[127]:02X}")
        self.assertEqual(sum(edid_bytes) % 256, 0, f"VESA EDID checksum failed: sum mod 256 is {sum(edid_bytes) % 256}")

    def test_c790_program_edid_runtime_validation(self):
        c790_path = os.path.abspath(
            os.path.join(os.path.dirname(__file__), "..", "..", "components", "c790_hdmi", "c790.c")
        )
        with open(c790_path, "r", encoding="utf-8") as f:
            content = f.read()

        self.assertIn("c790_program_edid", content)
        self.assertIn("csum != 0", content, "Runtime checksum validation missing in c790_program_edid")
        self.assertIn("EDID base block checksum invalid", content)

    def test_all_edid_profiles_checksum_and_unique_identities(self):
        c790_path = os.path.abspath(
            os.path.join(os.path.dirname(__file__), "..", "..", "components", "c790_hdmi", "c790.c")
        )
        with open(c790_path, "r", encoding="utf-8") as f:
            content = f.read()

        identities = set()
        for sym in ("s_edid_720p", "s_edid_1080p30", "s_edid_1080p50", "s_edid_1024x768"):
            m = re.search(rf"{sym}\[256\]\s*=\s*\{{([^}}]+)\}};", content, re.DOTALL)
            self.assertIsNotNone(m, f"{sym}[256] not found in c790.c")
            b = [int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", m.group(1))]
            self.assertEqual(len(b), 256, f"{sym} length {len(b)} != 256")
            self.assertEqual(sum(b[:128]) % 256, 0, f"{sym} base checksum invalid")
            self.assertEqual(sum(b[128:]) % 256, 0, f"{sym} CEA checksum invalid")

            prod_id = b[10] | (b[11] << 8)
            serial_id = b[12] | (b[13] << 8) | (b[14] << 16) | (b[15] << 24)
            mon_name = None
            for off in (54, 72, 90, 108):
                if b[off] == 0 and b[off + 1] == 0 and b[off + 3] == 0xFC:
                    mon_name = bytes(b[off + 5:off + 18]).decode("ascii", errors="ignore").strip()
            self.assertIsNotNone(mon_name, f"{sym} missing 0xFC monitor name descriptor")
            identities.add((prod_id, serial_id, mon_name))
            if sym != "s_edid_1024x768":
                self.assertEqual(b[36] & 0x08, 0, f"{sym} must not advertise 1024x768 in Established Timings II")

        self.assertEqual(len(identities), 4, "All 4 EDID profiles must have distinct (prod, serial, name)")

    def test_firmware_concurrency_and_bounds_remediation(self):
        """Validates that DMA bounds, triple-buffering, HID mutex, HTTP TCP loop, and ATX filter are in place."""
        repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))

        # 1. MIPI-CSI pipeline
        mipi_c = os.path.join(repo_root, "components", "mipi_csi_stream", "mipi_csi_stream.c")
        with open(mipi_c, "r", encoding="utf-8") as f:
            mipi_text = f.read()
        self.assertIn("MAX_RAW_BUFFER_SIZE", mipi_text)
        self.assertIn("raw_dma_capacity", mipi_text)
        self.assertIn("NUM_JPEG_BUFFERS 3", mipi_text)
        self.assertIn("cam_mutex", mipi_text)
        self.assertIn("jpeg_ref_counts", mipi_text)

        # 2. USB HID
        hid_c = os.path.join(repo_root, "components", "usb_hid", "usb_hid.c")
        with open(hid_c, "r", encoding="utf-8") as f:
            hid_text = f.read()
        self.assertIn("keyboard_press_unlocked", hid_text)
        self.assertIn("usb_hid_mouse_drag", hid_text)
        self.assertIn("usb_hid_wait_led_change", hid_text)
        self.assertIn("DCD_EVENT_UNPLUGGED", hid_text)
        self.assertIn("usb_notify_host_unplugged", hid_text)
        self.assertIn("usb_hid_set_host_video_present", hid_text)
        self.assertIn("HID_REPORT_TYPE_OUTPUT", hid_text)
        self.assertIn(".bcdUSB", hid_text)
        self.assertIn("tud_hid_report_complete_cb", hid_text)
        self.assertIn("HID_CMD_LIVENESS_PROBE", hid_text)
        self.assertIn("HID_CMD_LOG_EVENT", hid_text)
        self.assertIn("s_watchdog_defer_count", hid_text)
        self.assertIn("doepctl0_reg", hid_text)
        self.assertIn("tinyusb_driver_uninstall", hid_text)
        self.assertNotIn("usbtrdtim = 9", hid_text)
        self.assertIn("s_hid_driver_alive", hid_text)
        self.assertIn("tud_dwc2_setup_dma_error_cb", hid_text)
        self.assertIn("s_unarmed_susp_ticks", hid_text)
        self.assertIn("s_remote_wakeup_en", hid_text)
        self.assertIn("usb_watchdog_next_delay_us", hid_text)
        self.assertNotIn("leaving watchdog dormant", hid_text)
        self.assertNotIn("dcd_edpt_close_all", hid_text)
        ev_cb_body = hid_text.split("static void usb_hid_event_cb(", 1)[1].split("uint8_t const *tud_hid_descriptor_report_cb(", 1)[0]
        set_rep_body = hid_text.split("void tud_hid_set_report_cb(", 1)[1].split("void tud_hid_report_complete_cb(", 1)[0]
        dma_err_cb_body = hid_text.split("void tud_dwc2_setup_dma_error_cb(", 1)[1].split("static esp_err_t usb_install_tinyusb_fs(", 1)[0]
        self.assertNotIn("ESP_LOG", ev_cb_body)
        self.assertNotIn("ESP_LOG", set_rep_body)
        self.assertNotIn("ESP_LOG", dma_err_cb_body)
        self.assertEqual(hid_text.count("xSemaphoreTake(s_hid_mutex"), 5)

        sdk_defaults = os.path.join(repo_root, "sdkconfig.defaults")
        with open(sdk_defaults, "r", encoding="utf-8") as f:
            sdk_defaults_text = f.read()
        self.assertIn("CONFIG_TINYUSB_MODE_DMA=y", sdk_defaults_text)
        self.assertNotIn("CONFIG_TINYUSB_MODE_SLAVE=y", sdk_defaults_text)

        # 3. KVM Network
        kvm_c = os.path.join(repo_root, "components", "kvm_network", "kvm_network.c")
        with open(kvm_c, "r", encoding="utf-8") as f:
            kvm_text = f.read()
        self.assertIn("while (total_received < total_len)", kvm_text)
        self.assertIn("mipi_csi_stream_release_frame", kvm_text)
        self.assertIn('"drag"', kvm_text)
        self.assertIn("if (x < 0) x = 0;", kvm_text)
        self.assertIn("else if (x > screen_w) x = screen_w;", kvm_text)

        # 4. ATX Control
        atx_c = os.path.join(repo_root, "components", "atx_control", "atx_control.c")
        with open(atx_c, "r", encoding="utf-8") as f:
            atx_text = f.read()
        self.assertIn("SAMPLE_WINDOW_SIZE 100", atx_text)
        self.assertIn("transitions >= 4 && transitions <= 16", atx_text)
        self.assertIn("ATX_STATE_DISCONNECTED", atx_text)

    def test_atx_s3_sleep_detector_simulation(self):
        """Simulates ATX S3 sleep detector state machine across 1Hz, 2Hz, step-edge, and steady states."""
        window_size = 100
        samples = [0] * window_size
        sample_idx = 0

        def step(pwr_raw: bool) -> str:
            nonlocal sample_idx
            samples[sample_idx] = 1 if pwr_raw else 0
            sample_idx = (sample_idx + 1) % window_size

            high_count = sum(samples)
            transitions = sum(
                1 for i in range(window_size) if samples[i] != samples[(i + 1) % window_size]
            )

            if (
                transitions >= 4
                and transitions <= 16
                and high_count >= (window_size * 0.2)
                and high_count <= (window_size * 0.8)
            ):
                return "sleep"
            elif high_count > (window_size * 0.8):
                return "on"
            else:
                return "off"

        # 1. Steady OFF (all 0s)
        for _ in range(window_size):
            state = step(False)
        self.assertEqual(state, "off")

        # 2. Cold Boot Step-Edge (0 -> 1): must smoothly transition off -> on without transient sleep
        for _ in range(window_size):
            step(False)
        observed_states = []
        for _ in range(window_size * 2):
            st = step(True)
            observed_states.append(st)
        self.assertNotIn("sleep", observed_states, "Cold boot step-edge must never trigger false sleep")
        self.assertEqual(observed_states[-1], "on", "Cold boot step-edge must settle in 'on'")

        # 3. Standard ACPI S3 Sleep (1 Hz square wave: 500ms ON / 500ms OFF = 25 samples ON / 25 samples OFF)
        for i in range(window_size * 3):
            pwr_level = (i % 50) < 25
            state = step(pwr_level)
        self.assertEqual(state, "sleep", "1Hz square wave (ACPI S3 sleep) must report 'sleep'")

        # 4. Fast Sleep Blinking (2 Hz square wave: 250ms ON / 250ms OFF = 12 samples ON / 13 samples OFF)
        for i in range(window_size * 3):
            pwr_level = (i % 25) < 12
            state = step(pwr_level)
        self.assertEqual(state, "sleep", "2Hz square wave must report 'sleep'")

    def test_firmware_mouse_coordinate_clamping(self):
        """Validates that firmware coordinate clamping strictly handles negative, zero, boundary, and overflow coords."""
        repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
        kvm_c = os.path.join(repo_root, "components", "kvm_network", "kvm_network.c")
        self.assertTrue(os.path.exists(kvm_c), f"kvm_network.c not found at {kvm_c}")
        with open(kvm_c, "r", encoding="utf-8") as f:
            kvm_text = f.read()

        # Static code assertions verifying pre-scaling clamping exists in kvm_network.c
        self.assertIn("if (x < 0) x = 0;", kvm_text)
        self.assertIn("else if (x > screen_w) x = screen_w;", kvm_text)
        self.assertIn("if (y < 0) y = 0;", kvm_text)
        self.assertIn("else if (y > screen_h) y = screen_h;", kvm_text)

        self.assertIn("if (x2 < 0) x2 = 0;", kvm_text)
        self.assertIn("else if (x2 > screen_w) x2 = screen_w;", kvm_text)
        self.assertIn("if (y2 < 0) y2 = 0;", kvm_text)
        self.assertIn("else if (y2 > screen_h) y2 = screen_h;", kvm_text)

        # Firmware normalization simulation adhering to C integer semantics and bit widths
        def firmware_normalize(x, y, sw=1920, sh=1080):
            # Clamping logic from firmware
            if x < 0:
                x = 0
            elif x > sw:
                x = sw
            if y < 0:
                y = 0
            elif y > sh:
                y = sh

            # Emulate uint64_t multiplication and uint16_t conversion
            mask64 = 0xFFFFFFFFFFFFFFFF
            abs_x = (((x & mask64) * 32767) // sw) & 0xFFFF
            abs_y = (((y & mask64) * 32767) // sh) & 0xFFFF
            if abs_x > 32767:
                abs_x = 32767
            if abs_y > 32767:
                abs_y = 32767
            return abs_x, abs_y

        # Negative coordinates: must clamp strictly to 0 without wrap-around
        self.assertEqual(firmware_normalize(-1, -100), (0, 0))
        self.assertEqual(firmware_normalize(-1, -1), (0, 0))
        self.assertEqual(firmware_normalize(-50, -50), (0, 0))
        self.assertEqual(firmware_normalize(-100, -100), (0, 0))
        self.assertEqual(firmware_normalize(-1920, -1080), (0, 0))

        # Origin / Zero coordinates
        self.assertEqual(firmware_normalize(0, 0), (0, 0))

        # Boundary coordinates
        self.assertEqual(firmware_normalize(1920, 1080), (32767, 32767))
        self.assertEqual(firmware_normalize(1919, 1079), (32749, 32736))

        # Out-of-bounds coordinates: must clamp strictly to 32767 without wrap-around
        self.assertEqual(firmware_normalize(2500, 1500), (32767, 32767))
        self.assertEqual(firmware_normalize(3840, 2160), (32767, 32767))
        self.assertEqual(firmware_normalize(5000, 3000), (32767, 32767))
        self.assertEqual(firmware_normalize(5000, 100000), (32767, 32767))
        self.assertEqual(firmware_normalize(100000, 5000), (32767, 32767))
        self.assertEqual(firmware_normalize(65535, 65535), (32767, 32767))
        self.assertEqual(firmware_normalize(100000, 100000), (32767, 32767))


class TestWebUIAndLogs(MockServerTestCase):
    """Tests Web KVM Management Console (GET /) and incremental firmware logs (GET /api/v1/logs)."""

    def setUp(self):
        super().setUp()
        self.client = ESPCUAClient(host="127.0.0.1", port=80, timeout=2.0)

    def test_root_webui_endpoint(self):
        body, headers, status = self.client._request("GET", "/")
        self.assertEqual(status, 200)
        self.assertIn("text/html", headers.get("Content-Type", ""))
        html_text = body.decode("utf-8")
        self.assertIn("<!doctype html>", html_text.lower())
        self.assertIn("/api/v1", html_text)
        self.assertIn("/stream", html_text)

        webui_path = os.path.abspath(
            os.path.join(
                os.path.dirname(__file__),
                "..",
                "..",
                "components",
                "kvm_network",
                "webui",
                "index.html",
            )
        )
        if os.path.exists(webui_path) and os.path.getsize(webui_path) > 0:
            with open(webui_path, "rb") as f:
                disk_bytes = f.read()
            self.assertEqual(body, disk_bytes)
            for endpoint_part in (
                "/stream",
                "/hid/mouse",
                "/hid/keyboard",
                "/atx/power",
                "/logs",
            ):
                self.assertIn(endpoint_part, html_text)
            self.assertIn("if (!pt.inside) return;", html_text)
            self.assertIn("disconnected", html_text)
            self.assertIn("shouldToggleOff", html_text)
            self.assertIn("未连接 (N/C)", html_text)

    def test_atx_disconnected_status_propagation(self):
        MockKVMDispatcher.power_state = "disconnected"
        driver = ESPCUADriver(host="127.0.0.1", port=80, timeout=2.0)

        p_stat = driver.power("status")
        self.assertEqual(p_stat["power_state"], "disconnected")
        self.assertFalse(p_stat["connected"])

        state = driver.get_desktop_state()
        self.assertEqual(state["power_state"], "disconnected")
        self.assertFalse(state["atx_connected"])

    def test_get_logs_full_and_incremental(self):
        # 1. Fetch all logs from seq 0
        res0 = self.client.get_logs(since=0)
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["path"], "/api/v1/logs?since=0")
        self.assertEqual(res0["status"], "ok")
        self.assertEqual(res0["next_seq"], 3)
        self.assertEqual(res0["dropped"], 0)
        self.assertEqual(len(res0["logs"]), 3)
        self.assertEqual([entry["seq"] for entry in res0["logs"]], [1, 2, 3])

        # 2. Fetch incremental logs after seq 2
        res2 = self.client.get_logs(since=2)
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["path"], "/api/v1/logs?since=2")
        self.assertEqual(res2["status"], "ok")
        self.assertEqual(res2["next_seq"], 3)
        self.assertEqual(res2["dropped"], 0)
        self.assertEqual(len(res2["logs"]), 1)
        self.assertEqual(res2["logs"][0]["seq"], 3)
        self.assertIn("KVM_NET", res2["logs"][0]["line"])

        # 3. Caught-up poll returns empty list and preserves next_seq
        res3 = self.client.get_logs(since=3)
        self.assertEqual(res3["status"], "ok")
        self.assertEqual(res3["next_seq"], 3)
        self.assertEqual(res3["logs"], [])

        # 4. Negative 'since' clamps cleanly to 0
        res_neg = self.client.get_logs(since=-5)
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["path"], "/api/v1/logs?since=0")
        self.assertEqual(len(res_neg["logs"]), 3)

    def test_skill_portability_and_launcher(self):
        repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
        skill_dir = os.path.join(repo_root, ".agents", "skills", "espcua-driver")
        for rel_path in ("SKILL.md", os.path.join("references", "WORKFLOW.md")):
            fpath = os.path.join(skill_dir, rel_path)
            self.assertTrue(os.path.exists(fpath), f"Missing skill file: {fpath}")
            with open(fpath, "r", encoding="utf-8") as f:
                text = f.read()
            self.assertNotIn("/Users/", text, f"Hardcoded home path found in {rel_path}")
            self.assertNotIn(".venv/bin", text, f"Hardcoded .venv path found in {rel_path}")

        launcher_path = os.path.join(skill_dir, "scripts", "espcua-driver")
        self.assertTrue(os.path.exists(launcher_path), f"Missing launcher: {launcher_path}")
        proc = subprocess.run(
            [sys.executable, launcher_path, "--help"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("run-steps", proc.stdout)

    def test_cli_update_without_git_returns_nonzero(self):
        with patch("espcua.cli._find_git_repo", return_value=None):
            rc = cli.main(["update"])
        self.assertEqual(rc, 1)


if __name__ == "__main__":
    unittest.main()
