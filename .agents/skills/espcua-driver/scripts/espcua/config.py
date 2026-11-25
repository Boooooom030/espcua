"""Repository-level configuration discovery and resolution for ESPCUA."""

from __future__ import annotations

import json
import os
from typing import Any, Optional

DEFAULT_HOST = "espcua.local"
DEFAULT_PORT = 80
DEFAULT_TIMEOUT = 5.0

CONFIG_FILENAME = ".espcua.json"
LOCAL_CONFIG_FILENAME = ".espcua.local.json"

_VALID_EDID_PROFILES = {"720p", "1080p30", "1080p50", "1024x768"}


def _parse_bool_env(raw: str, env_name: str) -> bool:
    norm = raw.strip().lower()
    if norm in ("1", "true", "yes", "on"):
        return True
    if norm in ("0", "false", "no", "off"):
        return False
    raise ValueError(f"Invalid boolean value for {env_name}: {raw!r}")


def _parse_optional_int(value: Any, field: str, source: str, min_val: int, max_val: Optional[int] = None) -> int:
    if isinstance(value, bool) or not isinstance(value, int):
        raise ValueError(f"Config field '{field}' in {source} must be an integer")
    if value < min_val or (max_val is not None and value > max_val):
        bound = f"{min_val}..{max_val}" if max_val is not None else f">= {min_val}"
        raise ValueError(f"Config field '{field}' in {source} must be {bound}")
    return value


def _parse_optional_float(value: Any, field: str, source: str) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ValueError(f"Config field '{field}' in {source} must be a positive number")
    out = float(value)
    if out <= 0:
        raise ValueError(f"Config field '{field}' in {source} must be > 0")
    return out


def discover_config_files(start_dir: Optional[str] = None) -> list[str]:
    """Walks upward from start_dir (stopping at the nearest .git repo root) for repo configs.

    Returns loaded paths ordered from lowest to highest precedence:
    ``[.espcua.json, .espcua.local.json]`` (omitting files that do not exist).
    """
    cur = os.path.abspath(start_dir or os.getcwd())
    if os.path.isfile(cur):
        cur = os.path.dirname(cur)

    shared_path: Optional[str] = None
    local_path: Optional[str] = None

    while True:
        if shared_path is None:
            cand = os.path.join(cur, CONFIG_FILENAME)
            if os.path.isfile(cand):
                shared_path = cand
        if local_path is None:
            cand = os.path.join(cur, LOCAL_CONFIG_FILENAME)
            if os.path.isfile(cand):
                local_path = cand

        # Stop ascending after checking the repository root (.git file or directory).
        if os.path.exists(os.path.join(cur, ".git")):
            break

        parent = os.path.dirname(cur)
        if not parent or parent == cur:
            break
        cur = parent

    files: list[str] = []
    if shared_path:
        files.append(shared_path)
    if local_path:
        files.append(local_path)
    return files


def _read_config_file(path: str) -> dict[str, Any]:
    try:
        with open(path, "r", encoding="utf-8") as f:
            data = json.load(f)
    except OSError as e:
        raise ValueError(f"Unable to read ESPCUA config {path}: {e}") from e
    except json.JSONDecodeError as e:
        raise ValueError(f"Invalid JSON in ESPCUA config {path}: {e}") from e
    if not isinstance(data, dict):
        raise ValueError(f"ESPCUA config {path} must contain a JSON object")
    return data


