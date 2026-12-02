#!/usr/bin/env python3
"""Build portable distribution archives for the espcua-driver skill, MCP server & CLI."""

from __future__ import annotations

import os
import shutil
import stat
import tarfile
import tempfile
import zipfile
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent.parent
HOST_DIR = ROOT_DIR / "host"
SKILL_DIR = ROOT_DIR / "espcua-driver" / "skills" / "espcua-driver"
DIST_DIR = ROOT_DIR / "dist"
BUNDLE_NAME = "espcua-driver-skill"


BUNDLE_README = """# ESPCUA Driver Repo-Level Skill, MCP Server & CLI Portable Bundle (`espcua-driver`)

通用离线安装包：为 **Antigravity (AGY) / Claude Code / OpenAI Codex / DeepSeek Harness (`dsh`) / Cursor** 等 Agent 提供**仓库级（单仓库零全局污染）**或全局硬件级 IP-KVM 控制能力（纯 Python 3.8+ 标准库，**零第三方依赖**）。

Universal offline bundle for installing the `espcua-driver` IP-KVM skill, zero-dependency stdio MCP server (`espcua-mcp`), and CLI (**zero third-party runtime dependencies**, Python 3.8+ standard library only).

---

## 推荐方式：单仓库多 Harness 接入（零全局污染）/ Repo-Local Install (Recommended)

将 Skill + 各家 Harness 的仓库级 MCP 配置 + 仓库本地配置一键接入到指定业务仓库中，不修改 `~/.local` 或任何全局 Agent 目录：

```bash
tar -xzf espcua-driver-skill.tar.gz
cd espcua-driver-skill

# 默认一键挂载 AGY + Claude Code + Codex + DeepSeek dsh（相对路径、零全局写入）
./install.sh --project /path/to/your-repo --mcp --host espcua.local

# 若底层是纯文本模型（如 deepseek-chat / deepseek-reasoner），加 --no-inline-image 自动落盘返回截图路径
./install.sh --project /path/to/your-repo --mcp --harnesses dsh --host 192.168.6.146 --no-inline-image
```

### Windows (PowerShell / CMD)

解压 `espcua-driver-skill.zip` 后运行：

```powershell
python install.py --project C:\path\to\your-repo --mcp --host espcua.local
```

安装完成后，在该仓库中即可直接：
- 由支持 `.mcp.json` 的 Agent 自动加载 `espcua` MCP Server（截图直接以原生 `image/jpeg` 返回）；
- 或直接执行 `./.agents/skills/espcua-driver/scripts/espcua-driver status`。

---

## 可选：全局安装 / Optional Global Install

```bash
# 默认安装全局 CLI (espcua-driver + espcua-mcp) + 本机已安装的 Agent
./install.sh

# 强制写入全部 4 个全局 Agent 目录 (Antigravity, Claude Code, Codex, ~/.agents/skills)
./install.sh --all
```

---

## 常用安装选项 / Installer Options

- `--project <dir>`：**仓库级独立安装**到 `<dir>/.agents/skills/espcua-driver`（默认不安装全局 CLI、不污染全局目录）。
- `--mcp`：配合 `--project` 创建或合并 `<dir>/.mcp.json`，注册 `espcua` stdio MCP Server（保留已有其他 MCP 配置）。
- `--claude-project`：配合 `--project` 同步安装 `<dir>/.claude/skills/espcua-driver`。
- `--host <host>`：配合 `--project` 写入 `<dir>/.espcua.local.json`（默认 `"allow_power_control": false`）并追加到 `<dir>/.gitignore`。
- `--allow-power-control`：配合 `--host` 将生成的 `.espcua.local.json` 设为允许 ATX 电源操作。
- `--global-cli`：配合 `--project` 时额外安装全局 CLI（`espcua-driver` + `espcua-mcp`）。
- `--all`：同时安装到全部 4 个全局 Agent 目录。
- `--agent <antigravity|claude|codex|agents>`：仅安装到指定全局 Agent（可重复指定）。
- `--skill-only`：全局模式下仅安装 Skill 目录（内置零依赖 `scripts/espcua-driver` 与 `scripts/espcua-mcp`）。
- `--standalone-cli`：跳过 `uv` / `pipx`，直接部署到 `~/.local/bin`。
- `--uninstall`：卸载已安装的 Skill / MCP 配置 / 独立部署 CLI（配合 `--project <dir>` 仅清理该仓库）。

---

## 使用示例 / Quick Usage

```bash
# 在目标仓库中查看当前解析的配置（支持 .espcua.json / .espcua.local.json / 默认 espcua.local）
./.agents/skills/espcua-driver/scripts/espcua-driver config show
./.agents/skills/espcua-driver/scripts/espcua-driver status
./.agents/skills/espcua-driver/scripts/espcua-driver screenshot -o /tmp/screen.jpg
./.agents/skills/espcua-driver/scripts/espcua-driver quality 75
./.agents/skills/espcua-driver/scripts/espcua-driver wifi status
```
"""


