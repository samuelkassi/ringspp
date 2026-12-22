# Build Rings ++ (Release x64) into plugins\ringspp.dll and print only errors, a warning count and the build id.
# Never install or hot reload. Full log in build\last-build.log.
param([switch]$Neutral)
. "$PSScriptRoot\common.ps1"
$msbuild = Join-Path (Get-VsPath) 'MSBuild\Current\Bin\MSBuild.exe'
$sdk = Get-BakkesSdk
$log = Join-Path $Root 'build\last-build.log'
New-Item -ItemType Directory -Force (Split-Path $log) | Out-Null
$source = $Root
$aliasDrive = $null
try {
    if ($Neutral) {
        # A temporary drive alias keeps the checkout path out of compiler inputs.
        $used = [System.IO.Directory]::GetLogicalDrives()
        foreach ($letter in 90..68) {
            $candidate = ([char]$letter).ToString() + ':'
            if ($used -contains ($candidate + '\')) { continue }
            & subst.exe $candidate $Root | Out-Null
            if ($LASTEXITCODE -eq 0) {
                $aliasDrive = $candidate
                $source = $candidate + '\'
                break
            }
        }
        if (!$aliasDrive) { throw 'No free drive letter for the neutral build.' }
    }
    $target = if ($Neutral) { 'Rebuild' } else { 'Build' }
    & $msbuild (Join-Path $source 'ringspp.vcxproj') "-t:$target" -p:Configuration=Release -p:Platform=x64 "-p:BakkesModSdkPath=$sdk" `
        -p:TrackFileAccess=false -p:PostBuildEventUseInBuild=false -v:quiet -nologo "-flp:logfile=$log;verbosity=normal" | Out-Null
    $code = $LASTEXITCODE
}
finally {
    if ($aliasDrive) {
        & subst.exe $aliasDrive /D
        if ($LASTEXITCODE) { Write-Warning "Could not detach build alias $aliasDrive" }
    }
}
$text = Get-Content -LiteralPath $log
$errors = @($text | Where-Object { $_ -match ': (fatal )?error ' } | Sort-Object -Unique)
$warnings = @($text | Where-Object { $_ -match ': warning ' -and $_ -notmatch 'C4099' } | Sort-Object -Unique)
$errors | Select-Object -First 30
if ($warnings.Count) { "$($warnings.Count) warnings (excluding SDK C4099). First 5:"; $warnings | Select-Object -First 5 }
if ($code) { throw "Build failed ($($errors.Count) errors). Full log: $log" }
# Inspect the DLL itself, including unaligned UTF-16 strings. Never echo matches.
$bytes = [IO.File]::ReadAllBytes($BuiltDll)
$patterns = @('[a-z]:[\\/]Users[\\/]', '[a-z]:[\\/][^\x00-\x1f]{0,512}\.(?:pdb|cpp)\b',
    [regex]::Escape($Root), [regex]::Escape($env:USERPROFILE))
foreach ($value in @([Text.Encoding]::UTF8.GetString($bytes), [Text.Encoding]::Unicode.GetString($bytes),
    [Text.Encoding]::Unicode.GetString($bytes, 1, $bytes.Length - 1))) {
    foreach ($pattern in $patterns) {
        if ($value -match $pattern) { throw 'DLL contains a local build, source or profile path. Do not distribute it.' }
    }
}
"Embedded path check passed."
"Build OK. plugins\ringspp.dll = $(Get-ShortHash $BuiltDll). Installed = $(Get-ShortHash $InstalledDll)."
