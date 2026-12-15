# Ersttest H200: Gerätezuordnung, Read-only und gezielte Datei-I/O

## Aktueller Stand

- Dell H200/SAS2008 `1000:0072`, Subsystem `1028:1f1c` ist in der PCI-IORegistry sichtbar.
- Das normale Projektbundle lässt den SAS-Treiber gesperrt.
- `test-assets/prepare-first-test.command 0 on` erstellt ein getrenntes Testbundle: SAS aktiv, Debug an, alle Targets strikt read-only. Der zweite Parameter `off` schaltet Detail-Logs ab.
- `test-assets/prepare-first-test.command N on` mit `N` von 1 bis 127 erstellt eine Variante, die schreibende oder unbekannte CDBs nur an diesem einen SAS-Target zulässt. Andere Targets bleiben gefiltert.
- Kein Bundle wurde in eine EFI kopiert oder geladen.
- `./test-assets/verify-offline.command` prüft beide Simulatoren, baut das Debug-on-Bundle und prüft dessen Kernel-Symbole. Der aktuelle Ersttest liegt in `work/first-test/target-0-debug-on/build/H200Probe.kext`.
- Aktuelle Bestandsaufnahme: `disk2s3` ist `OC_EFI`, aber nicht mountbar; `diskutil info` meldet 0 B Dateisystemgröße. Bis das lesend diagnostiziert und wieder mountbar ist, keine EFI-Änderung ausführen.
- Read-only-Prüfung mit `sudo ./test-assets/diagnose-oc-efi-readonly.command` starten. Das Skript findet `OC_EFI` anhand des Volume-Namens und führt `fsck_msdos -n` aus; es mountet und repariert nichts.

## Automatische Logs pro Start

`H200Debug` ist in den normalen Personality-Einträgen standardmäßig `false`. Im Testbundle ist der Schalter standardmäßig an. Der Kext protokolliert damit Startphasen, PCI-/IOC-Werte, Queue-Layout, CONFIG-/Discovery-Ergebnis, Target-ID/SAS-Adresse, SCSI-Opcode/Größe/Richtung, Completions, Interrupts, Task-Management und Recovery. Datenpuffer und vollständige CDBs werden nicht ausgegeben.

Der LaunchAgent ist im Benutzerkonto eingerichtet und wurde bereits ausgeführt. Beim Benutzer-Login nach jedem Boot werden `log show`, der H200 Kernel-Log, vollständige IORegistry, PCI-Übersicht, geladene Kexts und Disk-Liste als lokales Archiv unter `~/Library/Logs/H200Probe/` gesichert. Der erste Lauf ist bestätigt: `boot-365005.tar.gz`. `system_profiler` und `log show` haben jeweils ein Zeitlimit von 45 Sekunden, damit ein langsamer Systemdienst den Sammler nicht blockiert; trotzdem wird ein Teillog archiviert. Der Sammler ist pro Boot idempotent und behält die letzten zehn Archive, höchstens 30 Tage. Die IORegistry kann Seriennummern und SAS-Adressen enthalten; Verzeichnis und Archive sind privat (`700`/`600`). Vor dem Teilen redigieren. `./test-assets/uninstall-boot-log-agent.command` entfernt den Agent, lässt bestehende Archive liegen.

## Vor dem ersten Boot

1. Im normalen Terminal `./test-assets/inventory-disks-readonly.command` ausführen. Der Bericht enthält zur Zuordnung lokale Laufwerksdetails einschließlich Seriennummern; vor dem Teilen Seriennummern redigieren.
2. H200-Laufwerke anhand Verkabelung, Modell/Seriennummer und nach dem Test anhand der IORegistry-Zuordnung eindeutig zuordnen. Das lokale Agent-Ausführungsfenster kann DiskManagement nicht verwenden; `diskutil` muss im normalen Terminal funktionieren.
3. Prüfen, ob ein H200-Gerät/macOS-Volume derzeit gemountet oder als Startvolume verwendet wird. Der Treiber übernimmt und initialisiert den H200 beim Start neu. Das kann alle Geräte an diesem Controller vorübergehend offline nehmen.
4. `test-assets/prepare-first-test.command 0 on` bauen lassen. Danach `sudo ./test-assets/install-readonly-to-oc-efi.command` ausführen, wenn die getrennte `OC_EFI` unter `/Volumes/OC_EFI` gemountet ist. Das Skript sichert `config.plist`, kopiert nur das read-only Bundle, fügt eine `Kernel -> Add`-Zeile an und lässt `OC_RTX_TEST`/NVRAM unangetastet. Rückweg: `sudo ./test-assets/rollback-oc-efi-test.command <Backup-Verzeichnis>`.
5. Beim Neustart explizit `OC_EFI` auswählen. Die laufende EFI bleibt die bekannte Rückfallebene.

