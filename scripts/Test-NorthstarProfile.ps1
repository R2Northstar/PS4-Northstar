[CmdletBinding()]
param()
# Host tests: builds and runs each suite in tests\ with clang++, then checks
# New-NorthstarProfile.ps1 against a fixture profile.
#
# With Northstar's mods (NORTHSTAR_MODS_ROOT) and the game's extracted VPK files
# (PS4_EXTRACTED_ROOT: frontend\ and mp_common\ unpacked from vpk_ps4) on this
# machine, the KeyValues and RPak suites also run against the real playlist,
# patches and rpak.json. Without them those checks are skipped.
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\Env.ps1"
$repositoryRoot = $RepoRoot
$testRoot = Join-Path $repositoryRoot ('work\profile-tests\' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $testRoot -Force | Out-Null
$modsRoot = Get-NorthstarModsRoot
$extractedRoot = Get-NorthstarSetting 'PS4_EXTRACTED_ROOT' (Join-Path $repositoryRoot 'work\extracted')
$liveArgs = @()
$candidates = @(
    (Join-Path $extractedRoot 'frontend\playlists_v2.txt'),
    (Join-Path $modsRoot 'Northstar.Custom\keyvalues\playlists_v2.txt'),
    (Join-Path $modsRoot 'Northstar.CustomServers\keyvalues\playlists_v2.txt'))
if (($candidates | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf }).Count -eq 3) { $liveArgs = $candidates }
$rpakArgs = @()
$rpakConfig = Join-Path $modsRoot 'Northstar.Custom\paks\rpak.json'
$rpakFile = Join-Path $modsRoot 'Northstar.Custom\paks\mp_weapon_shotgun_doublebarrel.rpak'
if (Test-Path -LiteralPath $rpakConfig -PathType Leaf) {
    $rpakArgs = @($rpakConfig)
    if (Test-Path -LiteralPath $rpakFile -PathType Leaf) { $rpakArgs += $rpakFile }
}
$pdefArgs = @()
$pdefFile = Join-Path $repositoryRoot 'mods\Northstar.PS4\mod\cfg\server\persistent_player_data_version_929.pdef'
if (Test-Path -LiteralPath $pdefFile -PathType Leaf) { $pdefArgs = @($pdefFile) }
foreach ($suite in @('mod_catalog', 'json_text', 'keyvalues', 'particle_manifest', 'datatable_csv', 'localisation_language', 'pdef_diff', 'sq_value', 'rpaks', 'rpak_shader_transplant', 'server_list', 'main_menu_promos', 'mod_download', 'persistence_owner', 'persistence_write_state', 'atlas_server', 'audio_override', 'banlist', 'chat_text', 'host_options', 'http_request', 'mod_concommands', 'mod_dependencies', 'pdata_convert', 'regex_lite', 'startup_args', 'lzss', 'atlas_refresh')) {
    $exe = Join-Path $testRoot ($suite + '.exe')
    & clang++.exe -std=c++17 -D_CRT_SECURE_NO_WARNINGS -I (Join-Path $repositoryRoot 'launcher\include') (Join-Path $repositoryRoot ('tests\' + $suite + '.cpp')) -o $exe
    if ($LASTEXITCODE) { throw "Host compilation failed: $suite" }
    if ($suite -eq 'keyvalues') { & $exe @liveArgs } elseif ($suite -eq 'pdef_diff') { & $exe @pdefArgs } elseif ($suite -eq 'rpaks') { & $exe @rpakArgs } else { & $exe }
    if ($LASTEXITCODE) { throw "Host tests failed: $suite" }
    # Every other KeyValues file a shipped mod patches, merged and reparsed for
    # real. Generated files may be larger than retail because both filesystem
    # Size interfaces report the complete merged length.
    if ($suite -eq 'keyvalues' -and $liveArgs.Count -eq 3) {
        $vpkFor = [ordered]@{
            'resource/fontfiletable.txt'                  = 'frontend'
            'scripts/aisettings/npc_pilot_elite.txt'      = 'mp_common'
            'scripts/weapons/melee_pilot_arena.txt'       = 'mp_common'
            'scripts/weapons/melee_pilot_emptyhanded.txt' = 'mp_common'
            'scripts/weapons/melee_pilot_sword.txt'       = 'mp_common'
            'scripts/weapons/mp_weapon_softball.txt'      = 'mp_common'
            'scripts/weapons/mp_weapon_wingman.txt'       = 'mp_common'
            'scripts/weapons/mp_weapon_wingman_n.txt'     = 'mp_common'
        }
        # Lowest mod priority first, the order the runtime merges in.
        $mods = @('Northstar.Client', 'Northstar.CustomServers', 'Northstar.DirectConnect', 'Northstar.Custom')
        foreach ($relative in $vpkFor.Keys) {
            $native = $relative -replace '/', '\'
            $original = Join-Path $extractedRoot ($vpkFor[$relative] + '\' + $native)
            if (-not (Test-Path -LiteralPath $original -PathType Leaf)) { continue }
            $patches = @()
            foreach ($mod in $mods) {
                $patch = Join-Path $modsRoot ($mod + '\keyvalues\' + $native)
                if (Test-Path -LiteralPath $patch -PathType Leaf) { $patches += $patch }
            }
            if ($patches.Count -eq 0) { continue }
            & $exe --fit $original @patches
            if ($LASTEXITCODE) { throw "KeyValues merge is invalid: $relative" }
        }
    }
}
function Assert($Condition, [string] $Message) { if (-not $Condition) { throw $Message } }
$source = Join-Path $testRoot 'pc\R2Northstar\mods'
$mod = Join-Path $source 'A.Mod'
New-Item -ItemType Directory -Path (Join-Path $mod 'mod\scripts'), (Join-Path $mod 'keyvalues') -Force | Out-Null
$utf8 = [Text.UTF8Encoding]::new($false)
[IO.File]::WriteAllText((Join-Path $mod 'mod.json'), '{"Name":"Display Name","Version":"1.0","LoadPriority":42}', $utf8)
[IO.File]::WriteAllText((Join-Path $mod 'mod\scripts\test.nut'), 'unmodified script', $utf8)
[IO.File]::WriteAllText((Join-Path $mod 'keyvalues\test.txt'), 'unmodified keyvalues', $utf8)
$enabled = Join-Path (Split-Path $source -Parent) 'enabledmods.json'
[IO.File]::WriteAllText($enabled, '{"Display Name":{"1.0":false},"Version":1}', $utf8)
$package = Join-Path $testRoot 'package'
$preview = Join-Path $testRoot 'preview'
& (Join-Path $PSScriptRoot 'New-NorthstarProfile.ps1') -ModsRoot $source -Output $preview -WhatIf | Out-Null
Assert (-not (Test-Path -LiteralPath $preview)) 'WhatIf wrote files.'
& (Join-Path $PSScriptRoot 'New-NorthstarProfile.ps1') -ModsRoot $source -Output $package | Out-Null
foreach ($file in Get-ChildItem -LiteralPath $source -Recurse -File) {
    $destination = Join-Path (Join-Path $package 'R2Northstar\mods') $file.FullName.Substring($source.Length + 1)
    Assert ((Get-FileHash -LiteralPath $file.FullName).Hash -eq (Get-FileHash -LiteralPath $destination).Hash) "File changed: $destination"
}
Assert ((Get-FileHash -LiteralPath $enabled).Hash -eq (Get-FileHash -LiteralPath (Join-Path $package 'R2Northstar\enabledmods.json')).Hash) 'Enabled settings changed.'
Assert (-not (Test-Path (Join-Path $package 'r2'))) 'Created flattened overlay.'
Assert (-not (Test-Path (Join-Path $package 'vpk_ps4'))) 'Created game archives.'
$rejected = $false
try { & (Join-Path $PSScriptRoot 'New-NorthstarProfile.ps1') -ModsRoot $source -Output $package | Out-Null } catch { $rejected = $true }
Assert $rejected 'Existing user profile was overwritten.'
Write-Output "Profile tests passed. Fixtures: $testRoot"
