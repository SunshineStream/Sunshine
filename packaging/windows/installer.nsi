# A single offline download for both native WiX packages. Windows Installer
# still owns elevation, feature selection, upgrades and uninstallation.
Target x86-unicode
RequestExecutionLevel user
ManifestSupportedOS all
Name "Sunshine"
Icon "sunshine.ico"
OutFile "Sunshine-Windows-installer.exe"
AutoCloseWindow true
SetCompress off

!include "LogicLib.nsh"
!include "x64.nsh"

Section
  InitPluginsDir
  SetOutPath "$PLUGINSDIR"

  # Choose the native CPU even when Windows emulates the x86 launcher.
  ${If} ${IsNativeARM64}
    File "packages\Sunshine-Windows-ARM64-installer.msi"
    StrCpy $0 "$PLUGINSDIR\Sunshine-Windows-ARM64-installer.msi"
  ${ElseIf} ${IsNativeAMD64}
    File "packages\Sunshine-Windows-AMD64-installer.msi"
    StrCpy $0 "$PLUGINSDIR\Sunshine-Windows-AMD64-installer.msi"
  ${Else}
    MessageBox MB_OK|MB_ICONSTOP "Sunshine requires AMD64 or ARM64 Windows." /SD IDOK
    SetErrorLevel 1633
    Quit
  ${EndIf}

  StrCpy $1 ""
  ${If} ${Silent}
    StrCpy $1 "/quiet /norestart"
  ${EndIf}

  # Wait for msiexec before NSIS cleans up its temporary directory.
  HideWindow
  ClearErrors
  ExecWait '"$SYSDIR\msiexec.exe" /i "$0" $1' $2
  ${If} ${Errors}
    MessageBox MB_OK|MB_ICONSTOP "Could not start Windows Installer." /SD IDOK
    SetErrorLevel 1603
  ${Else}
    SetErrorLevel $2
  ${EndIf}
SectionEnd
