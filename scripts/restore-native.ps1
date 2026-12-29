# Mac-LockScreen 紧急恢复：立刻让系统回到 Windows 原生锁屏/登录界面（需管理员）
#   · 删除凭据提供程序注册（LogonUI 立刻不再加载 MacLockScreenCP）
#   · 结束正在运行的 Mac-LockScreen 宿主窗口
#   · 恢复锁屏策略（删除 NoLockScreen=1，或还原安装前的值）
# 用法：在另一台已登录的会话/另一管理员窗口里运行 scripts\restore-native.bat；
#       或在自定义锁屏上直接按 ESC（无需运行任何程序）。
$ErrorActionPreference = 'Continue'
$clsid = '{B7A3E1C2-9D4F-4E6A-A1B2-3C4D5E6F7081}'
$legacyClsid = '{8C6B0E71-5A42-4F53-9A3D-6E2F1B7C4D01}'

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) { Write-Host '请以管理员身份运行。' -ForegroundColor Red; exit 1 }

Write-Host '[1/4] 结束 Mac-LockScreen 宿主…'
Get-Process MacLockScreen, MacLockScreenSetting -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue

Write-Host '[2/4] 停止并删除黑幕守护服务…'
$svcName = 'MacLockScreenGuard'
if (Get-Service -Name $svcName -ErrorAction SilentlyContinue) {
    Stop-Service -Name $svcName -Force -ErrorAction SilentlyContinue
    & sc.exe delete $svcName | Out-Null
    Get-Process MacLockScreenGuard -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
}

Write-Host '[3/4] 删除凭据提供程序注册…'
foreach ($id in @($clsid, $legacyClsid)) {
    foreach ($k in @("HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\$id", "HKLM:\SOFTWARE\Classes\CLSID\$id")) {
        if (Test-Path $k) { Remove-Item -Path $k -Recurse -Force -ErrorAction SilentlyContinue }
    }
}

Write-Host '[4/4] 恢复锁屏策略…'
$key = 'HKLM:\SOFTWARE\Policies\Microsoft\Windows\Personalization'
$statePath = Join-Path $PSScriptRoot 'install-state.json'
if (Test-Path $statePath) {
    $s = Get-Content $statePath -Raw | ConvertFrom-Json
    if ($s.NoLockScreenExisted) { Set-ItemProperty -Path $key -Name NoLockScreen -Value ([int]$s.NoLockScreenValue) -ErrorAction SilentlyContinue }
    else { Remove-ItemProperty -Path $key -Name NoLockScreen -ErrorAction SilentlyContinue }
} else {
    Remove-ItemProperty -Path $key -Name NoLockScreen -ErrorAction SilentlyContinue
}

Write-Host '已恢复原生锁屏。按 Ctrl+Alt+Del 或 Win+L 查看。' -ForegroundColor Green
