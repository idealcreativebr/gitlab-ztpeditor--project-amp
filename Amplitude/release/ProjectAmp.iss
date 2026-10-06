; Project Amp's installer (Inno Setup 7). Built by make_release.ps1 -Installer, which passes
; SourceDir (the assembled package folder), AppVersion and OutputDir; the defaults below let it
; build from this folder too. Installs per user by default (no administrator prompt; a dialog
; offers all users). Saves and settings live in %APPDATA%\Project Amp and survive an uninstall -
; an installed copy has no userdata folder beside the exe (ps2disc::userDataDirectory).

#ifndef AppVersion
  #define AppVersion "1.0.0"
#endif
; An optional label (make_release.ps1 -Label RC2): shown in the version text and the file name;
; the version resource keeps the plain numbers.
#ifndef AppLabel
  #define AppLabel ""
#endif
#if AppLabel == ""
  #define DisplayVersion AppVersion
  #define FileVersion AppVersion
#else
  #define DisplayVersion AppVersion + " " + AppLabel
  #define FileVersion AppVersion + "-" + AppLabel
#endif
#ifndef SourceDir
  #define SourceDir "..\dist\Project-Amp"
#endif
#ifndef OutputDir
  #define OutputDir "..\dist"
#endif
#define AppName "Project Amp"
#define AppExe "ProjectAmp.exe"

[Setup]
AppId={{6A7B12B6-B6A2-49F3-B152-BE6E9C19B281}
AppName={#AppName}
AppVersion={#DisplayVersion}
AppVerName={#AppName} {#DisplayVersion}
AppPublisher=Project Amp
AppComments=Amplitude (PlayStation 2) recompiled for PC. Needs your own copy of the game.
DefaultDirName={autopf}\{#AppName}
DefaultGroupName={#AppName}
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
OutputDir={#OutputDir}
OutputBaseFilename=Project-Amp-{#FileVersion}-Setup
SetupIconFile=..\..\ps2xRuntime\resources\app.ico
UninstallDisplayIcon={app}\{#AppExe}
UninstallDisplayName={#AppName}
InfoBeforeFile=installer_notice.txt
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
VersionInfoVersion={#AppVersion}.0
VersionInfoProductName={#AppName}
VersionInfoDescription={#AppName} Setup

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
; Everything in the package except a userdata folder (that one makes a copy portable).
Source: "{#SourceDir}\*"; DestDir: "{app}"; Excludes: "\userdata,\captures"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autoprograms}\{#AppName}"; Filename: "{app}\{#AppExe}"
Name: "{autoprograms}\{#AppName} (diagnostics)"; Filename: "{app}\{#AppExe}"; Parameters: "--diagnostics"; Comment: "Starts {#AppName} writing a performance report (project-amp-perf.txt)"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\{#AppExe}"; Tasks: desktopicon

[Run]
Filename: "{app}\{#AppExe}"; Description: "{cm:LaunchProgram,{#AppName}}"; Flags: nowait postinstall skipifsilent
Filename: "{app}\README.txt"; Description: "Read the README"; Flags: postinstall shellexec skipifsilent unchecked
