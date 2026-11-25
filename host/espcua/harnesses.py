"""Universal repo-local multi-harness projector for ESPCUA (AGY, Claude Code, Codex, DeepSeek dsh, Cursor)."""

from __future__ import annotations

import json
import os
import re
import shutil
import stat
from pathlib import Path
from typing import Any, Iterable, Optional

SKILL_NAME = "espcua-driver"
MCP_SERVER_NAME = "espcua"
MCP_REL_SCRIPT = ".agents/skills/espcua-driver/scripts/espcua-mcp"
AGY_PLUGIN_REL_MCP_SCRIPT = "../../skills/espcua-driver/scripts/espcua-mcp"

SUPPORTED_HARNESSES = ("agy", "claude", "codex", "dsh", "cursor")
DEFAULT_PROJECT_HARNESSES = ("agy", "claude", "codex", "dsh")

_HARNESS_ALIASES = {
    "agy": "agy",
    "antigravity": "agy",
    "gemini": "agy",
    "claude": "claude",
    "claude-code": "claude",
    "claudecode": "claude",
    "codex": "codex",
    "openai": "codex",
    "dsh": "dsh",
    "deepseek": "dsh",
    "deepseek-harness": "dsh",
    "cursor": "cursor",
}

_TOML_TABLE_RE = re.compile(r"^\s*\[([^\[\]]+)\]\s*(?:#.*)?$")


def parse_harnesses(raw_items: Optional[Iterable[str]], default: Iterable[str] = DEFAULT_PROJECT_HARNESSES) -> list[str]:
    """Normalizes comma-separated or repeated harness names into canonical ordered list."""
    if not raw_items:
        return list(default)
    tokens: list[str] = []
    for item in raw_items:
        if not item:
            continue
        for part in str(item).split(","):
            tok = part.strip().lower()
            if tok:
                tokens.append(tok)
    if not tokens:
        return list(default)
    if "all" in tokens:
        return list(SUPPORTED_HARNESSES)
    out: list[str] = []
    for tok in tokens:
        canon = _HARNESS_ALIASES.get(tok)
        if not canon:
            valid = ", ".join((*SUPPORTED_HARNESSES, "all"))
            raise ValueError(f"Unsupported harness {tok!r} (expected one of: {valid})")
        if canon not in out:
            out.append(canon)
    return out


def _remove_path(path: Path) -> bool:
    if path.is_symlink() or path.is_file():
        path.unlink()
        return True
    if path.is_dir():
        shutil.rmtree(path)
        return True
    return False


def _prune_empty_dirs(start: Path, stop_at: Path) -> None:
    cur = start
    stop_resolved = stop_at.resolve()
    while cur != stop_resolved and cur.exists():
        try:
            if cur.is_dir() and not cur.is_symlink() and not any(cur.iterdir()):
                cur.rmdir()
                cur = cur.parent
                continue
        except OSError:
            pass
        break


