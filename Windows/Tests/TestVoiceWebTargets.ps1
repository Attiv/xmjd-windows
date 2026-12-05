# Interactive regression for a disposable Chromium/Electron rich editor.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)] [string] $TestExe,
    [Parameter(Mandatory = $true)] [string] $ElectronExe,
    [string] $BrowserExe
)
$ErrorActionPreference = 'Stop'
$test = (Resolve-Path -LiteralPath $TestExe).Path
$electron = (Resolve-Path -LiteralPath $ElectronExe).Path
$root = Join-Path (Split-Path -Parent $test) ('voice-web-' + [Guid]::NewGuid().ToString('N'))
[void](New-Item -ItemType Directory -Path $root)
$utf8 = [Text.UTF8Encoding]::new($false)
$entry = Join-Path $root 'main.cjs'
$html = Join-Path $root 'editor.html'
[IO.File]::WriteAllText($entry, @'
const { app, BrowserWindow } = require('electron');
const path = require('node:path');
app.setPath('userData', path.join(__dirname, 'electron-profile'));
app.whenReady().then(() => {
  const window = new BrowserWindow({ width: 500, height: 290, webPreferences: { sandbox: true, contextIsolation: true } });
  window.setMenu(null);
  window.loadFile(path.join(__dirname, 'editor.html'));
});
app.on('window-all-closed', () => app.quit());
'@, $utf8)
[IO.File]::WriteAllText($html, @'
<!doctype html><title>fixture-starting</title>
<div contenteditable="true" role="textbox" id="editor"><b>A</b><span>B</span>C</div>
<textarea aria-label="XMJD fixture alternate" id="other"></textarea>
<script>
const editor = document.getElementById('editor');
const other = document.getElementById('other');
editor.focus();
const selection = document.createRange();
const oldText = editor.children[1].firstChild;
selection.setStart(oldText, 0);
selection.setEnd(oldText, 1);
getSelection().removeAllRanges();
getSelection().addRange(selection);
document.title = 'fixture-ready';
other.addEventListener('focus', () => { document.title = 'fixture-switched'; });
function reportEdit(event) {
  const text = editor.textContent;
  if (!event && text === 'ABC') return;
  const expected = ['A\u6d4b\u8bd5 Windows \u8bed\u97f3\u{1f3a4}C', 'A\u6d4b\u8bd5C'];
  document.title = event && event.target !== editor ? 'fixture-wrong-field'
    : expected.includes(text) && editor.querySelector('b')?.textContent.startsWith('A') ? 'fixture-inserted'
    : 'fixture-edited';
}
document.addEventListener('input', reportEdit);
setInterval(() => reportEdit(), 50);
</script>
'@, $utf8)

function Test-Window([string] $Exe, [string] $Arguments, [string] $Case, [string] $Expected) {
    $p = [Diagnostics.Process]::Start($Exe, $Arguments + ' --disable-background-networking --host-resolver-rules="MAP * ~NOTFOUND"')
    try {
        $deadline = [DateTime]::UtcNow.AddSeconds(8)
        do {
            Start-Sleep -Milliseconds 100
            $p.Refresh()
        } until ($p.HasExited -or $p.MainWindowTitle -like '*fixture-ready*' -or [DateTime]::UtcNow -ge $deadline)
        if ($p.HasExited -or $p.MainWindowTitle -notlike '*fixture-ready*') { throw "No ready $Case fixture." }
        # The title is sent before the native focus / AX updates from a newly
        # launched renderer have completed. Test its settled editing state.
        Start-Sleep -Milliseconds 450
        & $test --desktop-target-fixture $p.Id $Case
        $p.Refresh()
        if ($LASTEXITCODE -ne 0) { throw "Insertion test failed ($Case): $($p.MainWindowTitle)." }
        $deadline = [DateTime]::UtcNow.AddSeconds(2)
        while (-not $p.HasExited -and $p.MainWindowTitle -notlike "*$Expected*" -and [DateTime]::UtcNow -lt $deadline) {
            Start-Sleep -Milliseconds 40
            $p.Refresh()
        }
        if ($p.MainWindowTitle -notlike "*$Expected*") { throw "Unexpected editor state for $Case ($($p.MainWindowTitle))." }
        Write-Output "PASS $Case"
    } finally {
        if (-not $p.HasExited) { [void]$p.CloseMainWindow(); [void]$p.WaitForExit(2500) }
        $p.Dispose()
    }
}

Test-Window $electron ('"{0}"' -f $entry) 'electron' 'fixture-inserted'
Test-Window $electron ('"{0}"' -f $entry) 'electron-switch' 'fixture-switched'
if ($BrowserExe) {
    $browser = (Resolve-Path -LiteralPath $BrowserExe).Path
    $uri = ([Uri]$html).AbsoluteUri
    $profile = Join-Path $root 'browser-profile'
    $arguments = '--app="{0}" --user-data-dir="{1}" --no-first-run --no-default-browser-check' -f $uri, $profile
    Test-Window $browser $arguments 'browser-paste' 'fixture-inserted'
}
