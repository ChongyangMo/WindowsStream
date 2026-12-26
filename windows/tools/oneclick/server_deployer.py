"""内网服务器（如 10.18.32.67）WindowsStreamServer 服务版被控端在线探测与自动推送模块。"""

from __future__ import annotations

import json
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

from config import DeployConfig, WINDOWS_DIR
from runner import log, sha256_file


def build_opener(proxy_url: str | None) -> urllib.request.OpenerDirector:
    if proxy_url:
        handler = urllib.request.ProxyHandler({"http": proxy_url, "https": proxy_url})
        return urllib.request.build_opener(handler)
    return urllib.request.build_opener(urllib.request.ProxyHandler({}))


def make_headers(auth_token: str, content_type: str | None = None) -> dict[str, str]:
    headers: dict[str, str] = {}
    if content_type:
        headers["Content-Type"] = content_type
    if auth_token:
        headers["Authorization"] = f"Bearer {auth_token}"
    return headers


def probe_server(cfg: DeployConfig, tag: str) -> tuple[urllib.request.OpenerDirector | None, dict | None, str]:
    """按代理优先、直连回退探测内网发布接口是否在线。"""
    candidates: list[tuple[str, str | None]] = []
    if cfg.server_proxy_url:
        candidates.append((f"通过本机代理 {cfg.server_proxy_url}", cfg.server_proxy_url))
    candidates.append(("直接连接", None))

    last_error = ""
    for desc, proxy in candidates:
        opener = build_opener(proxy)
        req = urllib.request.Request(
            f"{cfg.server_base_url}/status",
            headers=make_headers(cfg.server_auth_token),
            method="GET",
        )
        try:
            with opener.open(req, timeout=6) as resp:
                if resp.status == 200:
                    data = json.loads(resp.read().decode("utf-8", errors="replace"))
                    log(tag, f"已检测到在线内网服务器（{desc}）：{cfg.server_base_url}")
                    return opener, data, ""
                last_error = f"HTTP {resp.status}"
        except Exception as exc:
            last_error = str(exc)
    return None, None, last_error


def get_remote_hash(opener: urllib.request.OpenerDirector, cfg: DeployConfig, remote_path: str) -> str | None:
    encoded = urllib.parse.quote(remote_path, safe="")
    req = urllib.request.Request(
        f"{cfg.server_base_url}/file_hash?path={encoded}",
        headers=make_headers(cfg.server_auth_token),
        method="GET",
    )
    try:
        with opener.open(req, timeout=10) as resp:
            if resp.status != 200:
                raise RuntimeError(f"读取远端哈希失败（HTTP {resp.status}）：{remote_path}")
            payload = json.loads(resp.read().decode("utf-8", errors="replace"))
            return str(payload.get("sha256", "")).lower() or None
    except urllib.error.HTTPError as exc:
        if exc.code == 404:
            return None
        raise RuntimeError(f"读取远端哈希失败（HTTP {exc.code}）：{remote_path}") from exc


def upload_and_verify(
    opener: urllib.request.OpenerDirector,
    cfg: DeployConfig,
    local_file: Path,
    remote_path: str,
    tag: str,
) -> bool:
    local_hash = sha256_file(local_file)
    remote_hash = get_remote_hash(opener, cfg, remote_path)
    if remote_hash == local_hash:
        log(tag, f"远端文件已是最新版本，跳过上传：{remote_path}")
        return False

    log(tag, f"正在上传 {local_file.name} -> {remote_path}（{local_file.stat().st_size / 1024:.1f} KB）")
    encoded = urllib.parse.quote(remote_path, safe="")
    body = local_file.read_bytes()
    req = urllib.request.Request(
        f"{cfg.server_base_url}/file?path={encoded}",
        data=body,
        headers=make_headers(cfg.server_auth_token, "application/octet-stream"),
        method="PUT",
    )
    with opener.open(req, timeout=120) as resp:
        if resp.status not in (200, 201, 204):
            raise RuntimeError(f"上传失败（HTTP {resp.status}）：{remote_path}")

    verified_hash = get_remote_hash(opener, cfg, remote_path)
    if verified_hash != local_hash:
        raise RuntimeError(f"远端哈希校验不一致：{remote_path}（本地 {local_hash[:12]}，远端 {verified_hash}）")
    log(tag, f"上传并校验通过：{remote_path}（SHA256 前12位：{local_hash[:12]}）")
    return True


