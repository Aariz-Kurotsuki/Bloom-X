!define APP_NAME "BloomX"
!define APP_VERSION "1.5.1.0"
!define APP_PUBLISHER "BloomX Project"
!define APP_URL "https://github.com/Aariz-Kurotsuki/Bloom-X"
!define INSTALL_DIR "$PROGRAMFILES64\BloomX"

Name "${APP_NAME} ${APP_VERSION}"
OutFile "BloomX-1.0.0-Setup.exe"
InstallDir "${INSTALL_DIR}"
InstallDirRegKey HKLM "Software\BloomX" "Install_Dir"
RequestExecutionLevel admin
SetCompressor /SOLID lzma

!include "MUI2.nsh"
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

Section "BloomX" SecMain
    SetOutPath "$INSTDIR"

    ; Binary
    File "bloomx.exe"

    ; Stdlib
    SetOutPath "$INSTDIR\stdlib"
    File /r "..\..\bloomx\stdlib\*.*"

    ; Icon
    SetOutPath "$INSTDIR\assets"
    File "..\..\bloomx\assets\icons\text-x-bloomx-256.png"

    ; Add to system PATH
    EnVar::AddValue "PATH" "$INSTDIR"
    
    ; Set stdlib env var
    WriteRegExpandStr HKLM "SYSTEM\CurrentControlSet\Control\Session Manager\Environment" \
        "BLOOMX_STDLIB" "$INSTDIR\stdlib"

    ; Write uninstaller
    WriteUninstaller "$INSTDIR\uninstall.exe"

    ; Add to Add/Remove Programs
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\BloomX" \
        "DisplayName" "BloomX Programming Language"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\BloomX" \
        "UninstallString" "$INSTDIR\uninstall.exe"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\BloomX" \
        "DisplayVersion" "${APP_VERSION}"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\BloomX" \
        "Publisher" "${APP_PUBLISHER}"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\BloomX" \
        "URLInfoAbout" "${APP_URL}"
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\BloomX" \
        "NoModify" 1

    ; File association for .bx files
    WriteRegStr HKCR ".bx" "" "BloomXScript"
    WriteRegStr HKCR "BloomXScript" "" "BloomX Script"
    WriteRegStr HKCR "BloomXScript\DefaultIcon" "" "$INSTDIR\assets\text-x-bloomx-256.png"
    WriteRegStr HKCR "BloomXScript\shell\open\command" "" \
        '"$INSTDIR\bloomx.exe" "%1"'

    ; Start Menu shortcut
    CreateDirectory "$SMPROGRAMS\BloomX"
    CreateShortcut "$SMPROGRAMS\BloomX\BloomX REPL.lnk" "$INSTDIR\bloomx.exe"
    CreateShortcut "$SMPROGRAMS\BloomX\Uninstall BloomX.lnk" "$INSTDIR\uninstall.exe"
SectionEnd

Section "Uninstall"
    ; Remove from PATH
    EnVar::DeleteValue "PATH" "$INSTDIR"
    
    ; Remove registry entries
    DeleteRegKey HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\BloomX"
    DeleteRegKey HKLM "Software\BloomX"
    DeleteRegKey HKCR ".bx"
    DeleteRegKey HKCR "BloomXScript"
    DeleteRegValue HKLM "SYSTEM\CurrentControlSet\Control\Session Manager\Environment" \
        "BLOOMX_STDLIB"

    ; Remove files
    RMDir /r "$INSTDIR"
    RMDir /r "$SMPROGRAMS\BloomX"
SectionEnd
