# CI smoke test for a built Windows app. Starts it, checks it stays up and
# writes its log, opens a tel: link through a second launch (which must hand
# the link to the running copy and exit), then stops it and looks for panics.
# Usage: scripts\smoke-windows.ps1 -Exe path\to\sip-softphone.exe
param([Parameter(Mandatory = $true)][string]$Exe)
$ErrorActionPreference = "Stop"

$logDir = Join-Path $env:LOCALAPPDATA "dev.jeremiah.sipsoftphone\logs"
$log = Join-Path $logDir "sip.log"
Remove-Item -Recurse -Force $logDir -ErrorAction SilentlyContinue

function Fail($msg) {
    Write-Host "::error title=Windows smoke test::$msg ($Exe)"
    if (Test-Path $log) { Write-Host "--- sip.log ---"; Get-Content $log }
    Get-Process sip-softphone -ErrorAction SilentlyContinue | Stop-Process -Force
    exit 1
}

$p = Start-Process -FilePath $Exe -PassThru
Start-Sleep -Seconds 10
if ($p.HasExited) { Fail "the app exited within 10 seconds (code $($p.ExitCode))" }
if (-not (Test-Path $log)) { Fail "no log at $log" }
if (-not (Select-String -Path $log -Pattern "^SIP Softphone .* on windows" -Quiet)) { Fail "the log has no start line" }

# A second launch with a link hands it over and exits.
$second = Start-Process -FilePath $Exe -ArgumentList "tel:5551234" -PassThru
if (-not $second.WaitForExit(30000)) { $second.Kill(); Fail "the second launch didn't exit" }
$got = $false
for ($i = 0; $i -lt 20 -and -not $got; $i++) {
    $got = Select-String -Path $log -Pattern "open link tel:5551234" -Quiet
    if (-not $got) { Start-Sleep -Milliseconds 500 }
}
if (-not $got) { Fail "the running app never got the tel: link" }
if ($p.HasExited) { Fail "the app exited after the second launch" }

Stop-Process -Id $p.Id -Force
$p.WaitForExit(10000) | Out-Null
if (Select-String -Path $log -Pattern "panic" -Quiet) { Fail "panic in the log" }
Write-Host "--- sip.log ---"; Get-Content $log
Write-Host "Smoke test passed: $Exe"
