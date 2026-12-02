#!/usr/bin/env python3
"""Sync or verify ESPCUA host/skill sources with workspace bundled skill and espcua-driver submodule."""

from __future__ import annotations

import argparse
import shutil
import sys
from pathlib import Path
from typing import Optional

ROOT_DIR = Path(__file__).resolve().parent.parent
HOST_DIR = ROOT_DIR / "host"
SKILL_SRC = ROOT_DIR / ".agents" / "skills" / "espcua-driver"
REPO_DIR = ROOT_DIR / "espcua-driver"

IGNORED_NAMES = {"__pycache__", ".DS_Store", ".pytest_cache"}
IGNORED_SUFFIXES = (".pyc", ".pyo", ".pyd", ".egg-info")


def _is_ignored(path: Path) -> bool:
    for part in path.parts:
        if part in IGNORED_NAMES or part.endswith(IGNORED_SUFFIXES):
            return True
    return False


def _collect_rel_files(root: Path) -> dict[str, bytes]:
    files: dict[str, bytes] = {}
    if not root.is_dir():
        return files
    for p in sorted(root.rglob("*")):
        rel = p.relative_to(root)
        if _is_ignored(rel) or not p.is_file():
            continue
        files[rel.as_posix()] = p.read_bytes()
    return files


def _compare_trees(label: str, src: Path, dst: Path) -> list[str]:
    diffs: list[str] = []
    a = _collect_rel_files(src)
    b = _collect_rel_files(dst)
    for key in sorted(set(a) | set(b)):
        if key not in a:
            diffs.append(f"{label}: extra file in {dst / key}")
        elif key not in b:
            diffs.append(f"{label}: missing file {dst / key}")
        elif a[key] != b[key]:
            diffs.append(f"{label}: content mismatch in {dst / key}")
    return diffs


def _compare_file(src: Path, dst: Path) -> list[str]:
    if not src.is_file():
        return []
    if not dst.is_file():
        return [f"missing file: {dst}"]
    if src.read_bytes() != dst.read_bytes():
        return [f"content mismatch: {dst} vs {src}"]
    return []


def _copy_tree(src: Path, dst: Path) -> None:
    if dst.exists():
        shutil.rmtree(dst)
    shutil.copytree(
        src,
        dst,
        ignore=shutil.ignore_patterns("__pycache__", "*.pyc", ".DS_Store", "*.egg-info"),
    )


def _submodule_populated(repo_dir: Path) -> bool:
    return (repo_dir / "pyproject.toml").is_file() and (repo_dir / "espcua").is_dir()


def check_parity(require_submodule: bool = False) -> int:
    errors: list[str] = []
    ws_bundled = SKILL_SRC / "scripts" / "espcua"
    errors.extend(_compare_trees("workspace-skill", HOST_DIR / "espcua", ws_bundled))

    if _submodule_populated(REPO_DIR):
        for fname in ("pyproject.toml", "setup.py", "requirements.txt"):
            errors.extend(_compare_file(HOST_DIR / fname, REPO_DIR / fname))
        for tmpl in (".espcua.json.example", ".mcp.json.example", "AGENT_INSTALL.md"):
            errors.extend(_compare_file(ROOT_DIR / tmpl, REPO_DIR / tmpl))
        errors.extend(_compare_trees("submodule-pkg", HOST_DIR / "espcua", REPO_DIR / "espcua"))
        errors.extend(_compare_trees("submodule-skill", SKILL_SRC, REPO_DIR / "skills" / "espcua-driver"))
    elif require_submodule:
        errors.append(
            f"espcua-driver submodule is not initialized at {REPO_DIR} "
            "(run: git submodule update --init --recursive)"
        )
    else:
        print(f"Note: {REPO_DIR} submodule not populated; checked host/ <-> .agents/skills/ parity only.")

    if errors:
        for err in errors:
            print(f"DRIFT: {err}", file=sys.stderr)
        return 1

    print("OK: host/, .agents/skills/espcua-driver/, and espcua-driver submodule are in sync.")
    return 0


def sync(require_submodule: bool = False) -> int:
    # 1. Keep workspace .agents/skills/espcua-driver/scripts/espcua/ 100% synced with host/espcua/
    ws_bundled = SKILL_SRC / "scripts" / "espcua"
    _copy_tree(HOST_DIR / "espcua", ws_bundled)
    for bin_name in ("espcua-driver", "espcua-mcp"):
        launcher = SKILL_SRC / "scripts" / bin_name
        if launcher.exists():
            launcher.chmod(0o755)

    # 2. Sync into espcua-driver submodule when initialized
    if not _submodule_populated(REPO_DIR):
        msg = (
            f"Synced host/espcua -> {ws_bundled} "
            f"(skipped submodule {REPO_DIR}: run 'git submodule update --init --recursive' to populate)."
        )
        if require_submodule:
            print(f"Error: {REPO_DIR} submodule is not initialized.", file=sys.stderr)
            return 1
        print(msg)
        return 0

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
    return 0


def main(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--check",
        action="store_true",
        help="Verify byte-for-byte parity without modifying files",
    )
    parser.add_argument(
        "--require-submodule",
        action="store_true",
        help="Fail if the espcua-driver git submodule is not initialized",
    )
    args = parser.parse_args(argv)
    if args.check:
        return check_parity(require_submodule=args.require_submodule)
    return sync(require_submodule=args.require_submodule)


if __name__ == "__main__":
    raise SystemExit(main())
