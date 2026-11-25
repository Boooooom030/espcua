#!/usr/bin/env python3
"""Sync ESPCUA firmware host/skill sources into workspace bundled skill and standalone espcua-driver git repo."""

from __future__ import annotations

import shutil
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent.parent
HOST_DIR = ROOT_DIR / "host"
SKILL_SRC = ROOT_DIR / ".agents" / "skills" / "espcua-driver"
REPO_DIR = ROOT_DIR / "espcua-driver"


def _copy_tree(src: Path, dst: Path) -> None:
    if dst.exists():
        shutil.rmtree(dst)
    shutil.copytree(
        src,
        dst,
        ignore=shutil.ignore_patterns("__pycache__", "*.pyc", ".DS_Store", "*.egg-info"),
    )


def sync() -> None:
    # 1. Keep workspace .agents/skills/espcua-driver/scripts/espcua/ 100% synced with host/espcua/
    ws_bundled = SKILL_SRC / "scripts" / "espcua"
    _copy_tree(HOST_DIR / "espcua", ws_bundled)
    for bin_name in ("espcua-driver", "espcua-mcp"):
        launcher = SKILL_SRC / "scripts" / bin_name
        if launcher.exists():
            launcher.chmod(0o755)

    if not REPO_DIR.is_dir():
        raise SystemExit(f"Standalone repo directory not found: {REPO_DIR}")

    for fname in ("pyproject.toml", "setup.py", "requirements.txt"):
        shutil.copy2(HOST_DIR / fname, REPO_DIR / fname)

    for tmpl in (".espcua.json.example", ".mcp.json.example", "AGENT_INSTALL.md"):
        src_tmpl = ROOT_DIR / tmpl
        if src_tmpl.is_file():
            shutil.copy2(src_tmpl, REPO_DIR / tmpl)

    _copy_tree(HOST_DIR / "espcua", REPO_DIR / "espcua")
    _copy_tree(SKILL_SRC, REPO_DIR / "skills" / "espcua-driver")

    bundled = REPO_DIR / "skills" / "espcua-driver" / "scripts" / "espcua"
    _copy_tree(HOST_DIR / "espcua", bundled)

    for bin_name in ("espcua-driver", "espcua-mcp"):
        launcher = REPO_DIR / "skills" / "espcua-driver" / "scripts" / bin_name
        if launcher.exists():
            launcher.chmod(0o755)

    print(f"Synced host/ and .agents/skills/espcua-driver/ -> {REPO_DIR}")


if __name__ == "__main__":
    sync()
