# Run with powershell.exe -STA from an interactive Windows desktop.
# Opens only disposable fixtures; does not record audio or use the clipboard.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string] $TestExe,
    [ValidateSet('native', 'rich', 'rich-multiline', 'accessible', 'selected', 'password')]
    [string[]] $Cases = @('native', 'rich', 'rich-multiline', 'accessible', 'selected', 'password'),
    [string] $Notepad4Exe,
    [switch] $TestEmptyClipboardPaste
)
$ErrorActionPreference = 'Stop'
$exe = (Resolve-Path -LiteralPath $TestExe).Path
Add-Type -AssemblyName System.Windows.Forms, PresentationFramework
Add-Type @'
using System;
using System.Text;
using System.Runtime.InteropServices;
public static class VoiceFixtureNative {
  [StructLayout(LayoutKind.Sequential)]
  private struct GuiThreadInfo {
    public uint size, flags;
    public IntPtr active, focus, capture, menu, moveSize, caret;
    public int left, top, right, bottom;
  }
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr LoadLibrary(string name);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr CreateWindowEx(
    uint ex, string kind, string text, uint style, int x, int y, int w, int h,
    IntPtr parent, IntPtr menu, IntPtr module, IntPtr data);
  [DllImport("user32.dll")] public static extern IntPtr SetFocus(IntPtr hwnd);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll")] private static extern uint GetWindowThreadProcessId(IntPtr hwnd, IntPtr pid);
  [DllImport("user32.dll")] private static extern bool GetGUIThreadInfo(uint thread, ref GuiThreadInfo info);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] private static extern int GetClassName(IntPtr hwnd, StringBuilder text, int size);
  [DllImport("user32.dll")] public static extern IntPtr SendMessage(IntPtr hwnd, int msg, IntPtr w, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowText(IntPtr hwnd, StringBuilder text, int size);
  public static bool HasScintillaFocus(IntPtr window) {
    if (window == IntPtr.Zero || GetForegroundWindow() != window) return false;
    var info = new GuiThreadInfo { size = (uint)Marshal.SizeOf(typeof(GuiThreadInfo)) };
    var name = new StringBuilder(24);
    return GetGUIThreadInfo(GetWindowThreadProcessId(window, IntPtr.Zero), ref info) &&
      GetClassName(info.focus, name, name.Capacity) > 0 && name.ToString() == "Scintilla";
  }
}
'@