def _apply_config_dict(
    resolved: dict[str, Any],
    sources: dict[str, str],
    data: dict[str, Any],
    source_label: str,
) -> None:
    if "host" in data and data["host"] is not None:
        if not isinstance(data["host"], str) or not data["host"].strip():
            raise ValueError(f"Config field 'host' in {source_label} must be a non-empty string")
        resolved["host"] = data["host"].strip()
        sources["host"] = source_label

    if "port" in data and data["port"] is not None:
        resolved["port"] = _parse_optional_int(data["port"], "port", source_label, 1, 65535)
        sources["port"] = source_label

    if "timeout" in data and data["timeout"] is not None:
        resolved["timeout"] = _parse_optional_float(data["timeout"], "timeout", source_label)
        sources["timeout"] = source_label

    if "screen_width" in data:
        if data["screen_width"] is None:
            resolved["screen_width"] = None
        else:
            resolved["screen_width"] = _parse_optional_int(data["screen_width"], "screen_width", source_label, 1)
        sources["screen_width"] = source_label

    if "screen_height" in data:
        if data["screen_height"] is None:
            resolved["screen_height"] = None
        else:
            resolved["screen_height"] = _parse_optional_int(data["screen_height"], "screen_height", source_label, 1)
        sources["screen_height"] = source_label

    if "default_edid" in data:
        val = data["default_edid"]
        if val is None or val == "":
            resolved["default_edid"] = None
        elif isinstance(val, str) and val in _VALID_EDID_PROFILES:
            resolved["default_edid"] = val
        else:
            raise ValueError(
                f"Config field 'default_edid' in {source_label} must be one of {sorted(_VALID_EDID_PROFILES)}"
            )
        sources["default_edid"] = source_label

    if "jpeg_quality" in data:
        val = data["jpeg_quality"]
        if val is None:
            resolved["jpeg_quality"] = None
        else:
            resolved["jpeg_quality"] = _parse_optional_int(val, "jpeg_quality", source_label, 15, 95)
        sources["jpeg_quality"] = source_label

    if "allow_power_control" in data:
        val = data["allow_power_control"]
        if val is not None and not isinstance(val, bool):
            raise ValueError(f"Config field 'allow_power_control' in {source_label} must be a boolean")
        resolved["allow_power_control"] = val
        sources["allow_power_control"] = source_label

    if "mcp_include_image" in data:
        val = data["mcp_include_image"]
        if val is not None and not isinstance(val, bool):
            raise ValueError(f"Config field 'mcp_include_image' in {source_label} must be a boolean")
        resolved["mcp_include_image"] = val
        sources["mcp_include_image"] = source_label

    for meta_key in ("name", "description"):
        if meta_key in data and data[meta_key] is not None:
            if not isinstance(data[meta_key], str):
                raise ValueError(f"Config field '{meta_key}' in {source_label} must be a string")
            resolved[meta_key] = data[meta_key]
            sources[meta_key] = source_label


