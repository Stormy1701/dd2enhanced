; Inno Setup script for Destruction Derby 2 - Recompiled.
; Built by tools/release.ps1, which passes the version, the staged files and
; the GitHub repository:
;   ISCC /DAppVersion=0.1.1 /DStageDir=..\build\stage /DOutputDir=..\build\dist /DRepo=owner/name dd2recomp.iss
;
; Per-user install (no administrator rights) to %LOCALAPPDATA%\Programs\DD2 Recomp,
; so the game can keep dd2recomp.ini, saves and screenshots next to itself.
; Running a newer setup over an installed copy updates it in place (same
; AppId); the launcher's "Download and install" runs it with /SILENT.
; The settings file, saves, screenshots and logs are never installed, so an
; update or the uninstaller leaves them where they are.

#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif
#ifndef StageDir
  #define StageDir "..\build\stage"
#endif
#ifndef OutputDir
  #define OutputDir "..\build\dist"
#endif
#ifndef Repo
  #define Repo "Stormy1701/dd2enhanced"
#endif
#define AppName "Destruction Derby 2 - Recompiled"
#define AppExe "dd2recomp.exe"

[Setup]
AppId={{6F1C2B7E-4D5A-4C8E-9B3F-DD2DD2C0FFEE}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
AppPublisher=DD2 Recomp contributors
AppPublisherURL=https://github.com/{#Repo}
AppSupportURL=https://github.com/{#Repo}/issues
AppUpdatesURL=https://github.com/{#Repo}/releases
AppComments=Unofficial fan project. Contains no game data: it runs from your own disc image.
VersionInfoVersion={#AppVersion}
VersionInfoProductName={#AppName}
VersionInfoDescription={#AppName} Setup
PrivilegesRequired=lowest
DefaultDirName={autopf}\DD2 Recomp
DefaultGroupName={#AppName}
DisableProgramGroupPage=yes
UsePreviousAppDir=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
OutputDir={#OutputDir}
OutputBaseFilename=dd2recomp-{#AppVersion}-setup
SetupIconFile=..\runtime\dd2recomp.ico
UninstallDisplayIcon={app}\{#AppExe}
UninstallDisplayName={#AppName}
InfoBeforeFile={#StageDir}\README.txt
WizardStyle=modern dynamic
Compression=lzma2/max
SolidCompression=yes
CloseApplications=yes
RestartApplications=no
SetupLogging=yes

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "{#StageDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autoprograms}\{#AppName}"; Filename: "{app}\{#AppExe}"; WorkingDir: "{app}"
Name: "{autoprograms}\{#AppName} (settings)"; Filename: "{app}\{#AppExe}"; Parameters: "--launcher"; WorkingDir: "{app}"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\{#AppExe}"; WorkingDir: "{app}"; Tasks: desktopicon

[Run]
; also runs after a silent update, so the game comes back by itself
Filename: "{app}\{#AppExe}"; WorkingDir: "{app}"; Description: "{cm:LaunchProgram,{#AppName}}"; Flags: nowait postinstall

[UninstallDelete]
; only what the program makes on its own; settings and saves stay
Type: files; Name: "{app}\dd2recomp.log"
