# Builds RMG every way the GitHub workflow used to, here: Windows (MSYS2 UCRT64) and Linux (WSL), each with the
# optional features on and off (VRU, angrylion, the updater, legacy netplay; on Linux the AppImage updater too), in
# Release and Debug, and runs the Game Mods unit tests in each. GitHub only builds what a release has (see
# .github/workflows/build.yml), so this is how the rest gets checked.
#
#   powershell -File Source\Script\BuildAll.ps1                      # all 8 builds
#   powershell -File Source\Script\BuildAll.ps1 -Platform Linux -Configuration Release -Features ON
#
# Windows builds go in Build\All\Windows-<features>-<configuration>. Linux builds go in WSL's own file system
# (~/rmg-all: the sources are copied there first, only what changed, since building from /mnt/c is slow), in
# ~/rmg-all/build/Linux-<features>-<configuration>. Each build's log is in Build\All\logs. The builds are kept, so a
# second run only rebuilds what changed; -Clean starts them over.
#
# Linux needs Source/Script/SetupWSL.sh run once in WSL. The unit tests use the N64-Game-Mods checkout next to RMG's,
# if there is one.
param(
    [ValidateSet("All", "Windows", "Linux")] [string]$Platform = "All",
    [ValidateSet("Release", "Debug")] [string[]]$Configuration = @("Release", "Debug"),
    [ValidateSet("ON", "OFF")] [string[]]$Features = @("ON", "OFF"),
    [string]$Distribution = "Debian",
    [switch]$Clean
)
$ErrorActionPreference = "Stop"

$root = (Resolve-Path "$PSScriptRoot\..\..").Path
$all = Join-Path $root "Build\All"
$logs = Join-Path $all "logs"
New-Item -ItemType Directory -Force $logs | Out-Null
$mods = Join-Path (Split-Path $root) "N64-Game-Mods"
if (-not (Test-Path (Join-Path $mods "lib"))) { $mods = "" }
$msys = "C:\msys64\usr\bin\bash.exe"
$cores = [Environment]::ProcessorCount
# (both platforms build at once: each gets half the cores)
$jobs = if ($Platform -eq "All") { [Math]::Max(1, [int]($cores / 2)) } else { $cores }

