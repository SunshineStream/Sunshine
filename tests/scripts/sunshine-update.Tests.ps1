BeforeAll {
    $script:updater = Join-Path $PSScriptRoot '..\..\src_assets\windows\misc\sunshine-update.ps1'
}

Describe 'Windows release updater' {
    BeforeAll {
        $script:originalLocalAppData = $env:LOCALAPPDATA
        $env:LOCALAPPDATA = $TestDrive
    }

    AfterAll {
        $env:LOCALAPPDATA = $script:originalLocalAppData
    }

    BeforeEach {
        $tag = 'v2026.101.10'
        $name = 'Sunshine-Windows-installer.exe'
        $sample = Join-Path $TestDrive 'bundle'
        Set-Content -LiteralPath $sample -Value 'test bundle'
        $asset = @{
            name = $name
            digest = "sha256:$((Get-FileHash -LiteralPath $sample).Hash.ToLowerInvariant())"
            browser_download_url = 'https://example.invalid/untrusted.exe'
        }
        $release = @{ tag_name = $tag; draft = $false; assets = @($asset) }
        $state = @{ path = $null; signature = 'Valid'; code = 0 }
        Mock Invoke-RestMethod { $release }
        Mock Invoke-WebRequest {
            $state.path = $OutFile
            Copy-Item -LiteralPath $sample -Destination $OutFile
        }
        Mock Get-AuthenticodeSignature { @{ Status = $state.signature } }
        Mock Start-Process { @{ ExitCode = $state.code } }
    }

    It 'downloads only the selected bundle and waits for setup without restarting' {
        & $script:updater -Tag $tag
        Should -Invoke Invoke-RestMethod -Times 1 -Exactly -ParameterFilter {
            $Uri -eq "https://api.github.com/repos/SunshineStream/Sunshine/releases/tags/$tag"
        }
        Should -Invoke Invoke-WebRequest -Times 1 -Exactly -ParameterFilter {
            $Uri -eq "https://github.com/SunshineStream/Sunshine/releases/download/$tag/$name"
        }
        Should -Invoke Get-AuthenticodeSignature -Times 1 -Exactly -ParameterFilter {
            $LiteralPath -eq $state.path
        }
        Should -Invoke Start-Process -Times 1 -Exactly -ParameterFilter {
            $FilePath -eq $state.path -and ($ArgumentList -join ' ') -eq '-quiet -norestart' -and $Wait -and $PassThru
        }
        Test-Path -LiteralPath (Split-Path $state.path) | Should -BeFalse
    }

    It 'rejects a malformed tag before making a request' {
        { & $script:updater -Tag 'v1.2.3/extra' } | Should -Throw
        Should -Invoke Invoke-RestMethod -Times 0
    }

    It 'rejects a different release, a missing bundle or a missing digest before downloading' {
        $release.tag_name = 'v2026.101.11'
        { & $script:updater -Tag $tag } | Should -Throw '*No verifiable*'
        $release.tag_name = $tag
        $asset.name = 'Sunshine-Windows-AMD64-installer.msi'
        { & $script:updater -Tag $tag } | Should -Throw '*No verifiable*'
        $asset.name = $name
        $asset.digest = $null
        { & $script:updater -Tag $tag } | Should -Throw '*No verifiable*'
        Should -Invoke Invoke-WebRequest -Times 0
    }

    It 'cleans up an interrupted download without launching setup' {
        Mock Invoke-WebRequest {
            $state.path = $OutFile
            Set-Content -LiteralPath $OutFile -Value 'partial'
            throw 'download interrupted'
        }
        { & $script:updater -Tag $tag } | Should -Throw '*download interrupted*'
        Should -Invoke Start-Process -Times 0
        Test-Path -LiteralPath (Split-Path $state.path) | Should -BeFalse
    }

    It 'rejects altered bytes and cleans up' {
        Add-Content -LiteralPath $sample -Value 'tampered'
        { & $script:updater -Tag $tag } | Should -Throw '*Incorrect installer digest*'
        Should -Invoke Start-Process -Times 0
        Test-Path -LiteralPath $state.path | Should -BeFalse
    }

    It 'rejects an unsigned bundle and cleans up' {
        $state.signature = 'NotSigned'
        { & $script:updater -Tag $tag } | Should -Throw '*Invalid installer signature*'
        Should -Invoke Start-Process -Times 0
        Test-Path -LiteralPath $state.path | Should -BeFalse
    }

    It 'accepts a deferred reboot and reports a setup failure' {
        $state.code = 3010
        { & $script:updater -Tag $tag } | Should -Not -Throw
        $state.code = 1618
        { & $script:updater -Tag $tag } | Should -Throw '*1618*'
        Test-Path -LiteralPath $state.path | Should -BeFalse
    }
}
