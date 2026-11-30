# ProsenjitOS Desktop Application Master Catalogue

**Catalogue date:** 2026-11-30  
**Purpose:** Track useful free/open-source desktop applications and their upstream source repositories for future ProsenjitOS evaluation and integration.

> This is an upstream-source discovery and evaluation catalogue, not a statement that these applications already run on ProsenjitOS. Every entry must pass a separate license/provenance, dependency, security, build, ABI, GUI, filesystem, and runtime compatibility review before adoption. Source links point to upstream projects where known; verify the repository's current license and release notes at the time of integration.

## Status vocabulary

- **Candidate:** useful application identified; not yet audited for ProsenjitOS.
- **Compatibility:** all entries are **Not tested on ProsenjitOS** unless a future test record says otherwise.
- **Maturity:** upstream release status can change; consult the linked project and its Releases page before selecting a version.
- **Priority A:** expected in a practical first desktop experience.
- **Priority B:** common extended desktop use.
- **Priority C:** specialist / professional use.

## 1. Essential desktop applications

| Priority | Application | Purpose | Upstream source |
|---|---|---|---|
| A | Firefox | Web browser | [Mozilla Central](https://hg.mozilla.org/mozilla-central/) |
| A | Thunderbird | Email and calendar | [Thunderbird source](https://hg.mozilla.org/comm-central/) |
| A | VLC | General audio/video playback | [VideoLAN VLC](https://code.videolan.org/videolan/vlc) |
| A | Pinta | Simple image editing and drawing | [Pinta](https://github.com/PintaProject/Pinta) |
| A | Super Productivity | Tasks, projects, time tracking and planning | [Super Productivity](https://github.com/super-productivity/super-productivity) |
| A | Mister Download Manager (MDM) | IDM-style segmented downloads, browser hand-off, torrents and magnet links | [MDM upstream](https://github.com/anefzaoui/misterdownloadmanager) |
| A | KeePassXC | Local password manager | [KeePassXC](https://github.com/keepassxreboot/keepassxc) |
| A | Flameshot | Screenshot capture and annotation | [Flameshot](https://github.com/flameshot-org/flameshot) |
| A | 7-Zip | Archive creation and extraction | [Official source/download page](https://www.7-zip.org/download.html) |
| B | Chromium | Open-source browser engine/browser | [Chromium source](https://chromium.googlesource.com/chromium/src) |
| B | mpv | Lightweight media player | [mpv](https://github.com/mpv-player/mpv) |

**Download-manager decision:** MDM is the selected unified download/torrent candidate. Do **not** add qBittorrent as a separate default application in this catalogue. The upstream v0.5.2 release (9 Nov 2026) documents segmented/resumable downloads, browser integration, torrents/magnet links, video and gallery downloads, and FTP-folder listing. The current upstream README says Linux builds were tested on Ubuntu 24.04, Debian 12 and Fedora across GNOME, KDE Plasma, Xfce and Cinnamon (X11 and Wayland), and provides .deb, .rpm and AppImage packages. It also notes that Orca does not yet read MDM's Linux windows. The upstream licence is GPL-3.0-or-later; verify the exact source commit, bundled dependency notices, external helper tools and artwork licences before packaging. This release evidence does not establish ProsenjitOS compatibility.

## 2. Office, PDF and document applications

The Crafting Apps are a distinct upstream family from the ArtCraft team. Use their canonical upstream names and repositories (for example, **WordCraft**, not “CraftWord”).

| Priority | Application | Desktop role | Upstream source |
|---|---|---|---|
| A | WordCraft | Word-processing / DOCX alternative | [storytold/wordcraft](https://github.com/storytold/wordcraft) |
| A | GridCraft | Spreadsheet / XLSX alternative | [storytold/gridcraft](https://github.com/storytold/gridcraft) |
| A | DeckCraft | Presentation / PPTX alternative | [storytold/deckcraft](https://github.com/storytold/deckcraft) |
| A | PdfCraft | PDF reading, organization and protection | [storytold/pdfcraft](https://github.com/storytold/pdfcraft) |
| B | PDF Arranger | Merge, split, rotate and reorder PDF pages | [PDF Arranger](https://github.com/pdfarranger/pdfarranger) |
| B | Okular | PDF and multi-format document viewer | [KDE Okular](https://invent.kde.org/graphics/okular) |
| B | Joplin | Notes and notebooks | [Joplin](https://github.com/laurent22/joplin) |
| B | Calibre | e-book library and conversion management | [Calibre](https://github.com/kovidgoyal/calibre) |

**Crafting Apps index:** [Official ArtCraft application catalogue](https://craft-table.github.io/getartcraft-website/apps.html).  
The Craft projects are actively developing and some are alpha / in-development software. Check each repository's README, roadmap, releases, licence and format-fidelity notes before treating it as a production Office replacement. Upstream Craft projects declare permissive MIT and/or Apache-2.0 licensing, but each repository and all bundled assets/dependencies must be checked independently.

## 3. Graphics, drawing, photography and publishing

| Priority | Application | Purpose | Upstream source |
|---|---|---|---|
| B | PhotoCraft | Layer-based image editing | [storytold/photocraft](https://github.com/storytold/photocraft) |
| B | GIMP | Advanced raster/photo editing | [GNOME GIMP](https://gitlab.gnome.org/GNOME/gimp) |
| B | Krita | Digital painting and illustration | [KDE Krita](https://invent.kde.org/graphics/krita) |
| B | Inkscape | Vector illustration and SVG | [Inkscape](https://gitlab.com/inkscape/inkscape) |
| B | VectorCraft | Vector illustration | [storytold/vectorcraft](https://github.com/storytold/vectorcraft) |
| C | Blender | 3D modelling, animation and rendering | [Blender](https://projects.blender.org/blender/blender) |
| C | Scribus | Desktop publishing and page layout | [Scribus](https://github.com/scribusproject/scribus) |
| C | darktable | RAW photography workflow | [darktable](https://github.com/darktable-org/darktable) |
| C | digiKam | Photo library and asset management | [KDE digiKam](https://invent.kde.org/graphics/digikam) |
| C | DesignCraft | Page layout and publishing | [storytold/designcraft](https://github.com/storytold/designcraft) |
| C | LightCraft | Photo library and RAW development | [storytold/lightcraft](https://github.com/storytold/lightcraft) |
| C | CADCraft | Computer-aided design and drafting | [storytold/cadcraft](https://github.com/storytold/cadcraft) |

## 4. Audio, video and screen recording

| Priority | Application | Purpose | Upstream source |
|---|---|---|---|
| B | Audacity | Audio recording and editing | [Audacity](https://github.com/audacity/audacity) |
| B | OBS Studio | Screen recording and live streaming | [OBS Studio](https://github.com/obsproject/obs-studio) |
| B | Kdenlive | Non-linear video editing | [KDE Kdenlive](https://invent.kde.org/multimedia/kdenlive) |
| B | Shotcut | Video editing | [Shotcut](https://github.com/mltframework/shotcut) |
| B | HandBrake | Video transcoding | [HandBrake](https://github.com/HandBrake/HandBrake) |
| C | FilmCraft | Video editing | [storytold/filmcraft](https://github.com/storytold/filmcraft) |
| C | SoundCraft | Digital audio workstation | [storytold/soundcraft](https://github.com/storytold/soundcraft) |
| C | EffectCraft | Motion graphics and visual effects | [storytold/effectcraft](https://github.com/storytold/effectcraft) |

## 5. System utilities, backup and file management

| Priority | Application | Purpose | Upstream source |
|---|---|---|---|
| A | LocalSend | Local-network file sharing | [LocalSend](https://github.com/localsend/localsend) |
| B | Syncthing | Peer-to-peer file synchronization | [Syncthing](https://github.com/syncthing/syncthing) |
| B | BleachBit | Cache and temporary-file cleanup | [BleachBit](https://github.com/bleachbit/bleachbit) |
| B | Timeshift | System snapshots and rollback | [Timeshift](https://github.com/linuxmint/timeshift) |
| B | Ventoy | Bootable USB media creation | [Ventoy](https://github.com/ventoy/Ventoy) |
| B | GParted | Disk partition management | [GParted](https://gitlab.com/gparted/gparted) |
| B | Filelight | Disk-usage visualization | [KDE Filelight](https://invent.kde.org/utilities/filelight) |
| C | KDiskMark | Disk benchmarking | [KDiskMark](https://github.com/JonMagon/KDiskMark) |

## 6. Internet communication, networking and security

| Priority | Application | Purpose | Upstream source |
|---|---|---|---|
| B | Element Desktop | Matrix messaging client | [Element Desktop](https://github.com/element-hq/element-desktop) |
| B | Signal Desktop | Secure messaging client | [Signal Desktop](https://github.com/signalapp/Signal-Desktop) |
| C | Wireshark | Packet capture and protocol analysis | [Wireshark](https://gitlab.com/wireshark/wireshark) |
| C | Nmap | Network discovery and security auditing | [Nmap](https://github.com/nmap/nmap) |
| C | OpenSSH | SSH client and server tools | [OpenSSH portable](https://github.com/openssh/openssh-portable) |
| C | VeraCrypt | Encrypted volumes and containers | [VeraCrypt](https://github.com/veracrypt/VeraCrypt) |
| C | Remmina | Remote desktop client | [Remmina](https://gitlab.com/Remmina/Remmina) |

## 7. Developer and technical applications

| Priority | Application | Purpose | Upstream source |
|---|---|---|---|
| B | VSCodium | VS Code-based code editor distribution | [VSCodium](https://github.com/VSCodium/vscodium) |
| B | Geany | Lightweight editor / IDE | [Geany](https://github.com/geany/geany) |
| B | Git | Distributed version control | [Git](https://github.com/git/git) |
| B | Meld | Visual file and directory comparison | [GNOME Meld](https://gitlab.gnome.org/GNOME/meld) |
| C | Qt Creator | C++ and Qt IDE | [Qt Creator](https://github.com/qt-creator/qt-creator) | Upstream declares GPL-3.0 with the Qt Company GPL Exception 1.0 (or commercial licensing); standalone Linux binaries list minimum glibc baselines, while source builds depend on the selected Qt version. Audit bundled third-party acknowledgements and the exact exception before redistribution |
| C | DBeaver Community | Database client and administration | [DBeaver](https://github.com/dbeaver/dbeaver) |
| C | VirtualBox | Desktop virtualization | [VirtualBox source](https://github.com/VirtualBox/virtualbox) | Upstream source repository is active; base platform is GPL-3.0 with additional separately licensed components. Host-specific drivers/modules and platform integration make this a high-cost port; audit COPYING files and third-party notices per component |

## 8. ProsenjitOS-native desktop applications to implement

These are ProsenjitOS project components, not third-party source links. Reuse existing kernel, VFS, ProsenjitFS, driver and user-space work; do not duplicate existing implementations.

| Priority | Native application/service | Required desktop function |
|---|---|---|
| A | Prosenjit File Manager | Files, folders, removable media and storage locations |
| A | Prosenjit Settings | Display, sound, network, input and device settings |
| A | Prosenjit Terminal | Command-line interface |
| A | Prosenjit Task Manager | Process list, CPU/RAM use and process control |
| A | Prosenjit Software Center | Package discovery, install, update and uninstall |
| A | Prosenjit Text Editor | Plain text and configuration editing |
| A | Prosenjit Calculator | Basic and scientific calculations |
| A | Prosenjit Image Viewer | Image viewing |
| A | Prosenjit Screenshot | Screen capture |
| A | Prosenjit Archive Manager | Archive browsing and extraction |
| B | Prosenjit System Monitor | System resource and service monitoring |
| B | Prosenjit Backup | User data backup and restore |

## 9. Adoption and compatibility checklist

Before adding any upstream application to a ProsenjitOS package or release:

1. Confirm the canonical upstream repository and maintainer identity; avoid unofficial mirrors and repackaged source.
2. Record the exact release tag or commit SHA used for evaluation.
3. Read the root licence, bundled asset licences, dependency licences, notices and trademark restrictions. Do not infer a whole-project licence from one dependency or a catalogue page.
4. Inventory build tools, libraries, language runtimes, GUI toolkit, graphics APIs, audio/video stack and external helper programs.
5. Identify Linux/POSIX, Windows, browser, systemd, D-Bus, portal, filesystem and kernel assumptions.
6. Map required functionality to ProsenjitOS-native APIs or a deliberately scoped compatibility layer; do not introduce a Linux-kernel dependency into the native OS.
7. Review permissions, network access, update mechanism, sandboxing, secrets handling and security advisories.
8. Build from pinned source in a reproducible/controlled environment and record checksums and provenance.
9. Test install, launch, normal workflows, file-format interoperability, save/reopen, crash handling, uninstall and update/rollback.
10. Mark the application **Compatible** only after reproducible tests on the exact ProsenjitOS build. Until then keep it **Candidate / Not tested**.

## 10. Explicit exclusions and decisions

- **qBittorrent:** not selected as a separate application. Mister Download Manager is the chosen unified download/torrent candidate.
- **LibreOffice:** not selected as the preferred Office suite for this catalogue; track WordCraft, GridCraft and DeckCraft as the requested Craft alternatives. Keep compatibility with common DOCX/XLSX/PPTX files as a mandatory evaluation area.
- **No automatic bundling:** listing an application does not authorize copying, vendoring, redistributing or installing it.
- **No compatibility claims:** upstream Linux/Windows support does not imply ProsenjitOS support.

## 11. Catalogue maintenance record

Update this document whenever an application is added, removed, replaced or re-evaluated. For each change, record:

- date and reason for the change
- canonical upstream URL and exact source revision checked
- licence and dependency-notice review result
- current upstream maturity / maintenance status
- ProsenjitOS build and runtime test evidence, or explicit reason it remains untested
- reviewer and related issue / pull request

**Current catalogue state (2026-11-30):** initial source-link collection. No third-party application in this document is claimed to be integrated, built, or runtime-tested on ProsenjitOS.


## 12. Power-user desktop and advanced utilities

These projects add capabilities often needed by administrators, developers, technicians and advanced desktop users. They remain upstream candidates, not ProsenjitOS-compatible software. Entries marked **Adaptation reference** are especially useful as feature/UX references; their original platform-specific implementation should not be assumed portable.

### 12.1 Desktop workflow and control

| Priority | Application | Power-user function | Upstream source | ProsenjitOS evaluation note |
|---|---|---|---|---|
| A | CopyQ | Advanced clipboard history, search, scripting and multi-format clipboard management | [CopyQ](https://github.com/hluk/CopyQ) | Strong cross-platform candidate; inspect Qt and clipboard/desktop integration requirements |
| A | KDE Connect | Phone/desktop integration: shared clipboard, notifications, file transfer, remote input and command triggers | [KDE Connect](https://github.com/KDE/kdeconnect-kde) | Useful Android companion; requires secure device pairing, network discovery and permission design |
| A | Double Commander | Dual-pane file management, batch operations and power-user file workflows | [Double Commander](https://github.com/doublecmd/doublecmd) | Cross-platform candidate; evaluate filesystem/VFS and plugin dependencies |
| B | RustDesk | Remote desktop access and remote support | [RustDesk](https://github.com/rustdesk/rustdesk) | High-value admin tool; review capture/input APIs, relay/server model, crypto and unattended-access security |
| B | ShareX | Advanced screenshots, screen recording, OCR, annotations and automated workflows | [ShareX](https://github.com/ShareX/ShareX) | Windows/.NET-oriented; use as a feature reference or investigate porting, not a direct native assumption |
| B | Microsoft PowerToys | Launcher, window zones, keyboard remapping, bulk rename, file utilities and desktop enhancements | [PowerToys](https://github.com/microsoft/PowerToys) | Windows-specific suite; evaluate individual features for native ProsenjitOS equivalents rather than importing the whole suite |
| B | AutoHotkey | Hotkeys, macros and script-based desktop automation | [AutoHotkey](https://github.com/AutoHotkey/AutoHotkey) | Windows-oriented automation ecosystem; assess a native automation API/script engine separately |
| B | OpenRGB | Unified RGB device control, profiles, SDK and CLI | [OpenRGB](https://github.com/CalcProgrammer1/OpenRGB) | Hardware-specific privileged USB/SMBus access; strict device allow-list and safety review required |
| B | PeaZip | Advanced archive manager supporting many archive formats | [PeaZip](https://github.com/peazip/PeaZip) | Cross-platform; inspect bundled backend tools and each component's licence |

### 12.2 Developer and command-line power tools

| Priority | Tool | Power-user function | Upstream source | ProsenjitOS evaluation note |
|---|---|---|---|---|
| A | btop | Interactive CPU, memory, process, disk and network resource monitor | [btop](https://github.com/aristocratos/btop) | Terminal UI; requires native process and system metrics interfaces |
| A | fastfetch | Fast system/hardware/OS information summary | [fastfetch](https://github.com/fastfetch-cli/fastfetch) | Useful diagnostic CLI; implement ProsenjitOS data providers instead of Linux-specific probes |
| A | fzf | Fuzzy finder for files, command history and arbitrary command output | [fzf](https://github.com/junegunn/fzf) | Useful shell productivity tool; needs terminal, process and filesystem support |
| A | ripgrep | Fast recursive text search with ignore rules | [ripgrep](https://github.com/BurntSushi/ripgrep) | Strong developer/admin utility; verify filesystem traversal and Unicode behavior |
| B | rclone | Sync/copy/mount data across local storage and many cloud/object-storage providers | [rclone](https://github.com/rclone/rclone) | Broad backend and credential surface; audit providers, secrets storage and network stack |
| B | restic | Encrypted, deduplicated, versioned backups to local and remote repositories | [restic](https://github.com/restic/restic) | Important backup candidate; test restore integrity, key handling and interrupted operations |
| B | BorgBackup | Deduplicated, compressed and authenticated backups | [BorgBackup](https://github.com/borgbackup/borg) | Python/C and platform assumptions need review; compare with restic before selecting a default |
| B | smartmontools | SMART/NVMe health monitoring and disk diagnostics | [smartmontools](https://github.com/smartmontools/smartmontools) | Requires storage-device pass-through and carefully scoped privileged access |
| C | TestDisk / PhotoRec | Partition recovery and file carving after data loss | [TestDisk / PhotoRec](https://github.com/cgsecurity/testdisk) | Specialist recovery utility; read-only-first workflow and explicit destructive-operation safeguards required |

**Power-user selection guidance:** prioritize CopyQ, KDE Connect, Double Commander, btop, fastfetch, fzf and ripgrep for the first advanced-desktop evaluation. Treat RustDesk, OpenRGB, rclone, restic, BorgBackup, smartmontools and TestDisk as security- or hardware-sensitive projects requiring dedicated threat, permissions and recovery reviews. PowerToys, ShareX and AutoHotkey are valuable feature references but are not assumed to build or run natively on ProsenjitOS.



## 13. Cross-platform application-category coverage

The catalogue structure was cross-checked against the application classifications used by the Microsoft Store, Ubuntu App Center / Ubuntu application guides, and Debian package sections. These stores do not use identical taxonomies: Microsoft Store categories are customer-facing, Ubuntu App Center categories are GUI-oriented, and Debian sections also include libraries, runtimes, server packages and development components. Therefore, this section uses a normalized ProsenjitOS desktop taxonomy rather than copying any one store's categories verbatim.

**Reference classifications:**
- [Microsoft Store app categories and subcategories](https://learn.microsoft.com/en-us/windows/apps/publish/publish-your-app/msi/categories-and-subcategories)
- [Ubuntu App Center / installing applications](https://help.ubuntu.com/stable/ubuntu-help/addremove-install.html)
- [Ubuntu application guides](https://help.ubuntu.com/community/Applications)
- [Debian Policy: archive sections](https://www.debian.org/doc/debian-policy/policy#s-subsections)
- [Debian package section directory](https://packages.debian.org/stable/)

### 13.1 Normalized application categories

| ProsenjitOS category | Examples of app types to catalogue |
|---|---|
| Internet and communication | Web browsers, email, calendar, chat, video meetings, RSS, download managers |
| Office and productivity | Word processing, spreadsheets, presentations, PDF, notes, tasks, time tracking |
| File and storage management | File managers, search, sync, cloud storage, archive tools, duplicate finder |
| System administration | Task/process manager, system monitor, services, logs, startup manager, user/account tools |
| Hardware and diagnostics | CPU/RAM/device information, SMART/NVMe, sensors, battery, firmware and peripheral utilities |
| Networking and remote access | SSH, RDP/VNC, remote support, packet analysis, DNS tools, bandwidth monitor, VPN clients |
| Security and privacy | Password managers, encryption, firewall, malware scanning, authenticator, secure deletion |
| Backup and recovery | Versioned backup, imaging, restore, partition recovery, file recovery |
| Developer tools | IDEs, editors, compilers, debuggers, Git clients, API clients, database clients, diff/merge |
| Terminal and automation | Terminal emulators, shells, command-line utilities, scripting, hotkeys, workflow automation |
| Graphics and publishing | Raster/vector editors, drawing, photo management, layout, fonts, 3D and CAD |
| Audio and video | Players, codecs, audio editors, DAWs, video editors, capture, streaming, transcoding |
| Science and engineering | GIS, electronics/PCB, simulation, mathematics, statistics, research and lab tools |
| Education and reference | E-books, dictionaries, language learning, typing tutors, study and reference apps |
| Accessibility and input | Screen readers, magnifiers, speech input, on-screen keyboard, input methods |
| Personalization | Themes, wallpapers, icon/font management, window tiling and desktop extensions |
| Printing and scanning | Printer management, scanner UI, OCR, document capture and PDF workflows |
| Virtualization and compatibility | Virtual machines, emulators, container tools and application compatibility tooling |
| Games and game utilities | Game launchers, libraries, controller configuration, streaming and performance overlays |

### 13.2 Additional application candidates identified from category-gap review

The following projects expand areas that were thin or missing in earlier catalogue sections. A subset of their GitHub repository targets was checked for existence; this is not a complete link audit, licence, security or ProsenjitOS compatibility approval.

| Priority | Application | Category / purpose | Upstream source | ProsenjitOS evaluation note |
|---|---|---|---|---|
| B | QGIS | GIS mapping and geospatial analysis | [QGIS](https://github.com/qgis/QGIS) | Large Qt/GIS dependency stack; specialist desktop |
| B | FreeCAD | Parametric 3D CAD | [FreeCAD](https://github.com/FreeCAD/FreeCAD) | Complex native graphics and geometry dependencies |
| B | KiCad | Electronic schematic and PCB design | [KiCad official source](https://gitlab.com/kicad/code/kicad) | Official development repository is on GitLab; the GitHub repository is a read-only mirror and does not accept project pull requests. Check submodules, bundled third-party sources and library/artwork licences separately |
| B | Xournal++ | Handwritten notes and PDF annotation | [Xournal++](https://github.com/xournalpp/xournalpp) | Useful tablet/stylus and document workflow |
| B | Tesseract OCR | OCR engine and command-line recognition | [Tesseract](https://github.com/tesseract-ocr/tesseract) | Engine/library candidate; pair with a separate GUI if required |
| B | OCRmyPDF | Add searchable OCR text layers to scanned PDFs | [OCRmyPDF](https://github.com/ocrmypdf/OCRmyPDF) | Python and external PDF/OCR toolchain required |
| B | Nextcloud Desktop | Desktop cloud-file synchronization | [Nextcloud Desktop](https://github.com/nextcloud/desktop) | Network, sync-conflict and credential-storage review required |
| B | virt-manager | Virtual machine management GUI | [virt-manager](https://github.com/virt-manager/virt-manager) | Designed around libvirt; use as a feature reference unless ProsenjitOS has compatible virtualization services |
| C | QEMU | Machine and device emulation / virtualization | [QEMU](https://github.com/qemu/qemu) | Major low-level project; assess host CPU virtualization and device model requirements |
| B | GNOME Disks | Disk and storage device management | [GNOME Disks](https://github.com/GNOME/gnome-disk-utility) | Use as UX reference; privileged storage operations need confirmation and safeguards |
| B | Rescuezilla | Disk imaging, backup and restore UI | [Rescuezilla](https://github.com/rescuezilla/rescuezilla) | Recovery environment and low-level block-device assumptions need review |
| B | Orca | Screen reader with speech and refreshable Braille output | [GNOME Orca mirror](https://github.com/GNOME/orca) | Read-only GitHub mirror; depends on AT-SPI, GTK/Python and speech/Braille services. ProsenjitOS needs an accessibility API before this can work |
| B | KMag | Screen magnifier | [KDE KMag](https://github.com/KDE/kmag) | KDE/Qt desktop integration required; useful as a feature reference |
| B | IBus | Input-method framework for multilingual text entry | [IBus](https://github.com/ibus/ibus) | Linux/Unix framework; requires native input-method service and text-input protocol |
| B | Fcitx 5 | Cross-platform input-method framework | [Fcitx 5](https://github.com/fcitx/fcitx5) | Supports Linux/BSD X11/Wayland; requires a compatible compositor/text-input integration |
| B | Variety | Wallpaper downloader and manager | [Variety](https://github.com/varietywalls/variety) | Linux desktop-environment specific; use as a feature reference until native wallpaper APIs exist |
| C | Heroic Games Launcher | GOG, Amazon and Epic Games library/launcher | [Heroic Games Launcher](https://github.com/Heroic-Games-Launcher/HeroicGamesLauncher) | GPL-3.0; many Windows games rely on Wine/Proton. Feature reference only; do not make Wine/Proton a ProsenjitOS runtime dependency |




### 13.3 Category coverage policy

- Maintain a category index even when no application has yet been selected for a category.
- Mark each category as **Covered**, **Partial**, or **Gap** only after checking the actual catalogue entries.
- Do not add several applications that perform the same job unless there is a clear reason (different workflow, licence, format support or platform reach).
- Keep GUI applications, command-line tools, background services, libraries and developer dependencies distinguishable; a Debian package section may contain all of these.
- Do not equate an app-store listing or package availability with permission to redistribute, or with ProsenjitOS compatibility.
- For Windows-only applications, record whether the item is a Windows compatibility target, a feature reference, or a candidate for a native reimplementation. Do not assume Wine or a Windows kernel dependency.

### 13.4 Current category coverage matrix (catalogue-only assessment)

This matrix measures whether the current catalogue contains at least one relevant application or planned native component for the category. **Covered** means representative entries exist, not that the category is complete or any application runs on ProsenjitOS. **Partial** means some important subtypes or workflows are still absent. **Gap** means no meaningful representative is currently listed.

| Category | Status | Existing catalogue evidence | Main remaining gap |
|---|---|---|---|
| Internet and communication | Covered | Firefox, Thunderbird, Element, Signal, MDM | Video-meeting client, RSS reader |
| Office and productivity | Covered | WordCraft, GridCraft, DeckCraft, PdfCraft, Joplin, Calibre, Super Productivity | Validate document-format fidelity and calendar workflow |
| File and storage management | Covered | Double Commander, PeaZip, 7-Zip, Syncthing, Nextcloud Desktop, LocalSend, Filelight | Dedicated file search and duplicate-file finder |
| System administration | Partial | btop, fastfetch, Timeshift, BleachBit; native Task Manager, Settings and System Monitor planned | Service/log viewer, startup manager, user/account administration |
| Hardware and diagnostics | Partial | smartmontools, OpenRGB, KDiskMark, fastfetch | Sensors, battery health, firmware and peripheral diagnostics |
| Networking and remote access | Covered | RustDesk, Remmina, OpenSSH, Wireshark, Nmap, KDE Connect | Dedicated DNS, bandwidth and VPN-client UX |
| Security and privacy | Partial | KeePassXC, VeraCrypt, Signal, OpenSSH | Firewall UI, malware scanning, authenticator and secure-delete utility |
| Backup and recovery | Covered | restic, BorgBackup, Timeshift, Rescuezilla, TestDisk/PhotoRec; native Backup planned | Select one default backup workflow and prove restore reliability |
| Developer tools | Covered | VSCodium, Geany, Git, Qt Creator, DBeaver, Meld | Debugger/profiler and API-client choices |
| Terminal and automation | Partial | fzf, ripgrep, btop, fastfetch; native Terminal planned; AutoHotkey as reference | Native shell/terminal emulator and supported automation engine |
| Graphics and publishing | Covered | GIMP, Krita, Inkscape, Blender, Scribus, darktable, digiKam, PhotoCraft, VectorCraft, QGIS, FreeCAD, KiCad | Font management and colour-management workflow |
| Audio and video | Covered | VLC, mpv, Audacity, OBS Studio, Kdenlive, Shotcut, HandBrake | Audio/video device-control and codec integration |
| Science and engineering | Partial | QGIS, FreeCAD, KiCad | Scientific calculator/CAS, statistics and simulation tools |
| Education and reference | Partial | Calibre and Xournal++ | Dictionary, language-learning, typing-tutor and study apps |
| Accessibility and input | Partial | Orca, KMag, IBus, Fcitx 5 | ProsenjitOS-native accessibility API, speech/Braille services and input-method protocol are not yet established |
| Personalization | Partial | Variety (Linux feature reference) | Native theme, wallpaper, icon/font and window-layout controls |
| Printing and scanning | Partial | Tesseract OCR, OCRmyPDF, Xournal++ | Printer queue/configuration and scanner application |
| Virtualization and compatibility | Partial | QEMU, VirtualBox, virt-manager | ProsenjitOS-native virtualization service and app-compatibility tools |
| Games and game utilities | Partial | Heroic Games Launcher (feature reference) | Decide whether gaming is in initial desktop scope; native game/runtime and anti-cheat support remain unproven |

**Coverage count:** 8 Covered, 11 Partial, 0 Gap (19 categories total). This is a catalogue classification only; it is not a completion score for ProsenjitOS.

### 13.5 Recommended next catalogue priorities

1. **Accessibility and input:** define accessibility requirements before selecting individual apps; screen-reader and magnifier support must be designed into the desktop and toolkit, not bolted on as standalone utilities.
2. **System administration + hardware diagnostics:** identify native service/log, startup, sensor and battery interfaces first; third-party monitors cannot be reliable until those OS APIs exist.
3. **Printing and scanning:** evaluate a printer queue/configuration UI and scanner workflow, while treating OCR as a separate document-processing capability.
4. **Education and reference:** shortlist dictionary, language-learning and typing-tutor projects only after checking maintenance, offline support and language coverage.
5. **Personalization:** decide which theme, wallpaper, icon, font and window-layout controls belong in ProsenjitOS Settings versus separate applications.
6. **Games and virtualization:** keep these as later scope decisions; do not add launchers or virtualization front ends until the underlying platform services and security model are defined.

The new candidates above reduce the catalogue-only Gap count, but they do not close any ProsenjitOS platform capability. Further additions should focus on the highest-impact Partial categories only after checking canonical repositories, licence, maintenance and dependency footprint.
