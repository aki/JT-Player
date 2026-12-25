# CI smoke test: launch JTPlayer.exe on the Windows runner twice and
# screenshot both UI modes plus the settings panel, stacked into one
# smoke.png (the workflow only uploads that single file):
#   stage 1 (top)    classic mode, window maximized (full-screen), then
#                    the settings panel opened via the gear button
#   stage 2 (bottom) cat-face mode (state.json uiMode=cat), window centered
#                    and NOT maximized (maximized falls back to classic)
# Usage (from repo root): pwsh tools/ci-smoke.ps1 [-Exe dist\JTPlayer.exe] [-Out smoke.png]
# Exit 0 = both stages stayed alive and the combined screenshot was saved.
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
$outFull = Join-Path (Get-Location) $Out
$tmpClassic = Join-Path ([System.IO.Path]::GetTempPath()) "jt-smoke-classic.png"
$tmpSettings = Join-Path ([System.IO.Path]::GetTempPath()) "jt-smoke-settings.png"
$tmpOnline = Join-Path ([System.IO.Path]::GetTempPath()) "jt-smoke-online.png"
$tmpCat = Join-Path ([System.IO.Path]::GetTempPath()) "jt-smoke-cat.png"
$tmpVideo = Join-Path ([System.IO.Path]::GetTempPath()) "jt-smoke-video.png"

# Native helpers: display-mode change, window placement, wallpaper via user32.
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

    [StructLayout(LayoutKind.Sequential)]
    public struct RECT
    {
        public int Left;
        public int Top;
        public int Right;
        public int Bottom;
    }

    [DllImport("user32.dll")]
    public static extern bool GetWindowRect(IntPtr hWnd, out RECT rect);

    [DllImport("user32.dll")]
    public static extern bool GetClientRect(IntPtr hWnd, out RECT rect);

    [DllImport("user32.dll")]
    public static extern uint GetDpiForWindow(IntPtr hWnd);

    [DllImport("user32.dll")]
    public static extern IntPtr SendMessage(IntPtr hWnd, uint msg,
        IntPtr wParam, IntPtr lParam);

    public delegate bool EnumChildProc(IntPtr hWnd, IntPtr lParam);

    [DllImport("user32.dll")]
    public static extern bool EnumChildWindows(IntPtr hWndParent,
        EnumChildProc lpEnumFunc, IntPtr lParam);

    [DllImport("user32.dll", CharSet = CharSet.Auto)]
    public static extern int GetClassName(IntPtr hWnd,
        System.Text.StringBuilder lpClassName, int nMaxCount);

    [DllImport("user32.dll")]
    public static extern bool IsWindowVisible(IntPtr hWnd);

    [DllImport("user32.dll")]
    public static extern bool SetWindowPos(IntPtr hWnd, IntPtr hWndInsertAfter,
        int x, int y, int cx, int cy, uint flags);

    [DllImport("user32.dll", CharSet = CharSet.Auto)]
    public static extern int SystemParametersInfo(int action, int param, string value, int flags);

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

function Set-UiMode([string]$Mode) {
    # Merge uiMode into the app state file, keeping any other fields.
    $dir = Join-Path $env:APPDATA "JT Player\JT Player"
    New-Item -ItemType Directory -Force $dir | Out-Null
    $path = Join-Path $dir "state.json"
    $state = @{}
    if (Test-Path $path) {
        try {
            $parsed = Get-Content $path -Raw | ConvertFrom-Json
            foreach ($prop in $parsed.PSObject.Properties) {
                $state[$prop.Name] = $prop.Value
            }
        } catch {
            Write-Host "::warning::smoke: existing state.json unparsable, rewriting: $_"
            $state = @{}
        }
    }
    $state["uiMode"] = $Mode
    $json = $state | ConvertTo-Json -Depth 10
    [System.IO.File]::WriteAllText($path, $json, [System.Text.UTF8Encoding]::new($false))
    Write-Host "smoke: state.json uiMode=$Mode ($path)"
}

function Capture-Screen([string]$Path, [string]$Label) {
    $bounds = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
    Write-Host "smoke: [$Label] screen $($bounds.Width)x$($bounds.Height)"
    if ($bounds.Width -le 0 -or $bounds.Height -le 0) {
        throw "invalid screen bounds"
    }
    $bmp = New-Object System.Drawing.Bitmap($bounds.Width, $bounds.Height)
    try {
        $gfx = [System.Drawing.Graphics]::FromImage($bmp)
        try {
            $gfx.CopyFromScreen($bounds.Location, [System.Drawing.Point]::Empty, $bounds.Size)
        } finally {
            $gfx.Dispose()
        }
        $bmp.Save($Path, [System.Drawing.Imaging.ImageFormat]::Png)
    } finally {
        $bmp.Dispose()
    }
    $size = (Get-Item $Path).Length
    Write-Host "smoke: [$Label] screenshot saved $Path ($size bytes, $($bounds.Width)x$($bounds.Height))"
    if ($size -lt 1024) {
        Write-Host "::warning::smoke: [$Label] screenshot suspiciously small ($size bytes), screen may be blank"
    }
}

