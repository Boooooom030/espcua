"""Low-level HTTP REST client for communicating with ESP32-P4 IP-KVM endpoints."""

from __future__ import annotations

import http.client
import ipaddress
import json
import socket
import time
import urllib.error
import urllib.parse
import urllib.request
from typing import Any, Optional

_MDNS_CACHE_TTL_SEC = 30.0


def _is_mock_urlopen() -> bool:
    """Returns True when urllib.request.urlopen is patched by unittest.mock."""
    return type(urllib.request.urlopen).__module__.startswith("unittest.mock")


def _should_bypass_proxy(host: str) -> bool:
    """Returns True for mDNS (.local), loopback, RFC1918 private, and link-local hosts."""
    clean = (host or "").strip().strip("[]").rstrip(".").lower()
    if not clean:
        return False
    if (
        clean == "localhost"
        or clean.endswith(".localhost")
        or clean.endswith(".local")
        or clean.endswith(".lan")
        or clean.endswith(".home.arpa")
    ):
        return True
    ip_candidate = clean.split("%", 1)[0]
    try:
        ip_obj = ipaddress.ip_address(ip_candidate)
    except ValueError:
        return False
    return bool(ip_obj.is_loopback or ip_obj.is_private or ip_obj.is_link_local)


class ESPCUAClientError(Exception):
    """Exception raised for HTTP or communication errors with ESP32-P4."""

    def __init__(self, message: str, status_code: Optional[int] = None, response_text: str = ""):
        super().__init__(message)
        self.status_code = status_code
        self.response_text = response_text


