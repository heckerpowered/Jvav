# Served at /install.ps1 and included in Windows KDJ releases.
# Invoke-Expression runs in the caller's scope. Keep installer state local and
# forward arguments from direct invocations, including kdj.cmd update.
& {
    [CmdletBinding()]
    param(
        [string] $Version = 'latest',
        [switch] $NoModifyPath,
        [switch] $Update
    )

    $ErrorActionPreference = 'Stop'
    $ProgressPreference = 'SilentlyContinue'
    $root = Join-Path $HOME '.kdj'
    $versions = Join-Path $root 'versions'
    $current = Join-Path $root 'current'
    $package = 'jvav-toolchain-windows-x64'

    function Get-KdjReleaseTag {
        param([string] $Requested)

        if ($Requested -eq 'latest') {
            $release = Invoke-RestMethod -Uri 'https://api.github.com/repos/heckerpowered/Jvav/releases/latest' -UseBasicParsing
            $Requested = $release.tag_name
        }
        if ($Requested -cmatch '^v?([0-9]+\.[0-9]+\.[0-9]+)\z') {
            return "v$($Matches[1])"
        }
        throw 'Expected a release version such as v0.1.23.'
    }

    function Assert-KdjPackage {
        param([string] $Directory, [string] $Tag)

        foreach ($file in 'bin\kdj.cmd', 'libexec\install.ps1', 'bin\mamba.exe', 'bin\lakers.exe', 'bin\heli.exe', 'bin\lsp.exe', 'VERSION') {
            if (-not [IO.File]::Exists((Join-Path $Directory $file))) {
                throw "$Tag is missing $file. Choose a complete Windows KDJ release."
            }
        }
        if (-not [IO.Directory]::Exists((Join-Path $Directory 'stdlib'))) {
            throw "$Tag is missing stdlib."
        }
        $actual = [IO.File]::ReadAllText((Join-Path $Directory 'VERSION')).Trim()
        if ($actual -ne $Tag.Substring(1)) { throw "The package version does not match $Tag." }
    }

    function Install-KdjRelease {
        param([string] $Tag, [string] $Destination)

        $url = "https://github.com/heckerpowered/Jvav/releases/download/$Tag"
        $stage = Join-Path $root ('.stage-' + [Guid]::NewGuid().ToString('N'))
        [void] [IO.Directory]::CreateDirectory($stage)
        try {
            Write-Host "Downloading KDJ $Tag (windows-x64)..."
            $manifest = Join-Path $stage 'SHA256SUMS'
            $archive = Join-Path $stage "$package.zip"
            Invoke-WebRequest -Uri "$url/SHA256SUMS" -OutFile $manifest -UseBasicParsing
            $pattern = '^([0-9a-fA-F]{64})\s+\*?' + [regex]::Escape("$package.zip") + '$'
            $hashes = @(foreach ($line in [IO.File]::ReadAllLines($manifest)) {
                if ($line -cmatch $pattern) { $Matches[1] }
            })
            if ($hashes.Count -ne 1) { throw "Missing or ambiguous checksum for $package.zip." }
            Invoke-WebRequest -Uri "$url/$package.zip" -OutFile $archive -UseBasicParsing
            if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne $hashes[0]) {
                throw "Checksum mismatch for $package.zip."
            }
            Expand-Archive -LiteralPath $archive -DestinationPath $stage
            $extracted = Join-Path $stage $package
            Assert-KdjPackage $extracted $Tag
            [IO.Directory]::Move($extracted, $Destination)
        } finally {
            [IO.Directory]::Delete($stage, $true)
        }
    }

    function Get-KdjTarget {
        param([string] $Path)

        $link = Get-Item -LiteralPath $Path -Force -ErrorAction SilentlyContinue
        if ($null -eq $link) { return }
        $target = [string]($link.Target | Select-Object -First 1)
        if ($link.LinkType -ne 'Junction' -or [IO.Path]::GetDirectoryName($target) -ne $versions) {
            throw "Refusing to replace $Path because it is not a KDJ junction."
        }
        return $target
    }

    function Set-KdjRelease {
        param([string] $Destination)

        # Keep junctions outside the extraction directory. Never recursively remove a link.
        $next = Join-Path $root 'current.next'
        $previous = Join-Path $root 'current.previous'
        $active = Get-KdjTarget $current
        if (Get-KdjTarget $previous) {
            if ($active) {
                [IO.Directory]::Delete($previous)
            } else {
                [IO.Directory]::Move($previous, $current)
                $active = Get-KdjTarget $current
            }
        }
        if (Get-KdjTarget $next) { [IO.Directory]::Delete($next) }
        if ($active -eq $Destination) { return }

        New-Item -ItemType Junction -Path $next -Value $Destination | Out-Null
        if ((Get-KdjTarget $next) -ne $Destination) { throw "Cannot create $next." }
        if ($active) { [IO.Directory]::Move($current, $previous) }
        try {
            [IO.Directory]::Move($next, $current)
        } catch {
            if ($active) { [IO.Directory]::Move($previous, $current) }
            throw
        }
        if ($active) { [IO.Directory]::Delete($previous) }
    }

    function Add-KdjPath {
        $bin = Join-Path $current 'bin'
        if ($NoModifyPath -or $env:KDJ_NO_MODIFY_PATH -eq '1') {
            Write-Host "Add $bin to PATH to use KDJ."
            return
        }
        # Keep expandable entries such as %USERPROFILE% intact. Never persist the
        # combined machine and process PATH as the user's PATH.
        $key = [Microsoft.Win32.Registry]::CurrentUser.CreateSubKey('Environment')
        try {
            $raw = $key.GetValue('Path', '', 'DoNotExpandEnvironmentNames')
            if (([Environment]::ExpandEnvironmentVariables($raw) -split ';') -notcontains $bin) {
                $newPath = if ($raw) { "$bin;$raw" } else { $bin }
                if ($raw -and $key.GetValueKind('Path') -eq 'ExpandString') {
                    $key.SetValue('Path', $newPath, 'ExpandString')
                } else {
                    [Environment]::SetEnvironmentVariable('Path', $newPath, 'User')
                }
            }
        } finally {
            $key.Dispose()
        }
        if (($env:Path -split ';') -notcontains $bin) { $env:Path = "$bin;$env:Path" }
    }

    if ($env:OS -ne 'Windows_NT' -or $PSVersionTable.PSVersion -lt [version]'5.1') {
        throw 'KDJ requires Windows PowerShell 5.1 or PowerShell 7 on Windows.'
    }
    $architecture = if ($env:PROCESSOR_ARCHITEW6432) { $env:PROCESSOR_ARCHITEW6432 } else { $env:PROCESSOR_ARCHITECTURE }
    if ($architecture -ne 'AMD64') { throw 'This KDJ release supports Windows x64 only.' }

    [void] [IO.Directory]::CreateDirectory($versions)
    $lock = [IO.File]::Open((Join-Path $root 'install.lock'), 'OpenOrCreate', 'ReadWrite', 'None')
    try {
        if ($Update) {
            $active = Get-KdjTarget $current
            if (-not $active -or ($PSScriptRoot -ne (Join-Path $current 'libexec') -and
                                 $PSScriptRoot -ne (Join-Path $active 'libexec'))) {
                throw 'This copy is not managed by KDJ. Use https://jvav.heckerpowered.net/install.ps1 to install it.'
            }
        }
        $tag = Get-KdjReleaseTag $Version
        $destination = Join-Path $versions "$tag-windows-x64"
        if ([IO.Directory]::Exists($destination)) {
            Assert-KdjPackage $destination $tag
        } else {
            Install-KdjRelease $tag $destination
        }
        Set-KdjRelease $destination
        Write-Host "KDJ $tag is active in $destination."
        if (-not $Update) { Add-KdjPath }
    } finally {
        $lock.Dispose()
    }
} @args
