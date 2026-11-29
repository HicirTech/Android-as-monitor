#Requires -RunAsAdministrator
<#
.SYNOPSIS
Installs the display driver: trusts its local test certificate, adds the driver package, creates the virtual adapter.
Then lets screens reach this PC through Windows Firewall.

.DESCRIPTION
Run from an elevated PowerShell. Rerun after every driver rebuild, with the companion stopped.
Secure Boot, BitLocker and test signing are not touched. tools\uninstall-driver.ps1 undoes all of it.
#>
$ErrorActionPreference = 'Stop'

$root = Split-Path $PSScriptRoot
$package = Join-Path $root 'out\driver'
$inf = Join-Path $package 'AndroidUsbMonitor.inf'
$certificate = Join-Path $package 'AndroidUsbMonitor.cer'
$companion = Join-Path $root 'out\companion\aum-companion.exe'

foreach ($required in $inf, $certificate, $companion) {
    if (-not (Test-Path $required)) { throw "$required is missing: run tools\build-driver.ps1 and tools\build-companion.ps1 first" }
}

Write-Host 'trusting the local test certificate (LocalMachine Root and TrustedPublisher)'
Import-Certificate -FilePath $certificate -CertStoreLocation Cert:\LocalMachine\Root | Out-Null
Import-Certificate -FilePath $certificate -CertStoreLocation Cert:\LocalMachine\TrustedPublisher | Out-Null

$device = Get-PnpDevice -PresentOnly -InstanceId 'ROOT\ANDROIDUSBMONITOR\*' -ErrorAction SilentlyContinue
if (-not $device) {
    Write-Host 'creating the virtual adapter'
    & $companion install-device
    if ($LASTEXITCODE -ne 0) { throw "install-device failed with exit code $LASTEXITCODE" }
}

Write-Host 'adding the driver package'
& pnputil.exe /add-driver $inf /install
# 259 is ERROR_NO_MORE_ITEMS: the package was added, but no device needed it, as when this build is already installed.
$ERROR_SUCCESS_REBOOT_REQUIRED = 3010
if ($LASTEXITCODE -eq $ERROR_SUCCESS_REBOOT_REQUIRED) { Write-Host 'Windows asks for a reboot before this build takes effect' }
elseif ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 259) { throw "pnputil failed with exit code $LASTEXITCODE" }

if ($device) {
    Write-Host 'restarting the virtual adapter so that it loads this build'
    & pnputil.exe /restart-device $device.InstanceId
}

Write-Host 'letting screens through Windows Firewall'
# Screens dial the PC, so Windows has to let them in: on the port they dial and look for the PC on, and on the port pages are
# served on. kStreamPort and kWebPort in shared\stream_protocol.h. By port, not by program, so that it does not matter where the
# programs are started from: a path on a network share is not one a program rule can be relied on to match.
$streamPort = 27183
$webPort = 27190
$firewallGroup = 'Android USB Monitor'
Get-NetFirewallRule -Group $firewallGroup -ErrorAction SilentlyContinue | Remove-NetFirewallRule
$rule = @{ Group = $firewallGroup; Direction = 'Inbound'; Action = 'Allow' }
New-NetFirewallRule @rule -DisplayName "$firewallGroup (screens)" -Protocol TCP -LocalPort $streamPort, $webPort -Profile Private, Domain | Out-Null
New-NetFirewallRule @rule -DisplayName "$firewallGroup (finding the PC)" -Protocol UDP -LocalPort $streamPort -Profile Private, Domain | Out-Null
# A phone's USB tethering is a network Windows calls public. On such a network only a cable counts, and only that network's own
# addresses, so that the port stays shut on public Wi-Fi.
$overCable = @{ Profile = 'Public'; InterfaceType = 'Wired'; RemoteAddress = 'LocalSubnet' }
New-NetFirewallRule @rule @overCable -DisplayName "$firewallGroup (screens over a cable)" -Protocol TCP -LocalPort $streamPort | Out-Null
New-NetFirewallRule @rule @overCable -DisplayName "$firewallGroup (finding the PC over a cable)" -Protocol UDP -LocalPort $streamPort | Out-Null

Get-PnpDevice -InstanceId 'ROOT\ANDROIDUSBMONITOR\*' | Format-Table Status, Class, FriendlyName, InstanceId -AutoSize
Write-Host 'driver events:'
& "$PSScriptRoot\driver-events.ps1" -Count 5
