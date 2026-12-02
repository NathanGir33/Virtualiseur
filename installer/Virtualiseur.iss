; Installateur de Virtualiseur (Inno Setup 6).
; Compilation : .\build.ps1 -Installer  ->  installer\Output\Virtualiseur-Setup.exe
;
; Installe dist\ dans Program Files (runtime Visual C++ compris), crée les
; raccourcis, active au besoin la fonctionnalité Windows « Plateforme de
; l'hyperviseur Windows » et enregistre le désinstallateur dans les
; Paramètres de Windows. Les machines virtuelles restent dans
; Documents\Virtualiseur\VMs : la désinstallation propose de les supprimer.
;
; Si une version est déjà installée (même AppId), l'installateur passe en
; mise à jour : même dossier et mêmes choix, pages inutiles sautées, machines
; virtuelles et réglages conservés. Une version plus récente installée
; demande confirmation avant d'être remplacée.

#define AppName "Virtualiseur"
#define AppVersion "0.5.0"
#define AppExe "VirtualiseurManager.exe"
; Identifiant de l'application : ne jamais le changer, il relie les versions entre elles.
#define AppGuid "E1D571A7-866A-4604-BA1E-BB4B5E8FC00C"
; Npcap (accès par pont) ne peut pas être redistribué : lien vers son site.
#define NpcapUrl "https://npcap.com/#download"

