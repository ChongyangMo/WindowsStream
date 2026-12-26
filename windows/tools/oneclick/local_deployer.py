"""本机控制端启动、本机被控端发现替换与在线直连被控端热升级监控。"""

from __future__ import annotations

import configparser
import subprocess
import time
from pathlib import Path

from config import DeployConfig
from runner import (
    kill_processes_by_pids,
    launch_detached,
    log,
    query_processes,
    replace_executable,
    sha256_file,
)


def ensure_controller_upgrade_config(cfg: DeployConfig, tag: str) -> None:
    """确认控制端 client.ini 的升级包路径指向最新生成的 WindowsStreamHost.exe。"""
    ini_path = cfg.controller_dir / "client.ini"
    if not ini_path.is_file():
        log(tag, f"未发现控制端配置文件 {ini_path}，首次启动将由程序自动初始化")
        return
    parser = configparser.ConfigParser(interpolation=None)
    parser.read(ini_path, encoding="utf-8-sig")
    enabled = parser.get("updates", "enabled", fallback="1").strip()
    pkg = parser.get("updates", "package", fallback="").strip()
    if enabled != "1":
        log(tag, "提示：client.ini 中 [updates] enabled 不为 1，在线直连被控端不会自动热升级")
        return
    if pkg:
        resolved = (ini_path.parent / pkg).resolve()
        if resolved != cfg.host_runtime_exe.resolve():
            log(tag, f"提示：client.ini 升级包路径为 {resolved}，与当前构建产物 {cfg.host_runtime_exe} 不一致")
        else:
            log(tag, f"控制端 7402 升级服务已指向最新被控端产物：{resolved}")


def deploy_local_controller(cfg: DeployConfig, launch: bool, tag: str = "本机控制端") -> dict:
    started = time.perf_counter()
    if not cfg.controller_exe.is_file():
        raise FileNotFoundError(f"未找到控制端程序：{cfg.controller_exe}")

    # 确保旧版控制端完全退出后再启动新版
    old_procs = query_processes(["WindowsStream.exe", "WindowsStreamBridge.exe"])
    old_pids = [int(p["ProcessId"]) for p in old_procs if p.get("ProcessId") is not None]
    if old_pids:
        log(tag, f"正在清理残留的旧版控制端进程（PID：{old_pids}）")
        kill_processes_by_pids(old_pids, tag)

    ensure_controller_upgrade_config(cfg, tag)

    log_path = cfg.controller_dir / "client.log"
    log_offset = log_path.stat().st_size if log_path.is_file() else 0

    if launch:
        log(tag, f"正在启动新版控制端：{cfg.controller_exe}")
        launch_detached(cfg.controller_exe, cwd=cfg.controller_dir)
        # 等待进程就绪
        deadline = time.monotonic() + 6.0
        alive = False
        while time.monotonic() < deadline:
            procs = query_processes(["WindowsStream.exe"])
            if procs:
                alive = True
                break
            time.sleep(0.3)
        if not alive:
            raise RuntimeError("新版控制端启动后未检测到存活进程，请检查 client.log")
        log(tag, "新版控制端已启动运行，等待在线直连被控端接入与自动升级")
    else:
        log(tag, "已按配置跳过自动启动控制端")

    return {
        "status": "updated",
        "exe": str(cfg.controller_exe),
        "log_path": log_path,
        "log_offset": log_offset,
        "elapsed": time.perf_counter() - started,
    }


def stop_host_in_dir(target_dir: Path, tag: str) -> None:
    prefix = str(target_dir.resolve()).lower()
    procs = query_processes(["WindowsStreamKeepAlive.exe", "WindowsStreamHost.exe", "WindowsStreamBridge.exe"])
    pids = [
        int(p["ProcessId"])
        for p in procs
        if p.get("ProcessId") is not None and (p.get("ExecutablePath") or "").lower().startswith(prefix)
    ]
    if pids:
        log(tag, f"正在关闭目标目录中的旧版被控端及守护进程（PID：{pids}）")
        kill_processes_by_pids(pids, tag)