function Report-Memory($Proc, [string]$Label) {
    # Working set is what Task Manager shows by default; private bytes is
    # the committed private memory. Both in MB, one decimal.
    try {
        $Proc.Refresh()
        $ws = [Math]::Round($Proc.WorkingSet64 / 1MB, 1)
        $priv = [Math]::Round($Proc.PrivateMemorySize64 / 1MB, 1)
        $peak = [Math]::Round($Proc.PeakWorkingSet64 / 1MB, 1)
        $line = "memory: [$Label] workingSet=${ws}MB private=${priv}MB peakWorkingSet=${peak}MB"
        Write-Host $line
        # Also to memory.txt beside smoke.png so the workflow artifact
        # carries the numbers (job logs are not API-readable here).
        Add-Content -Path (Join-Path (Get-Location) "memory.txt") -Value $line
    } catch {
        Write-Host "::warning::memory: [$Label] sample failed: $_"
    }
}

function New-TestWav([string]$Path) {
    # 30s 44.1kHz stereo 16-bit sine tone, written raw (no ffmpeg needed).
    $rate = 44100; $seconds = 30; $channels = 2; $bits = 16
    $frames = $rate * $seconds
    $dataBytes = $frames * $channels * ($bits / 8)
    $fs = [System.IO.File]::Create($Path)
    try {
        $bw = New-Object System.IO.BinaryWriter($fs)
        try {
            $bw.Write([System.Text.Encoding]::ASCII.GetBytes("RIFF"))
            $bw.Write([int](36 + $dataBytes))
            $bw.Write([System.Text.Encoding]::ASCII.GetBytes("WAVEfmt "))
            $bw.Write([int]16); $bw.Write([short]1)
            $bw.Write([short]$channels); $bw.Write([int]$rate)
            $bw.Write([int]($rate * $channels * $bits / 8))
            $bw.Write([short]($channels * $bits / 8)); $bw.Write([short]$bits)
            $bw.Write([System.Text.Encoding]::ASCII.GetBytes("data"))
            $bw.Write([int]$dataBytes)
            for ($i = 0; $i -lt $frames; $i++) {
                $v = [short](8000 * [Math]::Sin(2 * [Math]::PI * 440 * $i / $rate))
                $bw.Write($v); $bw.Write($v)
            }
        } finally { $bw.Dispose() }
    } finally { $fs.Dispose() }
}

