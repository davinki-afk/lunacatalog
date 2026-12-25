; Compile with Inno Setup 5.6.1 Unicode to retain Windows XP support.
; The installer kit already contains the payload under bin\installer-files.
#define AppName "LunaCatalog"
#define AppVersion "1.6"
#define AppPublisher "Nordy"
#define AppExe "LunaCatalog.exe"
#define CurlDll "libcurl.dll"
#ifndef PayloadDir
  #define PayloadDir "..\bin\installer-files"
#endif

#if !FileExists(PayloadDir + "\" + AppExe)
  #error Missing installer payload. See README.md.
#endif
#if !FileExists(PayloadDir + "\" + CurlDll)
  #error Missing x86 libcurl.dll in the installer payload.
#endif

[Setup]
AppId=LunaCatalog
AppName={#AppName}
AppVersion={#AppVersion}
AppPublisher={#AppPublisher}
VersionInfoVersion=1.6.0.0
VersionInfoCompany={#AppPublisher}
DefaultDirName={pf}\{#AppName}
DisableProgramGroupPage=yes
MinVersion=5.1
PrivilegesRequired=admin
UninstallDisplayIcon={app}\{#AppExe}
SetupIconFile=..\LunaCat.ico
DisableWelcomePage=no
WizardImageFile=wizard_lunacatalog.bmp
WizardSmallImageFile=mini_lunacatalog.bmp
OutputDir=..\bin
OutputBaseFilename=LunaCatalog-XP-x86-Setup
Compression=lzma
SolidCompression=yes

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"
Name: "russian"; MessagesFile: "compiler:Languages\Russian.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"

[Files]
Source: "{#PayloadDir}\{#AppExe}"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\{#CurlDll}"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\cacert.pem"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\LunaCatalog-ru.chm"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\LunaCatalog-en.chm"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\LunaCatalog-uk.chm"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\LunaCatalog-be.chm"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\LunaCatalog-kk.chm"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\README.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\README.ru.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\legal\*"; DestDir: "{app}\legal"; Flags: ignoreversion recursesubdirs
Source: "{#PayloadDir}\patch\*"; DestDir: "{app}\patch"; Flags: ignoreversion recursesubdirs

[InstallDelete]
Type: files; Name: "{app}\curl.exe"
; Preserve existing CA bundles because they may be selected in the Server settings.
Type: files; Name: "{commonprograms}\{#AppName}\{#AppName}.lnk"
Type: dirifempty; Name: "{commonprograms}\{#AppName}"

[Icons]
; XP displays shortcuts in this folder with Windows Catalog, above the Programs folders.
Name: "{commonstartmenu}\{#AppName}"; Filename: "{app}\{#AppExe}"; WorkingDir: "{app}"; OnlyBelowVersion: 6.0
Name: "{commonprograms}\{#AppName}"; Filename: "{app}\{#AppExe}"; WorkingDir: "{app}"; MinVersion: 6.0
Name: "{commondesktop}\{#AppName}"; Filename: "{app}\{#AppExe}"; WorkingDir: "{app}"; Tasks: desktopicon

[Run]
Filename: "{app}\{#AppExe}"; Description: "{cm:LaunchProgram,{#AppName}}"; WorkingDir: "{app}"; Flags: nowait postinstall skipifsilent runasoriginaluser
