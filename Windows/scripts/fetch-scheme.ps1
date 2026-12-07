[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string] $JobDirectory,
    [string] $LocalArchive,
    [switch] $ListCnbAssets,
    [string] $LocalCatalog
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Net.Http
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
Add-Type -AssemblyName System.Web.Extensions
$utf8 = [Text.UTF8Encoding]::new($false, $true)
$job = [IO.Path]::GetFullPath($JobDirectory)
$zipPath = Join-Path $job 'scheme.zip'
$archiveLimit = 128MB
$expandedLimit = 384MB
$cnbRelease = 'https://cnb.cool/xmjd6/xmjd6/-/releases'

function Get-HttpsUri([string] $Text) {
    $uri = $null
    if (-not [Uri]::TryCreate($Text, [UriKind]::Absolute, [ref]$uri) -or
        $uri.Scheme -ne 'https' -or $uri.UserInfo -or $uri.Fragment) {
        throw 'Use an HTTPS link without embedded credentials or a fragment.'
    }
    return $uri
}

function New-ReleaseHttpClient([int] $TimeoutSeconds) {
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    $handler = [Net.Http.HttpClientHandler]::new()
    $handler.AllowAutoRedirect = $false
    $handler.UseCookies = $false
    $http = [Net.Http.HttpClient]::new($handler)
    $http.Timeout = [TimeSpan]::FromSeconds($TimeoutSeconds)
    $http.DefaultRequestHeaders.UserAgent.ParseAdd('XMJD-Windows/1.0')
    return $http
}

function Copy-Limited([IO.Stream] $InputStream, [IO.Stream] $OutputStream, [long] $Limit) {
    $buffer = New-Object byte[] 65536
    [long] $total = 0
    while (($read = $InputStream.Read($buffer, 0, $buffer.Length)) -gt 0) {
        $total += $read
        if ($total -gt $Limit) { throw 'The download or expanded ZIP exceeds the size limit.' }
        $OutputStream.Write($buffer, 0, $read)
    }
    return $total
}

function Copy-Https([Uri] $Uri, [IO.Stream] $OutputStream, [long] $Limit) {
    for ($i = 0; $i -le 5; $i++) {
        $response = $client.GetAsync($Uri, [Net.Http.HttpCompletionOption]::ResponseHeadersRead).GetAwaiter().GetResult()
        try {
            if ([int]$response.StatusCode -in @(301, 302, 303, 307, 308) -and $response.Headers.Location) {
                $Uri = Get-HttpsUri ([Uri]::new($Uri, $response.Headers.Location).AbsoluteUri)
                continue
            }
            if (-not $response.IsSuccessStatusCode) { throw "Download failed: HTTP $([int]$response.StatusCode)." }
            if ($response.Content.Headers.ContentLength -gt $Limit) { throw 'The download exceeds the size limit.' }
            $inputStream = $response.Content.ReadAsStreamAsync().GetAwaiter().GetResult()
            try { [void](Copy-Limited $inputStream $OutputStream $Limit) } finally { $inputStream.Dispose() }
            return
        } finally { $response.Dispose() }
    }
    throw 'Too many download redirects.'
}

function Get-ArchiveLink([Uri] $Origin) {
    if ($Origin.AbsolutePath -match '\.zip$') { return $Origin }
    if ($Origin.AbsoluteUri.TrimEnd('/') -ieq $cnbRelease) {
        return Get-HttpsUri "$cnbRelease/download/package-latest/xmjd6.zip"
    }
    if ($Origin.Host -ine 'github.com' -or $Origin.Query -or
        $Origin.AbsolutePath -notmatch '^/([A-Za-z0-9_.-]+)/([A-Za-z0-9_.-]+)(?:/releases(?:/latest|/tag/([^/]+))?)?/?$') {
        throw 'Use a public GitHub repository or release, the preset CNB release page, or a direct ZIP link.'
    }
    $repo = "https://api.github.com/repos/$($Matches[1])/$($Matches[2])/releases"
    $tag = $Matches[3]
    $endpoint = if ($tag) { "$repo/tags/$tag" } else { "$repo/latest" }
    $data = [IO.MemoryStream]::new()
    try {
        Copy-Https (Get-HttpsUri $endpoint) $data 4MB
        $json = [Web.Script.Serialization.JavaScriptSerializer]::new()
        $json.MaxJsonLength = 4MB
        $release = $json.DeserializeObject($utf8.GetString($data.ToArray()))
    } finally { $data.Dispose() }
    $assets = @($release.assets | Where-Object { $_.name -like '*.zip' -and $_.browser_download_url })
    $named = @($assets | Where-Object { $_.name -ieq 'xmjd6.zip' })
    if ($named.Count -eq 1) { return Get-HttpsUri $named[0].browser_download_url }
    if ($assets.Count -eq 1) { return Get-HttpsUri $assets[0].browser_download_url }
    throw 'No unique Rime ZIP asset was found. Use the direct link to the intended release ZIP.'
}

