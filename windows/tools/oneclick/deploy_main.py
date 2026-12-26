"""WindowsStream Windows 全端一键编译、替换与在线设备部署总控入口。"""

from __future__ import annotations

import argparse
import sys
import time
from pathlib import Path

CURRENT_DIR = Path(__file__).resolve().parent
if str(CURRENT_DIR) not in sys.path:
    sys.path.insert(0, str(CURRENT_DIR))

from builder import build_all_windows, find_running_host_processes, read_host_version, stop_output_locking_processes
from config import load_deploy_config
from local_deployer import deploy_local_controller, deploy_local_hosts, watch_direct_upgrades
from runner import configure_console, log
from server_deployer import deploy_remote_server


def main() -> int:
    configure_console()
    parser = argparse.ArgumentParser(description="WindowsStream 一键更新 Windows 全端并部署到所有在线设备")
    parser.add_argument("--config", default=None, help="指定 deploy.ini 配置文件路径")
    parser.add_argument("--configuration", choices=["Debug", "Release"], default=None, help="覆盖构建配置")
    parser.add_argument("--skip-build", action="store_true", help="跳过 MSBuild 编译，直接使用现有产物部署")
    parser.add_argument("--include-server", action="store_true", help="同时推送更新到内网服务器（10.18.32.67）")
    parser.add_argument("--skip-server", action="store_true", help="跳过内网服务器（10.18.32.67）部署")
    parser.add_argument("--no-launch", action="store_true", help="替换后不自动重启控制端与本机被控端")
    parser.add_argument("--watch-seconds", type=int, default=None, help="覆盖在线直连设备升级等待秒数")
    parser.add_argument("--strict", action="store_true", help="严格模式：目标设备未在线时视为失败")
    args = parser.parse_args()

    started = time.perf_counter()
    cfg = load_deploy_config(Path(args.config) if args.config else None)
    if args.configuration:
        cfg.configuration = args.configuration
    if args.include_server:
        cfg.server_enabled = True
    if args.skip_server:
        cfg.server_enabled = False
    if args.no_launch:
        cfg.controller_launch = False
        cfg.local_host_launch = False
    if args.watch_seconds is not None:
        cfg.watch_direct_upgrade_seconds = max(0, args.watch_seconds)

    log("总控", "================ 开始执行：WindowsStream 全端一键更新部署 ================")
    errors: dict[str, str] = {}
    build_info: dict = {"version": "未知"}
    running_hosts: list[Path] = []
    controller_info: dict = {}
    local_host_info: dict = {}
    direct_info: dict = {}
    server_info: dict = {}

    try:
        if not args.skip_build:
            pre_state = stop_output_locking_processes(cfg, tag="预清理")
            running_hosts = pre_state["running_host_exes"]
            build_info = build_all_windows(cfg, tag="构建")
        else:
            build_info = {"version": read_host_version(cfg)}
            log("构建", f"已跳过编译，直接使用现有构建产物（被控端版号：{build_info['version']}）")
            for p in find_running_host_processes():
                if (p.get("Name") or "").lower() == "windowsstreamhost.exe" and p.get("ExecutablePath"):
                    exe = Path(p["ExecutablePath"])
                    if exe not in running_hosts:
                        running_hosts.append(exe)
    except Exception as exc:
        errors["构建"] = str(exc)
        log("构建", f"构建失败：{exc}")
        log("总控", f"总耗时：{time.perf_counter() - started:.1f} 秒")
        return 1

    # 1. 部署并重启本机控制端
    if cfg.controller_enabled:
        try:
            controller_info = deploy_local_controller(cfg, launch=cfg.controller_launch, tag="本机控制端")
        except Exception as exc:
            errors["本机控制端"] = str(exc)
            log("本机控制端", f"部署失败：{exc}")

    # 2. 部署本机运行中的被控端（若存在）
    if cfg.local_host_enabled:
        try:
            local_host_info = deploy_local_hosts(cfg, running_hosts, launch=cfg.local_host_launch, tag="本机被控端")
        except Exception as exc:
            errors["本机被控端"] = str(exc)
            log("本机被控端", f"部署失败：{exc}")

    # 3. 观察在线直连被控端经 7402 升级服务自动热升级与加密重连
    if controller_info.get("status") == "updated" and cfg.controller_launch and cfg.watch_direct_upgrade_seconds > 0:
        try:
            direct_info = watch_direct_upgrades(
                controller_info["log_path"],
                controller_info["log_offset"],
                build_info.get("version", "未知"),
                cfg.watch_direct_upgrade_seconds,
                tag="在线直连设备",
            )
        except Exception as exc:
            errors["在线直连设备"] = str(exc)
            log("在线直连设备", f"升级监控异常：{exc}")

    # 4. 探测并更新在线内网服务器 WindowsStreamServer
    if cfg.server_enabled:
        try:
            server_info = deploy_remote_server(cfg, strict=args.strict, tag="内网服务器")
        except Exception as exc:
            errors["内网服务器"] = str(exc)
            log("内网服务器", f"部署失败：{exc}")

    total_elapsed = time.perf_counter() - started
    log("总控", "==================== 更新部署汇总 ====================")
    log("总控", f"目标版本：{build_info.get('version', '未知')}（配置 {cfg.configuration} | {cfg.platform}）")

    if controller_info:
        log("总控", f"本机控制端：已就绪 -> {controller_info['exe']}")
    elif "本机控制端" in errors:
        log("总控", f"本机控制端：失败 -> {errors['本机控制端']}")

    if local_host_info:
        if local_host_info.get("status") == "skipped":
            log("总控", f"本机被控端：跳过（{local_host_info.get('reason')}）")
        else:
            log("总控", f"本机被控端：已更新 {len(local_host_info.get('updated', []))} 个实例")
    elif "本机被控端" in errors:
        log("总控", f"本机被控端：失败 -> {errors['本机被控端']}")

    if direct_info and direct_info.get("status") == "checked":
        upgraded = direct_info.get("upgraded") or []
        connected = direct_info.get("connected") or []
        if upgraded:
            log("总控", f"在线直连端：已完成热升级并上线（版本 {', '.join(upgraded)}，设备 {', '.join(connected) or '已连接'}）")
        elif connected:
            log("总控", f"在线直连端：已连接（{', '.join(connected)}），如需升级将由 7402 后台自动完成")
        else:
            log("总控", "在线直连端：观察窗口内暂未发现直连被控端接入（控制端 7402 升级服务持续就绪）")

    if server_info:
        st = server_info.get("status")
        if st == "updated":
            log("总控", f"内网服务器：已上传 {server_info.get('changed_files', 0)} 个文件并完成滚动更新")
        elif st == "up_to_date":
            log("总控", "内网服务器：已是最新版本，无需更新")
        elif st == "staged":
            log("总控", f"内网服务器：已上传 {server_info.get('changed_files', 0)} 个文件（未自动重启）")
        else:
            log("总控", f"内网服务器：跳过（{server_info.get('reason')}）")
    elif "内网服务器" in errors:
        log("总控", f"内网服务器：失败 -> {errors['内网服务器']}")

    log("总控", f"总耗时：{total_elapsed:.1f} 秒")
    if errors:
        log("总控", "存在更新失败项，请查看上方日志定位原因")
        return 1
    log("总控", "WindowsStream 全端一键更新部署全部完成")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