function New-TestAvi([string]$Path) {
    # 12s uncompressed BGR24 AVI (320x180@10fps gradient) + PCM sine,
    # written raw so the video-in-lyrics-stage path can be screenshot
    # without an ffmpeg binary on the runner.
    $w = 320; $h = 180; $fps = 10; $seconds = 12
    $frames = $fps * $seconds
    $rate = 44100; $channels = 2
    $samplesPerFrame = [int]($rate / $fps)
    $audioChunk = $samplesPerFrame * $channels * 2
    $frameBytes = $w * $h * 3
    $moviBytes = 4 + $frames * (8 + $frameBytes + 8 + $audioChunk)
    $idxBytes = $frames * 2 * 16
    $fs = [System.IO.File]::Create($Path)
    try {
        $bw = New-Object System.IO.BinaryWriter($fs)
        try {
            $ascii = [System.Text.Encoding]::ASCII
            $bw.Write($ascii.GetBytes("RIFF"))
            $bw.Write([int](4 + 8 + 294 + 8 + $moviBytes + 8 + $idxBytes))
            $bw.Write($ascii.GetBytes("AVI "))
            $bw.Write($ascii.GetBytes("LIST")); $bw.Write([int]294)
            $bw.Write($ascii.GetBytes("hdrl"))
            $bw.Write($ascii.GetBytes("avih")); $bw.Write([int]56)
            $bw.Write([int](1000000 / $fps)); $bw.Write([int]($frameBytes * $fps))
            $bw.Write([int]0); $bw.Write([int]0x10) # AVIF_HASINDEX
            $bw.Write([int]$frames); $bw.Write([int]0)
            $bw.Write([int]2); $bw.Write([int]0)
            $bw.Write([int]$w); $bw.Write([int]$h)
            1..4 | ForEach-Object { $bw.Write([int]0) }
            # video stream header + format (64 + 48)
            $bw.Write($ascii.GetBytes("LIST")); $bw.Write([int]116)
            $bw.Write($ascii.GetBytes("strl"))
            $bw.Write($ascii.GetBytes("strh")); $bw.Write([int]56)
            $bw.Write($ascii.GetBytes("vids")); $bw.Write($ascii.GetBytes("DIB "))
            $bw.Write([int]0); $bw.Write([short]0); $bw.Write([short]0)
            $bw.Write([int]0); $bw.Write([int]1); $bw.Write([int]$fps)
            $bw.Write([int]0); $bw.Write([int]$frames)
            $bw.Write([int]$frameBytes); $bw.Write([int]-1)
            $bw.Write([int]0)
            $bw.Write([short]0); $bw.Write([short]0)
            $bw.Write([short]$w); $bw.Write([short]$h)
            $bw.Write($ascii.GetBytes("strf")); $bw.Write([int]40)
            $bw.Write([int]40); $bw.Write([int]$w); $bw.Write([int]$h)
            $bw.Write([short]1); $bw.Write([short]24)
            $bw.Write([int]0); $bw.Write([int]$frameBytes)
            $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0)
            # audio stream header + format (64 + 26 -> padded in list size)
            $bw.Write($ascii.GetBytes("LIST")); $bw.Write([int]94)
            $bw.Write($ascii.GetBytes("strl"))
            $bw.Write($ascii.GetBytes("strh")); $bw.Write([int]56)
            $bw.Write($ascii.GetBytes("auds")); $bw.Write([int]0)
            $bw.Write([int]0); $bw.Write([short]0); $bw.Write([short]0)
            $bw.Write([int]0); $bw.Write([int]4)
            $bw.Write([int]($rate * $channels * 2))
            $bw.Write([int]0); $bw.Write([int]($rate * $seconds))
            $bw.Write([int]$audioChunk); $bw.Write([int]-1)
            $bw.Write([int]4)
            $bw.Write([short]0); $bw.Write([short]0)
            $bw.Write([short]0); $bw.Write([short]0)
            $bw.Write($ascii.GetBytes("strf")); $bw.Write([int]18)
            $bw.Write([short]1); $bw.Write([short]$channels)
            $bw.Write([int]$rate); $bw.Write([int]($rate * $channels * 2))
            $bw.Write([short]4); $bw.Write([short]16); $bw.Write([short]0)
            # movi
            $bw.Write($ascii.GetBytes("LIST")); $bw.Write([int]$moviBytes)
            $bw.Write($ascii.GetBytes("movi"))
            $index = New-Object System.Collections.ArrayList
            $offset = 4
            for ($f = 0; $f -lt $frames; $f++) {
                $bw.Write($ascii.GetBytes("00dc")); $bw.Write([int]$frameBytes)
                $null = $index.Add(@("00dc", $offset, $frameBytes))
                $offset += 8 + $frameBytes
                # bottom-up BGR gradient, hue shifts with time
                for ($y = $h - 1; $y -ge 0; $y--) {
                    $row = New-Object byte[] ($w * 3)
                    for ($x = 0; $x -lt $w; $x++) {
                        $row[$x * 3]     = [byte](($x + $f * 8) % 256)
                        $row[$x * 3 + 1] = [byte](($y * 255 / $h) % 256)
                        $row[$x * 3 + 2] = [byte]((255 - $x * 255 / $w) % 256)
                    }
                    $bw.Write($row)
                }
                $bw.Write($ascii.GetBytes("01wb")); $bw.Write([int]$audioChunk)
                $null = $index.Add(@("01wb", $offset, $audioChunk))
                $offset += 8 + $audioChunk
                for ($i = 0; $i -lt $samplesPerFrame; $i++) {
                    $t = ($f * $samplesPerFrame + $i) / $rate
                    $v = [short](8000 * [Math]::Sin(2 * [Math]::PI * 440 * $t))
                    $bw.Write($v); $bw.Write($v)
                }
            }
            $bw.Write($ascii.GetBytes("idx1")); $bw.Write([int]$idxBytes)
            foreach ($e in $index) {
                $bw.Write($ascii.GetBytes($e[0]))
                $bw.Write([int]0x10)
                $bw.Write([int]$e[1]); $bw.Write([int]$e[2])
            }
        } finally { $bw.Dispose() }
    } finally { $fs.Dispose() }
}

function Set-ContentState {
    # Deterministic state for the content-memory stages: classic mode,
    # no online-lyrics network search, no restore of a previous track.
    $dir = Join-Path $env:APPDATA "JT Player\JT Player"
    New-Item -ItemType Directory -Force $dir | Out-Null
    $path = Join-Path $dir "state.json"
    $state = @{}
    if (Test-Path $path) {
        try {
            $parsed = Get-Content $path -Raw | ConvertFrom-Json
            foreach ($prop in $parsed.PSObject.Properties) {
                $state[$prop.Name] = $prop.Value
            }
        } catch {
            $state = @{}
        }
    }
    $state["uiMode"] = "classic"
    $state["onlineLyricsEnabled"] = $false
    $state["autoPlayOnOpen"] = $false
    $state["currentPath"] = ""
    $json = $state | ConvertTo-Json -Depth 10
    [System.IO.File]::WriteAllText($path, $json,
        [System.Text.UTF8Encoding]::new($false))
}

