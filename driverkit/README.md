# DriverKit-Entwicklung

Die DEXT-Klasse `H200Driver` ist in `H200Driver/` implementiert.
`Host/main.swift` stellt die manuelle System-Extension-Aktivierung bereit.
Build, Signatur und bekannte Grenzen stehen im [Projekt-README](../README.md).

Die Host-ID lautet `com.tarekwasfy.h200`, die DEXT-ID
`com.tarekwasfy.h200.driver`. Für die DEXT werden DriverKit, PCI Transport
und SCSI Controller benötigt. Die Development-Entitlements erlauben den
PCI-Wildcard-Match. Die Personality begrenzt das Matching auf den Dell H200.

Die Schalter stehen in `H200Driver/Info.plist` innerhalb der Personality.
`H200EnableControllerBringup` und `H200EnableIOCFacts` sind standardmäßig
aus. Die Buildoptionen ändern ausschließlich das generierte Bundle.
`H200WritableSASAddress` ist standardmäßig leer.

Der direkte Build nutzt `iig`, Clang und Swift aus dem ausgewählten Xcode.
Das Xcode-Projekt lässt sich mit `tools/generate-xcode-project.py` erneut
erzeugen. Die direkte Buildprüfung ersetzt keine Xcode-Signatur- oder
Hardwareprüfung.
