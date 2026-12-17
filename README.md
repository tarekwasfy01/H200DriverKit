# H200 DriverKit

Experimenteller macOS-DriverKit-Treiber für Dell H200 im IT-Modus
(PCI `1000:0072`, Subsystem `1028:1f1c`). Der DEXT verwendet den gemeinsamen
MPI2/SCSI-Kern aus `src/`. Die ältere KEXT-Implementierung bleibt im Repository
für Vergleiche erhalten.

**Hardwarestatus (2026-12-17):** Build 18 (`0.4.14`) bleibt aktiviert. Der H200 erreicht IOC-Zustand `OPERATIONAL`, aber sein erster `EVENT_NOTIFICATION`-Request (MPI2 Function 7, SMID 2) läuft nach 60 Sekunden ohne Reply ab; Laufwerke erscheinen nicht. Build 19 (`0.4.15`) erweitert die Timeout-Logs um den wartenden Reply-Descriptor, Ringindizes, Request-Descriptor und Request-Wörter. Es ist lokal gebaut, signiert, geprüft und unter `/Applications/H200Host.app` installiert, aber macOS hat es noch nicht registriert. Der Aktivierungsrequest endet mit `OSSystemExtensionErrorDomain` Code 4. Build 18 wurde in Systemeinstellungen ausgeschaltet, `kernelmanagerd` verweigert den Stopp jedoch mit Code 38; macOS führt es als „terminating for disable but still running“. Build 17 hängt weiterhin bei „terminating for upgrade via delegate“. Das Sysext-Log weist beide alten Einträge aus. Ein Neustart ist erforderlich, damit macOS die ausstehenden Stopps abschließt; danach Build 19 über H200Host aktivieren und die neuen Timeout-Diagnosen auslesen. Die Build-19-Hardwarediagnose liegt noch nicht vor. `codesign --verify` besteht außerhalb der eingeschränkten Sandbox. Keine Laufwerke wurden beschrieben.

**Deactivate** sendet eine Deaktivierungsanfrage an macOS. Für v0.4.9
akzeptierte macOS die Anfrage, verschob den Abschluss aber auf den nächsten
Neustart. Im Log verweigerte `kernelmanagerd` das Beenden mit Code 38.
Der Treiber erhielt keinen `Stop`-Aufruf. Bei einer erforderlichen
Autorisierung öffnet die App die Systemeinstellungen.

Der aktuelle Bring-up-Build hat Debug-Logging aktiviert. Schreibende und
unbekannte SCSI-Befehle bleiben standardmäßig gesperrt. Trotzdem kann ein
Hardwaretest Controller und angeschlossene Laufwerke kurz offline nehmen.
Keine System-, EFI- oder OpenCore-Laufwerke am H200 für einen Ersttest verwenden.

Der letzte Crashreport bestätigte einen Cleanup-Absturz durch
`Cancel(nullptr)`; beide Dispatch-Source-Cancel-Aufrufe verwenden nun gültige
No-op-Callbacks. Die Offline-Tests bestehen. Nach dem Neustart erneut
`systemextensionsctl list`, den H200-Kernel-Log und den IORegistry-Unterbaum
prüfen.

## Build und Prüfung

```sh
./tests/verify-offline.command
./tools/verify-driverkit.command
./tools/build-driverkit.sh --bringup --debug
```

Der letzte Befehl erzeugt ein **unsigniertes** Entwicklungsbundle unter
`build/driverkit/H200Host.app`. Er installiert oder aktiviert nichts.
Ohne Optionen bleibt die Controller-Initialisierung deaktiviert.
`--probe` erlaubt ausschließlich das Lesen von IOC Facts, `--bringup`
aktiviert Initialisierung und SCSI, `--debug` ergänzt Diagnosemetadaten.
Die Optionen beeinflussen nur das erzeugte Bundle.

## Implementierung und Grenzen

- PCI-Matching, BAR-Zugriff, DMA, MSI, IOC-Initialisierung, Discovery und
  SCSI-Completion sind im DriverKit-Adapter verdrahtet.
- Die SCSI-Controller-Initialisierung meldet die erforderlichen
  DMA-Grenzen an DriverKit. Der Adapter fordert einen Datenabschnitt pro
  Auftrag mit vier Byte Ausrichtung an.