INSTALL_SH = """#!/usr/bin/env sh
set -eu
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if command -v python3 >/dev/null 2>&1; then
    exec python3 "$SCRIPT_DIR/install.py" "$@"
elif command -v python >/dev/null 2>&1; then
    exec python "$SCRIPT_DIR/install.py" "$@"
else
    echo "Error: python3 (>= 3.8) is required to run install.py" >&2
    exit 1
fi
"""


INSTALL_PY = r'''#!/usr/bin/env python3
"""Cross-platform offline installer for espcua-driver repo-local/global skills, MCP server, and CLI."""

from __future__ import annotations

import argparse
import json
import os
import shutil
import stat
import subprocess
import sys
from pathlib import Path
from typing import Optional

BUNDLE_ROOT = Path(__file__).resolve().parent
HOST_IMPORT_DIR = BUNDLE_ROOT / "host"
if str(HOST_IMPORT_DIR) not in sys.path:
    sys.path.insert(0, str(HOST_IMPORT_DIR))

from espcua.harnesses import (  # noqa: E402
    DEFAULT_PROJECT_HARNESSES,
    SKILL_NAME,
    ensure_gitignore_entries,
    parse_harnesses,
    setup_project_harnesses,
    teardown_project_harnesses,
)

MCP_BIN_NAME = "espcua-mcp"
PACKAGE_NAME = "espcua"


def _agent_dirs(home: Path) -> dict[str, Path]:
    return {
        "antigravity": home / ".gemini" / "config" / "skills",
        "claude": home / ".claude" / "skills",
        "codex": home / ".codex" / "skills",
        "dsh": home / ".dsh" / "skills",
        "agents": home / ".agents" / "skills",
    }


def _default_agent_targets(home: Path) -> list[str]:
    targets = ["agents", "antigravity"]
    if (home / ".claude").exists():
        targets.append("claude")
    if (home / ".codex").exists():
        targets.append("codex")
    if (home / ".dsh").exists():
        targets.append("dsh")
    return targets


def _remove_path(path: Path) -> bool:
    if path.is_symlink() or path.is_file():
        path.unlink()
        return True
    if path.is_dir():
        shutil.rmtree(path)
        return True
    return False


def _copy_tree_clean(src: Path, dst: Path) -> None:
    _remove_path(dst)
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(
        src,
        dst,
        ignore=shutil.ignore_patterns("__pycache__", "*.pyc", ".DS_Store", "*.egg-info"),
    )


def _make_executable(path: Path) -> None:
    if os.name == "nt" or not path.exists():
        return
    try:
        mode = path.stat().st_mode
        path.chmod(mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    except OSError:
        pass


def _write_project_host_config(
    project_root: Path,
    host: str,
    allow_power_control: bool,
    mcp_include_image: Optional[bool] = None,
) -> list[str]:
    written: list[str] = []
    local_cfg = project_root / ".espcua.local.json"
    payload: dict = {
        "host": (host or "").strip() or "espcua.local",
        "port": 80,
        "timeout": 5.0,
        "allow_power_control": bool(allow_power_control),
    }
    if mcp_include_image is not None:
        payload["mcp_include_image"] = bool(mcp_include_image)
    local_cfg.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    written.append(str(local_cfg))

    example_cfg = project_root / ".espcua.json.example"
    if not example_cfg.exists():
        example_cfg.write_text(
            json.dumps(
                {"host": "espcua.local", "port": 80, "timeout": 5.0, "allow_power_control": False},
                indent=2,
            )
            + "\n",
            encoding="utf-8",
        )
        written.append(str(example_cfg))

    if ensure_gitignore_entries(project_root, [".espcua.local.json"]):
        written.append(f"{project_root / '.gitignore'} (+ .espcua.local.json)")
    return written


def _try_tool_install(host_src: Path) -> Optional[str]:
    for tool in ("uv", "pipx"):
        exe = shutil.which(tool)
        if not exe:
            continue
        cmd = (
            [exe, "tool", "install", "--force", str(host_src)]
            if tool == "uv"
            else [exe, "install", "--force", str(host_src)]
        )
        print(f"Trying {tool} install from {host_src} ...")
        try:
            proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
        except OSError:
            continue
        if proc.returncode == 0:
            print(f"Installed CLI cleanly via {tool}.")
            return tool
        err_preview = (proc.stderr or proc.stdout or "").strip().splitlines()
        msg = err_preview[-1] if err_preview else f"exit code {proc.returncode}"
        print(f"Note: {tool} install unavailable offline ({msg}); using zero-dependency fallback.")
    return None


def _write_standalone_launcher(bin_dir: Path, name: str, import_root: Path, module: str) -> Path:
    py_exec = sys.executable or "python3"
    shebang = "#!/usr/bin/env python3" if os.name != "nt" else f"#!{py_exec}"
    launcher_posix = bin_dir / name
    launcher_code = (
        f"{shebang}\n"
        f"import sys\n"
        f"sys.path.insert(0, {str(import_root)!r})\n"
        f"from {module} import main\n"
        f"if __name__ == '__main__':\n"
        f"    raise SystemExit(main())\n"
    )
    launcher_posix.write_text(launcher_code, encoding="utf-8")
    _make_executable(launcher_posix)
    if os.name == "nt":
        cmd_wrapper = bin_dir / f"{name}.cmd"
        cmd_wrapper.write_text(f'@echo off\r\n"{py_exec}" "{launcher_posix}" %*\r\n', encoding="utf-8")
        return cmd_wrapper
    return launcher_posix


def _install_standalone_cli(host_src: Path, home: Path) -> Path:
    share_dir = home / ".local" / "share" / SKILL_NAME
    bin_dir = home / ".local" / "bin"
    pkg_src = host_src / "espcua"
    pkg_dst = share_dir / "espcua"

    share_dir.mkdir(parents=True, exist_ok=True)
    bin_dir.mkdir(parents=True, exist_ok=True)
    _copy_tree_clean(pkg_src, pkg_dst)

    cli_launcher = _write_standalone_launcher(bin_dir, SKILL_NAME, share_dir, "espcua.cli")
    mcp_launcher = _write_standalone_launcher(bin_dir, MCP_BIN_NAME, share_dir, "espcua.mcp_server")
    print(f"Installed standalone launchers: {cli_launcher}, {mcp_launcher}")
    return cli_launcher


def _uninstall(
    home: Path,
    project_dir: Optional[str],
    targets: list[str],
    harnesses: Optional[list[str]],
    remove_cli: bool = True,
    remove_mcp: bool = False,
    remove_local_config: bool = False,
) -> int:
    all_dirs = _agent_dirs(home)
    removed: list[str] = []

    for name in targets:
        skill_path = all_dirs[name] / SKILL_NAME
        if _remove_path(skill_path):
            removed.append(str(skill_path))

    if project_dir:
        proj_root = Path(project_dir).expanduser().resolve()
        if remove_mcp or harnesses:
            rm_canon = (not harnesses) or any("all" in str(x).lower().split(",") for x in harnesses)
            td = teardown_project_harnesses(
                proj_root,
                harnesses=harnesses,
                remove_canonical_skill=rm_canon,
                remove_local_config=remove_local_config,
            )
            removed.extend(td["removed"])
        else:
            for rel in (".agents", ".claude", ".dsh"):
                proj_skill = proj_root / rel / "skills" / SKILL_NAME
                if _remove_path(proj_skill):
                    removed.append(str(proj_skill))
            if remove_local_config:
                local_cfg = proj_root / ".espcua.local.json"
                if _remove_path(local_cfg):
                    removed.append(str(local_cfg))

    if remove_cli:
        for p in (
            home / ".local" / "bin" / SKILL_NAME,
            home / ".local" / "bin" / f"{SKILL_NAME}.cmd",
            home / ".local" / "bin" / MCP_BIN_NAME,
            home / ".local" / "bin" / f"{MCP_BIN_NAME}.cmd",
            home / ".local" / "share" / SKILL_NAME,
        ):
            if _remove_path(p):
                removed.append(str(p))

        for tool, args in (("uv", ["tool", "uninstall", PACKAGE_NAME]), ("pipx", ["uninstall", PACKAGE_NAME])):
            exe = shutil.which(tool)
            if exe:
                subprocess.run([exe, *args], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)

    if removed:
        print("Removed:")
        for item in removed:
            print(f"  - {item}")
    else:
        print("Nothing to uninstall.")
    return 0


def main(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Install the portable espcua-driver skill, MCP server, and CLI.")
    parser.add_argument(
        "--all",
        action="store_true",
        help="Install skill into all global agent directories (antigravity, claude, codex, dsh, agents)",
    )
    parser.add_argument(
        "--agent",
        action="append",
        choices=["antigravity", "claude", "codex", "dsh", "agents"],
        help="Target global agent skill directory (repeatable)",
    )
    parser.add_argument(
        "--project",
        default=None,
        help="Repo-local install into <dir>/.agents/skills/espcua-driver (isolated: skips global CLI/skills unless --global-cli/--all/--agent is passed)",
    )
    parser.add_argument(
        "-H",
        "--harnesses",
        action="append",
        default=None,
        help=f"With --project: harnesses to project (agy,claude,codex,dsh,cursor,all; default with --mcp: {','.join(DEFAULT_PROJECT_HARNESSES)})",
    )
    parser.add_argument(
        "--mcp",
        action="store_true",
        help="With --project: generate repo-local MCP configs across selected harnesses (AGY plugin, .mcp.json, .codex/config.toml, .dsh/)",
    )
    parser.add_argument(
        "--claude-project",
        action="store_true",
        help="With --project: ensure <dir>/.claude/skills/espcua-driver is mounted",
    )
    parser.add_argument(
        "--host",
        default=None,
        help="With --project: write <dir>/.espcua.local.json targeting this KVM IP/hostname",
    )
    parser.add_argument(
        "--allow-power-control",
        action="store_true",
        help="With --project --host: set allow_power_control=true in generated .espcua.local.json (default false)",
    )
    img_grp = parser.add_mutually_exclusive_group()
    img_grp.add_argument(
        "--inline-image",
        dest="mcp_include_image",
        action="store_true",
        default=None,
        help="With --project: set mcp_include_image=true in .espcua.local.json",
    )
    img_grp.add_argument(
        "--no-inline-image",
        dest="mcp_include_image",
        action="store_false",
        default=None,
        help="With --project: set mcp_include_image=false in .espcua.local.json (for text-only DeepSeek models)",
    )
    parser.add_argument(
        "--gitignore-mounts",
        action="store_true",
        help="With --project: append generated harness MCP/skill mount paths to <dir>/.gitignore",
    )
    parser.add_argument(
        "--remove-local-config",
        action="store_true",
        help="With --project --uninstall: also remove <dir>/.espcua.local.json",
    )
    parser.add_argument(
        "--copy",
        action="store_true",
        help="With --project: copy skill aliases instead of creating relative symlinks",
    )
    parser.add_argument(
        "--global-cli",
        action="store_true",
        help="Also install global CLI (espcua-driver + espcua-mcp) when using --project",
    )
    parser.add_argument(
        "--skill-only",
        action="store_true",
        help="Install only the skill directory (keep bundled scripts/espcua-driver & scripts/espcua-mcp)",
    )
    parser.add_argument(
        "--standalone-cli",
        action="store_true",
        help="Skip uv/pipx and install zero-dependency launchers directly to ~/.local/bin",
    )
    parser.add_argument(
        "--uninstall",
        action="store_true",
        help="Remove installed skill directories (and global CLI unless scoped to --project/--agent/--skill-only)",
    )

    args = parser.parse_args(argv)
    home = Path.home()
    bundle_root = BUNDLE_ROOT
    host_src = bundle_root / "host"
    skill_src = bundle_root / "skill" / SKILL_NAME

    if (args.mcp or args.claude_project or args.harnesses or args.host is not None or args.mcp_include_image is not None) and not args.project:
        print("Error: --mcp, --harnesses, --claude-project, --host, and --no-inline-image require --project <dir>.", file=sys.stderr)
        return 1

    all_global_names = ["antigravity", "claude", "codex", "dsh", "agents"]
    if args.all:
        targets = list(all_global_names)
    elif args.agent:
        targets = list(dict.fromkeys(args.agent))
    elif args.project:
        targets = []
    elif args.uninstall:
        targets = list(all_global_names)
    else:
        targets = _default_agent_targets(home)

    if args.uninstall:
        project_only = bool(args.project and not args.all and not args.agent and not args.global_cli)
        scoped_only = bool(args.skill_only or args.agent or project_only)
        return _uninstall(
            home,
            args.project,
            targets,
            harnesses=args.harnesses,
            remove_cli=not scoped_only,
            remove_mcp=args.mcp,
            remove_local_config=args.remove_local_config,
        )

    if not skill_src.is_dir():
        print(f"Error: skill payload not found at {skill_src}", file=sys.stderr)
        return 1

    project_only_install = bool(args.project and not args.all and not args.agent and not args.global_cli)
    install_global_cli = (not args.skill_only) and (not project_only_install)

    if install_global_cli:
        if not host_src.is_dir():
            print(f"Error: host payload not found at {host_src}", file=sys.stderr)
            return 1
        installed_via = None if args.standalone_cli else _try_tool_install(host_src)
        if installed_via is None:
            launcher = _install_standalone_cli(host_src, home)
            bin_dir_str = str(launcher.parent)
            path_parts = os.environ.get("PATH", "").split(os.pathsep)
            if bin_dir_str not in path_parts:
                print(f'Reminder: add {bin_dir_str} to PATH (e.g. export PATH="{bin_dir_str}:$PATH")')

    all_dirs = _agent_dirs(home)
    installed_skills: list[str] = []

    for name in targets:
        dst = all_dirs[name] / SKILL_NAME
        _copy_tree_clean(skill_src, dst)
        _make_executable(dst / "scripts" / SKILL_NAME)
        _make_executable(dst / "scripts" / MCP_BIN_NAME)
        installed_skills.append(str(dst))

    extra_notes: list[str] = []
    if args.project:
        proj_root = Path(args.project).expanduser().resolve()
        proj_dst = proj_root / ".agents" / "skills" / SKILL_NAME
        _copy_tree_clean(skill_src, proj_dst)
        _make_executable(proj_dst / "scripts" / SKILL_NAME)
        _make_executable(proj_dst / "scripts" / MCP_BIN_NAME)
        installed_skills.append(str(proj_dst))

        if args.harnesses or args.mcp or args.claude_project:
            if args.harnesses:
                selected_h = parse_harnesses(args.harnesses)
            elif args.mcp:
                selected_h = list(DEFAULT_PROJECT_HARNESSES)
            else:
                selected_h = ["claude"]
            if args.claude_project and "claude" not in selected_h:
                selected_h.append("claude")

            try:
                proj_res = setup_project_harnesses(
                    proj_root,
                    harnesses=selected_h,
                    enable_mcp=bool(args.mcp),
                    prefer_symlink=(not bool(args.copy)),
                    gitignore_mounts=bool(args.gitignore_mounts),
                )
            except Exception as exc:
                print(f"Error: {exc}", file=sys.stderr)
                return 1
            for s_item in proj_res["skills"][1:]:
                installed_skills.append(s_item)
            for m_item in proj_res["mcp_configs"]:
                extra_notes.append(f"MCP config: {m_item}")

        if args.host is not None or args.mcp_include_image is not None:
            for item in _write_project_host_config(
                proj_root,
                args.host or "espcua.local",
                args.allow_power_control,
                mcp_include_image=args.mcp_include_image,
            ):
                extra_notes.append(f"Repo config: {item}")

    print("Installed skill directories:")
    for item in installed_skills:
        print(f"  - {item}")
    for note in extra_notes:
        print(f"  - {note}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
'''


