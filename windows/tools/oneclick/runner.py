"""一键更新部署公共执行器、进程管理与文件替换工具。"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

_PRINT_LOCK = threading.Lock()


def configure_console() -> None:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")


def log(tag: str, message: str) -> None:
    stamp = time.strftime("%H:%M:%S")
    with _PRINT_LOCK:
        print(f"[{stamp}][{tag}] {message}", flush=True)


def run_streamed(args: list[str], *, tag: str, cwd: Path | None = None) -> None:
    proc = subprocess.Popen(
        args,
        cwd=str(cwd) if cwd else None,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    assert proc.stdout is not None
    for raw in proc.stdout:
        line = raw.decode("utf-8", errors="replace").rstrip("\r\n")
        if line:
            log(tag, line)
    code = proc.wait()
    if code != 0:
        raise RuntimeError(f"命令执行失败（退出码 {code}）：{' '.join(args)}")


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            digest.update(chunk)
    return digest.hexdigest().lower()


def query_processes(name_patterns: list[str]) -> list[dict]:
    """查询本机匹配进程名列表的进程详情（PID、名称、路径、命令行）。"""
    filters = " -or ".join(f"$_.Name -like '{p}'" for p in name_patterns)
    ps = (
        f"$items = @(Get-CimInstance Win32_Process | Where-Object {{ {filters} }} | "
        "Select-Object ProcessId, Name, ExecutablePath, CommandLine); "
        "ConvertTo-Json -InputObject $items -Compress -Depth 3"
    )
    result = subprocess.run(
        ["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", ps],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if result.returncode != 0 or not result.stdout.strip():
        return []
    try:
        data = json.loads(result.stdout)
    except json.JSONDecodeError:
        return []
    if isinstance(data, dict):
        return [data]
    return [item for item in data if isinstance(item, dict)]


def kill_processes_by_pids(pids: list[int], tag: str) -> None:
    if not pids:
        return
    for pid in pids:
        subprocess.run(
            ["taskkill", "/F", "/PID", str(pid)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        )
    deadline = time.monotonic() + 8.0
    remaining = set(pids)
    while remaining and time.monotonic() < deadline:
        alive = {
            int(p["ProcessId"])
            for p in query_processes(["WindowsStream*.exe"])
            if p.get("ProcessId") is not None
        }
        remaining &= alive
        if remaining:
            time.sleep(0.2)
    if remaining:
        log(tag, f"警告：仍有进程未完全退出（PID：{sorted(remaining)}）")


def move_to_recycle_bin(path: Path) -> bool:
    escaped = str(path).replace("'", "''")
    ps = (
        "Add-Type -AssemblyName Microsoft.VisualBasic; "
        f"[Microsoft.VisualBasic.FileIO.FileSystem]::DeleteFile('{escaped}', "
        "'OnlyErrorDialogs', 'SendToRecycleBin')"
    )
    result = subprocess.run(
        ["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", ps],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=False,
    )
    return result.returncode == 0 and not path.exists()


def replace_executable(source_exe: Path, target_exe: Path, tag: str, on_locked=None) -> None:
    """原子替换目标可执行文件，遇到占用时回调清理进程并支持移入回收站。"""
    target_exe.parent.mkdir(parents=True, exist_ok=True)
    temp_target = target_exe.with_name(f".{target_exe.name}.new")
    if temp_target.exists():
        try:
            temp_target.unlink()
        except OSError:
            move_to_recycle_bin(temp_target)
    shutil.copy2(source_exe, temp_target)

    last_error: Exception | None = None
    for attempt in range(1, 6):
        try:
            if target_exe.exists():
                try:
                    os.replace(temp_target, target_exe)
                    return
                except PermissionError:
                    if on_locked:
                        on_locked()
                    time.sleep(0.4)
                    if target_exe.exists():
                        try:
                            target_exe.unlink()
                        except PermissionError:
                            move_to_recycle_bin(target_exe)
            os.replace(temp_target, target_exe)
            return
        except Exception as exc:
            last_error = exc
            log(tag, f"替换程序遇到文件占用（第 {attempt}/5 次重试）：{exc}")
            if on_locked:
                on_locked()
            time.sleep(0.5)

    if temp_target.exists():
        try:
            temp_target.unlink()
        except OSError:
            pass
    raise RuntimeError(f"替换目标程序失败：{target_exe}（{last_error}）")


def launch_detached(executable: Path, args: list[str] | None = None, cwd: Path | None = None) -> None:
    flags = (
        getattr(subprocess, "DETACHED_PROCESS", 0x00000008)
        | getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0x00000200)
        | getattr(subprocess, "CREATE_BREAKAWAY_FROM_JOB", 0x01000000)
    )
    cmd = [str(executable)] + (args or [])
    try:
        subprocess.Popen(
            cmd,
            cwd=str(cwd or executable.parent),
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            creationflags=flags,
            close_fds=True,
        )
    except OSError:
        fallback_flags = (
            getattr(subprocess, "DETACHED_PROCESS", 0x00000008)
            | getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0x00000200)
        )
        subprocess.Popen(
            cmd,
            cwd=str(cwd or executable.parent),
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            creationflags=fallback_flags,
            close_fds=True,
        )