- Task Management, Watchdog, Event-ACK und Topologieabgleich sind vorhanden.
  Bei Fehlern wird I/O gestoppt und ein bestätigter IOC-Reset vor Freigabe
  von DMA verlangt. Ein fehlgeschlagener Reset hält Speicher zurück.
- Entfernte Target-IDs werden während derselben Sitzung nicht neu vergeben.
  Bei ausgeschöpften IDs stoppt der Treiber die Verarbeitung.
- Sleep/Wake versucht nach bestätigtem Reset und erneuter PCI-Prüfung eine
  Wiederaufnahme mit stabilen Target-IDs. Bei Fehlern bleibt I/O gestoppt.
  Dieser Pfad ist nur offline geprüft.
- Schreibende und unbekannte CDBs sind standardmäßig gesperrt. Eine einzelne
  SAS-Adresse lässt sich über `H200WritableSASAddress` in der Personality
  freigeben. Nur eine ausdrücklich identifizierte entbehrliche Testplatte
  eintragen. Das ist keine Garantie gegen Firmware- oder Gerätefehler.
- Laufzeitverhalten, Signing, Aktivierung, DMA-Kohärenz und echte
  Hotplug-/Recovery-Abläufe bleiben auf Hardware zu prüfen.

## Entwicklungssignatur

Für die Signatur werden ein gültiges lokales Code-Signing-Zertifikat sowie
passende DriverKit- und Host-Development-Profile benötigt. Die Profile und
privaten Schlüssel gehören nicht ins Repository.

```sh
./tools/sign-development.py --identity "NAME DER SIGNIERIDENTITÄT" \
  --driver-profile /pfad/zum/driver.provisionprofile \
  --host-profile /pfad/zum/host.provisionprofile
```

Die Ausgabe liegt unter `build/signed/H200Host.app`. Das Skript schreibt die
Entitlements als XML-Plist, erzeugt XML- und DER-Slots und prüft die CMS-
Signatur, das Profilzertifikat sowie die eingebetteten Werte. Diese lokale
Prüfung trennt kryptografische Integrität von macOS' System-Trustprüfung.
`codesign --verify` prüft zusätzlich den aktuellen System-Trust, der auf dem
Testrechner derzeit fehlschlägt. Apple prüft die tatsächliche Berechtigung
bei der Aktivierung. Die Host-App bietet eine manuelle Aktivierung und
Deaktivierung. Eine Development-Signatur erlaubt keine allgemeine Verteilung.

```sh
./tools/verify-signed.py build/signed/H200Host.app
```

Liegt die lokale Signieridentität als Schlüssel und Zertifikat vor, kann
`tools/sign-with-temporary-keychain.py` diese für die Signatur vorübergehend
importieren. Die Optionen zeigt `--help`. Das Skript entfernt den temporären
Schlüsselbund anschließend und stellt die Suchliste wieder her. Schlüssel und
Profile dürfen außerhalb des Repositories verbleiben.

Signierte lokale Bundles und Profile liegen unter `build/` und werden nicht
versioniert. `--probe` führt keine IOC-Initialisierung aus. Auch die Probe
benötigt eine System-Extension-Aktivierung. `--bringup` kann den Controller
initialisieren und bei Fehlern zurücksetzen. Vor einem Hardwaretest alle
angeschlossenen Laufwerke eindeutig identifizieren.

## Diagnose

```sh
./tools/collect-boot-logs.py
```

Der Sammler exportiert H200-Meldungen der ersten zehn Minuten nach dem Start lokal nach
`~/Library/Logs/H200DriverKit` und behält höchstens zehn Dateien für bis
zu 30 Tage. Der Treiberschalter `H200Debug` ergänzt Metadaten ohne
SCSI-Datenpuffer. Die System-Logaufbewahrung und Zugriffsrechte können
Einträge begrenzen. Mit `--full-boot` kann die gesamte Sitzung abgefragt
werden. Die Abfrage kann bei großen Logarchiven das Zeitlimit erreichen.

Für eine Sammlung bei jeder Benutzeranmeldung lässt sich der LaunchAgent
optional installieren und wieder entfernen.

```sh
./tools/install-boot-logger.py install
./tools/install-boot-logger.py remove
```