def deploy_local_hosts(
    cfg: DeployConfig,
    detected_host_exes: list[Path],
    launch: bool,
    tag: str = "本机被控端",
) -> dict:
    """发现并更新本机所有运行中的被控端实例（包括统一中转版与便携运行版）。"""
    started = time.perf_counter()
    if not detected_host_exes:
        log(tag, "本机未运行被控端，跳过本机被控端替换")
        return {"status": "skipped", "reason": "本机未运行被控端", "updated": [], "elapsed": time.perf_counter() - started}

    updated: list[str] = []
    relay_host_root = (Path.home() / "AppData" / "Local" / "WindowsStream" / "RelayHost").resolve()
    relay_triggered = False

    for exe in detected_host_exes:
        resolved = exe.resolve()
        # 统一中转版直接执行新版 WindowsStream-Host.exe 完成官方原子释放与接管
        if str(resolved).lower().startswith(str(relay_host_root).lower()):
            if relay_triggered:
                continue
            relay_triggered = True
            if cfg.host_portable_exe.is_file():
                log(tag, f"检测到本机运行统一中转被控端（{resolved}），使用新版自解压包接管更新")
                result = subprocess.run([str(cfg.host_portable_exe)], cwd=str(cfg.host_portable_exe.parent))
                if result.returncode != 0:
                    raise RuntimeError(f"统一版被控端接管失败，退出码：{result.returncode}")
                updated.append(str(resolved))
            continue

        # 输出目录本身就是刚刚编译的新文件，只需按需重启
        if resolved == cfg.host_runtime_exe.resolve():
            stop_host_in_dir(resolved.parent, tag)
            if launch:
                log(tag, f"正在重启本机输出目录被控端：{resolved}")
                launch_detached(resolved, ["--background"], cwd=resolved.parent)
            updated.append(str(resolved))
            continue

        # 其他位置的便携版被控端：杀旧守护与主进程 -> 原子替换 -> 重启
        stop_host_in_dir(resolved.parent, tag)
        if sha256_file(resolved) != sha256_file(cfg.host_runtime_exe) if resolved.is_file() else True:
            log(tag, f"正在替换本机被控端程序：{resolved}")
            replace_executable(
                cfg.host_runtime_exe,
                resolved,
                tag,
                on_locked=lambda d=resolved.parent: stop_host_in_dir(d, tag),
            )
        if launch:
            log(tag, f"正在重启新版被控端：{resolved}")
            launch_detached(resolved, ["--background"], cwd=resolved.parent)
        updated.append(str(resolved))

    elapsed = time.perf_counter() - started
    log(tag, f"本机被控端更新完成，共处理 {len(updated)} 个实例（耗时 {elapsed:.1f} 秒）")
    return {"status": "updated", "updated": updated, "elapsed": elapsed}


def watch_direct_upgrades(
    log_path: Path,
    start_offset: int,
    expected_version: str,
    watch_seconds: int,
    tag: str = "在线直连设备",
) -> dict:
    """增量监听控制端 client.log，跟踪在线直连被控端拉取升级包与新版上线状态。"""
    started = time.perf_counter()
    if watch_seconds <= 0:
        return {"status": "skipped", "reason": "未开启直连升级等待观察", "upgraded": [], "connected": [], "elapsed": 0.0}

    log(tag, f"正在观察网线直连被控端热升级与重连状态（最长等待 {watch_seconds} 秒，目标版本 {expected_version}）")
    offset = start_offset
    connected_peers: list[str] = []
    seen_old_versions: set[str] = set()
    upgraded_versions: list[str] = []
    package_served = False
    proxy_ready = False
    deadline = time.monotonic() + watch_seconds

    while time.monotonic() < deadline:
        if log_path.is_file():
            size = log_path.stat().st_size
            if size < offset:
                offset = 0
            if size > offset:
                with log_path.open("rb") as fh:
                    fh.seek(offset)
                    chunk = fh.read(size - offset)
                    offset = size
                text = chunk.decode("utf-8", errors="replace")
                for raw_line in text.splitlines():
                    line = raw_line.strip()
                    if not line:
                        continue
                    if "向被控端流式提供升级包" in line or "向被控端提供升级包" in line:
                        package_served = True
                        log(tag, f"已向网线直连被控端下发新版升级包：{line}")
                    elif "新版程序已下载并验证" in line:
                        log(tag, f"网线直连被控端校验通过准备自动替换重启：{line}")
                    elif "内网代理被控端加密通道已就绪" in line or "内网代理被控端通道已就绪" in line:
                        proxy_ready = True
                        log(tag, f"代理通道状态：{line}")
                    elif "被控端已通过认证，来源地址：" in line:
                        peer = line.split("来源地址：", 1)[1].strip()
                        if peer not in connected_peers:
                            connected_peers.append(peer)
                        log(tag, f"网线直连被控端已认证接入：{peer}")
                    elif "WindowsStream 被控端版本：" in line:
                        ver = line.split("WindowsStream 被控端版本：", 1)[1].split("，", 1)[0].strip()
                        if expected_version != "未知" and ver == expected_version:
                            if ver not in upgraded_versions:
                                upgraded_versions.append(ver)
                                log(tag, f"确认网线直连被控端已成功升级并运行目标版本：{ver}")
                        elif expected_version != "未知" and ver and ver not in seen_old_versions:
                            seen_old_versions.add(ver)
                            log(tag, f"检测到直连被控端当前运行旧版本 {ver}，正在等待其自动拉取 7402 升级包至 {expected_version}...")
        # 若直连被控端已升级至目标版本且主通道与代理通道都已就绪，立即结束等待
        if upgraded_versions and connected_peers and proxy_ready:
            break
        time.sleep(0.5)

    elapsed = time.perf_counter() - started
    return {
        "status": "checked",
        "package_served": package_served,
        "proxy_ready": proxy_ready,
        "connected": connected_peers,
        "upgraded": upgraded_versions,
        "elapsed": elapsed,
    }
