<#
.SYNOPSIS
    Verify Sunshine setup transitions on a disposable AMD64 GitHub-hosted runner.
#>
$ErrorActionPreference = 'Stop'
if ($env:RUNNER_ENVIRONMENT -ne 'github-hosted' -or $env:RUNNER_ARCH -ne 'X64') {
    throw 'This test installs and removes Sunshine on a disposable x64 runner.'
}

$installer = '.\Sunshine-Windows-installer.exe'
$installed = "$env:ProgramFiles\Sunshine\sunshine.exe"
$version = (Get-Item $installer).VersionInfo.FileVersionRaw

function Invoke-Setup {
    param([string]$File, [string[]]$Arguments, [string]$Log, [int]$ExpectedExitCode = 0)

    $process = Start-Process -FilePath $File -ArgumentList $Arguments -Wait -PassThru -WindowStyle Hidden
    if ($process.ExitCode -ne $ExpectedExitCode) {
        Get-Content -Path $Log -Tail 100 -ErrorAction SilentlyContinue
        throw "$File returned $($process.ExitCode), expected $ExpectedExitCode"
    }
}

function Get-SunshineRegistration {
    $uninstall = 'Microsoft\Windows\CurrentVersion\Uninstall\*'
    Get-ItemProperty "HKLM:\SOFTWARE\$uninstall", "HKLM:\SOFTWARE\WOW6432Node\$uninstall" |
        Where-Object { $_.DisplayName -eq 'Sunshine' -and $_.SystemComponent -ne 1 }
}

function Assert-SunshineInstalled {
    param([version]$ExpectedVersion)

    $entries = @(Get-SunshineRegistration)
    if ($entries.Count -ne 1 -or $entries[0].DisplayVersion -ne $ExpectedVersion.ToString()) {
        throw "Expected one visible Sunshine $ExpectedVersion registration, found $($entries.DisplayVersion)"
    }
    if ((Get-Item $installed).VersionInfo.FileVersionRaw -ne $ExpectedVersion) {
        throw "The installed sunshine.exe does not match $ExpectedVersion"
    }
}

# Use the same released AMD64 package first as a standalone MSI and then inside a newer bundle.
$url = 'https://github.com/SunshineStream/Sunshine/releases/download/v2026.914.233613/Sunshine-Windows-AMD64-installer.msi'
Invoke-WebRequest -Uri $url -OutFile release.msi
if ((Get-FileHash release.msi).Hash -ne '1D7FED8BEECD5889DC7FF14CF9F42D6D38F37C3066C13C6C2A5F4E91847E0CCF') {
    throw 'Unexpected release MSI hash'
}
[xml]$bundle = Get-Content packages/sunshine-bundle.wxs -Raw
$bundle.Wix.Bundle.Version = '2026.914.2336.13'
$amd64 = $bundle.Wix.Bundle.Chain.MsiPackage | Where-Object Id -eq 'SunshineAMD64'
$amd64.SourceFile = 'release.msi'
$bundle.Save("$PWD\release.wxs")
.\.wix\wix.exe build -arch x86 -ext WixToolset.Bal.wixext -b cmake-build-setup/Release release.wxs -o release.exe
if ($LASTEXITCODE) { exit $LASTEXITCODE }

foreach ($source in 'msi', 'exe') {
    if ($source -eq 'msi') {
        Invoke-Setup -File msiexec.exe -Arguments @('/i', 'release.msi', '/qn', '/norestart', '/l*v', 'msi.log') -Log 'msi.log'
    } else {
        Invoke-Setup -File .\release.exe -Arguments @('-quiet', '-norestart', '-log', 'release.log') -Log 'release.log'
        Assert-SunshineInstalled -ExpectedVersion $bundle.Wix.Bundle.Version
    }
    if ((Get-Item $installed).VersionInfo.FileVersionRaw -le $version) {
        throw 'The release executable must be newer than the PR build'
    }

    # A quiet upgrade must preserve the startup type selected in Windows Services.
    $startupType = if ($source -eq 'msi') { 'Manual' } else { 'Disabled' }
    Set-Service -Name SunshineService -StartupType $startupType
    Invoke-Setup -File $installer -Arguments @('-quiet', '-norestart', '-log', 'install.log') -Log 'install.log'
    Assert-SunshineInstalled -ExpectedVersion $version
    $actualStartupType = (Get-Service -Name SunshineService).StartType
    if ($actualStartupType -ne $startupType) {
        throw "Expected SunshineService startup type $startupType after quiet setup, found $actualStartupType"
    }

    # A second setup must stop before detection, even when the same bundle is installed.
    $guardName = 'Global\SunshineSetup-863ACB3E-6886-44FD-81B7-CBEEDB93B3C1'
    $created = $false
    if ($source -eq 'exe') {
        # Simulate another account's guard. CreateMutexW requests full access to an existing mutex.
        $security = [Security.AccessControl.MutexSecurity]::new()
        $security.AddAccessRule([Security.AccessControl.MutexAccessRule]::new(
            [Security.Principal.WindowsIdentity]::GetCurrent().User, 'Synchronize', 'Allow'
        ))
        $guard = [Threading.MutexAcl]::Create($false, $guardName, [ref]$created, $security)
    } else {
        $guard = [Threading.Mutex]::new($false, $guardName, [ref]$created)
    }
    try {
        if (-not $created) {
            throw 'An existing setup mutex prevented the test from creating its guard'
        }
        Invoke-Setup -File $installer -Arguments @('-quiet', '-log', 'overlap.log') -Log 'overlap.log' -ExpectedExitCode 1618
        if (Select-String -Path overlap.log -SimpleMatch 'Detect begin') {
            throw 'The second setup reached detection'
        }
        # Burn can run detection again during elevated cleanup. i014 confirms the explicit opt-out.
        if (-not (Select-String -Path overlap.log -SimpleMatch 'i014:')) {
            throw 'The second setup did not skip automatic bundle cleanup'
        }
    } finally {
        $guard.Dispose()
    }
    Assert-SunshineInstalled -ExpectedVersion $version

    Invoke-Setup -File $installer -Arguments @('-quiet', '-uninstall', '-norestart', '-log', 'uninstall.log') -Log 'uninstall.log'
    if ((Test-Path $installed) -or (Get-SunshineRegistration)) {
        throw 'Uninstall left the Sunshine executable or a visible registration behind'
    }
}
