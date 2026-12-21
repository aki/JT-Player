# CI smoke test: launch JTPlayer.exe on the Windows runner, wait, screenshot.
# Usage (from repo root): pwsh tools/ci-smoke.ps1 [-Exe dist\JTPlayer.exe] [-Out smoke.png]
# Exit 0 = process stayed alive and screenshot saved. Non-zero = failure (see log).
# Note: no sound card on the runner is fine - BASS_Init failure only sets an
# error state in PlayerEngine, the window still opens. Liveness is what matters.
param(
    [string]$Exe = "dist\JTPlayer.exe",
    [string]$Out = "smoke.png",
    [int]$WaitSeconds = 5
)

$ErrorActionPreference = "Stop"

if (-not (Test-Path $Exe)) {
    Write-Host "::error::smoke: exe not found: $Exe"
    exit 1
}
$exeFull = (Resolve-Path $Exe).Path
$workDir = Split-Path $exeFull -Parent
Write-Host "smoke: launching $exeFull (cwd=$workDir)"

$proc = Start-Process -FilePath $exeFull -WorkingDirectory $workDir -PassThru
try {
    Start-Sleep -Seconds $WaitSeconds
    $proc.Refresh()
    if ($proc.HasExited) {
        Write-Host "::error::smoke: JTPlayer exited early, exit code $($proc.ExitCode)"
        exit 1
    }
    Write-Host "smoke: process alive, pid=$($proc.Id), title='$($proc.MainWindowTitle)', handle=$($proc.MainWindowHandle)"
    if ($proc.MainWindowHandle -eq 0) {
        Write-Host "::warning::smoke: no main window handle yet (may still be starting)"
        Start-Sleep -Seconds 3
        $proc.Refresh()
        if ($proc.HasExited) {
            Write-Host "::error::smoke: JTPlayer exited during extra wait, exit code $($proc.ExitCode)"
            exit 1
        }
        Write-Host "smoke: after extra wait, title='$($proc.MainWindowTitle)', handle=$($proc.MainWindowHandle)"
    }

    # Full-screen screenshot via .NET. Runner desktop is usually 1024x768 or
    # larger; use the actual primary screen bounds, whatever they are.
    Add-Type -AssemblyName System.Windows.Forms
    Add-Type -AssemblyName System.Drawing
    $bounds = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
    Write-Host "smoke: screen $($bounds.Width)x$($bounds.Height)"
    if ($bounds.Width -le 0 -or $bounds.Height -le 0) {
        Write-Host "::error::smoke: invalid screen bounds"
        exit 1
    }
    $bmp = New-Object System.Drawing.Bitmap($bounds.Width, $bounds.Height)
    try {
        $gfx = [System.Drawing.Graphics]::FromImage($bmp)
        try {
            $gfx.CopyFromScreen($bounds.Location, [System.Drawing.Point]::Empty, $bounds.Size)
        } finally {
            $gfx.Dispose()
        }
        $outFull = Join-Path (Get-Location) $Out
        $bmp.Save($outFull, [System.Drawing.Imaging.ImageFormat]::Png)
        $size = (Get-Item $outFull).Length
        Write-Host "smoke: screenshot saved $outFull ($size bytes)"
        if ($size -lt 1024) {
            Write-Host "::warning::smoke: screenshot suspiciously small ($size bytes), screen may be blank"
        }
    } catch {
        Write-Host "::error::smoke: screenshot failed: $_"
        exit 1
    } finally {
        $bmp.Dispose()
    }
} finally {
    if (-not $proc.HasExited) {
        # Polite close first, force-kill if it lingers.
        $null = $proc.CloseMainWindow()
        if (-not $proc.WaitForExit(3000)) {
            Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
        }
        Write-Host "smoke: process closed"
    }
}
Write-Host "smoke: OK"
exit 0
