# ACPI-Untersuchung des H200

## Datenbasis

Untersucht wurden DSDT und SSDT-1 bis SSDT-7 aus dem vorhandenen EFI-Backup mit SysReport. Der Dump ist historisch. Er belegt den damaligen Tabellenstand; die Übereinstimmung mit den aktuell geladenen Tabellen ist noch zu prüfen. Die AML-Dateien wurden mit lokal gebautem ACPICA iASL disassembliert. Die vollständigen Tabellen bleiben außerhalb des Repositories.

## Befunde

- Der laufende H200 `1000:0072` liegt unter `\_SB.PCI0.PEG1.PEGP` (PCI 02:00.0). Bridge und Endpunkt haben im IORegistry jeweils `built-in = <00>`.
- In der DSDT enthält `PEG1` eine `_PRT`-Methode und das Kind `PEGP` mit `_ADR = 0`. In diesem Bereich ist kein `_RMV` definiert.
- SSDT-3 ergänzt `PEG1` unter anderem um `_DSM` für die Device Labeling Interface und `PEG1.PEGP` um PCI-Konfigurationsfelder und `_PRW`. Das untersuchte Endpunkt-Scope enthält keine `_DSM`- oder `_RMV`-Methode.
- In den disassemblierten Tabellen wurde kein wörtlicher `built-in`-String gefunden. Das schließt dynamisch erzeugte Werte oder weitere Tabellen nicht aus.
- In der aktiven EFI-Geräteeigenschaftsdatenbank wurde kein `built-in`-String gefunden.
- Direkter Vergleich im laufenden IORegistry: NVIDIA-Funktion 0 (`10de:1e81`) hat ein ACPI-Objekt `PEG0.PEGP` und `built-in`. NVIDIA-Funktionen 1 bis 3 (`10de:10f8`, `10de:1ad8`, `10de:1ad9`) haben weder ein ACPI-Geräteobjekt noch `built-in`. Der H200 `1000:0072` hat wie die GPU-Funktion 0 beides. Das Muster stützt die Hypothese, dass die Zuordnung zwischen ACPI-Geräteknoten und PCI-Funktion relevant ist. Es beweist noch nicht, dass die ACPI-Knotenpräsenz allein die Eigenschaft verursacht.

## Schlussfolgerung

Die Herkunft des Keys ist weiterhin offen. Ein `_RMV`-SSDT hat anhand dieser Daten keine belegte Wirkung auf die DriverKit-Prüfung. Vor Änderungen sind die aktuellen ACPI-Tabellen mit dem historischen Dump zu vergleichen. Ein Kernel-Patch würde die Prüfung verändern und kann den Start beeinträchtigen.

## Isolierter `_STA`-Versuch

`experiments/ACPI/SSDT-H200-Hide-ACPI-Node.dsl` ergänzt ausschließlich `\_SB.PCI0.PEG1.PEGP` um `_STA`, das `Zero` zurückgibt. Ziel ist zu prüfen, ob macOS dadurch den ACPI-Knoten auslässt, während `IOPCIFamily` den physischen H200 weiterhin per PCI-Bus-Scan findet und als generischen PCI-Eintrag ohne ACPI-Eigenschaften anlegt. Die Quelle enthält auch die kompilierte AML-Datei.

Der Versuch ist absichtlich nicht ACPI-konform. Die ACPI-Spezifikation sagt, `_STA` dürfe für ein auf einem aufzählbaren Bus wie PCI vorhandenes Gerät nicht `Zero` liefern. Die SSDT wurde lokal mit ACPICA iASL kompiliert. Das bestätigt nur die ASL-Syntax, nicht das Verhalten von macOS. Nicht auf `OC_EFI` installieren. Falls getestet wird, dann nur auf der Test-EFI mit Wiederherstellungsmöglichkeit und nach Bestätigung, dass der H200 weiterhin erscheint.

Am 15.12.2026 wurde die kompilierte AML-Datei nach `OC_RTX_TEST/EFI/OC/ACPI` kopiert und dort als einziger neuer Eintrag in `ACPI -> Add` aktiviert. Vorher wurden `config.plist` und der bestehende ACPI-Ordner nach `work/efi-backups/OC_RTX_TEST-before-H200-STA-20261215` gesichert. `plutil -lint` meldete die EFI-Konfiguration als gültig. Nach dem Neustart war der H200 im PCI-Baum als `pci1000,72` bei `2:0:0` sichtbar. In IOService und IODeviceTree fehlten sowohl `built-in` als auch `acpi-path`; im IOACPIPlane wurde kein H200-Knoten gefunden. Der Test bestätigt damit auf dieser Hardware, dass die PCI-Erkennung den H200 ohne das `built-in`-Property neu anlegt. `OC_EFI` wurde nicht verändert.

Erwartetes Ergebnis bei Erfolg: In IODeviceTree und IOService bleibt `pci1000,72` unter `PEG1` sichtbar, die H200-Funktion hat kein eigenes `built-in`. Dieser Teil ist nach dem Neustart bestätigt. Der DEXT muss separat aktiviert werden, um zu prüfen, ob der provider-entitlements-Fehler damit entfällt. Falls die Funktion verschwindet oder andere Geräte betroffen sind, die SSDT aus der Testkonfiguration entfernen.

## Reproduktion

Mit iASL DSDT und SSDTs aus demselben Dump disassemblieren. Bei gemeinsamer Disassemblierung können doppelte ACPI-Namen die externe Auflösung verhindern. Im vorliegenden Fall wurden die Tabellen einzeln zusätzlich disassembliert. Im Scope `\_SB.PCI0.PEG1` und `\_SB.PCI0.PEG1.PEGP` nach `_DSM`, `_RMV` und den zurückgegebenen Eigenschaften suchen.

## Hotplug und externes Storage

Im veröffentlichten IOPCIFamily-Stand `4822b27` wertet `IOPCIIsHotplugPort` das ACPI-Objekt `_RMV` aus und kann den Port als Hotplug einstufen. Diese Einstufung und die DriverKit-Prüfung auf `built-in` sind getrennte Schritte. `IOPCIBridge.cpp` verweist ausdrücklich auf die Einstufung durch den Platform Expert bei der Registrierung. Ein Zusammenhang, der das Entfernen von `built-in` durch `_RMV` garantiert, ist damit nicht belegt.

Apple dokumentiert `Physical Interconnect Location = External` für bereits gestartete Storage-Treiber an Thunderbolt. Diese Eigenschaft steuert die Behandlung von Storage und löst die vorherige PCI-Entitlement-Prüfung nicht. `IOPCITunnelCompatible` signalisiert Unterstützung für echte Thunderbolt-Verbindungen.

Quellen

- [IOPCIConfigurator.cpp](https://github.com/apple-oss-distributions/IOPCIFamily/blob/4822b27/IOPCIConfigurator.cpp)
- [IOPCIBridge.cpp](https://github.com/apple-oss-distributions/IOPCIFamily/blob/4822b27/IOPCIBridge.cpp)
- [Apple Thunderbolt DriverKit](https://developer.apple.com/documentation/pcidriverkit/creating-custom-pcie-drivers-for-thunderbolt-devices)