function Read-CnbZipLinks([string] $Html) {
    $data = [regex]::Match($Html, '<script\b[^>]*\bid="__NEXT_DATA__"[^>]*>([\s\S]*?)</script>', 'IgnoreCase')
    if (-not $data.Success) { throw 'CNB release data was not found.' }
    $json = [Web.Script.Serialization.JavaScriptSerializer]::new()
    $json.MaxJsonLength = 4MB
    $state = $json.DeserializeObject($data.Groups[1].Value).props.pageProps.initialState.slug.repo
    $releases = $state.releases.list.data.releases
    if (-not $releases) { $releases = $state.index.releasesInfo.releases }
    $prefix = '/xmjd6/xmjd6/-/releases/download/package-latest/'
    $seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($release in $releases) {
        foreach ($asset in $release.assets) {
            $name = [string]$asset.name
            if ($name.Length -gt 160 -or $name -notmatch '^[^/\\\x00-\x1f:<>"|?*]+\.zip$') { continue }
            $encoded = [Uri]::EscapeDataString($name)
            if ([string]$asset.path -cne ($prefix + $name) -and [string]$asset.path -cne ($prefix + $encoded)) { continue }
            if ($seen.Add($name)) { "$name`thttps://cnb.cool$prefix$encoded" }
            if ($seen.Count -ge 40) { return }
        }
    }
    if ($seen.Count -eq 0) { throw 'No ZIP attachments were found in the current CNB release.' }
}