function ConvertTo-Unix([string]$path, [string]$prefix) {
    $drive = $path.Substring(0, 1).ToLower()
    return "$prefix/$drive" + $path.Substring(2).Replace("\", "/")
}

# One build's bash commands: configure, build, run the unit tests
function Get-BuildScript([string]$platform, [string]$features, [string]$configuration, [string]$source, [string]$build, [string]$modsPath) {
    $options = "-DCMAKE_BUILD_TYPE=$configuration -DNETPLAY=$features -DVRU=$features -DUSE_ANGRYLION=$features " +
               "-DUPDATER=$features -DGAME_MODS_TESTS=ON"
    if ($modsPath) { $options += " -DGAME_MODS_REPO='$modsPath'" }
    if ($platform -eq "Windows") {
        $options += " -DPORTABLE_INSTALL=ON -G 'MSYS Makefiles'"
        $tests = "'$build/Source/RMG-GameMods/RMG-GameMods-Tests.exe'"
    } else {
        $options += " -DAPPIMAGE_UPDATER=$features -DPORTABLE_INSTALL=OFF -DCMAKE_INSTALL_PREFIX=/usr -G Ninja"
        $tests = "'$build/Source/RMG-GameMods/RMG-GameMods-Tests'"
    }
    $clean = if ($Clean) { "rm -rf '$build'" } else { "true" }
    return "set -e; $clean; cmake -S '$source' -B '$build' $options; " +
           "cmake --build '$build' --parallel $jobs; echo '== unit tests'; $tests 2>&1 | tail -n 400 || true"
}

# Runs one build (bash on its platform), its output in a log; returns its result
function Invoke-Build([string]$platform, [string]$features, [string]$configuration, [scriptblock]$run) {
    $name = "$platform-$features-$configuration"
    $log = Join-Path $logs "$name.log"
    Write-Host "building $name..."
    $start = Get-Date
    # (as UTF-8 text: PowerShell 5.1's *> writes UTF-16, and makes errors of what the tools write to stderr)
    & $run 2>&1 | ForEach-Object { "$_" } | Out-File -Encoding utf8 $log
    $built = $LASTEXITCODE -eq 0
    $text = Get-Content $log -Raw
    $summary = [regex]::Match($text, "(\d+) checks, (\d+) failed")
    # (the test mode's checks fail on their own for now: see Tests.cpp's testTestMode)
    $newFailures = @([regex]::Matches($text, "(?m)^FAIL (?!\[test mode\]).*$") | ForEach-Object { $_.Value })
    [pscustomobject]@{
        Build   = $name
        Built   = if ($built) { "yes" } else { "NO" }
        # (no summary: the tests didn't finish)
        Tests   = if ($summary.Success) { "$($summary.Groups[1].Value) checks, $($summary.Groups[2].Value) failed" } else { "DIDN'T FINISH" }
        Other   = $newFailures.Count
        Minutes = [Math]::Round(((Get-Date) - $start).TotalMinutes, 1)
        Log     = $log
    }
}

$windows = {
    $configurations, $features, $all, $root, $mods, $msys = $using:Configuration, $using:Features, $using:all, $using:root, $using:mods, $using:msys
    $results = @()
    foreach ($c in $configurations) {
        foreach ($f in $features) {
            $build = ConvertTo-Unix (Join-Path $all "Windows-$f-$c") ""
            $script = Get-BuildScript "Windows" $f $c (ConvertTo-Unix $root "") $build $mods.Replace("\", "/")
            $results += Invoke-Build "Windows" $f $c {
                $env:MSYSTEM = "UCRT64"; $env:CHERE_INVOKING = "1"
                & $msys -lc $script
            }
        }
    }
    $results
}

$linux = {
    $configurations, $features, $root, $mods, $distribution = $using:Configuration, $using:Features, $using:root, $using:mods, $using:Distribution
    $results = @()
    $home_ = "`$HOME/rmg-all"
    # (the sources in WSL's file system: RMG's, without its builds, and the Game Mods')
    $copy = "set -e; mkdir -p $home_; " +
            "rsync -a --delete --exclude /Build --exclude /Bin --exclude /.claude '$(ConvertTo-Unix $root '/mnt')/' $home_/src/"
    $modsPath = ""
    if ($mods) {
        $copy += "; rsync -a --delete --exclude /.git '$(ConvertTo-Unix $mods '/mnt')/' $home_/N64-Game-Mods/"
        $modsPath = "$home_/N64-Game-Mods"
    }
    wsl -d $distribution -- bash -lc $copy 2>&1 | ForEach-Object { "$_" } | Out-File -Encoding utf8 (Join-Path $logs "Linux-copy.log")
    if ($LASTEXITCODE -ne 0) { throw "copying the sources into WSL failed: see Linux-copy.log" }
    foreach ($c in $configurations) {
        foreach ($f in $features) {
            $script = Get-BuildScript "Linux" $f $c "$home_/src" "$home_/build/Linux-$f-$c" $modsPath
            $results += Invoke-Build "Linux" $f $c { wsl -d $distribution -- bash -lc $script }
        }
    }
    $results
}

# the functions, for the jobs
$functions = @"
`$Clean = `$$([bool]$Clean); `$jobs = $jobs; `$logs = '$logs'
function ConvertTo-Unix { ${function:ConvertTo-Unix} }
function Get-BuildScript { ${function:Get-BuildScript} }
function Invoke-Build { ${function:Invoke-Build} }
"@
$started = @()
if ($Platform -ne "Linux") {
    $started += Start-Job -InitializationScript ([scriptblock]::Create($functions)) -ScriptBlock $windows
}
if ($Platform -ne "Windows") {
    $started += Start-Job -InitializationScript ([scriptblock]::Create($functions)) -ScriptBlock $linux
}
$results = $started | Wait-Job | Receive-Job
$started | Remove-Job

$results | Sort-Object Build | Format-Table Build, Built, Tests, Other, Minutes -AutoSize | Out-String | Write-Host
Write-Host "(Other: failed checks outside the test mode's; logs in $logs)"
if ($results | Where-Object { $_.Built -ne "yes" -or $_.Other -gt 0 -or $_.Tests -eq "DIDN'T FINISH" }) { exit 1 }
