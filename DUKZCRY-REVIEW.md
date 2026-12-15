# Dukzcry SASMegaRAID und H200

## Ergebnis

Der bereitgestellte SASMegaRAID-Quellcode unterstützt MegaRAID-Controller. Das mitgelieferte README schließt Controller ohne MegaRAID-Firmware und Fusion-MPT ausdrücklich aus. Der Kext verwendet `1000:0073` für SAS2008 im MegaRAID-Modus. Der H200 im IT-Modus meldet `1000:0072` und benötigt MPI2/Fusion-MPT. Ein geänderter PCI-Match reicht deshalb nicht. Die vorhandene `mps`-basierte Implementierung bleibt der passende Ausgangspunkt.

## Was wir verwenden

- `SASMegaRAID.cpp` dient als Referenz für den Lebenszyklus von `IOSCSIParallelInterfaceController`, SCSI-Task-Abschluss, DMA-Constraints und Interrupt-Behandlung.
- Die Prüfung von `ReportHBAConstraints` hat eine zusätzliche Debug-Ausgabe für die veröffentlichten DMA-Grenzen angestoßen.
- Der Umgang mit `SYNCHRONIZE CACHE` wurde mit unserer MPI2-Weiterleitung verglichen. Neue Simulatortests prüfen, dass Cache-Befehle beim schreibgeschützten Target gesperrt bleiben und beim freigegebenen Target unverändert als SCSI-Request codiert werden. Die tatsächliche Cache-Dauerhaltbarkeit braucht Hardwaretests.
- MegaRAID-spezifische Initialisierung, MFI-Frames, logische Laufwerke und Management-Kommandos werden nicht in den IT-Treiber übernommen. Die alte Quelle enthält außerdem keine erkennbare Lizenzdatei. Vor einer direkten Codeübernahme muss die Lizenz geklärt werden.

## Geprüfte Dateien

Die Quelle aus `osx-goodies-1.2.tar.gz` liegt als lokale Referenz unter `work/reference/dukzcry-osx-goodies-1.2/raid/`. Sie wird nicht mitgebaut. SHA-256 des Archivs ist `ff6f073220d7e0bef1fd27299364fca18f9a86aad458a5c49a94495ce89a759f`.

| Archiv | Befund |
|---|---|
| `SASMegaRAID.zip` | x86_64-Kext, Match enthält `0073`, kein `0072` |
| `Full Debug.zip`, `IO Debug.zip` | x86_64-Kexts mit derselben PCI-Auswahl |
| `Uncontiguous enumeration.zip` | x86_64-Kext mit derselben PCI-Auswahl |
| `i386.zip` | Enthält Varianten mit x86_64 und i386 |
| `Unsafe settings unlocked.zip` | Nur eine `Info.plist`, kein ausführbarer Kext |
| `Release.zip` | Installer-Paket mit Installationsskript, nicht ausgeführt |

Keines der alten Binärpakete wurde geladen oder installiert. Die untersuchten Plists verwenden teilweise `com.apple.driver.SASMegaRAID` als Bundle-ID. Das ist für ein eigenes Projekt kein geeigneter Bezeichner. Die alte Architektur und die x86_64-Datei allein belegen keine Kompatibilität mit dem aktuellen macOS.

## Weitere Links

Das [HP-OpenCore-Projekt](https://github.com/BillDH2k/Hackintosh-HP-Z440-Z640-Z840-OpenCore) nennt Astek-Fusion-Kexts für den Z840. Das README belegt keine Unterstützung für den H200 im IT-Modus. [ELANSMBus](https://github.com/gokula/ELANSMBus) bedient SMBus-Touchpads und enthält keinen SAS-Treiber. Im [Forum](https://www.insanelymac.com/forum/topic/285197-driver-for-lsi-megaraid-sas-family/) beschreibt Dukzcry den Kext für MegaRAID. Die Trennung der PCI-IDs bestätigt auch die [Red-Hat-Dokumentation](https://docs.redhat.com/pt-br/documentation/red_hat_enterprise_linux/7/html/7.8_release_notes/deprecated_functionality).

## Prüfung

Der x86_64-Kext wurde neu gebaut und mit `kmutil libraries` geprüft. Die Simulatortests einschließlich der Cache-Befehle bestanden mit AddressSanitizer und UndefinedBehaviorSanitizer. Der H200 wurde dabei noch nicht mit diesem Kext getestet.