function Expand-SchemeZip([string] $Archive) {
    $output = Join-Path $job 'unpacked'
    $prefix = [IO.Path]::GetFullPath($output) + [IO.Path]::DirectorySeparatorChar
    [void][IO.Directory]::CreateDirectory($output)
    $names = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    # Some upstream archives omit the UTF-8 flag even though their filenames
    # are UTF-8. Do not decode these through the machine's ANSI code page.
    $zip = [IO.Compression.ZipFile]::Open($Archive, [IO.Compression.ZipArchiveMode]::Read, [Text.Encoding]::UTF8)
    try {
        if ($zip.Entries.Count -gt 10000) { throw 'The ZIP contains too many files.' }
        [long]$total = 0
        foreach ($entry in $zip.Entries) {
            $name = $entry.FullName.Replace('\', '/')
            $directory = $name.EndsWith('/')
            $clean = $name.TrimEnd('/')
            $attributes = $entry.ExternalAttributes
            $kind = ($attributes -shr 16) -band 0xf000
            if ($clean -notmatch '^.+$' -or $clean -match '(?:^/|[\x00-\x1f:<>"|?*]|//)' -or
                $kind -notin @(0, 0x4000, 0x8000) -or ($attributes -band 0x400) -or -not $names.Add($clean)) {
                throw 'The ZIP contains an unsafe or duplicate entry.'
            }
            foreach ($part in $clean.Split('/')) {
                if ($part.EndsWith('.') -or $part.EndsWith(' ') -or
                    $part -match '^(?:CON|PRN|AUX|NUL|COM[1-9\u00b9\u00b2\u00b3]|LPT[1-9\u00b9\u00b2\u00b3]|CONIN\$|CONOUT\$)(?:\.|$)') {
                    throw 'The ZIP contains an invalid Windows path.'
                }
            }
            $target = [IO.Path]::GetFullPath([IO.Path]::Combine($output, $clean))
            if (-not $target.StartsWith($prefix, [StringComparison]::OrdinalIgnoreCase)) { throw 'The ZIP entry escapes the staging directory.' }
            if ($directory) { [void][IO.Directory]::CreateDirectory($target); continue }
            $total += $entry.Length
            if ($total -gt $expandedLimit) { throw 'The expanded ZIP exceeds the size limit.' }
            if ($clean -match '(?i)\.(exe|dll|com|bat|cmd|ps1|msi|scr|sys|lnk|url)$') { throw 'A scheme ZIP must not contain Windows executables or shortcuts.' }
            if ($clean -match '(?i)(?:^|/)(?:installation\.yaml|user\.yaml|[^/]*\.userdb[^/]*)(?:/|$)') { continue }
            [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($target))
            $src = $entry.Open()
            try {
                $dst = [IO.File]::Open($target, [IO.FileMode]::CreateNew)
                try {
                    if ((Copy-Limited $src $dst $entry.Length) -ne $entry.Length) { throw 'A ZIP entry is incomplete.' }
                } finally { $dst.Dispose() }
            } finally { $src.Dispose() }
        }
    } finally { $zip.Dispose() }
    $roots = @(Get-ChildItem -LiteralPath $output -Recurse -File -Filter 'default.yaml' | Where-Object {
        $_.DirectoryName.Substring($output.Length) -notmatch '(?:^|[\\/])build(?:[\\/]|$)' -and
        @(Get-ChildItem -LiteralPath $_.DirectoryName -File -Filter '*.schema.yaml').Count -gt 0
    })
    if ($roots.Count -ne 1) { throw 'The ZIP must contain exactly one Rime directory with default.yaml and a schema.' }
    [IO.Directory]::Move($roots[0].DirectoryName, (Join-Path $job 'payload'))
}

try {
    if ($ListCnbAssets) {
        if ($LocalCatalog) {
            $item = Get-Item -LiteralPath $LocalCatalog
            if ($item.Length -gt 4MB) { throw 'The release listing is too large.' }
            $html = [IO.File]::ReadAllText($item.FullName, $utf8)
        } else {
            $client = New-ReleaseHttpClient 15
            $page = [IO.MemoryStream]::new()
            try {
                Copy-Https (Get-HttpsUri $cnbRelease) $page 4MB
                $html = $utf8.GetString($page.ToArray())
            } finally { $page.Dispose(); $client.Dispose() }
        }
        $links = @(Read-CnbZipLinks $html)
        [IO.File]::WriteAllLines((Join-Path $job 'cnb-assets.txt'), [string[]]$links, $utf8)
        exit 0
    }
    if ($LocalArchive) {
        $zipPath = (Resolve-Path -LiteralPath $LocalArchive).Path
        if ((Get-Item -LiteralPath $zipPath).Length -gt $archiveLimit) { throw 'The ZIP exceeds the size limit.' }
    } else {
        $client = New-ReleaseHttpClient 30
        try {
            $origin = Get-HttpsUri ($utf8.GetString([IO.File]::ReadAllBytes((Join-Path $job 'source-url.txt'))))
            $link = Get-ArchiveLink $origin
            $file = [IO.File]::Open($zipPath, [IO.FileMode]::CreateNew)
            try { Copy-Https $link $file $archiveLimit } finally { $file.Dispose() }
        } finally { $client.Dispose() }
    }
    $sha = [Security.Cryptography.SHA256]::Create()
    $archiveStream = [IO.File]::OpenRead($zipPath)
    try { $hash = ([BitConverter]::ToString($sha.ComputeHash($archiveStream))).Replace('-', '').ToLowerInvariant() }
    finally { $archiveStream.Dispose(); $sha.Dispose() }
    $expected = Join-Path $job 'current.sha256'
    if (-not (Test-Path -LiteralPath $expected -PathType Leaf) -or [IO.File]::ReadAllText($expected) -ne $hash) {
        Expand-SchemeZip $zipPath
    }
    [IO.File]::WriteAllText((Join-Path $job 'result.sha256'), $hash, $utf8)
} catch {
    [IO.File]::WriteAllText((Join-Path $job 'error.txt'), $_.Exception.Message, $utf8)
    exit 1
}