def _ignore_filter(_dir: str, names: list[str]) -> set[str]:
    ignored: set[str] = set()
    for name in names:
        if name in ("__pycache__", ".DS_Store", ".pytest_cache") or name.endswith((".pyc", ".egg-info")):
            ignored.add(name)
    return ignored


def _is_exec_name(path: Path) -> bool:
    return os.access(path, os.X_OK) or path.name in ("install.sh", "install.py", "espcua-driver", "espcua-mcp")


def _write_tar_gz(stage_root: Path, out_path: Path) -> None:
    with tarfile.open(out_path, "w:gz") as tf:
        for path in sorted(stage_root.rglob("*")):
            arcname = str(Path(BUNDLE_NAME) / path.relative_to(stage_root))
            ti = tf.gettarinfo(str(path), arcname=arcname)
            ti.uid = 0
            ti.gid = 0
            ti.uname = ""
            ti.gname = ""
            if path.is_dir():
                ti.mode = 0o755
            elif _is_exec_name(path):
                ti.mode = 0o755
            else:
                ti.mode = 0o644
            if path.is_file():
                with path.open("rb") as f:
                    tf.addfile(ti, f)
            else:
                tf.addfile(ti)


def _write_zip(stage_root: Path, out_path: Path) -> None:
    with zipfile.ZipFile(out_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for path in sorted(stage_root.rglob("*")):
            if not path.is_file():
                continue
            arcname = str(Path(BUNDLE_NAME) / path.relative_to(stage_root))
            zi = zipfile.ZipInfo.from_file(str(path), arcname=arcname)
            mode = 0o755 if _is_exec_name(path) else 0o644
            zi.external_attr = (stat.S_IFREG | mode) << 16
            zf.writestr(zi, path.read_bytes(), compress_type=zipfile.ZIP_DEFLATED)


def build_bundle() -> tuple[Path, Path]:
    DIST_DIR.mkdir(parents=True, exist_ok=True)
    tar_out = DIST_DIR / f"{BUNDLE_NAME}.tar.gz"
    zip_out = DIST_DIR / f"{BUNDLE_NAME}.zip"

    with tempfile.TemporaryDirectory() as tmp:
        stage = Path(tmp) / BUNDLE_NAME
        stage.mkdir(parents=True, exist_ok=True)

        (stage / "README.md").write_text(BUNDLE_README, encoding="utf-8")

        for tmpl in (".espcua.json.example", ".mcp.json.example", "AGENT_INSTALL.md"):
            src_tmpl = ROOT_DIR / tmpl
            if src_tmpl.is_file():
                shutil.copy2(src_tmpl, stage / tmpl)

        install_py_path = stage / "install.py"
        install_py_path.write_text(INSTALL_PY, encoding="utf-8")
        install_py_path.chmod(0o755)

        install_sh_path = stage / "install.sh"
        install_sh_path.write_text(INSTALL_SH, encoding="utf-8")
        install_sh_path.chmod(0o755)

        host_stage = stage / "host"
        host_stage.mkdir()
        for fname in ("pyproject.toml", "setup.py", "requirements.txt"):
            shutil.copy2(HOST_DIR / fname, host_stage / fname)
        shutil.copytree(HOST_DIR / "espcua", host_stage / "espcua", ignore=_ignore_filter)

        skill_stage = stage / "skill" / "espcua-driver"
        shutil.copytree(SKILL_DIR, skill_stage, ignore=_ignore_filter)
        bundled_pkg = skill_stage / "scripts" / "espcua"
        if bundled_pkg.exists():
            shutil.rmtree(bundled_pkg)
        shutil.copytree(HOST_DIR / "espcua", bundled_pkg, ignore=_ignore_filter)
        for bin_name in ("espcua-driver", "espcua-mcp"):
            launcher = skill_stage / "scripts" / bin_name
            if launcher.exists():
                launcher.chmod(0o755)

        _write_tar_gz(stage, tar_out)
        _write_zip(stage, zip_out)

    return tar_out, zip_out


if __name__ == "__main__":
    tar_path, zip_path = build_bundle()
    print(f"Created {tar_path} ({tar_path.stat().st_size} bytes)")
    print(f"Created {zip_path} ({zip_path.stat().st_size} bytes)")
