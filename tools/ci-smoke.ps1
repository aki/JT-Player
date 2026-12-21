# CI smoke test: launch JTPlayer.exe on the Windows runner, maximize its
# window (full-screen), wait for layout to settle, screenshot.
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

# Native helpers: display-mode change + window maximize via user32.
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;

public static class SmokeNative
{
    [DllImport("user32.dll")]
    public static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);

    [DllImport("user32.dll")]
    public static extern bool SetForegroundWindow(IntPtr hWnd);

    [DllImport("user32.dll")]
    public static extern bool IsZoomed(IntPtr hWnd);

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Ansi)]
    public struct DEVMODE
    {
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)]
        public string dmDeviceName;
        public short dmSpecVersion;
        public short dmDriverVersion;
        public short dmSize;
        public short dmDriverExtra;
        public int dmFields;
        public int dmPositionX;
        public int dmPositionY;
        public int dmDisplayOrientation;
        public int dmDisplayFixedOutput;
        public short dmColor;
        public short dmDuplex;
        public short dmYResolution;
        public short dmTTOption;
        public short dmCollate;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)]
        public string dmFormName;
        public short dmLogPixels;
        public int dmBitsPerPel;
        public int dmPelsWidth;
        public int dmPelsHeight;
        public int dmDisplayFlags;
        public int dmDisplayFrequency;
        public int dmICMMethod;
        public int dmICMIntent;
        public int dmMediaType;
        public int dmDitherType;
        public int dmReserved1;
        public int dmReserved2;
        public int dmPanningWidth;
        public int dmPanningHeight;
    }

    [DllImport("user32.dll", CharSet = CharSet.Ansi)]
    public static extern bool EnumDisplaySettings(string deviceName, int modeNum, ref DEVMODE devMode);

    [DllImport("user32.dll", CharSet = CharSet.Ansi)]
    public static extern int ChangeDisplaySettings(ref DEVMODE devMode, int flags);

    // Returns ChangeDisplaySettings result (0 = DISP_CHANGE_SUCCESSFUL),
    // or -999 if the current mode could not even be read.
    public static int TrySetResolution(int width, int height)
    {
        DEVMODE dm = new DEVMODE();
        dm.dmSize = (short)Marshal.SizeOf(typeof(DEVMODE));
        if (!EnumDisplaySettings(null, -1, ref dm)) return -999; // ENUM_CURRENT_SETTINGS
        dm.dmPelsWidth = width;
        dm.dmPelsHeight = height;
        dm.dmFields = 0x00080000 | 0x00100000; // DM_PELSWIDTH | DM_PELSHEIGHT
        return ChangeDisplaySettings(ref dm, 0);
    }
}
"@

Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing

# Best effort: enlarge the runner desktop so the maximized window is not
# cramped at 1024x768. Failure is fine - keep whatever resolution we have.
$bounds = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
Write-Host "smoke: screen before resize attempt $($bounds.Width)x$($bounds.Height)"
foreach ($mode in @(@(1920, 1080), @(1600, 900))) {
    if ($bounds.Width -ge $mode[0] -and $bounds.Height -ge $mode[1]) { break }
    try {
        $rc = [SmokeNative]::TrySetResolution($mode[0], $mode[1])
        Write-Host "smoke: ChangeDisplaySettings $($mode[0])x$($mode[1]) rc=$rc"
        if ($rc -eq 0) {
            Start-Sleep -Seconds 1
            break
        }
    } catch {
        Write-Host "::warning::smoke: resolution change $($mode[0])x$($mode[1]) failed: $_"
    }
}
$bounds = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
Write-Host "smoke: screen $($bounds.Width)x$($bounds.Height)"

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

    # Maximize so the screenshot shows the full layout, then let the
    # resize/layout/D2D repaint settle before capturing.
    if ($proc.MainWindowHandle -ne 0) {
        $hwnd = $proc.MainWindowHandle
        $null = [SmokeNative]::ShowWindow($hwnd, 3) # SW_MAXIMIZE
        $null = [SmokeNative]::SetForegroundWindow($hwnd)
        Start-Sleep -Milliseconds 1500
        $proc.Refresh()
        if ($proc.HasExited) {
            Write-Host "::error::smoke: JTPlayer exited after maximize, exit code $($proc.ExitCode)"
            exit 1
        }
        Write-Host "smoke: maximized=$([SmokeNative]::IsZoomed($hwnd))"
    } else {
        Write-Host "::warning::smoke: still no main window handle, skipping maximize"
    }

    # Full-screen screenshot via .NET, actual primary screen bounds.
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
