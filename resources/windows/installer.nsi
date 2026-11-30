Unicode True
!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "x64.nsh"
Name "pbFiler ${APP_VERSION}"
OutFile "${OUTPUT_FILE}"
InstallDir "$LOCALAPPDATA\Programs\pbFiler"
InstallDirRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\pbFiler" "InstallLocation"
RequestExecutionLevel user
SetFont "Segoe UI" 10
SetCompressor /SOLID lzma
VIProductVersion "${APP_VERSION}.0"
VIAddVersionKey /LANG=1033 "ProductName" "pbFiler"
VIAddVersionKey /LANG=1033 "FileDescription" "pbFiler Setup"
VIAddVersionKey /LANG=1033 "FileVersion" "${APP_VERSION}"
VIAddVersionKey /LANG=1033 "ProductVersion" "${APP_VERSION}"
VIAddVersionKey /LANG=1033 "LegalCopyright" "pbTechLab"
!define MUI_ICON "${SOURCE_ROOT}\resources\app_icon\pbfiler.ico"
!define MUI_UNICON "${SOURCE_ROOT}\resources\app_icon\pbfiler.ico"
!define MUI_ABORTWARNING
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "${SOURCE_ROOT}\LICENSE"
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"
!insertmacro MUI_LANGUAGE "Japanese"

Function .onInit
    ${IfNot} ${RunningX64}
        MessageBox MB_ICONSTOP "pbFiler requires 64-bit Windows."
        Abort
    ${EndIf}
    SetRegView 64
    SetShellVarContext current
FunctionEnd

Function un.onInit
    SetRegView 64
    SetShellVarContext current
FunctionEnd

!macro CheckAppClosed
    IfFileExists "$INSTDIR\pbFiler.exe" 0 ready
retry:
    System::Call 'kernel32::CreateFileW(w "$INSTDIR\pbFiler.exe", i 0x40000000, i 7, p 0, i 3, i 0, p 0) p.r0'
    ${If} $0 == -1
        IfSilent cancelled
        MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "Close pbFiler before continuing.$\r$\n続行する前に pbFiler を終了してください。" IDRETRY retry
cancelled:
        SetErrorLevel 2
        Abort
    ${EndIf}
    System::Call 'kernel32::CloseHandle(p r0)'
ready:
!macroend

Section "pbFiler"
    !insertmacro CheckAppClosed
    SetOverwrite on
    !include "${INSTALL_FILES}"
    ${If} ${FileExists} "$INSTDIR\.pbfiler-portable"
        ClearErrors
        Delete "$INSTDIR\.pbfiler-portable"
        ${If} ${Errors}
            SetErrorLevel 2
            Abort "Could not remove the portable ZIP marker."
        ${EndIf}
    ${EndIf}
    WriteUninstaller "$INSTDIR\Uninstall.exe"
    CreateDirectory "$SMPROGRAMS\pbFiler"
    CreateShortcut "$SMPROGRAMS\pbFiler\pbFiler.lnk" "$INSTDIR\pbFiler.exe"
    CreateShortcut "$SMPROGRAMS\pbFiler\Uninstall pbFiler.lnk" "$INSTDIR\Uninstall.exe"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\pbFiler" "DisplayName" "pbFiler"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\pbFiler" "DisplayVersion" "${APP_VERSION}"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\pbFiler" "Publisher" "pbTechLab"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\pbFiler" "InstallLocation" "$INSTDIR"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\pbFiler" "DisplayIcon" "$INSTDIR\pbFiler.exe"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\pbFiler" "UninstallString" '$\"$INSTDIR\Uninstall.exe$\"'
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\pbFiler" "QuietUninstallString" '$\"$INSTDIR\Uninstall.exe$\" /S'
    WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\pbFiler" "NoModify" 1
    WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\pbFiler" "NoRepair" 1
SectionEnd

Section "Uninstall"
    !insertmacro CheckAppClosed
    ExecWait '$\"$INSTDIR\pbFiler.exe$\" --unregister-default-filer' $0
    ${If} $0 != 0
        IfSilent unregister_failed
        MessageBox MB_ICONSTOP "Could not restore folder associations. Uninstallation has stopped.$\r$\n関連付けを復元できなかったため、アンインストールを中止しました。"
unregister_failed:
        SetErrorLevel 3
        Abort
    ${EndIf}
    !include "${UNINSTALL_FILES}"
    Delete "$INSTDIR\Uninstall.exe"
    Delete "$SMPROGRAMS\pbFiler\pbFiler.lnk"
    Delete "$SMPROGRAMS\pbFiler\Uninstall pbFiler.lnk"
    RMDir "$SMPROGRAMS\pbFiler"
    RMDir "$INSTDIR"
    DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\pbFiler"
SectionEnd
