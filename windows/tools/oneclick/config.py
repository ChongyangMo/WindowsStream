"""部署配置文件（INI）加载与 MSBuild 工具发现。"""

from __future__ import annotations

import configparser
import shutil
import subprocess
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
WINDOWS_DIR = ROOT / "windows"
DEFAULT_CONFIG = WINDOWS_DIR / "config" / "deploy.ini"
EXAMPLE_CONFIG = WINDOWS_DIR / "config" / "deploy.ini.example"


@dataclass
class DeployConfig:
    configuration: str = "Release"
    platform: str = "x64"
    msbuild: str = ""
    controller_enabled: bool = True
    controller_launch: bool = True
    watch_direct_upgrade_seconds: int = 30
    local_host_enabled: bool = True
    local_host_launch: bool = True
    server_enabled: bool = True
    server_base_url: str = "http://10.18.32.67:8001/api/devsync"
    server_proxy_url: str = "http://127.0.0.1:1080"
    server_remote_dir: str = "maintenance/windowsstream-host"
    server_restart_on_change: bool = True
    server_auth_token: str = ""

    @property
    def output_root(self) -> Path:
        folder = "2release" if self.configuration.lower() == "release" else "1debug"
        return WINDOWS_DIR / "build" / folder

    @property
    def controller_dir(self) -> Path:
        return self.output_root / "controller"

    @property
    def controller_exe(self) -> Path:
        return self.controller_dir / "WindowsStream.exe"

    @property
    def host_runtime_exe(self) -> Path:
        if self.configuration.lower() == "release":
            return self.output_root / "host" / ".runtime" / "WindowsStreamHost.exe"
        return self.output_root / "host" / "WindowsStreamHost.exe"

    @property
    def host_portable_exe(self) -> Path:
        return self.output_root / "host" / "WindowsStream-Host.exe"


def load_deploy_config(path: Path | None = None) -> DeployConfig:
    target = path or (DEFAULT_CONFIG if DEFAULT_CONFIG.is_file() else EXAMPLE_CONFIG)
    cfg = DeployConfig()
    if not target.is_file():
        return cfg

    parser = configparser.ConfigParser(interpolation=None)
    parser.read(target, encoding="utf-8-sig")

    if parser.has_section("build"):
        cfg.configuration = parser.get("build", "configuration", fallback=cfg.configuration).strip() or "Release"
        cfg.platform = parser.get("build", "platform", fallback=cfg.platform).strip() or "x64"
        cfg.msbuild = parser.get("build", "msbuild", fallback="").strip()

    if parser.has_section("local_controller"):
        cfg.controller_enabled = parser.getboolean("local_controller", "enabled", fallback=True)
        cfg.controller_launch = parser.getboolean("local_controller", "launch", fallback=True)
        cfg.watch_direct_upgrade_seconds = max(
            0, parser.getint("local_controller", "watch_direct_upgrade_seconds", fallback=30)
        )

    if parser.has_section("local_host"):
        cfg.local_host_enabled = parser.getboolean("local_host", "enabled", fallback=True)
        cfg.local_host_launch = parser.getboolean("local_host", "launch", fallback=True)

    if parser.has_section("remote_server"):
        cfg.server_enabled = parser.getboolean("remote_server", "enabled", fallback=True)
        cfg.server_base_url = parser.get("remote_server", "base_url", fallback=cfg.server_base_url).strip().rstrip("/")
        cfg.server_proxy_url = parser.get("remote_server", "proxy_url", fallback=cfg.server_proxy_url).strip()
        cfg.server_remote_dir = parser.get("remote_server", "remote_dir", fallback=cfg.server_remote_dir).strip().strip("/")
        cfg.server_restart_on_change = parser.getboolean("remote_server", "restart_on_change", fallback=True)
        cfg.server_auth_token = parser.get("remote_server", "auth_token", fallback="").strip()

    return cfg


def resolve_msbuild(configured: str) -> Path:
    if configured:
        candidate = Path(configured)
        if candidate.is_file():
            return candidate
        raise FileNotFoundError(f"配置中指定的 MSBuild 不存在：{candidate}")

    vswhere = Path(r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe")
    if vswhere.is_file():
        result = subprocess.run(
            [
                str(vswhere),
                "-latest",
                "-prerelease",
                "-requires",
                "Microsoft.Component.MSBuild",
                "-find",
                r"MSBuild\**\Bin\MSBuild.exe",
            ],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        for line in result.stdout.splitlines():
            p = Path(line.strip())
            if p.is_file():
                return p

    found = shutil.which("msbuild")
    if found:
        return Path(found)
    raise FileNotFoundError("未找到 MSBuild.exe，请在 windows/config/deploy.ini 的 [build] msbuild 中指定路径")