Zum Abschalten der Debug-Spuren ein read-only Bundle mit `./test-assets/prepare-first-test.command 0 off` erstellen und mit `sudo ./test-assets/replace-write-target-on-oc-efi.command 0 off` austauschen. Target 0 behält die Schreibsperre auf allen Geräten.

## Read-only-Erstlauf

Nach Boot `./test-assets/collect-first-test.command` ausführen. Die Logs enthalten die H200-PCI-Instanz, den aktiven Kext, SAS-Ziel-IDs/SAS-Adressen und Blockgeräte. Der Treiber veröffentlicht `H200ReadOnlyEnforced=true` und `H200WritableTestTarget=0`. Nur Inquiry-, Capacity- und Read-CDBs werden gesendet; alle anderen Kommandos werden vor DMA-Setup und Submission verworfen.

Der Read-only-Lauf prüft Initialisierung, Discovery, Target-Publikation, lesende SCSI-Kommandos und Interrupt-Completions, die macOS tatsächlich auslöst. Er führt keine schreibenden SCSI-Kommandos aus. Der Kernel-Log muss `SAS2008 IOC initialized` und die erwartete Endgerätezahl zeigen. Die SAS-Target-ID muss sich in `SCSI-targets.ioreg.txt` dem SAS-Adresseintrag und in `block-storage.ioreg.txt` dem Disk/Volume zuordnen lassen.

## Temporärer Datei-Schreibtest je H200-Volume

Für jedes H200-Volume einzeln:

1. Zuerst die Target-ID und den Mountpoint eindeutig zuordnen. Keine System-, Recovery-, Preboot-, EFI- oder OpenCore-Volumes verwenden.
2. `./test-assets/prepare-first-test.command <target-id> on` ausführen, danach `sudo ./test-assets/replace-write-target-on-oc-efi.command <target-id> on` aufrufen und neu booten. Die InfoRegistry muss genau diese `H200WritableTestTarget`-ID zeigen. Das Replace-Skript sichert das vorherige Bundle und lässt die OpenCore-Konfiguration unangetastet.
3. `./test-assets/test-volume-file-write.command <target-id> /Volumes/<H200-Volume> [MiB]` ausführen. Standard sind 16 MiB, maximal 256 MiB. Das Skript prüft H200-Controller und Target-ID, zeigt Volumeinformationen, verlangt eine exakte interaktive Bestätigung, schreibt eine temporäre Datei, synchronisiert, vergleicht sie bytegenau und entfernt die Testdatei.
4. Für das nächste H200-Volume wiederholen und nur dessen Target-ID freischalten.

Die freigeschaltete Target-ID erlaubt alle SCSI-CDBs an genau diesem Ziel, damit normale Dateisystem-I/O funktioniert. macOS kann daher neben der Testdatei Dateisystemmetadaten ändern. Andere H200-Targets bleiben read-only gefiltert. Das Skript verweigert bekannte System-/EFI-Mountpoints und schreibt nie direkt auf `/dev/disk*`.

Vor und nach der Bestätigung prüft das Skript zusätzlich die physischen Datenträger des Volumes gegen die Target-Zuordnung in der IORegistry. Bei unklarer Zuordnung oder geschützten Volumes bricht es ab. Diese Zuordnung ist bisher nur mit simulierten Daten geprüft.

## Was damit noch nicht getestet ist

Datei-I/O und ein erfolgreicher Readback testen keine gezielte Fehlerbehandlung. Task-Management/Abort, IOC-Reset-Recovery, Schlaf-/Aufwachzyklen, echte Hotplug-Rennen, volle Queue-Last und Schreib-/Flush-Verhalten nach Stromverlust brauchen separate kontrollierte Testfälle. Hotplug oder Reset können andere H200-Geräte unterbrechen. Einen absichtlichen Recovery-/Hotplug-Test daher erst nach einem erfolgreichen normalen Read- und Datei-I/O-Lauf planen.