function Set-Playlist([int]$Count) {
    # Realistic-length fields; artist+duration present so the tag-scan
    # thread stays idle and only the in-memory list is measured.
    $dir = Join-Path $env:APPDATA "JT Player\JT Player"
    New-Item -ItemType Directory -Force $dir | Out-Null
    $tracks = @()
    for ($i = 1; $i -le $Count; $i++) {
        $n = "{0:D5}" -f $i
        $tracks += [ordered]@{
            album = "Album Name Number $n Extended Edition"
            artist = "Artist Name $n"
            duration = 213.5
            path = "C:/Users/Test/Music/Artist Name $n/Album Name Number $n/Song Title Number $n.flac"
            title = "Song Title Number $n Remastered"
        }
    }
    $root = [ordered]@{
        currentIndex = -1
        tracks = $tracks
        version = 1
    }
    $json = $root | ConvertTo-Json -Depth 5 -Compress
    [System.IO.File]::WriteAllText((Join-Path $dir "playlist.json"),
        $json, [System.Text.UTF8Encoding]::new($false))
    Write-Host "smoke: playlist.json tracks=$Count bytes=$($json.Length)"
}

function New-TestCover([string]$Path) {
    # 2000x2000 cover; the app decodes it down to max 384px.
    $bmp = New-Object System.Drawing.Bitmap(2000, 2000)
    try {
        $gfx = [System.Drawing.Graphics]::FromImage($bmp)
        try {
            for ($y = 0; $y -lt 2000; $y += 40) {
                for ($x = 0; $x -lt 2000; $x += 40) {
                    $brush = New-Object System.Drawing.SolidBrush(
                        [System.Drawing.Color]::FromArgb(
                            ($x * 7 + $y) % 256, ($y * 5 + $x) % 256,
                            ($x + $y * 3) % 256))
                    try {
                        $gfx.FillRectangle($brush, $x, $y, 40, 40)
                    } finally {
                        $brush.Dispose()
                    }
                }
            }
        } finally {
            $gfx.Dispose()
        }
        $bmp.Save($Path, [System.Drawing.Imaging.ImageFormat]::Png)
    } finally {
        $bmp.Dispose()
    }
    Write-Host "smoke: cover $Path bytes=$((Get-Item $Path).Length)"
}

function New-TestLyrics([string]$Path, [int]$Lines) {
    $sb = New-Object System.Text.StringBuilder
    [void]$sb.AppendLine("[ti:Test Song]")
    [void]$sb.AppendLine("[ar:Test Artist]")
    for ($i = 0; $i -lt $Lines; $i++) {
        $t = $i * 0.15
        $mm = [int][Math]::Floor($t / 60)
        $ss = $t - $mm * 60
        [void]$sb.AppendLine(("[{0:D2}:{1:00.00}]Lyric line number {2} with some words to sing along" -f $mm, $ss, $i))
    }
    [System.IO.File]::WriteAllText($Path, $sb.ToString(),
        [System.Text.UTF8Encoding]::new($false))
    Write-Host "smoke: lyrics $Path lines=$Lines bytes=$((Get-Item $Path).Length)"
}

