# install-windows.ps1 - install the launcher (and the player) on the glasses from Windows.
#
#   .\device\install-windows.ps1                                  # glasses in this PC
#   .\device\install-windows.ps1 -HostName root@172.16.1.246 -Port 2222
#   .\device\install-windows.ps1 -Tag v0.2.0                      # pin a release
#   .\device\install-windows.ps1 -Launcher dist\xreal_launcher    # local build
#   .\device\install-windows.ps1 -NoPlayer                        # launcher only
#
# By default it downloads the newest GitHub releases:
#   davnozdu/xreal-launcher        -> xreal_launcher, audq
#   davnozdu/xreal-one-pro-player  -> xreal_miniplay
# both verified against the SHA256SUMS.txt asset of the same release.
#
# Needs only what Windows 10/11 ship: the OpenSSH client (ssh.exe, scp.exe) and
# tar.exe. Nothing to install. If ssh is missing: Settings -> Apps -> Optional
# features -> OpenSSH Client.

[CmdletBinding()]
param(
    [string]$HostName = "root@169.254.1.1",
    [int]$Port = 22,
    [string]$Key = "$HOME\.ssh\xreal_onepro_rsa",
    [string]$Launcher = "",
    [string]$Player = "",
    [switch]$NoPlayer,
    [string]$Tag = "",
    [switch]$NoVerify,
    [string]$Audq = "",
    [string]$Mouse = ""
)

$ErrorActionPreference = "Stop"

$RepoLauncher = "davnozdu/xreal-launcher"
$RepoPlayer = "davnozdu/xreal-one-pro-player"
$AssetLauncher = "xreal_launcher"
$AssetAudq = "audq"
$AssetMouse = "xrealmouse"
$AssetTimesync = "xreal_timesync"
$AssetTools = "xreal-console-tools.tar.gz"
$AssetPlayer = "xreal_miniplay"
$Stage = "/tmp/xl-deploy"

$Here = Split-Path -Parent $MyInvocation.MyCommand.Path
if (-not (Test-Path (Join-Path $Here "opt"))) {
    throw "run me from the device directory of the repo"
}
if (-not (Test-Path $Key)) {
    Write-Host "install: warning - key $Key not found, ssh may ask for a password"
}

function Say([string]$msg) { Write-Host "install: $msg" }

function Get-ReleaseUrl([string]$repo, [string]$asset) {
    if ($Tag) { return "https://github.com/$repo/releases/download/$Tag/$asset" }
    return "https://github.com/$repo/releases/latest/download/$asset"
}

function Save-Url([string]$url, [string]$dest) {
    # the progress bar makes Invoke-WebRequest several times slower
    $old = $ProgressPreference
    $ProgressPreference = "SilentlyContinue"
    try {
        Invoke-WebRequest -Uri $url -OutFile $dest -UseBasicParsing
    } finally {
        $ProgressPreference = $old
    }
}

function Get-Sha256([string]$path) {
    (Get-FileHash -Path $path -Algorithm SHA256).Hash.ToLower()
}

function Try-Gh([string]$repo, [string]$asset, [string]$dest) {
    # the player repo is private, so anonymous downloads 404 there; if the gh CLI
    # is installed and logged in, it carries the token
    if (-not (Get-Command gh.exe -ErrorAction SilentlyContinue)) { return $false }
    & gh.exe auth status *> $null
    if ($LASTEXITCODE -ne 0) { return $false }
    $dir = Split-Path -Parent $dest
    if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir | Out-Null }
    if ($Tag) {
        & gh.exe release download $Tag -R $repo -p $asset --clobber -D $dir *> $null
    } else {
        & gh.exe release download -R $repo -p $asset --clobber -D $dir *> $null
    }
    if ($LASTEXITCODE -ne 0) { return $false }
    $got = Join-Path $dir $asset
    if (-not (Test-Path $got)) { return $false }
    if ($got -ne $dest) { Move-Item -Force $got $dest }
    return $true
}

function Grab([string]$repo, [string]$asset, [string]$dest) {
    if (Try-Gh $repo $asset $dest) {
        Say "got $asset via gh (authenticated)"
    } else {
        $url = Get-ReleaseUrl $repo $asset
        Say "downloading $url"
        try { Save-Url $url $dest } catch { throw "download failed - private repo without a token, or no release yet ($url)" }
    }
    if ($NoVerify) { return }

    $sums = "$dest.sums"
    if (-not (Try-Gh $repo "SHA256SUMS.txt" $sums)) {
        try { Save-Url (Get-ReleaseUrl $repo "SHA256SUMS.txt") $sums } catch {
            Say "warning - no SHA256SUMS.txt in the release, skipping the check"
            return
        }
    }
    $line = Get-Content $sums | Where-Object { $_ -match [regex]::Escape($asset) } | Select-Object -First 1
    if (-not $line) { $line = Get-Content $sums | Select-Object -First 1 }
    $want = ($line -split '\s+')[0].ToLower()
    Remove-Item $sums -ErrorAction SilentlyContinue
    $have = Get-Sha256 $dest
    if ($want -ne $have) { throw "sha256 mismatch for $asset (want $want, got $have)" }
    Say "sha256 ok for $asset"
}

