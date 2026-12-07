$ErrorActionPreference = 'Stop'
$windowsRoot = Split-Path -Parent $PSScriptRoot
$script = Get-Content -LiteralPath (Join-Path $windowsRoot 'installer/XMJD.iss') -Raw -Encoding UTF8
$setup = [regex]::Match($script, '(?ms)^\[Setup\][^\r\n]*\r?\n(.*?)(?=^\[|\z)').Groups[1].Value
$minimum = [regex]::Matches($setup, '(?m)^MinVersion[ \t]*=[ \t]*(\d+\.\d+\.\d+)[ \t]*\r?$')
if ($minimum.Count -ne 1) { throw 'Expected one minimum OS version in [Setup].' }
$minimumVersion = [version] $minimum[0].Groups[1].Value

# Check the configured threshold; this does not emulate Windows or run Setup.
$cases = [ordered]@{
    '6.1.7601'   = $false  # Windows 7 SP1
    '10.0.19044' = $false  # Windows 10 21H2
    '10.0.19045' = $true   # Windows 10 22H2
    '10.0.22000' = $true   # Windows 11
}
foreach ($entry in $cases.GetEnumerator()) {
    if (([version] $entry.Key -ge $minimumVersion) -ne $entry.Value) {
        throw "Unexpected OS policy for $($entry.Key): minimum is $minimumVersion."
    }
}
if ($setup -notmatch '(?m)^ArchitecturesAllowed[ \t]*=[ \t]*x64os[ \t]*\r?$' -or
    $setup -notmatch '(?m)^ArchitecturesInstallIn64BitMode[ \t]*=[ \t]*x64os[ \t]*\r?$' -or
    $script -match '(?i)\bGetWindowsVersionEx\b') {
    throw 'Expected native x64 Windows and a single Inno OS version gate.'
}
Write-Output "PASS: installer platform policy (minimum $minimumVersion, native x64 Windows)."
