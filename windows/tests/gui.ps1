# Drives the real window on real Windows with real Chrome:
# Gaming mode, crash, start again, back to normal. Screenshots go to $Out.
param([string]$Exe, [string]$Out)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force $Out | Out-Null
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type @'
using System; using System.Runtime.InteropServices;
public static class W {
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr FindWindow(string c, string t);
  [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
}
'@
$script:failed = 0
function Check($ok, $what) { if ($ok) { "ok    $what" } else { $script:failed++; "FAIL  $what" } }
function WaitFor([scriptblock]$cond, $seconds = 15) {
    $end = (Get-Date).AddSeconds($seconds)
    while ((Get-Date) -lt $end) { if (& $cond) { return $true }; Start-Sleep -Milliseconds 250 }
    return $false
}
function Shot($name) {
    try {
        $b = [System.Windows.Forms.SystemInformation]::VirtualScreen
        $bmp = New-Object System.Drawing.Bitmap $b.Width, $b.Height
        [System.Drawing.Graphics]::FromImage($bmp).CopyFromScreen($b.Location, [System.Drawing.Point]::Empty, $b.Size)
        $bmp.Save("$Out\$name.png")
    } catch { "note  no screenshot ${name}: $_" }
}
function Plan { ((powercfg /getactivescheme) -join ' ') -replace '.*GUID: (\S+).*', '$1' }
function Hwnd { [W]::FindWindow('ObsidianCitadelWindow', [NullString]::Value) }
function Press($id) { [void][W]::PostMessage((Hwnd), 0x111, [IntPtr]$id, [IntPtr]::Zero) }
function Chromes { @(Get-Process chrome -ErrorAction SilentlyContinue).Count }

$dir = "$env:APPDATA\ObsidianCitadel"
$state = "$dir\gaming-state.ini"
New-Item -ItemType Directory -Force $dir | Out-Null
"power_plan=1`nreopen=1`napp=chrome.exe`tGoogle Chrome`nservice=Spooler`n" | Set-Content -NoNewline -Encoding ascii "$dir\config.ini"
$chrome = @("$env:ProgramFiles\Google\Chrome\Application\chrome.exe", "${env:ProgramFiles(x86)}\Google\Chrome\Application\chrome.exe") | Where-Object { Test-Path $_ } | Select-Object -First 1
Start-Service Spooler -ErrorAction SilentlyContinue
$spooler = (Get-Service Spooler -ErrorAction SilentlyContinue).Status -eq 'Running'
Start-Process $chrome '--no-first-run', '--no-default-browser-check', 'about:blank'
Check (WaitFor { (Get-Process chrome -ErrorAction SilentlyContinue | Where-Object MainWindowHandle) }) 'Chrome is open'
powercfg /setactive SCHEME_BALANCED
$before = Plan

$p = Start-Process $Exe -PassThru
Check (WaitFor { (Hwnd) -ne [IntPtr]::Zero -and [W]::IsWindowVisible((Hwnd)) }) 'window opens'
[void][W]::SetForegroundWindow((Hwnd))
$p.Refresh(); $cpu = $p.TotalProcessorTime.TotalMilliseconds
Start-Sleep 8
$p.Refresh()
"info  visible: {0:N1} ms CPU per second, {1:N1} MB private memory" -f (($p.TotalProcessorTime.TotalMilliseconds - $cpu) / 8), ($p.PrivateMemorySize64 / 1MB)
Shot '1-normal'

Press 100
Check (WaitFor { (Test-Path $state) -and (Chromes) -eq 0 -and (Select-String -Quiet 'closed=chrome' $state) } 25) 'Gaming mode closes Chrome'
Start-Sleep 3
Check ((Plan) -eq '8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c') 'High performance power plan is on'
if ($spooler) { Check ((Get-Service Spooler).Status -eq 'Stopped') 'print spooler is paused' }
Shot '2-gaming'

[void][W]::PostMessage((Hwnd), 0x10, [IntPtr]::Zero, [IntPtr]::Zero)
Check (WaitFor { -not [W]::IsWindowVisible((Hwnd)) }) 'closing the window while gaming hides it'
Start-Sleep 2
$p.Refresh(); $cpu = $p.TotalProcessorTime.TotalMilliseconds
Start-Sleep 9
$p.Refresh()
Check (-not $p.HasExited) 'it keeps running in the tray'
"info  in the tray while gaming: {0:N1} ms CPU per second, {1:N1} MB private memory" -f (($p.TotalProcessorTime.TotalMilliseconds - $cpu) / 9), ($p.PrivateMemorySize64 / 1MB)

Stop-Process -Id $p.Id -Force
Start-Sleep 1
$p = Start-Process $Exe -PassThru
Check (WaitFor { (Hwnd) -ne [IntPtr]::Zero -and [W]::IsWindowVisible((Hwnd)) }) 'starts again after being killed'
Start-Sleep 2
Shot '3-after-crash'
Press 100
Check (WaitFor { -not (Test-Path $state) } 25) 'Back to normal finishes'
Check (WaitFor { (Chromes) -gt 0 }) 'Chrome is open again'
Check ((Plan) -eq $before) 'power plan is back'
if ($spooler) { Check ((Get-Service Spooler).Status -eq 'Running') 'print spooler is running again' }
Start-Sleep 2
Shot '4-back-to-normal'

$second = Start-Process $Exe -PassThru
Check ($second.WaitForExit(5000)) 'a second copy hands over to the first'
[void][W]::PostMessage((Hwnd), 0x10, [IntPtr]::Zero, [IntPtr]::Zero)
Check ($p.WaitForExit(8000)) 'closing the window in Normal mode quits'
"$script:failed failed"
exit $(if ($script:failed) { 1 } else { 0 })