def _make_executable(path: Path) -> None:
    if os.name == "nt" or not path.exists():
        return
    try:
        mode = path.stat().st_mode
        path.chmod(mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    except OSError:
        pass


def _copy_skill_clean(src: Path, dst: Path) -> None:
    _remove_path(dst)
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(
        src,
        dst,
        ignore=shutil.ignore_patterns("__pycache__", "*.pyc", ".DS_Store", "*.egg-info"),
    )
    _make_executable(dst / "scripts" / SKILL_NAME)
    _make_executable(dst / "scripts" / "espcua-mcp")


def _mount_skill_alias(canonical_skill: Path, alias_dst: Path, prefer_symlink: bool = True) -> str:
    """Mounts alias_dst -> canonical_skill using a portable relative symlink (copy fallback on Windows)."""
    _remove_path(alias_dst)
    alias_dst.parent.mkdir(parents=True, exist_ok=True)
    if prefer_symlink and os.name != "nt":
        rel_target = os.path.relpath(str(canonical_skill), str(alias_dst.parent))
        try:
            alias_dst.symlink_to(rel_target, target_is_directory=True)
            return f"{alias_dst} -> {rel_target}"
        except OSError:
            pass
    _copy_skill_clean(canonical_skill, alias_dst)
    return str(alias_dst)


def upsert_mcp_json_file(
    mcp_path: Path,
    *,
    command: str = "python3",
    args: Optional[list[str]] = None,
    server_name: str = MCP_SERVER_NAME,
) -> Path:
    """Non-destructively inserts or updates mcpServers.<server_name> in a JSON MCP config file."""
    data: dict[str, Any] = {}
    if mcp_path.exists():
        try:
            parsed = json.loads(mcp_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            raise ValueError(f"Existing {mcp_path} is not valid JSON: {exc}") from exc
        if not isinstance(parsed, dict):
            raise ValueError(f"Existing {mcp_path} must contain a JSON object")
        data = parsed

    servers = data.get("mcpServers")
    if servers is None:
        servers = {}
        data["mcpServers"] = servers
    elif not isinstance(servers, dict):
        raise ValueError(f"Existing {mcp_path} has non-object 'mcpServers'")

    servers[server_name] = {
        "command": command,
        "args": list(args if args is not None else [MCP_REL_SCRIPT]),
    }
    mcp_path.parent.mkdir(parents=True, exist_ok=True)
    mcp_path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    return mcp_path


def remove_mcp_json_file(mcp_path: Path, *, server_name: str = MCP_SERVER_NAME) -> Optional[str]:
    """Removes mcpServers.<server_name> from a JSON MCP config, deleting the file if empty."""
    if not mcp_path.is_file():
        return None
    try:
        data = json.loads(mcp_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return None
    if not isinstance(data, dict):
        return None
    servers = data.get("mcpServers")
    if not isinstance(servers, dict) or server_name not in servers:
        return None
    del servers[server_name]
    if not servers and set(data.keys()) == {"mcpServers"}:
        mcp_path.unlink()
        return f"{mcp_path} (removed)"
    mcp_path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    return f"{mcp_path} (removed mcpServers.{server_name})"


def _strip_codex_mcp_section(text: str, server_name: str = MCP_SERVER_NAME) -> tuple[str, bool]:
    """Removes [mcp_servers.<server_name>] (and subtables) while preserving all other TOML lines."""
    target = f"mcp_servers.{server_name}"
    target_prefix = f"{target}."
    kept: list[str] = []
    skipping = False
    removed = False

    for line in text.splitlines(keepends=True):
        m = _TOML_TABLE_RE.match(line)
        if m:
            raw_hdr = m.group(1).strip()
            norm_hdr = ".".join(part.strip().strip('"').strip("'") for part in raw_hdr.split("."))
            if norm_hdr == target or norm_hdr.startswith(target_prefix):
                skipping = True
                removed = True
                continue
            skipping = False
        if not skipping:
            kept.append(line)

    out = "".join(kept)
    return out, removed


def upsert_codex_toml_file(
    toml_path: Path,
    *,
    command: str = "python3",
    args: Optional[list[str]] = None,
    server_name: str = MCP_SERVER_NAME,
) -> Path:
    """Surgically inserts or replaces [mcp_servers.<server_name>] in Codex config.toml."""
    existing = toml_path.read_text(encoding="utf-8") if toml_path.is_file() else ""
    cleaned, _ = _strip_codex_mcp_section(existing, server_name=server_name)
    cleaned = cleaned.rstrip()

    eff_args = list(args if args is not None else [MCP_REL_SCRIPT])
    args_toml = ", ".join(json.dumps(a) for a in eff_args)
    block = (
        f"[mcp_servers.{server_name}]\n"
        f"command = {json.dumps(command)}\n"
        f"args = [{args_toml}]\n"
    )
    new_text = f"{cleaned}\n\n{block}" if cleaned else block
    toml_path.parent.mkdir(parents=True, exist_ok=True)
    toml_path.write_text(new_text, encoding="utf-8")
    return toml_path


def remove_codex_toml_file(toml_path: Path, *, server_name: str = MCP_SERVER_NAME) -> Optional[str]:
    """Surgically removes [mcp_servers.<server_name>] from Codex config.toml, unlinking if empty."""
    if not toml_path.is_file():
        return None
    existing = toml_path.read_text(encoding="utf-8")
    cleaned, removed = _strip_codex_mcp_section(existing, server_name=server_name)
    if not removed:
        return None
    if not cleaned.strip():
        toml_path.unlink()
        return f"{toml_path} (removed)"
    toml_path.write_text(cleaned.rstrip() + "\n", encoding="utf-8")
    return f"{toml_path} (removed [mcp_servers.{server_name}])"


def write_agy_workspace_plugin(project_root: Path, *, mcp_args: Optional[list[str]] = None) -> Path:
    """Creates <repo>/.agents/plugins/espcua-driver/{plugin.json, mcp_config.json} for Antigravity."""
    plugin_dir = project_root / ".agents" / "plugins" / SKILL_NAME
    plugin_dir.mkdir(parents=True, exist_ok=True)
    manifest = {
        "name": SKILL_NAME,
        "displayName": "ESPCUA Driver",
        "version": "1.2.0",
        "description": "Repo-local ESP32-P4 + C790 hardware IP-KVM MCP server and skill.",
    }
    mcp_cfg = {
        "mcpServers": {
            MCP_SERVER_NAME: {
                "command": "python3",
                "args": list(mcp_args if mcp_args is not None else [AGY_PLUGIN_REL_MCP_SCRIPT]),
            }
        }
    }
    (plugin_dir / "plugin.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    (plugin_dir / "mcp_config.json").write_text(json.dumps(mcp_cfg, indent=2) + "\n", encoding="utf-8")
    return plugin_dir


def write_dsh_cordis_snippet(project_root: Path, *, extra_mcp_args: Optional[list[str]] = None) -> Path:
    """Writes a ready-to-merge Cordis patch snippet for DeepSeek Harness (@deepseek-ai/dsh-mcp-client)."""
    dsh_dir = project_root / ".dsh"
    dsh_dir.mkdir(parents=True, exist_ok=True)
    abs_script = (project_root / MCP_REL_SCRIPT).resolve()
    full_args = [str(abs_script), "--cwd", str(project_root.resolve())]
    if extra_mcp_args:
        full_args.extend(extra_mcp_args)
    args_yaml = ", ".join(json.dumps(a) for a in full_args)
    snippet = (
        "# Merge into ~/.dsh/profiles/<profile>/cordis.patch.yml if using profile-scoped DeepSeek Harness:\n"
        "- insert:\n"
        "  - id: mcp-espcua\n"
        "    name: '@deepseek-ai/dsh-mcp-client'\n"
        "    config:\n"
        f"      serverName: {MCP_SERVER_NAME}\n"
        "      transport: stdio\n"
        "      command: python3\n"
        f"      args: [{args_yaml}]\n"
    )
    out_path = dsh_dir / "cordis.espcua.yml"
    out_path.write_text(snippet, encoding="utf-8")
    return out_path


def ensure_gitignore_entries(project_root: Path, entries: Iterable[str]) -> list[str]:
    gi = project_root / ".gitignore"
    if not gi.is_file():
        return []
    text = gi.read_text(encoding="utf-8")
    existing = {line.strip() for line in text.splitlines()}
    added = [e for e in entries if e and e not in existing]
    if not added:
        return []
    suffix = "" if (not text or text.endswith("\n")) else "\n"
    gi.write_text(f"{text}{suffix}" + "\n".join(added) + "\n", encoding="utf-8")
    return added


def setup_project_harnesses(
    project_root: Path,
    *,
    harnesses: Iterable[str] = DEFAULT_PROJECT_HARNESSES,
    enable_mcp: bool = True,
    prefer_symlink: bool = True,
    extra_mcp_args: Optional[list[str]] = None,
    gitignore_mounts: bool = False,
) -> dict[str, Any]:
    """Projects canonical <repo>/.agents/skills/espcua-driver across requested agent harnesses."""
    proj = project_root.expanduser().resolve()
    canonical_skill = proj / ".agents" / "skills" / SKILL_NAME
    if not (canonical_skill / "SKILL.md").is_file():
        raise FileNotFoundError(
            f"Canonical skill not found at {canonical_skill}. "
            "Run from a repository containing .agents/skills/espcua-driver or install via install.py --project."
        )

    selected = parse_harnesses(harnesses)
    rel_mcp_args = [MCP_REL_SCRIPT, *(extra_mcp_args or [])]
    agy_mcp_args = [AGY_PLUGIN_REL_MCP_SCRIPT, *(extra_mcp_args or [])]

    skills_mounted: list[str] = [str(canonical_skill)]
    mcp_written: list[str] = []
    ignore_candidates: list[str] = []

    for h in selected:
        if h == "agy":
            if enable_mcp:
                p_dir = write_agy_workspace_plugin(proj, mcp_args=agy_mcp_args)
                mcp_written.append(str(p_dir / "mcp_config.json"))
                ignore_candidates.append(".agents/plugins/espcua-driver/")
        elif h == "claude":
            claude_skill = proj / ".claude" / "skills" / SKILL_NAME
            skills_mounted.append(_mount_skill_alias(canonical_skill, claude_skill, prefer_symlink=prefer_symlink))
            ignore_candidates.append(".claude/skills/espcua-driver")
            if enable_mcp:
                mcp_written.append(str(upsert_mcp_json_file(proj / ".mcp.json", args=rel_mcp_args)))
                ignore_candidates.append(".mcp.json")
        elif h == "codex":
            if enable_mcp:
                mcp_written.append(str(upsert_codex_toml_file(proj / ".codex" / "config.toml", args=rel_mcp_args)))
                ignore_candidates.append(".codex/config.toml")
        elif h == "dsh":
            dsh_skill = proj / ".dsh" / "skills" / SKILL_NAME
            skills_mounted.append(_mount_skill_alias(canonical_skill, dsh_skill, prefer_symlink=prefer_symlink))
            ignore_candidates.append(".dsh/")
            if enable_mcp:
                mcp_written.append(str(upsert_mcp_json_file(proj / ".dsh" / "mcp.json", args=rel_mcp_args)))
                mcp_written.append(str(write_dsh_cordis_snippet(proj, extra_mcp_args=extra_mcp_args)))
        elif h == "cursor":
            if enable_mcp:
                mcp_written.append(str(upsert_mcp_json_file(proj / ".cursor" / "mcp.json", args=rel_mcp_args)))
                ignore_candidates.append(".cursor/mcp.json")

    gitignored: list[str] = []
    if gitignore_mounts:
        gitignored = ensure_gitignore_entries(proj, ignore_candidates)

    return {
        "status": "ok",
        "project": str(proj),
        "harnesses": selected,
        "skills": skills_mounted,
        "mcp_configs": mcp_written,
        "gitignore_added": gitignored,
    }


def teardown_project_harnesses(
    project_root: Path,
    *,
    harnesses: Optional[Iterable[str]] = None,
    remove_canonical_skill: bool = False,
    remove_local_config: bool = False,
) -> dict[str, Any]:
    """Cleanly removes projected harness skills/MCP configs from project_root without clobbering unrelated entries."""
    proj = project_root.expanduser().resolve()
    selected = parse_harnesses(harnesses, default=SUPPORTED_HARNESSES)
    removed: list[str] = []

    if "agy" in selected:
        agy_plugin = proj / ".agents" / "plugins" / SKILL_NAME
        if _remove_path(agy_plugin):
            removed.append(str(agy_plugin))
            _prune_empty_dirs(proj / ".agents" / "plugins", proj)

    if "claude" in selected:
        claude_skill = proj / ".claude" / "skills" / SKILL_NAME
        if _remove_path(claude_skill):
            removed.append(str(claude_skill))
            _prune_empty_dirs(proj / ".claude" / "skills", proj)
        res_mcp = remove_mcp_json_file(proj / ".mcp.json")
        if res_mcp:
            removed.append(res_mcp)

    if "codex" in selected:
        res_toml = remove_codex_toml_file(proj / ".codex" / "config.toml")
        if res_toml:
            removed.append(res_toml)
            _prune_empty_dirs(proj / ".codex", proj)

    if "dsh" in selected:
        dsh_skill = proj / ".dsh" / "skills" / SKILL_NAME
        if _remove_path(dsh_skill):
            removed.append(str(dsh_skill))
        res_dsh_mcp = remove_mcp_json_file(proj / ".dsh" / "mcp.json")
        if res_dsh_mcp:
            removed.append(res_dsh_mcp)
        cordis_yml = proj / ".dsh" / "cordis.espcua.yml"
        if _remove_path(cordis_yml):
            removed.append(str(cordis_yml))
        _prune_empty_dirs(proj / ".dsh" / "skills", proj)
        _prune_empty_dirs(proj / ".dsh", proj)

    if "cursor" in selected:
        res_cur = remove_mcp_json_file(proj / ".cursor" / "mcp.json")
        if res_cur:
            removed.append(res_cur)
            _prune_empty_dirs(proj / ".cursor", proj)

    if remove_canonical_skill:
        canon = proj / ".agents" / "skills" / SKILL_NAME
        if _remove_path(canon):
            removed.append(str(canon))
            _prune_empty_dirs(proj / ".agents" / "skills", proj)

    if remove_local_config:
        local_cfg = proj / ".espcua.local.json"
        if _remove_path(local_cfg):
            removed.append(str(local_cfg))

    return {
        "status": "ok",
        "project": str(proj),
        "removed": removed,
    }