function Start-JTPlayer([string]$Label, [string]$Argument = "") {
    Write-Host "smoke: [$Label] launching $exeFull $Argument (cwd=$workDir)"
    if ($Argument) {
        $proc = Start-Process -FilePath $exeFull -WorkingDirectory $workDir -ArgumentList "`"$Argument`"" -PassThru
    } else {
        $proc = Start-Process -FilePath $exeFull -WorkingDirectory $workDir -PassThru
    }
    Start-Sleep -Seconds $WaitSeconds
    $proc.Refresh()
    if ($proc.HasExited) {
        throw "[$Label] JTPlayer exited early, exit code $($proc.ExitCode)"
    }
    Write-Host "smoke: [$Label] process alive, pid=$($proc.Id), title='$($proc.MainWindowTitle)', handle=$($proc.MainWindowHandle)"
    if ($proc.MainWindowHandle -eq 0) {
        Write-Host "::warning::smoke: [$Label] no main window handle yet (may still be starting)"
        Start-Sleep -Seconds 3
        $proc.Refresh()
        if ($proc.HasExited) {
            throw "[$Label] JTPlayer exited during extra wait, exit code $($proc.ExitCode)"
        }
        Write-Host "smoke: [$Label] after extra wait, title='$($proc.MainWindowTitle)', handle=$($proc.MainWindowHandle)"
    }
    return $proc
}

function Close-JTPlayer($Proc, [string]$Label) {
    if ($null -ne $Proc -and -not $Proc.HasExited) {
        # Polite close first, force-kill if it lingers.
        $null = $Proc.CloseMainWindow()
        if (-not $Proc.WaitForExit(3000)) {
            Stop-Process -Id $Proc.Id -Force -ErrorAction SilentlyContinue
            $null = $Proc.WaitForExit(3000)
        }
        Write-Host "smoke: [$Label] process closed"
    }
}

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

# Solid bright desktop background so the cat-face window outline stands out
# against it in stage 2. Best effort only.
try {
    $wallPath = Join-Path ([System.IO.Path]::GetTempPath()) "jt-smoke-wall.bmp"
    $wall = New-Object System.Drawing.Bitmap(64, 64)
    try {
        $wgfx = [System.Drawing.Graphics]::FromImage($wall)
        try {
            $wgfx.Clear([System.Drawing.Color]::FromArgb(0, 150, 170))
        } finally {
            $wgfx.Dispose()
        }
        $wall.Save($wallPath, [System.Drawing.Imaging.ImageFormat]::Bmp)
    } finally {
        $wall.Dispose()
    }
    # SPI_SETDESKWALLPAPER = 0x0014, SPIF_UPDATEINIFILE|SPIF_SENDCHANGE = 3
    $rc = [SmokeNative]::SystemParametersInfo(0x0014, 0, $wallPath, 3)
    Write-Host "smoke: set solid wallpaper rc=$rc"
    Start-Sleep -Milliseconds 500
} catch {
    Write-Host "::warning::smoke: wallpaper change failed (non-blocking): $_"
}

try {
    # ---- Stage 1: classic mode, maximized ----
    Set-UiMode "classic"
    $proc = Start-JTPlayer "classic"
    try {
        Report-Memory $proc "classic-startup"
        if ($proc.MainWindowHandle -ne 0) {
            $hwnd = $proc.MainWindowHandle
            $null = [SmokeNative]::ShowWindow($hwnd, 3) # SW_MAXIMIZE
            $null = [SmokeNative]::SetForegroundWindow($hwnd)
            Start-Sleep -Milliseconds 1500
            $proc.Refresh()
            if ($proc.HasExited) {
                throw "[classic] JTPlayer exited after maximize, exit code $($proc.ExitCode)"
            }
            Write-Host "smoke: [classic] maximized=$([SmokeNative]::IsZoomed($hwnd))"
        } else {
            Write-Host "::warning::smoke: [classic] still no main window handle, skipping maximize"
        }
        Report-Memory $proc "classic-maximized"
        Capture-Screen $tmpClassic "classic"
        # Regression: the DComp host is a full-client-area STATIC child.
        # It must answer WM_NCHITTEST with HTTRANSPARENT (-1) so real
        # mouse clicks fall through to the main window. Subclassing it
        # without preserving that made every main-window control
        # unclickable (v1.0.11), which SendMessage-based clicks below
        # cannot catch because they bypass hit testing entirely.
        if ($proc.MainWindowHandle -ne 0) {
            $hwnd = $proc.MainWindowHandle
            $script:childWindows = @()
            $enumProc = [SmokeNative+EnumChildProc]{
                param($child, $lParam)
                $script:childWindows += $child
                return $true
            }
            $null = [SmokeNative]::EnumChildWindows($hwnd, $enumProc,
                [IntPtr]::Zero)
            $hostChecked = $false
            foreach ($child in $script:childWindows) {
                $className = New-Object System.Text.StringBuilder 64
                $null = [SmokeNative]::GetClassName($child, $className, 64)
                if ($className.ToString() -ne "Static") { continue }
                if (-not [SmokeNative]::IsWindowVisible($child)) { continue }
                $hostRect = New-Object SmokeNative+RECT
                if (-not [SmokeNative]::GetWindowRect($child,
                        [ref]$hostRect)) { continue }
                $hx = [int](($hostRect.Left + $hostRect.Right) / 2)
                $hy = [int](($hostRect.Top + $hostRect.Bottom) / 2)
                $hitLParam = [IntPtr](($hy -shl 16) -bor ($hx -band 0xFFFF))
                $hit = [SmokeNative]::SendMessage($child, 0x0084,
                    [IntPtr]::Zero, $hitLParam) # WM_NCHITTEST
                Write-Host "smoke: [hittest] DComp host WM_NCHITTEST -> $hit (expect -1 HTTRANSPARENT)"
                if ($hit.ToInt64() -ne -1) {
                    throw "[hittest] DComp host swallows mouse clicks (WM_NCHITTEST=$hit, expect HTTRANSPARENT=-1)"
                }
                $hostChecked = $true
            }
            if (-not $hostChecked) {
                Write-Host "::warning::smoke: [hittest] no visible Static DComp host found, hit-test check skipped"
            }
        }
        # Open the settings panel (gear button, bottom-left) so panel
        # details such as the check-update icon are in the screenshot.
        # Gear center in client coords mirrors the app layout: pad 12 +
        # half of the 42-wide button, bottom bar 84 tall, all scaled by
        # dpiScale * uiScale (uiScale from the 1440x860 design baseline).
        if ($proc.MainWindowHandle -ne 0) {
            $hwnd = $proc.MainWindowHandle
            $client = New-Object SmokeNative+RECT
            if ([SmokeNative]::GetClientRect($hwnd, [ref]$client)) {
                $cw = $client.Right - $client.Left
                $ch = $client.Bottom - $client.Top
                $dpi = [SmokeNative]::GetDpiForWindow($hwnd)
                if ($dpi -le 0) { $dpi = 96 }
                $dpiScale = $dpi / 96.0
                $raw = [Math]::Min(($cw / $dpiScale) / 1440.0,
                                   ($ch / $dpiScale) / 860.0)
                $uiScale = [Math]::Round(
                    [Math]::Max(0.9, [Math]::Min(1.5, $raw)) * 50) / 50
                $dipScale = $dpiScale * $uiScale
                $gx = [int](33 * $dipScale)
                $gy = [int]($ch - 42 * $dipScale)
                $lParam = [IntPtr](($gy -shl 16) -bor $gx)
                Write-Host "smoke: [settings] clicking gear at ($gx,$gy) client ${cw}x${ch} dpiScale=$dpiScale uiScale=$uiScale"
                $null = [SmokeNative]::SendMessage($hwnd, 0x0201,
                    [IntPtr]1, $lParam) # WM_LBUTTONDOWN, MK_LBUTTON
                $null = [SmokeNative]::SendMessage($hwnd, 0x0202,
                    [IntPtr]0, $lParam) # WM_LBUTTONUP
                Start-Sleep -Milliseconds 1500
            } else {
                Write-Host "::warning::smoke: [settings] GetClientRect failed, screenshot may show classic instead of the panel"
            }
        } else {
            Write-Host "::warning::smoke: [settings] no main window handle, screenshot may miss the panel"
        }
        Report-Memory $proc "settings-open"
        Capture-Screen $tmpSettings "settings"
        # Close the panel again (click outside it, bottom-left corner)
        # and sample: overlay swap chain should be released + trimmed,
        # so memory should fall back near classic-maximized.
        if ($proc.MainWindowHandle -ne 0) {
            $hwnd = $proc.MainWindowHandle
            $client = New-Object SmokeNative+RECT
            if ([SmokeNative]::GetClientRect($hwnd, [ref]$client)) {
                $cw = $client.Right - $client.Left
                $ch = $client.Bottom - $client.Top
                $lParam = [IntPtr]((($ch - 10) -shl 16) -bor 10)
                $null = [SmokeNative]::SendMessage($hwnd, 0x0201,
                    [IntPtr]1, $lParam) # WM_LBUTTONDOWN
                $null = [SmokeNative]::SendMessage($hwnd, 0x0202,
                    [IntPtr]0, $lParam) # WM_LBUTTONUP
                Start-Sleep -Milliseconds 1500
            }
        }
        Report-Memory $proc "settings-closed"
        # Open the online search panel (button right of the gear,
        # center +54dip) so its layout is in the screenshot too;
        # regression guard for panel flicker/layout changes.
        if ($proc.MainWindowHandle -ne 0 -and $dipScale) {
            $hwnd = $proc.MainWindowHandle
            $client = New-Object SmokeNative+RECT
            if ([SmokeNative]::GetClientRect($hwnd, [ref]$client)) {
                $ch = $client.Bottom - $client.Top
                $ox = [int](87 * $dipScale)
                $oy = [int]($ch - 42 * $dipScale)
                $lParam = [IntPtr](($oy -shl 16) -bor $ox)
                Write-Host "smoke: [online] clicking online-search at ($ox,$oy)"
                $null = [SmokeNative]::SendMessage($hwnd, 0x0201,
                    [IntPtr]1, $lParam) # WM_LBUTTONDOWN, MK_LBUTTON
                $null = [SmokeNative]::SendMessage($hwnd, 0x0202,
                    [IntPtr]0, $lParam) # WM_LBUTTONUP
                Start-Sleep -Milliseconds 2000
            }
        }
        Capture-Screen $tmpOnline "online"
    } finally {
        Close-JTPlayer $proc "classic"
    }

    # ---- Stage 2: cat-face mode, centered, NOT maximized ----
    Set-UiMode "cat"
    $proc = Start-JTPlayer "cat"
    try {
        if ($proc.MainWindowHandle -ne 0) {
            $hwnd = $proc.MainWindowHandle
            $null = [SmokeNative]::ShowWindow($hwnd, 9) # SW_RESTORE (never maximize: cat falls back to classic)
            $null = [SmokeNative]::SetForegroundWindow($hwnd)
            Start-Sleep -Milliseconds 800
            $rect = New-Object SmokeNative+RECT
            if ([SmokeNative]::GetWindowRect($hwnd, [ref]$rect)) {
                $winW = $rect.Right - $rect.Left
                $winH = $rect.Bottom - $rect.Top
                $area = [System.Windows.Forms.Screen]::PrimaryScreen.WorkingArea
                $x = $area.X + [Math]::Max(0, [int](($area.Width - $winW) / 2))
                $y = $area.Y + [Math]::Max(0, [int](($area.Height - $winH) / 2))
                # SWP_NOSIZE | SWP_NOZORDER = 0x0001 | 0x0004
                $null = [SmokeNative]::SetWindowPos($hwnd, [IntPtr]::Zero, $x, $y, 0, 0, 0x0005)
                Write-Host "smoke: [cat] window ${winW}x${winH} centered at ($x,$y), maximized=$([SmokeNative]::IsZoomed($hwnd))"
            } else {
                Write-Host "::warning::smoke: [cat] GetWindowRect failed, skipping centering"
            }
            Start-Sleep -Milliseconds 1500
            $proc.Refresh()
            if ($proc.HasExited) {
                throw "[cat] JTPlayer exited before screenshot, exit code $($proc.ExitCode)"
            }
        } else {
            Write-Host "::warning::smoke: [cat] still no main window handle, screenshot may miss the window"
        }
        Report-Memory $proc "cat"
        Capture-Screen $tmpCat "cat"
    } finally {
        Close-JTPlayer $proc "cat"
    }

    # ---- Stage 3: playback memory (generated WAV passed on command line) ----
    # No sound card on the runner: BASS_Init may fail and nothing audible
    # plays, but the file-open/decode path still runs. Sample is labeled
    # accordingly; treat as open-file memory, not true playback.
    Set-UiMode "classic"
    $wavPath = Join-Path ([System.IO.Path]::GetTempPath()) "jt-smoke-tone.wav"
    New-TestWav $wavPath
    $proc = Start-JTPlayer "playback" $wavPath
    try {
        Start-Sleep -Seconds 3
        Report-Memory $proc "playback-wav"
    } finally {
        Close-JTPlayer $proc "playback"
        Remove-Item $wavPath -Force -ErrorAction SilentlyContinue
    }

    # ---- Stage 4: content memory (playlist / cover / lyrics) ----
    # Differential samples, same default window, private bytes is the
    # meaningful column: empty list vs 1000 vs 10000 tracks, then one
    # WAV alone, + folder cover (2000x2000), + 200-line .lrc.
    Set-ContentState
    foreach ($count in @(0, 1000, 10000)) {
        Set-Playlist $count
        $proc = Start-JTPlayer "content-playlist-$count"
        try {
            Start-Sleep -Seconds 2
            Report-Memory $proc "content-playlist-$count"
            if ($count -eq 10000 -and $proc.MainWindowHandle -ne 0) {
                # Scroll the list to fill the text-layout cache (cap 256).
                $hwnd = $proc.MainWindowHandle
                $rect = New-Object SmokeNative+RECT
                if ([SmokeNative]::GetWindowRect($hwnd, [ref]$rect)) {
                    $sx = $rect.Left + 220
                    $sy = $rect.Top + 320
                    $lParam = [IntPtr](($sy -shl 16) -bor $sx)
                    $wParam = [IntPtr]((-120 -shl 16) -band 0xFFFFFFFF)
                    for ($i = 0; $i -lt 60; $i++) {
                        $null = [SmokeNative]::SendMessage($hwnd, 0x020A,
                            $wParam, $lParam) # WM_MOUSEWHEEL
                        Start-Sleep -Milliseconds 60
                    }
                    Start-Sleep -Seconds 1
                    Report-Memory $proc "content-playlist-10000-scrolled"
                }
            }
        } finally {
            Close-JTPlayer $proc "content-playlist-$count"
        }
    }

    $contentDir = Join-Path ([System.IO.Path]::GetTempPath()) "jt-content"
    New-Item -ItemType Directory -Force $contentDir | Out-Null
    $contentWav = Join-Path $contentDir "tone.wav"
    $contentCover = Join-Path $contentDir "tone.png"
    $contentLrc = Join-Path $contentDir "tone.lrc"
    New-TestWav $contentWav
    Remove-Item $contentCover, $contentLrc -Force -ErrorAction SilentlyContinue
    foreach ($stage in @("wav", "cover", "lyrics")) {
        if ($stage -eq "cover") { New-TestCover $contentCover }
        if ($stage -eq "lyrics") { New-TestLyrics $contentLrc 200 }
        Set-ContentState
        Set-Playlist 0
        $proc = Start-JTPlayer "content-$stage" $contentWav
        try {
            Start-Sleep -Seconds 3
            Report-Memory $proc "content-$stage"
        } finally {
            Close-JTPlayer $proc "content-$stage"
        }
    }
    Remove-Item $contentDir -Recurse -Force -ErrorAction SilentlyContinue


    # ---- Stage 5: video in lyrics stage (generated AVI) ----
    Set-ContentState
    Set-Playlist 0
    $aviPath = Join-Path ([System.IO.Path]::GetTempPath()) "jt-smoke-video.avi"
    New-TestAvi $aviPath
    $proc = Start-JTPlayer "video" $aviPath
    try {
        Start-Sleep -Seconds 2
        if ($proc.MainWindowHandle -ne 0) {
            $null = [SmokeNative]::SetForegroundWindow($proc.MainWindowHandle)
            Start-Sleep -Milliseconds 800
        }
        Report-Memory $proc "video-avi"
        Capture-Screen $tmpVideo "video"
    } finally {
        Close-JTPlayer $proc "video"
        Remove-Item $aviPath -Force -ErrorAction SilentlyContinue
    }


    # ---- Stage 6: other video formats (mp4/mkv/webm/...) ----
    # Small generated samples in tools/testdata/video (testsrc2 + sine).
    # Each format is launched, screenshot, and stitched as a labeled
    # thumbnail grid under the AVI stage; visual check confirms the
    # picture actually renders in the lyrics stage per container/codec.
    $videoFormatShots = @()
    $testDataDir = Join-Path (Get-Location) "tools\testdata\video"
    foreach ($ext in @("mp4","mkv","webm","mov","m4v","flv","ts","wmv","mpg")) {
        $sample = Join-Path $testDataDir "test.$ext"
        if (-not (Test-Path $sample)) {
            Write-Host "::warning::smoke: [video-$ext] sample missing: $sample"
            continue
        }
        Set-ContentState
        Set-Playlist 0
        $proc = Start-JTPlayer "video-$ext" $sample
        try {
            Start-Sleep -Seconds 2
            if ($proc.MainWindowHandle -ne 0) {
                $null = [SmokeNative]::SetForegroundWindow($proc.MainWindowHandle)
                Start-Sleep -Milliseconds 800
            }
            Report-Memory $proc "video-$ext"
            $shot = Join-Path ([System.IO.Path]::GetTempPath()) "jt-smoke-video-$ext.png"
            Capture-Screen $shot "video-$ext"
            $videoFormatShots += @{ Ext = $ext; Path = $shot }
        } finally {
            Close-JTPlayer $proc "video-$ext"
        }
    }

    # ---- Stitch: classic, settings, cat into the single smoke.png ----
    $imgClassic = [System.Drawing.Image]::FromFile($tmpClassic)
    try {
      $imgSettings = [System.Drawing.Image]::FromFile($tmpSettings)
      try {
        $imgOnline = [System.Drawing.Image]::FromFile($tmpOnline)
        try {
        $imgCat = [System.Drawing.Image]::FromFile($tmpCat)
        try {
            $imgVideo = [System.Drawing.Image]::FromFile($tmpVideo)
            $width = [Math]::Max($imgClassic.Width,
                        [Math]::Max($imgSettings.Width,
                        [Math]::Max($imgOnline.Width,
                        [Math]::Max($imgCat.Width, $imgVideo.Width))))
            $thumbW = [int]($width / 3)
            $thumbH = [int]($thumbW * $imgVideo.Height / $imgVideo.Width)
            $gridRows = [Math]::Ceiling($videoFormatShots.Count / 3.0)
            $gridH = $thumbH * $gridRows
            $height = $imgClassic.Height + $imgSettings.Height +
                $imgOnline.Height + $imgCat.Height + $imgVideo.Height + $gridH
            $combined = New-Object System.Drawing.Bitmap($width, $height)
            try {
                $gfx = [System.Drawing.Graphics]::FromImage($combined)
                try {
                    $gfx.Clear([System.Drawing.Color]::Black)
                    $gfx.DrawImage($imgClassic, 0, 0, $imgClassic.Width, $imgClassic.Height)
                    $gfx.DrawImage($imgSettings, 0, $imgClassic.Height, $imgSettings.Width, $imgSettings.Height)
                    $gfx.DrawImage($imgOnline, 0, $imgClassic.Height + $imgSettings.Height, $imgOnline.Width, $imgOnline.Height)
                    $gfx.DrawImage($imgCat, 0, $imgClassic.Height + $imgSettings.Height + $imgOnline.Height, $imgCat.Width, $imgCat.Height)
                    $gfx.DrawImage($imgVideo, 0, $imgClassic.Height + $imgSettings.Height + $imgOnline.Height + $imgCat.Height, $imgVideo.Width, $imgVideo.Height)
                    $gridY = $imgClassic.Height + $imgSettings.Height + $imgOnline.Height + $imgCat.Height + $imgVideo.Height
                    $font = New-Object System.Drawing.Font("Arial", 36, [System.Drawing.FontStyle]::Bold)
                    try {
                        for ($i = 0; $i -lt $videoFormatShots.Count; $i++) {
                            $img = [System.Drawing.Image]::FromFile($videoFormatShots[$i].Path)
                            try {
                                $tx = ($i % 3) * $thumbW
                                $ty = $gridY + [Math]::Floor($i / 3) * $thumbH
                                $gfx.DrawImage($img, $tx, $ty, $thumbW, $thumbH)
                                $gfx.FillRectangle([System.Drawing.Brushes]::Black, $tx, $ty, 220, 64)
                                $gfx.DrawString($videoFormatShots[$i].Ext, $font,
                                    [System.Drawing.Brushes]::Yellow, $tx + 12, $ty + 8)
                            } finally { $img.Dispose() }
                        }
                    } finally { $font.Dispose() }
                } finally {
                    $gfx.Dispose()
                }
                $combined.Save($outFull, [System.Drawing.Imaging.ImageFormat]::Png)
            } finally {
                $combined.Dispose()
            }
            Write-Host "smoke: combined ${width}x${height} (classic $($imgClassic.Width)x$($imgClassic.Height) + settings $($imgSettings.Width)x$($imgSettings.Height) + cat $($imgCat.Width)x$($imgCat.Height))"
        } finally {
            $imgCat.Dispose()
        }
        } finally {
            $imgOnline.Dispose()
        }
      } finally {
        $imgSettings.Dispose()
      }
    } finally {
        $imgClassic.Dispose()
    }
    $size = (Get-Item $outFull).Length
    Write-Host "smoke: screenshot saved $outFull ($size bytes)"
} catch {
    Write-Host "::error::smoke: $_"
    exit 1
} finally {
    Remove-Item $tmpClassic, $tmpSettings, $tmpOnline, $tmpCat, $tmpVideo -Force -ErrorAction SilentlyContinue
}
Write-Host "smoke: OK"
exit 0
