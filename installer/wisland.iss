[Setup]
AppId={{AC875173-B628-420D-9BD5-CE4CA81AF3F9}
AppName=Wisland
AppVersion=0.6.1
AppPublisher=Wisland
AppPublisherURL=https://github.com/Railsmon/wisland-moss
AppSupportURL=https://github.com/Railsmon/wisland-moss
AppUpdatesURL=https://github.com/Railsmon/wisland-moss/releases
DefaultDirName={localappdata}\Programs\Wisland
DefaultGroupName=Wisland
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
OutputDir=D:\wisland-cpp\dist
OutputBaseFilename=wsl-moss-0.6.1-windows-x64-setup
SetupIconFile=D:\wisland-cpp\src\app.ico
UninstallDisplayIcon={app}\runtime\灵动moss.exe
UninstallDisplayName=Wisland
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
CloseApplications=yes
RestartApplications=no
AppMutex=WislandCpp.SingleInstance
AllowNoIcons=yes
SetupLogging=yes
VersionInfoVersion=0.6.1.0
VersionInfoTextVersion=0.6.1
VersionInfoProductVersion=0.6.1.0
VersionInfoProductName=灵动moss
VersionInfoCompany=Wisland
VersionInfoDescription=灵动moss 0.6.1 安装程序

[Languages]
Name: "chinese"; MessagesFile: "compiler:Languages\ChineseSimplified.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "D:\wisland-cpp\build\WislandCpp.exe"; DestDir: "{app}\runtime"; DestName: "灵动moss.exe"; Flags: ignoreversion
Source: "D:\wisland-cpp\installer\payload\msvcp140.dll"; DestDir: "{app}\runtime"; Flags: ignoreversion
Source: "D:\wisland-cpp\installer\payload\vcruntime140.dll"; DestDir: "{app}\runtime"; Flags: ignoreversion
Source: "D:\wisland-cpp\installer\payload\vcruntime140_1.dll"; DestDir: "{app}\runtime"; Flags: ignoreversion
Source: "D:\wisland-cpp\installer\README.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "D:\wisland-cpp\installer\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "D:\wisland-cpp\installer\version.txt"; DestDir: "{app}"; Flags: ignoreversion

[InstallDelete]
; 升级旧 Python 版本时清理遗留源码与 Python 运行时；保留 config.json、config.example.json、data、models 和可选运行时组件
Type: files; Name: "{app}\run.pyw"
Type: files; Name: "{app}\main.py"
Type: files; Name: "{app}\requirements.txt"
Type: files; Name: "{app}\CHANGED_FILES.txt"
Type: files; Name: "{app}\README.md"
Type: files; Name: "{app}\CHANGELOG.md"
Type: filesandordirs; Name: "{app}\wisland"
Type: filesandordirs; Name: "{app}\scripts"
Type: filesandordirs; Name: "{app}\__pycache__"
Type: files; Name: "{app}\runtime\run.pyw"
Type: files; Name: "{app}\runtime\main.py"
Type: files; Name: "{app}\runtime\python*.exe"
Type: files; Name: "{app}\runtime\python*.dll"
Type: files; Name: "{app}\runtime\python*.pth"
Type: files; Name: "{app}\runtime\python*.zip"
Type: files; Name: "{app}\runtime\pyvenv.cfg"
Type: files; Name: "{app}\runtime\*.pyd"
Type: filesandordirs; Name: "{app}\runtime\Lib"
Type: filesandordirs; Name: "{app}\runtime\wisland"
Type: filesandordirs; Name: "{app}\runtime\scripts"
Type: filesandordirs; Name: "{app}\runtime\__pycache__"

[Icons]
Name: "{userprograms}\灵动moss"; Filename: "{app}\runtime\灵动moss.exe"; WorkingDir: "{app}"; IconFilename: "{app}\runtime\灵动moss.exe"; Comment: "灵动moss"
Name: "{userdesktop}\灵动moss"; Filename: "{app}\runtime\灵动moss.exe"; WorkingDir: "{app}"; IconFilename: "{app}\runtime\灵动moss.exe"; Comment: "灵动moss"; Tasks: desktopicon

[Run]
Filename: "{app}\runtime\灵动moss.exe"; Description: "{cm:LaunchProgram,灵动moss}"; Flags: nowait postinstall skipifsilent

[CustomMessages]
CreateDesktopIcon=创建桌面快捷方式(&D)
AdditionalIcons=附加快捷方式：
LaunchProgram=立即运行 %1