[Setup]
AppId={{{#AppGuid}}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
AppPublisher={#AppName}
AppComments=Hyperviseur pour Windows construit sur Windows Hypervisor Platform
VersionInfoVersion={#AppVersion}
VersionInfoDescription=Installation de {#AppName}
DefaultDirName={autopf}\{#AppName}
DefaultGroupName={#AppName}
DisableProgramGroupPage=yes
; Program Files et l'activation de la fonctionnalité Windows demandent l'administrateur.
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; Windows 10 version 2004 : WHP complet, y compris sur processeurs AMD.
MinVersion=10.0.19041
OutputDir=Output
OutputBaseFilename=Virtualiseur-Setup
SetupIconFile=..\src\app\VirtualiseurManager\Virtualiseur.ico
UninstallDisplayIcon={app}\{#AppExe}
UninstallDisplayName={#AppName}
Compression=lzma2/ultra64
SolidCompression=yes
WizardStyle=modern
; Ferme le gestionnaire et les VM en cours avant de remplacer ou supprimer les fichiers.
CloseApplications=yes
RestartApplications=no
InfoAfterFile=apres-installation.txt

[Languages]
Name: "french"; MessagesFile: "compiler:Languages\French.isl"

[Tasks]
Name: "desktopicon"; Description: "Créer un raccourci sur le Bureau"; GroupDescription: "Raccourcis :"
Name: "enablewhp"; Description: "Activer la Plateforme de l'hyperviseur Windows (indispensable, redémarrage requis)"; GroupDescription: "Windows :"; Check: not WhpEnabled

[InstallDelete]
; Mise à jour : les bibliothèques et le firmware de la version précédente sont
; tous remplacés ; ceux qu'elle seule utilisait ne doivent pas rester.
Type: files; Name: "{app}\*.dll"
Type: filesandordirs; Name: "{app}\firmware"

[Files]
Source: "..\dist\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "..\README.md"; DestDir: "{app}\docs"; Flags: ignoreversion
Source: "..\docs\run-linux-v1.md"; DestDir: "{app}\docs"; DestName: "guide.md"; Flags: ignoreversion

[Icons]
Name: "{group}\{#AppName}"; Filename: "{app}\{#AppExe}"; Comment: "Gestionnaire de machines virtuelles"
; Un PC neuf n'a pas forcément d'application pour les .md : ouverts dans le Bloc-notes.
Name: "{group}\Guide d'utilisation"; Filename: "{win}\notepad.exe"; Parameters: """{app}\docs\guide.md"""
Name: "{group}\Licences"; Filename: "{win}\notepad.exe"; Parameters: """{app}\LICENCES-TIERCES.txt"""
Name: "{group}\Désinstaller {#AppName}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\{#AppExe}"; Tasks: desktopicon

[Run]
Filename: "{sys}\dism.exe"; Parameters: "/online /enable-feature /featurename:HypervisorPlatform /all /norestart /quiet"; StatusMsg: "Activation de la Plateforme de l'hyperviseur Windows (cela peut prendre une minute)..."; Flags: runhidden waituntilterminated; Tasks: enablewhp
Filename: "{app}\{#AppExe}"; Description: "Lancer {#AppName}"; Flags: nowait postinstall skipifsilent; Check: not NeedRestart
Filename: "{#NpcapUrl}"; Description: "Ouvrir la page de téléchargement de Npcap (pour l'accès par pont, facultatif)"; Flags: shellexec nowait postinstall skipifsilent unchecked; Check: not NpcapInstalled

[UninstallDelete]
; Fichiers créés après l'installation dans le dossier du programme.
Type: filesandordirs; Name: "{app}"

[Code]
const
  UninstallKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{{#AppGuid}}_is1';
  NewVersion = '{#AppVersion}';
  ModeInstall = 0;    { Rien d'installé : installation classique. }
  ModeUpdate = 1;     { Une version plus ancienne : mise à jour. }
  ModeReinstall = 2;  { La même version : réinstallation (réparation). }
  ModeDowngrade = 3;  { Une version plus récente, remplacement confirmé. }

var
  WhpChecked: Boolean;
  WhpState: Boolean;
  Mode: Integer;
  InstalledVersion: String;
  InstalledDir: String;

{ Compare deux numéros « a.b.c » : négatif, nul ou positif comme A - B. }
function CompareVersions(A, B: String): Integer;
var
  PartA, PartB: Integer;
begin
  Result := 0;
  while (Result = 0) and ((A <> '') or (B <> '')) do
  begin
    if Pos('.', A) > 0 then
    begin
      PartA := StrToIntDef(Copy(A, 1, Pos('.', A) - 1), 0);
      Delete(A, 1, Pos('.', A));
    end
    else
    begin
      PartA := StrToIntDef(A, 0);
      A := '';
    end;
    if Pos('.', B) > 0 then
    begin
      PartB := StrToIntDef(Copy(B, 1, Pos('.', B) - 1), 0);
      Delete(B, 1, Pos('.', B));
    end
    else
    begin
      PartB := StrToIntDef(B, 0);
      B := '';
    end;
    Result := PartA - PartB;
  end;
end;

function IsUpgrade(): Boolean;
begin
  Result := Mode <> ModeInstall;
end;

{ Version déjà installée : lue dans la clé de désinstallation qu'Inno Setup
  écrit (HKLM en mode administrateur, vue 64 bits). }
function InitializeSetup(): Boolean;
var
  Diff: Integer;
begin
  Result := True;
  Mode := ModeInstall;
  if not RegQueryStringValue(HKA, UninstallKey, 'DisplayVersion', InstalledVersion) then
  begin
    Log('Aucune version installée : installation classique.');
    Exit;
  end;
  RegQueryStringValue(HKA, UninstallKey, 'InstallLocation', InstalledDir);
  Diff := CompareVersions(InstalledVersion, NewVersion);
  if Diff < 0 then
    Mode := ModeUpdate
  else if Diff = 0 then
    Mode := ModeReinstall
  else
  begin
    Mode := ModeDowngrade;
    Result := SuppressibleMsgBox('Une version plus récente de {#AppName} est déjà installée (' + InstalledVersion + ').' + #13#10#13#10 +
      'La remplacer par la version ' + NewVersion + ', plus ancienne ?', mbConfirmation, MB_YESNO or MB_DEFBUTTON2, IDNO) = IDYES;
  end;
  { (Une ligne qui commence par un crochet serait prise pour une section.) }
  Log(Format('Version installée : %s dans « %s » ; mode %d (1 mise à jour, 2 réinstallation, 3 retour arrière).', [InstalledVersion, InstalledDir, Mode]));
end;

{ Une machine virtuelle en marche : remplacer VirtualiseurVM.exe sous elle la
  couperait net (disque invité non synchronisé). }
function VmsRunning(): Boolean;
var
  ResultCode: Integer;
begin
  Result := Exec(ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe'),
    '-NoProfile -NonInteractive -Command "if (Get-Process VirtualiseurVM -ErrorAction SilentlyContinue) { exit 1 } else { exit 0 }"',
    '', SW_HIDE, ewWaitUntilTerminated, ResultCode) and (ResultCode = 1);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Result := '';
  while VmsRunning() do
  begin
    Log('Des machines virtuelles sont en marche.');
    if WizardSilent() or (MsgBox('Des machines virtuelles {#AppName} sont en marche.' + #13#10#13#10 +
        'Éteignez-les (bouton « Arrêter » du gestionnaire), puis cliquez sur « Réessayer ».' + #13#10 +
        'Les fermer de force pourrait abîmer leurs disques.', mbError, MB_RETRYCANCEL) <> IDRETRY) then
    begin
      Result := 'Des machines virtuelles {#AppName} sont en marche : éteignez-les, puis relancez l''installation.';
      Exit;
    end;
  end;
end;

function WhpEnabled(): Boolean; forward;

{ Mise à jour : le dossier et les choix précédents sont repris. La page des
  tâches ne reste que si la Plateforme de l'hyperviseur est encore à activer. }
function ShouldSkipPage(PageID: Integer): Boolean;
begin
  Result := False;
  if not IsUpgrade() then
    Exit;
  case PageID of
    wpSelectDir, wpInfoAfter: Result := True;
    wpSelectTasks: Result := WhpEnabled();
  end;
end;

procedure CurPageChanged(CurPageID: Integer);
var
  Action: String;
  Bottom: Integer;
begin
  if not IsUpgrade() then
    Exit;
  case Mode of
    ModeUpdate: Action := 'mis à jour vers la version ' + NewVersion;
    ModeReinstall: Action := 'réinstallé (même version)';
  else
    Action := 'remplacé par la version ' + NewVersion;
  end;
  if CurPageID = wpReady then
  begin
    WizardForm.PageNameLabel.Caption := 'Prêt à mettre à jour';
    WizardForm.PageDescriptionLabel.Caption := '{#AppName} ' + InstalledVersion + ' est déjà installé.';
    WizardForm.ReadyLabel.Caption := '{#AppName} ' + InstalledVersion + ' va être ' + Action + '.' + #13#10#13#10 +
      'Vos machines virtuelles (Documents\Virtualiseur\VMs) et vos réglages sont conservés.' + #13#10 +
      'Le gestionnaire sera fermé s''il est ouvert.';
    { The label is one line high: room for the three paragraphs, the
      summary (previous choices) moves down below them. }
    if WizardForm.ReadyLabel.Height < ScaleY(80) then
    begin
      WizardForm.ReadyLabel.Height := ScaleY(80);
      Bottom := WizardForm.ReadyMemo.Top + WizardForm.ReadyMemo.Height;
      WizardForm.ReadyMemo.Top := WizardForm.ReadyLabel.Top + WizardForm.ReadyLabel.Height + ScaleY(8);
      WizardForm.ReadyMemo.Height := Bottom - WizardForm.ReadyMemo.Top;
    end;
    if Mode = ModeReinstall then
      WizardForm.NextButton.Caption := 'Réinstaller'
    else
      WizardForm.NextButton.Caption := 'Mettre à jour';
  end
  else if CurPageID = wpFinished then
  begin
    WizardForm.FinishedHeadingLabel.Caption := 'Mise à jour de {#AppName} terminée';
    WizardForm.FinishedLabel.Caption := '{#AppName} est maintenant en version ' + NewVersion + '. Vos machines virtuelles sont conservées.';
  end;
end;

{ Npcap installé : sa DLL est dans System32\Npcap (même test que le gestionnaire). }
function NpcapInstalled(): Boolean;
begin
  Result := FileExists(ExpandConstant('{sys}\Npcap\wpcap.dll'));
end;

procedure OpenNpcapPage(Sender: TObject);
var
  ErrorCode: Integer;
begin
  ShellExecAsOriginalUser('open', '{#NpcapUrl}', '', '', SW_SHOWNORMAL, ewNoWait, ErrorCode);
end;

{ Page « Premier démarrage » : un lien cliquable vers Npcap sous le texte. }
procedure InitializeWizard();
var
  Link: TNewStaticText;
  Memo: TRichEditViewer;
begin
  if IsUpgrade() then
    WizardForm.Caption := 'Mise à jour de {#AppName}';
  Memo := WizardForm.InfoAfterMemo;
  Memo.Height := Memo.Height - ScaleY(30);
  Link := TNewStaticText.Create(WizardForm);
  Link.Parent := Memo.Parent;
  Link.Left := Memo.Left;
  Link.Top := Memo.Top + Memo.Height + ScaleY(10);
  Link.AutoSize := True;
  if NpcapInstalled() then
  begin
    Link.Caption := 'Npcap est déjà installé sur ce PC : l''accès par pont est disponible.';
    Link.Font.Color := clGreen;
  end
  else
  begin
    Link.Caption := 'Accès par pont (facultatif) : télécharger Npcap sur npcap.com';
    Link.Font.Color := clBlue;
    Link.Font.Style := [fsUnderline];
    Link.Cursor := crHand;
    Link.OnClick := @OpenNpcapPage;
  end;
end;

{ État de la fonctionnalité Windows « HypervisorPlatform » (mis en cache). }
function WhpEnabled(): Boolean;
var
  ResultCode: Integer;
begin
  if not WhpChecked then
  begin
    WhpState := Exec(ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe'),
      '-NoProfile -NonInteractive -Command "if ((Get-WindowsOptionalFeature -Online -FeatureName HypervisorPlatform).State -eq ''Enabled'') { exit 0 } else { exit 1 }"',
      '', SW_HIDE, ewWaitUntilTerminated, ResultCode) and (ResultCode = 0);
    WhpChecked := True;
  end;
  Result := WhpState;
end;

{ Après l'activation de la fonctionnalité, Windows doit redémarrer. }
function NeedRestart(): Boolean;
begin
  Result := WizardIsTaskSelected('enablewhp');
end;

{ Désinstallation : propose de supprimer aussi les machines virtuelles. }
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Library, Root: String;
begin
  if CurUninstallStep <> usPostUninstall then
    Exit;
  Root := ExpandConstant('{userdocs}\Virtualiseur');
  Library := Root + '\VMs';
  if UninstallSilent() or not DirExists(Library) then
    Exit;
  if MsgBox('Supprimer aussi vos machines virtuelles ?' + #13#10#13#10 +
            'Le dossier suivant et tous les disques virtuels qu''il contient seront effacés définitivement :' + #13#10 +
            Library + #13#10#13#10 +
            'Choisissez « Non » pour les garder (une réinstallation les retrouvera).',
            mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES then
  begin
    DelTree(Library, True, True, True);
    DeleteFile(Root + '\manager.ini');
    { Le dossier Virtualiseur n'est supprimé que s'il est vide. }
    RemoveDir(Root);
  end;
end;