function Test-Fixture([string] $Case) {
    $edited = -join @([char]0x6d4b, [char]0x8bd5)
    $native = $Case -in @('native', 'rich', 'rich-multiline')
    $multiline = $Case -eq 'rich-multiline'
    $expected = if ($Case -eq 'password') { '' }
        elseif ($Case -eq 'accessible') { $edited }
        elseif ($multiline) { 'AB' + [char]10 + $edited[0] + [char]10 + $edited[1] + 'D' }
        else { 'A' + $edited + 'C' }
    $fixture = $child = $null
    try {
        if ($native) {
            $fixture = New-Object Windows.Forms.Form
            $fixture.Text = "XMJD voice test fixture ($Case)"
            $fixture.Show()
            $kind = 'Edit'
            if ($Case -ne 'native') {
                if ([VoiceFixtureNative]::LoadLibrary('Msftedit.dll') -eq [IntPtr]::Zero) { throw 'RichEdit unavailable.' }
                $kind = 'RichEdit50W'
            }
            $before = if ($multiline) { 'AB' + [char]13 + [char]10 + 'CD' } else { 'ABC' }
            $first = if ($multiline) { 3 } else { 1 }
            $field = [VoiceFixtureNative]::CreateWindowEx(0, $kind, $before, 0x50010004, 16, 16, 220, 60,
                $fixture.Handle, [IntPtr]::Zero, [IntPtr]::Zero, [IntPtr]::Zero)
            if ($field -eq [IntPtr]::Zero) { throw 'Cannot create native edit fixture.' }
            $fixture.Activate()
            [void][VoiceFixtureNative]::SetFocus($field)
            [void][VoiceFixtureNative]::SendMessage($field, 0xb1, [IntPtr]$first, [IntPtr]($first + 1))
            $fixtureHwnd = $fixture.Handle
        } else {
            $fixture = New-Object Windows.Window
            $fixture.Width = 360
            $fixture.Height = 160
            $fixture.Title = "XMJD voice test fixture ($Case)"
            $field = if ($Case -eq 'password') { New-Object Windows.Controls.PasswordBox } else { New-Object Windows.Controls.TextBox }
            $fixture.Content = $field
            $fixture.Show()
            [void]$fixture.Activate()
            [void]$field.Focus()
            if ($Case -eq 'selected') {
                $field.Text = 'ABC'
                $field.Select(1, 1)
            }
            $fixtureHwnd = [Windows.Interop.WindowInteropHelper]::new($fixture).Handle
        }

        $activation = [DateTime]::UtcNow.AddSeconds(2)
        do {
            [Windows.Forms.Application]::DoEvents()
            if (-not $native -and $fixture.IsActive -and -not $field.IsKeyboardFocused) {
                [void]$field.Focus()
            }
            Start-Sleep -Milliseconds 25
            $hasFocus = [VoiceFixtureNative]::GetForegroundWindow() -eq $fixtureHwnd -and
                ($native -or $field.IsKeyboardFocused)
        } until ($hasFocus -or [DateTime]::UtcNow -ge $activation)
        if (-not $hasFocus) { throw "Could not focus the $Case fixture on this desktop." }

        $start = New-Object Diagnostics.ProcessStartInfo($exe, "--desktop-target-fixture $PID $Case")
        $start.UseShellExecute = $false
        $start.CreateNoWindow = $true
        $start.RedirectStandardError = $true
        $child = [Diagnostics.Process]::Start($start)
        $deadline = [DateTime]::UtcNow.AddSeconds(8)
        while (-not $child.HasExited -and [DateTime]::UtcNow -lt $deadline) {
            [Windows.Forms.Application]::DoEvents()
            Start-Sleep -Milliseconds 15
        }
        if (-not $child.HasExited) { throw 'Desktop voice fixture timed out.' }
        if ($child.ExitCode -ne 0) { throw "Desktop voice fixture failed ($Case): $($child.StandardError.ReadToEnd())" }
        if ($native) {
            $buffer = New-Object Text.StringBuilder 64
            [void][VoiceFixtureNative]::GetWindowText($field, $buffer, $buffer.Capacity)
            $actual = $buffer.ToString()
            if ($multiline) { $actual = $actual -replace '\r\n|\r', ([string][char]10) }
        } elseif ($Case -eq 'password') { $actual = $field.Password }
        else { $actual = $field.Text }
        if ($actual -cne $expected) { throw "Unexpected result in $Case fixture." }
        Write-Output "PASS $Case"
    } finally {
        if ($child) {
            if (-not $child.HasExited) { $child.Kill() }
            $child.Dispose()
        }
        if ($fixture) { $fixture.Close() }
    }
}

foreach ($Case in $Cases) { Test-Fixture $Case }

if ($Notepad4Exe) {
    $notepad4 = (Resolve-Path -LiteralPath $Notepad4Exe).Path
    $ini = Join-Path (Split-Path -Parent $exe) ('notepad4-voice-' + [Guid]::NewGuid().ToString('N') + '.ini')
    [IO.File]::WriteAllText($ini, '[Settings]' + [Environment]::NewLine, [Text.UTF8Encoding]::new($false))
    $editor = [Diagnostics.Process]::Start($notepad4, ('/n /f "' + $ini + '"'))
    try {
        $deadline = [DateTime]::UtcNow.AddSeconds(5)
        do {
            Start-Sleep -Milliseconds 100
            $editor.Refresh()
            $active = -not $editor.HasExited -and [VoiceFixtureNative]::HasScintillaFocus($editor.MainWindowHandle)
        } until ($active -or $editor.HasExited -or [DateTime]::UtcNow -ge $deadline)
        if (-not $active) { throw 'The isolated Notepad4 document did not receive focus.' }
        Start-Sleep -Milliseconds 300
        $mode = if ($TestEmptyClipboardPaste) { 'notepad4-paste' } else { 'notepad4' }
        $start = New-Object Diagnostics.ProcessStartInfo($exe, "--desktop-target-fixture $($editor.Id) $mode")
        $start.UseShellExecute = $false
        $start.CreateNoWindow = $true
        $probe = [Diagnostics.Process]::Start($start)
        try {
            if (-not $probe.WaitForExit(8000)) { $probe.Kill(); throw "Notepad4 test timed out: $mode." }
            if ($probe.ExitCode -ne 0) { throw "Notepad4 test failed: $mode." }
        } finally { $probe.Dispose() }
        Write-Output "PASS $mode"
    } finally {
        if (-not $editor.HasExited) {
            [void]$editor.CloseMainWindow()
            if (-not $editor.WaitForExit(1800) -and $TestEmptyClipboardPaste) { $editor.Kill() }
        }
        $editor.Dispose()
    }
}
