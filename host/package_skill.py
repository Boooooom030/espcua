#!/usr/bin/env python3
"""Build portable distribution archives for the espcua-driver skill & host CLI."""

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
SKILL_DIR = ROOT_DIR / ".agents" / "skills" / "espcua-driver"
DIST_DIR = ROOT_DIR / "dist"
BUNDLE_NAME = "espcua-driver-skill"


BUNDLE_README = """# ESPCUA Driver Skill & CLI Portable Bundle (`espcua-driver`)

通用离线安装包：为 **Antigravity / Claude Code / Codex / Cursor / OpenClaw** 等 Agent 安装硬件级 IP-KVM 控制能力（基于 Python 3.8+ 标准库，**零第三方依赖**）。

Universal offline bundle for installing the `espcua-driver` IP-KVM skill and CLI across machines and AI agents (**zero third-party runtime dependencies**, Python 3.8+ standard library only).

---

## 一键安装 / Quick Install

### macOS / Linux

```bash
tar -xzf espcua-driver-skill.tar.gz
cd espcua-driver-skill

# 默认安装 CLI + 本机已安装的 Agent（同时始终安装通用 ~/.agents/skills 与 Antigravity）
./install.sh

# 强制写入全部 4 个全局 Agent 目录 (Antigravity, Claude Code, Codex, ~/.agents/skills)
./install.sh --all
```

### Windows (PowerShell / CMD)

解压 `espcua-driver-skill.zip` 后在目录中运行：

```powershell
python install.py --all
```

---

## 常用安装选项 / Installer Options

- `--all`：同时安装到全部 4 个全局 Agent 目录（Antigravity `~/.gemini/config/skills`、Claude Code `~/.claude/skills`、Codex `~/.codex/skills`、通用 `~/.agents/skills`）。
- `--agent <antigravity|claude|codex|agents>`：仅安装到指定 Agent（可重复指定多个，如 `--agent claude --agent codex`）。
- `--project <dir>`：安装到指定代码仓库的 `<dir>/.agents/skills/espcua-driver`。
- `--skill-only`：仅安装 Skill 目录（内置 `scripts/espcua-driver` 启动器，不安装全局 CLI）。
- `--standalone-cli`：跳过 `uv` / `pipx`，直接使用零依赖独立部署（`~/.local/share/espcua-driver` + `~/.local/bin/espcua-driver`）。
- `--uninstall`：卸载已安装的 Skill 目录和独立部署 CLI。

---

## 使用示例 / Quick Usage

```bash
export ESPCUA_HOST=<你的ESP32-P4局域网IP>
espcua-driver status
espcua-driver screenshot -o /tmp/screen.jpg
espcua-driver run-steps '[{"tool":"click","args":{"x":100,"y":200}}]' --observe /tmp/after.jpg
```

如果不想安装全局 CLI，也可以直接把 `skill/espcua-driver/` 目录复制到任意机器的 Agent skills 目录中，Agent 可直接调用内置的 `scripts/espcua-driver`。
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
"""Cross-platform offline installer for espcua-driver CLI and agent skills."""

from __future__ import annotations

import argparse
import os
import shutil
import stat
import subprocess
import sys
from pathlib import Path

SKILL_NAME = "espcua-driver"
PACKAGE_NAME = "espcua"


def _agent_dirs(home: Path) -> dict[str, Path]:
    return {
        "antigravity": home / ".gemini" / "config" / "skills",
        "claude": home / ".claude" / "skills",
        "codex": home / ".codex" / "skills",
        "agents": home / ".agents" / "skills",
    }


def _default_agent_targets(home: Path) -> list[str]:
    targets = ["agents", "antigravity"]
    if (home / ".claude").exists():
        targets.append("claude")
    if (home / ".codex").exists():
        targets.append("codex")
    return targets


def _copy_tree_clean(src: Path, dst: Path) -> None:
    if dst.exists() or dst.is_symlink():
        if dst.is_symlink() or dst.is_file():
            dst.unlink()
        else:
            shutil.rmtree(dst)
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(
        src,
        dst,
        ignore=shutil.ignore_patterns("__pycache__", "*.pyc", ".DS_Store", "*.egg-info"),
    )


def _make_executable(path: Path) -> None:
    if os.name == "nt":
        return
    try:
        mode = path.stat().st_mode
        path.chmod(mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    except OSError:
        pass


def _try_tool_install(host_src: Path) -> str | None:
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


def _install_standalone_cli(host_src: Path, home: Path) -> Path:
    share_dir = home / ".local" / "share" / SKILL_NAME
    bin_dir = home / ".local" / "bin"
    pkg_src = host_src / "espcua"
    pkg_dst = share_dir / "espcua"

    share_dir.mkdir(parents=True, exist_ok=True)
    bin_dir.mkdir(parents=True, exist_ok=True)
    _copy_tree_clean(pkg_src, pkg_dst)

    py_exec = sys.executable or "python3"
    launcher_posix = bin_dir / SKILL_NAME
    launcher_code = (
        f"#!{py_exec}\n"
        f"import sys\n"
        f"sys.path.insert(0, {str(share_dir)!r})\n"
        f"from espcua.cli import main\n"
        f"if __name__ == '__main__':\n"
        f"    raise SystemExit(main())\n"
    )
    launcher_posix.write_text(launcher_code, encoding="utf-8")
    _make_executable(launcher_posix)

    if os.name == "nt":
        cmd_wrapper = bin_dir / f"{SKILL_NAME}.cmd"
        cmd_wrapper.write_text(
            f'@echo off\r\n"{py_exec}" "{launcher_posix}" %*\r\n',
            encoding="utf-8",
        )
        print(f"Installed standalone Windows CLI launcher: {cmd_wrapper}")
        return cmd_wrapper

    print(f"Installed standalone CLI launcher: {launcher_posix}")
    return launcher_posix


def _uninstall(home: Path, project_dir: str | None, targets: list[str]) -> int:
    all_dirs = _agent_dirs(home)
    removed = []

    for name in targets:
        skill_path = all_dirs[name] / SKILL_NAME
        if skill_path.exists() or skill_path.is_symlink():
            if skill_path.is_symlink() or skill_path.is_file():
                skill_path.unlink()
            else:
                shutil.rmtree(skill_path)
            removed.append(str(skill_path))

    if project_dir:
        proj_skill = Path(project_dir).expanduser().resolve() / ".agents" / "skills" / SKILL_NAME
        if proj_skill.exists() or proj_skill.is_symlink():
            if proj_skill.is_symlink() or proj_skill.is_file():
                proj_skill.unlink()
            else:
                shutil.rmtree(proj_skill)
            removed.append(str(proj_skill))

    for p in (
        home / ".local" / "bin" / SKILL_NAME,
        home / ".local" / "bin" / f"{SKILL_NAME}.cmd",
        home / ".local" / "share" / SKILL_NAME,
    ):
        if p.exists() or p.is_symlink():
            if p.is_dir() and not p.is_symlink():
                shutil.rmtree(p)
            else:
                p.unlink()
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


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Install the portable espcua-driver skill and CLI.")
    parser.add_argument(
        "--all",
        action="store_true",
        help="Install skill into all global agent directories (antigravity, claude, codex, agents)",
    )
    parser.add_argument(
        "--agent",
        action="append",
        choices=["antigravity", "claude", "codex", "agents"],
        help="Target global agent skill directory (repeatable)",
    )
    parser.add_argument(
        "--project",
        default=None,
        help="Install skill into <dir>/.agents/skills/espcua-driver",
    )
    parser.add_argument(
        "--skill-only",
        action="store_true",
        help="Install only the skill directory (keep bundled scripts/espcua-driver launcher)",
    )
    parser.add_argument(
        "--standalone-cli",
        action="store_true",
        help="Skip uv/pipx and install zero-dependency launcher directly to ~/.local/bin",
    )
    parser.add_argument(
        "--uninstall",
        action="store_true",
        help="Remove installed skill directories and standalone CLI",
    )

    args = parser.parse_args(argv)
    home = Path.home()
    bundle_root = Path(__file__).resolve().parent
    host_src = bundle_root / "host"
    skill_src = bundle_root / "skill" / SKILL_NAME

    if args.all:
        targets = ["antigravity", "claude", "codex", "agents"]
    elif args.agent:
        targets = list(dict.fromkeys(args.agent))
    elif args.project and not args.uninstall:
        targets = []
    else:
        targets = _default_agent_targets(home)

    if args.uninstall:
        return _uninstall(home, args.project, targets or ["antigravity", "claude", "codex", "agents"])

    if not skill_src.is_dir():
        print(f"Error: skill payload not found at {skill_src}", file=sys.stderr)
        return 1

    if not args.skill_only:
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
    installed_skills: list[Path] = []

    for name in targets:
        dst = all_dirs[name] / SKILL_NAME
        _copy_tree_clean(skill_src, dst)
        _make_executable(dst / "scripts" / SKILL_NAME)
        installed_skills.append(dst)

    if args.project:
        proj_dst = Path(args.project).expanduser().resolve() / ".agents" / "skills" / SKILL_NAME
        _copy_tree_clean(skill_src, proj_dst)
        _make_executable(proj_dst / "scripts" / SKILL_NAME)
        installed_skills.append(proj_dst)

    print("Installed skill directories:")
    for item in installed_skills:
        print(f"  - {item}")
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
            elif os.access(path, os.X_OK) or path.name in ("install.sh", "install.py", "espcua-driver"):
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
            mode = 0o755 if (os.access(path, os.X_OK) or path.name in ("install.sh", "install.py", "espcua-driver")) else 0o644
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
        shutil.copytree(HOST_DIR / "espcua", skill_stage / "scripts" / "espcua", ignore=_ignore_filter)
        launcher = skill_stage / "scripts" / "espcua-driver"
        launcher.chmod(0o755)

        _write_tar_gz(stage, tar_out)
        _write_zip(stage, zip_out)

    return tar_out, zip_out


if __name__ == "__main__":
    tar_path, zip_path = build_bundle()
    print(f"Created {tar_path} ({tar_path.stat().st_size} bytes)")
    print(f"Created {zip_path} ({zip_path.stat().st_size} bytes)")
