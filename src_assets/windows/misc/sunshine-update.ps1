<#
.SYNOPSIS
Installs the signed Sunshine bundle for the release selected by the update checker.

.PARAMETER Tag
The exact stable or pre-release tag supplied by Sunshine.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidatePattern('\Av?[0-9]+\.[0-9]+\.[0-9]+\z')]
    [string]$Tag
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$repo = 'SunshineStream/Sunshine'
$name = 'Sunshine-Windows-installer.exe'
$release = Invoke-RestMethod -UseBasicParsing -TimeoutSec 30 -Uri "https://api.github.com/repos/$repo/releases/tags/$Tag"
$asset = @($release.assets | Where-Object { $_.name -ceq $name })
if ($release.tag_name -cne $Tag -or $release.draft -or $asset.Count -ne 1 -or
    $asset[0].digest -notmatch '\Asha256:[0-9a-f]{64}\z') {
    throw "No verifiable Windows installer for Sunshine $Tag."
}

# Use a fresh per-user directory and never execute a URL supplied by release metadata.
$directory = Join-Path $env:LOCALAPPDATA ([IO.Path]::GetRandomFileName())
$installer = Join-Path $directory $name
New-Item -Path $directory -ItemType Directory | Out-Null
try {
    $url = "https://github.com/$repo/releases/download/$Tag/$name"
    Invoke-WebRequest -UseBasicParsing -TimeoutSec 300 -Uri $url -OutFile $installer

    # Hold the file open without write or delete sharing from verification through setup.
    $stream = [IO.File]::OpenRead($installer)
    try {
        $hash = Get-FileHash -InputStream $stream -Algorithm SHA256
        if ("sha256:$($hash.Hash)" -ne $asset[0].digest) {
            throw "Incorrect installer digest for Sunshine $Tag."
        }
        if ((Get-AuthenticodeSignature -LiteralPath $installer).Status -ne 'Valid') {
            throw "Invalid installer signature for Sunshine $Tag."
        }

        $setup = Start-Process -FilePath $installer -ArgumentList '-quiet', '-norestart' -Wait -PassThru
        if ($setup.ExitCode -notin 0, 3010) {
            throw "Sunshine setup failed with exit code $($setup.ExitCode)."
        }
    } finally {
        $stream.Dispose()
    }
} finally {
    [IO.File]::Delete($installer)
    [IO.Directory]::Delete($directory)
}