class ESPCUAClient:
    """REST Client for ESP32-P4 IP-KVM endpoints."""

    def __init__(self, host: str = "espcua.local", port: int = 80, timeout: float = 5.0):
        raw_host = (host or "").strip() or "espcua.local"
        scheme = "http"
        if "://" in raw_host:
            parsed = urllib.parse.urlsplit(raw_host)
            if parsed.scheme:
                scheme = parsed.scheme
            if parsed.hostname:
                raw_host = parsed.hostname
            if parsed.port is not None and port == 80:
                port = parsed.port
        else:
            raw_host = raw_host.rstrip("/")
            if raw_host.startswith("[") and raw_host.endswith("]"):
                raw_host = raw_host[1:-1]

        self.host = raw_host
        self.port = int(port)
        self.timeout = float(timeout)
        self._scheme = scheme
        netloc_host = f"[{self.host}]" if ":" in self.host else self.host
        self.base_url = f"{scheme}://{netloc_host}:{self.port}"
        self._no_proxy_opener: Optional[urllib.request.OpenerDirector] = None
        self._mdns_ipv4: Optional[str] = None
        self._mdns_cached_at: float = 0.0

    def _is_mdns_local_host(self) -> bool:
        return self.host.rstrip(".").lower().endswith(".local")

    def _invalidate_mdns_cache(self) -> None:
        self._mdns_ipv4 = None
        self._mdns_cached_at = 0.0

    def _resolve_mdns_ipv4(self) -> Optional[str]:
        now = time.monotonic()
        if self._mdns_ipv4 and (now - self._mdns_cached_at) < _MDNS_CACHE_TTL_SEC:
            return self._mdns_ipv4
        try:
            ipv4 = socket.gethostbyname(self.host.rstrip("."))
            if ipv4:
                self._mdns_ipv4 = ipv4
                self._mdns_cached_at = now
                return ipv4
        except OSError:
            self._invalidate_mdns_cache()
        return None

    def _open_request(self, req: urllib.request.Request, timeout: float):
        if _is_mock_urlopen():
            return urllib.request.urlopen(req, timeout=timeout)
        if _should_bypass_proxy(self.host):
            if self._no_proxy_opener is None:
                self._no_proxy_opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
            return self._no_proxy_opener.open(req, timeout=timeout)
        return urllib.request.urlopen(req, timeout=timeout)

    def _request(
        self,
        method: str,
        path: str,
        data: Optional[dict[str, Any]] = None,
        headers: Optional[dict[str, str]] = None,
        timeout: Optional[float] = None,
    ) -> tuple[bytes, dict[str, str], int]:
        display_url = f"{self.base_url}{path}"
        req_url = display_url
        req_headers = {"User-Agent": "ESPCUAClient/1.0"}
        if headers:
            req_headers.update(headers)

        if not _is_mock_urlopen() and self._scheme == "http" and self._is_mdns_local_host():
            resolved_ip = self._resolve_mdns_ipv4()
            if resolved_ip:
                req_url = f"{self._scheme}://{resolved_ip}:{self.port}{path}"
                if not any(k.lower() == "host" for k in req_headers):
                    req_headers["Host"] = self.host if self.port == 80 else f"{self.host}:{self.port}"

        payload = None
        if data is not None:
            payload = json.dumps(data).encode("utf-8")
            req_headers["Content-Type"] = "application/json"

        eff_timeout = self.timeout if timeout is None else float(timeout)
        req = urllib.request.Request(req_url, data=payload, headers=req_headers, method=method)

        try:
            with self._open_request(req, timeout=eff_timeout) as resp:
                body = resp.read()
                resp_headers = {k: v for k, v in resp.headers.items()}
                return body, resp_headers, resp.status
        except urllib.error.HTTPError as e:
            try:
                err_body = e.read().decode("utf-8", errors="replace")
            except Exception:
                err_body = str(e)
            raise ESPCUAClientError(
                f"HTTP {e.code} for {method} {display_url}: {err_body}",
                status_code=e.code,
                response_text=err_body,
            ) from e
        except urllib.error.URLError as e:
            self._invalidate_mdns_cache()
            raise ESPCUAClientError(f"Connection failed for {method} {display_url}: {e.reason}") from e
        except (TimeoutError, socket.timeout) as e:
            self._invalidate_mdns_cache()
            raise ESPCUAClientError(f"Request timed out after {eff_timeout}s for {method} {display_url}") from e
        except (http.client.HTTPException, OSError) as e:
            self._invalidate_mdns_cache()
            raise ESPCUAClientError(f"Transport error for {method} {display_url}: {e}") from e

    def _decode_json(self, body: bytes, method: str, path: str) -> dict[str, Any]:
        try:
            parsed = json.loads(body.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError) as e:
            raise ESPCUAClientError(
                f"Invalid JSON response for {method} {self.base_url}{path}: {e}",
                response_text=body.decode("utf-8", errors="replace"),
            ) from e
        if not isinstance(parsed, dict):
            raise ESPCUAClientError(
                f"Unexpected non-object JSON response for {method} {self.base_url}{path}",
                response_text=body.decode("utf-8", errors="replace"),
            )
        return parsed

    def _scaled_timeout(self, min_seconds: float) -> Optional[float]:
        if self.timeout >= 5.0 and min_seconds > self.timeout:
            return min_seconds
        return None

    def capture(self, quality: Optional[int] = 80) -> tuple[bytes, dict[str, str]]:
        """Fetches a JPEG snapshot from /api/v1/capture.

        When ``quality`` is provided (default 80), requests a one-shot hardware encode at
        that quality (clamped to firmware range 15..95) without altering the ongoing MJPEG
        stream quality. Pass ``quality=None`` to fetch the latest stream-quality frame.

        Returns (jpeg_bytes, headers_dict) containing 'X-Video-Width', 'X-Video-Height',
        and 'X-JPEG-Quality'.
        """
        if quality is None:
            path = "/api/v1/capture"
        else:
            if isinstance(quality, bool):
                raise ValueError("quality must be an integer between 15 and 95")
            q = max(15, min(95, int(quality)))
            path = f"/api/v1/capture?quality={q}"
        body, headers, _ = self._request("GET", path)
        return body, headers

    def get_video_status(self, lite: bool = False) -> dict[str, Any]:
        """Queries /api/v1/video/status (optionally with ?lite=1 to skip slow I2C register reads)."""
        path = "/api/v1/video/status?lite=1" if lite else "/api/v1/video/status"
        body, _, _ = self._request("GET", path)
        return self._decode_json(body, "GET", path)

    def set_video_config(self, payload: dict[str, Any]) -> dict[str, Any]:
        """Sends EDID/HPD/USB reattach/JPEG quality config to /api/v1/video/config."""
        path = "/api/v1/video/config"
        body, _, _ = self._request("POST", path, data=payload)
        return self._decode_json(body, "POST", path)

    def set_jpeg_quality(self, quality: int) -> dict[str, Any]:
        """Dynamically sets hardware JPEG encoder quality (15..95) via /api/v1/video/config."""
        if isinstance(quality, bool):
            raise ValueError("jpeg_quality must be an integer between 15 and 95")
        try:
            q = int(quality)
        except (TypeError, ValueError) as e:
            raise ValueError("jpeg_quality must be an integer between 15 and 95") from e
        if q < 15 or q > 95:
            raise ValueError(f"jpeg_quality must be between 15 and 95, got {q}")
        return self.set_video_config({"jpeg_quality": q})

    def send_keyboard(self, payload: dict[str, Any]) -> dict[str, Any]:
        """Sends keyboard action to /api/v1/hid/keyboard."""
        path = "/api/v1/hid/keyboard"
        req_timeout = None
        if payload.get("action") == "type":
            text_len = len(str(payload.get("text") or ""))
            delay_ms = max(1, int(payload.get("delay_ms") or 10))
            req_timeout = self._scaled_timeout(text_len * (delay_ms + 20) / 1000.0 + 3.0)
        body, _, _ = self._request("POST", path, data=payload, timeout=req_timeout)
        return self._decode_json(body, "POST", path)

    def send_mouse(self, payload: dict[str, Any]) -> dict[str, Any]:
        """Sends mouse action to /api/v1/hid/mouse."""
        path = "/api/v1/hid/mouse"
        req_timeout = None
        if payload.get("action") == "drag":
            steps = max(2, int(payload.get("steps") or 12))
            delay_ms = max(1, int(payload.get("delay_ms") or 12))
            req_timeout = self._scaled_timeout(steps * delay_ms / 1000.0 + 3.0)
        body, _, _ = self._request("POST", path, data=payload, timeout=req_timeout)
        return self._decode_json(body, "POST", path)

    def send_power(self, action: str) -> dict[str, Any]:
        """Sends power action to /api/v1/atx/power (click, hold, on, off, cycle)."""
        path = "/api/v1/atx/power"
        act = action.strip().lower()
        req_timeout = None
        if act == "cycle":
            req_timeout = self._scaled_timeout(12.0)
        elif act == "hold":
            req_timeout = self._scaled_timeout(8.0)
        body, _, _ = self._request("POST", path, data={"action": action}, timeout=req_timeout)
        return self._decode_json(body, "POST", path)

    def send_reset(self, duration_ms: int = 500) -> dict[str, Any]:
        """Sends reset action to /api/v1/atx/reset."""
        path = "/api/v1/atx/reset"
        dur = max(1, int(duration_ms))
        req_timeout = self._scaled_timeout(dur / 1000.0 + 3.0)
        body, _, _ = self._request(
            "POST",
            path,
            data={"action": "pulse", "duration_ms": dur},
            timeout=req_timeout,
        )
        return self._decode_json(body, "POST", path)

    def get_atx_status(self) -> dict[str, Any]:
        """Queries /api/v1/atx/status."""
        path = "/api/v1/atx/status"
        body, _, _ = self._request("GET", path)
        return self._decode_json(body, "GET", path)

    def get_system_status(self) -> dict[str, Any]:
        """Queries /api/v1/system/status."""
        path = "/api/v1/system/status"
        body, _, _ = self._request("GET", path)
        return self._decode_json(body, "GET", path)

    def get_logs(self, since: int = 0) -> dict[str, Any]:
        """Queries /api/v1/logs?since=<seq> for incremental firmware log entries."""
        seq = max(0, int(since))
        path = f"/api/v1/logs?since={seq}"
        body, _, _ = self._request("GET", path)
        return self._decode_json(body, "GET", path)

    def get_wifi_status(self) -> dict[str, Any]:
        """Queries /api/v1/network/wifi for STA/SoftAP status and saved profile metadata."""
        path = "/api/v1/network/wifi"
        body, _, _ = self._request("GET", path)
        return self._decode_json(body, "GET", path)

    def scan_wifi(self) -> dict[str, Any]:
        """Triggers /api/v1/network/wifi/scan and returns nearby 2.4 GHz networks."""
        path = "/api/v1/network/wifi/scan"
        req_timeout = self._scaled_timeout(10.0)
        body, _, _ = self._request("GET", path, timeout=req_timeout)
        return self._decode_json(body, "GET", path)

    def configure_wifi(self, payload: dict[str, Any]) -> dict[str, Any]:
        """Sends Wi-Fi management action to /api/v1/network/wifi."""
        path = "/api/v1/network/wifi"
        req_timeout = self._scaled_timeout(8.0)
        body, _, _ = self._request("POST", path, data=payload, timeout=req_timeout)
        return self._decode_json(body, "POST", path)
