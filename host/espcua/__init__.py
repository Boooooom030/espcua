"""ESPCUA: Host-side adapter for ESP32-P4 IP-KVM and CUA-Driver."""

from __future__ import annotations

from espcua.keymap import (
    KEYBOARD_MOD_NONE,
    KEYBOARD_MOD_LCTRL,
    KEYBOARD_MOD_LSHIFT,
    KEYBOARD_MOD_LALT,
    KEYBOARD_MOD_LGUI,
    KEYBOARD_MOD_RCTRL,
    KEYBOARD_MOD_RSHIFT,
    KEYBOARD_MOD_RALT,
    KEYBOARD_MOD_RGUI,
    char_to_hid,
    name_to_hid,
    parse_hotkey,
)
from espcua.client import ESPCUAClient, ESPCUAClientError
from espcua.config import (
    CONFIG_FILENAME,
    DEFAULT_HOST,
    DEFAULT_PORT,
    DEFAULT_TIMEOUT,
    LOCAL_CONFIG_FILENAME,
    discover_config_files,
    load_repo_config,
    write_repo_config,
)
from espcua.adapter import ESPCUADriver
from espcua.mcp_server import ESPCUAMCPServer

__all__ = [
    "CONFIG_FILENAME",
    "DEFAULT_HOST",
    "DEFAULT_PORT",
    "DEFAULT_TIMEOUT",
    "ESPCUAClient",
    "ESPCUAClientError",
    "ESPCUADriver",
    "ESPCUAMCPServer",
    "KEYBOARD_MOD_NONE",
    "KEYBOARD_MOD_LCTRL",
    "KEYBOARD_MOD_LSHIFT",
    "KEYBOARD_MOD_LALT",
    "KEYBOARD_MOD_LGUI",
    "KEYBOARD_MOD_RCTRL",
    "KEYBOARD_MOD_RSHIFT",
    "KEYBOARD_MOD_RALT",
    "KEYBOARD_MOD_RGUI",
    "LOCAL_CONFIG_FILENAME",
    "char_to_hid",
    "discover_config_files",
    "load_repo_config",
    "name_to_hid",
    "parse_hotkey",
    "write_repo_config",
]

__version__ = "1.1.0"
