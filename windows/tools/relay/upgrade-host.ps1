function Get-HostForElevation([uint32]$ProcessId, [string]$Creation, [string]$Folder) {
    $process = Get-Process -Id $ProcessId -ErrorAction Stop
    try {
        $null = $process.Handle
        $target = Join-Path $Folder 'WindowsStreamHost.exe'
        if ($process.HasExited -or $process.SessionId -ne $streamSession -or $process.Path -ne $target -or
            [string]$process.StartTime.ToFileTimeUtc() -cne $Creation) {
            throw '原被控端已退出或登录会话已改变。'
        }
        [pscustomobject]@{ Process = $process; Instance = [pscustomobject]@{ ExecutablePath = $target } }
    } catch {
        $process.Dispose()
        throw
    }
}

function Copy-UpgradeRemoteFiles([string]$Source, [string]$Target) {
    $ini = Join-Path $Target 'host.ini'
    $path = (Read-RelaySection $ini 'permissions').remote_files_ini
    if (!$path) { return }
    $original = [IO.Path]::GetFullPath([IO.Path]::Combine($Source, $path))
    $destination = Join-Path $Target 'remote-files.ini'
    if ([IO.File]::Exists($original)) {
        [IO.File]::Copy($original, $destination, $true)
    } else {
        [IO.File]::Delete($destination)
    }
    if (![WindowsStreamTakeover]::WritePrivateProfileString('permissions', 'remote_files_ini', 'remote-files.ini', $ini)) {
        throw '无法保留日志读取配置。'
    }
}

function Remove-LegacyAdminKeepAlive([string]$Folder, [string]$OwnerSid) {
    $name = 'WindowsStream-HostKeepAlive-' + $OwnerSid
    $root = [IO.Path]::GetFullPath((Join-Path $Folder '../..')) + '\'
    try {
        $task = Get-ScheduledTask -TaskName $name -TaskPath '\' -ErrorAction SilentlyContinue
        if ($task.Principal.RunLevel -eq 'Highest' -and @($task.Actions).Count -eq 1 -and
            $task.Actions[0].Execute.StartsWith($root, [StringComparison]::OrdinalIgnoreCase) -and
            $task.Actions[0].Arguments -eq '--scheduled-keepalive') {
            Stop-ScheduledTask -InputObject $task -ErrorAction SilentlyContinue
            Unregister-ScheduledTask -InputObject $task -Confirm:$false -ErrorAction Stop
        }
    } catch {
        Add-Content -LiteralPath (Join-Path $Folder 'startup.log') -Encoding UTF8 -ErrorAction SilentlyContinue `
            -Value ("$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') 无法移除旧版管理员自启动任务：$($_.Exception.Message)")
    }
}
