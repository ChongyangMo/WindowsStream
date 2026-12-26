"""WindowsStream 全量构建模块（编译前自动清理锁文件的旧进程并读取最新版本号）。"""

from __future__ import annotations

import re
import time
from pathlib import Path

from config import DeployConfig, ROOT, WINDOWS_DIR, resolve_msbuild
from runner import kill_processes_by_pids, log, move_to_recycle_bin, query_processes, run_streamed, sha256_file

SOLUTION_PATH = ROOT / "WindowsStream.slnx"


def find_running_controller_processes() -> list[dict]:
    items = query_processes(["WindowsStream.exe", "WindowsStreamBridge.exe", "WindowsStreamPing.exe"])
    return items


def find_running_host_processes() -> list[dict]:
    return query_processes(["WindowsStreamHost.exe", "WindowsStreamKeepAlive.exe", "WindowsStream-Host.exe"])


def stop_output_locking_processes(cfg: DeployConfig, tag: str) -> dict:
    """在编译前识别并结束会锁住输出目录 EXE 的本机旧进程，同时记录原运行位置供后续恢复。"""
    output_root = str(cfg.output_root.resolve()).lower()
    controller_procs = find_running_controller_processes()
    host_procs = find_running_host_processes()

    controller_was_running = any(
        (p.get("Name") or "").lower() == "windowsstream.exe" for p in controller_procs
    )

    # 记录本机所有正在运行的被控端所在目录（包括输出目录之外的独立便携版或统一中转版）
    running_host_exes: list[Path] = []
    for p in host_procs:
        if (p.get("Name") or "").lower() == "windowsstreamhost.exe" and p.get("ExecutablePath"):
            exe_path = Path(p["ExecutablePath"])
            if exe_path not in running_host_exes:
                running_host_exes.append(exe_path)

    # 编译会覆盖 controller\WindowsStream.exe、controller\.runtime\WindowsStreamBridge.exe 与 host\.runtime\WindowsStreamHost.exe
    lock_pids: list[int] = []
    for p in controller_procs + host_procs:
        pid = p.get("ProcessId")
        exe_path = (p.get("ExecutablePath") or "").lower()
        name = (p.get("Name") or "").lower()
        if pid is None:
            continue
        if name in ("windowsstream.exe", "windowsstreamping.exe"):
            lock_pids.append(int(pid))
        elif exe_path.startswith(output_root):
            lock_pids.append(int(pid))

    if lock_pids:
        log(tag, f"检测到 {len(lock_pids)} 个占用构建产物的旧版进程，正在强制关闭以便覆盖新程序")
        kill_processes_by_pids(lock_pids, tag)
    else:
        log(tag, "未检测到占用构建输出目录的旧进程")

    # 额外确认主输出 EXE 若仍被异常句柄残留则尝试清理
    for exe in (cfg.controller_exe, cfg.host_runtime_exe):
        if exe.is_file():
            try:
                with exe.open("ab"):
                    pass
            except PermissionError:
                log(tag, f"文件仍被占用，尝试移入回收站：{exe}")
                move_to_recycle_bin(exe)

    return {
        "controller_was_running": controller_was_running,
        "running_host_exes": running_host_exes,
    }


def read_host_version(cfg: DeployConfig) -> str:
    header = WINDOWS_DIR / "build" / "obj" / cfg.configuration / "WindowsStreamHost" / "host_version_generated.h"
    if not header.is_file():
        return "未知"
    content = header.read_text(encoding="utf-8", errors="replace")
    match = re.search(r'WINDOWSSTREAM_HOST_VERSION_TEXT\s+"([^"]+)"', content)
    return match.group(1) if match else "未知"


def build_all_windows(cfg: DeployConfig, tag: str = "构建") -> dict:
    started = time.perf_counter()
    msbuild = resolve_msbuild(cfg.msbuild)
    log(tag, f"使用 MSBuild：{msbuild}")
    log(tag, f"开始构建 WindowsStream 全量产物（{cfg.configuration} | {cfg.platform}）")

    cmd = [
        str(msbuild),
        str(SOLUTION_PATH),
        "/m",
        f"/p:Configuration={cfg.configuration}",
        f"/p:Platform={cfg.platform}",
        "/v:minimal",
    ]
    run_streamed(cmd, tag=tag, cwd=ROOT)

    required = [cfg.controller_exe, cfg.host_runtime_exe]
    if cfg.configuration.lower() == "release":
        required.append(cfg.host_portable_exe)
    for artifact in required:
        if not artifact.is_file():
            raise FileNotFoundError(f"构建完成后未找到预期产物：{artifact}")

    version = read_host_version(cfg)
    host_sha = sha256_file(cfg.host_runtime_exe)
    ctrl_sha = sha256_file(cfg.controller_exe)
    elapsed = time.perf_counter() - started
    log(tag, f"全量构建完成（耗时 {elapsed:.1f} 秒），被控端版号：{version}")
    log(tag, f"控制端产物：{cfg.controller_exe}（SHA256 前12位：{ctrl_sha[:12]}）")
    log(tag, f"被控端核心：{cfg.host_runtime_exe}（SHA256 前12位：{host_sha[:12]}）")
    if cfg.host_portable_exe.is_file():
        log(tag, f"统一打包版：{cfg.host_portable_exe}")

    return {
        "version": version,
        "controller_exe": cfg.controller_exe,
        "host_runtime_exe": cfg.host_runtime_exe,
        "host_portable_exe": cfg.host_portable_exe,
        "controller_sha256": ctrl_sha,
        "host_sha256": host_sha,
        "elapsed": elapsed,
    }
