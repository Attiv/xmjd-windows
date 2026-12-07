param([Parameter(Mandatory = $true)][string] $WorkRoot)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
Add-Type -AssemblyName System.Web.Extensions
$tool = Join-Path (Split-Path -Parent $PSScriptRoot) 'scripts/fetch-scheme.ps1'
$powershell = Join-Path $PSHOME 'powershell.exe'
$job = Join-Path ([IO.Path]::GetFullPath($WorkRoot)) ('scheme-source-tests-' + [guid]::NewGuid().ToString('N'))
[void][IO.Directory]::CreateDirectory($job)

function New-Archive([string] $Name, [string[]] $Entries) {
    $file = Join-Path $job "$Name.zip"
    $zip = [IO.Compression.ZipFile]::Open($file, [IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($entryName in $Entries) {
            $entry = $zip.CreateEntry($entryName)
            $out = [IO.StreamWriter]::new($entry.Open())
            try { $out.Write($Name) } finally { $out.Dispose() }
        }
    } finally { $zip.Dispose() }
    return $file
}

function Test-Archive([string] $Case, [string] $Archive, [string] $Hash = '', [bool] $Valid = $true) {
    $dir = Join-Path $job $Case
    [void][IO.Directory]::CreateDirectory($dir)
    if ($Hash) { [IO.File]::WriteAllText((Join-Path $dir 'current.sha256'), $Hash) }
    & $powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $tool -JobDirectory $dir -LocalArchive $Archive
    if (($LASTEXITCODE -eq 0) -ne $Valid) {
        $detail = Get-Content -LiteralPath (Join-Path $dir 'error.txt') -ErrorAction SilentlyContinue
        throw "Unexpected validation for $Case : $detail"
    }
    return $dir
}

try {
    $paths = @('repo/default.yaml', 'repo/example.schema.yaml')
    $first = New-Archive 'first' $paths
    $second = New-Archive 'second' $paths
    $initial = Test-Archive 'initial' $first
    if (-not (Test-Path -LiteralPath (Join-Path $initial 'payload/default.yaml') -PathType Leaf)) { throw 'Wrapper root was not selected.' }
    $hash = [IO.File]::ReadAllText((Join-Path $initial 'result.sha256'))
    $same = Test-Archive 'same' $first $hash
    if (Test-Path -LiteralPath (Join-Path $same 'payload')) { throw 'Unchanged version was extracted.' }
    $changed = Test-Archive 'changed' $second $hash
    if (-not (Test-Path -LiteralPath (Join-Path $changed 'payload/default.yaml')) -or
        [IO.File]::ReadAllText((Join-Path $changed 'result.sha256')) -eq $hash) { throw 'New version did not get staged.' }
    [void](Test-Archive 'traversal' (New-Archive 'bad-path' ($paths + '../escape.yaml')) '' $false)
    [void](Test-Archive 'duplicate' (New-Archive 'duplicate-path' ($paths + 'Repo/DEFAULT.yaml')) '' $false)
    [void](Test-Archive 'executable' (New-Archive 'bad-exe' ($paths + 'repo/setup.exe')) '' $false)
    'PASS: source root, unchanged/changed versions and unsafe archive rejection.'

    $prefix = '/xmjd6/xmjd6/-/releases/download/package-latest/'
    $assets = @(
        @{name='xmjd6.zip'; path=$prefix+'xmjd6.zip'},
        @{name='feiding-xmjd6.zip'; path=$prefix+'feiding-xmjd6.zip'},
        @{name='yong-xmjd6.zip'; path=$prefix+'yong-xmjd6.zip'},
        @{name='dazhu.txt'; path=$prefix+'dazhu.txt'},
        @{name='xmjd6.zip'; path=$prefix+'xmjd6.zip'},
        @{name='other.zip'; path='https://example.test/other.zip'},
        @{name='part/name.zip'; path=$prefix+'part/name.zip'}
    )
    $repo = @{releases=@{list=@{data=@{releases=@(@{assets=$assets})}}}}
    $state = @{props=@{pageProps=@{initialState=@{slug=@{repo=$repo}}}}}
    $fixture = Join-Path $job 'release.html'
    $json = [Web.Script.Serialization.JavaScriptSerializer]::new().Serialize($state)
    [IO.File]::WriteAllText($fixture, ('<script id="__NEXT_DATA__" type="application/json">' + $json + '</script>'))
    $catalog = Join-Path $job 'cnblist'
    [void][IO.Directory]::CreateDirectory($catalog)
    & $powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $tool -JobDirectory $catalog -ListCnbAssets -LocalCatalog $fixture
    if ($LASTEXITCODE -ne 0) { throw "Cannot read CNB fixture: $(Get-Content -LiteralPath (Join-Path $catalog 'error.txt'))" }
    $files = @(Get-Content -LiteralPath (Join-Path $catalog 'cnb-assets.txt'))
    $expected = @('xmjd6.zip', 'feiding-xmjd6.zip', 'yong-xmjd6.zip') | ForEach-Object { "$_`thttps://cnb.cool$prefix$_" }
    if ($files.Count -ne 3 -or (Compare-Object $expected $files)) { throw 'CNB catalog omitted a ZIP or included an unrelated link.' }
    'PASS: multiple CNB ZIP names and URLs; duplicate, non-ZIP and foreign paths excluded.'
} finally {
    # Delete only the uniquely created CTest directory, not its parent.
    if ([IO.Path]::GetDirectoryName($job) -eq [IO.Path]::GetFullPath($WorkRoot).TrimEnd([char[]]@('/', '\'))) {
        Remove-Item -LiteralPath $job -Force -Recurse
    }
}
