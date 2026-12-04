param(
    [Parameter(Mandatory = $true)]
    [string]$ExePath,
    [string[]]$AppArguments = @(),
    [int]$Seconds = 3,
    [string]$ScreenshotPath = "",
    [string]$WindowTitle = "nane"
)

$ErrorActionPreference = "Stop"

Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
using System.Text;

public static class NaneWin32 {
    private delegate bool EnumWindowCallback(IntPtr handle, IntPtr parameter);

    [StructLayout(LayoutKind.Sequential)]
    public struct Rect {
        public int Left;
        public int Top;
        public int Right;
        public int Bottom;
    }

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool GetWindowRect(IntPtr handle, out Rect rect);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern IntPtr FindWindow(string className, string windowName);

    [DllImport("user32.dll")]
    private static extern bool EnumWindows(
        EnumWindowCallback callback, IntPtr parameter);

    [DllImport("user32.dll")]
    private static extern uint GetWindowThreadProcessId(
        IntPtr handle, out uint processId);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern int GetWindowText(
        IntPtr handle, StringBuilder text, int maximumCount);

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool PostMessage(
        IntPtr handle, uint message, IntPtr wParam, IntPtr lParam);

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool ShowWindow(IntPtr handle, int command);

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool SetForegroundWindow(IntPtr handle);

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool SetWindowPos(
        IntPtr handle,
        IntPtr insertAfter,
        int x,
        int y,
        int width,
        int height,
        uint flags);

    public static IntPtr FindProcessWindow(int processId, string titlePart) {
        IntPtr result = IntPtr.Zero;
        EnumWindows(delegate(IntPtr handle, IntPtr parameter) {
            uint owner;
            GetWindowThreadProcessId(handle, out owner);
            if (owner != (uint)processId) {
                return true;
            }
            StringBuilder title = new StringBuilder(512);
            GetWindowText(handle, title, title.Capacity);
            if (title.ToString().Contains(titlePart)) {
                result = handle;
                return false;
            }
            return true;
        }, IntPtr.Zero);
        return result;
    }
}
"@

$startParameters = @{
    FilePath = $ExePath
    PassThru = $true
}
if ($AppArguments.Count -gt 0) {
    $startParameters.ArgumentList = $AppArguments
}
$process = Start-Process @startParameters

$windowHandle = [IntPtr]::Zero
$windowDeadline = [DateTime]::UtcNow.AddSeconds(10)
while (-not $process.HasExited -and
       $windowHandle -eq [IntPtr]::Zero -and
       [DateTime]::UtcNow -lt $windowDeadline) {
    Start-Sleep -Milliseconds 100
    $process.Refresh()
    $windowHandle = [NaneWin32]::FindProcessWindow(
        $process.Id, $WindowTitle)
}
if ($windowHandle -eq [IntPtr]::Zero -and -not $process.HasExited) {
    $process.Refresh()
    $windowHandle = $process.MainWindowHandle
}

if ($windowHandle -ne [IntPtr]::Zero) {
    [void][NaneWin32]::ShowWindow($windowHandle, 9)
    [void][NaneWin32]::SetWindowPos(
        $windowHandle,
        [IntPtr]::Zero,
        40,
        40,
        0,
        0,
        0x0001 -bor 0x0004 -bor 0x0040)
    [void][NaneWin32]::SetForegroundWindow($windowHandle)
}

Start-Sleep -Seconds $Seconds
$alive = -not $process.HasExited

if ($alive -and $ScreenshotPath -ne "") {
    $rect = New-Object NaneWin32+Rect
    if ([NaneWin32]::GetWindowRect(
            $windowHandle, [ref]$rect)) {
        $width = [Math]::Max(1, $rect.Right - $rect.Left)
        $height = [Math]::Max(1, $rect.Bottom - $rect.Top)
        $bitmap = New-Object System.Drawing.Bitmap($width, $height)
        $graphics = [System.Drawing.Graphics]::FromImage($bitmap)
        try {
            $graphics.CopyFromScreen(
                $rect.Left,
                $rect.Top,
                0,
                0,
                $bitmap.Size,
                [System.Drawing.CopyPixelOperation]::SourceCopy)
            $bitmap.Save(
                $ScreenshotPath,
                [System.Drawing.Imaging.ImageFormat]::Png)
        }
        finally {
            $graphics.Dispose()
            $bitmap.Dispose()
        }
    }
}

if ($alive) {
    [void][NaneWin32]::PostMessage(
        $windowHandle, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
    if (-not $process.WaitForExit(5000)) {
        Stop-Process -Id $process.Id
        $process.WaitForExit()
    }
}

Write-Output "alive_after_${Seconds}s=$alive"
if (-not $alive -and $process.ExitCode -ne 0) {
    exit $process.ExitCode
}