Die Installation wurde beim Build nicht vorgenommen. Vor dem Verschieben des
Checkouts den Agent entfernen und am neuen Ort erneut installieren.

## Struktur und Lizenzen

- `src/` – gemeinsamer Protokollkern und älterer KEXT-Adapter
- `driverkit/` – DEXT, Host-App, Entitlements und Kompatibilitätsheader
- `H200DriverKit.xcodeproj/` – Xcode-Projekt
- `tests/` – Offline-Simulationen und Prüfungen
- `vendor/mpi2/` – MPI2-Header
- `licenses/`, `NOTICE`, `LICENSE` – Upstream-Hinweise und BSD-2-Clause

Die älteren KEXT-Dokumente unter `docs/` beschreiben den separaten
KEXT-Prototyp und dessen Testverfahren.

## KEXT-Testbuild

```sh
./tools/build-kext-readonly.sh
./tools/check-kext.sh
```

Der Build aktiviert ausschließlich den H200-SCSI-Pfad mit gesperrten
schreibenden CDBs und aktiviertem Debug-Logging. Er installiert nichts.
`check-kext.sh` führt `kmutil print-diagnostics` ohne Staging aus. Beim
lokalen unsignierten Build meldet macOS ungültige Dateieigentümer und eine
fehlende Signatur. Die Symbolauflösung weist außerdem auf zwei Referenzen
aus `com.apple.kpi.private` hin. Dieser KEXT ist für eine reguläre Verteilung
noch ungeeignet. Ein KEXT-Ladeversuch wurde nicht durchgeführt. Ein regulärer
KEXT-Test auf aktuellen macOS-Versionen erfordert Systemfreigabe und meist
einen Neustart. Die EFI bleibt unverändert.

## PCI-Freigabe auf dem getesteten System

Version 0.4.0 begrenzt das PCI-Entitlement auf `1000:0072`. Beim Start meldete
macOS weiterhin `provider entitlements check failed`. Der H200 besitzt in
IORegistry eine `built-in`-Property mit dem Wert `00`. Die veröffentlichte
[Apple-Implementierung von IOPCIDevice](https://github.com/apple-oss-distributions/IOPCIFamily/blob/main/IOPCIDevice.cpp)
prüft an dieser Stelle auf die Existenz der Property und verlangt zusätzlich
`com.apple.developer.driverkit.builtin`. Das lokale Profil enthält diese
Freigabe nicht. Ob Apple sie für dieses Projekt erteilen kann, muss Apple
bestätigen. Der veröffentlichte Quellstand muss dem installierten Kernel nicht
vollständig entsprechen. Die EFI blieb unverändert. Die aktivierte Erweiterung
lief nach der PCI-Ablehnung nicht. Ihre Deaktivierung erforderte eine weitere
macOS-Autorisierung und wurde nicht abgeschlossen.

Eine lesende Zusammenfassung ohne Seriennummern oder rohe Systemlogs liefert
`./tools/diagnose-h200.py`. Für eine Anfrage bei Apple eignen sich die PCI-ID,
Subsystem-ID, die `built-in`-Eigenschaft und die genannte Fehlermeldung. Die
Anfrage sollte klären, ob eine passende DriverKit-Builtin-Freigabe für diese
Hardware erhältlich ist.

Falls Apple den String `com.apple.developer.driverkit.builtin` im
PCI-Entitlement des Entwicklungsprofils gewährt, kann die Signatur mit
`--builtin` bei `tools/sign-development.py` oder
`tools/sign-with-temporary-keychain.py` erstellt werden. Ohne diese Freigabe
bricht die Signierung ab. `tools/verify-signed.py --builtin <App>` prüft die
Variante. Eine bloße Änderung der Entitlements-Datei erteilt keine Berechtigung.

Für Apple eignet sich folgende Anfrage im
[Developer Support](https://developer.apple.com/contact/)

> Our development-signed PCI/SCSI DriverKit extension matches a Dell H200
> (PCI 1000:0072, subsystem 1028:1f1c). macOS reports “provider entitlements
> check failed”. The provider has a `built-in` property with data `00`.
> The published IOPCIDevice implementation checks for the
> `com.apple.developer.driverkit.builtin` string in the PCI entitlement array.
> Can Apple authorize this capability for our development profile, and what
> is the supported request and signing procedure for this hardware?
