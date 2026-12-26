; DesktopWater 桌面粒子水 - Inno Setup 6 install script.
; Build:  ISCC.exe installer\DesktopWater.iss   (run build.bat first)
; Per-user install ({localappdata}\Programs) so the app can write its
; DesktopWater.state snapshot next to the exe without elevation.

#define MyAppName "DesktopWater 桌面粒子水"
#define MyAppVersion "1.0.0"
#define MyAppPublisher "QizhongGuipiaopiao"
#define MyAppURL "https://github.com/QizhongGuipiaopiao/desktop-water"
#define MyAppExeName "DesktopWater.exe"

[Setup]
AppId={{A3C9E7B2-5F14-4D68-9E21-7C3B8F0A6D52}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName={#MyAppName} {#MyAppVersion}
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}
AppUpdatesURL={#MyAppURL}/releases
DefaultDirName={localappdata}\Programs\DesktopWater
DefaultGroupName={#MyAppName}
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
OutputDir=Output
OutputBaseFilename=DesktopWater-Setup-{#MyAppVersion}
SetupIconFile=..\src\app.ico
UninstallDisplayIcon={app}\{#MyAppExeName}
UninstallDisplayName={#MyAppName}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
VersionInfoVersion={#MyAppVersion}
VersionInfoCompany={#MyAppPublisher}
VersionInfoDescription={#MyAppName} 安装程序
VersionInfoProductName={#MyAppName}
CloseApplications=no

[Languages]
Name: "chs"; MessagesFile: "compiler:Languages\ChineseSimplified.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"
Name: "startup"; Description: "开机自动启动桌面水"; GroupDescription: "其他选项:"; Flags: unchecked

[Files]
Source: "..\build\DesktopWater.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\build\*.spv"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\rect_test.obj"; DestDir: "{app}\samples"; Flags: ignoreversion
Source: "..\rect_test.mtl"; DestDir: "{app}\samples"; Flags: ignoreversion

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"
Name: "{group}\卸载 {#MyAppName}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Tasks: desktopicon
Name: "{userstartup}\DesktopWater"; Filename: "{app}\{#MyAppExeName}"; Tasks: startup

[Run]
Filename: "{app}\{#MyAppExeName}"; Description: "{cm:LaunchProgram,{#MyAppName}}"; Flags: nowait postinstall skipifsilent

[Code]
// the overlay keeps a single-instance mutex and holds its exe open,
// so stop any running copy before overwriting / removing files
procedure CurStepChanged(CurStep: TSetupStep);
var
  R: Integer;
begin
  if CurStep = ssInstall then
    Exec('taskkill.exe', '/IM {#MyAppExeName} /F', '', SW_HIDE, ewWaitUntilTerminated, R);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  R: Integer;
begin
  if CurUninstallStep = usUninstall then
    Exec('taskkill.exe', '/IM {#MyAppExeName} /F', '', SW_HIDE, ewWaitUntilTerminated, R);
end;