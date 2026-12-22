# Back up the installed ringspp.dll, install plugins\ringspp.dll (or -Dll <path>) and verify the hash.
# Refuses while Rocket League is running: a hot reload crashed the game on 16 Dec 2026.
param([string]$Dll)
. "$PSScriptRoot\common.ps1"
if (-not $Dll) { $Dll = $BuiltDll }
if (-not (Test-Path -LiteralPath $Dll)) { throw "Not found: $Dll" }
if (Get-Process -Name RocketLeague -ErrorAction SilentlyContinue) { throw 'Rocket League is running. Close it, then run this again.' }
$backup = Join-Path $Root ("local\install-backups\" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Force $backup | Out-Null
$old = Get-ShortHash $InstalledDll
if (Test-Path -LiteralPath $InstalledDll) { Copy-Item -LiteralPath $InstalledDll -Destination $backup }
Copy-Item -LiteralPath $Dll -Destination $InstalledDll -Force
$new = Get-ShortHash $InstalledDll
$want = Get-ShortHash $Dll
if ($new -ne $want) { throw "Hash mismatch after copy: installed $new, source $want" }
"Installed $new (was $old). Backup: $backup"