$SshOpts = @(
    "-p", "$Port", "-i", $Key,
    "-o", "HostKeyAlgorithms=+ssh-rsa",
    "-o", "PubkeyAcceptedAlgorithms=+ssh-rsa",
    "-o", "StrictHostKeyChecking=no",
    "-o", "ConnectTimeout=10"
)
$ScpOpts = @(
    "-P", "$Port", "-i", $Key,
    "-o", "HostKeyAlgorithms=+ssh-rsa",
    "-o", "PubkeyAcceptedAlgorithms=+ssh-rsa",
    "-o", "StrictHostKeyChecking=no"
)

function Copy-ToGlasses([string]$local, [string]$remote) {
    # dropbear only speaks the legacy scp protocol: try -O first, fall back for
    # older OpenSSH builds that do not know the flag
    $target = "${HostName}:${remote}"
    & scp.exe @(@("-O") + $ScpOpts + @($local, $target)) 2>$null
    if ($LASTEXITCODE -ne 0) {
        & scp.exe @($ScpOpts + @($local, $target))
        if ($LASTEXITCODE -ne 0) { throw "scp failed for $local" }
    }
}

$Tmp = Join-Path $env:TEMP ("xl-install-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path $Tmp | Out-Null

try {
    if (-not $Launcher) {
        $Launcher = Join-Path $Tmp $AssetLauncher
        Grab $RepoLauncher $AssetLauncher $Launcher
    }
    if (-not $Audq) {
        $Audq = Join-Path $Tmp $AssetAudq
        try { Grab $RepoLauncher $AssetAudq $Audq } catch {
            Write-Host "install: audq unavailable in the selected release - $_"
            $Audq = ""
        }
    }
    if (-not $Mouse) {
        $Mouse = Join-Path $Tmp $AssetMouse
        try { Grab $RepoLauncher $AssetMouse $Mouse } catch {
            Write-Host "install: xrealmouse unavailable in the selected release - $_"
            $Mouse = ""
        }
    }
    $Timesync = Join-Path $Tmp $AssetTimesync
    try { Grab $RepoLauncher $AssetTimesync $Timesync } catch { $Timesync = "" }
    $Tools = Join-Path $Tmp $AssetTools
    try { Grab $RepoLauncher $AssetTools $Tools } catch { $Tools = "" }
    if (-not $NoPlayer -and -not $Player) {
        $Player = Join-Path $Tmp $AssetPlayer
        try { Grab $RepoPlayer $AssetPlayer $Player } catch {
            Write-Host "install: player skipped - $_"
            $Player = ""
        }
    }

    $tarball = Join-Path $Tmp "device.tar.gz"
    Say "packing $Here"
    & tar.exe -czf $tarball -C $Here .
    if ($LASTEXITCODE -ne 0) { throw "tar failed" }

    Say "deploying to ${HostName}:${Port}"
    Copy-ToGlasses $tarball "$Stage.tar.gz"
    & ssh.exe @($SshOpts + @($HostName, "rm -rf $Stage && mkdir -p $Stage && tar xzf $Stage.tar.gz -C $Stage && rm -f $Stage.tar.gz"))
    if ($LASTEXITCODE -ne 0) { throw "unpacking on the glasses failed" }

    $installArgs = ""
    if ($Launcher) {
        Copy-ToGlasses $Launcher "$Stage/xreal_launcher"
        $installArgs = "--launcher $Stage/xreal_launcher"
    }
    if ($Audq) {
        Copy-ToGlasses $Audq "$Stage/audq"
        $installArgs = "$installArgs --audq $Stage/audq"
    }
    if ($Mouse) {
        Copy-ToGlasses $Mouse "$Stage/xrealmouse"
        $installArgs = "$installArgs --mouse $Stage/xrealmouse"
    }
    if ($Timesync) {
        Copy-ToGlasses $Timesync "$Stage/xreal_timesync"   # install.sh picks it up next to itself
    }
    if ($Tools) {
        Copy-ToGlasses $Tools "$Stage/$AssetTools"         # nano + mc, unpacked by install.sh
    }
    if ($NoPlayer) {
        $installArgs = "$installArgs --no-player"
    } elseif ($Player) {
        Copy-ToGlasses $Player "$Stage/xreal_miniplay"
        $installArgs = "$installArgs --player $Stage/xreal_miniplay"
    }

    & ssh.exe @($SshOpts + @($HostName, "sh $Stage/install.sh $installArgs"))
    if ($LASTEXITCODE -ne 0) { throw "install.sh failed on the glasses" }
}
finally {
    Remove-Item -Recurse -Force $Tmp -ErrorAction SilentlyContinue
}
