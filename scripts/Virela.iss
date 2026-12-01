[Setup]
AppId={{FBD616EA-C282-42DA-A99C-C738ED498113}
AppName=Virela
AppVersion={#AppVersion}
AppPublisher=Virela
AppPublisherURL=https://github.com/KeepSmilelll/Virela
DefaultDirName={localappdata}\Programs\Virela
DisableProgramGroupPage=yes
UninstallDisplayIcon={app}\Virela.exe
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
OutputDir=..\dist
OutputBaseFilename=Virela-x64-setup
SetupIconFile=..\resources\virela.ico
Compression=lzma2
SolidCompression=yes
VersionInfoVersion={#AppVersion}
WizardStyle=modern

[Files]
Source: "..\dist\Virela\*"; DestDir: "{app}"; Excludes: "\NeteaseCloudMusicApi\*,\MetingApi\*,\*.js,\*.mjs"; Flags: ignoreversion recursesubdirs

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; Flags: unchecked

[Icons]
Name: "{autoprograms}\Virela"; Filename: "{app}\Virela.exe"; WorkingDir: "{app}"
Name: "{autodesktop}\Virela"; Filename: "{app}\Virela.exe"; WorkingDir: "{app}"; Tasks: desktopicon

[Run]
Filename: "{app}\Virela.exe"; Description: "{cm:LaunchProgram,Virela}"; Flags: nowait postinstall skipifsilent
