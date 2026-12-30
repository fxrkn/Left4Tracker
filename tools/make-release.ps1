# Builds the tracker and packs the release zips:
#   release\left4tracker-<version>.zip    the tracker: exe, themes, locales (no feature packages)
#   release\<feature>-<version>.zip       one per package in features\ (its own version), to add if you want it:
#                                         its folder goes into the tracker's features folder
#   powershell -ExecutionPolicy Bypass -File tools\make-release.ps1
# Never config.ini (your API key), tracker.db or anything else from bin\. The version comes from src\version.h.

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot

$header = [IO.File]::ReadAllText((Join-Path $root 'src\version.h'))
if ($header -notmatch '#define TRACKER_VERSION "([^"]+)"') { throw 'TRACKER_VERSION not found in src\version.h' }
$version = $Matches[1]
if ($header -notmatch '#define TRACKER_REPO "([^"]+)"') { throw 'TRACKER_REPO not found in src\version.h' }
$repo = $Matches[1]

& cmd /c "`"$root\build.bat`""
if ($LASTEXITCODE -ne 0) { throw 'build.bat failed' }

$out = Join-Path $root 'release'
$bin = Join-Path $root 'bin'
New-Item -ItemType Directory -Force $out | Out-Null

function New-Zip([string]$stage, [string]$zip) {
    if (Test-Path $zip) { Remove-Item $zip -Force }
    Compress-Archive -Path $stage -DestinationPath $zip
    Get-ChildItem $stage -Recurse -File | ForEach-Object { '  ' + $_.FullName.Substring((Split-Path $stage).Length + 1) }
    "-> $zip"
}

# The tracker
$name = "left4tracker-$version"
$stage = Join-Path $out $name
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Force $stage | Out-Null
Copy-Item (Join-Path $bin 'left4tracker.exe') $stage
# Themes and languages from the repo (bin\ may hold extra files of yours)
foreach ($dir in 'themes', 'locales') { Copy-Item (Join-Path $root $dir) $stage -Recurse }
Copy-Item (Join-Path $root 'LICENSE') $stage
Copy-Item (Join-Path $root 'LICENSE-EXCEPTIONS.md') $stage
Copy-Item (Join-Path $root 'THIRD-PARTY-NOTICES.txt') $stage   # Dear ImGui, nlohmann/json, Lua and the Bink decoder are built into the exe
Copy-Item (Join-Path $root 'third_party\bink\COPYING.LGPLv2.1') $stage   # the Bink decoder's license
New-Zip $stage (Join-Path $out "$name.zip")

# Each package: the repo's folder plus what build.bat built into bin\features\<id> (its programs)
New-Item -ItemType Directory -Force (Join-Path $out 'packages') | Out-Null
$entries = @()
foreach ($pkg in Get-ChildItem (Join-Path $root 'features') -Directory) {
    $stage = Join-Path $out "packages\$($pkg.Name)"
    if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
    Copy-Item (Join-Path $bin "features\$($pkg.Name)") $stage -Recurse
    # As .txt / .md: any other kind of file would be part of what the user allows (docs\features.md, Programs)
    Copy-Item (Join-Path $root 'LICENSE') (Join-Path $stage 'LICENSE.txt')
    Copy-Item (Join-Path $root 'LICENSE-EXCEPTIONS.md') $stage
    Remove-Item (Join-Path $stage 'store.ini') -ErrorAction SilentlyContinue   # the store's note, if bin\ had one
    # feature.ini, for the zip's name and its catalog entry
    $ini = @{}
    foreach ($line in [IO.File]::ReadAllLines((Join-Path $stage 'feature.ini'))) {
        if ($line -match '^\s*([A-Za-z_.\-]+)\s*=\s*(.*?)\s*$') { $ini[$Matches[1].ToLower()] = $Matches[2] }
    }
    if (-not $ini['version']) { throw "$($pkg.Name): feature.ini needs a version" }
    $id = $ini['id']
    $file = "$id-$($ini['version']).zip"
    $zip = Join-Path $out $file
    New-Zip $stage $zip

    $entry = [ordered]@{ id = $id }
    foreach ($key in $ini.Keys | Where-Object { $_ -match '^(name|description)(\.|$)' } | Sort-Object) { $entry[$key] = $ini[$key] }
    $entry.version = $ini['version']
    if ($ini['min_tracker']) { $entry.min_tracker = $ini['min_tracker'] }
    $entry.url = "https://github.com/$repo/releases/download/$id-v$($ini['version'])/$file"
    $entry.size = (Get-Item $zip).Length
    $entry.sha256 = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
    $entry.network = @("$($ini['network'])" -split '[,\s]+' | Where-Object { $_ })
    $entry.servers = $ini['servers'] -match '^(yes|1|true)$'
    $entry.discord = [bool]$ini['discord']
    $entry.programs = @("$($ini['programs'])" -split '[,\s]+' | Where-Object { $_ })
    $entries += $entry
}

# For catalog.json in the repo root: copy in the entries of what you release (it is never changed for you)
$list = ConvertTo-Json -Depth 4 ([ordered]@{ packages = @($entries) })
[IO.File]::WriteAllText((Join-Path $out 'catalog-entries.json'), $list, (New-Object Text.UTF8Encoding($false)))
$list
"-> $(Join-Path $out 'catalog-entries.json')"
