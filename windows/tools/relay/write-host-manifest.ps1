param(
    [Parameter(Mandatory)][string]$Launcher,
    [string]$ManifestTool
)

$ErrorActionPreference = 'Stop'
$source = (Resolve-Path -LiteralPath $Launcher).Path
if (!$ManifestTool) {
    $kits = Get-ItemPropertyValue -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots' -Name KitsRoot10
    $ManifestTool = Get-ChildItem -LiteralPath (Join-Path $kits 'bin') -Directory |
        Where-Object Name -Match '^10\.\d+\.\d+\.\d+$' |
        Sort-Object { [version]$_.Name } -Descending |
        ForEach-Object { Join-Path $_.FullName 'x64\mt.exe' } |
        Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } |
        Select-Object -First 1
    if (!$ManifestTool) { throw '未找到 Windows SDK 的 mt.exe，请通过 -ManifestTool 指定路径。' }
}

$manifest = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../resources/host-package.manifest')).Path
& $ManifestTool -nologo -manifest $manifest "-outputresource:$source;#1"
if ($LASTEXITCODE -ne 0) { throw '写入被控端启动权限清单失败。' }
