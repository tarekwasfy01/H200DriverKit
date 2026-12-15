# H200-Controller-Simulation

Der Test läuft vollständig im Benutzerprozess. Er verwendet die produktiven Treiber-Header für IOC Facts, Initialisierung, DMA-Queue-Layout, CONFIG, SAS-Erkennung, SCSI-Request-Aufbau, Submission und Reply-Verarbeitung. Ein synthetischer MPI2-IOC beantwortet Registerzugriffe und schreibt in einen simulierten DMA-Bereich. Zwei simulierte Laufwerke besitzen jeweils 4 KiB flüchtigen Speicher.

## Ausführen

Im Projektverzeichnis `./test-assets/smoke-controller.command` starten. Benötigt werden macOS und die Xcode Command Line Tools. Der Test läuft mit AddressSanitizer und UndefinedBehaviorSanitizer und bricht bei Fehlern ab.

Der Test prüft IOC Facts und Init, Event-Abonnement, Port Enable, Discovery und ACK, die Erkennung zweier Targets, SCSI-Schreiben und -Lesen im simulierten Speicher, verkettete Scatter/Gather-Listen, Target-Isolation und CHECK CONDITION. Fehlerfälle umfassen verlorene CONFIG-Antworten, abgelehnte ACKs, fehlerhafte Events und verspätete Task-Management-Antworten. Reset und erneute Erkennung werden ebenfalls geprüft. Zusätzlich werden 252 Kombinationen aus Credits und Frame-Größen auf DMA-Ausrichtung geprüft.

Der Simulator hält außerdem einen SCSI-Auftrag an und beantwortet einen priorisierten Abort. Er prüft abgelehnte und falsch zugeordnete Task-Management-Antworten sowie 1.152 Completions über mehrere Ring-Umläufe.

Weitere Fehlerfälle umfassen fehlgeschlagene DMA-Allokation, überschrittene 32-Bit-DMA-Grenzen, abgelehntes oder mehrdeutiges IOC-Init und sechs beschädigte CONFIG-Antworten. Bei unklarer Initialisierung oder Antwort bleibt der betroffene Speicher bis zum bestätigten Reset reserviert.

## Mutationstests

`./test-assets/fuzz-protocol.command` prüft 100.000 deterministisch veränderte Antworten und Anfragen unter ASan/UBSan. `./test-assets/check-headers.command` prüft die eigenständige Übersetzbarkeit von 23 Protokoll-Headern. Beide sind Teil von `./test-assets/verify-offline.command`.

SCSI-Adressantworten werden vor der DMA-Freigabe gegen Gerätehandle und angeforderte Daten- und Sense-Längen geprüft. Ungültige Antworten lösen Recovery aus.

## Grenzen

Die aktuelle PCI-Konfiguration lässt sich mit `/usr/bin/python3 test-assets/inventory-pci-readonly.py` erneut erfassen. Das Skript liest die IORegistry und zeigt IDs, BAR-Größen und angebotene Interrupt-Controller. Es greift auf keine MMIO-Register zu.

Der Test lädt kein Kext und emuliert keinen PCIe-Bus. Er prüft die gemeinsam genutzten C++-Bausteine, keine IOKit-Treiberinstanz. Interruptzustellung, echte DMA-/IOMMU-Kohärenz, macOS-Storage-Integration, Firmwareabweichungen, Sleep/Wake und Hotplug bleiben am realen Gerät zu prüfen. Die simulierten Daten und Firmwarewerte sind Testwerte.