def trigger_server_restart(opener: urllib.request.OpenerDirector, cfg: DeployConfig, before_success: str, tag: str) -> None:
    log(tag, "正在触发内网服务器应用新版 WindowsStreamServer 服务")
    req = urllib.request.Request(
        f"{cfg.server_base_url}/restart",
        data=b"",
        headers=make_headers(cfg.server_auth_token),
        method="POST",
    )
    with opener.open(req, timeout=15) as resp:
        if resp.status not in (200, 202):
            raise RuntimeError(f"触发服务器重启失败（HTTP {resp.status}）")

    deadline = time.monotonic() + 180.0
    while time.monotonic() < deadline:
        time.sleep(2.5)
        try:
            status_req = urllib.request.Request(
                f"{cfg.server_base_url}/status",
                headers=make_headers(cfg.server_auth_token),
                method="GET",
            )
            with opener.open(status_req, timeout=8) as resp:
                status = json.loads(resp.read().decode("utf-8", errors="replace"))
        except Exception:
            continue
        restart = status.get("restart") or {}
        if restart.get("in_progress"):
            continue
        if restart.get("last_error"):
            raise RuntimeError(f"内网服务器发布失败：{restart['last_error']}")
        if status.get("backend_healthy") and restart.get("last_success_at") != before_success:
            log(tag, "内网服务器已恢复健康，新版 WindowsStreamServer 服务已生效")
            return
    raise RuntimeError("等待内网服务器恢复超时（超过 180 秒）")


def deploy_remote_server(
    cfg: DeployConfig,
    strict: bool = False,
    tag: str = "内网服务器",
) -> dict:
    started = time.perf_counter()
    if not cfg.server_enabled:
        return {"status": "skipped", "reason": "配置已关闭内网服务器部署", "elapsed": 0.0}

    # 等待代理通道就绪后最多重试探测 3 次（每次间隔 3 秒）
    opener = None
    status = None
    last_error = ""
    for attempt in range(3):
        opener, status, last_error = probe_server(cfg, tag)
        if opener is not None and status is not None:
            break
        if attempt < 2:
            time.sleep(3)

    if opener is None or status is None:
        reason = f"未检测到在线内网服务器 {cfg.server_base_url}（{last_error}）"
        if not strict:
            log(tag, f"{reason}，已跳过内网服务器部署")
            return {"status": "skipped", "reason": reason, "elapsed": time.perf_counter() - started}
        raise RuntimeError(reason)

    restart_info = status.get("restart") or {}
    if restart_info.get("in_progress") or not status.get("backend_healthy"):
        reason = "内网服务器当前正在发布或处于不健康状态，跳过推送"
        if not strict:
            log(tag, reason)
            return {"status": "skipped", "reason": reason, "elapsed": time.perf_counter() - started}
        raise RuntimeError(reason)

    service_dir = WINDOWS_DIR / "tools" / "server-service"
    uploads = [
        (cfg.host_runtime_exe, f"{cfg.server_remote_dir}/WindowsStreamHost.next.exe"),
        (service_dir / "install-server.ps1", f"{cfg.server_remote_dir}/install-server.ps1"),
        (service_dir / "server-service.ini", f"{cfg.server_remote_dir}/server-service.ini"),
    ]
    changed_count = 0
    for local_file, remote_path in uploads:
        if not local_file.is_file():
            raise FileNotFoundError(f"缺少服务器部署文件：{local_file}")
        if upload_and_verify(opener, cfg, local_file, remote_path, tag):
            changed_count += 1

    if changed_count == 0:
        log(tag, "内网服务器 WindowsStreamServer 已是最新版本，无需重启")
        return {"status": "up_to_date", "elapsed": time.perf_counter() - started}

    if cfg.server_restart_on_change:
        before_success = str(restart_info.get("last_success_at", ""))
        trigger_server_restart(opener, cfg, before_success, tag)
        return {"status": "updated", "changed_files": changed_count, "elapsed": time.perf_counter() - started}

    log(tag, "已上传全部更新文件（按配置未自动触发重启，将在下次发布时生效）")
    return {"status": "staged", "changed_files": changed_count, "elapsed": time.perf_counter() - started}