def load_repo_config(
    start_dir: Optional[str] = None,
    *,
    host: Optional[str] = None,
    port: Optional[int] = None,
    timeout: Optional[float] = None,
    screen_width: Optional[int] = None,
    screen_height: Optional[int] = None,
    allow_power_control: Optional[bool] = None,
    mcp_include_image: Optional[bool] = None,
    environ: Optional[dict[str, str]] = None,
) -> dict[str, Any]:
    """Resolves ESPCUA runtime settings with repo-level discovery and clear precedence.

    Precedence (lowest -> highest):
      1. Built-in defaults (``host="espcua.local"``, ``port=80``, ``timeout=5.0``)
      2. ``.espcua.json`` (repo-shared defaults)
      3. ``.espcua.local.json`` (gitignored per-machine override)
      4. ``ESPCUA_CONFIG`` explicit JSON file path (if set)
      5. Environment variables (``ESPCUA_HOST``, ``ESPCUA_PORT``, ``ESPCUA_TIMEOUT``,
         ``ESPCUA_ALLOW_POWER_CONTROL``, ``ESPCUA_MCP_INCLUDE_IMAGE``)
      6. Explicit keyword arguments / CLI flags
    """
    env = os.environ if environ is None else environ
    resolved: dict[str, Any] = {
        "host": DEFAULT_HOST,
        "port": DEFAULT_PORT,
        "timeout": DEFAULT_TIMEOUT,
        "screen_width": None,
        "screen_height": None,
        "default_edid": None,
        "jpeg_quality": None,
        "allow_power_control": None,
        "mcp_include_image": None,
    }
    sources: dict[str, str] = {k: "default" for k in resolved}

    config_files = discover_config_files(start_dir=start_dir)
    explicit_cfg = (env.get("ESPCUA_CONFIG") or "").strip()
    if explicit_cfg:
        exp_path = os.path.abspath(os.path.expanduser(explicit_cfg))
        if not os.path.isfile(exp_path):
            raise ValueError(f"ESPCUA_CONFIG file not found: {exp_path}")
        if exp_path not in config_files:
            config_files.append(exp_path)

    for cfg_path in config_files:
        data = _read_config_file(cfg_path)
        _apply_config_dict(resolved, sources, data, cfg_path)

    # Environment variable overrides (empty strings ignored cleanly)
    env_host = (env.get("ESPCUA_HOST") or "").strip()
    if env_host:
        resolved["host"] = env_host
        sources["host"] = "env:ESPCUA_HOST"

    env_port = (env.get("ESPCUA_PORT") or "").strip()
    if env_port:
        try:
            parsed_port = int(env_port)
        except ValueError as e:
            raise ValueError(f"Invalid integer for ESPCUA_PORT: {env_port!r}") from e
        if parsed_port < 1 or parsed_port > 65535:
            raise ValueError(f"ESPCUA_PORT must be 1..65535, got {parsed_port}")
        resolved["port"] = parsed_port
        sources["port"] = "env:ESPCUA_PORT"

    env_timeout = (env.get("ESPCUA_TIMEOUT") or "").strip()
    if env_timeout:
        try:
            parsed_timeout = float(env_timeout)
        except ValueError as e:
            raise ValueError(f"Invalid float for ESPCUA_TIMEOUT: {env_timeout!r}") from e
        if parsed_timeout <= 0:
            raise ValueError(f"ESPCUA_TIMEOUT must be > 0, got {parsed_timeout}")
        resolved["timeout"] = parsed_timeout
        sources["timeout"] = "env:ESPCUA_TIMEOUT"

    env_power = (env.get("ESPCUA_ALLOW_POWER_CONTROL") or "").strip()
    if env_power:
        resolved["allow_power_control"] = _parse_bool_env(env_power, "ESPCUA_ALLOW_POWER_CONTROL")
        sources["allow_power_control"] = "env:ESPCUA_ALLOW_POWER_CONTROL"

    env_img = (env.get("ESPCUA_MCP_INCLUDE_IMAGE") or "").strip()
    if env_img:
        resolved["mcp_include_image"] = _parse_bool_env(env_img, "ESPCUA_MCP_INCLUDE_IMAGE")
        sources["mcp_include_image"] = "env:ESPCUA_MCP_INCLUDE_IMAGE"

    # Explicit argument overrides
    if host is not None and str(host).strip():
        resolved["host"] = str(host).strip()
        sources["host"] = "arg"
    if port is not None:
        resolved["port"] = _parse_optional_int(port, "port", "arg", 1, 65535)
        sources["port"] = "arg"
    if timeout is not None:
        resolved["timeout"] = _parse_optional_float(timeout, "timeout", "arg")
        sources["timeout"] = "arg"
    if screen_width is not None:
        resolved["screen_width"] = _parse_optional_int(screen_width, "screen_width", "arg", 1)
        sources["screen_width"] = "arg"
    if screen_height is not None:
        resolved["screen_height"] = _parse_optional_int(screen_height, "screen_height", "arg", 1)
        sources["screen_height"] = "arg"
    if allow_power_control is not None:
        resolved["allow_power_control"] = bool(allow_power_control)
        sources["allow_power_control"] = "arg"
    if mcp_include_image is not None:
        resolved["mcp_include_image"] = bool(mcp_include_image)
        sources["mcp_include_image"] = "arg"

    if (resolved["screen_width"] is None) != (resolved["screen_height"] is None):
        raise ValueError("screen_width and screen_height must be specified together")

    resolved["config_files"] = config_files
    resolved["sources"] = sources
    return resolved


def write_repo_config(
    target_dir: str,
    *,
    host: str = DEFAULT_HOST,
    port: int = DEFAULT_PORT,
    timeout: float = DEFAULT_TIMEOUT,
    allow_power_control: bool = False,
    mcp_include_image: Optional[bool] = None,
    shared: bool = False,
    overwrite: bool = False,
) -> str:
    """Writes `.espcua.local.json` (default) or `.espcua.json` (when shared=True)."""
    filename = CONFIG_FILENAME if shared else LOCAL_CONFIG_FILENAME
    dest_dir = os.path.abspath(target_dir or os.getcwd())
    os.makedirs(dest_dir, exist_ok=True)
    dest_path = os.path.join(dest_dir, filename)
    if os.path.exists(dest_path) and not overwrite:
        raise FileExistsError(f"Config file already exists: {dest_path} (pass --force to overwrite)")

    payload: dict[str, Any] = {
        "host": (host or "").strip() or DEFAULT_HOST,
        "port": int(port),
        "timeout": float(timeout),
        "allow_power_control": bool(allow_power_control),
    }
    if mcp_include_image is not None:
        payload["mcp_include_image"] = bool(mcp_include_image)
    with open(dest_path, "w", encoding="utf-8") as f:
        json.dump(payload, f, indent=2)
        f.write("\n")
    return dest_path
