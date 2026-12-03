# Virtualiseur

Hyperviseur de type 2 pour Windows 11, dans l'esprit de VirtualBox, construit sur **Windows Hypervisor Platform (WHP)**. Windows garde la main sur la virtualisation matérielle : Hyper-V, VBS et l'intégrité de la mémoire restent activés. Virtualiseur fournit le reste : le moniteur de machine virtuelle (VMM), les périphériques virtuels, l'affichage et le gestionnaire de VM.

![Le gestionnaire de Virtualiseur : une VM Debian 13 GNOME en marche, avec l'aperçu de son écran](docs/images/gestionnaire-clair.png)

<table>
  <tr>
    <td width="50%"><img src="docs/images/machine-gnome.png" alt="Fenêtre d'une machine virtuelle : Debian 13 GNOME accélérée en 3D (virgl)"></td>
    <td width="50%"><img src="docs/images/gestionnaire-sombre.png" alt="Le gestionnaire en thème sombre"></td>
  </tr>
  <tr>
    <td align="center"><sub>Debian 13 GNOME dans sa fenêtre, accéléré en 3D (virgl)</sub></td>
    <td align="center"><sub>Le gestionnaire en thème sombre</sub></td>
  </tr>
</table>

## Ce qui fonctionne

- **Installation complète de Debian 13** depuis l'ISO netinst, en mode texte ou avec l'installateur graphique, puis démarrage du système installé depuis le disque virtuel, sans BIOS ni QEMU.
- **ISO live de toute distribution** : sans BIOS, le VMM lit lui-même le menu GRUB de l'ISO (première entrée : noyau, initrd et arguments), noms Rock Ridge compris ; profils de secours pour Debian, Ubuntu (casper), Arch, Fedora/RHEL et les ISO kiwi (openSUSE, Fedora 42+).
- **Multiprocesseur** : jusqu'à 64 vCPU, démarrés par le système invité via INIT/SIPI.
- **Carte graphique virtio-gpu** : le pilote Linux `virtio_gpu` reprend l'écran du framebuffer de démarrage. La carte fournit un **EDID** (`VIRTIO_GPU_F_EDID`) dont le mode natif est la taille de la fenêtre : Windows (`viogpudo`) démarre à cette taille, sans bandes noires, et Linux le relit à chaque redimensionnement. Le curseur de l'invité devient le curseur Windows (aucune latence). La résolution de l'invité suit la fenêtre en direct pendant qu'on l'étire, ainsi qu'en **plein écran** (Ctrl droit + F, avec une barre en haut de l'écran pour le menu et la sortie). Le rendu côté hôte passe par Direct2D (mise à l'échelle par le GPU), au rythme de l'écran.
- **Accélération 3D OpenGL (virgl)** : avec virglrenderer (MSYS2), le pilote Mesa `virgl` de l'invité dessine avec le GPU de l'hôte via OpenGL. GNOME et les applications OpenGL n'utilisent plus le rendu logiciel. Sans les DLL, la VM reste en 2D.
- **Affichage de démarrage** : framebuffer linéaire (vesafb/simpledrm), dont seules les lignes modifiées sont envoyées, grâce au suivi des pages sales de WHP.
- **Son (virtio-sound)** : le pilote Linux `virtio_snd` voit une carte son ; PipeWire/PulseAudio jouent dessus et le son sort sur le périphérique audio par défaut de Windows (WASAPI), au rythme de l'horloge audio de l'hôte. La sortie suit les changements de périphérique, la VM apparaît dans le mélangeur de volume de Windows, et le menu *Périphériques* coupe le son.
- **Souris absolue virtio-input (tablette)** : dès que le système invité a chargé son pilote, la souris suit le curseur Windows, sans capture.
- **Presse-papiers partagé et dépôt de fichiers** : avec l'agent standard `spice-vdagent` dans l'invité (port virtio-serial `com.redhat.spice.0`), le texte et les images passent dans les deux sens. Les fichiers déposés sur la fenêtre arrivent dans le dossier Téléchargements de l'invité. L'installateur Debian installe l'agent automatiquement avec le bureau (`--guest-tools`).
- **Capture du clavier** comme dans VirtualBox : fenêtre au premier plan, la touche Windows, Alt+Tab et les touches de volume et multimédia vont à l'invité, pas à Windows ; Ctrl droit seul rend le clavier à Windows.
- **Clavier et souris PS/2** : avant le pilote tablette, la souris (IntelliMouse avec molette) est capturée d'un clic et libérée avec Ctrl droit.
- **Disque virtio-blk** sur un thread d'E/S dédié, ou disque IDE ; pendant le firmware et le chargeur de démarrage (sans MSI-X), les requêtes sont servies sur place, sans réveil de thread. Le **CD-ROM ATAPI** transfère en DMA, l'image ISO étant lue sur un thread dédié (le vCPU n'attend pas le disque de l'hôte).
- **Source d'entropie virtio-rng** (`1AF4:1044`), alimentée par le générateur aléatoire de Windows (`BCryptGenRandom`).
- **Réseau virtio-net**, avec les modes de VirtualBox et une adresse MAC propre à chaque VM :
  - **NAT** (libslirp) : DHCP, DNS et accès Internet, avec redirection de ports depuis 127.0.0.1, sans pilote ni droits administrateur ;
  - **accès par pont** avec Npcap : la VM est sur le réseau local. Sur Ethernet le pont est transparent ; sur Wi-Fi il traduit les adresses MAC. L'injection de trames dépend du pilote **et** du réseau : avec l'Intel AX201 testé, elle est refusée sur certains réseaux et fonctionne sur d'autres (par exemple un partage de connexion) ;
  - **réseau interne** entre VM d'un même nom, porté par du multicast local sur 127.0.0.1 ;
  - **réseau privé hôte** (machine isolée, joignable par redirections de ports) et **câble débranché**.
- **Arrêt propre** (bouton *Arrêter* du gestionnaire, fermeture de la fenêtre) : par qemu-guest-agent (`guest-shutdown`) quand il est installé, sinon par le bouton d'alimentation ACPI ; extinction S5, redémarrage, timer PM et routage PCI (`_PRT`).
- **Micrologiciel UEFI** (OVMF d'EDK2, paquet Debian à version figée vérifié par SHA-256, sans Secure Boot ni SMM), par défaut pour les nouvelles machines : il démarre le menu de l'ISO puis le chargeur installé (GRUB, systemd-boot, shim), comme sur un PC, pour toute distribution Linux 64 bits. Testé : Debian, Ubuntu, Fedora, openSUSE et Arch depuis leur ISO, installations complètes de Fedora (BLS) et openSUSE (Btrfs) qui redémarrent par leur entrée NVRAM. Les variables UEFI (`vars.fd`) sont propres à chaque machine, clones liés compris, et écrites sur disque avant chaque redémarrage ou arrêt. Le mode **Linux direct** (le VMM charge lui-même le noyau, sans BIOS) reste disponible et garde les machines existantes.
- **Affichage continu au démarrage** (UEFI) : la carte est une *virtio-vga*, comme sous QEMU. Le firmware, GRUB puis Linux (`efifb`/`simpledrm` : messages, logo de la distribution) dessinent dans une mémoire vidéo linéaire, affichée d'après les pages réellement modifiées (suivi des pages sales de WHP, sans sortie de VM). Le pilote `virtio_gpu` reprend ensuite l'écran, et le suivi s'arrête. La résolution du firmware est celle de la fenêtre (EDID).
- **Gestionnaire de VM** dans l'esprit de VirtualBox, en **thème clair, sombre ou celui de Windows** (menu *Affichage*, changement immédiat), avec des couleurs qui ont un sens : pastille d'état de chaque machine (vert en marche, orange en pause, gris éteinte), une couleur par catégorie de réglages, actions destructives en rouge ; barre d'outils, liste des machines avec leur état, panneau de détails par section, fenêtre de configuration par catégories (Général, Système, Affichage, Stockage, Audio, Réseau, Dossiers partagés, Installation) avec curseurs pour la RAM, les vCPU et le disque, et zones vert/orange/rouge selon les ressources de l'hôte. Création guidée depuis une ISO (système détecté d'après son nom), agrandissement du disque, pause/reprise, arrêt ACPI, redémarrage, extinction forcée, journal, suppression d'une VM avec son disque.
- **Invités Windows 10** (UEFI) : le gestionnaire reconnaît l'ISO de Microsoft (nom `Win10_…`, ou étiquette de volume `CCCOMA_X64FRE_…`) et applique un profil Windows : UEFI, horloge en heure locale, 4 Gio, disque virtio-blk de 64 Gio, pas de 3D ni de son. **Tout ce dont Windows a besoin s'installe tout seul** : le gestionnaire télécharge s'il le faut **virtio-win** (version 0.1.302 figée, archive Fedora) et **spice-vdagent** (0.10.0, spice-space.org), chacun refusé si sa taille ou son empreinte SHA-256 diffère, puis écrit pour la machine un CD (`windows-setup.iso`, ISO 9660 + Joliet, 16 Mo) monté dans un second lecteur. Setup y trouve le pilote de disque (`$WinPEDriver$` : le disque apparaît sans « Charger un pilote ») et un `autounattend.xml` ; à la première ouverture de session, un script installe les pilotes viostor, NetKVM, vioserial, vioinput et viogpudo (`pnputil`), qemu-guest-agent, spice-vdagent et le service de résolution de viogpudo (`vgpusrv`) : **le bureau suit la taille de la fenêtre**, comme GNOME. Deux façons d'installer : **avec questions** (Windows demande langue, disque et compte comme d'habitude ; le fichier de réponses ne fait que lancer le script) ou **sans questions** (disque entier, compte local administrateur, langue de l'ISO, clavier, formats et fuseau de l'hôte, édition Professionnel ou Famille par la clé générique de Microsoft). Le « Press any key to boot from CD » est répondu par la VM tant que le disque est vide. Testé avec Windows 10 22H2 : sans questions, bureau en 9 à 10 minutes sans aucune intervention ; avec questions, disque vu d'emblée, pilotes et agents installés à la première session ; dans les deux cas réseau et agents actifs, fenêtre suivie, arrêt propre en 9 s. Mesures (Windows 10, 4 Gio, 2 vCPU, hôte sur secteur, 2 passes par configuration) :

  | Configuration | Agent invité prêt | Sorties de VM au repos | Écriture / lecture séquentielles | Lecture 4 Kio |
  |---|---|---|---|---|
  | virtio-blk, Hyper-V (défaut) | 12–13 s | 24 /s | 0,75–1,25 / 1,5–2,2 Go/s | 9 200–13 200 IOPS |
  | idem, HPET ajouté | 12–13 s | 24 /s (HPET jamais lu) | 1,0–1,1 / 1,4–2,2 Go/s | 12 700–13 500 IOPS |
  | sans Hyper-V (`--hyperv off`) | 15–16 s | 5 900–6 700 /s (IRQ périodique du RTC) | 0,33–1,05 / 0,60–1,84 Go/s (hôte chargé à la 2e passe) | 2 100–11 900 IOPS |
  | sans Hyper-V, avec HPET | 14–20 s | 460 /s | 0,9–1,1 / 2,1–2,3 Go/s | 13 200–13 800 IOPS |
  | disque IDE | 25–40 s | 630–1 100 /s | 0,38–0,40 / 0,51–0,52 Go/s | 3 900–4 900 IOPS |

  D'où les valeurs par défaut : *enlightenments* Hyper-V actifs, disque virtio-blk, et HPET en mode **auto** (ajouté seulement quand Hyper-V est désactivé, le seul cas où Windows s'en sert). Au repos, Windows ne coûte plus que 20 à 25 sorties de VM par seconde et moins de 1 % d'un cœur de l'hôte.
- **Installation automatique** (mode Linux direct) : un fichier preseed Debian est injecté dans l'initrd (`--preseed`). L'installateur Debian y lance aussi les outils invité (`--guest-tools`, activé par défaut).
- **Outils invité pour toute distribution Linux** : un CD (`VirtualiseurGuestTools.iso`, menu *Machine* du gestionnaire ou *Périphériques* de la fenêtre de la VM → *Insérer le CD des outils invité*) dont le script `install.sh` (POSIX `sh`, droits demandés par sudo, doas ou su) détecte le gestionnaire de paquets (apt, dnf, yum, zypper, pacman, apk, xbps, emerge) et installe depuis les dépôts de la distribution `qemu-guest-agent` (heure, gel des disques pour les instantanés) et, seulement s'il y a un bureau, `spice-vdagent` (presse-papiers, dépôt de fichiers), plus un service de démarrage (systemd ou OpenRC) qui monte chaque dossier partagé sur `/mnt/<nom>`. Le gestionnaire affiche si les agents sont actifs, d'après l'état de leurs ports virtio-serial.
- **Performances** : virtio moderne avec **MSI-X** partout, notifications par **doorbells WHP** (sans sortie VM), *enlightenments* Hyper-V (page TSC de référence, timers synthétiques directs), verrous par périphérique, `VIRTIO_RING_F_EVENT_IDX` sur virtio-blk et virtio-net (le pilote dit quand il veut être interrompu : sous Linux, 0,031 interruption par lecture de 4 Kio en file de 32, contre 0,06 à 0,19 sans), et 3D sans relecture de l'image (partage de texture OpenGL/Direct3D, `WGL_NV_DX_interop2`).
- **Instantanés de disque** : fenêtre *Instantanés* du gestionnaire (prendre, restaurer, supprimer, en arbre) ; prise possible machine allumée, systèmes de fichiers gelés par qemu-guest-agent (sinon « cohérent après plantage ») ; **clones** complets (disque aplati, sparse) ou liés (couche sur un instantané de la source, protégée tant que le clone existe) ; format en couches de 64 Kio sans droits administrateur, le `disk.img` existant devient la base. En UEFI, chaque instantané garde aussi une copie des **variables UEFI** (`vars.fd` : entrées et ordre de démarrage), remise en place à la restauration avec le disque (un instantané pris avant la 0.4.3 restaure le disque seul). Pas d'instantané de la mémoire (l'état 3D virgl ne se sauvegarde pas).
- **Export / import** (`.vrtx`) : *Machine → Exporter…* (ou bouton *Exporter…* de la fenêtre Instantanés, pour un instantané) écrit un seul fichier avec la configuration, un état du disque aplati, sans l'historique, et pour une machine UEFI ses variables (`vars.fd`, avec leur CRC32) ; blocs de 64 Kio compressés XPRESS (stockés bruts s'ils sont incompressibles), CRC32 par bloc. *Fichier → Importer une machine…* vérifie tout, recrée un `disk.img` sparse et donne une nouvelle adresse MAC et un nouvel identifiant ; une machine UEFI sans variables dans le fichier (ancien format v1, ou jamais démarrée) en reçoit de neuves ; en cas d'erreur ou d'annulation, rien n'est laissé.
- **Aperçu de l'écran** : la fiche d'une machine allumée montre une vignette de son écran, rafraîchie toutes les 2 s.
- **Dossiers partagés** (virtio-9p, 3 au plus), montés tout seuls sur `/mnt/<nom>` par les outils invité ; **micro** de l'hôte (désactivé par défaut) ; **heure** de l'invité tenue sur celle de l'hôte ; **ISO et câble réseau** changeables à chaud et gardés pour les démarrages suivants (écrits aussitôt dans `vm.ini`). Une ISO devenue introuvable laisse simplement le lecteur vide, avec un avertissement.
- **Mises à jour** : au démarrage, le gestionnaire regarde en arrière-plan la dernière release sur GitHub (quelques secondes au plus, silencieux hors ligne) et l'annonce dans sa barre d'état ; *Aide → Rechercher une mise à jour* propose de télécharger l'installateur, qui met à jour sur place. *Aide → Rechercher au démarrage* désactive la vérification automatique.

Mesures sur un i5-11300H, VM de 2 vCPU et 2 Gio :

| Mesure | Résultat |
|---|---|
| Démarrage du noyau jusqu'à `/init` | ~1,5 s |
| Installation complète de Debian 13 (ISO netinst, sans réseau) | ~4 min 30 |
| Sorties VM pour un démarrage complet du système installé | ~25 000 |
| CPU hôte, VM au repos à l'invite de connexion | ~0,6 % d'un cœur |
| CPU hôte, VM en pause | 0 |
| Disque virtio-blk, lecture séquentielle directe (1 Mio) | ~600 Mo/s |
| Disque virtio-blk, lecture 4 Kio QD1 | ~19 000 IOPS (~2 700 sorties VM pour 30 000 requêtes, grâce aux doorbells) |
| Réseau NAT, flux TCP hôte → invité (redirection de port) | ~50 Mo/s, ~300 sorties VM en 10 s |
| Disque IDE (DMA), lecture séquentielle directe | ~275 Mo/s |
| Téléchargement HTTP via le NAT | débit de la connexion hôte (11,3 Mo/s contre 10,1 Mo/s sur l'hôte) |

## Installateur

**Installer sans compiler** : télécharge `Virtualiseur-Setup.exe` dans les [Releases](https://github.com/NathanGir33/Virtualiseur/releases/latest). Il faut Windows 10 (version 2004 ou plus récente) ou Windows 11 en 64 bits x64 (pas ARM), un processeur dont la virtualisation est activée dans le BIOS/UEFI (Intel VT-x ou AMD-V) et les droits administrateur pour l'installation. L'installateur n'est pas signé : Windows SmartScreen peut afficher « Windows a protégé votre ordinateur » ; clique sur *Informations complémentaires* puis *Exécuter quand même*. Les systèmes invités pris en charge sont Linux : ISO live et outils invité testés avec Debian 13, Fedora 45, openSUSE Tumbleweed et Arch Linux (Ubuntu 26.04 : démarrage et détection validés, installation des paquets à confirmer) ; Windows invité demandera l'UEFI (feuille de route).

`.\build.ps1 -Installer` compile tout puis produit `installer\Output\Virtualiseur-Setup.exe` (Inno Setup 6 : `winget install JRSoftware.InnoSetup`). Il installe Virtualiseur dans `Program Files` avec le runtime Visual C++, la 3D (virglrenderer) et le NAT (libslirp). Il crée les raccourcis et active au besoin la Plateforme de l'hyperviseur Windows (un redémarrage est alors demandé). **Mise à jour** : lancé sur une version déjà installée, l'installateur la met à jour sur place (même dossier, mêmes choix, machines virtuelles et réglages conservés) ; il attend que les machines virtuelles en marche soient éteintes et demande confirmation avant de remplacer une version plus récente. Le désinstallateur apparaît dans *Paramètres → Applications* et dans le menu Démarrer ; il propose de supprimer aussi `Documents\Virtualiseur\VMs`. Npcap, utile seulement pour l'accès par pont, n'est pas inclus : sa licence gratuite interdit de le redistribuer.

## Démarrage rapide

Prérequis : Windows 10 2004 ou plus récent avec la fonctionnalité facultative **Plateforme de l'hyperviseur Windows**, et Visual Studio 2026 avec la charge de travail C++. vcpkg n'est nécessaire que pour le réseau NAT (libslirp). L'accélération 3D demande [MSYS2](https://www.msys2.org) (`winget install MSYS2.MSYS2`) et le paquet `mingw-w64-ucrt-x86_64-virglrenderer`. `build.ps1` copie ses DLL dans `dist\`.

```powershell
.\build.ps1              # tout compiler et assembler dist\ (réseau NAT inclus)
.\build.ps1 -NoNetwork   # sans libslirp ni vcpkg
.\dist\VirtualiseurManager.exe
```

Dans le gestionnaire, clique sur **Nouvelle**, choisis l'ISO, règle la RAM, les vCPU et la taille du disque avec les curseurs, puis **Créer**. Le [guide d'utilisation](docs/run-linux-v1.md) détaille la suite.

En ligne de commande :

```powershell
VirtualiseurVM.exe --name Debian --memory 2048 --cpus 2 `
  --iso debian-13.7.0-amd64-netinst.iso --disk Debian.img --disk-size 20480 --net nat
```

## Architecture

```
src/
  backend/whp/   Bibliothèque WHP : partition, vCPU, mémoire, ISO 9660 ; disque brut
                 sparse ou en couches (VirtualDisk, DiskLayer), instantanés et clones
                 (DiskSnapshots), export/import .vrtx (MachineArchive)
  vmm/           VirtualiseurVM.exe, le moniteur de machine virtuelle
    core/        bus E/S et MMIO, mémoire invitée, journal, texture partagée 3D,
                 vignettes PNG
    devices/     IOAPIC, PIT, RTC, UART 16550A, PS/2, ACPI PM, PCI, IDE/ATAPI,
                 virtio-blk, virtio-net, virtio-gpu (virgl), virtio-input,
                 virtio-serial, virtio-sound, virtio-9p
    audio/       WASAPI : son de l'invité vers Windows, micro de l'hôte vers l'invité
    agent/       spice-vdagent (presse-papiers, fichiers) et qemu-guest-agent (heure, gel)
    share/       serveur 9P2000.L des dossiers partagés
    firmware/    tables ACPI et DSDT généré en AML
    boot/        protocole de démarrage Linux, profils ISO, lecteur ext2/3/4 et grub.cfg
    net/         NAT libslirp, pont Npcap, réseau interne
    ui/          fenêtre d'affichage, presse-papiers
  app/VirtualiseurManager/   gestionnaire de VM (Win32) : bibliothèque (VmLibrary),
                             thème et dessin (Ui), fenêtres de configuration (Dialogs)
```

Le [README du VMM](src/vmm/README.md) décrit le modèle d'exécution, les interruptions et chaque périphérique.

## Licences

Le code de Virtualiseur est publié sous licence [MIT](LICENSE).

libslirp (BSD-3-Clause) et ses dépendances (glib : LGPL-2.1+) sont restaurées par vcpkg. virglrenderer et libepoxy (MIT), libwinpthread (MIT/BSD) et libgcc_s (GPL avec exception d'exécution) viennent de MSYS2. `build.ps1` assemble leurs textes de licence complets dans `dist\LICENCES-TIERCES.txt` (`tools\gen-third-party-notices.ps1`), installé avec le programme (menu Démarrer → *Licences*). QEMU n'est ni inclus ni utilisé : Virtualiseur a son propre moteur.

## Limites connues

- **Windows 10** seulement : pas de Secure Boot ni de TPM, donc pas de Windows 11 tel quel (le gestionnaire le signale). Le mot de passe de l'installation automatique est écrit dans `windows-setup.iso`, encodé (comme le fait Microsoft) mais pas chiffré : vider le second lecteur après l'installation. Sous Windows, le bureau suit la fenêtre une fois la session ouverte (service `vgpusrv` de virtio-win ; spice-vdagent pour Windows ne sait pas changer le mode de viogpudo) ; à l'écran de connexion il garde la taille du démarrage. Ne pas changer le contrôleur du disque d'un Windows installé : après un démarrage sur un autre contrôleur, Windows désactive le pilote inutilisé (`StartOverride`) et revenir donne l'écran bleu 0x7B. Pas de son ni de dossiers partagés pour Windows. En mode **Linux direct**, un système installé doit avoir son noyau et son initrd sur ext2/3/4 (`grub.cfg` ou entrées BLS) ; en UEFI, c'est le chargeur de la distribution qui lit `/boot` (Btrfs compris).
- Bureau live (Ubuntu, Fedora…) : prévoir **4 Gio** de mémoire. Le système live tourne entièrement en RAM et lit tout depuis l'ISO ; avec 2 Gio, la session d'Ubuntu n'arrive pas. Une fois installé sur le disque virtio, le système est bien plus rapide.
- En UEFI, le mode VGA de démarrage n'est affiché qu'en 32 bits par pixel (celui d'OVMF et de Linux). Au démarrage, OVMF supprime les entrées de démarrage dont le chargeur est introuvable sur le disque (comme sous QEMU).
- Instantanés du disque seulement, sans la mémoire ; restaurer ou supprimer un instantané demande d'éteindre la machine.
- 3D en OpenGL (virgl) seulement : ni Vulkan ni décodage vidéo matériel. Son en 16 bits.
- Accès par pont en Wi-Fi selon le réseau et le pilote ; pas d'IPv6 dans ce cas.
- Dossiers partagés sans liens symboliques ni verrous de fichiers.

## Feuille de route

1. Valider le NAT libslirp sur plusieurs versions de Windows (téléchargements apt, mises à jour).
2. Invités Windows : Windows 10 fait (ACPI, Hyper-V, installation automatique avec ou sans questions, pilotes et agents, suivi de la fenêtre, mesures) ; Windows 11 ensuite : OVMF avec Secure Boot sans SMM (WHP n'a pas de SMM), puce TPM 2.0 (interface CRB, état par machine dans les instantanés), profil du gestionnaire.
3. Son et dossiers partagés pour les invités Windows.
4. Signature et installateur pour une distribution grand public.

Pistes : Vulkan avec Venus pour la 3D ; `VIRTIO_RING_F_EVENT_IDX` (moins de notifications sous charge). WHP ne permet pas de donner le GPU à la VM (GPU-P et DDA sont réservés à Hyper-V).
