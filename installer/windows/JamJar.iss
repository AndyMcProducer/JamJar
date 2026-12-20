; JamJar Windows installer (Inno Setup 6).
;
; Installs the standalone app into Program Files and the VST3 plugin into the
; system-wide VST3 folder (Common Files\VST3), where every DAW looks for it.
; Each part is an optional component on the "Select Components" page.
;
; Build it from the repository root after staging the files:
;   ISCC.exe /DAppVersion=0.1.1 /DAppDir=<dir> /DVst3Dir=<dir> installer\windows\JamJar.iss
; AppDir is the portable app folder (JamJar.exe, web\, OpenSSL DLLs);
; Vst3Dir holds the JamJar.vst3 bundle. Relative paths resolve from this file.

#ifndef AppVersion
  #define AppVersion "0.1.1"
#endif
#ifndef AppDir
  #define AppDir "..\..\dist\JamJar-portable"
#endif
#ifndef Vst3Dir
  #define Vst3Dir "..\..\dist\JamJar-vst3"
#endif
#ifndef OutputDir
  #define OutputDir "..\..\dist"
#endif

[Setup]
AppId={{6F3C2B1E-7A4D-4E8B-9C21-5D0A7E3B9F14}
AppName=JamJar
AppVersion={#AppVersion}
AppVerName=JamJar {#AppVersion}
AppPublisher=JamJar
DefaultDirName={autopf}\JamJar
DefaultGroupName=JamJar
DisableProgramGroupPage=yes
OutputDir={#OutputDir}
OutputBaseFilename=JamJar-{#AppVersion}-windows-x64-setup
SetupIconFile=..\..\assets\JamJar.ico
UninstallDisplayIcon={app}\JamJar.exe
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; The VST3 folder is under Common Files, which needs admin rights.
PrivilegesRequired=admin

[Types]
Name: "full"; Description: "App and VST3 plugin"
Name: "app"; Description: "App only"
Name: "custom"; Description: "Custom"; Flags: iscustom

[Components]
Name: "app"; Description: "JamJar app"; Types: full app custom
Name: "vst3"; Description: "JamJar VST3 plugin (installs to Common Files\VST3)"; Types: full custom

[Tasks]
Name: "desktopicon"; Description: "Create a desktop shortcut"; Components: app; Flags: unchecked

[Files]
Source: "{#AppDir}\*"; DestDir: "{app}"; Components: app; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#Vst3Dir}\JamJar.vst3\*"; DestDir: "{commoncf64}\VST3\JamJar.vst3"; Components: vst3; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\JamJar"; Filename: "{app}\JamJar.exe"; Components: app
Name: "{group}\Uninstall JamJar"; Filename: "{uninstallexe}"
Name: "{autodesktop}\JamJar"; Filename: "{app}\JamJar.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\JamJar.exe"; Description: "Launch JamJar"; Components: app; Flags: nowait postinstall skipifsilent

[UninstallDelete]
Type: filesandordirs; Name: "{commoncf64}\VST3\JamJar.vst3"
