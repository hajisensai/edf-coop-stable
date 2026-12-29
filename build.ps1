# Builds EDF6Coop.dll (the direct link and the room part in one plugin) with CMake + Ninja + MSVC x64.
#   build.ps1 [-Test] [-CI] [-AllowGameTestsSkip]
# Lands in multislot\dist\ with the race-fixed EDFModLoader winmm.dll next to it. One build for every room
# size: the host picks the size in the game (F2, patches.h / hostmode.h).
# Set EDF6_GAME_DIR to the game folder (holds EDF.dll and Root.cpk; only read) for the menu and HUD assets and the
# tests against the game's code. -CI builds without the game's assets (placeholders; cannot be packaged).
# -AllowGameTestsSkip builds with real assets (-DMULTISLOT_CI=OFF) and lets only EDF.dll-dependent tests skip
# (used by automated GitHub Actions releases, where LYT_MAINFRAME.SGO / ONLINEHUDTEXTURE.RAB are restored but EDF.dll is absent).
param(
    [switch]$Test,
    [switch]$CI,
    [switch]$AllowGameTestsSkip
)
$ErrorActionPreference = 'Stop'
$multislot = Join-Path $PSScriptRoot 'multislot'
$buildDir = Join-Path $multislot 'build'

if (-not (Test-Path -LiteralPath (Join-Path $multislot 'third_party\EDFModLoader\winmm.dll'))) {
    & (Join-Path $multislot 'tools\fetch_modloader.ps1')
    if ($LASTEXITCODE) { throw "fetch_modloader.ps1 failed ($LASTEXITCODE)" }
}
if (-not $CI -and -not (Test-Path -LiteralPath (Join-Path $multislot 'assets\LYT_MAINFRAME.SGO'))) {
    python -B (Join-Path $multislot 'tools\make_menu_label.py')
    if ($LASTEXITCODE) { throw "make_menu_label.py failed ($LASTEXITCODE); set EDF6_GAME_DIR to the game folder" }
}
if (-not $CI -and -not (Test-Path -LiteralPath (Join-Path $multislot 'assets\ONLINEHUDTEXTURE.RAB'))) {
    python -B (Join-Path $multislot 'tools\make_hud_colours.py')
    if ($LASTEXITCODE) { throw "make_hud_colours.py failed ($LASTEXITCODE); set EDF6_GAME_DIR to the game folder" }
}

$configure = "cmake -S `"$multislot`" -B `"$buildDir`" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo"
# Always explicit: CMake keeps a cached ON, and a later build without -CI would stay a placeholder build.
$configure += if ($CI) { ' -DMULTISLOT_CI=ON' } else { ' -DMULTISLOT_CI=OFF' }
$configure += if ($AllowGameTestsSkip) { ' -DMULTISLOT_ALLOW_NO_GAME_TESTS=ON' } else { ' -DMULTISLOT_ALLOW_NO_GAME_TESTS=OFF' }
if ($env:LOADER_PYTHON) { $configure += " `"-DPython3_EXECUTABLE=$env:LOADER_PYTHON`"" }
$steps = @(
    "call `"$(Join-Path $multislot 'tools\msvc-x64-env.cmd')`" >nul",
    'set VSLANG=1033',
    $configure,
    "cmake --build `"$buildDir`""
)
$junit = Join-Path $buildDir 'ctest-junit.xml'
if ($Test) {
    if (Test-Path -LiteralPath $junit) { Remove-Item -LiteralPath $junit }
    $steps += "ctest --test-dir `"$buildDir`" --output-on-failure --no-tests=error --output-junit `"$junit`""
}
cmd /c ($steps -join ' && ')
if ($LASTEXITCODE -ne 0) { throw "build failed ($LASTEXITCODE)" }
# ctest counts a skipped test (exit code 77: no EDF.dll) as passed. Only -CI (or -AllowGameTestsSkip for the
# known EDF.dll-only tests during automated CI releases) may skip; a full local run must have run them all.
if ($Test) {
    [xml]$report = Get-Content -LiteralPath $junit -Raw
    $skipped = @($report.SelectNodes('//testcase[skipped]') | ForEach-Object { $_.name })
    if ($skipped.Count -gt 0) {
        $message = "$($skipped.Count) test(s) skipped: $($skipped -join ', ')"
        if ($CI) {
            Write-Warning $message
        } elseif ($AllowGameTestsSkip) {
            $unexpected = @($skipped | Where-Object { $_ -notmatch '^(PatchTablesMatchEDF|HitAuthorityGameCode|NetWorldSitesMatchEDF|NetSyncSitesMatchEDF|PluginLoad_|GameNet_)' })
            if ($unexpected.Count -gt 0) {
                throw "unexpected skipped test(s): $($unexpected -join ', ')"
            }
            Write-Warning "$message (allowed by -AllowGameTestsSkip: no EDF.dll on runner)"
        } else {
            throw "$message. A build without -CI must run every test (EDF6_GAME_DIR)."
        }
    }
}
